# SPDX-License-Identifier: GPL-3.0-or-later
#
# Writes OUT, a header holding kTranslationDigest, which the compiled-shader cache's key is made from: a
# hash of everything in the build that could change what the shader compiler answers. That is every file
# its code is made from, the C++ compiler and what it was told. No one lists the files: the sources are
# those of every library of this project the compiler program links, and the headers are the ones the C++
# compiler says they include, the system's too. Counting too much only compiles the shaders again;
# counting too little serves a wrong one.
#
#   cmake -DARGUMENTS=<file> -P translation_digest.cmake
#
# ARGUMENTS sets OUT, DEPFILE, ROOT (the project's folder), COMPILER, OPTIONS (its flags), HOW (any other
# words on how it is built), SOURCES, INCLUDES and DEFINITIONS. DEPFILE lists the files read, so that a
# changed header makes the build run this again.

cmake_minimum_required(VERSION 3.25)
include("${ARGUMENTS}")

# A target with none of them leaves an empty element.
list(FILTER OPTIONS EXCLUDE REGEX "^$")
list(FILTER INCLUDES EXCLUDE REGEX "^$")
list(FILTER DEFINITIONS EXCLUDE REGEX "^$")
set(flags ${OPTIONS})
foreach(include IN LISTS INCLUDES)
    list(APPEND flags "-I${include}")
endforeach()
foreach(definition IN LISTS DEFINITIONS)
    list(APPEND flags "-D${definition}")
endforeach()

# The files reading `source` takes, itself included, by their real paths.
function(files_read source out error_out)
    execute_process(COMMAND "${COMPILER}" ${flags} -M -MT digest "${source}"
                    OUTPUT_VARIABLE rule ERROR_VARIABLE error RESULT_VARIABLE result)
    set(files "")
    if(result EQUAL 0)
        string(REGEX REPLACE "^digest:" "" rule "${rule}")
        string(REGEX REPLACE "\\\\\r?\n" " " rule "${rule}")
        # A space inside a name is written "\ ".
        string(REPLACE "\\ " "\t" rule "${rule}")
        string(REGEX MATCHALL "[^ \n]+" names "${rule}")
        foreach(name IN LISTS names)
            string(REPLACE "\t" " " name "${name}")
            file(REAL_PATH "${name}" name)
            list(APPEND files "${name}")
        endforeach()
    endif()
    set(${out} "${files}" PARENT_SCOPE)
    set(${error_out} "${error}" PARENT_SCOPE)
endfunction()

execute_process(COMMAND "${COMPILER}" --version OUTPUT_VARIABLE version RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "${COMPILER} does not say which version it is")
endif()

set(read "")
foreach(source IN LISTS SOURCES)
    files_read("${source}" files error)
    # Nothing is listed for what is no source, an object file say.
    if(NOT files)
        message(FATAL_ERROR "The files ${source} reads cannot be listed:\n${error}")
    endif()
    list(APPEND read ${files})
endforeach()
if(NOT read)
    message(FATAL_ERROR "The shader translation has no sources")
endif()
list(REMOVE_DUPLICATES read)

# A file of this project by its place in it, never by where the project lies; another by its content.
file(REAL_PATH "${ROOT}" root)
set(manifest "")
foreach(file IN LISTS read)
    file(SHA256 "${file}" sum)
    cmake_path(IS_PREFIX root "${file}" NORMALIZE ours)
    if(ours)
        cmake_path(RELATIVE_PATH file BASE_DIRECTORY "${root}" OUTPUT_VARIABLE name)
        list(APPEND manifest "${name} ${sum}")
    else()
        list(APPEND manifest "library ${sum}")
    endif()
endforeach()
list(SORT manifest)
set(definitions ${DEFINITIONS})
list(SORT definitions)
string(REPLACE "${ROOT}" "" told "${definitions}\n${OPTIONS}\n${HOW}")
string(SHA256 digest "${manifest}\n${told}\n${version}")

list(JOIN manifest "\n//   " shown)
file(WRITE "${OUT}" "// Written by translation_digest.cmake from:\n//   ${shown}\n\n#pragma once\n\n#include <string_view>\n\n"
                    "inline constexpr std::string_view kTranslationDigest = \"${digest}\";\n")
string(REPLACE " " "\\ " escaped "${read}")
list(JOIN escaped " \\\n  " prerequisites)
string(REPLACE " " "\\ " target "${OUT}")
file(WRITE "${DEPFILE}" "${target}: ${prerequisites}\n")
