// SPDX-License-Identifier: MIT
//
// VA video processing (VAEntrypointVideoProc) on the Tegra VIC engine.
//
// One VIC pass crops, scales and converts NV12/P010 into NV12, P010 or RGB
// (ARGB/BGRA, RGBA). Chromium relies on this: unless it can import NV12 directly, it asks
// the VA driver to convert decoded pictures to ARGB before rendering.
//
// VIC derives the YUV->RGB matrix and range from the source surface's colour
// format, so each operation describes the source with the stream's colour
// standard (BT.601/709/2020, limited or full range) taken from the pipeline
// parameters, in a private copy of the surface descriptor.
#include "internal.hpp"
#include "tegra.hpp"
#include <nvbufsurface.h>
#include <nvbufsurftransform.h>

namespace irisva {
namespace {
enum class Matrix { BT601, BT709, BT2020 };
Matrix matrix_of(VAProcColorStandardType standard, const VAProcColorProperties &properties,
                 unsigned height) {
    switch (standard) {
    case VAProcColorStandardBT601:
    case VAProcColorStandardSMPTE170M:
    case VAProcColorStandardBT470BG:
        return Matrix::BT601;
    case VAProcColorStandardBT709:
        return Matrix::BT709;
    case VAProcColorStandardBT2020:
        return Matrix::BT2020;
    case VAProcColorStandardExplicit:
        switch (properties.matrix_coefficients) {
        case 1:
            return Matrix::BT709;
        case 5:
        case 6:
            return Matrix::BT601;
        case 9:
        case 10:
            return Matrix::BT2020;
        default:
            break;
        }
        break;
    default:
        break;
    }
    // Unspecified: the usual convention, BT.709 for HD and BT.601 for SD.
    return height >= 720 ? Matrix::BT709 : Matrix::BT601;
}
NvBufSurfaceColorFormat yuv_format(unsigned fourcc, Matrix matrix, bool full_range) {
    if (fourcc == VA_FOURCC_P010) {
        switch (matrix) {
        case Matrix::BT2020:
            return NVBUF_COLOR_FORMAT_NV12_10LE_2020;
        case Matrix::BT709:
            return full_range ? NVBUF_COLOR_FORMAT_NV12_10LE_709_ER
                              : NVBUF_COLOR_FORMAT_NV12_10LE_709;
        default:
            return full_range ? NVBUF_COLOR_FORMAT_NV12_10LE_ER : NVBUF_COLOR_FORMAT_NV12_10LE;
        }
    }
    switch (matrix) {
    case Matrix::BT2020:
        return NVBUF_COLOR_FORMAT_NV12_2020;
    case Matrix::BT709:
        return full_range ? NVBUF_COLOR_FORMAT_NV12_709_ER : NVBUF_COLOR_FORMAT_NV12_709;
    default:
        return full_range ? NVBUF_COLOR_FORMAT_NV12_ER : NVBUF_COLOR_FORMAT_NV12;
    }
}
bool is_yuv(unsigned fourcc) {
    return fourcc == VA_FOURCC_NV12 || fourcc == VA_FOURCC_P010;
}
} // namespace

bool vpp_supported(VAProfile profile, VAEntrypoint entrypoint) {
    return profile == VAProfileNone && entrypoint == VAEntrypointVideoProc &&
           !std::getenv("TEGRA_VAAPI_NO_VPP");
}
void vpp_caps(VAProcPipelineCaps &caps, bool tone_mapping) {
    (void)tone_mapping; // Not offered: query_vpp_filters reports no filters.
    // Driver-owned arrays, as consumed by FFmpeg and other VA clients. Do not
    // read the incoming structure: clients may pass it uninitialized.
    static VAProcColorStandardType colors[] = {VAProcColorStandardNone, VAProcColorStandardBT601,
                                               VAProcColorStandardBT709, VAProcColorStandardBT2020,
                                               VAProcColorStandardExplicit};
    static uint32_t inputs[] = {VA_FOURCC_NV12, VA_FOURCC_P010};
    static uint32_t outputs[] = {VA_FOURCC_NV12, VA_FOURCC_P010, VA_FOURCC_ARGB, VA_FOURCC_BGRA,
                                 VA_FOURCC_RGBA};
    caps = {};
    caps.input_color_standards = caps.output_color_standards = colors;
    caps.num_input_color_standards = caps.num_output_color_standards =
        sizeof(colors) / sizeof(colors[0]);
    caps.input_pixel_format = inputs;
    caps.num_input_pixel_formats = sizeof(inputs) / sizeof(inputs[0]);
    caps.output_pixel_format = outputs;
    caps.num_output_pixel_formats = sizeof(outputs) / sizeof(outputs[0]);
    caps.min_input_width = caps.min_output_width = 16;
    caps.min_input_height = caps.min_output_height = 16;
    caps.max_input_width = caps.max_output_width = 8192;
    caps.max_input_height = caps.max_output_height = 8192;
}
void vpp_filter(const Buffer &) {
    throw Error(VA_STATUS_ERROR_UNSUPPORTED_FILTER, "VPP filters are not supported on Tegra");
}
VppPicture vpp_picture(const Buffer &buffer, const std::shared_ptr<Surface> &source,
                       const Surface &target, const Buffer *filter, bool overlay) {
    check(!filter, "VPP filters are not supported on Tegra", VA_STATUS_ERROR_UNSUPPORTED_FILTER);
    check(!overlay, "VPP overlays are not supported on Tegra", VA_STATUS_ERROR_UNIMPLEMENTED);
    VAProcPipelineParameterBuffer p{};
    std::memcpy(&p, buffer.data.data(), sizeof(p));
    check(!p.num_forward_references && !p.num_backward_references && !p.mirror_state &&
              !p.rotation_state && !p.num_additional_outputs && !p.blend_state &&
              !(p.pipeline_flags & ~VA_PROC_PIPELINE_FAST) &&
              !(p.filter_flags & ~VA_FILTER_SCALING_MASK) && !p.input_surface_flag &&
              !p.output_surface_flag && !p.output_hdr_metadata,
          "unsupported VPP processing operation", VA_STATUS_ERROR_UNIMPLEMENTED);
    check(is_yuv(source->fourcc) && (is_yuv(target.fourcc) || is_rgb(target.fourcc)) &&
              source.get() != &target,
          "VPP converts NV12/P010 into a distinct NV12/P010/BGRA/RGBA surface",
          VA_STATUS_ERROR_INVALID_SURFACE);
    VppPicture picture;
    picture.source = source;
    picture.input_standard = p.surface_color_standard;
    picture.input_properties = p.input_color_properties;
    picture.color_standard = p.output_color_standard;
    picture.color_properties = p.output_color_properties;
    picture.filter_flags = p.filter_flags;
    picture.region = p.surface_region ? *p.surface_region
                                      : VARectangle{0, 0, static_cast<uint16_t>(source->width),
                                                    static_cast<uint16_t>(source->height)};
    picture.output = p.output_region ? *p.output_region
                                     : VARectangle{0, 0, static_cast<uint16_t>(target.width),
                                                   static_cast<uint16_t>(target.height)};
    auto in = picture.region, out = picture.output;
    check(in.x >= 0 && in.y >= 0 && in.width && in.height &&
              unsigned(in.x) + in.width <= source->width &&
              unsigned(in.y) + in.height <= source->height && out.x >= 0 && out.y >= 0 &&
              out.width && out.height && unsigned(out.x) + out.width <= target.width &&
              unsigned(out.y) + out.height <= target.height,
          "invalid VPP rectangle", VA_STATUS_ERROR_INVALID_PARAMETER);
    return picture;
}

struct Vpp::Impl {
    int render_fd;
};
Vpp::Vpp(int render_fd) : impl_(std::make_unique<Impl>()) {
    impl_->render_fd = render_fd;
}
Vpp::~Vpp() = default;
bool Vpp::tone_mapping_supported() {
    return false;
}
bool Vpp::vulkan_available() {
    return false;
}
bool Vpp::use_vulkan(bool) {
    return false;
}
void Vpp::process(const std::vector<VppPicture> &pictures, const std::shared_ptr<Surface> &target) {
    check(pictures.size() == 1, "VPP supports one input layer on Tegra",
          VA_STATUS_ERROR_UNIMPLEMENTED);
    process_single(pictures[0], target);
}
void Vpp::process_single(const VppPicture &picture, const std::shared_ptr<Surface> &target) {
    const auto &source = picture.source;
    check(bool(source->memory) && source->memory->nvsurface, "VPP source has no decoded picture",
          VA_STATUS_ERROR_INVALID_SURFACE);
    if (!target->memory)
        target->memory =
            allocate_surface(impl_->render_fd, target->width, target->height, target->fourcc);
    check(target->memory->nvsurface,
          "VPP target is not VIC-writable storage (imported DMA-BUF)",
          VA_STATUS_ERROR_UNIMPLEMENTED);
    // Describe the source with the stream's colour standard, in a private copy
    // of its descriptor: VIC takes the YUV matrix and range from colorFormat.
    auto *src = static_cast<NvBufSurface *>(source->memory->nvsurface);
    auto *dst = static_cast<NvBufSurface *>(target->memory->nvsurface);
    Matrix matrix = matrix_of(picture.input_standard, picture.input_properties, source->height);
    bool full = picture.input_properties.color_range == VA_SOURCE_RANGE_FULL;
    NvBufSurfaceParams src_params = src->surfaceList[0];
    src_params.colorFormat = yuv_format(source->memory->fourcc, matrix, full);
    NvBufSurface src_view = *src;
    src_view.surfaceList = &src_params;
    NvBufSurfaceParams dst_params = dst->surfaceList[0];
    if (is_yuv(target->memory->fourcc))
        dst_params.colorFormat = yuv_format(
            target->memory->fourcc,
            matrix_of(picture.color_standard, picture.color_properties, target->height),
            picture.color_properties.color_range == VA_SOURCE_RANGE_FULL);
    NvBufSurface dst_view = *dst;
    dst_view.surfaceList = &dst_params;
    NvBufSurfTransformRect from{unsigned(picture.region.y), unsigned(picture.region.x),
                                picture.region.width, picture.region.height};
    NvBufSurfTransformRect to{unsigned(picture.output.y), unsigned(picture.output.x),
                              picture.output.width, picture.output.height};
    bool scaling = from.width != to.width || from.height != to.height;
    unsigned quality = picture.filter_flags & VA_FILTER_SCALING_MASK;
    NvBufSurfTransformParams params{};
    params.transform_flag =
        NVBUFSURF_TRANSFORM_FILTER | NVBUFSURF_TRANSFORM_CROP_SRC | NVBUFSURF_TRANSFORM_CROP_DST;
    params.transform_filter = !scaling                              ? NvBufSurfTransformInter_Nearest
                              : quality == VA_FILTER_SCALING_FAST   ? NvBufSurfTransformInter_Bilinear
                              : quality == VA_FILTER_SCALING_HQ     ? NvBufSurfTransformInter_Algo4
                                                                    : NvBufSurfTransformInter_Algo3;
    params.src_rect = &from;
    params.dst_rect = &to;
    vic_session();
    auto start = std::chrono::steady_clock::now();
    check(NvBufSurfTransform(&src_view, &dst_view, &params) == NvBufSurfTransformError_Success,
          "VIC video processing failed", VA_STATUS_ERROR_OPERATION_FAILED);
    trace("VPP %ux%u %s -> %ux%u %s matrix=%d full=%d in %lldus", from.width, from.height,
          source->memory->fourcc == VA_FOURCC_P010 ? "P010" : "NV12", to.width, to.height,
          is_rgb(target->memory->fourcc) ? "RGB" : "YUV", int(matrix), full,
          (long long)std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - start)
              .count());
}
} // namespace irisva
