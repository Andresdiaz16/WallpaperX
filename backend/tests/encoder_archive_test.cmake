# SPDX-License-Identifier: GPL-2.0-or-later
#
# P4.453: an archive of the picture encoder whose fingerprint is not the one the build names stops the configure.
#   cmake -DMODULE=<third_party/bc7enc.cmake> -DARCHIVE=<its archive> -DSCRATCH=<dir> -P encoder_archive_test.cmake

if(NOT EXISTS "${ARCHIVE}")
    message("NOT VERIFIED: the encoder's archive this tree was built from is gone: ${ARCHIVE}")
    return()
endif()
set(d "${SCRATCH}/encoder-archive-test")
file(REMOVE_RECURSE "${d}")
file(COPY_FILE "${ARCHIVE}" "${d}.changed")
# Byte 5 of a gzip file is its time stamp, which nothing unpacking it looks at.
execute_process(COMMAND sh -c "printf '\\125' | dd of=\"$1\" bs=1 seek=4 conv=notrunc" sh "${d}.changed" ERROR_QUIET RESULT_VARIABLE rc)
file(SHA256 "${ARCHIVE}" good)
file(SHA256 "${d}.changed" changed)
if(NOT rc EQUAL 0 OR good STREQUAL changed)
    message(FATAL_ERROR "FAIL (harness): the copy of the archive could not be changed")
endif()
file(WRITE "${d}/source/CMakeLists.txt" "cmake_minimum_required(VERSION 3.25)\nproject(encoder LANGUAGES CXX)\ninclude(\"${MODULE}\")\n")
macro(configure_with archive name)
    execute_process(COMMAND ${CMAKE_COMMAND} -S "${d}/source" -B "${d}/${name}" "-DWALLPAPERX_BC7ENC_ARCHIVE=${archive}" -DCMAKE_CXX_COMPILER_WORKS=1
                    RESULT_VARIABLE rc OUTPUT_VARIABLE said ERROR_VARIABLE said)
endmacro()

# GOAL: P4.453 -- a saved archive with another fingerprint stops the configure, which names the file and both fingerprints, and
#   nothing of it is unpacked.
# WHY-THIS-SHAPE: one byte is changed, in the gzip header, so the archive still unpacks whole: only the fingerprint can refuse it. The
#   same configure with the archive unchanged goes through, so nothing else of this small project stops it.
# CONTROL: control_batch.sh 2026-12-16 (T55a), each alone, restored green, backend/third_party/unpack_archive.cmake: the comparison made
#   if(FALSE) (a_taken) -> "FAIL: ... an archive with one byte changed is taken"; its message without the fingerprints (a_unnamed) ->
#   "FAIL: ... is refused without naming why ...".
configure_with("${ARCHIVE}" good)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "FAIL: P4.453: the encoder's own archive does not configure: ${said}")
endif()
configure_with("${d}.changed" changed)
string(REGEX REPLACE "[ \n]+" " " said "${said}")
if(rc EQUAL 0)
    message(FATAL_ERROR "FAIL: P4.453: an archive with one byte changed is taken")
endif()
string(FIND "${said}" "its SHA-256 is ${changed}, not ${good}" why)
string(FIND "${said}" "encoder-archive-test.changed is not bc7enc_rdo at" which)
file(GLOB unpacked "${d}/changed/bc7enc/*/bc7enc.cpp")
if(why EQUAL -1 OR which EQUAL -1 OR unpacked)
    message(FATAL_ERROR "FAIL: P4.453: an archive with one byte changed is refused without naming why, or is unpacked (${unpacked}): ${said}")
endif()
file(REMOVE_RECURSE "${d}")
file(REMOVE "${d}.changed")
message("encoder_archive: all checks passed")
