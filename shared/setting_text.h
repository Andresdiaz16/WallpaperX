// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Text the setting tables have in common. Header-only: the app does not link the daemon.

#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

namespace wallpaperx {

// What `textOf` says of each item, as a sentence's list: "a, b, c or d".
template <class Items, class TextOf>
std::string choicesText(const Items& items, TextOf textOf) {
    std::string text;
    std::size_t left = std::size(items);
    for (const auto& item : items) {
        if (!text.empty()) text += left > 1 ? ", " : " or ";
        text += textOf(item);
        --left;
    }
    return text;
}

// The name in a setting's JSON text, nothing when that is not a string. Every name a table holds is plain
// ASCII with nothing escaped, so an escape is only ever in a name no table knows.
inline std::optional<std::string_view> quotedName(std::string_view json) {
    if (json.size() < 2 || json.front() != '"' || json.back() != '"') return std::nullopt;
    return json.substr(1, json.size() - 2);
}

}  // namespace wallpaperx
