// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace wallpaperx {

// How deep a monitor's ring of images is, and what makes it that deep.
//
// Here rather than inside WallpaperManager because the KDE plugin sizes its import cache against
// the deepest a ring gets: a cache shallower than the ring is refilled every time the ring comes
// round, which is the per-picture import the cache exists to remove, and nothing fails or logs when
// that happens. That header cannot be included from the plugin -- it pulls in Vulkan, which the
// plugin neither links nor needs -- so the number lives where both sides can read it. Raising it
// also raises what each consumer keeps imported.

// How many of a monitor's images one consumer may hold at once. Two, because a consumer
// that has fetched a new frame goes on sampling the old one until the new one is on screen.
//
// A third hand-over is REFUSED, not made room for: the daemon has no evidence the consumer
// has stopped reading its oldest image, and drawing into one it is still sampling is the
// tearing this ring exists to prevent. What the cap buys is the depth below -- without a
// per-consumer bound, no depth guarantees a second consumer anything.
inline constexpr std::size_t kMaxHeldPerClient = 2;

// The most consumers a monitor's ring is made deeper for. Two: the desktop, and one auxiliary
// reader -- the lock screen, a screenshot tool, a debugging fetch over busctl.
inline constexpr std::size_t kFullConsumers = 2;

// Images a monitor needs while that many consumers hold some of them: the producer's reserve, plus
// a full hold for each. Nothing is ever taken back, so a consumer that fetches its fill and goes
// quiet keeps those images until it leaves; in a ring made for one, the desktop would be refused
// from then on, with no release coming to announce that it may ask again. Hence a ring is made
// deeper before a second consumer is handed its first image, never after. A third silent consumer
// cannot be survived at any depth for the same reason, which is where the arithmetic stops paying:
// each image costs ~8 MB at 1080p.
constexpr std::uint32_t ringDepthFor(std::size_t consumers) {
    return 1 + static_cast<std::uint32_t>(std::clamp<std::size_t>(consumers, 1, kFullConsumers) * kMaxHeldPerClient);
}

// The usual depth, for one consumer or none, and the deepest a ring gets.
inline constexpr std::uint32_t kLeastDepth = ringDepthFor(1);
inline constexpr std::uint32_t kTargetDepth = ringDepthFor(kFullConsumers);

// The most images one GetFrame request may say it can still draw. Bounds what a peer can make the
// daemon read per request; a consumer keeping one import per image of a ring, plus the one it is
// drawing from a ring rebuilt since, fits under it.
inline constexpr std::size_t kMaxKnownBuffers = 8;
static_assert(kMaxKnownBuffers > kTargetDepth);

}  // namespace wallpaperx
