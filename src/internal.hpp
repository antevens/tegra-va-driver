// SPDX-License-Identifier: MIT
#pragma once
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_backend_vpp.h>
#include <va/va_drmcommon.h>
#include <va/va_dec_hevc.h>
#include <va/va_dec_vp9.h>
#include <va/va_dec_av1.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <type_traits>
#include <functional>

namespace irisva {
inline bool is_rgb(unsigned fourcc) {
    return fourcc == VA_FOURCC_BGRA || fourcc == VA_FOURCC_RGBA || fourcc == VA_FOURCC_ARGB;
}
// B,G,R,A byte order (DRM ARGB8888). Chromium names this VA_FOURCC_ARGB ("AR24")
// and recognises no other RGB fourcc; VA_FOURCC_BGRA is the same layout.
inline bool is_bgra_order(unsigned fourcc) {
    return fourcc == VA_FOURCC_BGRA || fourcc == VA_FOURCC_ARGB;
}
struct Error : std::runtime_error {
    VAStatus status;
    Error(VAStatus s, const std::string &m) : std::runtime_error(m), status(s) {}
};
inline void check(bool b, const char *m, VAStatus s = VA_STATUS_ERROR_OPERATION_FAILED) {
    if (!b)
        throw Error(s, m);
}
inline bool debug() {
    static const bool enabled = std::getenv("TEGRA_VAAPI_DEBUG") != nullptr;
    return enabled;
}
inline void trace(const char *message) {
    if (debug())
        std::fprintf(stderr, "tegra-vaapi: %s\n", message);
}
template <class... A> void trace(const char *f, A... a) {
    if (debug()) {
        std::fprintf(stderr, "tegra-vaapi: ");
        std::fprintf(stderr, f, a...);
        std::fprintf(stderr, "\n");
    }
}
// Iris: decoder session storage (V4L2 OUTPUT/CAPTURE buffers), never exported.
// NvSurface: an independent NvBufSurface allocation owned by this driver.
enum class MemoryOrigin { Unknown, MsmWriteCombined, MsmCoherent, DmaHeap, Imported, Iris, NvSurface };
struct Memory {
    MemoryOrigin origin = MemoryOrigin::Unknown;
    int fd = -1;
    void *mapping = nullptr;
    size_t size = 0;
    unsigned index = 0, stride = 0, storage_height = 0, width = 0, height = 0;
    unsigned data_offset = 0, fourcc = VA_FOURCC_NV12;
    // Bytes between the end of the last whole luma row slot and the chroma
    // plane. Zero for storage this driver or V4L2 lays out; an imported
    // DMA-BUF may place chroma anywhere after luma, for instance on a page
    // boundary (Mesa's freedreno does for linear NV12).
    unsigned chroma_skew = 0;
    bool queued = false;
    std::shared_ptr<void> vpp_registration;
    std::shared_ptr<void> vulkan_registration;
    // Frees storage that is not a plain DMA-BUF fd and munmap() mapping, such as
    // an NvBufSurface (which owns its fd) or a libnvv4l2 OUTPUT mapping.
    std::function<void(Memory &)> release;
    // NvBufSurface describing this storage for VIC (NvBufSurfTransform), if any.
    void *nvsurface = nullptr;
    ~Memory();
    uint8_t *map();
    // Byte offset of the chroma plane from the start of the buffer.
    size_t chroma() const {
        return size_t(data_offset) + size_t(stride) * storage_height + chroma_skew;
    }
};
class Decoder;
class SurfaceCopier {
    // Calls are serialized by the owning decoder or encoder, including lazy setup.
    struct Impl;
    // Borrowed VA display fd; duplicated when GPU copying is first used.
    [[maybe_unused]] int render_fd_;
    std::unique_ptr<Impl> impl_;

  public:
    explicit SurfaceCopier(int render_fd);
    ~SurfaceCopier();
    void copy(const std::shared_ptr<Memory> &destination, const std::shared_ptr<Memory> &source,
              unsigned width, unsigned height);
};
class Encoder;
struct EncodeTask {
    std::weak_ptr<Encoder> encoder;
    bool pending = true;
    VAStatus status = VA_STATUS_SUCCESS;
};
struct Surface {
    std::shared_ptr<EncodeTask> encode_task;
    unsigned width, height, fourcc = VA_FOURCC_NV12;
    unsigned allocation_count = 1;
    std::shared_ptr<Memory> memory;
    // An export before the first picture may be cached by the consumer for
    // this surface's whole lifetime (Chromium's NativePixmap frame pool).
    bool persistent_export = false;
    std::weak_ptr<Decoder> decoder;
    uint64_t token = 0;
    std::atomic<VAStatus> status{VA_STATUS_SUCCESS};
    std::atomic<bool> pending{false};
    unsigned derived_images = 0, mapped_images = 0, acquired_handles = 0;
};
struct Buffer {
    std::shared_ptr<EncodeTask> encode_task;
    VABufferType type;
    unsigned element_size = 0, elements = 0;
    std::vector<uint8_t> data;
    std::shared_ptr<Surface> parent;
    std::shared_ptr<Memory> memory;
    int acquired_fd = -1;
    bool mapped = false;
    VACodedBufferSegment coded{};
    bool coded_ready = false, coded_mapped = false;
    uint32_t context_id = VA_INVALID_ID;
    ~Buffer();
    uint8_t *map();
    void unmap();
};
struct Slice {
    VASliceParameterBufferH264 params{};
    std::vector<uint8_t> bytes;
};
struct Picture {
    VAPictureParameterBufferH264 params{};
    VAIQMatrixBufferH264 iq{};
    bool has_params = false, has_iq = false;
    std::vector<VASliceParameterBufferH264> pending_slices;
    std::vector<Slice> slices;
};
struct H264State {
    bool started = false;
    std::vector<uint8_t> sps;
    std::map<unsigned, std::vector<uint8_t>> pps;
};
struct HevcSlice {
    VASliceParameterBufferHEVC params{};
    std::vector<uint8_t> bytes;
};
struct HevcPicture {
    VAPictureParameterBufferHEVC params{};
    VAIQMatrixBufferHEVC iq{};
    bool has_params = false, has_iq = false;
    std::vector<VASliceParameterBufferHEVC> pending_slices;
    std::vector<HevcSlice> slices;
};
struct HevcState {
    bool started = false;
    bool no_rasl_output = false;
    std::vector<uint8_t> vps, sps;
    std::map<unsigned, std::vector<uint8_t>> pps;
};
inline bool is_h264(VAProfile p) {
    return p == VAProfileH264ConstrainedBaseline || p == VAProfileH264Main ||
           p == VAProfileH264High;
}
inline bool is_hevc(VAProfile p) {
    return p == VAProfileHEVCMain || p == VAProfileHEVCMain10;
}
inline bool is_vp9(VAProfile p) {
    return p == VAProfileVP9Profile0 || p == VAProfileVP9Profile2;
}
inline bool is_av1(VAProfile p) {
    return p == VAProfileAV1Profile0;
}
inline bool is_10bit(VAProfile p) {
    return p == VAProfileHEVCMain10 || p == VAProfileVP9Profile2;
}
struct Vp9Slice {
    VASliceParameterBufferVP9 params{};
    std::vector<uint8_t> bytes;
};
struct Vp9Picture {
    VADecPictureParameterBufferVP9 params{};
    bool has_params = false;
    std::vector<VASliceParameterBufferVP9> pending_slices;
    std::vector<Vp9Slice> slices;
};
struct Av1Slice {
    VASliceParameterBufferAV1 params{};
    std::vector<uint8_t> bytes;
};
struct Av1Picture {
    VADecPictureParameterBufferAV1 params{};
    bool has_params = false;
    std::vector<VASliceParameterBufferAV1> pending_slices;
    std::vector<Av1Slice> slices;
};
struct Av1Reference {
    VASurfaceID surface = VA_INVALID_SURFACE;
    VADecPictureParameterBufferAV1 params{};
};
struct Av1State {
    std::vector<uint8_t> sequence;
    std::array<Av1Reference, 8> references;
    std::shared_ptr<const Av1Picture> pending_reference;
};
std::vector<uint8_t> av1_bitstream(const Av1Picture &picture, Av1State &state, unsigned width,
                                  unsigned height);
std::vector<uint8_t> vp9_bitstream(VAProfile profile, const Vp9Picture &picture);
std::vector<uint8_t> h264_bitstream(VAProfile profile, const Picture &picture, H264State &state);
std::vector<uint8_t> hevc_bitstream(VAProfile profile, const HevcPicture &picture,
                                    HevcState &state);

inline unsigned capture_pool_size(unsigned preferred, unsigned minimum, size_t buffer_size) {
    check(minimum && minimum <= 64 && buffer_size, "invalid CAPTURE requirements");
    // Leave room in Iris's DMA address space for internal/reference buffers.
    // This bounds extra output storage, not total decoder memory usage.
    constexpr size_t budget = size_t{768} * 1024 * 1024;
    unsigned limit = std::min(size_t{64}, budget / buffer_size);
    check(limit >= minimum, "minimum CAPTURE pool exceeds memory budget",
          VA_STATUS_ERROR_ALLOCATION_FAILED);
    return std::min(std::max(preferred, minimum), limit);
}
class Decoder {
    int fd_ = -1;
    int render_fd_; // Borrowed from the VA display, which outlives the decoder.
    FILE *dump_ = nullptr;
    std::mutex mutex_;
    std::string device_;
    VAProfile profile_;
    bool output_on_ = false, capture_on_ = false;
    bool source_change_ = false, last_ = false;
    // After an end-of-stream drain the session must be reopened before the next picture.
    bool drained_ = false;
    unsigned width_, height_, preferred_pool_size_, fourcc_;
    VAStatus failure_ = VA_STATUS_SUCCESS;
    uint64_t next_token_ = 1;
    std::chrono::steady_clock::time_point last_submit_;
    std::vector<std::shared_ptr<Memory>> output_, capture_;
    std::map<uint64_t, std::shared_ptr<Surface>> pending_;
    std::map<uint64_t, std::chrono::steady_clock::time_point> submitted_; // Debug timing.
    SurfaceCopier copier_;
    unsigned num_capture_planes_ = 2;
    // Pitch-linear pictures handed to VA clients. NVDEC writes block-linear
    // CAPTURE buffers, which VIC converts into these.
    std::vector<std::shared_ptr<Memory>> frames_;
    unsigned frame_width_ = 0, frame_height_ = 0;
    std::shared_ptr<Memory> acquire_frame();
    void open_session();
    void close_session();
    void allocate_output(unsigned count);
    void configure_capture();
    void complete(std::map<uint64_t, std::shared_ptr<Surface>>::iterator it,
                  const std::shared_ptr<Memory> &capture);
    void drain();
    void pump(int timeout_ms);
    void requeue();
    void recover_picture(uint64_t token);
    void fail(VAStatus status);

  public:
    Decoder(const std::string &device, unsigned width, unsigned height, unsigned surfaces,
            VAProfile profile, unsigned rt_format, int render_fd);
    ~Decoder();
    void submit(const std::vector<uint8_t> &bytes, const std::shared_ptr<Surface> &surface);
    void sync(const std::shared_ptr<Surface> &surface);
    void finish();
    void refresh();
};
std::string find_device(bool &av1);
std::string find_encoder_device();
bool encoder_supports_main10(const std::string &device);
struct EncodePicture {
    VAEncPictureParameterBufferH264 params{};
    VAEncPictureParameterBufferHEVC hevc_params{};
    bool has_params = false;
    std::vector<VAEncSliceParameterBufferH264> slices;
    std::vector<VAEncSliceParameterBufferHEVC> hevc_slices;
    VABufferID coded_buffer(bool hevc) const {
        return hevc ? hevc_params.coded_buf : params.coded_buf;
    }
    VASurfaceID reconstruction(bool hevc) const {
        return hevc ? hevc_params.decoded_curr_pic.picture_id : params.CurrPic.picture_id;
    }
};
struct EncodeSettings {
    VAEncSequenceParameterBufferH264 sequence{};
    VAEncSequenceParameterBufferHEVC hevc_sequence{};
    bool hevc = false;
    bool main10 = false; // VA profile is HEVC Main10 (P010 input).
    bool has_sequence = false;
    unsigned rate_control = VA_RC_CQP;
    unsigned bitrate = 0, peak_bitrate = 0, min_qp = 1, max_qp = 51;
    unsigned fps_num = 30, fps_den = 1;
};
void render_encode_buffer(EncodeSettings &settings, EncodePicture &picture, const Buffer &buffer);
class Encoder {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    Encoder(const std::string &device, unsigned width, unsigned height, VAProfile profile,
            const EncodeSettings &settings, const EncodePicture &picture, int render_fd);
    ~Encoder();
    std::shared_ptr<EncodeTask> encode(const EncodeSettings &settings, const EncodePicture &picture,
                                       const std::shared_ptr<Surface> &input,
                                       const std::shared_ptr<Buffer> &output);
    bool sync(const std::shared_ptr<EncodeTask> &task, uint64_t timeout);
    void refresh();
    void finish();
};
void copy_surface(Memory &destination, Memory &source, unsigned width, unsigned height);
std::shared_ptr<Memory> allocate_surface(int render_fd, unsigned width, unsigned height,
                                         unsigned fourcc);
// NvBufSurface allocation. Pitch-linear surfaces use the layout VA exports and
// maps; NVDEC itself only writes block-linear surfaces.
std::shared_ptr<Memory> allocate_nvsurface(unsigned width, unsigned height, unsigned fourcc,
                                           bool block_linear = false);
// Copies (and converts layout) between NvBufSurfaces on the VIC engine, over the
// region both share, without scaling. Returns false if either is not an NvBufSurface.
bool transform_surface(Memory &destination, const Memory &source);
// Gives imported DMA-BUF storage an NvBufSurface description so VIC can write
// it. Leaves memory.nvsurface null if the buffer is not NvBufSurface-compatible.
void wrap_nvsurface(Memory &memory);
// Selects VIC for NvBufSurfTransform on the calling thread.
void vic_session();
// NVDEC/VIC clock boost while decoding (see tools/tegra-video-boost).
void boost_connect();
void boost_ping();
void fill_neutral_surface(Memory &memory, unsigned width, unsigned height);
void wait_surface_access(const Memory &memory, short events);
bool vpp_supported(VAProfile profile, VAEntrypoint entrypoint);
void vpp_caps(VAProcPipelineCaps &caps, bool tone_mapping = false);
void vpp_filter(const Buffer &buffer);
struct VppPicture {
    std::shared_ptr<Surface> source;
    VARectangle region{}, output{};
    VABlendState blend{};
    VAProcColorStandardType input_standard = VAProcColorStandardNone;
    VAProcColorProperties input_properties{};
    unsigned filter_flags = 0;
    VAProcColorStandardType color_standard = VAProcColorStandardNone;
    VAProcColorProperties color_properties{};
    unsigned rotation = VA_ROTATION_NONE;
    bool tone_mapping = false;
    float source_peak = 1000.0f;
};
class Vpp {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    explicit Vpp(int render_fd);
    ~Vpp();
    bool tone_mapping_supported();
    void process(const std::vector<VppPicture> &pictures, const std::shared_ptr<Surface> &target);

  private:
    bool vulkan_available();
    bool use_vulkan(bool overlay);
    void process_single(const VppPicture &picture, const std::shared_ptr<Surface> &target);
};
VppPicture vpp_picture(const Buffer &buffer, const std::shared_ptr<Surface> &source,
                       const Surface &target, const Buffer *filter, bool overlay);
struct Context {
    VAProfile profile;
    VAProfile internal_profile;
    unsigned decode_surfaces = 0;
    unsigned decode_fourcc = VA_FOURCC_NV12;
    VAEntrypoint entrypoint = VAEntrypointVLD;
    unsigned width, height;
    std::shared_ptr<Decoder> decoder;
    std::shared_ptr<Encoder> encoder;
    std::unique_ptr<Vpp> vpp;
    std::vector<VppPicture> vpp_pictures;
    bool vpp_failed = false;
    EncodeSettings encode_settings;
    EncodePicture encode_picture;
    std::shared_ptr<Surface> target;
    Picture picture;
    H264State h264;
    HevcPicture hevc_picture;
    HevcState hevc;
    Vp9Picture vp9_picture;
    Av1Picture av1_picture;
    Av1State av1;
};
struct Config {
    VAProfile profile;
    VAEntrypoint entrypoint;
    unsigned rate_control = VA_RC_CQP;
};
struct Driver {
    std::recursive_mutex mutex;
    std::string device;
    bool av1 = false;
    std::string encoder_device;
    bool encoder_main10 = false; // Iris accepts P010 input for HEVC encoding.
    uint32_t next_id = 1;
    std::map<uint32_t, Config> configs;
    std::map<uint32_t, std::shared_ptr<Context>> contexts;
    std::map<uint32_t, std::shared_ptr<Surface>> surfaces;
    std::map<uint32_t, std::shared_ptr<Buffer>> buffers;
    std::map<uint32_t, VAImage> images;
};
template <class T> auto lookup(std::map<uint32_t, T> &table, uint32_t id, VAStatus status) {
    auto it = table.find(id);
    if (it == table.end())
        throw Error(status, "invalid object ID");
    return it->second;
}
} // namespace irisva
