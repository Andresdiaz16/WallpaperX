// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Which frame an animated preview starts on: one rule for the app's tiles and for the still the daemon has made for
// Plasma's settings page. The two decode with different libraries, so frames are handed in. Standard library only.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>

namespace wallpaperx {

struct FrameLook {
    bool blank;
    // Of opaque points on a fixed grid; only compared between frames of one animation or video.
    double brightness;
};

// `pixel(x, y)` is 0xAARRGGBB. An opaque pixel is lit with a colour channel of 32 or more, bright with one of 64 or more;
// a see-through one is neither: nothing is drawn there. Blank: at most 1 pixel in 50 is lit, and the bright ones are at
// most 1 in 100,000 or all lie in one box a quarter of the frame's width and height. So a black or clear frame with a
// logo, a cursor, a loading mark or faint noise is blank; a dark picture lights more than 1 in 50, and stars spread wider
// than the box.
template <class Pixel>
FrameLook lookOf(int width, int height, Pixel pixel)
{
    const std::int64_t litAllowed = std::int64_t(width) * height / 50;
    const std::int64_t specks = std::int64_t(width) * height / 100000;
    const int boxWidth = width / 4;
    const int boxHeight = height / 4;
    std::int64_t lit = 0;
    std::int64_t bright = 0;
    int left = width;
    int right = -1;
    int top = height;
    int bottom = -1;
    bool blank = true;
    for (int y = 0; y < height && blank; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::uint32_t p = pixel(x, y);
            if ((p & 0x80000000u) == 0 || (p & 0x00E0E0E0u) == 0) {
                continue;
            }
            ++lit;
            if ((p & 0x00C0C0C0u) != 0) {
                ++bright;
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = y;
            }
            if (lit > litAllowed || (bright > specks && (right - left >= boxWidth || bottom - top >= boxHeight))) {
                blank = false;
                break;
            }
        }
    }
    constexpr int kSamples = 64;
    const int stepX = std::max(1, width / kSamples);
    const int stepY = std::max(1, height / kSamples);
    int seen = 0;
    double sum = 0;
    for (int y = stepY / 2; y < height; y += stepY) {
        for (int x = stepX / 2; x < width; x += stepX) {
            const std::uint32_t p = pixel(x, y);
            ++seen;
            if (p >> 24 >= 128) {
                sum += double(((p >> 16 & 0xFF) * 11 + (p >> 8 & 0xFF) * 16 + (p & 0xFF) * 5) / 32);
            }
        }
    }
    return {blank, seen > 0 ? sum / seen : 0};
}

// Where an animation starts: frames before `frame` are never drawn.
struct AnimationStart {
    int frame = 0;
    // The search reached its bounds with every frame read blank: `frame` is the first it did not read.
    bool unfinished = false;
};

template <class Image>
struct TimedFrame {
    Image image;
    int lengthMs;
};

// Browsers show a frame given no length, or 10 ms or less, for 100 ms.
inline int shownForMs(int lengthMs) { return lengthMs <= 10 ? 100 : lengthMs; }

// The start of the animation whose first frame is `first`, and the picture there; `first` itself when it is not blank,
// and when no frame read is any better. `next()` reads the frame after, nothing at the end; every frame has `framePixels`.
//
// Reads on for kFadeMs after the first frame that is not blank, far enough to finish a fade, whose
// brightness rises in steps with plateaus between, so "the first frame no brighter than the one before"
// would stop inside it. Starting on the first frame near the brightest rather than on the brightest keeps
// a scene that only varies a little from losing its first second on every loop.
template <class Image, class Next, class Look>
std::pair<AnimationStart, Image> startOfAnimation(TimedFrame<Image> first, std::int64_t framePixels, Next next, Look look)
{
    // How far in the start may be: by the animation's own timing, and by pixels decoded, which bounds the work for a
    // large one.
    constexpr int kStartWithinMs = 3000;
    constexpr std::int64_t kStartWithinPixels = 32 << 20;
    constexpr int kFadeMs = 1000;
    // A frame this close to the brightest of the fade window ends the fade.
    constexpr double kNearBrightest = 0.9;
    // Frames kept while a fade is read. Past it the earliest are let go, so the start moves later in the fade.
    constexpr std::int64_t kKeptPixels = 8 << 20;

    struct Candidate {
        int frame;
        double brightness;
        Image image;
    };

    if (!look(first.image).blank) {
        return {AnimationStart{}, std::move(first.image)};
    }
    std::int64_t decoded = framePixels;
    int startsAt = first.lengthMs;
    std::optional<int> litAt;
    // The frames that can still be the start, in order: each brighter than every lit frame before it, and
    // all within kNearBrightest of the last, the brightest so far. The start is the first left.
    std::deque<Candidate> candidates;
    int frame = 1;
    bool ended = false;
    for (; startsAt <= kStartWithinMs && decoded + framePixels <= kStartWithinPixels &&
           (!litAt || startsAt <= *litAt + kFadeMs);
         ++frame) {
        std::optional<TimedFrame<Image>> read = next();
        if (!read) {
            ended = true;
            break;
        }
        decoded += framePixels;
        const int at = std::exchange(startsAt, startsAt + read->lengthMs);
        const FrameLook seen = look(read->image);
        if (seen.blank || (!candidates.empty() && seen.brightness <= candidates.back().brightness)) {
            continue;
        }
        litAt = litAt.value_or(at);
        while (!candidates.empty() && (candidates.front().brightness < kNearBrightest * seen.brightness ||
                                       std::int64_t(candidates.size() + 1) * framePixels > kKeptPixels)) {
            candidates.pop_front();
        }
        candidates.push_back({frame, seen.brightness, std::move(read->image)});
    }
    if (!candidates.empty()) {
        return {AnimationStart{candidates.front().frame}, std::move(candidates.front().image)};
    }
    return {ended ? AnimationStart{} : AnimationStart{frame, true}, std::move(first.image)};
}

} // namespace wallpaperx
