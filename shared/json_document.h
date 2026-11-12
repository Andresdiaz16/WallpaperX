// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// For implementation files only: it brings in nlohmann, which the readers' public headers do not.

#include <nlohmann/json.hpp>

#include <expected>
#include <string>
#include <string_view>

namespace wallpaperx {

// Json::parse does not recurse, but an ordered_json object copies its members when it grows, and
// copying a value recurses once per level, so a deeper document is refused before it is parsed.
inline constexpr int kMaxJsonDepth = 64;

enum class JsonComments { Refused, Allowed };

// `json` parsed, any value at its top. The error is a sentence starting with `fileName`. Allowed
// comments are `/* */` and `//` up to a newline, carriage return or NUL, as nlohmann ends them; Wallpaper
// Engine's built-in files carry them.
std::expected<nlohmann::ordered_json, std::string> parseJsonDocument(std::string_view json, std::string_view fileName,
                                                                     JsonComments comments = JsonComments::Refused);

} // namespace wallpaperx
