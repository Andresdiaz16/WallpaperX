# SPDX-License-Identifier: GPL-2.0-or-later
#
# P4.423: the plugin carries a hash of its package's own files, so its build id, by which the daemon tells the
# loaded plugin from the installed one, changes with any of them.
#   cmake -DSOURCE_DIR=<kde/kpackage> -DSCRIPT=<write_package_id.cmake> -DPLUGIN=<built .so> -DSCRATCH=<dir>
#         -P package_id_test.cmake

set(d "${SCRATCH}/package-id-test")
file(REMOVE_RECURSE "${d}")
file(COPY "${SOURCE_DIR}/" DESTINATION "${d}/package")
set(failures 0)
macro(fail message)
    message("FAIL: ${message}")
    math(EXPR failures "${failures} + 1")
endmacro()
macro(package_id out)
    execute_process(COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${d}/package -DHEADER=${d}/package_id.h -P ${SCRIPT} RESULT_VARIABLE rc)
    file(READ "${d}/package_id.h" ${out})
    if(NOT rc EQUAL 0 OR NOT "${${out}}" MATCHES "^#define WALLPAPERX_PACKAGE_ID \"([0-9a-f]+)\"\n$")
        message(FATAL_ERROR "FAIL: ${SCRIPT} wrote no id: exit ${rc}, \"${${out}}\"")
    endif()
    set(${out} "${CMAKE_MATCH_1}")
endmacro()

# GOAL: P4.423 -- any file of the package changed gives another id, and the same files give the same one.
# WHY-THIS-SHAPE: every file in turn, put back each time; app_build_id's scratch files grade the hash itself but not
#   that this package's files are what is hashed.
# CONTROL: control_batch.sh 2026-12-14, reverted: backend/packaging/write_package_id.cmake hashing contents/ alone -> red,
#   "FAIL: P4.423: metadata.json changed leaves the package's id ...".
# COVERAGE-ASSERT: at least the six files the package has today were changed.
package_id(first)
file(GLOB_RECURSE files "${d}/package/*")
set(changed 0)
foreach(path IN LISTS files)
    file(RELATIVE_PATH name "${d}/package" "${path}")
    file(COPY_FILE "${path}" "${d}/kept")
    file(APPEND "${path}" " ")
    package_id(edited)
    if(edited STREQUAL first)
        fail("P4.423: ${name} changed leaves the package's id ${first}")
    endif()
    file(COPY_FILE "${d}/kept" "${path}")
    math(EXPR changed "${changed} + 1")
endforeach()
package_id(again)
if(NOT again STREQUAL first)
    fail("P4.423: the same files gave ${first} and then ${again}")
endif()
if(changed LESS 6)
    fail("P4.423: only ${changed} files of the package were changed")
endif()

# GOAL: P4.423 -- the built plugin holds the id of the package as it is now, and a build id made from its contents.
# WHY-THIS-SHAPE: sha1 is the linker's hash of the whole output, so a string in it that follows the package makes the
#   build id follow too. Linking the plugin twice, with one QML file edited, would say the same for a minute of building.
# CONTROL: control_batch.sh 2026-12-14, each alone, reverted (bytes restored, green again), backend/CMakeLists.txt: the id's command
#   without its DEPENDS and a line added to contents/ui/ConfigWatch.qml -> red, "... does not hold ..., the id of the package's
#   files as they are"; --build-id=sha1 made none -> red, "... has no sha1 build id".
file(STRINGS "${PLUGIN}" held REGEX "${first}")
if(NOT held)
    fail("P4.423: ${PLUGIN} does not hold ${first}, the id of the package's files as they are")
endif()
find_program(READELF readelf)
if(READELF)
    execute_process(COMMAND "${READELF}" -n "${PLUGIN}" OUTPUT_VARIABLE notes)
    if(NOT notes MATCHES "Build ID: ([0-9a-f]+)" OR NOT CMAKE_MATCH_1 MATCHES "^........................................$")
        fail("P4.423: ${PLUGIN} has no sha1 build id: ${notes}")
    endif()
endif()
file(REMOVE_RECURSE "${d}")
if(failures GREATER 0)
    message(FATAL_ERROR "${failures} check(s) failed")
endif()
# Only after the failures: ctest takes this line for a skip, whatever the exit status.
if(NOT READELF)
    message("NOT VERIFIED: readelf is not installed, so the plugin's build id is not read")
endif()
message("package_id: ${changed} files changed in turn, all checks passed")
