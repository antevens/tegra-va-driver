#!/bin/bash
#
# Decode each clip through this VA-API driver with FFmpeg and compare every
# frame against FFmpeg's software decoder (framemd5). Prints one line per clip.
#
#   tests/tegra/compare.sh [-b build-dir] [-e] clip...
#
# -e exports every surface before decoding, as Chromium does (needs
# build-dir/libexport-first.so).
#
# FFMPEG selects the ffmpeg binary (default: ffmpeg in PATH); it must have
# VA-API support. Exit status is non-zero if any clip differs or fails.

set -u

#######################################
# Print the per-frame checksums of a framemd5 file.
# Arguments:
#   Path to the framemd5 output.
#######################################
function sums() {
  grep -v '^#' "${1}" | awk -F, '{print $NF}'
}

#######################################
# Compare one clip and print its result line.
# Globals:
#   FFMPEG_BIN, FFPROBE_BIN, PRELOAD, TMP_DIR
# Arguments:
#   Clip path.
# Returns:
#   0 if every frame is identical, 1 otherwise.
#######################################
function compare_clip() {
  local clip="${1}"
  local fmt range vf rc start secs total decoded same result
  fmt="$("${FFPROBE_BIN}" -v error -select_streams v:0 -show_entries stream=pix_fmt \
    -of csv=p=0 "${clip}")"
  case "${fmt}" in
    *10*) fmt=p010le ;;
    *) fmt=yuv420p ;;
  esac
  # Pinned range: swscale may otherwise convert full-range frames differently.
  range="$("${FFPROBE_BIN}" -v error -select_streams v:0 -show_entries stream=color_range \
    -of csv=p=0 "${clip}")"
  [[ "${range}" == pc ]] || range=tv
  vf="scale=in_range=${range}:out_range=${range},format=${fmt}"

  "${FFMPEG_BIN}" -nostdin -hide_banner -loglevel error -i "${clip}" -an -vf "${vf}" \
    -f framemd5 - >"${TMP_DIR}/sw" 2>/dev/null
  start="$(date +%s.%N)"
  LD_PRELOAD="${PRELOAD}" "${FFMPEG_BIN}" -nostdin -hide_banner -loglevel error \
    -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -i "${clip}" -an -vf "${vf}" \
    -f framemd5 - >"${TMP_DIR}/hw" 2>"${TMP_DIR}/err"
  rc=$?
  secs="$(echo "$(date +%s.%N) - ${start}" | bc)"

  total="$(sums "${TMP_DIR}/sw" | wc -l)"
  decoded="$(sums "${TMP_DIR}/hw" | wc -l)"
  same="$(paste <(sums "${TMP_DIR}/sw") <(sums "${TMP_DIR}/hw") | awk '$1==$2' | wc -l)"
  # FFmpeg falls back to software decoding when VA-API setup fails.
  if grep -q 'Failed setup for format vaapi' "${TMP_DIR}/err"; then
    rc=1
    echo "hardware decoding was not used" >"${TMP_DIR}/err"
  fi
  result=PASS
  if ((rc != 0 || same != total || decoded != total)); then
    result=FAIL
  fi
  printf '%s %s: %s/%s frames identical (%s decoded), %.1fs%s\n' "${result}" \
    "$(basename "${clip}")" "${same}" "${total}" "${decoded}" "${secs}" \
    "$(grep -v NvMM "${TMP_DIR}/err" | head -1 | sed 's/^/ -- /')"
  [[ "${result}" == PASS ]]
}

function main() {
  local build status clip
  build="$(dirname "${0}")/../../build"
  if [[ "${1:-}" == -b ]]; then
    build="${2}"
    shift 2
  fi
  PRELOAD=""
  if [[ "${1:-}" == -e ]]; then
    PRELOAD="$(cd "${build}" && pwd)/libexport-first.so"
    shift
  fi
  FFMPEG_BIN="${FFMPEG:-ffmpeg}"
  FFPROBE_BIN="${FFMPEG_BIN%ffmpeg}ffprobe"
  LIBVA_DRIVERS_PATH="$(cd "${build}" && pwd)"
  export LIBVA_DRIVER_NAME=tegra LIBVA_DRIVERS_PATH
  TMP_DIR="$(mktemp -d)"
  trap 'rm -rf "${TMP_DIR}"' EXIT

  status=0
  for clip in "$@"; do
    compare_clip "${clip}" || status=1
  done
  return "${status}"
}

main "$@"
