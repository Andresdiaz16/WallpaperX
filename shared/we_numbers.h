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

// A Wallpaper Engine number list such as "0.5 1 -2": one to `most` finite numbers, separated by
// spaces or tabs, any number of them, and with any before the first or after the last. Real files
// write single spaces, but a stray one must not refuse a whole wallpaper.
inline std::optional<std::vector<double>> numberList(std::string_view text, std::size_t most) {
    const auto blank = [](char c) { return c == ' ' || c == '\t'; };
    std::vector<double> numbers;
    const char* at = text.data();
    const char* const end = text.data() + text.size();
    for (;;) {
        while (at != end && blank(*at)) ++at;
        if (at == end) return numbers.empty() ? std::nullopt : std::optional(std::move(numbers));
        if (numbers.size() == most) return std::nullopt;
        double value = 0;
        const auto [next, error] = std::from_chars(at, end, value);
        if (error != std::errc() || !std::isfinite(value)) return std::nullopt;
        if (next != end && !blank(*next)) return std::nullopt;
        numbers.push_back(value);
        at = next;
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
