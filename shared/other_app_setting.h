// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// What the wallpapers do while another application is doing something, shared by the daemon, wpxctl and the
// app. Header-only: the app does not link the daemon.

#include "setting_choices.h"

namespace wallpaperx {

// While another application is fullscreen on any screen.
enum class OtherAppAction { KeepRunning, Mute, PausePerMonitor, PauseAll, Stop };
using OtherAppActionNames = ChoiceNames<OtherAppAction>;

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
using OtherAudioActionNames = ChoiceNames<OtherAudioAction>;

inline constexpr OtherAudioActionNames kOtherAudioActions[] = {
    {OtherAudioAction::KeepRunning, "keep_running", "run", "nothing changes"},
    {OtherAudioAction::Mute, "mute", "mute", "wallpapers go on moving, without sound"},
    {OtherAudioAction::Pause, "pause", "pause", "every screen pauses until the other sound ends"},
};

inline constexpr OtherAudioAction kDefaultOtherAudio = OtherAudioAction::KeepRunning;

static_assert(inEnumOrder(kOtherAppActions, OtherAppAction::Stop), "one row per OtherAppAction, in the enum's order");
static_assert(inEnumOrder(kOtherAudioActions, OtherAudioAction::Pause), "one row per OtherAudioAction, in the enum's order");

constexpr const auto& tableOf(OtherAppAction) { return kOtherAppActions; }
constexpr const auto& tableOf(OtherAudioAction) { return kOtherAudioActions; }

}  // namespace wallpaperx
