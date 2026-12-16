# SPDX-License-Identifier: GPL-3.0-or-later
#
# bc7enc (MIT or public domain), from the bc7enc_rdo repository, built into the daemon to compress scene pictures to
# BC7. Only the commit's fingerprint is kept here: its source never enters this tree. The archive is taken from
# WALLPAPERX_BC7ENC_ARCHIVE when given, else downloaded into the build tree, and refused unless its SHA-256 is the
# one below. Of it only bc7enc.cpp, bc7enc.h and the licence text are unpacked: the repository's bc7e.ispc is
# Apache 2.0 and must not be built in.
#
# Defines wallpaperx-bc7enc, a static library; WALLPAPERX_BC7ENC_LICENSE, its licence text for the install
# and the bundle; and WALLPAPERX_BC7ENC_KEPT_ARCHIVE, the archive, for another build to be given.

set(WALLPAPERX_BC7ENC_VERSION "b9438627eef73a1157e84201b6fa6eb2ffd6d9f0")
set(WALLPAPERX_BC7ENC_URL "https://github.com/richgel999/bc7enc_rdo/archive/${WALLPAPERX_BC7ENC_VERSION}.tar.gz")
set(WALLPAPERX_BC7ENC_SHA256 "bbb33d1dbb6178a3a2c044956c3cc0b8ea9fc2f2903824379dd86f87d53b64c6")
set(WALLPAPERX_BC7ENC_ARCHIVE "" CACHE FILEPATH
    "A saved copy of bc7enc_rdo's archive at commit ${WALLPAPERX_BC7ENC_VERSION}; empty downloads it")

set(_wx_bc7enc_dir "${CMAKE_CURRENT_BINARY_DIR}/bc7enc")
set(_wx_bc7enc_top "bc7enc_rdo-${WALLPAPERX_BC7ENC_VERSION}")
include("${CMAKE_CURRENT_LIST_DIR}/unpack_archive.cmake")
wallpaperx_unpack_archive(TITLE bc7enc_rdo VERSION ${WALLPAPERX_BC7ENC_VERSION}
    URL "${WALLPAPERX_BC7ENC_URL}" SHA256 ${WALLPAPERX_BC7ENC_SHA256} OPTION WALLPAPERX_BC7ENC_ARCHIVE
    DIR "${_wx_bc7enc_dir}" TOP "${_wx_bc7enc_top}" FILES bc7enc.cpp bc7enc.h LICENSE)

set(WALLPAPERX_BC7ENC_KEPT_ARCHIVE "${WALLPAPERX_UNPACKED_ARCHIVE}")
set(WALLPAPERX_BC7ENC_LICENSE "${_wx_bc7enc_dir}/${_wx_bc7enc_top}/LICENSE")
add_library(wallpaperx-bc7enc STATIC "${_wx_bc7enc_dir}/${_wx_bc7enc_top}/bc7enc.cpp")
target_include_directories(wallpaperx-bc7enc SYSTEM PUBLIC "${_wx_bc7enc_dir}/${_wx_bc7enc_top}")
# Not ours to warn about, and optimised in every build: a debug encoder takes many times as long.
target_compile_options(wallpaperx-bc7enc PRIVATE -w -O2)
set_target_properties(wallpaperx-bc7enc PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF POSITION_INDEPENDENT_CODE ON)
