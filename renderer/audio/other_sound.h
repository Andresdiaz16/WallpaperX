// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <string>

namespace wallpaperx {

// Whether another application plays sound, as the PipeWire server tells it: a playback stream of its own is
// running there, neither muted nor turned down to nothing, as the desktop's volume list does it. A stream
// WallpaperX plays, from any process, is not counted, nor one that only passes on what others play, such as an
// equalizer's, which would carry our own sound back as another's. What the streams hold is not read, so one
// kept running with silence in it counts, as that of an application muted by its own button may be. Nor is the
// output device's own volume: while that is off nothing is heard, the wallpaper no more than the others.
//
// It lists the server's streams and is told of each change: nothing is recorded, no stream is made, and
// nothing is asked again and again but a server that refuses, every few seconds. The connection lives as long
// as this does.
class OtherSound {
public:
    // `log` receives a line when the server cannot be reached, and when it can be again. `changed` follows
    // every change of playing(), and connected() becoming true. Both are called on this object's thread
    // until it is destroyed; `changed` must only signal its owner. Throws when its thread cannot be started.
    OtherSound(std::function<void(const std::string&)> log, std::function<void()> changed);
    ~OtherSound();
    OtherSound(const OtherSound&) = delete;
    OtherSound& operator=(const OtherSound&) = delete;

    // False unless connected(). Any thread.
    bool playing() const noexcept;
    // Whether the server is connected and has told of every stream there was, so that playing() is its word. Read
    // before playing() where both are. Any thread.
    bool connected() const noexcept;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

}  // namespace wallpaperx
