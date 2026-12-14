#!/bin/bash
#
# Build the release .deb for a version tag on a host without Jetson Linux
# installed: unpacks NVIDIA's packages (downloaded with apt-get from the
# configured Jetson repository) into a staging directory and builds against
# them. Writes the .deb and SHA256SUMS to dist/.
#
#   packaging/build-release.sh [TAG]
#
# TAG defaults to GITHUB_REF_NAME and must equal the version in
# debian/changelog and meson.build.

set -euo pipefail

SYSROOT=""

readonly NVIDIA_PACKAGES=(
  nvidia-l4t-core
  nvidia-l4t-multimedia
  nvidia-l4t-multimedia-utils
  nvidia-l4t-jetson-multimedia-api
)

#######################################
# Fail unless the tag, debian/changelog and meson.build agree.
# Arguments:
#   Tag name.
#######################################
function check_version() {
  local tag="${1}" changelog meson
  changelog="$(dpkg-parsechangelog -S Version)"
  meson="$(sed -n "s/^ *version: '\([^']*\)'.*/\1/p" meson.build | head -1)"
  if ! [[ "${tag}" == "${changelog}" && "${tag}" == "${meson}" ]]; then
    echo "tag ${tag}, debian/changelog ${changelog} and meson.build ${meson} differ" >&2
    return 1
  fi
}

#######################################
# Download NVIDIA's packages and unpack them into a directory.
# Arguments:
#   Destination directory.
#######################################
function unpack_nvidia() {
  local sysroot="${1}" deb
  local downloads
  downloads="$(mktemp -d)"
  (cd "${downloads}" && apt-get download "${NVIDIA_PACKAGES[@]}")
  for deb in "${downloads}"/*.deb; do
    dpkg-deb -x "${deb}" "${sysroot}"
  done
  rm -rf "${downloads}"
}

function cleanup() {
  [[ -n "${SYSROOT}" ]] && rm -rf "${SYSROOT}"
}

function main() {
  local tag="${1:-${GITHUB_REF_NAME:-}}"
  if [[ -z "${tag}" ]]; then
    echo "usage: ${0} TAG" >&2
    return 2
  fi
  cd "$(dirname "${0}")/.."
  check_version "${tag}"

  SYSROOT="$(mktemp -d)"
  trap cleanup EXIT
  unpack_nvidia "${SYSROOT}"

  # -d: the Jetson Build-Depends are provided by the unpacked packages.
  NVIDIA_SYSROOT="${SYSROOT}" dpkg-buildpackage -b -us -uc -d

  rm -rf dist
  mkdir dist
  mv ../tegra-va-driver_"${tag}"_arm64.deb dist/
  rm -f ../tegra-va-driver_"${tag}"_arm64.{buildinfo,changes} \
    ../tegra-va-driver-dbgsym_"${tag}"_arm64.ddeb
  (cd dist && sha256sum ./*.deb >SHA256SUMS)
  ls -l dist
}

main "$@"
