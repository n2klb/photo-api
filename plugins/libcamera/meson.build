# SPDX-FileCopyrightText: 2026 Jolla Mobile Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

libcamera_dep = dependency('libcamera', required: true)
libjpeg_dep = dependency('libjpeg', required: true)

plugin_sources = [
  'libcamera-plugin.cpp',
]

plugin_library = shared_library(
  'photo-plugin-libcamera',
  plugin_sources,
  cpp_args: '-std=c++20',
  dependencies: [core_dep, egl_dep, libcamera_dep, libjpeg_dep],
  include_directories: [core_inc],
  install: true,
  install_dir: get_option('libdir') / 'photo-plugins'
)
