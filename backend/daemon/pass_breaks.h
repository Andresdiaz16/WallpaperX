// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// How a render pass that builds a wallpaper gives way, for WallpaperManager's own source files only.

#include "give_way.h"
#include "wallpaper_manager.h"

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>

namespace wallpaperx {

// Thrown out of a build no longer wanted. No std::exception, so nothing takes it for the build failing:
// no relief is tried, no fault recorded, and no other session drawn with instead.
struct BuildAbandoned {
    enum class Why {
        Replaced,  // the screen has been given another wallpaper
        Stopping,  // the daemon stops, or its device is lost
        OtherApp,  // another application has every wallpaper stopped; the request stays owed
    };
    Why why;
};

// One pass's, on the render thread. Each step() and await() gives the worker's other work its turn with
// m_gpuMutex released and the pass's blame laid down, and then throws BuildAbandoned when the pass's
// wallpaper is no longer wanted. So across either, sessions, kept stills and images that are not the
// pass's own may be gone, and no new session is there; m_gpuMutex must be held by the caller alone and
// m_stateMutex not at all.
//
// What await() runs, it runs on a thread of its own under the pass's blame. Given up, that is still waited
// for, with the wallpaper to blame until it ends: one that outlasts the daemon's stop limit is refused at
// the next start, and one cut off sooner by a second stop signal is not. With no other work to give way
// to, both run everything in place.
class WallpaperManager::PassBreaks final : public GiveWay {
public:
    PassBreaks(WallpaperManager& manager, OtherWork* other, int monitorId, uint64_t wallpaperSeq)
        : m_manager(manager), m_other(other), m_monitorId(monitorId), m_wallpaperSeq(wallpaperSeq) {}

    void step() override;
    void await(const std::function<void(std::stop_token)>& work) override;

    // How far m_givenBack has moved in the breaks so far: what was given back while the pass built, as
    // against by the pass itself.
    uint64_t givenBack() const { return m_givenBack; }

private:
    // One thread, made when first needed and kept for the next piece of work.
    class Helper {
    public:
        // `done` is called, on that thread, once ended() would answer true. Throws std::system_error when
        // there can be no thread, having run nothing.
        void start(std::function<void()> work, std::function<void()> done);
        bool ended() const;
        // Waits for the end. What the work threw, or null.
        std::exception_ptr finish();

    private:
        void run(std::stop_token stop);

        mutable std::mutex m_mutex;
        std::condition_variable_any m_changed;
        // Null once it has ended.
        std::function<void()> m_work;
        std::function<void()> m_done;
        std::exception_ptr m_thrown;
        // Last: it uses everything above.
        std::jthread m_thread;
    };

    enum class Turn { Wanted, Replaced, Stopping, OtherApp };
    // noexcept: await() holds what the helper is using across it.
    Turn takeTurn() noexcept;
    [[noreturn]] static void abandon(Turn turn);

    WallpaperManager& m_manager;
    OtherWork* const m_other;
    const int m_monitorId;
    const uint64_t m_wallpaperSeq;
    uint64_t m_givenBack = 0;
    Helper m_helper;
};

}  // namespace wallpaperx
