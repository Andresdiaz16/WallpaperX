// SPDX-License-Identifier: GPL-3.0-or-later

#include "watch_bus.h"

#include <sys/eventfd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <string>
#include <system_error>

namespace wallpaperx {

Bus joinBus(int (*open)(sd_bus**), const std::function<bool(sdbus::IConnection::PollData)>& wait, int& error) {
    error = 0;
    sd_bus* opened = nullptr;
    int r = open(&opened);
    Bus bus(opened);
    while (r >= 0) {
        if (sd_bus_is_ready(bus.get()) > 0) return bus;
        if (sd_bus_is_open(bus.get()) <= 0) {
            r = -ECONNRESET;
            break;
        }
        r = sd_bus_process(bus.get(), nullptr);
        if (r != 0) continue;
        const int events = sd_bus_get_events(bus.get());
        std::uint64_t until = 0;
        r = events < 0 ? events : sd_bus_get_timeout(bus.get(), &until);
        if (r < 0) break;
        const std::chrono::microseconds timeout =
            until == UINT64_MAX ? std::chrono::microseconds::max() : std::chrono::microseconds(until);
        if (!wait({sd_bus_get_fd(bus.get()), static_cast<short>(events), timeout, -1})) return nullptr;
    }
    error = r;
    return nullptr;
}

bool pollBus(int stopFd, const sdbus::IConnection::PollData& data, pollfd* extra) {
    std::array<pollfd, 4> fds{{{stopFd, POLLIN, 0}, {data.fd, data.events, 0}, {data.eventFd, POLLIN, 0}, {-1, 0, 0}}};
    if (extra != nullptr) fds[3] = *extra;
    if (::poll(fds.data(), fds.size(), data.getPollTimeout()) < 0) {
        if (errno != EINTR) throw std::system_error(errno, std::generic_category(), "cannot wait for the bus");
        for (pollfd& fd : fds) fd.revents = 0;
    }
    if (extra != nullptr) extra->revents = fds[3].revents;
    if (fds[0].revents != 0) return false;
    if ((fds[2].revents & POLLIN) != 0) {
        // sdbus-c++'s wake-up for its own loop, which is not run here: emptied, or it stays readable.
        eventfd_t ignored = 0;
        (void)::eventfd_read(data.eventFd, &ignored);
    }
    return true;
}

bool unanswered(const sdbus::Error& error) {
    const std::string& name = error.getName();
    return name == "org.freedesktop.DBus.Error.NoReply" || name == "org.freedesktop.DBus.Error.Timeout";
}

}  // namespace wallpaperx
