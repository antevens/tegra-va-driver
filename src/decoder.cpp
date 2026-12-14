// SPDX-License-Identifier: MIT
//
// Stateful V4L2 decoder session on NVIDIA Jetson (Tegra) NVDEC.
//
// The Jetson decoder is reached through NVIDIA's libnvv4l2 (v4l2_open(),
// v4l2_ioctl(), ...), not a kernel V4L2 node, and it cannot be polled:
// readiness is discovered by non-blocking dequeue attempts, as NVIDIA's own
// samples do.
//
// NVDEC only writes block-linear CAPTURE buffers. They are private to the
// session; VIC converts each decoded picture into a pitch-linear NvBufSurface
// that becomes the VA surface's storage (or into storage a client imported).
//
// NVDEC normally returns H.264/HEVC pictures in display order and holds them
// for reordering, but a VA driver must complete each picture on its own (a
// client may wait on a picture right after submitting it). DISABLE_DPB makes
// NVDEC output in decode order; it still keeps its own reference pictures, so
// CAPTURE buffers can be recycled immediately. VP9 and AV1 (where DISABLE_DPB
// breaks decoding) are not reordered. As a safety net, if a client waits on a
// picture while nothing is submitted, the session is drained with an
// end-of-stream buffer and reopened on the next submission.
#include "internal.hpp"
#include "tegra.hpp"
#include <linux/videodev2.h>
#include <v4l2_nv_extensions.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <mutex>

namespace tegrava {
namespace {
constexpr unsigned OUTPUT = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
constexpr unsigned CAPTURE = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
constexpr unsigned OUTPUT_BUFFERS = 8;
// A client blocked on a picture with no new submission for this long is
// waiting for pictures NVDEC holds back: drain them.
constexpr auto STALL = std::chrono::milliseconds(100);
int call(int fd, unsigned long command, void *p) {
    int r;
    do {
        r = v4l2_ioctl(fd, command, p);
    } while (r < 0 && errno == EINTR);
    return r;
}
void checked(int fd, unsigned long command, void *p, const char *name) {
    if (call(fd, command, p) < 0)
        throw Error(VA_STATUS_ERROR_OPERATION_FAILED, std::string(name) + ": " + strerror(errno));
}
// NVDEC's codec controls are only accepted as extended controls.
void control(int fd, unsigned id, int value, const char *name) {
    v4l2_ext_control c{};
    c.id = id;
    c.value = value;
    v4l2_ext_controls controls{};
    controls.count = 1;
    controls.controls = &c;
    checked(fd, VIDIOC_S_EXT_CTRLS, &controls, name);
}
struct QueueBuffer {
    v4l2_plane planes[VIDEO_MAX_PLANES]{};
    v4l2_buffer buffer{};
    QueueBuffer(unsigned type, unsigned memory, unsigned num_planes, unsigned index = 0) {
        buffer.type = type;
        buffer.index = index;
        buffer.memory = memory;
        buffer.length = num_planes;
        buffer.m.planes = planes;
    }
};
bool expired(std::chrono::steady_clock::time_point start) {
    return std::chrono::steady_clock::now() - start > std::chrono::seconds(5);
}
// libnvv4l2 cannot be polled. Sleep briefly; callers retry their dequeues.
// NVIDIA's DEVICE_POLL control is no substitute: libtegrav4l2 holds its
// per-fd lock for the whole call, so it blocks submissions from other
// threads and the SET_POLL_INTERRUPT meant to end it (r36.5).
void idle(int timeout_ms) {
    if (timeout_ms > 0)
        usleep(1000);
}
uint64_t token_of(const v4l2_buffer &b) {
    return uint64_t(b.timestamp.tv_sec) * 1000000 + b.timestamp.tv_usec;
}
// libnvv4l2 prints "Opening in O_NONBLOCKING MODE" to stdout on every open,
// which corrupts clients that write media to stdout (ffmpeg ... -). Divert
// stdout around the call. Output another thread writes in this window is lost.
int open_quietly(const char *path) {
    std::fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    int null = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (saved >= 0 && null >= 0)
        dup2(null, STDOUT_FILENO);
    int fd = v4l2_open(path, O_RDWR | O_NONBLOCK);
    std::fflush(stdout);
    if (fd >= 0)
        fix_nvvideo_av1_context_ring();
    if (saved >= 0) {
        dup2(saved, STDOUT_FILENO);
        close(saved);
    }
    if (null >= 0)
        close(null);
    return fd;
}
} // namespace
Memory::~Memory() {
    // Release device imports while their backing storage is still alive.
    if (release) {
        release(*this);
        return;
    }
    if (mapping)
        munmap(mapping, size);
    if (fd >= 0)
        close(fd);
}
uint8_t *Memory::map() {
    if (!mapping) {
        void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        check(p != MAP_FAILED, "mmap DMA-BUF failed");
        mapping = p;
    }
    return static_cast<uint8_t *>(mapping);
}
std::string find_device(bool &av1) {
    std::vector<std::string> paths;
    if (const char *p = std::getenv("TEGRA_VAAPI_DEVICE"))
        paths.push_back(p);
    else
        paths = {"/dev/nvhost-nvdec", "/dev/v4l2-nvdec"};
    for (const auto &path : paths) {
        if (access(path.c_str(), F_OK))
            continue;
        int fd = open_quietly(path.c_str());
        if (fd < 0)
            continue;
        v4l2_capability cap{};
        bool match = false, has_av1 = false;
        if (!call(fd, VIDIOC_QUERYCAP, &cap)) {
            unsigned caps =
                cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities;
            if (caps & V4L2_CAP_VIDEO_M2M_MPLANE) {
                v4l2_fmtdesc fmt{};
                fmt.type = OUTPUT;
                while (!call(fd, VIDIOC_ENUM_FMT, &fmt)) {
                    if (fmt.pixelformat == V4L2_PIX_FMT_H264)
                        match = true;
                    if (fmt.pixelformat == V4L2_PIX_FMT_AV1)
                        has_av1 = true;
                    ++fmt.index;
                }
            }
            trace("probe %s h264=%d av1=%d", path.c_str(), match, has_av1);
        }
        v4l2_close(fd);
        if (match) {
            av1 = has_av1;
            return path;
        }
    }
    throw Error(VA_STATUS_ERROR_OPERATION_FAILED, "no Tegra NVDEC V4L2 decoder found");
}
// TEGRA_VAAPI_DUMP: every session's reconstructed bitstream, appended to
// <path>.<pid>. Opened at driver initialization, because a client sandbox
// (Chromium's GPU process) may forbid opening files later.
namespace {
FILE *dump_file;
std::mutex dump_mutex;
} // namespace
long trace_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return long(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}
long trace_tid() {
    return long(gettid());
}
void dump_open() {
    const char *path = std::getenv("TEGRA_VAAPI_DUMP");
    std::lock_guard<std::mutex> lock(dump_mutex);
    if (!path || dump_file)
        return;
    std::string name = std::string(path) + "." + std::to_string(getpid());
    dump_file = fopen(name.c_str(), "ab");
    trace("dumping bitstreams to %s%s", name.c_str(), dump_file ? "" : " (open failed)");
}
void dump_write(const std::vector<uint8_t> &bytes) {
    std::lock_guard<std::mutex> lock(dump_mutex);
    if (!dump_file)
        return;
    fwrite(bytes.data(), 1, bytes.size(), dump_file);
    fflush(dump_file);
}
Decoder::Decoder(const std::string &device, unsigned width, unsigned height, unsigned surfaces,
                 VAProfile profile, unsigned rt_format, int render_fd)
    : render_fd_(render_fd), device_(device), profile_(profile), width_(width), height_(height),
      preferred_pool_size_(std::min(64u, std::max(16u, surfaces + 4))),
      fourcc_(rt_format == VA_RT_FORMAT_YUV420_10 ? VA_FOURCC_P010 : VA_FOURCC_NV12),
      last_submit_(std::chrono::steady_clock::now()), copier_(render_fd) {
    open_session();
}
Decoder::~Decoder() {
    if (direct_)
        trace("direct decoding: %llu pictures decoded in place, %llu copied",
              (unsigned long long)direct_hits_, (unsigned long long)direct_copies_);
    fail(VA_STATUS_ERROR_DECODING_ERROR);
}
void Decoder::open_session() {
    fd_ = open_quietly(device_.c_str());
    check(fd_ >= 0, "open Tegra decoder");
    try {
        v4l2_event_subscription sub{};
        sub.type = V4L2_EVENT_RESOLUTION_CHANGE;
        checked(fd_, VIDIOC_SUBSCRIBE_EVENT, &sub, "SUBSCRIBE RESOLUTION_CHANGE");
        v4l2_format fmt{};
        fmt.type = OUTPUT;
        fmt.fmt.pix_mp.width = width_;
        fmt.fmt.pix_mp.height = height_;
        fmt.fmt.pix_mp.pixelformat = is_av1(profile_)    ? V4L2_PIX_FMT_AV1
                                     : is_vp9(profile_)  ? V4L2_PIX_FMT_VP9
                                     : is_hevc(profile_) ? V4L2_PIX_FMT_H265
                                                         : V4L2_PIX_FMT_H264;
        unsigned codec = fmt.fmt.pix_mp.pixelformat;
        fmt.fmt.pix_mp.num_planes = 1;
        // One compressed picture per OUTPUT buffer; size for a worst-case intra picture.
        fmt.fmt.pix_mp.plane_fmt[0].sizeimage =
            std::max<unsigned>(4u << 20, std::min<unsigned>(width_ * height_, 32u << 20));
        checked(fd_, VIDIOC_S_FMT, &fmt, "S_FMT OUTPUT");
        check(fmt.fmt.pix_mp.pixelformat == codec, "NVDEC does not support the requested codec");
        if (is_h264(profile_) || is_hevc(profile_)) {
            // DISABLE_DPB requires both formats set and precedes REQBUFS.
            v4l2_format capture{};
            capture.type = CAPTURE;
            capture.fmt.pix_mp.width = width_;
            capture.fmt.pix_mp.height = height_;
            capture.fmt.pix_mp.pixelformat =
                fourcc_ == VA_FOURCC_P010 ? V4L2_PIX_FMT_P010M : V4L2_PIX_FMT_NV12M;
            capture.fmt.pix_mp.num_planes = 2;
            checked(fd_, VIDIOC_S_FMT, &capture, "S_FMT CAPTURE (early)");
            control(fd_, V4L2_CID_MPEG_VIDEO_DISABLE_DPB, 1, "S_CTRL DISABLE_DPB");
        }
        // VA-API submits whole pictures (all slices) per buffer.
        control(fd_, V4L2_CID_MPEG_VIDEO_DISABLE_COMPLETE_FRAME_INPUT, 0,
                "S_CTRL DISABLE_COMPLETE_FRAME_INPUT");
        if (!std::getenv("TEGRA_VAAPI_NO_MAX_PERF"))
            control(fd_, V4L2_CID_MPEG_VIDEO_MAX_PERFORMANCE, 1, "S_CTRL MAX_PERFORMANCE");
        allocate_output(OUTPUT_BUFFERS);
        unsigned type = OUTPUT;
        checked(fd_, VIDIOC_STREAMON, &type, "STREAMON OUTPUT");
        output_on_ = true;
        last_ = drained_ = capture_on_ = source_change_ = false;
        direct_candidate_ = zero_copy() && (is_h264(profile_) || is_hevc(profile_));
        direct_ = false;
        trace("NVDEC session %s %ux%u output-buffers=%zu", device_.c_str(), width_, height_,
              output_.size());
    } catch (...) {
        close_session();
        throw;
    }
}
void Decoder::close_session() {
    if (fd_ >= 0)
        trace("NVDEC session %ux%u fd=%d closing (%zu CAPTURE buffers)", width_, height_, fd_,
              capture_.size());
    if (fd_ >= 0) {
        unsigned type = OUTPUT;
        if (output_on_)
            call(fd_, VIDIOC_STREAMOFF, &type);
        type = CAPTURE;
        if (capture_on_)
            call(fd_, VIDIOC_STREAMOFF, &type);
    }
    // OUTPUT mappings and block-linear CAPTURE buffers belong to the session;
    // pitch-linear frames and surface storage bound to CAPTURE slots are
    // independent and may outlive it (STREAMOFF returned them).
    for (auto &m : capture_)
        if (m)
            m->queued = false;
    output_.clear();
    if (fd_ >= 0) {
        // Free both queues before the CAPTURE storage goes away. Without this
        // libnvv4l2 keeps each session's buffer mappings (about 50 MB per
        // session at 4K) until the process exits; after a few dozen sessions,
        // as a browser switching streams accumulates, NVDEC can no longer pin
        // new buffers ("failed to PinTarget Surface") and pictures break.
        for (unsigned queue : {unsigned(OUTPUT), unsigned(CAPTURE)}) {
            v4l2_requestbuffers req{};
            req.type = queue;
            req.memory = queue == OUTPUT ? V4L2_MEMORY_MMAP : V4L2_MEMORY_DMABUF;
            req.count = 0;
            call(fd_, VIDIOC_REQBUFS, &req);
        }
    }
    capture_.clear();
    private_.clear();
    if (fd_ >= 0) {
        v4l2_close(fd_);
        trace("NVDEC session %ux%u closed", width_, height_);
    }
    fd_ = -1;
    output_on_ = capture_on_ = source_change_ = false;
}
void Decoder::fail(VAStatus status) {
    failure_ = status;
    close_session();
    for (auto &[token, surface] : pending_) {
        surface->status = status;
        surface->pending = false;
    }
    pending_.clear();
    frames_.clear(); // Frames still held by surfaces stay alive with them.
}
void Decoder::allocate_output(unsigned count) {
    v4l2_requestbuffers req{};
    req.type = OUTPUT;
    req.memory = V4L2_MEMORY_MMAP;
    req.count = count;
    checked(fd_, VIDIOC_REQBUFS, &req, "REQBUFS OUTPUT");
    check(req.count > 0 && req.count <= 64, "invalid allocated buffer count");
    for (unsigned i = 0; i < req.count; ++i) {
        QueueBuffer q(OUTPUT, V4L2_MEMORY_MMAP, 1, i);
        checked(fd_, VIDIOC_QUERYBUF, &q.buffer, "QUERYBUF OUTPUT");
        auto m = std::make_shared<Memory>();
        m->origin = MemoryOrigin::Session;
        m->index = i;
        m->size = q.planes[0].length;
        // As in NVIDIA's NvV4l2ElementPlane: export the buffer, then mmap the fd.
        v4l2_exportbuffer exp{};
        exp.type = OUTPUT;
        exp.index = i;
        checked(fd_, VIDIOC_EXPBUF, &exp, "EXPBUF OUTPUT");
        m->fd = exp.fd;
        output_.push_back(m); // Closes the fd if mapping fails.
        void *p = mmap(nullptr, m->size, PROT_READ | PROT_WRITE, MAP_SHARED, m->fd,
                       q.planes[0].m.mem_offset);
        check(p != MAP_FAILED, "mmap OUTPUT");
        m->mapping = p;
    }
}
void Decoder::configure_capture() {
    check(!capture_on_, "in-context dynamic resolution change not yet implemented",
          VA_STATUS_ERROR_UNIMPLEMENTED);
    v4l2_format fmt{};
    fmt.type = CAPTURE;
    checked(fd_, VIDIOC_G_FMT, &fmt, "G_FMT CAPTURE");
    unsigned pixel_format = fmt.fmt.pix_mp.pixelformat;
    unsigned fourcc = pixel_format == V4L2_PIX_FMT_P010M ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    check(pixel_format == V4L2_PIX_FMT_NV12M || pixel_format == V4L2_PIX_FMT_P010M,
          "unsupported NVDEC CAPTURE format", VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    check(fourcc == fourcc_, "stream bit depth does not match the VA surfaces",
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    unsigned width = fmt.fmt.pix_mp.width, height = fmt.fmt.pix_mp.height;
    v4l2_control minimum{};
    minimum.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
    checked(fd_, VIDIOC_G_CTRL, &minimum, "G_CTRL minimum capture buffers");
    // NVDEC writes block-linear buffers private to this session; VIC converts
    // each picture into a pitch-linear frame for the client, and the CAPTURE
    // buffer returns to the decoder. NVDEC keeps reference pictures in these
    // buffers and skips a queued buffer whose picture it still references.
    auto first = allocate_nvsurface(width, height, fourcc, true);
    frame_width_ = width;
    frame_height_ = height;
    direct_ = direct_candidate_ && !pending_.empty() && direct_target(*pending_.begin()->second);
    if (direct_)
        trace("direct decoding into exported surfaces");
    unsigned count = capture_pool_size(std::max(1, minimum.value) + 4,
                                       std::max(1, minimum.value), first->size);
    trace("CAPTURE pool target=%u decoder-min=%d bytes-per-buffer=%zu", count, minimum.value,
          first->size);
    checked(fd_, VIDIOC_S_FMT, &fmt, "S_FMT CAPTURE");
    num_capture_planes_ = fmt.fmt.pix_mp.num_planes;
    check(num_capture_planes_ >= 1 && num_capture_planes_ <= 2, "unsupported CAPTURE planes");
    v4l2_requestbuffers req{};
    req.type = CAPTURE;
    req.memory = V4L2_MEMORY_DMABUF;
    // Direct decoding gives every surface buffer its own slot: request them all.
    req.count = direct_ ? 64 : count;
    checked(fd_, VIDIOC_REQBUFS, &req, "REQBUFS CAPTURE");
    check(req.count >= count && req.count <= 64, "CAPTURE pool too small",
          VA_STATUS_ERROR_ALLOCATION_FAILED);
    slot_count_ = req.count;
    slots_.clear();
    frame_width_ = width;
    frame_height_ = height;
    for (unsigned i = 0; i < (direct_ ? count : req.count); ++i) {
        auto m = i ? allocate_nvsurface(width, height, fourcc, true) : first;
        m->origin = MemoryOrigin::Session;
        m->index = i;
        capture_.push_back(m);
    }
    if (direct_) {
        // Pictures submitted before CAPTURE existed decode into private buffers;
        // later ones each queue their own target as they are submitted.
        private_ = capture_;
        for (unsigned i = 0; i < private_.size(); ++i)
            slots_[private_[i].get()] = i;
        capture_.resize(slot_count_);
        for (size_t i = 0; i < pending_.size(); ++i)
            queue_capture(free_private());
    } else {
        requeue();
    }
    unsigned type = CAPTURE;
    checked(fd_, VIDIOC_STREAMON, &type, "STREAMON CAPTURE");
    capture_on_ = true;
    source_change_ = false;
    trace("CAPTURE %ux%u %s block-linear count=%zu", width, height,
          fourcc == VA_FOURCC_P010 ? "P010" : "NV12", capture_.size());
}
std::shared_ptr<Memory> Decoder::acquire_frame() {
    // Reuse a frame of the current size that no VA surface or mapping holds.
    for (auto &f : frames_)
        if (f.use_count() == 1 && f->width == frame_width_ && f->height == frame_height_)
            return f;
    frames_.erase(std::remove_if(frames_.begin(), frames_.end(),
                                 [](const std::shared_ptr<Memory> &f) {
                                     return f.use_count() == 1;
                                 }),
                  frames_.end());
    check(frames_.size() < 128, "too many decoded pictures held by the client",
          VA_STATUS_ERROR_ALLOCATION_FAILED);
    auto f = allocate_nvsurface(frame_width_, frame_height_, fourcc_);
    frames_.push_back(f);
    trace("frame pool grown to %zu", frames_.size());
    return f;
}
bool Decoder::direct_target(const Surface &surface) const {
    const auto &m = surface.memory;
    return surface.persistent_export && m && m->block_linear &&
           m->origin == MemoryOrigin::NvSurface && !m->queued && m->fourcc == fourcc_ &&
           m->width == frame_width_ && m->height == frame_height_;
}
std::shared_ptr<Memory> Decoder::free_private() {
    // NVDEC keeps reference pictures in CAPTURE buffers and will not write a
    // buffer whose picture it still references; with one buffer queued it
    // would stall. Take the least recently used buffer (private_ is kept in
    // that order): it held a picture many private decodes ago.
    for (auto it = private_.begin(); it != private_.end(); ++it)
        if (!(*it)->queued) {
            auto m = *it;
            private_.erase(it);
            private_.push_back(m);
            return m;
        }
    auto m = allocate_nvsurface(frame_width_, frame_height_, fourcc_, true);
    m->origin = MemoryOrigin::Session;
    private_.push_back(m);
    trace("direct decoding: private CAPTURE buffers grown to %zu", private_.size());
    return m;
}
void Decoder::queue_capture(const std::shared_ptr<Memory> &memory) {
    auto found = slots_.find(memory.get());
    unsigned index;
    if (found != slots_.end()) {
        index = found->second;
    } else {
        // A new buffer takes an unused slot, or the slot of a buffer nothing
        // else holds any more (a destroyed surface's).
        index = 0;
        while (index < capture_.size() && capture_[index] &&
               (capture_[index]->queued || capture_[index].use_count() > 1 ||
                capture_[index]->origin == MemoryOrigin::Session))
            ++index;
        check(index < capture_.size(), "no free CAPTURE slot", VA_STATUS_ERROR_ALLOCATION_FAILED);
        if (capture_[index])
            slots_.erase(capture_[index].get());
        slots_[memory.get()] = index;
    }
    check(!memory->queued, "CAPTURE buffer already queued");
    QueueBuffer q(CAPTURE, V4L2_MEMORY_DMABUF, num_capture_planes_, index);
    for (unsigned i = 0; i < num_capture_planes_; ++i)
        q.planes[i].m.fd = memory->fd;
    checked(fd_, VIDIOC_QBUF, &q.buffer, "QBUF CAPTURE");
    capture_[index] = memory;
    memory->queued = true;
    trace("queued CAPTURE slot=%u %s", index,
          memory->origin == MemoryOrigin::Session ? "private" : "surface");
}
void Decoder::requeue() {
    if (last_ || (direct_ && capture_on_))
        return; // Direct decoding queues CAPTURE buffers as pictures are submitted.
    for (auto &m : capture_) {
        if (m->queued || m.use_count() != 1)
            continue;
        QueueBuffer q(CAPTURE, V4L2_MEMORY_DMABUF, num_capture_planes_, m->index);
        for (unsigned i = 0; i < num_capture_planes_; ++i)
            q.planes[i].m.fd = m->fd;
        checked(fd_, VIDIOC_QBUF, &q.buffer, "QBUF CAPTURE");
        m->queued = true;
    }
}
void Decoder::recover_picture(uint64_t token) {
    auto it = pending_.find(token);
    if (it == pending_.end())
        return; // The other queue may already have completed this picture.
    auto surface = it->second;
    surface->status = VA_STATUS_ERROR_DECODING_ERROR;
    try {
        // Replace only the client-visible image, keeping previously
        // exported/imported storage.
        auto memory = surface->persistent_export
                          ? surface->memory
                          : allocate_surface(render_fd_, surface->width, surface->height, fourcc_);
        check(bool(memory), "persistent surface lost its storage");
        if (memory->block_linear) {
            auto linear = allocate_nvsurface(memory->width, memory->height, memory->fourcc);
            fill_neutral_surface(*linear, surface->width, surface->height);
            check(transform_surface(*memory, *linear), "VIC layout conversion failed");
        } else {
            fill_neutral_surface(*memory, surface->width, surface->height);
        }
        surface->memory = memory;
        surface->status = VA_STATUS_SUCCESS;
        std::fprintf(stderr, "tegra-vaapi: replaced damaged picture token=%llu with neutral gray\n",
                     (unsigned long long)token);
    } catch (const Error &e) {
        surface->status = e.status;
    } catch (const std::bad_alloc &) {
        surface->status = VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    surface->pending = false;
    pending_.erase(it);
    trace("completed damaged token=%llu status=%#x", (unsigned long long)token,
          unsigned(surface->status));
}
void Decoder::complete(std::map<uint64_t, std::shared_ptr<Surface>>::iterator it,
                       const std::shared_ptr<Memory> &capture) {
    auto token = it->first;
    auto surface = it->second;
    surface->status = VA_STATUS_SUCCESS;
    auto convert_start = std::chrono::steady_clock::now();
    try {
        if (surface->persistent_export) {
            // Keep the fd/offset/pitch which the client already imported.
            // VIC writes it directly unless it is foreign (non-NvBufSurface).
            check(bool(surface->memory), "persistent export lost its storage");
            if (surface->memory == capture) {
                ++direct_hits_; // NVDEC decoded straight into the surface.
            } else if (direct_ && capture->origin != MemoryOrigin::Session) {
                ++direct_copies_;
                trace("direct decoding: token=%llu landed in another surface's buffer",
                      (unsigned long long)token);
                check(transform_surface(*surface->memory, *capture), "VIC transform failed");
            } else if (!transform_surface(*surface->memory, *capture)) {
                auto frame = acquire_frame();
                check(transform_surface(*frame, *capture), "VIC transform failed");
                copier_.copy(surface->memory, frame, surface->width, surface->height);
            }
        } else {
            auto frame = acquire_frame();
            check(transform_surface(*frame, *capture), "VIC transform failed");
            surface->memory = frame;
        }
    } catch (const Error &e) {
        surface->status = e.status;
        surface->pending = false;
        pending_.erase(it);
        throw;
    }
    surface->pending = false;
    pending_.erase(it);
    if (debug()) {
        auto now = std::chrono::steady_clock::now();
        auto us = [&](std::chrono::steady_clock::time_point t) {
            return (long long)std::chrono::duration_cast<std::chrono::microseconds>(now - t).count();
        };
        auto t = submitted_.find(token);
        trace("decoded token=%llu capture=%u latency-us=%lld vic-us=%lld", (unsigned long long)token,
              capture->index, t == submitted_.end() ? -1LL : us(t->second), us(convert_start));
        if (t != submitted_.end())
            submitted_.erase(t);
    }
}
void Decoder::pump(int timeout_ms) {
    check(failure_ == VA_STATUS_SUCCESS, "decoder session has failed", failure_);
    if (fd_ < 0)
        return; // Drained; reopened on the next submission.
    requeue();
    idle(timeout_ms);
    for (;;) {
        v4l2_event event{};
        if (call(fd_, VIDIOC_DQEVENT, &event) < 0) {
            check(errno == EAGAIN || errno == ENOENT, "DQEVENT failed");
            break;
        }
        if (event.type == V4L2_EVENT_RESOLUTION_CHANGE)
            source_change_ = true;
    }
    if (source_change_ && !capture_on_) {
        try {
            configure_capture();
        } catch (const Error &e) {
            // STREAMON failure can leave the session unusable. Close it and
            // complete pending surfaces instead of retrying S_FMT forever.
            fail(e.status);
            throw;
        } catch (...) {
            fail(VA_STATUS_ERROR_ALLOCATION_FAILED);
            throw;
        }
    }
    for (;;) {
        QueueBuffer q(OUTPUT, V4L2_MEMORY_MMAP, 1);
        if (call(fd_, VIDIOC_DQBUF, &q.buffer) < 0) {
            check(errno == EAGAIN, "DQBUF OUTPUT failed");
            break;
        }
        check(q.buffer.index < output_.size(), "invalid OUTPUT index");
        output_[q.buffer.index]->queued = false;
        if (q.buffer.flags & V4L2_BUF_FLAG_ERROR)
            recover_picture(token_of(q.buffer));
    }
    if (!capture_on_ || last_)
        return;
    for (;;) {
        QueueBuffer q(CAPTURE, V4L2_MEMORY_DMABUF, num_capture_planes_);
        if (call(fd_, VIDIOC_DQBUF, &q.buffer) < 0) {
            check(errno == EAGAIN || errno == EPIPE, "DQBUF CAPTURE failed");
            // NVDEC reports end of stream on the failed dequeue's flags.
            if (drained_ && (q.buffer.flags & V4L2_BUF_FLAG_LAST))
                last_ = true;
            break;
        }
        check(q.buffer.index < capture_.size(), "invalid CAPTURE index");
        auto m = capture_[q.buffer.index];
        m->queued = false;
        bool empty = !q.planes[0].bytesused;
        uint64_t token = token_of(q.buffer);
        trace("CAPTURE index=%u ts=%llu flags=%x", q.buffer.index, (unsigned long long)token,
              q.buffer.flags);
        if (!empty || (q.buffer.flags & V4L2_BUF_FLAG_ERROR)) {
            auto it = pending_.find(token);
            if (it == pending_.end() && !pending_.empty()) {
                trace("CAPTURE timestamp %llu unmatched; completing the oldest picture",
                      (unsigned long long)token);
                it = pending_.begin();
            }
            if (it == pending_.end())
                trace("discarding unmatched output");
            else if (q.buffer.flags & V4L2_BUF_FLAG_ERROR)
                recover_picture(it->first);
            else
                complete(it, m);
        }
        if ((q.buffer.flags & V4L2_BUF_FLAG_LAST) || (drained_ && empty)) {
            last_ = true;
            break;
        }
    }
    check(!source_change_, "in-context dynamic resolution change not yet implemented",
          VA_STATUS_ERROR_UNIMPLEMENTED);
}
void Decoder::drain() {
    // Caller holds mutex_. Queue an empty OUTPUT buffer (end of stream) so
    // NVDEC releases every picture it holds, then reopen on the next submit.
    if (drained_ || fd_ < 0 || !capture_on_)
        return;
    trace("draining: client is waiting on pictures NVDEC holds (pending=%zu)", pending_.size());
    auto start = std::chrono::steady_clock::now();
    std::shared_ptr<Memory> slot;
    while (!slot) {
        for (auto &m : output_)
            if (!m->queued) {
                slot = m;
                break;
            }
        if (slot)
            break;
        check(!expired(start), "OUTPUT queue timeout", VA_STATUS_ERROR_TIMEDOUT);
        pump(1);
    }
    if (direct_)
        queue_capture(free_private());
    QueueBuffer q(OUTPUT, V4L2_MEMORY_MMAP, 1, slot->index);
    q.planes[0].bytesused = 0;
    checked(fd_, VIDIOC_QBUF, &q.buffer, "QBUF OUTPUT (end of stream)");
    slot->queued = true;
    drained_ = true;
    while (!last_ && !pending_.empty()) {
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2))
            break;
        pump(1);
    }
    // Pictures NVDEC never returned (for example, dropped as undecodable).
    while (!pending_.empty())
        recover_picture(pending_.begin()->first);
    close_session();
    trace("drained");
}
void Decoder::submit(const std::vector<uint8_t> &bytes, const std::shared_ptr<Surface> &surface,
                     bool keyframe) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) {
        check(failure_ == VA_STATUS_SUCCESS, "decoder session has failed", failure_);
        trace("reopening NVDEC session after drain");
        open_session();
    }
    // VLC allocates its renderer pool before creating the FFmpeg context,
    // which can pass zero render targets to VA. Preserve the allocation hint
    // on each surface as a preference, subject to the CAPTURE memory budget.
    if (!capture_on_)
        preferred_pool_size_ =
            std::min(64u, std::max(preferred_pool_size_, surface->allocation_count + 4));
    pump(0);
    auto start = std::chrono::steady_clock::now();
    std::shared_ptr<Memory> slot;
    while (!slot) {
        for (auto &m : output_)
            if (!m->queued) {
                slot = m;
                break;
            }
        if (slot)
            break;
        check(!expired(start), "OUTPUT queue timeout", VA_STATUS_ERROR_TIMEDOUT);
        pump(1);
    }
    check(!bytes.empty() && bytes.size() <= slot->size, "compressed picture too large",
          VA_STATUS_ERROR_INVALID_BUFFER);
    std::memcpy(slot->mapping, bytes.data(), bytes.size());
    dump_write(bytes);
    if (direct_ && capture_on_ && !last_) {
        // After a seek the client may reuse, for the keyframe, a surface whose
        // previous picture NVDEC still holds as a reference until it has
        // decoded that keyframe; NVDEC then never writes the buffer. Decode
        // keyframes into private storage and copy them instead.
        bool target = !keyframe && direct_target(*surface);
        if (!target && !keyframe && surface->memory)
            trace("direct decoding: surface not writable in place (persistent=%d tiled=%d "
                  "queued=%d %ux%u)",
                  surface->persistent_export, surface->memory->block_linear,
                  surface->memory->queued, surface->memory->width, surface->memory->height);
        queue_capture(target ? surface->memory : free_private());
    }
    uint64_t token = next_token_;
    QueueBuffer q(OUTPUT, V4L2_MEMORY_MMAP, 1, slot->index);
    q.planes[0].bytesused = bytes.size();
    q.buffer.timestamp.tv_sec = token / 1000000;
    q.buffer.timestamp.tv_usec = token % 1000000;
    checked(fd_, VIDIOC_QBUF, &q.buffer, "QBUF OUTPUT");
    ++next_token_;
    slot->queued = true;
    surface->pending = true;
    surface->token = token;
    surface->status = VA_STATUS_SUCCESS;
    boost_ping();
    pending_[token] = surface;
    if (debug())
        submitted_[token] = std::chrono::steady_clock::now();
    last_submit_ = std::chrono::steady_clock::now();
    trace("submit token=%llu bytes=%zu", (unsigned long long)token, bytes.size());
    if (!capture_on_) {
        try {
            while (!capture_on_) {
                check(!expired(start), "initial RESOLUTION_CHANGE timeout",
                      VA_STATUS_ERROR_TIMEDOUT);
                pump(1);
            }
        } catch (const Error &e) {
            fail(e.status);
            throw;
        }
    }
}
void Decoder::refresh() {
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (lock.owns_lock() && failure_ == VA_STATUS_SUCCESS)
        pump(0);
}
void Decoder::finish() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (failure_ != VA_STATUS_SUCCESS)
        return;
    auto start = std::chrono::steady_clock::now();
    while (!pending_.empty()) {
        check(!expired(start), "pending pictures at context destruction", VA_STATUS_ERROR_TIMEDOUT);
        pump(1);
        if (!pending_.empty() && std::chrono::steady_clock::now() - start > STALL)
            drain();
    }
}
void Decoder::sync(const std::shared_ptr<Surface> &surface) {
    std::unique_lock<std::mutex> lock(mutex_);
    pump(0);
    auto start = std::chrono::steady_clock::now();
    while (surface->pending) {
        auto now = std::chrono::steady_clock::now();
        if (now - start > std::chrono::seconds(5)) {
            trace("sync timeout token=%llu pending=%zu capture=%zu",
                  (unsigned long long)surface->token, pending_.size(), capture_.size());
            throw Error(VA_STATUS_ERROR_TIMEDOUT, "surface sync timeout");
        }
        // Nothing submitted while the client waits: NVDEC is holding the
        // picture back for display order and needs a drain to release it.
        if (now - start > STALL && now - last_submit_ > STALL)
            drain();
        if (!surface->pending)
            break;
        lock.unlock();
        idle(1);
        lock.lock();
        pump(0);
    }
    if (surface->status != VA_STATUS_SUCCESS)
        throw Error(surface->status, "surface decode failed");
}
} // namespace tegrava
