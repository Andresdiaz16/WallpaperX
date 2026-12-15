// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <string>

namespace wallpaperx {

// Whether the computer runs on battery, as UPower's OnBattery says on the system bus: read when UPower is
// found there and followed by its change signal. Batteries are not looked at one by one, so a headset or a
// mouse running down counts for nothing.
//
// Its own connection to the system bus, made on its own thread so that nothing waits for it, its end included:
// that thread never blocks on the bus. What UPower last said stands until it says otherwise, across its restart
// and while it is gone; before it has said anything the computer is taken to be on mains power. It is never
// started, as calls go to the name's present owner only. Without a system bus, or once it is lost, the computer
// is taken to be on mains power for this object's life: the bus is never tried again.
class BatteryWatch {
public:
    // `log` receives a line when the system bus or UPower cannot be reached, and when they can be again.
    // `changed` follows every change of onBattery(), answered() and looked(). Both are called on this object's thread
    // until it is destroyed; `changed` must only signal its owner. Throws when its thread cannot be started.
    BatteryWatch(std::function<void(const std::string&)> log, std::function<void()> changed);
    ~BatteryWatch();
    BatteryWatch(const BatteryWatch&) = delete;
    BatteryWatch& operator=(const BatteryWatch&) = delete;

    // Whether UPower last said so; false before it has, and once the system bus is lost. Any thread.
    bool onBattery() const noexcept;
    // Whether what stands is UPower's word. Any thread.
    bool answered() const noexcept;
    // Whether the first look has ended: UPower answered or failed to, or is not on the system bus, or there is
    // no system bus. It ends no later than about three seconds after construction, reaching the bus included;
    // what it was waiting for is still waited for. Any thread.
    bool looked() const noexcept;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

}  // namespace wallpaperx
