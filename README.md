# tegra-va-driver

VA-API driver for hardware video decoding on NVIDIA Jetson (Tegra), for Jetson
Linux r36 (JetPack 6) on Orin. Forked from Radxa's
[qcom-va-driver](https://github.com/radxa-pkg/qcom-va-driver), whose stateful
V4L2 design and VA-to-bitstream reconstruction it reuses.

On Orin, the video decoder is reached only through NVIDIA's Jetson Multimedia
API (V4L2 via `libnvv4l2`). This driver puts a VA-API interface on top of it,
so VA-API clients — Chromium-based browsers, FFmpeg, GStreamer, Moonlight —
decode in hardware.

## Support

| Codec | Decoding |
| --- | --- |
| H.264 | Constrained Baseline, Main, High (8-bit) |
| HEVC | Main, Main10 |
| VP9 | Profiles 0 and 2 |
| AV1 | Main (8/10-bit) |

- Output is bit-exact with FFmpeg's software decoders
  (`tests/tegra/compare.sh`).
- Video processing (`VAEntrypointVideoProc`) runs on the VIC engine: crop,
  scale and convert NV12/P010 to NV12, P010 or RGB (ARGB/BGRA, RGBA), honouring
  BT.601/709/2020 and limited/full range.
- 4K60 decodes at about 97 fps through FFmpeg and plays at 60 fps in Chromium.
- Progressive video only.

### Known problems

From the decode matrix (`tests/tegra/matrix.py`):

- **AV1 freezes on recent YouTube videos (fixed in 0.3.4, driver path only).**
  - This is a bug in NVIDIA's `libnvvideo`. It keeps reference frames'
    saved AV1 entropy contexts in a ring of 48 buffers and reuses entries
    round-robin, even while a reference slot still uses them.
  - A frame whose `primary_ref_frame` slot is 49 or more refreshing frames
    old therefore loads another frame's probabilities. NVDEC rejects it
    (`decode_error=2`) and repeats the last good picture until the next
    keyframe.
  - YouTube's late-2026 AV1 encoder does this about once or twice a minute.
  - At device open, the driver patches the two places in `libnvvideo` that
    advance the ring counter. This is done in memory, only for the exact
    known build, and can be turned off with `TEGRA_VAAPI_NVVIDEO_FIX=0`.
    After the patch the allocator skips entries a slot still uses (see
    `src/nvvideo-fix.cpp`).
  - NVIDIA's own `nvv4l2decoder`, used by GStreamer, is still affected.
  - Reproducer: `tests/tegra/tools/av1_cdf_age.c` and
    `tests/tegra/data/av1-cdf-age{48,49}.ivf`. The investigation is in a
    separate repository, `nvdec-av1-freeze`.
- **AV1 film grain** is rejected (`VA_STATUS_ERROR_UNIMPLEMENTED`), although
  NVDEC applies it bit-exactly through `nvv4l2decoder`.
- **HEVC range-extension profile** streams are rejected (FFmpeg: "No support
  for codec hevc profile 4"). x265 writes this profile for intra-only
  encodes; NVDEC decodes them exactly.
- **Interlaced H.264 (MBAFF)** fails with an internal decoding error.
  NVIDIA's decoder does not decode it correctly either.

## How it works

- The decoder writes block-linear buffers, private to each decoder session.
  VIC converts every picture into a pitch-linear NvBufSurface that becomes the
  VA surface, or writes it straight into storage the client imported.
- H.264 and HEVC pictures are returned in decode order, as VA-API requires,
  using the decoder's `DISABLE_DPB` control. VP9 and AV1 need no reordering.
- If a client waits on a picture while nothing new is submitted, the session
  is drained and reopened on the next picture.

### Zero-copy (on by default; `TEGRA_VAAPI_NO_ZERO_COPY=1` disables it)

Known problem:
- On a real HEVC film in Chromium (0.3.0), NVDEC failed to register the many
  distinct CAPTURE buffers that direct decoding uses
  (`NvRmHost1xStreamPushIncr failed`,
  `decoderPushSurfFalconMethodRelocShift failed`), and playback broke with
  green frames.
- `libnvvideo` sizes its per-picture ring buffers by the number of decode
  surfaces. For AV1, the reference-context limit drops from 48 frames to 16
  once there are more than about 16 surfaces. HEVC is likely affected the
  same way.
- If green frames appear, set `TEGRA_VAAPI_NO_ZERO_COPY=1`.

Surfaces exported before decoding (as Chromium does) get block-linear storage,
exported with its NVIDIA DRM format modifier, which NVIDIA EGL imports
directly. For H.264 and HEVC, NVDEC then decodes straight into that storage:
no VIC copy per picture (about 3.6 ms of a 4K 10-bit picture's 10.5 ms).

- A session decodes directly only if its first picture targets such a
  surface; other clients keep the normal path.
- Keyframes still decode into private storage and are copied: after a seek
  the client may reuse a surface whose picture NVDEC still references, and
  NVDEC will not write a buffer it references.
- VP9 and AV1 are copied (tiled to tiled) as before.
- Block-linear surfaces cannot be mapped: `vaDeriveImage` fails, and
  `vaGetImage`/`vaPutImage` go through a linear VIC copy.

## Components

- **`tegra_drv_video.so`** — the VA-API driver.
- **`tegra-video-boost`** (systemd service, a small C daemon) — when a client decodes one
  picture at a time, as Chromium does, the default clock governor leaves the
  decoder and VIC near their lowest clocks, which halves 4K playback speed.
  The driver pings this service while decoding; it raises the engines'
  minimum clocks to their maximum and restores them 3 seconds after the last
  ping, so the boost ends with playback. Its socket is held by
  `tegra-video-boost.socket`, so restarting the service (as package upgrades
  do) does not disconnect browsers that are already playing.
- **`egl-visual-fix`** (preload library) — lets Chromium-based browsers show
  hardware-decoded video on the Jetson X11 desktop with `--use-angle=gl-egl`.
  It matches the EGL configuration to the browser window's colour depth,
  supplies the GBM device Chromium uses for video frames, and adds 10-bit
  (P010) frame support to GBM.

## Requirements

Jetson Linux r36 with `nvidia-l4t-multimedia` (runtime) and
`nvidia-l4t-jetson-multimedia-api` (headers), libva and libdrm development
files, Meson and Ninja. Chromium needs libva 2.17 or later, newer than
Ubuntu 22.04's 2.14; libva 2.20 and later also select this driver
automatically from the `tegra` DRM device.

## Build and install

```sh
meson setup build --buildtype=release --prefix=/usr
meson compile -C build
sudo meson install -C build
```

Or build the Debian package with `dpkg-buildpackage -b`.

## Testing

```sh
tests/tegra/compare.sh -b build clip...      # bit-exact against FFmpeg's software decoders
tests/tegra/compare.sh -b build -e clip...   # surfaces exported first, as Chromium does
TEGRA_VAAPI_NO_ZERO_COPY=1 tests/tegra/compare.sh -b build -e clip...   # exported surfaces, copy path
```

`-e` exports every surface before decoding, as Chromium does, which tests
direct decoding (zero-copy is on by default).

### Decode matrix

```sh
tests/tegra/matrix.py --source some-natural-video.mp4 [--youtube DIR] [--only REGEX] [--build build]
```

The matrix reports the current state of the whole stack. It decodes every
clip two ways and compares each frame with FFmpeg's software decoders (dav1d
for AV1):

- `gst`: NVIDIA's own decoder (`nvv4l2decoder`), without this driver.
- `va`: this driver, through FFmpeg.

A clip that fails both ways is an NVDEC problem; one that fails only on `va`
is a driver problem.

- **Corpus.** The first run encodes the corpus into `tests/tegra/corpus/`
  (git-ignored) from `--source`, using the distro FFmpeg's libx264, libx265,
  libvpx and libaom. That takes about 5 minutes. A full run of about 60 clips
  then takes about 13 minutes.
- **Coverage:**
  - H.264: profiles, B-pyramid, 16 references, slices, intra-only,
    interlaced, odd and 4K sizes, resolution change.
  - HEVC: Main and Main10, 4K, slices, WPP off, SAO off, open GOP, lossless,
    resolution change.
  - VP8, including WebM.
  - VP9: profiles 0 and 2, tiles, alt-ref, error resilience, lossless, 4K,
    resolution change.
  - AV1: 8- and 10-bit, tiles, 64 and 128 superblocks, loop restoration,
    film grain, screen content, lossless, realtime, 4K, resolution change,
    and the NVDEC context-age reproducer.
  - MPEG-2, progressive and interlaced, and MPEG-4 Part 2.
- **Real-world samples.** `--youtube DIR` adds pre-cut samples (`.ivf`,
  `.h264`, `.h265`, `.webm`), for example YouTube streams cut with yt-dlp
  and ffmpeg.
- **Verdicts:**
  - `EXACT`: every frame is bit-identical.
  - `CLOSE`: the frame count matches, minimum luma PSNR is 40 dB or more and
    nothing freezes. 10-bit on `gst` gets this at best, because NVIDIA's
    pipeline only outputs 8-bit.
  - `FAIL`: anything else. `frz` counts frozen runs, `nverr` counts frames
    for which NVIDIA's hidden decode-status log reports an error, and `HANG`
    means the pipeline stopped.
- **Results.** Nothing is marked as an expected failure. The exit status is
  non-zero if any decode failed, and results are written to
  `tests/tegra/corpus/results-*.{txt,json}`.

Status on L4T r36.5.2 with 0.3.4: 60 clips, 12 failed decodes. The failures
are:

| Clip | Path | Result |
| --- | --- | --- |
| AV1 context age 49, YouTube woods | gst | NVDEC bug; the driver works around it |
| AV1 4:4:4 | both | not supported by NVDEC |
| H.264 MBAFF | both | |
| AV1 film grain | driver | |
| HEVC range extensions | driver | |
| AV1 and VP9 resolution change | gst | pipeline hangs |
| MPEG-2 interlaced | gst | |
| MPEG-4 ASP with quarter-pixel | gst | |

## Usage

```sh
LIBVA_DRIVER_NAME=tegra vainfo --display drm --device /dev/dri/renderD128
ffmpeg -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -i input.mkv ...
```

Chromium on X11:

```sh
LD_PRELOAD=/usr/lib/aarch64-linux-gnu/egl-visual-fix/libegl-visual-fix-preload.so \
__GL_SHADER_DISK_CACHE=0 \
chromium --use-gl=angle --use-angle=gl-egl --ignore-gpu-blocklist \
  --render-node-override=/dev/dri/renderD128 \
  --enable-features=AcceleratedVideoDecodeLinux,AcceleratedVideoDecodeLinuxGL,AcceleratedVideoDecodeLinuxZeroCopyGL,VaapiOnNvidiaGPUs,VaapiIgnoreDriverChecks
```

The browser needs libva 2.17 or later on its library path. Disabling the GL
shader disk cache (`__GL_SHADER_DISK_CACHE=0`) avoids intermittent GPU process
crashes while hardware video is displayed.

| Variable | Purpose |
| --- | --- |
| `TEGRA_VAAPI_DEBUG=1` | Diagnostics, including per-picture decode latency. |
| `TEGRA_VAAPI_DEVICE` | Decoder device (default `/dev/nvhost-nvdec`, then `/dev/v4l2-nvdec`). |
| `TEGRA_VAAPI_DUMP=path` | Append every session's reconstructed bitstream to `path.<pid>` (opened at initialization, so it works inside a browser sandbox). |
| `TEGRA_VAAPI_NO_ZERO_COPY=1` | Disable zero-copy, which is on by default (see above). `TEGRA_VAAPI_ZERO_COPY=0` does the same. |
| `TEGRA_VAAPI_NO_BOOST`, `TEGRA_VAAPI_NO_VPP`, `TEGRA_VAAPI_NO_MAX_PERF` | Disable the clock boost, video processing, or the decoder's maximum-performance mode. |
| `EGL_VISUAL_FIX_DEBUG=1` | Diagnostics from the preload library. |

## License

[MIT](LICENSE).
