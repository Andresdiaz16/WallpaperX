// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// What Wallpaper Engine's shaders say of themselves in comments (docs/phase4/spec_shaders.md): their switches, and
// what each uniform is to the materials and scenes that set it.

#include "shader_program.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wallpaperx::we {

struct Annotations {
    struct Uniform {
        // As declared, in GLSL's or HLSL's words.
        std::string type;
        bool array = false;
        nlohmann::ordered_json json;
    };
    // Declared combos in the order met, each name once: the first declaration's default stands.
    std::vector<std::pair<std::string, std::int64_t>> combos;
    // Uniform annotations by uniform name, the first met.
    std::map<std::string, Uniform> uniforms;
};

// The program's `// [COMBO] {...}` lines, and its `uniform ... name; // {...}` lines: the vertex stage's, the fragment
// stage's, then each include's, by which the first met is chosen.
Annotations annotationsOf(const ProgramInput& input);

// A uniform's "default", one number per component, none when it gives none; nothing for one that is not a list of up to
// 16 numbers.
std::optional<std::vector<double>> annotatedDefault(const nlohmann::ordered_json& json);
// `key`'s text; empty when it has none.
std::string stringOf(const nlohmann::ordered_json& json, const char* key);

} // namespace wallpaperx::we
