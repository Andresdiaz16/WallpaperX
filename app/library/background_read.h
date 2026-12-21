// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QFutureWatcher>
#include <QThreadPool>

namespace wallpaperx {

// Watches a read run off the GUI thread. Dropping it cancels its read, and a cancelled read that has not started
// never does.
template <typename T>
class CancellingWatcher : public QFutureWatcher<T> {
public:
    ~CancellingWatcher() override { this->future().cancel(); }
};

// A pool of `threads` for such reads, never destroyed: ~QThreadPool waits for running reads, so owning it would let
// one stuck on a stalled folder hang exit.
inline QThreadPool* unownedPool(int threads)
{
    auto* pool = new QThreadPool;
    pool->setMaxThreadCount(threads);
    return pool;
}

} // namespace wallpaperx
