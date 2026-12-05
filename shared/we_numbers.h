// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <optional>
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
inline std::optional<std::vector<double>> numberList(std::string_view text, std::size_t most) {
    const auto blank = [](char c) { return c == ' ' || c == '\t'; };
    std::vector<double> numbers;
    const char* at = text.data();
    const char* const end = text.data() + text.size();
    const auto skipBlanks = [&] {
        while (at != end && blank(*at)) ++at;
    };
    skipBlanks();
    if (at == end) return std::nullopt;
    for (;;) {
        if (numbers.size() == most) return std::nullopt;
        double value = 0;
        const auto [next, error] = std::from_chars(at, end, value);
        if (error != std::errc() || !std::isfinite(value)) return std::nullopt;
        numbers.push_back(value);
        at = next;
        skipBlanks();
        if (at != end && *at == ',') {
            ++at;
            skipBlanks();
            if (at == end) return std::nullopt;
        } else if (at == end) {
            return numbers;
        } else if (at == next) {
            return std::nullopt;
        }
    }
}

// Exactly N numbers, by numberList()'s rules.
template <std::size_t N> std::optional<std::array<double, N>> numberArray(std::string_view text) {
    const auto numbers = numberList(text, N);
    if (!numbers || numbers->size() != N) return std::nullopt;
    std::array<double, N> out{};
    for (std::size_t i = 0; i < N; ++i) out[i] = (*numbers)[i];
    return out;
}

} // namespace wallpaperx::we
