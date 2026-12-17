// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What plays on the computer, as scenes are told of it. Made by the daemon (media_watch.h), and never changed once it
// is: whoever holds one compares pointers to see that something is new.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace wallpaperx::we {

// Red, green and blue, 0 to 1.
using Color = std::array<double, 3>;

// An album picture: its colours as the script reference describes them, and its pixels.
struct MediaPicture {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // R, G, B, A bytes of every level, the largest first, each half of the one before it, rounded down, at least 1.
    std::vector<std::uint8_t> levels;
    Color primary{};
    Color secondary{};
    Color tertiary{};
    Color text{};
    Color highContrast{};
    bool operator==(const MediaPicture&) const = default;
};

struct MediaState {
    // As MediaPlaybackEvent's states are numbered in script_library.js.
    enum class Playback : std::uint8_t { Stopped = 0, Playing = 1, Paused = 2 };
    // Each empty where the player does not say.
    struct Song {
        std::string title;
        std::string artist;
        std::string album;
        std::string albumArtist;
        // "Rock,Pop".
        std::string genres;
        bool operator==(const Song&) const = default;
    };
    // Seconds: where the song stood at `at`, and how many it moves on in one, 0 while it does not.
    struct Timeline {
        double position = 0;
        std::chrono::steady_clock::time_point at;
        double rate = 0;
        double duration = 0;
        bool operator==(const Timeline&) const = default;
        double positionAt(std::chrono::steady_clock::time_point now) const
        {
            return std::clamp(position + rate * std::chrono::duration<double>(now - at).count(), 0.0, duration);
        }
    };

    // The user lets scenes know of it at all. Nothing else is set while not.
    bool enabled = true;
    Playback playback = Playback::Stopped;
    Song song;
    // Nothing where the player does not say how long the song is.
    std::optional<Timeline> timeline;
    // Null for none; and the one before it, null when that was none.
    std::shared_ptr<const MediaPicture> picture;
    std::shared_ptr<const MediaPicture> previousPicture;
    // Names the two: in this process never the same for another pair, and 0 for a state that never had any, which may follow
    // one that had.
    std::uint64_t pictureSerial = 0;

    bool operator==(const MediaState&) const = default;
};

} // namespace wallpaperx::we
