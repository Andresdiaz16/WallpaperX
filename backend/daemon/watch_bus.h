// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// How the watches (battery_watch.h, media_watch.h) reach a bus without ever waiting for it: sdbus-c++ blocks on the
// handshake.

#include <poll.h>

#include <systemd/sd-bus.h>

#include <sdbus-c++/sdbus-c++.h>

#include <functional>
#include <memory>

namespace wallpaperx {

// Closed, never flushed: a flush waits for a bus that may never answer.
struct BusClose {
    void operator()(sd_bus* bus) const noexcept { sd_bus_close_unref(bus); }
};
using Bus = std::unique_ptr<sd_bus, BusClose>;

// The bus `open` opens (sd_bus_open_system(), sd_bus_open_user()) once it has taken us in, so that sdbus-c++ has no
// handshake left to wait for. `wait` polls, and answers false once the watch is ending. Null then, with `error` 0, and
// when there is no bus, with its negative errno.
Bus joinBus(int (*open)(sd_bus**), const std::function<bool(sdbus::IConnection::PollData)>& wait, int& error);

// One wait of a watch's loop for what `data` names, and for `extra` besides, whose `revents` it sets. False once `stopFd` is
// readable, which ends the watch. Throws when it cannot wait.
bool pollBus(int stopFd, const sdbus::IConnection::PollData& data, pollfd* extra = nullptr);

// No answer yet: from a slow peer, and from one that left before answering.
bool unanswered(const sdbus::Error& error);

}  // namespace wallpaperx
