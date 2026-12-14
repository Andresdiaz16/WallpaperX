// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// What the wallpapers do while another application is doing something, shared by the daemon, wpxctl and the
// app. Header-only: the app does not link the daemon.

#include "setting_text.h"

#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

namespace wallpaperx {

// A setting for every screen. Row i of kOtherAppActions holds enum value i.
enum class OtherAppAction { KeepRunning, Mute, PausePerMonitor, PauseAll, Stop };

struct OtherAppActionNames {
    OtherAppAction action;
    const char* name;         // on the wire, in config.json and in GetStatus
    const char* shortName;    // what wpxctl takes and shows
    const char* description;  // what wpxctl fullscreen --help says of it
};

inline constexpr OtherAppActionNames kOtherAppActions[] = {
    {OtherAppAction::KeepRunning, "keep_running", "run", "nothing changes"},
    {OtherAppAction::Mute, "mute", "mute", "wallpapers go on moving, without sound"},
    {OtherAppAction::PausePerMonitor, "pause_per_monitor", "pause", "the screen with the fullscreen application pauses"},
    {OtherAppAction::PauseAll, "pause_all", "pause-all", "every screen pauses"},
    {OtherAppAction::Stop, "stop", "stop",
     "every screen stops and its graphics memory is given back; each keeps its last picture"},
};

static_assert([] {
    for (std::size_t i = 0; i < std::size(kOtherAppActions); ++i) {
        if (kOtherAppActions[i].action != static_cast<OtherAppAction>(i)) return false;
    }
    return std::size(kOtherAppActions) == static_cast<std::size_t>(OtherAppAction::Stop) + 1;
}(), "kOtherAppActions needs one row per OtherAppAction, in the enum's order");

// While another application is fullscreen on any screen. Takes every action.
inline constexpr OtherAppAction kDefaultOtherAppFullscreen = OtherAppAction::PausePerMonitor;

inline const OtherAppActionNames& namesOf(OtherAppAction action) {
    return kOtherAppActions[static_cast<std::size_t>(action)];
}

// `column` is the one to look in: name or shortName.
inline std::optional<OtherAppAction> otherAppActionFrom(std::string_view text,
                                                        const char* OtherAppActionNames::*column = &OtherAppActionNames::name) {
    for (const OtherAppActionNames& row : kOtherAppActions) {
        if (text == row.*column) return row.action;
    }
    return std::nullopt;
}

// One column of the table as a sentence's list: "a, b, c or d".
inline std::string otherAppActionsText(const char* OtherAppActionNames::*column) {
    return choicesText(kOtherAppActions, [column](const OtherAppActionNames& row) { return row.*column; });
}

// The setting as config.json carries it: JSON text, empty when absent, which means never chosen, and the
// default applies. A choice of the default is written, so a later default leaves it be.
inline std::string toJsonText(OtherAppAction action) { return std::string("\"") + namesOf(action).name + "\""; }

// Nothing for a value this build does not know, which a newer build may have written: it is kept as read
// and the default applies.
inline std::optional<OtherAppAction> otherAppActionFromJson(std::string_view text) {
    const std::optional<std::string_view> name = quotedName(text);
    return name ? otherAppActionFrom(*name) : std::nullopt;
}

}  // namespace wallpaperx
