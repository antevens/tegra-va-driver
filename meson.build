project(
  'tegra-va-driver', 'cpp', 'c',
  version: '0.3.6',
  meson_version: '>=0.61.0',
  license: 'MIT',
  default_options: ['cpp_std=c++17', 'warning_level=2'],
)

va = dependency('libva', version: '>=1.10')
drm = dependency('libdrm')
threads = dependency('threads')
cpp = meson.get_compiler('cpp')

# NVIDIA Jetson Linux (L4T) multimedia: libnvv4l2 (V4L2 NVDEC access) and
# libnvbufsurface/libnvbufsurftransform (surface allocation, VIC copies), plus the Jetson Multimedia API headers.
nvidia_libdir = get_option('nvidia_libdir')
nvv4l2 = cpp.find_library('nvv4l2', dirs: nvidia_libdir)
nvbufsurface = cpp.find_library('nvbufsurface', dirs: nvidia_libdir)
nvbufsurftransform = cpp.find_library('nvbufsurftransform', dirs: nvidia_libdir)
mmapi_include = include_directories(get_option('mmapi_include'), is_system: true)

sources = files(
  'src/backend.cpp',
  'src/av1.cpp',
  'src/decoder.cpp',
  'src/h264.cpp',
  'src/hevc.cpp',
  'src/nvvideo-fix.cpp',
  'src/surface-copy.cpp',
  'src/cpu-copy.cpp',
  'src/tegra.cpp',
  'src/tegra-vpp.cpp',
  'src/vp9.cpp',
)
headers = files('src/internal.hpp', 'src/tegra.hpp')
driver_install_dir = get_option('libdir') / 'dri'

shared_library(
  'tegra_drv_video',
  sources,
  dependencies: [va, drm, threads, nvv4l2, nvbufsurface, nvbufsurftransform],
  include_directories: mmapi_include,
  name_prefix: '',
  build_rpath: nvidia_libdir,
  install_rpath: nvidia_libdir,
  install: true,
  install_dir: driver_install_dir,
)

# Preload shim that lets Chromium's ANGLE-on-EGL run on NVIDIA's Jetson X server
# (EGL config/visual depth match, DRI3Open answered with an NVIDIA render node).
egl = dependency('egl')
x11 = dependency('x11')
xcb = dependency('xcb')
xcb_dri3 = dependency('xcb-dri3')
dl = cpp.find_library('dl')
shim_dir = get_option('libdir') / 'egl-visual-fix'
gbm = dependency('gbm')
shared_library('egl-visual-fix', 'tools/egl-visual-fix/egl-visual-fix.c',
  dependencies: [egl, x11, drm, dl, threads], link_args: ['-Wl,--no-as-needed'],
  install: true, install_dir: shim_dir)
shared_library('egl-visual-fix-preload',
  'tools/egl-visual-fix/egl-visual-fix-preload.c', 'tools/egl-visual-fix/dri3-open-fix.c',
  'tools/egl-visual-fix/gbm-p010-fix.c', 'tools/egl-visual-fix/shim-scope.c',
  dependencies: [xcb, xcb_dri3, gbm, drm, dl, threads], link_args: ['-Wl,--no-as-needed'],
  install: true, install_dir: shim_dir)

executable('tegra-video-boost', 'tools/tegra-video-boost.c', install: true,
           install_dir: get_option('sbindir'))
install_data('packaging/systemd/tegra-video-boost.service',
             'packaging/systemd/tegra-video-boost.socket',
             install_dir: '/lib/systemd/system')
install_data('README.md', install_dir: get_option('datadir') / 'doc' / meson.project_name())
install_data('LICENSE', install_dir: get_option('datadir') / 'licenses' / meson.project_name())

# Test helper (not installed): see tests/tegra/compare.sh -e.
shared_library('export-first', 'tests/tegra/export-first.c', dependencies: [va, dl],
  install: false)

formatter = find_program('clang-format', required: false)
if formatter.found()
  run_target('format', command: [formatter, '-i', '--style=file', sources, headers])
  run_target('format-check', command: [formatter, '--dry-run', '--Werror', '--style=file', sources, headers])
endif
