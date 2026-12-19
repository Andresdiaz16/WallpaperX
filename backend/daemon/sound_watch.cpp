// SPDX-License-Identifier: GPL-3.0-or-later

#include "sound_watch.h"

#include "audio/heard_sound.h"

#include <utility>

namespace wallpaperx {

namespace {

// Levels asked for again sooner are those worked out last: several screens' frames in one round share them.
constexpr std::chrono::milliseconds kSame{4};

}  // namespace

SoundWatch::SoundWatch(std::function<void(const std::string&)> log, std::function<void()> changed)
    : m_heard(std::make_unique<HeardSound>(std::move(log), std::move(changed))) {}

SoundWatch::~SoundWatch() = default;

const we::SoundLevels& SoundWatch::levels(Clock::time_point now) {
    if (m_last && now - *m_last < kSame && now >= *m_last) return m_levels;
    const double seconds = m_last ? std::chrono::duration<double>(now - *m_last).count() : 0;
    m_last = now;
    // The rate is known only once a sample was heard, and taken again with the window made for it.
    HeardSound::Taken taken;
    for (;;) {
        const std::size_t size = SoundSpectrum::windowFor(m_rate);
        m_left.resize(size);
        m_right.resize(size);
        taken = m_heard->take(now + kAhead, m_left, m_right);
        if (taken.rate == 0 || SoundSpectrum::windowFor(taken.rate) == size) break;
        m_rate = taken.rate;
    }
    m_levels = m_spectrum.take(m_left, m_right, taken.rate, seconds);
    m_levels.coming = taken.sounding;
    return m_levels;
}

}  // namespace wallpaperx
