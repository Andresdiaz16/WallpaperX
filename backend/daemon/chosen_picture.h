// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A picture of the user's own that stands in a scene for a texture of its author's: a stranger's file like any album picture, and read
// by the same process (album_picture.h), but kept large, cut to the shape of what it stands in for, and moving if it is a moving GIF.
// The scene draws it as it does any texture (we::TextureFile); how a file becomes one is this file's alone.

#include "album_picture.h"
#include "we_compat/chosen_texture.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace wallpaperx {

// A larger picture is made smaller, keeping its shape, until no side is longer: as wide as a 4K screen and a little more.
inline constexpr std::uint32_t kChosenSide = 4096;
// A moving one is held with its frames side by side in one picture, made smaller until they fit; one that would be too small to look
// at then, or has more frames, stands still.
inline constexpr std::uint32_t kMaxSheetSide = 8192;
inline constexpr std::size_t kMaxSheetPixels = 32u << 20;
inline constexpr std::size_t kMaxChosenFrames = 4096;

using ChosenRequest = we::ChosenShape;
// What the process is asked: the shape, whether it may move, then the path, which begins with the first '/'.
inline std::string chosenRequest(const ChosenRequest& shape, std::string_view path)
{
    return std::format("{}x{}{}{}", shape.width, shape.height, shape.moves ? "+" : "-", path);
}
inline constexpr std::size_t kMostChosenRequest = 32;
// Nothing for a plain path.
inline std::optional<ChosenRequest> chosenRequestOf(std::string_view text)
{
    ChosenRequest out;
    const char* const end = text.data() + text.size();
    const auto width = std::from_chars(text.data(), end, out.width);
    if (width.ec != std::errc{} || width.ptr == end || *width.ptr != 'x') return std::nullopt;
    const auto height = std::from_chars(width.ptr + 1, end, out.height);
    if (height.ec != std::errc{} || end - height.ptr < 2 || height.ptr[1] != '/') return std::nullopt;
    out.moves = *height.ptr == '+';
    return out;
}

// Then `frames` floats, each how long one is shown in seconds, and the levels in RGBA, one after the other.
struct ChosenPictureHeader {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t levels = 0;
    // Of one that moves, which has at least two frames, row by row in `columns`; else 0.
    std::uint32_t frameWidth = 0;
    std::uint32_t frameHeight = 0;
    std::uint32_t columns = 0;
    std::uint32_t frames = 0;
    // It would move, and may not or is too long or too large to.
    std::uint32_t stopped = 0;
};
inline constexpr std::size_t kChosenFileBytes =
    sizeof(ChosenPictureHeader) + kMaxChosenFrames * sizeof(float) + std::max(albumLevelBytes(kChosenSide, kChosenSide), kMaxSheetPixels * 5);

// Waits for the process, some 30 seconds at most, or until `stop` is asked; the error a few words. Of a video it says only that it is one.
std::expected<std::variant<we::ChosenTexture, we::ChosenVideo>, std::string> readChosenPicture(const std::string& path, const we::ChosenShape& shape,
                                                                                               std::stop_token stop);

} // namespace wallpaperx
