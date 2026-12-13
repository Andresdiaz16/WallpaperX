// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <stop_token>

namespace wallpaperx {

// How long work on the GPU thread, building a wallpaper, lets that thread's other work through. This one
// lets nothing through: everything runs where it is called, in turn. It holds nothing, so any number of
// threads may share inPlace().
//
// Either call may submit GPU work of others', and free what is others', before it returns. It may also
// throw something that is no std::exception, when what is being built is no longer wanted: unwind, and
// let it pass.
class GiveWay {
public:
    GiveWay() = default;
    virtual ~GiveWay() = default;
    GiveWay(const GiveWay&) = delete;
    GiveWay& operator=(const GiveWay&) = delete;

    static GiveWay& inPlace() {
        static GiveWay only;
        return only;
    }

    // Between two steps.
    virtual void step() {}

    // Runs `work`, maybe on another thread, and returns once it has ended, throwing what it threw. So it
    // may use the caller's locals, but nothing of the Device's: mapped memory is the exception. `work` may
    // end early, with any result, once its token asks it to; nothing uses what it leaves then.
    virtual void await(const std::function<void(std::stop_token)>& work) { work({}); }
};

}  // namespace wallpaperx
