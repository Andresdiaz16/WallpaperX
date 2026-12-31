// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A TrueType font made here, for tests that work out where text's pixels are: every character is a
// plain box, so each expected pixel follows from the point size alone.

#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace wallpaperx::testing {

struct BlockFont {
    // Of every character, in the em's 1000 units; its box is 1000 wide whatever this is.
    int advance = 1000;
    // As it says; its letters go up to 1000 whatever this is.
    int ascent = 1000;
    // Below the baseline, and between one row's descent and the next one's ascent, which is 1000.
    int descent = 0;
    int lineGap = 0;
    // Of glyph 5 alone ('2' and Arabic-Indic 5), where not 0.
    int wide = 0;
    // Where its height is not 0, glyph 4 is a stroke so high instead, whose right end lies `rise` higher.
    struct Stroke {
        int height = 0;
        int rise = 0;
    } stroke = {};
    // Its character table is the old symbol fonts' (3, 0), with every code moved to U+F000 and up.
    bool symbol = false;
    // Where not empty, the characters it has instead of those below, in rising order, and the glyph of each.
    std::vector<std::pair<int, int>> characters = {};
};

// The glyphs, and the characters that draw each: 1 nothing (space), 2 a full square (A, U+05D0), 3 its
// lower half (B, ':', U+05D1, the Arabic decimal separator), 4 its lowest quarter ('1', '-', the ellipsis,
// Arabic-Indic 3), 5 its lower three quarters ('2', Arabic-Indic 5). Baselines are 1000 apart, plus its
// descent and line gap. It has no other character, and glyph 0, for those, is blank.
inline std::string blockFont(const BlockFont& font = {}) {
    const auto u16 = [](std::string& out, int v) {
        out += char((v >> 8) & 0xff);
        out += char(v & 0xff);
    };
    const auto all = [&](const std::vector<int>& values) {
        std::string out;
        for (int v : values) u16(out, v);
        return out;
    };
    constexpr int kGlyphs = 6;
    std::string glyphs;
    std::vector<int> loca = {0, 0, 0};
    for (const int height : {1000, 500, 250, 750}) {
        // One contour of four on-curve points, their steps as 16-bit numbers.
        const bool drawn = height == 250 && font.stroke.height != 0;
        const int high = drawn ? font.stroke.height : height, rise = drawn ? font.stroke.rise : 0;
        glyphs += all({1, 0, 0, 1000, high + rise, 3, 0, 0x0101, 0x0101, 0, 0, 1000, 0, 0, high, rise, -high});
        loca.push_back(int(glyphs.size() / 2));
    }

    // In rising order of character, each a segment of its own.
    std::vector<std::pair<int, int>> characters = font.characters;
    if (characters.empty()) {
        characters = {{0x20, 1},  {0x2D, 4},  {0x31, 4},  {0x32, 5},  {0x3A, 3},  {0x41, 2},  {0x42, 3},
                      {0x5D0, 2}, {0x5D1, 3}, {0x663, 4}, {0x665, 5}, {0x66B, 3}, {0x2026, 4}};
    }
    const int offset = font.symbol ? 0xF000 : 0;
    const int segments = int(characters.size()) + 1;
    std::vector<int> cmap = {0, 1, 3, font.symbol ? 0 : 1, 0, 12, 4, 16 + 8 * segments, 0, 2 * segments, 0, 0, 0};
    for (const auto& [code, glyph] : characters) cmap.push_back(code + offset);
    cmap.insert(cmap.end(), {0xffff, 0});
    for (const auto& [code, glyph] : characters) cmap.push_back(code + offset);
    cmap.push_back(0xffff);
    for (const auto& [code, glyph] : characters) cmap.push_back(glyph - code - offset);
    cmap.push_back(1);
    cmap.insert(cmap.end(), std::size_t(segments), 0);

    std::vector<int> hmtx;
    for (int glyph = 0; glyph < kGlyphs; ++glyph) {
        hmtx.insert(hmtx.end(), {glyph == 5 && font.wide != 0 ? font.wide : font.advance, 0});
    }

    const std::vector<std::pair<std::string, std::string>> tables = {
        {"cmap", all(cmap)},
        {"glyf", glyphs},
        {"head", all({1, 0, 1, 0, 0, 0, 0x5f0f, 0x3cf5, 3, 1000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1000, 1000, 0, 8, 2, 0, 0})},
        {"hhea", all({1, 0, font.ascent, -font.descent, font.lineGap, font.advance, 0, 0, 1000, 1, 0, 0, 0, 0, 0, 0, 0, kGlyphs})},
        {"hmtx", all(hmtx)},
        {"loca", all(loca)},
        {"maxp", all({1, 0, kGlyphs, 4, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0})},
    };
    std::string out = all({1, 0, int(tables.size()), 0, 0, 0});
    const std::size_t at = 12 + 16 * tables.size();
    std::string body;
    for (const auto& [name, data] : tables) {
        out += name + all({0, 0, 0, int(at + body.size()), 0, int(data.size())});
        body += data + std::string((4 - data.size() % 4) % 4, '\0');
    }
    return out + body;
}

}  // namespace wallpaperx::testing
