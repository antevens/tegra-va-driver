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
- 4K60 decodes at about 97 fps through FFmpeg and plays at 60 fps in Vivaldi.
- Progressive video only.

## How it works

- The decoder writes block-linear buffers, private to each decoder session.
  VIC converts every picture into a pitch-linear NvBufSurface that becomes the
  VA surface, or writes it straight into storage the client imported.
- H.264 and HEVC pictures are returned in decode order, as VA-API requires,
  using the decoder's `DISABLE_DPB` control. VP9 and AV1 need no reordering.
- If a client waits on a picture while nothing new is submitted, the session
  is drained and reopened on the next picture.

## Components

- **`tegra_drv_video.so`** — the VA-API driver.
- **`tegra-video-boost`** (systemd service) — when a client decodes one
  picture at a time, as Chromium does, the default clock governor leaves the
  decoder and VIC near their lowest clocks, which halves 4K playback speed.
  The driver pings this service while decoding; it raises the engines'
  minimum clocks to their maximum and restores them 3 seconds after the last
  ping, so the boost ends with playback.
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

## Usage

```sh
LIBVA_DRIVER_NAME=tegra vainfo --display drm --device /dev/dri/renderD128
ffmpeg -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -i input.mkv ...
```

Chromium or Vivaldi on X11:

```sh
LD_PRELOAD=/usr/lib/aarch64-linux-gnu/egl-visual-fix/libegl-visual-fix-preload.so \
__GL_SHADER_DISK_CACHE=0 \
vivaldi --use-gl=angle --use-angle=gl-egl --ignore-gpu-blocklist \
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
| `TEGRA_VAAPI_DUMP=file` | Write the reconstructed bitstream to a file. |
| `TEGRA_VAAPI_NO_BOOST`, `TEGRA_VAAPI_NO_VPP`, `TEGRA_VAAPI_NO_MAX_PERF` | Disable the clock boost, video processing, or the decoder's maximum-performance mode. |
| `EGL_VISUAL_FIX_DEBUG=1` | Diagnostics from the preload library. |

## License

[MIT](LICENSE). The Qualcomm kernel patches in `patches/`, kept from upstream,
are GPL-2.0-only and not used on Tegra.
