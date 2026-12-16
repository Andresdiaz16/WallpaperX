// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What the wallpapers do while another application is doing something, while a display is asleep, or while the
// computer runs on battery, shared by the daemon, wpxctl and the app. Header-only: the app does not link the daemon.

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

inline constexpr OtherAppAction kDefaultOtherAppFullscreen = OtherAppAction::PausePerMonitor;

// While another application plays audio.
enum class OtherAudioAction { KeepRunning, Mute, Pause };
using OtherAudioActionNames = ChoiceNames<OtherAudioAction>;

inline constexpr OtherAudioActionNames kOtherAudioActions[] = {
    {OtherAudioAction::KeepRunning, "keep_running", "run", "nothing changes"},
    {OtherAudioAction::Mute, "mute", "mute", "wallpapers go on moving, without sound"},
    {OtherAudioAction::Pause, "pause", "pause", "every screen pauses until the other sound ends"},
};

inline constexpr OtherAudioAction kDefaultOtherAudio = OtherAudioAction::KeepRunning;

// While a display is asleep: switched off by the power settings, not merely locked or covered.
enum class DisplayAsleepAction { Pause, Stop };
using DisplayAsleepActionNames = ChoiceNames<DisplayAsleepAction>;

inline constexpr DisplayAsleepActionNames kDisplayAsleepActions[] = {
    {DisplayAsleepAction::Pause, "pause", "pause", "a screen pauses until its display wakes"},
    {DisplayAsleepAction::Stop, "stop", "stop",
     "a screen pauses until its display wakes, and once every display is asleep the graphics memory is given "
     "back; each keeps its last picture"},
};

inline constexpr DisplayAsleepAction kDefaultDisplayAsleep = DisplayAsleepAction::Stop;

// While the computer runs on battery, as UPower says.
enum class BatteryAction { KeepRunning, Pause };
using BatteryActionNames = ChoiceNames<BatteryAction>;

inline constexpr BatteryActionNames kBatteryActions[] = {
    {BatteryAction::KeepRunning, "keep_running", "run", "nothing changes"},
    {BatteryAction::Pause, "pause", "pause", "every screen pauses until the computer is on mains power again"},
};

inline constexpr BatteryAction kDefaultBattery = BatteryAction::Pause;

static_assert(inEnumOrder(kOtherAppActions, OtherAppAction::Stop), "one row per OtherAppAction, in the enum's order");
static_assert(inEnumOrder(kOtherAudioActions, OtherAudioAction::Pause), "one row per OtherAudioAction, in the enum's order");
static_assert(inEnumOrder(kDisplayAsleepActions, DisplayAsleepAction::Stop),
              "one row per DisplayAsleepAction, in the enum's order");
static_assert(inEnumOrder(kBatteryActions, BatteryAction::Pause), "one row per BatteryAction, in the enum's order");

constexpr const auto& tableOf(OtherAppAction) { return kOtherAppActions; }
constexpr const auto& tableOf(OtherAudioAction) { return kOtherAudioActions; }
constexpr const auto& tableOf(DisplayAsleepAction) { return kDisplayAsleepActions; }
constexpr const auto& tableOf(BatteryAction) { return kBatteryActions; }

}  // namespace wallpaperx
