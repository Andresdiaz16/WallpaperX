// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace wallpaperx::we {

// A Wallpaper Engine number list such as "0.5 1 -2" or "0.0, 1.0": one to `most` finite numbers.
// Between two numbers: spaces or tabs, any number of them, or one comma with any blanks around it.
// Blanks may come before the first or after the last, a comma may not, and two commas in a row
// ("1,,2", "1, ,2") are refused: each would mean a missing number, and guessing it zero would draw
// a wrong value silently. Real shader defaults write commas, other values single spaces.
//
// The list's numbers into `out`, as many as it holds, and how many there were. Allocates nothing.
inline std::optional<std::size_t> readNumbers(std::string_view text, std::span<double> out) {
    const auto blank = [](char c) { return c == ' ' || c == '\t'; };
    std::size_t count = 0;
    const char* at = text.data();
    const char* const end = text.data() + text.size();
    const auto skipBlanks = [&] {
        while (at != end && blank(*at)) ++at;
    };
    skipBlanks();
    if (at == end) return std::nullopt;
    for (;;) {
        if (count == out.size()) return std::nullopt;
        double value = 0;
        const auto [next, error] = std::from_chars(at, end, value);
        if (error != std::errc() || !std::isfinite(value)) return std::nullopt;
        out[count++] = value;
        at = next;
        skipBlanks();
        if (at != end && *at == ',') {
            ++at;
            skipBlanks();
            if (at == end) return std::nullopt;
        } else if (at == end) {
            return count;
        } else if (at == next) {
            return std::nullopt;
        }
    }
}

// One to `most` numbers, by readNumbers()'s rules.
inline std::optional<std::vector<double>> numberList(std::string_view text, std::size_t most) {
    std::vector<double> numbers(most);
    const auto count = readNumbers(text, numbers);
    if (!count) return std::nullopt;
    numbers.resize(*count);
    return numbers;
}

// Exactly N numbers, by readNumbers()'s rules.
template <std::size_t N> std::optional<std::array<double, N>> numberArray(std::string_view text) {
    std::array<double, N> out{};
    const auto count = readNumbers(text, out);
    if (!count || *count != N) return std::nullopt;
    return out;
}

} // namespace wallpaperx::we
