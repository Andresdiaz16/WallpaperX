// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The frame-rate settings and what each comes to, shared by the daemon, the Plasma plugin, wpxctl and the
// app. Header-only: the app does not link the daemon.

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>

namespace wallpaperx {

// The most pictures a second a moving wallpaper other than a video is drawn at: the config root's setting,
// and a monitor's that replaces it. A video plays at its own rate whatever this says (videoRate()). One of
// these, or kScreenFrameRate. Held to the screen's refresh rate (drawnRate()), all but 25 divide 60 and 120,
// so a screen known to refresh at either holds every picture equally long; a rate that does not divide the
// screen's holds some pictures one refresh longer than others.
inline constexpr int kFrameRates[] = {15, 25, 30, 60, 120};
inline constexpr int kDefaultFrameRate = 25;
// As fast as the screen refreshes, whatever that is at the time: each screen its own under the root's.
inline constexpr int kScreenFrameRate = -1;
// What a screen is taken to refresh at while its rate is not known, by kScreenFrameRate and by a video.
inline constexpr int kUnknownScreenRate = 60;
// Every setting above this one, and kScreenFrameRate, is heavier on the PC than most wallpapers are worth.
inline constexpr int kHighestNormalFrameRate = 30;

inline bool isFrameRate(int setting) {
    return setting == kScreenFrameRate || std::ranges::find(kFrameRates, setting) != std::end(kFrameRates);
}

inline bool isHeavierFrameRate(int setting) {
    return setting == kScreenFrameRate || setting > kHighestNormalFrameRate;
}

// The most pictures a second `setting` comes to on a screen refreshing `refresh` times a second, nothing
// when not known: no more than the screen can show once it is.
inline double drawnRate(int setting, std::optional<double> refresh) {
    if (setting == kScreenFrameRate) return refresh.value_or(kUnknownScreenRate);
    return refresh ? std::min<double>(setting, *refresh) : setting;
}

// The most pictures a second a video is drawn at on a screen refreshing `refresh` times a second, nothing
// when not known: no more than the screen can show or the highest rate above.
inline double videoRate(std::optional<double> refresh) {
    return drawnRate(std::ranges::max(kFrameRates), refresh.value_or(kUnknownScreenRate));
}

// "15, 25, 30, 60 or 120", for a refusal.
inline std::string frameRateChoices() {
    std::string text;
    for (size_t i = 0; i < std::size(kFrameRates); ++i) {
        if (i != 0) text += i + 1 == std::size(kFrameRates) ? " or " : ", ";
        text += std::to_string(kFrameRates[i]);
    }
    return text;
}

// The `frame_rate` field as config.json carries it: JSON text, empty when absent. At the root, absent means
// never chosen, and kDefaultFrameRate applies; that rate chosen is written, so a later default leaves it be.
// On a monitor's row, absent means the root's applies.
inline constexpr std::string_view kScreenFrameRateName = "screen";
inline std::string frameRateJsonText(int setting) {
    return setting == kScreenFrameRate ? "\"" + std::string(kScreenFrameRateName) + "\"" : std::to_string(setting);
}

// Nothing for a value this build does not know, which a newer build may have written: it is kept as read
// and the setting above it applies -- the root's on a monitor, kDefaultFrameRate at the root.
inline std::optional<int> frameRateFromJson(std::string_view text) {
    if (text == frameRateJsonText(kScreenFrameRate)) return kScreenFrameRate;
    for (const int rate : kFrameRates) {
        if (text == frameRateJsonText(rate)) return rate;
    }
    return std::nullopt;
}

// A refresh rate a client reports, in refreshes a second; 0 is a screen whose rate is not known.
inline constexpr double kMaxRefreshRate = 1000.0;

// Why a reported refresh rate is unusable, or empty when it is fine.
inline std::string refreshRateError(double rate) {
    if (rate == 0.0 || (std::isfinite(rate) && rate >= 1.0 && rate <= kMaxRefreshRate)) return {};
    return "refresh rate must be 0 (not known) or 1 to " + std::to_string(static_cast<int>(kMaxRefreshRate)) +
           " times a second";
}

}  // namespace wallpaperx
