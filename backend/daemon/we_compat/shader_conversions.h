// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HLSL's silent conversions written into GLSL. The dialect's authors test against HLSL, which
// shortens a vector, spreads a number over one, and turns fractions, whole numbers and truths into
// one another where GLSL refuses. Language rules only: what a shader is named never matters.
//
// Reads untrusted text, so it runs where shader_translate.h does.

#include <expected>
#include <string>
#include <string_view>

namespace wallpaperx::we {

// `glsl`, a whole preprocessed GLSL 4.50 stage with its #version, declarations and layouts in place,
// with every such conversion spelled out, so that GLSL computes what HLSL does. The parameter block
// is untouched, and an input keeps its location; lines keep their numbers. On failure, what the
// stage does that HLSL refuses too or that this does not read, worded to follow "it". Never a guess:
// the result may still be refused by GLSL, but a type not known here is a failure.
std::expected<std::string, std::string> writeConversions(std::string_view glsl);

} // namespace wallpaperx::we
