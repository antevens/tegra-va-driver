// SPDX-License-Identifier: MIT
//
// Part of the preload shim: P010 support for NVIDIA's GBM.
//
// Chromium wraps every hardware video frame as a GBM buffer object before
// importing it into EGL. NVIDIA's GBM backend has no P010 (10-bit 4:2:0), so
// 10-bit frames cannot be displayed, although NVIDIA's EGL imports P010
// DMA-BUFs. This reports P010 as supported and implements P010 imports
// (GBM_BO_IMPORT_FD_MODIFIER) as lightweight buffer objects that only record
// the DMA-BUF planes; the accessors Chromium uses are answered from them and
// every other buffer object is passed through to the real libgbm.
#define _GNU_SOURCE
#include <gbm.h>
#include <xf86drm.h>
#include <drm_fourcc.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "shim-scope.h"

#define REAL(name) static __typeof__(name) *next; if (!next) next = (__typeof__(name) *)dlsym(RTLD_NEXT, #name)

struct fake_bo {
    struct gbm_device *device;
    uint32_t width, height, format, planes;
    int fds[4];
    uint32_t strides[4], offsets[4];
    uint64_t modifier;
    struct fake_bo *next_bo;
};
static struct fake_bo *fakes;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static int enabled(void) {
    // Checked per call: shim_active() is per process (Chromium forks its GPU
    // process from a zygote).
    return !getenv("GBM_P010_FIX_DISABLE") && shim_active();
}
static int emulated(uint32_t format) {
    return enabled() && format == DRM_FORMAT_P010;
}
static struct fake_bo *fake(struct gbm_bo *bo) {
    pthread_mutex_lock(&lock);
    struct fake_bo *f = fakes;
    while (f && (struct gbm_bo *)f != bo)
        f = f->next_bo;
    pthread_mutex_unlock(&lock);
    return f;
}

int gbm_device_is_format_supported(struct gbm_device *gbm, uint32_t format, uint32_t usage) {
    REAL(gbm_device_is_format_supported);
    if (emulated(format))
        return 1;
    return next(gbm, format, usage);
}

struct gbm_bo *gbm_bo_import(struct gbm_device *gbm, uint32_t type, void *buffer, uint32_t flags) {
    REAL(gbm_bo_import);
    if (type == GBM_BO_IMPORT_FD_MODIFIER && buffer) {
        const struct gbm_import_fd_modifier_data *data = buffer;
        if (emulated(data->format) && data->num_fds >= 1 && data->num_fds <= 4) {
            struct fake_bo *f = calloc(1, sizeof(*f));
            f->device = gbm;
            f->width = data->width;
            f->height = data->height;
            f->format = data->format;
            f->planes = 2;
            f->modifier = data->modifier;
            for (unsigned i = 0; i < 4; i++)
                f->fds[i] = -1;
            for (unsigned i = 0; i < f->planes; i++) {
                int source = data->fds[i < data->num_fds ? i : 0];
                f->fds[i] = fcntl(source, F_DUPFD_CLOEXEC, 0);
                f->strides[i] = data->strides[i];
                f->offsets[i] = data->offsets[i];
            }
            pthread_mutex_lock(&lock);
            f->next_bo = fakes;
            fakes = f;
            pthread_mutex_unlock(&lock);
            if (getenv("EGL_VISUAL_FIX_DEBUG"))
                fprintf(stderr, "egl-visual-fix: emulated P010 GBM import %ux%u pitch=%u chroma=%u\n", f->width,
                        f->height, f->strides[0], f->offsets[1]);
            return (struct gbm_bo *)f;
        }
    }
    return next(gbm, type, buffer, flags);
}

void gbm_bo_destroy(struct gbm_bo *bo) {
    REAL(gbm_bo_destroy);
    pthread_mutex_lock(&lock);
    struct fake_bo **link = &fakes;
    while (*link && (struct gbm_bo *)*link != bo)
        link = &(*link)->next_bo;
    struct fake_bo *f = *link;
    if (f)
        *link = f->next_bo;
    pthread_mutex_unlock(&lock);
    if (!f) {
        next(bo);
        return;
    }
    for (unsigned i = 0; i < 4; i++)
        if (f->fds[i] >= 0)
            close(f->fds[i]);
    free(f);
}

// Accessors Chromium uses: answered for emulated buffers, else passed through.
uint32_t gbm_bo_get_width(struct gbm_bo *bo) {
    REAL(gbm_bo_get_width);
    struct fake_bo *f = fake(bo);
    return f ? f->width : next(bo);
}
uint32_t gbm_bo_get_height(struct gbm_bo *bo) {
    REAL(gbm_bo_get_height);
    struct fake_bo *f = fake(bo);
    return f ? f->height : next(bo);
}
uint32_t gbm_bo_get_stride(struct gbm_bo *bo) {
    REAL(gbm_bo_get_stride);
    struct fake_bo *f = fake(bo);
    return f ? f->strides[0] : next(bo);
}
uint32_t gbm_bo_get_format(struct gbm_bo *bo) {
    REAL(gbm_bo_get_format);
    struct fake_bo *f = fake(bo);
    return f ? f->format : next(bo);
}
uint32_t gbm_bo_get_bpp(struct gbm_bo *bo) {
    REAL(gbm_bo_get_bpp);
    struct fake_bo *f = fake(bo);
    return f ? 16 : next(bo);
}
uint64_t gbm_bo_get_modifier(struct gbm_bo *bo) {
    REAL(gbm_bo_get_modifier);
    struct fake_bo *f = fake(bo);
    return f ? f->modifier : next(bo);
}
int gbm_bo_get_plane_count(struct gbm_bo *bo) {
    REAL(gbm_bo_get_plane_count);
    struct fake_bo *f = fake(bo);
    return f ? (int)f->planes : next(bo);
}
struct gbm_device * gbm_bo_get_device(struct gbm_bo *bo) {
    REAL(gbm_bo_get_device);
    struct fake_bo *f = fake(bo);
    return f ? f->device : next(bo);
}
int gbm_bo_get_fd(struct gbm_bo *bo) {
    REAL(gbm_bo_get_fd);
    struct fake_bo *f = fake(bo);
    return f ? fcntl(f->fds[0], F_DUPFD_CLOEXEC, 0) : next(bo);
}
uint32_t gbm_bo_get_stride_for_plane(struct gbm_bo *bo, int plane) {
    REAL(gbm_bo_get_stride_for_plane);
    struct fake_bo *f = fake(bo);
    return f ? plane >= 0 && (unsigned)plane < f->planes ? f->strides[plane] : 0 : next(bo, plane);
}
uint32_t gbm_bo_get_offset(struct gbm_bo *bo, int plane) {
    REAL(gbm_bo_get_offset);
    struct fake_bo *f = fake(bo);
    return f ? plane >= 0 && (unsigned)plane < f->planes ? f->offsets[plane] : 0 : next(bo, plane);
}
int gbm_bo_get_fd_for_plane(struct gbm_bo *bo, int plane) {
    REAL(gbm_bo_get_fd_for_plane);
    struct fake_bo *f = fake(bo);
    return f ? plane >= 0 && (unsigned)plane < f->planes ? fcntl(f->fds[plane], F_DUPFD_CLOEXEC, 0) : -1 : next(bo, plane);
}

static union gbm_bo_handle handle_for(struct fake_bo *f, int plane) {
    union gbm_bo_handle h = {.u64 = 0};
    uint32_t gem = 0;
    if (plane >= 0 && (unsigned)plane < f->planes &&
        !drmPrimeFDToHandle(gbm_device_get_fd(f->device), f->fds[plane], &gem))
        h.u32 = gem;
    return h;
}
union gbm_bo_handle gbm_bo_get_handle(struct gbm_bo *bo) {
    REAL(gbm_bo_get_handle);
    struct fake_bo *f = fake(bo);
    return f ? handle_for(f, 0) : next(bo);
}
union gbm_bo_handle gbm_bo_get_handle_for_plane(struct gbm_bo *bo, int plane) {
    REAL(gbm_bo_get_handle_for_plane);
    struct fake_bo *f = fake(bo);
    return f ? handle_for(f, plane) : next(bo, plane);
}
void *gbm_bo_map(struct gbm_bo *bo, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint32_t flags,
                 uint32_t *stride, void **map_data) {
    REAL(gbm_bo_map);
    if (fake(bo))
        return NULL; // CPU mapping of emulated P010 buffers is not supported.
    return next(bo, x, y, width, height, flags, stride, map_data);
}
