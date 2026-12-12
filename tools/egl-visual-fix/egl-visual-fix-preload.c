// SPDX-License-Identifier: MIT
//
// LD_PRELOAD part of egl-visual-fix: redirects dlopen("libEGL.so.1"), as ANGLE
// does it, to libegl-visual-fix.so in the same directory as this library. Only
// that request is affected; everything else, including direct links to EGL,
// is untouched.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shim-scope.h"

void *dlopen(const char *file, int flags) {
    static void *(*next)(const char *, int);
    static char shim[PATH_MAX];
    if (!next)
        next = (void *(*)(const char *, int))dlsym(RTLD_NEXT, "dlopen");
    if (file && !strcmp(file, "libEGL.so.1") && shim_active() && !getenv("EGL_VISUAL_FIX_DISABLE")) {
        if (!shim[0]) {
            Dl_info info;
            if (dladdr((void *)&dlopen, &info) && info.dli_fname) {
                snprintf(shim, sizeof(shim), "%s", info.dli_fname);
                char *slash = strrchr(shim, '/');
                snprintf(slash ? slash + 1 : shim, sizeof(shim) - (slash ? slash + 1 - shim : 0), "libegl-visual-fix.so");
            }
        }
        void *handle = shim[0] ? next(shim, (flags & ~RTLD_GLOBAL) | RTLD_LOCAL) : NULL;
        if (getenv("EGL_VISUAL_FIX_DEBUG"))
            fprintf(stderr, "egl-visual-fix: dlopen(%s) -> %s%s\n", file, shim, handle ? "" : " (failed; using the real library)");
        if (handle)
            return handle;
    }
    return next(file, flags);
}
