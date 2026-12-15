# SPDX-License-Identifier: GPL-2.0-or-later
#
# bc7enc (MIT or public domain), from the bc7enc_rdo repository, built into the daemon to compress scene pictures to
# BC7. Only the commit's fingerprint is kept here: its source never enters this tree. The archive is taken from
# WALLPAPERX_BC7ENC_ARCHIVE when given, else downloaded into the build tree, and refused unless its SHA-256 is the
# one below. Of it only bc7enc.cpp, bc7enc.h and the licence text are unpacked: the repository's bc7e.ispc is
# Apache 2.0 and must not be built in.
#
# Defines wallpaperx-bc7enc, a static library, and WALLPAPERX_BC7ENC_LICENSE, its licence text for the install
# and the bundle.

set(WALLPAPERX_BC7ENC_VERSION "b9438627eef73a1157e84201b6fa6eb2ffd6d9f0")
set(WALLPAPERX_BC7ENC_URL "https://github.com/richgel999/bc7enc_rdo/archive/${WALLPAPERX_BC7ENC_VERSION}.tar.gz")
set(WALLPAPERX_BC7ENC_SHA256 "bbb33d1dbb6178a3a2c044956c3cc0b8ea9fc2f2903824379dd86f87d53b64c6")
set(WALLPAPERX_BC7ENC_ARCHIVE "" CACHE FILEPATH
    "A saved copy of bc7enc_rdo's archive at commit ${WALLPAPERX_BC7ENC_VERSION}; empty downloads it")

set(_wx_bc7enc_dir "${CMAKE_CURRENT_BINARY_DIR}/bc7enc")
set(_wx_bc7enc_top "bc7enc_rdo-${WALLPAPERX_BC7ENC_VERSION}")
set(_wx_bc7enc_files
    "${_wx_bc7enc_top}/bc7enc.cpp"
    "${_wx_bc7enc_top}/bc7enc.h"
    "${_wx_bc7enc_top}/LICENSE")
set(_wx_bc7enc_stamp "${_wx_bc7enc_dir}/unpacked-${WALLPAPERX_BC7ENC_SHA256}")

if(NOT EXISTS "${_wx_bc7enc_stamp}")
    if(WALLPAPERX_BC7ENC_ARCHIVE)
        set(_wx_bc7enc_archive "${WALLPAPERX_BC7ENC_ARCHIVE}")
        if(NOT EXISTS "${_wx_bc7enc_archive}")
            message(FATAL_ERROR "WALLPAPERX_BC7ENC_ARCHIVE names ${_wx_bc7enc_archive}, which does not exist")
        endif()
    else()
        set(_wx_bc7enc_archive "${_wx_bc7enc_dir}/${_wx_bc7enc_top}.tar.gz")
        message(STATUS "Downloading bc7enc_rdo ${WALLPAPERX_BC7ENC_VERSION} from ${WALLPAPERX_BC7ENC_URL}")
        file(DOWNLOAD "${WALLPAPERX_BC7ENC_URL}" "${_wx_bc7enc_archive}" STATUS _wx_bc7enc_status TLS_VERIFY ON)
        list(GET _wx_bc7enc_status 0 _wx_bc7enc_code)
        if(NOT _wx_bc7enc_code EQUAL 0)
            file(REMOVE "${_wx_bc7enc_archive}")
            message(FATAL_ERROR "bc7enc_rdo ${WALLPAPERX_BC7ENC_VERSION} could not be downloaded (${_wx_bc7enc_status}); "
                                "give a saved copy of ${WALLPAPERX_BC7ENC_URL} as WALLPAPERX_BC7ENC_ARCHIVE")
        endif()
    endif()
    file(SHA256 "${_wx_bc7enc_archive}" _wx_bc7enc_found)
    if(NOT _wx_bc7enc_found STREQUAL WALLPAPERX_BC7ENC_SHA256)
        message(FATAL_ERROR "${_wx_bc7enc_archive} is not bc7enc_rdo at ${WALLPAPERX_BC7ENC_VERSION}: its SHA-256 is "
                            "${_wx_bc7enc_found}, not ${WALLPAPERX_BC7ENC_SHA256}")
    endif()
    file(REMOVE_RECURSE "${_wx_bc7enc_dir}/${_wx_bc7enc_top}")
    file(ARCHIVE_EXTRACT INPUT "${_wx_bc7enc_archive}" DESTINATION "${_wx_bc7enc_dir}" PATTERNS ${_wx_bc7enc_files})
    foreach(_wx_file IN LISTS _wx_bc7enc_files)
        if(NOT EXISTS "${_wx_bc7enc_dir}/${_wx_file}")
            message(FATAL_ERROR "bc7enc_rdo's archive holds no ${_wx_file}")
        endif()
    endforeach()
    file(TOUCH "${_wx_bc7enc_stamp}")
endif()

set(WALLPAPERX_BC7ENC_LICENSE "${_wx_bc7enc_dir}/${_wx_bc7enc_top}/LICENSE")
add_library(wallpaperx-bc7enc STATIC "${_wx_bc7enc_dir}/${_wx_bc7enc_top}/bc7enc.cpp")
target_include_directories(wallpaperx-bc7enc SYSTEM PUBLIC "${_wx_bc7enc_dir}/${_wx_bc7enc_top}")
# Not ours to warn about, and optimised in every build: a debug encoder takes many times as long.
target_compile_options(wallpaperx-bc7enc PRIVATE -w -O2)
set_target_properties(wallpaperx-bc7enc PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF POSITION_INDEPENDENT_CODE ON)
