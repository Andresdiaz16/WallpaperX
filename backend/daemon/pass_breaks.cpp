// SPDX-License-Identifier: GPL-2.0-or-later

#include "pass_breaks.h"

#include "crash_record.h"

#include <system_error>
#include <utility>

namespace wallpaperx {

void WallpaperManager::PassBreaks::Helper::start(std::function<void()> work, std::function<void()> done) {
    if (!m_thread.joinable()) m_thread = std::jthread([this](std::stop_token stop) { run(std::move(stop)); });
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_work = std::move(work);
        m_done = std::move(done);
        m_thrown = nullptr;
    }
    m_changed.notify_all();
}

bool WallpaperManager::PassBreaks::Helper::ended() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_work;
}

std::exception_ptr WallpaperManager::PassBreaks::Helper::finish() {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_changed.wait(lock, [this] { return !m_work; });
    return std::exchange(m_thrown, nullptr);
}

void WallpaperManager::PassBreaks::Helper::run(std::stop_token stop) {
    std::unique_lock<std::mutex> lock(m_mutex);
    while (m_changed.wait(lock, stop, [this] { return static_cast<bool>(m_work); })) {
        lock.unlock();
        std::exception_ptr thrown;
        try {
            m_work();
        } catch (...) {
            thrown = std::current_exception();
        }
        lock.lock();
        m_thrown = std::move(thrown);
        m_work = nullptr;
        // Under the lock, so that finish() returns only after it.
        m_done();
        m_changed.notify_all();
    }
}

WallpaperManager::PassBreaks::Turn WallpaperManager::PassBreaks::takeTurn() noexcept {
    const uint64_t before = m_manager.m_givenBack;
    bool running = false;
    {
        // What runs here names its own wallpaper, if any; a death in it is not this pass's doing.
        const BlameScope nobody({});
        m_manager.m_gpuMutex.unlock();
        running = m_other->run();
        m_manager.m_gpuMutex.lock();
    }
    m_givenBack += m_manager.m_givenBack - before;
    if (!running) return Turn::Stopping;
    std::lock_guard<std::mutex> stateLock(m_manager.m_stateMutex);
    if (m_manager.m_stop.inForce()) return Turn::OtherApp;
    const auto it = m_manager.m_monitors.find(m_monitorId);
    return it != m_manager.m_monitors.end() && it->second.wallpaperSeq == m_wallpaperSeq ? Turn::Wanted : Turn::Replaced;
}

void WallpaperManager::PassBreaks::abandon(Turn turn) {
    // Nothing of the wallpaper's runs any more. Before the unwinding, which waits for the GPU: a stop cut
    // short there must not refuse the wallpaper.
    ApplyingRecord::withdraw();
    using Why = BuildAbandoned::Why;
    throw BuildAbandoned{turn == Turn::Stopping ? Why::Stopping : turn == Turn::OtherApp ? Why::OtherApp : Why::Replaced};
}

void WallpaperManager::PassBreaks::step() {
    if (m_other == nullptr) return;
    if (const Turn turn = takeTurn(); turn != Turn::Wanted) abandon(turn);
}

void WallpaperManager::PassBreaks::await(const std::function<void(std::stop_token)>& work) {
    step();
    if (m_other == nullptr) return work({});

    std::stop_source giveUp;
    const BlameScope::Names names = BlameScope::current();
    try {
        m_helper.start(
            [&work, &names, token = giveUp.get_token()] {
                const BlameScope same(names);
                work(token);
            },
            [this] { m_other->interrupt(); });
    } catch (const std::system_error&) {
        // The machine has no thread to spare, so the others wait for this piece.
        work({});
        return step();
    }

    Turn ending = Turn::Wanted;
    for (;;) {
        if (const Turn turn = takeTurn(); turn != Turn::Wanted && turn != ending) {
            ending = turn;
            giveUp.request_stop();
        }
        // Once stopping nothing else has a turn to take; otherwise the others go on having theirs, the
        // work given up included.
        if (ending == Turn::Stopping || m_helper.ended()) break;
        m_other->wait();
    }
    const std::exception_ptr thrown = m_helper.finish();
    if (ending != Turn::Wanted) abandon(ending);
    if (thrown) std::rethrow_exception(thrown);
}

}  // namespace wallpaperx
