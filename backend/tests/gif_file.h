// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A GIF of flat colours, written without a library: each frame 0.1 s long.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wallpaperx::testing {

struct GifColour {
    int r = 0, g = 0, b = 0;
};

struct GifFrame {
    int width;        // from the left edge, of the file's whole height
    int color;        // in the table
    int clear = -1;   // the table's transparent colour, none
};
inline std::string gif(int width, int height, const std::array<GifColour, 4>& table, int background, const std::vector<GifFrame>& frames) {
    std::string out = "GIF89a";
    const auto byte = [&](int v) { out += static_cast<char>(v); };
    const auto two = [&](int v) { byte(v & 0xFF), byte(v >> 8); };
    two(width), two(height), byte(0x91), byte(background), byte(0);
    for (const GifColour& c : table) byte(c.r), byte(c.g), byte(c.b);
    for (const GifFrame& frame : frames) {
        byte(0x21), byte(0xF9), byte(4), byte(4 | (frame.clear >= 0 ? 1 : 0)), two(10), byte(std::max(frame.clear, 0)), byte(0);
        byte(0x2C), two(0), two(0), two(frame.width), two(height), byte(0), byte(2);
        // Codes of 3 bits throughout: the table is emptied (4) before it asks for 4, after every two pixels.
        std::string data;
        std::uint32_t bits = 0;
        int held = 0;
        const auto code = [&](int c) {
            bits |= std::uint32_t(c) << held;
            for (held += 3; held >= 8; held -= 8, bits >>= 8) data += static_cast<char>(bits & 0xFF);
        };
        for (int i = 0; i < frame.width * height; ++i) {
            if (i % 2 == 0) code(4);
            code(frame.color);
        }
        code(5);
        if (held > 0) data += static_cast<char>(bits & 0xFF);
        for (std::size_t i = 0; i < data.size(); i += 255) {
            const std::string part = data.substr(i, 255);
            byte(int(part.size()));
            out += part;
        }
        byte(0);
    }
    byte(0x3B);
    return out;
}

}  // namespace wallpaperx::testing
