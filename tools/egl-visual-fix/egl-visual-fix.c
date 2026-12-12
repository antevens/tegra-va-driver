// SPDX-License-Identifier: MIT
//
// LD_PRELOAD shim for Chromium/ANGLE on NVIDIA's X11 EGL (Jetson).
//
// With a compositing window manager, Chromium chooses the EGLConfig tied to a
// 32-bit (ARGB) X visual for its GL surface, but draws into its browser window,
// which has the default 24-bit visual. NVIDIA's EGL rejects that pairing
// (eglCreateWindowSurface: EGL_BAD_MATCH); Mesa tolerates it. NVIDIA does
// accept a config whose visual merely differs in ID at the same depth.
//
// ANGLE (--use-angle=gl-egl) loads the system EGL with dlopen("libEGL.so.1")
// and resolves entry points from that handle. The preload part
// (egl-visual-fix-preload.c) redirects that dlopen to this library, which
// links the real libEGL (so every other symbol resolves to it) and overrides
// window surface creation:
// if the config's visual depth differs from the window's, an otherwise equal
// config (colour, depth, stencil, samples) whose visual has the window's depth
// is used.
//
// With EGL_VISUAL_FIX_TRACE_IMAGES set, it logs EGL image creation attributes.
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>

static Display *x11;
static int verbose;

#define LOG(...) do { if (verbose) { fprintf(stderr, "egl-visual-fix: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

__attribute__((constructor)) static void init(void) {
    verbose = getenv("EGL_VISUAL_FIX_DEBUG") != NULL;
    // Connect now: a sandboxed process (Chromium's GPU process) may not be
    // able to later. Used only to read window and visual depths.
    XInitThreads();
    x11 = XOpenDisplay(NULL);
}

// The real entry points: this library is loaded (by the preload part) without
// global scope and depends on libEGL.so.1, so RTLD_NEXT finds the system EGL.
static void *real(const char *name) {
    return dlsym(RTLD_NEXT, name);
}

static int visual_depth(VisualID id) {
    XVisualInfo template_, *info;
    int n, depth = -1;
    template_.visualid = id;
    info = XGetVisualInfo(x11, VisualIDMask, &template_, &n);
    if (info && n)
        depth = info->depth;
    if (info)
        XFree(info);
    return depth;
}

static EGLConfig matching_config(EGLDisplay dpy, EGLConfig config, Window window) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    EGLBoolean (*get_attrib)(EGLDisplay, EGLConfig, EGLint, EGLint *) = real("eglGetConfigAttrib");
    EGLBoolean (*get_configs)(EGLDisplay, EGLConfig *, EGLint, EGLint *) = real("eglGetConfigs");
    if (!x11 || !get_attrib || !get_configs)
        return config;
    pthread_mutex_lock(&lock);
    XWindowAttributes wa;
    EGLint visual = 0;
    if (!XGetWindowAttributes(x11, window, &wa) || !get_attrib(dpy, config, EGL_NATIVE_VISUAL_ID, &visual) ||
        visual_depth((VisualID)visual) == wa.depth) {
        pthread_mutex_unlock(&lock);
        return config;
    }
    static const EGLint keys[] = {EGL_RED_SIZE, EGL_GREEN_SIZE, EGL_BLUE_SIZE, EGL_ALPHA_SIZE, EGL_DEPTH_SIZE,
                                  EGL_STENCIL_SIZE, EGL_SAMPLES, EGL_RENDERABLE_TYPE, EGL_CONFORMANT};
    EGLint want[sizeof(keys) / sizeof(keys[0])];
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        get_attrib(dpy, config, keys[i], &want[i]);
    EGLint n = 0;
    get_configs(dpy, NULL, 0, &n);
    EGLConfig *all = calloc(n, sizeof(EGLConfig)), found = NULL;
    get_configs(dpy, all, n, &n);
    for (EGLint c = 0; c < n && !found; c++) {
        EGLint surface = 0, v = 0, ok = 1;
        get_attrib(dpy, all[c], EGL_SURFACE_TYPE, &surface);
        get_attrib(dpy, all[c], EGL_NATIVE_VISUAL_ID, &v);
        if (!(surface & EGL_WINDOW_BIT) || !v || visual_depth((VisualID)v) != wa.depth)
            continue;
        for (unsigned i = 0; ok && i < sizeof(keys) / sizeof(keys[0]); i++) {
            EGLint value = 0;
            get_attrib(dpy, all[c], keys[i], &value);
            ok = keys[i] == EGL_RENDERABLE_TYPE || keys[i] == EGL_CONFORMANT ? (value & want[i]) == want[i]
                                                                              : value == want[i];
        }
        if (ok)
            found = all[c];
    }
    free(all);
    pthread_mutex_unlock(&lock);
    LOG("window 0x%lx depth %d, config visual 0x%x depth %d: %s", (unsigned long)window, wa.depth, visual,
        visual_depth((VisualID)visual), found ? "using a matching-depth config" : "no matching config");
    return found ? found : config;
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attribs) {
    EGLSurface (*fn)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *) = real("eglCreateWindowSurface");
    return fn ? fn(dpy, matching_config(dpy, config, (Window)win), win, attribs) : EGL_NO_SURFACE;
}

EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config, void *win, const EGLAttrib *attribs) {
    EGLSurface (*fn)(EGLDisplay, EGLConfig, void *, const EGLAttrib *) = real("eglCreatePlatformWindowSurface");
    return fn ? fn(dpy, matching_config(dpy, config, win ? *(Window *)win : 0), win, attribs) : EGL_NO_SURFACE;
}

EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy, EGLConfig config, void *win, const EGLint *attribs) {
    EGLSurface (*fn)(EGLDisplay, EGLConfig, void *, const EGLint *) = real("eglCreatePlatformWindowSurfaceEXT");
    return fn ? fn(dpy, matching_config(dpy, config, win ? *(Window *)win : 0), win, attribs) : EGL_NO_SURFACE;
}

static void log_image_attribs(const char *fn, EGLenum target, const void *attribs, int wide) {
    static int trace = -1;
    if (trace < 0)
        trace = getenv("EGL_VISUAL_FIX_TRACE_IMAGES") != NULL;
    if (!trace)
        return;
    fprintf(stderr, "egl-visual-fix: %s target=%#x", fn, target);
    for (int i = 0; attribs && i < 128; i += 2) {
        long long k = wide ? (long long)((const EGLAttrib *)attribs)[i] : ((const EGLint *)attribs)[i];
        if (k == EGL_NONE)
            break;
        long long v = wide ? (long long)((const EGLAttrib *)attribs)[i + 1] : ((const EGLint *)attribs)[i + 1];
        fprintf(stderr, " %#llx=%#llx", k, v);
    }
    fputc('\n', stderr);
}
EGLImageKHR eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer,
                              const EGLint *attribs) {
    static EGLImageKHR (*fn)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
    if (!fn) {
        __eglMustCastToProperFunctionPointerType (*gpa)(const char *) = real("eglGetProcAddress");
        fn = gpa ? (EGLImageKHR (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *))gpa(
                       "eglCreateImageKHR")
                 : NULL;
    }
    log_image_attribs("eglCreateImageKHR", target, attribs, 0);
    return fn ? fn(dpy, ctx, target, buffer, attribs) : EGL_NO_IMAGE_KHR;
}
EGLImage eglCreateImage(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer,
                        const EGLAttrib *attribs) {
    EGLImage (*fn)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLAttrib *) = real("eglCreateImage");
    log_image_attribs("eglCreateImage", target, attribs, 1);
    return fn ? fn(dpy, ctx, target, buffer, attribs) : EGL_NO_IMAGE;
}
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name) {
    if (!strcmp(name, "eglCreateImageKHR"))
        return (__eglMustCastToProperFunctionPointerType)eglCreateImageKHR;
    if (!strcmp(name, "eglCreateImage"))
        return (__eglMustCastToProperFunctionPointerType)eglCreateImage;
    if (!strcmp(name, "eglCreateWindowSurface"))
        return (__eglMustCastToProperFunctionPointerType)eglCreateWindowSurface;
    if (!strcmp(name, "eglCreatePlatformWindowSurface"))
        return (__eglMustCastToProperFunctionPointerType)eglCreatePlatformWindowSurface;
    if (!strcmp(name, "eglCreatePlatformWindowSurfaceEXT"))
        return (__eglMustCastToProperFunctionPointerType)eglCreatePlatformWindowSurfaceEXT;
    __eglMustCastToProperFunctionPointerType (*fn)(const char *) = real("eglGetProcAddress");
    return fn ? fn(name) : NULL;
}
