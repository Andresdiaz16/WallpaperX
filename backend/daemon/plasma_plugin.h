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

// The WallpaperX plugin a plasmashell has loaded, against the one it would load if started now. A
// process keeps the module it loaded first until it ends, whatever is installed over it.
enum class PlasmaPlugin {
    None,      // no WallpaperX plugin loaded
    Current,   // the same build as the installed one, wherever it was loaded from
    Outdated,  // another build, one without a build id included
    Unknown,   // the process cannot be read, or the installed plugin is missing or has no build id
};

// As GetPlasmaPlugin answers it.
const char* plasmaPluginName(PlasmaPlugin plugin);

// Compares the modules' build ids, so it works for every version of the plugin already loaded. Unknown on
// a kernel before Linux 6.11, which does not say what a deleted file's is. Only from outside any
// container: the kernel refuses a process in a user namespace of its own, as Steam runs the app in,
// another process's memory map.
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
