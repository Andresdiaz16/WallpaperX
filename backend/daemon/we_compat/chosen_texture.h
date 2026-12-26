// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What a scene asks for a file the user chose in place of a texture (SettingTexture), and gets. Whatever can be made a texture can
// be chosen: the scene knows no more of the file than this.

#include "texture.h"

#include <cstdint>
#include <expected>
#include <functional>
#include <stop_token>
#include <string>
#include <variant>

namespace wallpaperx::we {

struct ChosenShape {
    // What it is cut to, only their ratio counting; 0 for as it is.
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // One that moves may, as a sprite sheet; else a picture out of it is wanted.
    bool moves = false;
};

struct ChosenTexture {
    // Its flags are the asker's to set.
    Texture texture;
    // As TextureFile::of() takes them.
    std::string bytes;
    // It would move, but may not, or cannot be held so.
    bool stopped = false;
};

// It is a video, which whoever draws the scene opens by its path and cuts to the shape itself.
struct ChosenVideo {};

// Reads the file at `path`; the error is a few words that go after "it is not shown:". May take seconds.
using ChosenTextureReader =
    std::function<std::expected<std::variant<ChosenTexture, ChosenVideo>, std::string>(const std::string& path, const ChosenShape& shape, std::stop_token stop)>;

} // namespace wallpaperx::we
