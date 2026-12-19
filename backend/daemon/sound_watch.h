// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sound_spectrum.h"
#include "we_scripts/sound_levels.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace wallpaperx {

class HeardSound;

// What scenes are given of the sound the computer plays (HeardSound, SoundSpectrum): made while a scene seen and playing
// takes notice of it, and only then. Its levels are those of the sound heard a little after the moment asked for, as
// the frame drawn with them reaches the screen that much later.
class SoundWatch {
public:
    using Clock = std::chrono::steady_clock;

    // As MediaWatch's: `log` receives a line when the sound server cannot be reached and the like; `changed` is called when sound
    // begins after levels() found none, and must only signal its owner. Both are called on threads of this object's until it is
    // destroyed. Throws when its thread cannot be started.
    SoundWatch(std::function<void(const std::string&)> log, std::function<void()> changed);
    ~SoundWatch();
    SoundWatch(const SoundWatch&) = delete;
    SoundWatch& operator=(const SoundWatch&) = delete;

    // At `now`; worked out again only once a few milliseconds have passed since. Throws std::bad_alloc. One thread.
    const we::SoundLevels& levels(Clock::time_point now);

    // What the screen shows a frame drawn now: a frame later, and the middle of the sound's moment is that much later again.
    static constexpr std::chrono::milliseconds kAhead{40};

private:
    std::unique_ptr<HeardSound> m_heard;
    SoundSpectrum m_spectrum;
    std::vector<float> m_left;
    std::vector<float> m_right;
    std::uint32_t m_rate = 0;
    std::optional<Clock::time_point> m_last;
    we::SoundLevels m_levels;
};

}  // namespace wallpaperx
