# SPDX-License-Identifier: GPL-2.0-or-later
#
# Writes HEADER, which defines WALLPAPERX_PACKAGE_ID as a hash of the files under SOURCE_DIR. Run at build
# time for kde/package_id.cpp.

foreach(var SOURCE_DIR HEADER)
    if(NOT DEFINED ${var} OR "${${var}}" STREQUAL "")
        message(FATAL_ERROR "write_package_id.cmake: ${var} is not set")
    endif()
endforeach()

include("${CMAKE_CURRENT_LIST_DIR}/content_id.cmake")
wallpaperx_content_id("${SOURCE_DIR}" id)
file(WRITE "${HEADER}" "#define WALLPAPERX_PACKAGE_ID \"${id}\"\n")
