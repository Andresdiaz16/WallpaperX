// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Preprocessed shader text as tokens, and GLSL's and HLSL's type names, for the two passes that read it:
// shader_translate.cpp and shader_conversions.cpp.

#include "shader_program.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wallpaperx::we {

inline bool identifierStart(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
inline bool identifierPart(char c) { return identifierStart(c) || (c >= '0' && c <= '9'); }

inline bool isIdentifier(std::string_view s)
{
    return !s.empty() && identifierStart(s[0]) && std::all_of(s.begin(), s.end(), identifierPart);
}

inline std::string_view trimLeft(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    return s;
}

// Each line without its end.
template <class Each> void forEachLine(std::string_view text, Each&& each)
{
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        each(text.substr(0, end));
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
}

struct Token {
    enum class Kind { Directive, Identifier, Number, Punct };
    Kind kind;
    std::size_t begin;
    std::size_t end;
};

// Punctuation comes one character a token. Stops one token past `most`.
inline std::vector<Token> tokenize(std::string_view text, std::size_t most = std::string_view::npos)
{
    std::vector<Token> out;
    bool lineStart = true;
    for (std::size_t i = 0; i < text.size() && out.size() <= most;) {
        const char c = text[i];
        if (c == '\n') {
            lineStart = true;
            ++i;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            ++i;
        } else if (c == '#' && lineStart) {
            const std::size_t end = std::min(text.find('\n', i), text.size());
            out.push_back({Token::Kind::Directive, i, end});
            i = end;
        } else if (identifierStart(c)) {
            std::size_t end = i;
            while (end < text.size() && identifierPart(text[end])) ++end;
            out.push_back({Token::Kind::Identifier, i, end});
            i = end;
            lineStart = false;
        } else if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '9')) {
            std::size_t end = i;
            // A dot after another, or after an exponent or a suffix, takes a component: `2.0.xxx`.
            bool digitsOnly = true;
            while (end < text.size() &&
                   (identifierPart(text[end]) || (text[end] == '.' && digitsOnly) ||
                    ((text[end] == '+' || text[end] == '-') && (text[end - 1] == 'e' || text[end - 1] == 'E')))) {
                digitsOnly = digitsOnly && text[end] >= '0' && text[end] <= '9';
                ++end;
            }
            // As does one before a word: the preprocessor writes HLSL's `2.xxx` as "2. xxx".
            if (text[end - 1] == '.') {
                const std::size_t next = text.find_first_not_of(" \t", end);
                if (next != std::string_view::npos && identifierStart(text[next])) --end;
            }
            out.push_back({Token::Kind::Number, i, end});
            i = end;
            lineStart = false;
        } else {
            out.push_back({Token::Kind::Punct, i, i + 1});
            ++i;
            lineStart = false;
        }
    }
    return out;
}

struct ParsedType {
    // Nothing for a sampler.
    std::optional<GlslType> value;
    Sampler::Kind sampler = Sampler::Kind::Texture2D;
};

// How GLSL spells a base: alone, and before a vector's length.
struct BaseName {
    GlslType::Base base;
    std::string_view scalar;
    std::string_view vector;
};
inline constexpr BaseName kBaseNames[] = {{GlslType::Base::Float, "float", "vec"},
                                          {GlslType::Base::Int, "int", "ivec"},
                                          {GlslType::Base::UInt, "uint", "uvec"},
                                          {GlslType::Base::Bool, "bool", "bvec"}};

// The one spelling of a type GLSL or HLSL spells in several ways, in GLSL's words, or the name itself.
// `half` may come renamed, as GLSL reserves it.
inline std::string canonicalType(std::string_view name)
{
    // Of "3x3" or "4x3": GLSL has a second, shorter name for a square matrix.
    const auto matrix = [](std::string_view size) {
        const bool square = size[1] == 'x' && size[0] == size[2];
        return "mat" + std::string(square ? size.substr(0, 1) : size);
    };
    if (name == "half" || name == "wpx_half") return "float";
    if (name.size() == 6 && name.starts_with("mat")) return matrix(name.substr(3));
    for (const BaseName& known : kBaseNames) {
        std::string_view size = name;
        if (name.starts_with(known.scalar)) {
            size.remove_prefix(known.scalar.size());
        } else if (known.base == GlslType::Base::Float && name.starts_with("half")) {
            size.remove_prefix(4);
        } else {
            continue;
        }
        if (size.size() == 1) return std::string(known.vector) + std::string(size);
        // Rows stand for GLSL's columns in this dialect, whose mul() turns the product round.
        if (size.size() == 3 && known.base == GlslType::Base::Float) return matrix(size);
    }
    return std::string(name);
}

inline std::optional<ParsedType> parseType(std::string_view name)
{
    using Base = GlslType::Base;
    if (name == "sampler2D") return ParsedType{std::nullopt, Sampler::Kind::Texture2D};
    if (name == "sampler3D") return ParsedType{std::nullopt, Sampler::Kind::Texture3D};
    if (name == "sampler2DShadow") return ParsedType{std::nullopt, Sampler::Kind::Shadow2D};
    for (const auto& [base, scalar, vector] : kBaseNames) {
        if (name == scalar) return ParsedType{GlslType{base, 1, 1}};
        if (name.size() == vector.size() + 1 && name.starts_with(vector) && name.back() >= '2' && name.back() <= '4') {
            return ParsedType{GlslType{base, 1, std::uint8_t(name.back() - '0')}};
        }
    }
    const auto dimension = [](char c) { return c >= '2' && c <= '4'; };
    if (name.size() == 4 && name.starts_with("mat") && dimension(name[3])) {
        const auto n = std::uint8_t(name[3] - '0');
        return ParsedType{GlslType{Base::Float, n, n}};
    }
    if (name.size() == 6 && name.starts_with("mat") && dimension(name[3]) && name[4] == 'x' && dimension(name[5])) {
        return ParsedType{GlslType{Base::Float, std::uint8_t(name[3] - '0'), std::uint8_t(name[5] - '0')}};
    }
    return std::nullopt;
}

inline bool isPrecision(std::string_view word) { return word == "lowp" || word == "mediump" || word == "highp"; }

} // namespace wallpaperx::we
