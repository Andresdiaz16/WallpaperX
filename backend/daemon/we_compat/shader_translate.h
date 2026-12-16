// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Wallpaper Engine's shader dialect to Vulkan SPIR-V (docs/phase4/spec_shaders.md). Runs shaderc on
// untrusted text, which a 40 KB source can crash by stack overflow, so the daemon never calls this:
// only the compiler process does (shader_compiler.h), and tests on shaders of their own.

#include "shader_program.h"

#include <expected>
#include <string>
#include <string_view>

namespace wallpaperx::we {

// Our definitions of the dialect's language-level names (texSample2D, mul, saturate, CASTn, ...),
// put before every stage's source.
std::string_view dialectHeader();

// Each stage is compiled as written; only one GLSL refuses is tried again, with HLSL's silent
// conversions spelled out (shader_conversions.h). A stage converted and one not fit together.
// A sentence naming the shader and what is wrong on failure: why the second try failed, then the
// errors of the stage as written. Throws std::bad_alloc when memory runs out, or when shaderc fails
// inside without saying why, which is probably that: never a word about the shader, as answers are cached.
std::expected<Program, std::string> translateProgram(const ProgramInput& input);

// The compiler process's whole answer to an encoded ProgramInput: 'P' and the encoded Program, or 'E'
// and why there is none. Throws as translateProgram() does.
std::string answerRequest(std::string_view request);

// Compiles a program of our own and keeps what glslang built to do it, which is slow to build and
// which it otherwise drops after each program: later ones here, or in a process forked from this one,
// start from it. False when that program does not compile.
bool prepareTranslation();

} // namespace wallpaperx::we
