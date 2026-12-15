// SPDX-License-Identifier: GPL-2.0-or-later

#include "battery_watch.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include <sdbus-c++/sdbus-c++.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace wallpaperx {

namespace {

constexpr const char* kUPowerName = "org.freedesktop.UPower";
constexpr const char* kUPowerPath = "/org/freedesktop/UPower";
constexpr const char* kOnBattery = "OnBattery";

// A daemon starting with Pause chosen holds it until the first look ends, so the look, reaching the bus
// included, ends this soon after the watch starts. What it was waiting for is still waited for.
constexpr std::chrono::seconds kFirstLookLimit{3};

// No answer yet: from a slow peer, and from one that left before answering.
bool unanswered(const sdbus::Error& error) {
    const std::string& name = error.getName();
    return name == "org.freedesktop.DBus.Error.NoReply" || name == "org.freedesktop.DBus.Error.Timeout";
}

// Asked by a unique name that has left the bus.
bool gone(const sdbus::Error& error) {
    const std::string& name = error.getName();
    return name == "org.freedesktop.DBus.Error.ServiceUnknown" || name == "org.freedesktop.DBus.Error.NameHasNoOwner";
}

// UPower's arrival and departure, and a change of its own properties. Never a battery's: those are other objects.
constexpr const char* kOwnerRule =
    "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',interface='org.freedesktop.DBus',"
    "member='NameOwnerChanged',arg0='org.freedesktop.UPower'";
constexpr const char* kChangeRule =
    "type='signal',path='/org/freedesktop/UPower',interface='org.freedesktop.DBus.Properties',"
    "member='PropertiesChanged',arg0='org.freedesktop.UPower'";

// Closed, never flushed: a flush waits for a bus that may never answer.
struct BusClose {
    void operator()(sd_bus* bus) const noexcept { sd_bus_close_unref(bus); }
};
using Bus = std::unique_ptr<sd_bus, BusClose>;

}  // namespace

// Everything below `stopFd` belongs to the thread.
struct BatteryWatch::State {
    // Looking until the first look ends; NoAnswer, taken as mains power, while nothing UPower said stands.
    enum class Power : unsigned char { Looking, NoAnswer, Mains, Battery };

    std::function<void(const std::string&)> log;
    std::function<void()> changed;
    std::atomic<Power> power{Power::Looking};
    std::chrono::steady_clock::time_point lookEnds;

    // Readable once the watch is ending, and never read, so every wait from then on returns at once.
    int stopFd = -1;

    // The bus itself, asked who owns UPower's name.
    std::unique_ptr<sdbus::IProxy> driver;
    // UPower's present owner, by its unique name, which no call can start a service by. Null with none.
    std::unique_ptr<sdbus::IProxy> owner;
    // Empty for none; nothing until the bus has said.
    std::optional<std::string> ownerName;
    bool absenceLogged = false;
    // Since the present owner, or the bus about it, last answered.
    bool slowLogged = false;

    std::thread thread;

    ~State() {
        if (stopFd >= 0) ::close(stopFd);
    }
    bool wait(sdbus::IConnection::PollData data);
    Bus connect();
    void run();
    void serve(sdbus::IConnection& connection);
    void find(sdbus::IConnection& connection, std::optional<std::string> again);
    void follow(sdbus::IConnection& connection, const std::string& unique);
    // Again: asked after UPower answered the last read with an error, so another error is not asked again.
    enum class Read : bool { First, Again };
    void ask(sdbus::IConnection& connection, Read read = Read::First);
    void take(const sdbus::Variant& value);
    void set(Power next);
    void endLook();
};

void BatteryWatch::State::set(Power next) {
    if (power.exchange(next, std::memory_order_acq_rel) != next) changed();
}

// Ends the first look with nothing said, if it has not ended; whatever stands stays.
void BatteryWatch::State::endLook() {
    Power looking = Power::Looking;
    if (power.compare_exchange_strong(looking, Power::NoAnswer, std::memory_order_acq_rel)) changed();
}

void BatteryWatch::State::take(const sdbus::Variant& value) {
    if (value.containsValueOfType<bool>()) {
        set(value.get<bool>() ? Power::Battery : Power::Mains);
    } else {
        endLook();
    }
}

void BatteryWatch::State::ask(sdbus::IConnection& connection, Read read) {
    owner->callMethodAsync("Get")
        .onInterface("org.freedesktop.DBus.Properties")
        .withArguments(std::string(kUPowerName), std::string(kOnBattery))
        .uponReplyInvoke([this, &connection, read](std::optional<sdbus::Error> error, sdbus::Variant value) {
            if (!error) {
                slowLogged = false;
                take(value);
                return;
            }
            // Its departure follows, and is logged there.
            if (gone(*error)) {
                endLook();
                return;
            }
            if (unanswered(*error)) {
                endLook();
                // The bus says whether it is still there, after any word of its departure.
                find(connection, ownerName);
                return;
            }
            // Asked once more, by the same unique name: an owner that left answers that with its departure. The
            // look is left to the retry or its time limit.
            if (read == Read::First) {
                try {
                    ask(connection, Read::Again);
                    return;
                } catch (const std::exception&) {
                    // Not thrown out of a bus callback. The connection's own failure ends its loop.
                }
            }
            // An error changes nothing that stands.
            endLook();
            log("UPower did not say whether the computer is on battery, so what it last said stands, or mains "
                "power if nothing: " + error->getMessage());
        });
}

// Asks the bus who owns UPower's name and follows that. `again` is an owner that gave no answer: asked again if
// it still owns the name. The bus answers in order, so one that left has been followed away by then.
// Asked again until the bus answers, which is the only wait: a bus or a UPower still starting answers.
void BatteryWatch::State::find(sdbus::IConnection& connection, std::optional<std::string> again) {
    try {
        driver->callMethodAsync("GetNameOwner")
            .onInterface("org.freedesktop.DBus")
            .withArguments(std::string(kUPowerName))
            .uponReplyInvoke([this, &connection, again](std::optional<sdbus::Error> error, std::string unique) {
                if (error && error->getName() != "org.freedesktop.DBus.Error.NameHasNoOwner") {
                    endLook();
                    if (!unanswered(*error)) {
                        log("the system bus did not say whether UPower is on it, so what UPower last said stands, "
                            "or mains power if nothing: " + error->getMessage());
                        return;
                    }
                    if (!slowLogged) log("the system bus is slow to say whether UPower is on it, so it is asked again");
                    slowLogged = true;
                    find(connection, again);
                    return;
                }
                if (error) unique.clear();
                if (unique != ownerName || again != ownerName || owner == nullptr) {
                    follow(connection, unique);
                    return;
                }
                if (!slowLogged) log("UPower is slow to say whether the computer is on battery, so it is asked again");
                slowLogged = true;
                try {
                    ask(connection);
                } catch (const std::exception&) {
                    // Not thrown out of a bus callback. The connection's own failure ends its loop.
                }
            });
    } catch (const std::exception& e) {
        // Not thrown out of a bus callback. The connection's own failure ends its loop.
        endLook();
        log(std::string("the system bus could not be asked whether UPower is on it, so what UPower last said "
                        "stands, or mains power if nothing: ") + e.what());
    }
}

void BatteryWatch::State::follow(sdbus::IConnection& connection, const std::string& unique) {
    if (unique == ownerName) return;
    // Cancels a question the last owner has not answered.
    owner.reset();
    ownerName = unique;
    slowLogged = false;
    if (unique.empty()) {
        endLook();
        if (!absenceLogged) {
            log("UPower is not on the system bus, so what it last said stands, or mains power if nothing, until it "
                "is");
        }
        absenceLogged = true;
        return;
    }
    if (absenceLogged) log("UPower is on the system bus again");
    absenceLogged = false;
    try {
        owner = sdbus::createProxy(connection, sdbus::ServiceName{unique}, sdbus::ObjectPath{kUPowerPath});
        ask(connection);
    } catch (const std::exception& e) {
        // Not thrown out of a bus callback. The connection's own failure ends its loop.
        endLook();
        log(std::string("UPower could not be asked whether the computer is on battery, so what it last said "
                        "stands, or mains power if nothing: ") + e.what());
    }
}

// Returns once the watch is ending. Throws when the connection fails.
void BatteryWatch::State::serve(sdbus::IConnection& connection) {
    // The rules before the question, so that nothing said after it is answered goes unheard: the bus delivers
    // in order, so whatever arrives last is the latest word.
    // Asynchronous, as nothing here may wait for the bus. One that fails to be added closes the connection.
    connection.addMatchAsync(kOwnerRule, [this, &connection](sdbus::Message message) {
        std::string name, before, after;
        try {
            message >> name >> before >> after;
        } catch (const sdbus::Error&) {
            return;
        }
        if (name == kUPowerName) follow(connection, after);
    }, {});
    connection.addMatchAsync(kChangeRule, [this, &connection](sdbus::Message message) {
        const char* sender = message.getSender();
        if (owner == nullptr || sender == nullptr || *ownerName != sender) return;
        std::string interface;
        std::map<std::string, sdbus::Variant> values;
        std::vector<std::string> invalidated;
        try {
            message >> interface >> values >> invalidated;
        } catch (const sdbus::Error&) {
            return;
        }
        if (const auto it = values.find(kOnBattery); it != values.end()) {
            take(it->second);
        } else if (std::ranges::find(invalidated, kOnBattery) != invalidated.end()) {
            try {
                ask(connection);
            } catch (const std::exception& e) {
                // Not thrown out of a bus callback. The connection's own failure ends its loop.
                endLook();
                log(std::string("UPower could not be asked whether the computer is on battery, so what it last said "
                                "stands, or mains power if nothing: ") + e.what());
            }
        }
    }, {});
    driver = sdbus::createProxy(connection, sdbus::ServiceName{"org.freedesktop.DBus"},
                                sdbus::ObjectPath{"/org/freedesktop/DBus"});
    find(connection, std::nullopt);
    for (;;) {
        (void)connection.processPendingEvent();
        if (!wait(connection.getEventLoopPollData())) return;
    }
}

// False once the watch is ending. Ends the first look when its time is up. Throws when it cannot wait.
bool BatteryWatch::State::wait(sdbus::IConnection::PollData data) {
    const bool looking = power.load(std::memory_order_acquire) == Power::Looking;
    if (looking) {
        // Both on CLOCK_MONOTONIC.
        data.timeout =
            std::min(data.timeout, std::chrono::duration_cast<std::chrono::microseconds>(lookEnds.time_since_epoch()));
    }
    std::array<pollfd, 3> fds{{{stopFd, POLLIN, 0}, {data.fd, data.events, 0}, {data.eventFd, POLLIN, 0}}};
    if (::poll(fds.data(), fds.size(), data.getPollTimeout()) < 0) {
        if (errno == EINTR) return true;
        throw std::system_error(errno, std::generic_category(), "cannot wait for the system bus");
    }
    if (fds[0].revents != 0) return false;
    if (looking && std::chrono::steady_clock::now() >= lookEnds) endLook();
    if ((fds[2].revents & POLLIN) != 0) {
        // sdbus-c++'s wake-up for its own loop, which is not run here: emptied, or it stays readable.
        eventfd_t ignored = 0;
        (void)::eventfd_read(data.eventFd, &ignored);
    }
    return true;
}

// The bus once it has taken us in, so that sdbus-c++ has no handshake left to wait for. Null when the watch
// is ending, or when there is no bus, which is logged.
Bus BatteryWatch::State::connect() {
    sd_bus* opened = nullptr;
    int r = sd_bus_open_system(&opened);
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
    log(std::string("the system bus cannot be reached, so the computer is taken to be on mains power until the "
                    "daemon starts again: ") + std::strerror(-r));
    return nullptr;
}

void BatteryWatch::State::run() {
    Bus bus;
    std::unique_ptr<sdbus::IConnection> connection;
    std::optional<std::string> lost;
    try {
        bus = connect();
        if (bus == nullptr) {
            endLook();
            return;
        }
        // A reference of its own: ours outlives the connection, so the bus is closed before the connection's end
        // flushes it.
        connection = sdbus::createBusConnection(sd_bus_ref(bus.get()));
        serve(*connection);
    } catch (const std::exception& e) {
        lost = e.what();
    }
    if (bus != nullptr) sd_bus_close(bus.get());
    // Before the connection the proxies use goes.
    owner.reset();
    driver.reset();
    connection.reset();
    if (!lost) return;
    set(Power::NoAnswer);
    log("lost the system bus, so the computer is taken to be on mains power until the daemon starts again: " + *lost);
}

BatteryWatch::BatteryWatch(std::function<void(const std::string&)> log, std::function<void()> changed)
    : m_state(std::make_unique<State>()) {
    m_state->stopFd = ::eventfd(0, EFD_CLOEXEC);
    if (m_state->stopFd < 0) throw std::system_error(errno, std::generic_category(), "cannot make the stop signal");
    m_state->log = std::move(log);
    m_state->changed = std::move(changed);
    m_state->lookEnds = std::chrono::steady_clock::now() + kFirstLookLimit;
    m_state->thread = std::thread([state = m_state.get()] { state->run(); });
}

BatteryWatch::~BatteryWatch() {
    // An eventfd write of 1 cannot block or fail: the counter is far from its limit.
    (void)::eventfd_write(m_state->stopFd, 1);
    m_state->thread.join();
}

bool BatteryWatch::onBattery() const noexcept {
    return m_state->power.load(std::memory_order_acquire) == State::Power::Battery;
}

bool BatteryWatch::answered() const noexcept {
    const State::Power power = m_state->power.load(std::memory_order_acquire);
    return power == State::Power::Mains || power == State::Power::Battery;
}

bool BatteryWatch::looked() const noexcept {
    return m_state->power.load(std::memory_order_acquire) != State::Power::Looking;
}

}  // namespace wallpaperx
