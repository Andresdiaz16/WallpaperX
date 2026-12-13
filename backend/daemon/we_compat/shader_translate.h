// SPDX-License-Identifier: GPL-2.0-or-later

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
// A sentence naming the shader and what is wrong on failure, glslang running out of memory included:
// why the second try failed, then the errors of the stage as written.
std::expected<Program, std::string> translateProgram(const ProgramInput& input);

} // namespace wallpaperx::we
