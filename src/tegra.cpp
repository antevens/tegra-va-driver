// SPDX-License-Identifier: MIT
//
// NVIDIA Jetson (Tegra) surface allocation and VIC copies, the NVDEC/VIC clock
// boost client, and the encoder entry points (not implemented on Tegra yet).
#include "internal.hpp"
#include "tegra.hpp"
#include <nvbufsurface.h>
#include <nvbufsurftransform.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>

namespace irisva {
std::shared_ptr<Memory> allocate_nvsurface(unsigned width, unsigned height, unsigned fourcc,
                                           bool block_linear) {
    bool rgb = is_rgb(fourcc);
    check(fourcc == VA_FOURCC_NV12 || fourcc == VA_FOURCC_P010 || (rgb && !block_linear),
          "Tegra surfaces support NV12, P010, BGRA and RGBA", VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    NvBufSurfaceAllocateParams params{};
    params.params.width = width;
    params.params.height = height;
    params.params.layout = block_linear ? NVBUF_LAYOUT_BLOCK_LINEAR : NVBUF_LAYOUT_PITCH;
    // P010: 16-bit samples with the data in the high 10 bits, as VA expects.
    // NVBUF BGRA/RGBA have the same byte order as VA BGRA/RGBA.
    params.params.colorFormat = fourcc == VA_FOURCC_P010   ? NVBUF_COLOR_FORMAT_NV12_10LE
                                : is_bgra_order(fourcc)    ? NVBUF_COLOR_FORMAT_BGRA
                                : fourcc == VA_FOURCC_RGBA ? NVBUF_COLOR_FORMAT_RGBA
                                                           : NVBUF_COLOR_FORMAT_NV12;
    params.params.memType = NVBUF_MEM_SURFACE_ARRAY;
    params.memtag = rgb ? NvBufSurfaceTag_VIDEO_CONVERT : NvBufSurfaceTag_VIDEO_DEC;
    NvBufSurface *surface = nullptr;
    check(!NvBufSurfaceAllocate(&surface, 1, &params) && surface,
          "NvBufSurfaceAllocate failed", VA_STATUS_ERROR_ALLOCATION_FAILED);
    // As NVIDIA's NvBufSurf::NvAllocate does: transforms only see filled entries.
    surface->numFilled = 1;
    const auto &buffer = surface->surfaceList[0];
    const auto &planes = buffer.planeParams;
    if (planes.num_planes != (rgb ? 1u : 2u) ||
        (!block_linear && !rgb &&
         (planes.pitch[0] != planes.pitch[1] || planes.offset[0] ||
          planes.offset[1] < planes.pitch[0] * height))) {
        NvBufSurfaceDestroy(surface);
        throw Error(VA_STATUS_ERROR_ALLOCATION_FAILED, "unexpected NvBufSurface plane layout");
    }
    auto m = std::make_shared<Memory>();
    m->origin = MemoryOrigin::NvSurface;
    m->fd = int(buffer.bufferDesc);
    m->size = buffer.dataSize;
    m->width = width;
    m->height = height;
    m->fourcc = fourcc;
    m->nvsurface = surface;
    m->stride = planes.pitch[0];
    m->storage_height = rgb ? height : planes.offset[1] / planes.pitch[0];
    m->chroma_skew = rgb ? 0 : planes.offset[1] % planes.pitch[0];
    // The NvBufSurface owns the fd; NvBufSurfaceFromFd() only knows the original.
    m->release = [surface](Memory &self) {
        if (self.mapping)
            munmap(self.mapping, self.size);
        NvBufSurfaceDestroy(surface);
    };
    trace("allocated NvBufSurface %ux%u fourcc=%#x %s pitch=%u size=%zu fd=%d", width, height,
          fourcc, block_linear ? "block-linear" : "pitch-linear", m->stride, m->size, m->fd);
    return m;
}
void wrap_nvsurface(Memory &memory) {
    if (memory.nvsurface || memory.fd < 0)
        return;
    bool rgb = is_rgb(memory.fourcc);
    NvBufSurfaceMapParams map{};
    map.num_planes = rgb ? 1 : 2;
    map.totalSize = uint32_t(memory.size);
    map.memType = NVBUF_MEM_SURFACE_ARRAY;
    map.layout = NVBUF_LAYOUT_PITCH;
    map.colorFormat = memory.fourcc == VA_FOURCC_P010 ? NVBUF_COLOR_FORMAT_NV12_10LE
                      : is_bgra_order(memory.fourcc)  ? NVBUF_COLOR_FORMAT_BGRA
                      : memory.fourcc == VA_FOURCC_RGBA ? NVBUF_COLOR_FORMAT_RGBA
                                                        : NVBUF_COLOR_FORMAT_NV12;
    map.chromaSubsampling = NVBUFSURFACE_CHROMA_SUBSAMPLING_PARAMS_DEFAULT;
    unsigned bytes = rgb ? 4 : memory.fourcc == VA_FOURCC_P010 ? 2 : 1;
    map.planes[0].width = memory.width;
    map.planes[0].height = memory.height;
    map.planes[0].pitch = memory.stride;
    map.planes[0].offset = memory.data_offset;
    map.planes[0].psize = rgb ? uint32_t(memory.size) - memory.data_offset
                              : uint32_t(memory.chroma()) - memory.data_offset;
    if (!rgb) {
        map.planes[1].width = (memory.width + 1) / 2;
        map.planes[1].height = (memory.height + 1) / 2;
        map.planes[1].pitch = memory.stride;
        map.planes[1].offset = uint32_t(memory.chroma());
        map.planes[1].psize = uint32_t(memory.size - memory.chroma());
    }
    (void)bytes;
    int fd = fcntl(memory.fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return;
    map.fd = uint64_t(fd);
    // libnvbufsurface prints import failures to stdout; keep them off it.
    std::fflush(stdout);
    int saved = dup(STDOUT_FILENO), null = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (saved >= 0 && null >= 0)
        dup2(null, STDOUT_FILENO);
    NvBufSurface *surface = nullptr;
    int result = NvBufSurfaceImport(&surface, &map);
    std::fflush(stdout);
    if (saved >= 0) {
        dup2(saved, STDOUT_FILENO);
        close(saved);
    }
    if (null >= 0)
        close(null);
    if (result || !surface) {
        close(fd);
        trace("imported DMA-BUF is not an NvBufSurface; VIC cannot write it");
        return;
    }
    surface->numFilled = 1;
    memory.nvsurface = surface;
    memory.release = [surface](Memory &self) {
        if (self.mapping)
            munmap(self.mapping, self.size);
        NvBufSurfaceDestroy(surface);
        if (self.fd >= 0)
            close(self.fd);
    };
    trace("wrapped imported DMA-BUF %ux%u fourcc=%#x pitch=%u as NvBufSurface", memory.width,
          memory.height, memory.fourcc, memory.stride);
}
void vic_session() {
    // Session parameters are per thread; VA calls may arrive on any thread.
    thread_local bool session = false;
    if (session)
        return;
    NvBufSurfTransformConfigParams config{};
    config.compute_mode = NvBufSurfTransformCompute_VIC;
    check(NvBufSurfTransformSetSessionParams(&config) == NvBufSurfTransformError_Success,
          "VIC session setup failed");
    session = true;
}
bool transform_surface(Memory &destination, const Memory &source) {
    auto *src = static_cast<NvBufSurface *>(source.nvsurface);
    auto *dst = static_cast<NvBufSurface *>(destination.nvsurface);
    if (!src || !dst)
        return false; // Foreign storage, such as a client-imported DMA-BUF.
    vic_session();
    // Same-size region: a layout (block-linear to pitch-linear) copy, no scaling.
    unsigned width = std::min(source.width, destination.width);
    unsigned height = std::min(source.height, destination.height);
    NvBufSurfTransformRect rect{0, 0, width, height};
    NvBufSurfTransformParams params{};
    params.transform_flag =
        NVBUFSURF_TRANSFORM_FILTER | NVBUFSURF_TRANSFORM_CROP_SRC | NVBUFSURF_TRANSFORM_CROP_DST;
    params.transform_filter = NvBufSurfTransformInter_Nearest;
    params.src_rect = &rect;
    params.dst_rect = &rect;
    check(NvBufSurfTransform(src, dst, &params) == NvBufSurfTransformError_Success,
          "NvBufSurfTransform failed", VA_STATUS_ERROR_DECODING_ERROR);
    return true;
}
std::shared_ptr<Memory> allocate_surface(int render_fd, unsigned width, unsigned height,
                                         unsigned fourcc) {
    (void)render_fd;
    return allocate_nvsurface(width, height, fourcc);
}

// Clock boost: tegra-video-boost raises the NVDEC/VIC minimum clock while it
// receives pings. The socket is connected at driver initialization, before a
// client such as Chromium's GPU process enters its sandbox; sending on it later
// is allowed there. Without the service, pings are silently dropped.
namespace {
int boost_fd = -1;
}
void boost_connect() {
    if (boost_fd >= 0 || std::getenv("TEGRA_VAAPI_NO_BOOST"))
        return;
    const char *path = std::getenv("TEGRA_VIDEO_BOOST_SOCKET");
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::snprintf(address.sun_path, sizeof(address.sun_path), "%s",
                  path ? path : "/run/tegra-video-boost/socket");
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return;
    if (connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address))) {
        trace("clock boost service unavailable at %s", address.sun_path);
        close(fd);
        return;
    }
    boost_fd = fd;
}
void boost_ping() {
    static std::atomic<int64_t> last{0};
    if (boost_fd < 0)
        return;
    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
    int64_t previous = last.load();
    if (now - previous < 500 || !last.compare_exchange_strong(previous, now))
        return;
    char ping = 1;
    (void)send(boost_fd, &ping, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
}

// Encoding (NVENC) is not implemented on Tegra yet.
std::string find_encoder_device() {
    return {};
}
bool encoder_supports_main10(const std::string &) {
    return false;
}
struct Encoder::Impl {};
Encoder::Encoder(const std::string &, unsigned, unsigned, VAProfile, const EncodeSettings &,
                 const EncodePicture &, int) {
    throw Error(VA_STATUS_ERROR_UNIMPLEMENTED, "encoding is not implemented on Tegra");
}
Encoder::~Encoder() = default;
std::shared_ptr<EncodeTask> Encoder::encode(const EncodeSettings &, const EncodePicture &,
                                            const std::shared_ptr<Surface> &,
                                            const std::shared_ptr<Buffer> &) {
    throw Error(VA_STATUS_ERROR_UNIMPLEMENTED, "encoding is not implemented on Tegra");
}
bool Encoder::sync(const std::shared_ptr<EncodeTask> &, uint64_t) {
    return true;
}
void Encoder::refresh() {}
void Encoder::finish() {}
void render_encode_buffer(EncodeSettings &, EncodePicture &, const Buffer &) {
    throw Error(VA_STATUS_ERROR_UNIMPLEMENTED, "encoding is not implemented on Tegra");
}

} // namespace irisva
