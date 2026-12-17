// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "we_scripts/media_state.h"

#include <functional>
#include <memory>
#include <string>

namespace wallpaperx {

// What plays on the computer, from the players on the session bus (the freedesktop.org MPRIS specification): each is
// asked once when it is found and when its song or its playing changes, and followed by its change signals. Nothing is
// asked on a timer. Of several the one playing, else the one paused, and of those the last that began to; a browser's
// extension for Plasma only where nothing else is, as the browser speaks for itself and has the picture.
//
// Its own connection to the session bus, made on its own thread, which waits for nothing but changes, so that a player
// that hangs costs nothing. No player is ever started. All a player says is bounded: the length of each text, how often
// state() changes, and one that floods the bus is let go of until it starts again. No title is logged.
//
// Pictures are read from this computer's files, or are in the address itself, and never come from the network, though some
// players name nothing else (album_picture.h). One that is the same as the one before is no change. Why one cannot be
// shown is logged, once a song, without its title or address.
class MediaWatch {
public:
    // As BatteryWatch's: `log` receives a line when the bus cannot be reached and the like; `changed` follows every
    // change of state(), and must only signal its owner. Both are called on this object's thread until it is destroyed.
    // Throws when its thread cannot be started.
    MediaWatch(std::function<void(const std::string&)> log, std::function<void()> changed);
    ~MediaWatch();
    MediaWatch(const MediaWatch&) = delete;
    MediaWatch& operator=(const MediaWatch&) = delete;

    // Null until there is something to tell: a player that plays or pauses, or that the bus is lost. Any thread.
    std::shared_ptr<const we::MediaState> state() const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

}  // namespace wallpaperx
