# SPDX-License-Identifier: GPL-3.0-or-later
#
# QuickJS-ng (MIT), the JavaScript engine scene scripts run in, built into wallpaperx-scene-scripts. Only the release's
# fingerprint is kept here: its source never enters this tree. The archive is taken from WALLPAPERX_QUICKJS_ARCHIVE
# when given, else downloaded into the build tree, and refused unless its SHA-256 is the one below. Its quickjs-libc.c,
# which gives scripts files, processes and the environment, is neither unpacked nor built.
#
# Defines wallpaperx-quickjs, a static library; WALLPAPERX_QUICKJS_LICENSE, its licence text for the install
# and the bundle; and WALLPAPERX_QUICKJS_KEPT_ARCHIVE, the archive, for another build to be given.

enable_language(C)

set(WALLPAPERX_QUICKJS_VERSION "0.18.0")
set(WALLPAPERX_QUICKJS_URL "https://github.com/quickjs-ng/quickjs/archive/refs/tags/v${WALLPAPERX_QUICKJS_VERSION}.tar.gz")
set(WALLPAPERX_QUICKJS_SHA256 "28bcd89aa3683fd2a946537e5ce3f11cc46b5cbf3383c7561aaef3df5ff9f1dd")
set(WALLPAPERX_QUICKJS_ARCHIVE "" CACHE FILEPATH
    "A saved copy of QuickJS-ng's source archive, version ${WALLPAPERX_QUICKJS_VERSION}; empty downloads it")

set(_wx_quickjs_dir "${CMAKE_CURRENT_BINARY_DIR}/quickjs")
set(_wx_quickjs_top "quickjs-${WALLPAPERX_QUICKJS_VERSION}")
include("${CMAKE_CURRENT_LIST_DIR}/unpack_archive.cmake")
wallpaperx_unpack_archive(TITLE QuickJS-ng VERSION ${WALLPAPERX_QUICKJS_VERSION}
    URL "${WALLPAPERX_QUICKJS_URL}" SHA256 ${WALLPAPERX_QUICKJS_SHA256} OPTION WALLPAPERX_QUICKJS_ARCHIVE
    DIR "${_wx_quickjs_dir}" TOP "${_wx_quickjs_top}"
    FILES quickjs.c quickjs.h quickjs-atom.h quickjs-opcode.h quickjs-c-atomics.h cutils.h list.h dtoa.c dtoa.h
          libregexp.c libregexp.h libregexp-opcode.h libunicode.c libunicode.h libunicode-table.h
          builtin-array-fromasync.h builtin-iterator-zip-keyed.h builtin-iterator-zip.h LICENSE)

set(WALLPAPERX_QUICKJS_KEPT_ARCHIVE "${WALLPAPERX_UNPACKED_ARCHIVE}")
set(WALLPAPERX_QUICKJS_LICENSE "${_wx_quickjs_dir}/${_wx_quickjs_top}/LICENSE")
add_library(wallpaperx-quickjs STATIC)
foreach(_wx_file quickjs.c dtoa.c libregexp.c libunicode.c)
    target_sources(wallpaperx-quickjs PRIVATE "${_wx_quickjs_dir}/${_wx_quickjs_top}/${_wx_file}")
endforeach()
target_include_directories(wallpaperx-quickjs SYSTEM PUBLIC "${_wx_quickjs_dir}/${_wx_quickjs_top}")
target_compile_definitions(wallpaperx-quickjs PRIVATE _GNU_SOURCE QUICKJS_NG_BUILD)
# Not ours to warn about, and optimised in every build. The signedness of char is what its own build sets.
target_compile_options(wallpaperx-quickjs PRIVATE -w -O2 -funsigned-char)
target_link_libraries(wallpaperx-quickjs PUBLIC m)
set_target_properties(wallpaperx-quickjs PROPERTIES C_STANDARD 11 C_EXTENSIONS ON AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
