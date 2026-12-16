# SPDX-License-Identifier: GPL-3.0-or-later
#
# script_library.js as a C++ header, so that its process reads no file.
#   cmake -DIN=<script_library.js> -DOUT=<script_library.h> -P embed_library.cmake

file(READ "${IN}" text)
string(FIND "${text}" ")library\"" end)
if(NOT end EQUAL -1)
    message(FATAL_ERROR "${IN} holds )library\", which would end its C++ literal")
endif()
file(WRITE "${OUT}" "#pragma once\n#include <string_view>\nnamespace wallpaperx::we {\n"
                    "inline constexpr std::string_view kScriptLibrary = R\"library(${text})library\";\n}\n")
