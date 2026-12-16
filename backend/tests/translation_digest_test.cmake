# SPDX-License-Identifier: GPL-3.0-or-later
#
# The compiled-shader cache key's sources part (daemon/we_compat/translation_digest.cmake), run on copies
# of the sources it is made from.
#
#   cmake -DARGUMENTS=<the build's arguments.cmake> -DBC7ENC_ARCHIVE=<the encoder's> -DQUICKJS_ARCHIVE=<the script engine's:
#         so that configuring the project here downloads nothing> [-DMULTI_CONFIG=ON] -P translation_digest_test.cmake
#
# MULTI_CONFIG runs the check of a generator of several build types alone, which needs ninja.
#
# GOAL: the digest is the same wherever the sources and the build folder lie and whatever an unrelated
#       source says; it changes with any file the compiler's code is made from, whatever its ending, a
#       header reached only through another and one outside the project included, the code that limits a
#       program's child too, and with a definition, a flag, the build type and the C++ compiler; a source
#       that cannot be read fails the build.
# WHY-THIS-SHAPE: the script runs on the very sources the build gave it, copied, so a translation source
#       the build did not pass it is missing here too and is named below.
# CONTROL: each alone: backend/daemon/we_compat/translation_digest.cmake without the files' sums, a
#       library's sum, the options, HOW, the definitions, the compiler's version, or the files listed in
#       DEPFILE; naming files by their whole path; passing over an unreadable source, and one ending in
#       .cc -> each thing's own line; backend/CMakeLists.txt leaving compiler_server.cpp out -> "FAIL: the
#       build counts compiler_server.cpp". Each restored (T42a).

cmake_minimum_required(VERSION 3.25)
set(script "${CMAKE_CURRENT_LIST_DIR}/../daemon/we_compat/translation_digest.cmake")
include("${ARGUMENTS}")
set(built "${OUT}")
set(temporary "$ENV{TMPDIR}")
if(temporary STREQUAL "")
    set(temporary "/tmp")
endif()
# A folder of this run's own, as it is removed whole.
string(RANDOM LENGTH 12 unique)
set(scratch "${temporary}/translation_digest.${unique}")
file(MAKE_DIRECTORY "${scratch}")
set(failures 0)

function(check what)
    if(${ARGN})
        message(STATUS "PASS: ${what}")
    else()
        message(STATUS "FAIL: ${what}")
        math(EXPR count "${failures} + 1")
        set(failures ${count} PARENT_SCOPE)
    endif()
endfunction()

function(digest_in header out)
    set(digest "none")
    if(EXISTS "${header}")
        file(STRINGS "${header}" line REGEX "kTranslationDigest = ")
        string(REGEX MATCH "\"[0-9a-f]+\"" digest "${line}")
    endif()
    set(${out} "${digest}" PARENT_SCOPE)
endfunction()

# Of the copy in `place`, built into `place`/build `name`, with `more` definitions.
set(runs 0)
function(digest_of place out more)
    math(EXPR run "${runs} + 1")
    set(runs ${run} PARENT_SCOPE)
    set(folder "${place}/build ${run}")
    string(REPLACE "${ROOT}" "${place}/" sources "${SOURCES}")
    string(REPLACE "${ROOT}" "${place}/" includes "${INCLUDES}")
    file(WRITE "${folder}/arguments.cmake"
"set(OUT \"${folder}/digest.h\")
set(DEPFILE \"${folder}/digest.d\")
set(ROOT \"${place}\")
set(COMPILER \"${COMPILER}\")
set(OPTIONS \"${OPTIONS}\")
set(HOW \"${HOW}\")
set(SOURCES \"${sources}\")
set(INCLUDES \"${includes};${scratch}/outside\")
set(DEFINITIONS \"${DEFINITIONS};${more}\")
")
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DARGUMENTS=${folder}/arguments.cmake" -P "${script}"
                    RESULT_VARIABLE result OUTPUT_QUIET ERROR_VARIABLE error)
    set(digest "failed")
    if(result EQUAL 0)
        digest_in("${folder}/digest.h" digest)
    else()
        message(STATUS "  ${error}")
    endif()
    set(${out} "${digest}" PARENT_SCOPE)
endfunction()

if(NOT MULTI_CONFIG)

list(TRANSFORM SOURCES REPLACE ".*/" "" OUTPUT_VARIABLE names)
foreach(source shader_translate.cpp shader_conversions.cpp shader_annotations.cpp shader_program.cpp json_document.cpp compiler_server.cpp confinement.cpp)
    check("the build counts ${source}" source IN_LIST names)
endforeach()
check("the build does not count the scene reader" NOT scene.cpp IN_LIST names)

set(first "${scratch}/first")
set(second "${scratch}/a second place")
foreach(place "${first}" "${second}")
    file(COPY "${ROOT}backend/daemon/we_compat" DESTINATION "${place}/backend/daemon")
    file(COPY "${ROOT}shared" DESTINATION "${place}")
endforeach()
file(WRITE "${scratch}/outside/outside.h" "// a library's header\n")

digest_in("${built}" of_build)
digest_of("${first}" base "")
digest_of("${second}" moved "")
check("the same sources in another folder, built elsewhere, give the build's own digest"
      base STREQUAL of_build AND moved STREQUAL of_build)

function(changed_by what file text expectation)
    file(READ "${file}" before)
    file(APPEND "${file}" "${text}")
    digest_of("${first}" after "")
    set(runs ${runs} PARENT_SCOPE)
    file(WRITE "${file}" "${before}")
    if(expectation STREQUAL "same")
        check("${what} changes nothing" after STREQUAL base)
    else()
        check("${what} changes the digest" NOT after STREQUAL base AND NOT after STREQUAL "failed")
    endif()
    set(failures ${failures} PARENT_SCOPE)
endfunction()
set(we_compat "${first}/backend/daemon/we_compat")
changed_by("a line in a translation source" "${we_compat}/shader_conversions.cpp" "//\n" differs)
changed_by("a line in a header two includes away" "${we_compat}/texture_format.h" "//\n" differs)
changed_by("a line in the scene reader" "${we_compat}/scene.cpp" "//\n" same)
changed_by("a line in the package reader's header" "${we_compat}/package.h" "//\n" same)
changed_by("a line in the code that limits a program's child" "${we_compat}/compiler_server.cpp" "//\n" differs)

digest_of("${first}" defined "SOMETHING=1")
check("a definition changes the digest" NOT defined STREQUAL base AND NOT defined STREQUAL "failed")

# One of the build's own settings changed at a time. The compiler is a script that is the build's but for its version.
file(WRITE "${scratch}/compiler" "#!/bin/sh\nif [ \"$1\" = --version ]; then echo another; else exec '${COMPILER}' \"$@\"; fi\n")
file(CHMOD "${scratch}/compiler" PERMISSIONS OWNER_READ OWNER_EXECUTE)
foreach(setting OPTIONS HOW COMPILER)
    set(kept "${${setting}}")
    if(setting STREQUAL "OPTIONS")
        set(what "a flag")
        list(APPEND OPTIONS -O1)
    elseif(setting STREQUAL "HOW")
        set(what "the build type")
        set(HOW "Debug")
    else()
        set(what "another version of the C++ compiler")
        set(COMPILER "${scratch}/compiler")
    endif()
    digest_of("${first}" set_so "")
    check("${what} changes the digest" NOT set_so STREQUAL base AND NOT set_so STREQUAL "failed")
    set(${setting} "${kept}")
endforeach()

file(WRITE "${we_compat}/other_ending.cc" "// counted\n")
set(kept "${SOURCES}")
list(APPEND SOURCES "${ROOT}backend/daemon/we_compat/other_ending.cc")
digest_of("${first}" other "")
check("a source of another ending changes the digest" NOT other STREQUAL base AND NOT other STREQUAL "failed")
set(SOURCES "${kept}")

# A header no one has told the build about, inside the project and outside it.
file(WRITE "${we_compat}/newcomer.h" "// new\n")
file(APPEND "${we_compat}/shader_program.h" "#include \"newcomer.h\"\n#include <outside.h>\n")
digest_of("${first}" base "")
changed_by("a line in a header added since" "${we_compat}/newcomer.h" "//\n" differs)
changed_by("a line in a library's header" "${scratch}/outside/outside.h" "//\n" differs)
file(READ "${first}/build ${runs}/digest.d" rule)
string(FIND "${rule}" "/newcomer.h" at)
check("the build is told of the header added since" at GREATER -1)

file(REMOVE "${we_compat}/newcomer.h")
digest_of("${first}" unreadable "")
check("a header that cannot be read fails the build" unreadable STREQUAL "failed")

endif()

# GOAL: what the build tells the linker is in the words the digest is made from, whether a target, the
#       whole build or one build type says it, and a flag that brings in code the digest cannot cover stops
#       the build and is named; a generator of several build types gives each its own words.
# WHY-THIS-SHAPE: the project itself is configured, not built, since its own CMakeLists.txt gathers these
#       words; that another HOW gives another digest is checked above. The three places say three flags, so
#       that one configure shows which were counted. It is given this build's own places of libraries, and
#       configured once as it is first, so that a project that cannot be configured here is not taken for a
#       flag refused.
# CONTROL: backend/CMakeLists.txt, each alone: the whole build's, the build type's and a target's link
#       flags not counted -> the three "counted" lines; the link flags, the compile flags and the targets'
#       not searched for code -> the three "stops the build" lines; one folder for every build type, and
#       every type given each type's flags -> "FAIL: each build type of a generator of several". Each
#       restored (T42a). One of each kind again with the encoder's archive given (T52d): the build type's flags not
#       counted, no flag searched for code, every type given each type's flags.
cmake_path(GET built PARENT_PATH tree)
cmake_path(GET tree PARENT_PATH tree)
cmake_path(GET tree PARENT_PATH tree)
file(STRINGS "${tree}/CMakeCache.txt" places REGEX "^(CMAKE_PREFIX_PATH|CMAKE_TOOLCHAIN_FILE|[^:]*_DIR):(PATH|FILEPATH|STRING|UNINITIALIZED)=.")
set(locations "")
list(FILTER places EXCLUDE REGEX "^FETCHCONTENT|-NOTFOUND$")
foreach(place IN LISTS places)
    if(place MATCHES "^([^:]*):([A-Z]+)=(.*)$")
        string(APPEND locations "set(${CMAKE_MATCH_1} [==[${CMAKE_MATCH_3}]==] CACHE STRING \"\")\n")
    endif()
endforeach()
file(WRITE "${scratch}/locations.cmake" "${locations}")
set(configures 0)
function(configured out)
    math(EXPR configure "${configures} + 1")
    set(configures ${configure} PARENT_SCOPE)
    set(folder "${scratch}/configured ${configure}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -C "${scratch}/locations.cmake" -S "${ROOT}backend" -B "${folder}"
                            "-DCMAKE_CXX_COMPILER=${COMPILER}" -DWALLPAPERX_BUILD_KDE_PLUGIN=OFF
                            "-DWALLPAPERX_BC7ENC_ARCHIVE=${BC7ENC_ARCHIVE}"
                            "-DWALLPAPERX_QUICKJS_ARCHIVE=${QUICKJS_ARCHIVE}" ${ARGN}
                    RESULT_VARIABLE result OUTPUT_QUIET ERROR_VARIABLE error)
    if(result EQUAL 0)
        set(error "")
        file(GLOB files "${folder}/translation_digest/*/arguments.cmake")
        foreach(file IN LISTS files)
            include("${file}")
            string(APPEND error "<${HOW}|${OPTIONS}>")
        endforeach()
    else()
        string(PREPEND error "failed: ")
    endif()
    set(${out} "${error}" PARENT_SCOPE)
endfunction()
function(configurable)
    configured(said)
    if(NOT said MATCHES "^<")
        file(REMOVE_RECURSE "${scratch}")
        message(FATAL_ERROR "FAIL (harness): the project cannot be configured here, so its link flags were not checked: ${said}")
    endif()
    set(configures ${configures} PARENT_SCOPE)
endfunction()

if(NOT MULTI_CONFIG)
    configurable()
    file(WRITE "${scratch}/counted.cmake" "add_link_options(-Wl,-z,separate-code)\n")
    file(WRITE "${scratch}/refused.cmake" "add_link_options(-static-libgcc)\n")
    configured(said -DCMAKE_EXE_LINKER_FLAGS=-Wl,-z,nodlopen -DCMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO=-Wl,-z,noexecstack
                    "-DCMAKE_PROJECT_INCLUDE=${scratch}/counted.cmake")
    foreach(place_flag "the whole build's=nodlopen" "one build type's=noexecstack" "a target's=separate-code")
        string(REPLACE "=" ";" place_flag "${place_flag}")
        list(GET place_flag 0 place)
        list(GET place_flag 1 flag)
        check("counted: ${place} link flag" said MATCHES "^<RelWithDebInfo[^|]* -Wl,-z,${flag}[ |]")
    endforeach()
    if(failures GREATER 0)
        message(STATUS "  the words: ${said}")
    endif()
    foreach(given CMAKE_EXE_LINKER_FLAGS=-static-libgcc CMAKE_CXX_FLAGS=-static-libgcc "CMAKE_PROJECT_INCLUDE=${scratch}/refused.cmake")
        configured(said "-D${given}")
        string(REPLACE "${scratch}/" "" shown "${given}")
        check("stops the build, named: ${shown}" said MATCHES "^failed: .*(The flag|links) -static-libgcc ")
        if(NOT said MATCHES "^failed: .* -static-libgcc ")
            message(STATUS "  ${said}")
        endif()
    endforeach()
else()
    find_program(ninja ninja)
    if(ninja)
        configurable()
        configured(said -G "Ninja Multi-Config" -DCMAKE_EXE_LINKER_FLAGS_DEBUG=-Wl,-z,nodlopen)
        check("each build type of a generator of several has its own words"
              said MATCHES "^<Debug[^|]* -Wl,-z,nodlopen[^>]*><RelWithDebInfo[^>]*-O2[^>]*><Release[^>]*-O3[^>]*>$" AND NOT said MATCHES "<Re[^>]*nodlopen")
        if(failures GREATER 0)
            message(STATUS "  the words: ${said}")
        endif()
    else()
        message(STATUS "NOT VERIFIED: a generator of several build types, as there is no ninja here")
    endif()
endif()

file(REMOVE_RECURSE "${scratch}")
if(failures GREATER 0)
    message(FATAL_ERROR "translation_digest_test: ${failures} failed")
endif()
message(STATUS "translation_digest_test: ALL PASSED")
