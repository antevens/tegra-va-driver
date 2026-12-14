// SPDX-License-Identifier: MIT
//
// Runtime fix for NVIDIA's AV1 entropy-context ring in libnvvideo.so
// (Jetson Linux r36.5.2).
//
// libnvvideo keeps the saved AV1 entropy contexts (CDFs) of reference frames
// in a ring of 48 buffers. After each reference-refreshing frame it copies
// the adapted CDFs into ring entry `counter`, points the refreshed reference
// slots at that entry, and advances counter = (counter + 1) % 48 without
// checking whether a reference slot still uses the next entry. A frame whose
// primary_ref_frame names a slot written 48 or more refreshing frames earlier
// therefore loads another frame's CDFs. NVDEC reports an MB syntax error and
// every later frame repeats the last good picture until the next keyframe.
// YouTube's late-2026 AV1 encodes do this every 30-60 seconds, because each
// GOP's alt-ref inherits the previous alt-ref's context about 50 frames back
// (tests/tegra/tools/av1_cdf_age.c reproduces it).
//
// The two places that advance the counter (in libnvvideo's AV1 picture
// setup) are redirected to small routines that pick the next entry that no
// reference slot uses, round-robin from the old counter as before. Nothing is
// changed on disk: the patch is applied in this process's memory, only if
// every instruction at both sites matches the known build. libnvv4l2 unloads
// libnvvideo when the last decoder device closes (the driver's probe at
// initialization does this), so the check runs at every device open and
// patches each fresh load. TEGRA_VAAPI_NVVIDEO_FIX=0 disables it.
#include "internal.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <link.h>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>

namespace tegrava {
namespace {

// Offsets in libnvvideo.so (r36.5.2, build ID 09ec456ade3cee946b8b034fd3e6c2bb98289257).
struct Site {
    uintptr_t check;           // first instruction compared
    uint32_t expect[10];       // original instructions from `check`
    uintptr_t patch;           // instruction replaced by a branch to the routine
    uintptr_t resume;          // where the routine branches back
};
// Site 1, new context initialised with defaults (primary_ref_frame none):
//   ldrb w1,[x19,#274]; mov/movk w0,#0xaaaaaaab; ldrb w4,[x19,#277]; add w1,w1,#1;
//   umull; lsr #37; add; sub (w1 % 48); strb w0,[x19,#274]
// Site 2, adapted context saved after a refreshing frame:
//   b.ne; add w3,w3,#1; mov/movk; umull; lsr #37; add; sub (w3 % 48); and w4,w0,#0xff;
//   strb w4,[x19,#274]
constexpr Site kSites[2] = {
    {0x650dc,
     {0x39444a61, 0x52955560, 0x72b55540, 0x39445664, 0x11000421, 0x9ba07c20, 0xd365fc00, 0x0b000400,
      0x4b001020, 0x39044a60},
     0x650e0, 0x65100},
    {0x6582c,
     {0x54ffff41, 0x11000463, 0x52955560, 0x72b55540, 0x9ba07c60, 0xd365fc00, 0x0b000400, 0x4b001060,
      0x12001c04, 0x39044a64},
     0x65830, 0x65850},
};

// Replacement routines (x22 = libnvvideo's decoder state; its reference-slot
// table of ring indices is at +0x26ec, stride 0x30, 8 slots). Each picks the
// first index after the old counter, modulo 48, that no slot uses, then sets
// the registers the original code leaves behind and branches back (the last
// word is filled in at patch time). Assembled from:
//   site 1 (in w1 = old): out w0 = new, w1 = old + 1, w4 = [x19,#277]
//   site 2 (in w3 = old): out w0 = w4 = new, w3 = old + 1
//     stp x2,x3,[sp,#-32]!; stp x5,x6,[sp,#16]; mov w5,old; mov w6,old
//  1: add w6,w6,#1; cmp w6,#48; csel w6,wzr,w6,hs; cmp w6,w5; b.eq 3f
//     mov x2,#0x26ec; add x2,x22,x2; mov w3,#8
//  2: ldrb w0,[x2],#0x30; cmp w0,w6; b.eq 1b; subs w3,w3,#1; b.ne 2b
//  3: mov w0,w6; ...outputs...; ldp x5,x6,[sp,#16]; ldp x2,x3,[sp],#32; b resume
constexpr uint32_t kRoutine1[23] = {
    0xa9be0fe2, 0xa9011be5, 0x2a0103e5, 0x2a0103e6, 0x110004c6, 0x7100c0df, 0x1a8623e6, 0x6b0500df,
    0x54000120, 0xd284dd82, 0x8b0202c2, 0x52800103, 0x38430440, 0x6b06001f, 0x54fffec0, 0x71000463,
    0x54ffff81, 0x2a0603e0, 0x110004a1, 0x39445664, 0xa9411be5, 0xa8c20fe2, 0xd503201f,
};
constexpr uint32_t kRoutine2[23] = {
    0xa9be17e2, 0xa9011fe6, 0x2a0303e5, 0x2a0303e6, 0x110004c6, 0x7100c0df, 0x1a8623e6, 0x6b0500df,
    0x54000120, 0xd284dd82, 0x8b0202c2, 0x52800107, 0x38430440, 0x6b06001f, 0x54fffec0, 0x710004e7,
    0x54ffff81, 0x2a0603e0, 0x12001c04, 0x110004a3, 0xa9411fe6, 0xa8c217e2, 0xd503201f,
};

bool branch(uintptr_t from, uintptr_t to, uint32_t &insn) {
    intptr_t delta = intptr_t(to) - intptr_t(from);
    if (delta & 3 || delta < -(intptr_t(1) << 27) || delta >= (intptr_t(1) << 27))
        return false;
    insn = 0x14000000 | (uint32_t(delta >> 2) & 0x03ffffff);
    return true;
}

struct Found {
    uintptr_t base = 0;
    bool executable = false;
};
int find_nvvideo(dl_phdr_info *info, size_t, void *data) {
    const char *name = info->dlpi_name;
    size_t n = name ? std::strlen(name) : 0;
    static const char suffix[] = "/libnvvideo.so";
    if (n < sizeof(suffix) - 1 || std::strcmp(name + n - (sizeof(suffix) - 1), suffix))
        return 0;
    auto *found = static_cast<Found *>(data);
    found->base = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) &ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) && ph.p_vaddr <= kSites[0].check &&
            kSites[1].resume < ph.p_vaddr + ph.p_memsz)
            found->executable = true;
    }
    return 1;
}

// An executable page within branch range (+-128 MiB) of the patch sites.
void *map_near(uintptr_t target, size_t size) {
    for (uintptr_t step = 1 << 20; step < (uintptr_t(120) << 20); step += 1 << 20) {
        for (int dir = -1; dir <= 1; dir += 2) {
            uintptr_t hint = (dir < 0 ? target - step : target + step) & ~uintptr_t(0xffff);
            void *p = mmap(reinterpret_cast<void *>(hint), size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p == MAP_FAILED)
                continue;
            if (p == reinterpret_cast<void *>(hint))
                return p;
            munmap(p, size);  // older kernels treat the flag as a hint
        }
    }
    return nullptr;
}

bool disabled() {
    static const bool off = [] {
        const char *e = std::getenv("TEGRA_VAAPI_NVVIDEO_FIX");
        return e && !std::strcmp(e, "0");
    }();
    return off;
}

// Routine pages already written, by libnvvideo load address (the branches
// back depend on it). libnvv4l2 unloads libnvvideo when the last decoder
// device closes and loads it again on the next open, often at the same
// address, so a page is reused whenever the library comes back there.
struct Pages {
    uintptr_t base[8] = {};
    uint32_t *page[8] = {};
};

uint32_t *routines_for(uintptr_t base, Pages &pages) {
    for (int i = 0; i < 8; i++)
        if (pages.page[i] && pages.base[i] == base)
            return pages.page[i];
    long size = sysconf(_SC_PAGESIZE);
    void *mem = map_near(base + kSites[0].patch, size_t(size));
    if (!mem)
        return nullptr;
    auto *routines = static_cast<uint32_t *>(mem);
    std::memcpy(routines, kRoutine1, sizeof(kRoutine1));
    std::memcpy(routines + 32, kRoutine2, sizeof(kRoutine2));
    for (int i = 0; i < 2; i++) {
        uint32_t *body = routines + i * 32;
        if (!branch(reinterpret_cast<uintptr_t>(body + 22), base + kSites[i].resume, body[22])) {
            munmap(mem, size_t(size));
            return nullptr;
        }
    }
    __builtin___clear_cache(static_cast<char *>(mem), static_cast<char *>(mem) + size);
    if (mprotect(mem, size_t(size), PROT_READ | PROT_EXEC)) {
        munmap(mem, size_t(size));
        return nullptr;
    }
    static int next = 0;
    int slot = next++ % 8;
    pages.base[slot] = base;  // an evicted page stays mapped (never freed: code may run there)
    pages.page[slot] = routines;
    return routines;
}

void apply() {
    Found found;
    dl_iterate_phdr(find_nvvideo, &found);
    if (!found.base || !found.executable) {
        trace("libnvvideo AV1 context fix: libnvvideo.so not loaded");
        return;
    }
    // Already patched in this load: every instruction matches except the
    // first replaced one, which is a branch.
    bool patched = true, original = true;
    for (const Site &s : kSites) {
        auto *code = reinterpret_cast<const uint32_t *>(found.base + s.check);
        size_t at = (s.patch - s.check) / 4;
        for (size_t i = 0; i < 10; i++) {
            bool same = code[i] == s.expect[i];
            original &= same;
            patched &= i == at ? (code[i] >> 26) == 0x05 : same;
        }
    }
    if (patched)
        return;
    if (!original) {
        trace("libnvvideo AV1 context fix: unknown libnvvideo build, not applied");
        return;
    }
    static Pages pages;
    uint32_t *routines = routines_for(found.base, pages);
    uint32_t jumps[2];
    if (!routines ||
        !branch(found.base + kSites[0].patch, reinterpret_cast<uintptr_t>(routines), jumps[0]) ||
        !branch(found.base + kSites[1].patch, reinterpret_cast<uintptr_t>(routines + 32), jumps[1])) {
        trace("libnvvideo AV1 context fix: no memory within branch range, not applied");
        return;
    }
    // Both sites are in one function; make its pages writable (keeping them
    // executable for other threads), store one branch each (a single aligned
    // word, safe against concurrent execution), and restore protection.
    long size = sysconf(_SC_PAGESIZE);
    uintptr_t first = (found.base + kSites[0].patch) & ~uintptr_t(size - 1);
    uintptr_t last = (found.base + kSites[1].patch + 4 + size - 1) & ~uintptr_t(size - 1);
    auto *start = reinterpret_cast<void *>(first);
    if (mprotect(start, last - first, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        trace("libnvvideo AV1 context fix: cannot write libnvvideo text, not applied");
        return;
    }
    for (int i = 0; i < 2; i++) {
        auto *at = reinterpret_cast<uint32_t *>(found.base + kSites[i].patch);
        __atomic_store_n(at, jumps[i], __ATOMIC_RELEASE);
        __builtin___clear_cache(reinterpret_cast<char *>(at), reinterpret_cast<char *>(at + 1));
    }
    mprotect(start, last - first, PROT_READ | PROT_EXEC);
    trace("libnvvideo AV1 context fix applied at %p (ring entries in use are no longer reused)",
          reinterpret_cast<void *>(found.base));
}

} // namespace

void fix_nvvideo_av1_context_ring() {
    if (disabled())
        return;
    static std::mutex lock;
    std::lock_guard<std::mutex> hold(lock);
    apply();
}

} // namespace tegrava
