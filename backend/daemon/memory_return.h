// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <malloc.h>

#include <condition_variable>
#include <exception>
#include <mutex>
#include <stop_token>
#include <thread>

namespace wallpaperx {

// Gives the memory freed back to the system, which the allocator otherwise keeps for each thread that had it. On a thread of
// its own, as what is given back is unmapped with that thread's part of the allocator locked: a thread that allocates from
// the same part waits for that and for no more. The thread has its maker's priority, so it is not made by one that runs only
// when the processor is idle.
class MemoryReturn {
public:
    MemoryReturn() {
        try {
            m_thread = std::jthread([this](std::stop_token stop) {
                std::unique_lock lock(m_mutex);
                while (m_asked.wait(lock, stop, [this] { return m_owed; })) {
                    m_owed = false;
                    lock.unlock();
                    (void)::malloc_trim(0);
                    lock.lock();
                }
            });
        } catch (const std::exception&) {
            // It stays with the daemon, for what it loads next.
        }
    }

    // Once something large is done with: loaded, got ready or stopped. Any thread; waits for nothing.
    void ask() {
        {
            std::lock_guard lock(m_mutex);
            m_owed = true;
        }
        m_asked.notify_one();
    }

private:
    std::mutex m_mutex;
    std::condition_variable_any m_asked;
    bool m_owed = false;
    // Last, as it uses the rest until it is joined.
    std::jthread m_thread;
};

}  // namespace wallpaperx
