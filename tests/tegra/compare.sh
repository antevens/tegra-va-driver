#!/bin/bash
# Decode each clip through this VA-API driver with FFmpeg and compare every
# frame against FFmpeg's software decoder (framemd5). Prints one line per clip.
#
#   tests/tegra/compare.sh [-b build-dir] [-e] clip...
#
# -e exports every surface before decoding, as Chromium does (needs
# build-dir/libexport-first.so); with TEGRA_VAAPI_ZERO_COPY=1 this tests
# direct decoding into exported block-linear surfaces.
#
# FFMPEG selects the ffmpeg binary (default: ffmpeg in PATH); it must have
# VA-API support. Exit status is non-zero if any clip differs or fails.
set -u
build=$(dirname "$0")/../../build
if [ "${1:-}" = -b ]; then
    build=$2
    shift 2
fi
preload=
if [ "${1:-}" = -e ]; then
    preload=$(cd "$build" && pwd)/libexport-first.so
    shift
fi
ffmpeg=${FFMPEG:-ffmpeg}
ffprobe=${ffmpeg%ffmpeg}ffprobe
export LIBVA_DRIVER_NAME=tegra LIBVA_DRIVERS_PATH=$(cd "$build" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sums() { grep -v '^#' "$1" | awk -F, '{print $NF}'; }
status=0
for clip in "$@"; do
    fmt=$("$ffprobe" -v error -select_streams v:0 -show_entries stream=pix_fmt -of csv=p=0 "$clip")
    case $fmt in *10*) fmt=p010le ;; *) fmt=yuv420p ;; esac
    # Pin the range: otherwise swscale may convert full-range software and
    # hardware frames differently and report a false mismatch.
    range=$("$ffprobe" -v error -select_streams v:0 -show_entries stream=color_range -of csv=p=0 "$clip")
    [ "$range" = pc ] || range=tv
    vf=scale=in_range=$range:out_range=$range,format=$fmt
    "$ffmpeg" -nostdin -hide_banner -loglevel error -i "$clip" -an -vf $vf \
        -f framemd5 - >"$tmp/sw" 2>/dev/null
    start=$(date +%s.%N)
    LD_PRELOAD=$preload "$ffmpeg" -nostdin -hide_banner -loglevel error -hwaccel vaapi \
        -hwaccel_device /dev/dri/renderD128 -i "$clip" -an -vf $vf \
        -f framemd5 - >"$tmp/hw" 2>"$tmp/err"
    rc=$?
    secs=$(echo "$(date +%s.%N) - $start" | bc)
    total=$(sums "$tmp/sw" | wc -l)
    decoded=$(sums "$tmp/hw" | wc -l)
    same=$(paste <(sums "$tmp/sw") <(sums "$tmp/hw") | awk '$1==$2' | wc -l)
    result=PASS
    # FFmpeg silently falls back to software decoding if VA-API setup fails.
    if grep -q 'Failed setup for format vaapi' "$tmp/err"; then
        rc=1
        echo "hardware decoding was not used" >"$tmp/err"
    fi
    if [ "$rc" -ne 0 ] || [ "$same" -ne "$total" ] || [ "$decoded" -ne "$total" ]; then
        result=FAIL
        status=1
    fi
    printf '%s %s: %s/%s frames identical (%s decoded), %.1fs%s\n' "$result" \
        "$(basename "$clip")" "$same" "$total" "$decoded" "$secs" \
        "$(grep -v NvMM "$tmp/err" | head -1 | sed 's/^/ -- /')"
done
exit $status
