#!/usr/bin/env python3
"""Decode test matrix for the Tegra NVDEC stack.

Builds (once, cached) a corpus of short clips covering every codec NVDEC
supports with the main encoder variations, plus optional real YouTube
samples, then decodes each clip through two paths and compares every frame
against a software decoder:

  gst  NVIDIA's own GStreamer decoder (nvv4l2decoder), i.e. the raw NVDEC
       stack without this driver.
  va   This VA-API driver through FFmpeg (-hwaccel vaapi).

A clip that fails on both paths is an NVDEC problem; one that fails only on
va is a driver problem.

  tests/tegra/matrix.py [--corpus DIR] [--source VIDEO] [--youtube DIR]
                        [--only REGEX] [--paths gst,va] [--build DIR]

Committed clips in tests/tegra/data/ are always included:
  av1-cdf-age48.ivf / av1-cdf-age49.ivf  one frame loads its entropy context
      (primary_ref_frame) from a reference 48 / 49 shown frames old. NVDEC
      fails at >= 49 (the late-2026 YouTube AV1 freeze); 48 must pass.
      Made with tools/av1_cdf_age.c (see its header).

--source is a natural-content video used to make the encoded clips (only
needed the first time; it is cached as corpus/src/natural.y4m). --youtube is
a directory of pre-cut real-world samples (*.ivf, *.h264, *.h265) that are
copied into the corpus. Results go to corpus/results-<time>.{txt,json}.

Verdicts per path:
  EXACT  every frame bit-identical to the software decoder
  CLOSE  frame count matches, min luma PSNR >= 40 dB, no freezes (expected
         for 10-bit on gst, whose output nvvidconv can only give as 8-bit)
  FAIL   anything else; "frz" counts runs of >= 3 repeated output frames
         where the reference picture changes, the signature of NVDEC
         silently returning a stale reference

Nothing is excluded or marked as expected: every failure is reported, so the
output is the current status of the hardware, NVIDIA's stack and the driver.
The exit status is non-zero if anything failed.
"""
import argparse, datetime, hashlib, json, os, re, shutil, struct, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
ENC = "/usr/bin/ffmpeg"          # distro FFmpeg: libx264/x265/vpx/aom encoders
DEC = os.environ.get("FFMPEG", "/usr/local/bin/ffmpeg")  # needs vaapi + libdav1d
PROBE = shutil.which("ffprobe") or "/usr/bin/ffprobe"

# ---------------------------------------------------------------- corpus
# src: nat (natural 1080p source scaled to WxH) or screen (synthetic screen
# content). n: frames. args: encoder arguments. Files: .h264 .h265 .ivf .m2v .m4v
X264 = ["-c:v", "libx264", "-preset", "fast", "-b:v", "6M"]
X265 = ["-c:v", "libx265", "-preset", "fast", "-b:v", "5M"]
VPX8 = ["-c:v", "libvpx", "-deadline", "good", "-cpu-used", "4", "-b:v", "3M"]
VPX9 = ["-c:v", "libvpx-vp9", "-deadline", "good", "-cpu-used", "5", "-row-mt", "1", "-b:v", "3M"]
AOM = ["-c:v", "libaom-av1", "-cpu-used", "8", "-row-mt", "1", "-b:v", "3M"]


def x265p(extra=""):
    return ["-x265-params", "log-level=error" + (":" + extra if extra else "")]


CASES = [
    # H.264
    dict(name="h264-baseline", codec="h264", src="nat", size="1920x1080", n=50,
         args=X264 + ["-profile:v", "baseline"]),
    dict(name="h264-main-bframes", codec="h264", src="nat", size="1920x1080", n=50,
         args=X264 + ["-profile:v", "main", "-bf", "3"]),
    dict(name="h264-high-pyramid-weightp", codec="h264", src="nat", size="1920x1080", n=50,
         args=X264 + ["-profile:v", "high", "-x264-params", "b-pyramid=normal:weightp=2:ref=4:bframes=3"]),
    dict(name="h264-high-refs16", codec="h264", src="nat", size="1280x720", n=50,
         args=X264 + ["-x264-params", "ref=16:bframes=8:b-adapt=2"]),
    dict(name="h264-interlaced-mbaff", codec="h264", src="nat", size="1920x1080", n=40,
         args=X264 + ["-flags", "+ildct+ilme", "-x264-params", "interlaced=1:tff=1"]),
    dict(name="h264-slices8", codec="h264", src="nat", size="1920x1080", n=30,
         args=X264 + ["-slices", "8"]),
    dict(name="h264-intra-only", codec="h264", src="nat", size="1920x1080", n=30,
         args=X264 + ["-g", "1"]),
    dict(name="h264-oddres", codec="h264", src="nat", size="1278x718", n=30, args=X264),
    dict(name="h264-4k", codec="h264", src="nat", size="3840x2160", n=16,
         args=X264 + ["-b:v", "20M", "-level", "5.1"]),
    dict(name="h264-reschange", codec="h264", src="nat", size="1280x720", n=20, args=X264,
         concat=dict(size="960x540", n=20)),
    # HEVC
    dict(name="hevc-main", codec="hevc", src="nat", size="1920x1080", n=50, args=X265 + x265p()),
    dict(name="hevc-main10", codec="hevc", src="nat", size="1920x1080", n=50,
         args=X265 + ["-pix_fmt", "yuv420p10le"] + x265p()),
    dict(name="hevc-main10-4k", codec="hevc", src="nat", size="3840x2160", n=16,
         args=X265 + ["-pix_fmt", "yuv420p10le", "-b:v", "15M"] + x265p()),
    dict(name="hevc-bpyramid-refs5", codec="hevc", src="nat", size="1280x720", n=50,
         args=X265 + x265p("bframes=8:b-pyramid=1:ref=5")),
    dict(name="hevc-slices4", codec="hevc", src="nat", size="1920x1080", n=30,
         args=X265 + x265p("slices=4")),
    dict(name="hevc-nowpp", codec="hevc", src="nat", size="1920x1080", n=30,
         args=X265 + x265p("wpp=0")),
    dict(name="hevc-nosao-amp", codec="hevc", src="nat", size="1280x720", n=30,
         args=X265 + x265p("sao=0:amp=1:rect=1")),
    dict(name="hevc-opengop-short", codec="hevc", src="nat", size="1280x720", n=50,
         args=X265 + x265p("keyint=12:min-keyint=12:open-gop=1")),
    dict(name="hevc-intra-only", codec="hevc", src="nat", size="1280x720", n=30,
         args=X265 + x265p("keyint=1")),
    dict(name="hevc-lossless", codec="hevc", src="nat", size="1280x720", n=10,
         args=X265 + x265p("lossless=1")),
    dict(name="hevc-oddres", codec="hevc", src="nat", size="1278x718", n=30, args=X265 + x265p()),
    dict(name="hevc-reschange", codec="hevc", src="nat", size="1280x720", n=20, args=X265 + x265p(),
         concat=dict(size="960x540", n=20)),
    # VP8
    dict(name="vp8-default", codec="vp8", src="nat", size="1280x720", n=40, args=VPX8),
    dict(name="vp8-altref-partitions", codec="vp8", src="nat", size="1280x720", n=40,
         args=VPX8 + ["-auto-alt-ref", "1", "-lag-in-frames", "16", "-slices", "4"]),
    # Same streams in WebM: NVIDIA's pipeline hangs on VP8 in IVF but not in
    # WebM, so both containers are tested.
    dict(name="vp8-default-webm", codec="vp8", src="nat", size="1280x720", n=40, args=VPX8, ext=".webm"),
    dict(name="vp8-altref-partitions-webm", codec="vp8", src="nat", size="1280x720", n=40, ext=".webm",
         args=VPX8 + ["-auto-alt-ref", "1", "-lag-in-frames", "16", "-slices", "4"]),
    # VP9
    dict(name="vp9-p0", codec="vp9", src="nat", size="1920x1080", n=40, args=VPX9),
    dict(name="vp9-p2-10bit", codec="vp9", src="nat", size="1920x1080", n=40,
         args=VPX9 + ["-pix_fmt", "yuv420p10le", "-profile:v", "2"]),
    dict(name="vp9-tiles4-altref", codec="vp9", src="nat", size="1920x1080", n=40,
         args=VPX9 + ["-tile-columns", "2", "-auto-alt-ref", "1", "-lag-in-frames", "25"]),
    dict(name="vp9-4k", codec="vp9", src="nat", size="3840x2160", n=12,
         args=VPX9 + ["-tile-columns", "4", "-b:v", "12M"]),
    dict(name="vp9-error-resilient", codec="vp9", src="nat", size="1280x720", n=30,
         args=VPX9 + ["-error-resilient", "1"]),
    dict(name="vp9-lossless", codec="vp9", src="nat", size="1280x720", n=10,
         args=VPX9 + ["-lossless", "1"]),
    dict(name="vp9-oddres", codec="vp9", src="nat", size="1278x718", n=30, args=VPX9),
    dict(name="vp9-reschange", codec="vp9", src="nat", size="1280x720", n=20, args=VPX9,
         concat=dict(size="960x540", n=20)),
    # AV1
    dict(name="av1-8bit", codec="av1", src="nat", size="1280x720", n=30, args=AOM),
    dict(name="av1-10bit", codec="av1", src="nat", size="1280x720", n=30,
         args=AOM + ["-pix_fmt", "yuv420p10le"]),
    dict(name="av1-1080p-tiles", codec="av1", src="nat", size="1920x1080", n=20,
         args=AOM + ["-tile-columns", "2", "-tile-rows", "1", "-b:v", "5M"]),
    dict(name="av1-sb64-nolr", codec="av1", src="nat", size="1280x720", n=30,
         args=AOM + ["-enable-restoration", "0", "-aom-params", "sb-size=64"]),
    dict(name="av1-sb128-lr", codec="av1", src="nat", size="1280x720", n=30,
         args=AOM + ["-enable-restoration", "1", "-aom-params", "sb-size=128"]),
    dict(name="av1-filmgrain", codec="av1", src="nat", size="1280x720", n=30,
         args=AOM + ["-denoise-noise-level", "25"]),
    dict(name="av1-screen-content", codec="av1", src="screen", size="1280x720", n=30,
         args=AOM + ["-pix_fmt", "yuv420p", "-tune-content", "screen", "-enable-palette", "1",
                     "-enable-intrabc", "1"]),
    # The RGB test source makes libaom pick 4:4:4 (AV1 High profile), which
    # NVDEC does not support; kept to report how the stack handles it.
    dict(name="av1-screen-content-444", codec="av1", src="screen", size="1280x720", n=30,
         args=AOM + ["-tune-content", "screen", "-enable-palette", "1", "-enable-intrabc", "1"]),
    dict(name="av1-lossless", codec="av1", src="nat", size="1280x720", n=8,
         args=AOM + ["-crf", "0", "-b:v", "0", "-aom-params", "lossless=1"]),
    dict(name="av1-realtime", codec="av1", src="nat", size="1280x720", n=30,
         args=AOM + ["-usage", "realtime"]),
    # Imitates the late-2026 YouTube AV1 encoder that NVDEC freezes on:
    # 64x64 SB, no LR/warped/OBMC/compound tools, single filter.
    dict(name="av1-youtube2026-like", codec="av1", src="nat", size="1920x1080", n=30,
         args=AOM + ["-b:v", "6M", "-tile-columns", "1", "-enable-restoration", "0",
                     "-enable-obmc", "0", "-enable-dual-filter", "0", "-enable-masked-comp", "0",
                     "-enable-interintra-comp", "0", "-enable-dist-wtd-comp", "0",
                     "-enable-diff-wtd-comp", "0", "-enable-global-motion", "0",
                     "-aom-params", "sb-size=64:enable-warped-motion=0"]),
    dict(name="av1-oddres", codec="av1", src="nat", size="1278x718", n=20, args=AOM),
    dict(name="av1-4k", codec="av1", src="nat", size="3840x2160", n=8,
         args=AOM + ["-tile-columns", "2", "-b:v", "12M"]),
    dict(name="av1-reschange", codec="av1", src="nat", size="1280x720", n=15, args=AOM,
         concat=dict(size="960x540", n=15)),
    # MPEG-2 / MPEG-4 part 2 (NVDEC only; no VA profile)
    dict(name="mpeg2-progressive", codec="mpeg2", src="nat", size="720x576", n=40,
         args=["-c:v", "mpeg2video", "-b:v", "6M", "-bf", "2"]),
    dict(name="mpeg2-interlaced", codec="mpeg2", src="nat", size="720x576", n=40,
         args=["-c:v", "mpeg2video", "-b:v", "6M", "-bf", "2", "-flags", "+ildct+ilme", "-top", "1"]),
    dict(name="mpeg2-1080", codec="mpeg2", src="nat", size="1920x1080", n=30,
         args=["-c:v", "mpeg2video", "-b:v", "15M", "-bf", "2"]),
    dict(name="mpeg4-asp", codec="mpeg4", src="nat", size="1280x720", n=40,
         args=["-c:v", "mpeg4", "-b:v", "4M", "-bf", "2", "-flags", "+qpel+mv4"]),
]

EXT = dict(h264=".h264", hevc=".h265", vp8=".ivf", vp9=".ivf", av1=".ivf", mpeg2=".m2v", mpeg4=".m4v")
GST_PARSE = dict(h264="h264parse", hevc="h265parse", vp8="ivfparse", vp9="ivfparse",
                 av1="ivfparse ! av1parse", mpeg2="mpegvideoparse", mpeg4="mpeg4videoparse")
VA_CODECS = {"h264", "hevc", "vp9", "av1"}
SWDEC = dict(av1=["-c:v", "libdav1d"])


def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, **kw)


def ivf_frames(path):
    with open(path, "rb") as f:
        hdr = f.read(32)
        out = []
        while True:
            h = f.read(12)
            if len(h) < 12:
                break
            size = struct.unpack("<I", h[:4])[0]
            out.append(f.read(size))
    return hdr, out


def ivf_concat(a, b, dst):
    hdr, fa = ivf_frames(a)
    _, fb = ivf_frames(b)
    frames = fa + fb
    hdr = hdr[:24] + struct.pack("<I", len(frames)) + hdr[28:]
    with open(dst, "wb") as f:
        f.write(hdr)
        for i, fr in enumerate(frames):
            f.write(struct.pack("<IQ", len(fr), i) + fr)


def source_input(corpus, src, size, n, offset=0):
    if src == "screen":
        return ["-f", "lavfi", "-i", f"testsrc=s={size}:r=30", "-frames:v", str(n)]
    w, h = size.split("x")
    return ["-ss", str(offset / 25.0), "-i", os.path.join(corpus, "src", "natural.y4m"),
            "-vf", f"scale={w}:{h}:flags=bicubic", "-frames:v", str(n)]


def ext(c):
    return c.get("ext", EXT[c["codec"]])


def build_case(corpus, c):
    dst = os.path.join(corpus, "clips", c["name"] + ext(c))
    if os.path.exists(dst):
        return dst
    tmp = dst + ".part" + ext(c)
    fmt = ["-f", "ivf"] if ext(c) == ".ivf" else []
    base = [ENC, "-nostdin", "-v", "error", "-y"]
    r = run(base + source_input(corpus, c["src"], c["size"], c["n"]) + c["args"] + ["-an"] + fmt + [tmp])
    if r.returncode:
        raise RuntimeError(f"{c['name']}: encode failed: {r.stderr.decode()[-400:]}")
    if "concat" in c:
        k = c["concat"]
        tmp2 = dst + ".part2" + ext(c)
        r = run(base + source_input(corpus, c["src"], k["size"], k["n"], offset=c["n"]) + c["args"]
                + ["-an"] + fmt + [tmp2])
        if r.returncode:
            raise RuntimeError(f"{c['name']}: second encode failed: {r.stderr.decode()[-400:]}")
        if ext(c) == ".ivf":
            ivf_concat(tmp, tmp2, tmp + ".cat")
            os.replace(tmp + ".cat", tmp)
        else:
            with open(tmp, "ab") as o, open(tmp2, "rb") as i:
                o.write(i.read())
        os.remove(tmp2)
    os.replace(tmp, dst)
    return dst


def build_corpus(args):
    corpus = args.corpus
    os.makedirs(os.path.join(corpus, "src"), exist_ok=True)
    os.makedirs(os.path.join(corpus, "clips"), exist_ok=True)
    nat = os.path.join(corpus, "src", "natural.y4m")
    if not os.path.exists(nat):
        if args.source:
            # 100 frames of 1080p25 natural video.
            r = run([DEC, "-nostdin", "-v", "error", "-y", "-ss", str(args.source_offset), "-i", args.source,
                     "-an", "-vf", "scale=1920:1080,fps=25,format=yuv420p", "-frames:v", "100", nat + ".tmp.y4m"])
        else:
            print("no --source given: using a synthetic source (weaker test)")
            r = run([DEC, "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i",
                     "mandelbrot=s=1920x1080:r=25,noise=alls=12:allf=t", "-frames:v", "100",
                     "-pix_fmt", "yuv420p", nat + ".tmp.y4m"])
        if r.returncode:
            sys.exit("making source failed: " + r.stderr.decode()[-400:])
        os.replace(nat + ".tmp.y4m", nat)
    # Pre-made clips: tests/tegra/data (committed, e.g. the NVDEC CDF-age
    # reproducer made by tools/av1_cdf_age.c) and --youtube DIR.
    for srcdir in [os.path.join(HERE, "data")] + ([args.youtube] if args.youtube else []):
        if not os.path.isdir(srcdir):
            continue
        for f in sorted(os.listdir(srcdir)):
            if f.endswith((".ivf", ".h264", ".h265", ".webm")):
                d = os.path.join(corpus, "clips", f)
                if not os.path.exists(d):
                    shutil.copy(os.path.join(srcdir, f), d)
    t0 = time.time()
    for c in CASES:
        if args.only and not re.search(args.only, c["name"]):
            continue
        p = os.path.join(corpus, "clips", c["name"] + ext(c))
        if not os.path.exists(p):
            print(f"  encoding {c['name']} ...", flush=True)
            try:
                build_case(corpus, c)
            except RuntimeError as e:
                print(f"  SKIPPED (encoder error) {e}", flush=True)
    if time.time() - t0 > 1:
        print(f"corpus built in {time.time() - t0:.0f}s")


# ---------------------------------------------------------------- decoding
def probe(path):
    r = run([PROBE, "-v", "error", "-select_streams", "v:0", "-show_entries",
             "stream=codec_name,width,height,pix_fmt,color_range", "-of", "json", path])
    s = json.loads(r.stdout)["streams"][0]
    return s


def codec_of(path, info):
    return {"h264": "h264", "hevc": "hevc", "vp8": "vp8", "vp9": "vp9", "av1": "av1",
            "mpeg2video": "mpeg2", "mpeg4": "mpeg4"}[info["codec_name"]]


def ffdecode(path, codec, pix, extra_in=(), env=None):
    """Return (frames as list of bytes, stderr, seconds)."""
    t = time.time()
    rng = "tv"
    cmd = [DEC, "-nostdin", "-hide_banner", "-loglevel", "error"] + list(extra_in) + ["-i", path, "-an", "-autoscale", "0",
           "-vsync", "0", "-vf", f"scale=in_range={rng}:out_range={rng},format={pix}", "-f", "rawvideo", "-"]
    r = run(cmd, env=env)
    return r.stdout, r.stderr.decode(errors="replace"), time.time() - t, r.returncode


def split(raw, segs, bpp, gst=False):
    """Split raw output into I420/P010-layout frames. segs: [(w, h, n)], the
    last n may be None (rest). With gst=True the input is NV12 from
    nvvidconv, whose plane rows are padded to a multiple of 4 bytes; it is
    unpadded and de-interleaved to I420. (NV12 is used because nvvidconv's
    own I420 conversion alters colour-tagged streams, e.g. YouTube's.)"""
    out, pos = [], 0
    for w, h, n in segs:
        cw, ch = (w + 1) // 2, (h + 1) // 2
        if gst:
            ys, uvs = (w + 3) & ~3, (2 * cw + 3) & ~3
            fsize = ys * h + uvs * ch
        else:
            fsize = (w * h + 2 * cw * ch) * bpp
        k = 0
        while pos + fsize <= len(raw) and (n is None or k < n):
            fr = raw[pos:pos + fsize]
            if gst:
                y = b"".join(fr[r * ys:r * ys + w] for r in range(h))
                uv = b"".join(fr[ys * h + r * uvs:ys * h + r * uvs + 2 * cw] for r in range(ch))
                fr = y + uv[0::2] + uv[1::2]
            out.append((w, h, fr))
            pos += fsize
            k += 1
    return out


def psnr_y(a, b, w, h, bpp):
    import numpy as np
    dt = np.uint16 if bpp == 2 else np.uint8
    ya = np.frombuffer(a, dtype=dt, count=w * h).astype(np.float64)
    yb = np.frombuffer(b, dtype=dt, count=w * h).astype(np.float64)
    if bpp == 2:  # p010: 10 bits in the high bits
        ya /= 64.0
        yb /= 64.0
        peak = 1023.0
    else:
        peak = 255.0
    mse = float(((ya - yb) ** 2).mean())
    return 99.0 if mse == 0 else 10 * __import__("math").log10(peak * peak / mse)


def compare(ref, out, segs, bpp, gst=False):
    rf = [f[2] for f in split(ref, segs, bpp)]
    ofs = split(out, segs, bpp, gst)
    of = [f[2] for f in ofs]
    n = min(len(rf), len(of))
    exact = sum(1 for i in range(n) if rf[i] == of[i])
    ps = [psnr_y(rf[i], of[i], ofs[i][0], ofs[i][1], bpp) for i in range(n) if rf[i] != of[i]]
    # Freezes: runs of >= 3 output frames identical to their predecessor
    # while the reference changes.
    rh = [hashlib.md5(x).digest() for x in rf[:n]]
    oh = [hashlib.md5(x).digest() for x in of[:n]]
    frz, run_len = 0, 0
    for i in range(1, n):
        if oh[i] == oh[i - 1] and rh[i] != rh[i - 1]:
            run_len += 1
            if run_len == 3:
                frz += 1
        else:
            run_len = 0
    return dict(ref=len(rf), out=len(of), exact=exact, minpsnr=round(min(ps), 1) if ps else 99.0, frz=frz)


def verdict(m, close_ok):
    if m.get("error"):
        return "FAIL"
    if m["ref"] == m["out"] == m["exact"] and m["ref"] > 0:
        return "EXACT"
    if m["ref"] == m["out"] and m["minpsnr"] >= 40 and m["frz"] == 0 and close_ok:
        return "CLOSE"
    return "FAIL"


def segments(name, w, h):
    for c in CASES:
        if c["name"] == name and "concat" in c:
            w2, h2 = map(int, c["concat"]["size"].split("x"))
            return [(w, h, c["n"]), (w2, h2, None)]
    return [(w, h, None)]


def gst_decode(path, codec, w, h):
    """Decode with nvv4l2decoder. The frames come from a plain run; NVIDIA's
    hidden decode-status logging (TEGRA_NVVIDEO_DEC_PROF + _GENERAL_LOGS)
    runs separately into fakesink, because with both variables set some
    pipelines (VP8) hang. Returns (frames, hw error count or None, secs, rc)."""
    t = time.time()
    out = path + ".gst.yuv"
    parse = "matroskademux" if path.endswith(".webm") else GST_PARSE[codec]
    head = f"gst-launch-1.0 -q filesrc location={path} ! {parse} ! nvv4l2decoder ! "

    def launch(pipe, env, tag):
        try:
            # cwd: NVIDIA's profiling writes Profilestats.csv into the current directory.
            r = subprocess.run(pipe, shell=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env,
                               timeout=60, start_new_session=True, cwd=os.path.dirname(path))
            return r.returncode, r.stderr
        except subprocess.TimeoutExpired:
            subprocess.run(["pkill", "-f", tag])
            return "hang", b""

    rc, _ = launch(head + f"nvvidconv ! video/x-raw,format=NV12 ! filesink location={out}", None, f"location={out}")
    try:
        with open(out, "rb") as f:
            data = f.read()
        os.remove(out)
    except FileNotFoundError:
        data = b""
    env = dict(os.environ, TEGRA_NVVIDEO_DEC_PROF="1", TEGRA_NVVIDEO_GENERAL_LOGS="1")
    lrc, log = launch(head + "fakesink name=matrixlog", env, "name=matrixlog")
    errs = None if lrc == "hang" else len(re.findall(rb"decode_error=[1-9]", log))
    return data, errs, time.time() - t, rc


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--corpus", default=os.path.join(HERE, "corpus"))
    ap.add_argument("--source")
    ap.add_argument("--source-offset", type=float, default=0)
    ap.add_argument("--youtube")
    ap.add_argument("--only")
    ap.add_argument("--paths", default="gst,va")
    ap.add_argument("--build", help="use the driver from this build dir instead of the installed one")
    args = ap.parse_args()
    paths = args.paths.split(",")
    build_corpus(args)

    vaenv = dict(os.environ, LIBVA_DRIVER_NAME="tegra")
    if args.build:
        vaenv["LIBVA_DRIVERS_PATH"] = os.path.abspath(args.build)
    clips = sorted(os.listdir(os.path.join(args.corpus, "clips")))
    clips = [c for c in clips if not ".part" in c and c.endswith(tuple(EXT.values()) + (".webm",))]
    if args.only:
        clips = [c for c in clips if re.search(args.only, c)]
    results, t0 = [], time.time()
    hdr = f"{'clip':34} {'frames':>6}  " + "  ".join(f"{p:<34}" for p in paths)
    lines = [hdr, "-" * len(hdr)]
    print(hdr, flush=True)
    failed = 0
    for clip in clips:
        path = os.path.join(args.corpus, "clips", clip)
        name = os.path.splitext(clip)[0]
        info = probe(path)
        codec = codec_of(path, info)
        w, h = info["width"], info["height"]
        ten = "10" in info["pix_fmt"]
        ref8, err, _, rc = ffdecode(path, codec, "yuv420p", SWDEC.get(codec, ()))
        row = dict(clip=name, codec=codec, size=f"{w}x{h}", tenbit=ten)
        segs = segments(name, w, h)
        cells = []
        for p in paths:
            m = {}
            if p == "gst":
                out, errs, secs, rc = gst_decode(path, codec, w, h)
                m = compare(ref8, out, segs, 1, gst=True)
                m.update(nverr=errs, secs=round(secs, 1))
                if rc == "hang":
                    m["error"] = "gst pipeline hung (60 s timeout)"
                elif rc:
                    m["error"] = f"gst exit {rc}"
                v = verdict(m, close_ok=True)
            elif p == "va":
                if codec not in VA_CODECS:
                    cells.append(f"{'n/a':<34}")
                    continue
                pix = "p010le" if ten else "yuv420p"
                bpp = 2 if ten else 1
                ref = ffdecode(path, codec, pix, SWDEC.get(codec, ()))[0] if ten else ref8
                out, err, secs, rc = ffdecode(path, codec, pix, ["-hwaccel", "vaapi", "-hwaccel_device",
                                                                 "/dev/dri/renderD128"], env=vaenv)
                m = compare(ref, out, segs, bpp)
                m["secs"] = round(secs, 1)
                if "Failed setup for format vaapi" in err or rc:
                    m["error"] = (err.strip().splitlines() or ["rc=%d" % rc])[-1][:80]
                v = verdict(m, close_ok=False)
            if v == "FAIL":
                failed += 1
            m["verdict"] = v
            row[p] = m
            extra = f" frz={m['frz']}" if m.get("frz") else ""
            if m.get("nverr") is None and p == "gst":
                extra += " nverr=?"
            elif m.get("nverr"):
                extra += f" nverr={m['nverr']}"
            extra += " HANG" if m.get("error", "").startswith("gst pipeline hung") else (" ERR" if m.get("error") else "")
            cell = f"{v:5} {m['exact']}/{m['ref']}" + (f" out={m['out']}" if m['out'] != m['ref'] else "") \
                + (f" {m['minpsnr']}dB" if m['minpsnr'] < 99 else "") + extra
            cells.append(f"{cell:<34}")
        line = f"{name:34} {row.get('gst', row.get('va', {})).get('ref', '?'):>6}  " + "  ".join(cells)
        print(line, flush=True)
        lines.append(line)
        results.append(row)
    summary = f"{len(clips)} clips in {time.time() - t0:.0f}s, {failed} failed decode(s)"
    print(summary)
    lines.append(summary)
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    with open(os.path.join(args.corpus, f"results-{stamp}.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    with open(os.path.join(args.corpus, f"results-{stamp}.json"), "w") as f:
        json.dump(results, f, indent=1)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
