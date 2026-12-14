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

// One choice of a setting. A setting's table holds enum value i in row i.
template <class Action>
struct OtherAppNames {
    Action action;
    const char* name;         // on the wire, in config.json and in GetStatus
    const char* shortName;    // what wpxctl takes and shows
    const char* description;  // what wpxctl's help says of it
};

// While another application is fullscreen on any screen.
enum class OtherAppAction { KeepRunning, Mute, PausePerMonitor, PauseAll, Stop };
using OtherAppActionNames = OtherAppNames<OtherAppAction>;

inline constexpr OtherAppActionNames kOtherAppActions[] = {
    {OtherAppAction::KeepRunning, "keep_running", "run", "nothing changes"},
    {OtherAppAction::Mute, "mute", "mute", "wallpapers go on moving, without sound"},
    {OtherAppAction::PausePerMonitor, "pause_per_monitor", "pause", "the screen with the fullscreen application pauses"},
    {OtherAppAction::PauseAll, "pause_all", "pause-all", "every screen pauses"},
    {OtherAppAction::Stop, "stop", "stop",
     "every screen stops and its graphics memory is given back; each keeps its last picture"},
};

inline constexpr OtherAppAction kDefaultOtherAppFullscreen = OtherAppAction::Stop;

// While another application plays audio.
enum class OtherAudioAction { KeepRunning, Mute, Pause };
using OtherAudioActionNames = OtherAppNames<OtherAudioAction>;

inline constexpr OtherAudioActionNames kOtherAudioActions[] = {
    {OtherAudioAction::KeepRunning, "keep_running", "run", "nothing changes"},
    {OtherAudioAction::Mute, "mute", "mute", "wallpapers go on moving, without sound"},
    {OtherAudioAction::Pause, "pause", "pause", "every screen pauses until the other sound ends"},
};

inline constexpr OtherAudioAction kDefaultOtherAudio = OtherAudioAction::KeepRunning;

template <class Action, std::size_t N>
constexpr bool inEnumOrder(const OtherAppNames<Action> (&table)[N], Action last) {
    for (std::size_t i = 0; i < N; ++i) {
        if (table[i].action != static_cast<Action>(i)) return false;
    }
    return N == static_cast<std::size_t>(last) + 1;
}
static_assert(inEnumOrder(kOtherAppActions, OtherAppAction::Stop), "one row per OtherAppAction, in the enum's order");
static_assert(inEnumOrder(kOtherAudioActions, OtherAudioAction::Pause), "one row per OtherAudioAction, in the enum's order");

// A setting's table, by the type of its choices. All that follows is written once for every type that has one.
constexpr const auto& tableOf(OtherAppAction) { return kOtherAppActions; }
constexpr const auto& tableOf(OtherAudioAction) { return kOtherAudioActions; }
template <class Action>
concept OtherAppChoice = requires(Action action) { tableOf(action); };

template <OtherAppChoice Action>
const OtherAppNames<Action>& namesOf(Action action) {
    return tableOf(action)[static_cast<std::size_t>(action)];
}

// `column` is the one to look in: name or shortName.
template <OtherAppChoice Action>
std::optional<Action> actionFrom(std::string_view text,
                                 const char* OtherAppNames<Action>::*column = &OtherAppNames<Action>::name) {
    for (const OtherAppNames<Action>& row : tableOf(Action{})) {
        if (text == row.*column) return row.action;
    }
    return std::nullopt;
}

// One column of a table as a sentence's list: "a, b, c or d".
template <OtherAppChoice Action>
std::string actionsText(const char* OtherAppNames<Action>::*column) {
    return choicesText(tableOf(Action{}), [column](const OtherAppNames<Action>& row) { return row.*column; });
}

// A setting as config.json carries it: JSON text, empty when absent, which means never chosen, and the
// default applies. A choice of the default is written, so a later default leaves it be.
template <OtherAppChoice Action>
std::string toJsonText(Action action) {
    return std::string("\"") + namesOf(action).name + "\"";
}

// Nothing for a value this build does not know, which a newer build may have written: it is kept as read
// and the default applies.
template <OtherAppChoice Action>
std::optional<Action> actionFromJson(std::string_view text) {
    const std::optional<std::string_view> name = quotedName(text);
    return name ? actionFrom<Action>(*name) : std::nullopt;
}

}  // namespace wallpaperx
