// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// How far something that plays has come: a keyframe animation, or a sprite sheet. The one place it is worked out, for the
// drawing (scene_values.h, scene_renderer.h) and for the scripts (script_host.cpp), so that the two agree on every frame.

#include <algorithm>
#include <cmath>
#include <limits>

namespace wallpaperx::we {

// How a keyframe animation's playhead moves with the time. Stepped: by whole frames, the value
// holding between them, so a value changes only on its animation's own fps. Continuous: with the time
// itself, so a playing animation's value differs at every moment and is redrawn as often as the
// caller draws.
enum class KeyframeTiming { Stepped, Continuous };
// The one switch between them: what a Moment takes unless told otherwise, which the renderer never is.
inline constexpr KeyframeTiming kKeyframeTiming = KeyframeTiming::Stepped;

// Mirror: to the end and back, over and over. As script_library.js numbers them.
enum class PlayMode { Loop = 0, Single = 1, Mirror = 2 };

// What plays.
struct Track {
    // In frames, and how many of them pass in a second at a rate of 1.
    double length = 0;
    double fps = 0;
    PlayMode mode = PlayMode::Loop;
    // After how many frames it is where it was, unless it plays once.
    double period() const { return mode == PlayMode::Mirror ? 2 * length : length; }
    bool operator==(const Track&) const = default;
};

// A sprite sheet's, whose frames may each have a length of their own: in seconds.
inline Track sheetTrack(double seconds) { return {seconds, 1, PlayMode::Loop}; }
inline constexpr KeyframeTiming kSheetTiming = KeyframeTiming::Continuous;
// A video's, by its length; which of its pictures that is, its file says.
inline constexpr KeyframeTiming kVideoTiming = KeyframeTiming::Continuous;
// A puppet's animation layers: its pose lies between two keys, so a step would hold a figure still at its animation's fps.
inline constexpr KeyframeTiming kPuppetTiming = KeyframeTiming::Continuous;

// A script's word on how it plays; as made, what plays from the scene's start, untouched.
struct Playback {
    bool playing = true;
    // Where it was, 0 to its track's period(), at the scene's time `at`; where it is while not playing, and `at` then 0.
    double from = 0;
    double at = 0;
    // Below 0 it plays backwards.
    double rate = 1;
    // It ends where its track does, though that goes round: a video whose loop is off.
    bool once = false;
    bool operator==(const Playback&) const = default;
};
// Either way, so that every place worked out with it is finite. In script_library.js too.
inline constexpr double kMaxPlaybackRate = 1000;
// A video's, whose every picture has to be decoded; it does not play backwards. In script_library.js too.
inline constexpr double kMaxVideoRate = 16;

// The moment one that plays once gets to its end, forwards or backwards.
inline double endOf(const Track& track, const Playback& playback)
{
    return playback.at + ((playback.rate < 0 ? 0 : track.length) - playback.from) / playback.rate / track.fps;
}

struct Playhead {
    double frame = 0;
    // The same as Playback::from has it, which tells the way back of a mirrored one from the way there.
    double place = 0;
    // The time it came to be there.
    double since = 0;
    // When it next differs, if `moving`: after the time asked for when Stepped, that very time when Continuous.
    double next = 0;
    bool moving = false;
    // It plays once, and has no further to go, playing or not.
    bool ended = false;
    // Playing forwards: how often it came to its end since Playback::at, and when it next does, infinite for never.
    double ends = 0;
    double nextEnd = std::numeric_limits<double>::infinity();
};

// The whole frames passed from `at` to `seconds`: the last n with at + n / fps <= seconds, by that very sum, so that the
// moment at + (n + 1) / fps, which Playhead::next names, is one at which the frame is n + 1.
inline double framesPassed(double fps, double at, double seconds)
{
    const double n = std::floor((seconds - at) * fps);
    const double passed = at + (n + 1) / fps <= seconds ? n + 1 : at + n / fps > seconds ? n - 1 : n;
    return std::max(passed, 0.0);
}

// Stepped, a playhead moves at its track's fps whatever its rate, by as many frames as that is.
inline Playhead playhead(const Track& track, const Playback& playback, double seconds, KeyframeTiming timing)
{
    const bool once = track.mode == PlayMode::Single || playback.once;
    if (!(track.fps > 0) || !(track.length > 0)) return {.ended = once};
    const double period = track.period();
    const double rate = playback.rate;
    const double end = rate < 0 ? 0 : track.length;
    const auto standing = [&](double place, double since) {
        return Playhead{.frame = place > track.length ? period - place : place, .place = place, .since = since,
                        .ended = once && (rate < 0 ? place <= 0 : place >= track.length)};
    };
    if (!playback.playing) return standing(playback.from, playback.at);
    const auto withEnds = [&](Playhead head) {
        if (!(rate > 0)) return head;
        // Two times worked out in two ways may differ by a hair.
        const double ends = std::floor((playback.from + std::max(seconds - playback.at, 0.0) * track.fps * rate) / track.length + 1e-9);
        head.ends = once ? std::min(ends, 1.0) : ends;
        if (!once || ends < 1) head.nextEnd = playback.at + ((ends + 1) * track.length - playback.from) / rate / track.fps;
        return head;
    };

    const bool stepped = timing == KeyframeTiming::Stepped;
    const double passed = stepped ? framesPassed(track.fps, playback.at, seconds) : std::max((seconds - playback.at) * track.fps, 0.0);
    const double since = stepped ? playback.at + passed / track.fps : std::max(seconds, playback.at);
    const double next = stepped ? playback.at + (passed + 1) / track.fps : seconds;
    const double gone = playback.from + passed * rate;
    if (once) {
        if (rate == 0) return standing(playback.from, since);
        // It stops on the moment it gets there, between two steps or not.
        const double last = endOf(track, playback);
        if (seconds >= last) return withEnds(standing(end, last));
        Playhead out = standing(std::clamp(gone, 0.0, track.length), since);
        out.ended = false;
        out.moving = true;
        out.next = stepped ? std::min(next, last) : seconds;
        return withEnds(out);
    }
    double place = std::fmod(gone, period);
    if (place < 0) place += period;
    Playhead out = standing(place < period ? place : 0, since);
    // A step of whole periods, fmod being exact, leaves it where it is.
    out.moving = stepped ? std::fmod(rate, period) != 0 : rate != 0;
    out.next = next;
    return withEnds(out);
}

} // namespace wallpaperx::we
