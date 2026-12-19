// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace wallpaperx {

// The sound the computer's default output plays, every program's together, ours too, and never a microphone. It is read
// where the output takes it in, before the output's own volume.
//
// Nothing is changed by it: the session manager links it as it would a recording, to whichever output is the default one,
// but passively, so that an output nothing plays on goes to sleep all the same; it asks for no rate, size or speed of its
// own, and it stands where no desktop takes it for a program using the microphone. The last second or so is held, in this process's memory
// alone.
class HeardSound {
public:
    using Clock = std::chrono::steady_clock;

    // `log` receives a line when the server cannot be reached or ends the hearing, and when it can be or is heard again. `sounds`
    // is called when sound begins after a take() that found none, once, and must only signal its owner. Both are called on a
    // thread of this object's until it is destroyed. Throws when its thread cannot be started.
    HeardSound(std::function<void(const std::string&)> log, std::function<void()> sounds);
    ~HeardSound();
    HeardSound(const HeardSound&) = delete;
    HeardSound& operator=(const HeardSound&) = delete;

    struct Taken {
        // Samples a second; 0 before any were heard.
        std::uint32_t rate = 0;
        // Something is louder than silence (kSilence) in what was given, or in what has come and is still to be heard. While
        // not, `sounds` tells of the next that is.
        bool sounding = false;
    };
    // Fills both, which are of one length, with the latest samples that are heard by `by`, of the left and the right; with those that
    // came last where `by` is past them. Silence where there is nothing: no server, nothing playing. Waits for nothing. Any thread.
    Taken take(Clock::time_point by, std::span<float> left, std::span<float> right) noexcept;

    // The loudest sample that is silence still: -80 dB of full scale.
    static constexpr float kSilence = 1e-4f;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

}  // namespace wallpaperx
