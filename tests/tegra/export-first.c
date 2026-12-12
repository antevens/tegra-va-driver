// SPDX-License-Identifier: MIT
//
// LD_PRELOAD helper for tests/tegra/compare.sh -e: exports every VA surface
// right after it is created, before anything is decoded into it, as Chromium
// does. This makes FFmpeg exercise direct decoding into exported surfaces
// (unless TEGRA_VAAPI_NO_ZERO_COPY is set), and its frame downloads the
// block-linear readback.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drmcommon.h>

VAStatus vaCreateSurfaces(VADisplay dpy, unsigned format, unsigned width, unsigned height,
                          VASurfaceID *surfaces, unsigned count, VASurfaceAttrib *attribs,
                          unsigned num_attribs) {
    static __typeof__(vaCreateSurfaces) *real;
    // dlsym() would return the VA 0.32 compatibility version, whose
    // arguments are in a different order.
    if (!real)
        real = (__typeof__(vaCreateSurfaces) *)dlvsym(RTLD_NEXT, "vaCreateSurfaces",
                                                       "VA_API_0.33.0");
    VAStatus status = real(dpy, format, width, height, surfaces, count, attribs, num_attribs);
    for (unsigned i = 0; status == VA_STATUS_SUCCESS && i < count; i++) {
        VADRMPRIMESurfaceDescriptor desc;
        if (vaExportSurfaceHandle(dpy, surfaces[i], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                  &desc) == VA_STATUS_SUCCESS)
            for (unsigned o = 0; o < desc.num_objects; o++)
                close(desc.objects[o].fd);
    }
    return status;
}
