// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>

#include <sys/types.h>

namespace wallpaperx {

// Whether the WallpaperX plugin a plasmashell has loaded works with this daemon: kPluginCompatibility is the
// same in both. A process keeps the plugin it loaded first until it ends, whatever is installed over it.
enum class PlasmaPlugin {
    None,        // no WallpaperX plugin loaded
    Current,     // one that works with this daemon, of whatever build
    Outdated,    // one that does not, and a plasmashell started now would load one that does
    Mismatched,  // one that does not, and neither does the one a whole installed package names
    Unknown,     // could not be found out, or no whole package is installed: says nothing against an earlier answer
};

// As GetPlasmaPlugin answers it.
const char* plasmaPluginName(PlasmaPlugin plugin);

// Read from the plugin's file name, so nothing is asked of plasmashell, and a plugin from before the name
// carried a number is told too. Only from outside any container: the kernel refuses a process in a user
// namespace of its own, as Steam runs the app in, another process's memory map.
PlasmaPlugin plasmaPluginIn(pid_t pid);

// plasmaPluginIn() on a thread of its own, made when first needed: it looks through the data
// directories, and a slow one must not hold up the caller.
class PlasmaPluginReader {
public:
    // `done` is called on that thread. What is still waiting when this is destroyed is answered first.
    // Throws std::system_error when there can be no thread; `done` is then never called.
    void read(pid_t pid, std::function<void(PlasmaPlugin)> done);

private:
    struct Request {
        pid_t pid = 0;
        std::function<void(PlasmaPlugin)> done;
    };

    void run(std::stop_token stop);

    std::mutex m_mutex;
    std::condition_variable_any m_changed;
    std::deque<Request> m_waiting;
    // Last: it uses everything above.
    std::jthread m_thread;
};

}  // namespace wallpaperx
