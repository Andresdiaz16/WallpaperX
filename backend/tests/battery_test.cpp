// SPDX-License-Identifier: GPL-3.0-or-later

// What the wallpapers do while the computer runs on battery (goals P4.437 to P4.441). In process, as
// other_app_audio_test, with a system bus each phase starts for itself (dbus-daemon, no service directory, except
// noStart's, whose only one holds a counting stand-in) and a UPower stand-in this test plays on it with sd-bus. What
// UPower is asked, and when, is read from the stand-in, never from the code under test.

#include "daemon/render_worker.h"
#include "daemon/scene_preparer.h"
#include "daemon/wallpaper_manager.h"
#include "tests/client/daemon_client.h"
#include "tests/client/scratch_dir.h"
#include "tests/name_watcher.h"
#include "tests/other_app_rig.h"
#include "tests/scene_rig.h"
#include "tests/stream_capture.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <nlohmann/json.hpp>
#include <systemd/sd-bus.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using namespace wallpaperx::testing::other_app;
using wallpaperx::WallpaperManager;

namespace {

constexpr const char* kPath = "/org/freedesktop/UPower";

// A short directory for sockets, whose paths hold at most 107 bytes; under the entry's private runtime one.
fs::path socketDir() {
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    std::string name = std::string(runtime != nullptr && *runtime != '\0' ? runtime : "/tmp") + "/wxb.XXXXXX";
    if (::mkdtemp(name.data()) == nullptr) return {};
    return name;
}

// A dbus-daemon of the phase's own, its configuration in `dir`, made the process's system bus.
class SystemBus {
public:
    SystemBus(const fs::path& dir, const char* included) : m_socket(socketDir() / "system_bus") {
        const fs::path conf = dir / "system.conf";
        std::ofstream(conf) << "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN\" "
                               "\"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n<busconfig><listen>unix:path="
                            << m_socket.string() << "</listen><include>" << included << "</include></busconfig>\n";
        const std::string arg = "--config-file=" + conf.string();
        char* argv[] = {const_cast<char*>(WALLPAPERX_DBUS_DAEMON), const_cast<char*>("--nofork"), const_cast<char*>(arg.c_str()), nullptr};
        if (::posix_spawn(&m_pid, WALLPAPERX_DBUS_DAEMON, nullptr, nullptr, argv, environ) != 0) {
            m_pid = -1;
            harnessFailure("the private system bus could not be started");
            return;
        }
        if (!waitFor(10s, [&] { return fs::exists(m_socket); })) {
            harnessFailure("the private system bus never listened");
            return;
        }
        ::setenv("DBUS_SYSTEM_BUS_ADDRESS", address().c_str(), 1);
        ok = true;
    }
    ~SystemBus() {
        stop();
        std::error_code ec;
        fs::remove_all(m_socket.parent_path(), ec);
    }
    std::string address() const { return "unix:path=" + m_socket.string(); }
    void stop() {
        if (m_pid <= 0) return;
        ::kill(m_pid, SIGTERM);
        ::waitpid(m_pid, nullptr, 0);
        m_pid = -1;
    }
    bool ok = false;

private:
    fs::path m_socket;
    pid_t m_pid = -1;
};

// A system bus that takes connections in and never reads from them.
class SilentBus {
public:
    SilentBus() : m_dir(socketDir()) {
        const std::string path = (m_dir / "silent_bus").string();
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        if (m_dir.empty() || path.size() >= sizeof a.sun_path) {
            harnessFailure("no socket path short enough for the silent system bus");
            return;
        }
        std::snprintf(a.sun_path, sizeof a.sun_path, "%s", path.c_str());
        m_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (m_fd < 0 || ::bind(m_fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(m_fd, 16) != 0) {
            harnessFailure("the silent system bus could not listen");
            return;
        }
        ::setenv("DBUS_SYSTEM_BUS_ADDRESS", ("unix:path=" + path).c_str(), 1);
        ok = true;
    }
    ~SilentBus() {
        for (const int fd : m_taken) ::close(fd);
        if (m_fd >= 0) ::close(m_fd);
        std::error_code ec;
        fs::remove_all(m_dir, ec);
    }
    // How many connections it has had, taken in and still never read.
    int connections() {
        for (int fd; m_fd >= 0 && (fd = ::accept4(m_fd, nullptr, nullptr, SOCK_CLOEXEC)) >= 0;) m_taken.push_back(fd);
        return static_cast<int>(m_taken.size());
    }
    bool ok = false;

private:
    fs::path m_dir;
    int m_fd = -1;
    std::vector<int> m_taken;
};

// A client of the system bus on its own thread; as UPower when `name` is set. Every bus call is made on that
// thread, the only one that touches its sd_bus.
class Peer {
public:
    // How the first read is answered, later ones being answered normally; FailAll fails every read.
    enum class Get { Answer, Hold, Fail, FailAll };

    Peer(const std::string& address, bool upower, bool onBattery, Get first = Get::Answer)
        : m_onBattery(onBattery), m_first(first) {
        auto started = std::make_shared<std::promise<bool>>();
        std::future<bool> up = started->get_future();
        m_thread = std::jthread([this, address, upower, started](std::stop_token stop) {
            sd_bus* bus = nullptr;
            bool good = sd_bus_new(&bus) >= 0 && sd_bus_set_address(bus, address.c_str()) >= 0 &&
                        sd_bus_set_bus_client(bus, 1) >= 0 && sd_bus_start(bus) >= 0;
            if (good && upower) {
                good = sd_bus_add_object(bus, nullptr, kPath, &Peer::onMessage, this) >= 0 &&
                       sd_bus_request_name(bus, "org.freedesktop.UPower", 0) >= 0;
            }
            m_bus = bus;
            started->set_value(good);
            while (good && !stop.stop_requested() && !m_left) {
                while (sd_bus_process(bus, nullptr) > 0) {
                }
                std::vector<std::function<void()>> work;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    work.swap(m_work);
                }
                for (auto& w : work) w();
                (void)sd_bus_wait(bus, 5000);
            }
            for (sd_bus_message* m : m_held) sd_bus_message_unref(m);
            if (bus != nullptr) sd_bus_flush_close_unref(bus);
        });
        ok = up.wait_for(10s) == std::future_status::ready && up.get();
        if (!ok) harnessFailure(upower ? "the UPower stand-in could not take its name" : "a bus client could not connect");
    }
    ~Peer() {
        m_thread.request_stop();
        if (m_thread.joinable()) m_thread.join();
    }

    int gets() const { return m_gets.load(); }
    // Runs `work` on the peer's thread and waits for it; false, as a harness fault, when it did not run.
    bool run(std::function<void(sd_bus*)> work) {
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> ran = done->get_future();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_work.push_back([this, work, done] {
                work(m_bus);
                done->set_value();
            });
        }
        if (ran.wait_for(10s) == std::future_status::ready) return true;
        harnessFailure("the bus peer did not run its work within 10 s");
        return false;
    }
    // PropertiesChanged from `path` for `interface`: OnBattery set to `value`, or invalidated with none.
    // Followed by a round trip to the bus, so the bus has passed the signal on before this returns.
    bool signal(const char* path, const char* interface, std::optional<bool> value, bool deviceToo = false) {
        if (value && std::string_view(path) == kPath) m_onBattery = *value;
        return run([=](sd_bus* bus) {
            sd_bus_message* m = nullptr;
            sd_bus_message_new_signal(bus, &m, path, "org.freedesktop.DBus.Properties", "PropertiesChanged");
            sd_bus_message_append(m, "s", interface);
            sd_bus_message_open_container(m, 'a', "{sv}");
            if (value) sd_bus_message_append(m, "{sv}", "OnBattery", "b", static_cast<int>(*value));
            if (deviceToo) {
                sd_bus_message_append(m, "{sv}", "State", "u", 2u);
                sd_bus_message_append(m, "{sv}", "Percentage", "d", 3.0);
            }
            sd_bus_message_close_container(m);
            if (value) {
                sd_bus_message_append(m, "as", 0);
            } else {
                sd_bus_message_append(m, "as", 1, "OnBattery");
            }
            sd_bus_send(bus, m, nullptr);
            sd_bus_message_unref(m);
            sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetId",
                               nullptr, nullptr, "");
        });
    }
    // Answers every Get held so far with what OnBattery is now.
    bool release() {
        return run([this](sd_bus*) {
            for (sd_bus_message* m : m_held) {
                sd_bus_reply_method_return(m, "v", "b", static_cast<int>(m_onBattery.load()));
                sd_bus_message_unref(m);
            }
            m_held.clear();
        });
    }
    void hold(bool yes) { m_holdAll = yes; }
    // Gives up UPower's name, leaving the bus.
    bool leave() {
        const bool done = run([this](sd_bus* bus) { sd_bus_flush(bus); });
        m_left = true;
        m_thread.join();
        return done;
    }
    bool ok = false;

private:
    static int onMessage(sd_bus_message* m, void* self, sd_bus_error*) {
        auto* peer = static_cast<Peer*>(self);
        if (!sd_bus_message_is_method_call(m, "org.freedesktop.DBus.Properties", "Get")) return 0;
        const int n = peer->m_gets.fetch_add(1);
        const Get how = peer->m_holdAll                  ? Get::Hold
                        : peer->m_first == Get::FailAll ? Get::Fail
                        : n == 0                        ? peer->m_first
                                                        : Get::Answer;
        if (how == Get::Hold) {
            peer->m_held.push_back(sd_bus_message_ref(m));
            return 1;
        }
        if (how == Get::Fail) {
            sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.Failed", "the stand-in fails this read");
            return 1;
        }
        sd_bus_reply_method_return(m, "v", "b", static_cast<int>(peer->m_onBattery.load()));
        return 1;
    }

    std::atomic<bool> m_onBattery;
    std::atomic<bool> m_holdAll{false};
    std::atomic<bool> m_left{false};
    Get m_first;
    std::atomic<int> m_gets{0};
    std::vector<sd_bus_message*> m_held;  // the peer's thread only
    sd_bus* m_bus = nullptr;
    std::mutex m_mutex;
    std::vector<std::function<void()>> m_work;
    std::jthread m_thread;
};

// The setting is read from a config file, as the daemon's is: without one the manager keeps no settings, and holds
// nothing at start.
fs::path g_configFile;

WallpaperManager::Config fast() {
    WallpaperManager::Config c = config();
    c.configFile = g_configFile;
    c.awaitReports = false;
    return c;
}

wallpaperx::OnBatteryStatus status(Desk& d) { return d.manager.snapshot().onBattery; }
bool paused(Desk& d) { return status(d).onBattery; }
bool awaitPaused(Desk& d, bool want, Millis limit = 10s) { return waitFor(limit, [&] { return paused(d) == want; }); }
void battery(Desk& d, const char* action) {
    if (d.manager.setOnBattery(action)) d.worker.wake();
}
double since(Clock::time_point from) { return std::chrono::duration<double>(Clock::now() - from).count(); }

// GOAL (P4.437): with Pause, on battery every screen pauses, videos and scenes alike, and goes on by itself on mains
//       power; with Keep running battery changes nothing; a switch between the two on battery acts at once.
// WHY-THIS-SHAPE: a video and a scene side by side, since the two are paused by different code. "At once" is a
//       picture within 3 s of the switch, far below the 30 s a watcher waits before it is made again.
// CONTROL: control_batch.sh 2026-12-14, NVIDIA, --phase pauses, each held red and restored green; in
//       backend/daemon/wallpaper_manager.cpp: yieldToBatteryLocked() giving Nothing for Pause -> "FAIL: on battery
//       the video and the scene are both paused"; settleBatteryLocked() keeping Present on mains -> "FAIL: back on
//       mains power both go on"; Keep running yielding Pause and keeping the condition -> "FAIL: with Keep running
//       on battery"; keepWatcherLocked() not remaking an ended watcher for 30 s -> "FAIL: a switch back to Pause".
void pauses(const Wallpapers& w, const fs::path& dir) {
    const char* kGoals = "P4.437";
    SystemBus bus(dir, WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    Peer upower(bus.address(), true, false);
    if (!upower.ok) return;
    Desk d(fast());
    d.screen(0, "DP-1", kSizes[0]);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    d.wallpaper(1, "scene", w.moving());
    if (!drawn(d, {0, 1}, kGoals)) return;
    if (!waitFor(10s, [&] { return status(d).reported && !paused(d); })) return check(false, "UPower's mains power is followed");
    if (!d.moves(0) || !d.moves(1)) return check(false, "both screens move on mains power");
    if (!upower.signal(kPath, "org.freedesktop.UPower", true) || !awaitPaused(d, true)) return check(false, "UPower's battery is followed");
    check(d.still(0) && d.still(1), "on battery the video and the scene are both paused");
    if (!upower.signal(kPath, "org.freedesktop.UPower", false)) return;
    check(awaitPaused(d, false) && d.moves(0) && d.moves(1), "back on mains power both go on by themselves");
    if (!upower.signal(kPath, "org.freedesktop.UPower", true) || !awaitPaused(d, true) || !d.still(0)) return check(false, "paused on battery again");
    battery(d, "keep_running");
    check(d.moves(0, 5, 3s) && d.moves(1, 5, 3s), "with Keep running on battery both move at once");
    battery(d, "pause");
    check(awaitPaused(d, true, 3s) && d.still(0) && d.still(1), "a switch back to Pause on battery pauses at once");
}

// GOAL (P4.438): only OnBattery on UPower's own object, from UPower's present owner, counts.
// WHY-THIS-SHAPE: a signal that changes nothing shows nothing by itself, so each is followed by an invalidation from
//       UPower, which the watch answers with a Get the stand-in holds: the bus passes a connection's messages on in
//       order, so by that Get the signal before it was read. Both bad signals carry OnBattery true, so only where
//       they come from tells them apart. A real signal last shows the watch was listening at all.
// CONTROL: control_batch.sh 2026-12-14, NVIDIA, --phase onlyManager, each held red and restored green;
//       backend/daemon/battery_watch.cpp kChangeRule without its path and arg0 ->
//       "FAIL: a headset's battery"; the change signal's handler without its sender test -> "FAIL: a change
//       signal from another".
void onlyManager(const fs::path& dir) {
    SystemBus bus(dir, WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    Peer upower(bus.address(), true, false);
    Peer other(bus.address(), false, false);
    if (!upower.ok || !other.ok) return;
    Desk d(fast());
    if (!d.settle() || !waitFor(10s, [&] { return status(d).reported && !paused(d); })) return check(false, "UPower's mains power is followed");
    const auto readAfter = [&](const char* what) {
        const int before = upower.gets();
        upower.hold(true);
        if (!upower.signal(kPath, "org.freedesktop.UPower", std::nullopt)) return false;
        if (!waitFor(10s, [&] { return upower.gets() > before; })) {
            check(false, (std::string("an invalidation is answered with a read, after ") + what).c_str());
            return false;
        }
        const bool settled = d.settle();
        upower.hold(false);
        const bool same = settled && !paused(d);
        return upower.release() && same;
    };
    upower.signal("/org/freedesktop/UPower/devices/headset_dev_00_11", "org.freedesktop.UPower.Device", true, true);
    check(readAfter("the headset"), "a headset's battery running down pauses nothing");
    other.signal(kPath, "org.freedesktop.UPower", true);
    check(readAfter("the impostor"), "a change signal from another than UPower's owner is ignored");
    check(upower.signal(kPath, "org.freedesktop.UPower", true) && awaitPaused(d, true),
          "UPower's own change signal is followed (the two above were heard)");
}

// GOAL (P4.439): before any answer, no UPower means mains power, and promptly; what UPower last said stands through
//       its leaving and a new owner; a lost system bus means mains power.
// WHY-THIS-SHAPE: the new owner holds its read, so the check looks after the departure and the arrival were both
//       followed (the bus tells them before the read) and before the new owner has said anything. "Promptly" is
//       within 2 s, under the 3 s limit that would end the look anyway.
// CONTROL: control_batch.sh 2026-12-14, NVIDIA, --phase owner, each held red and restored green;
//       backend/daemon/battery_watch.cpp follow() without endLook() for no owner ->
//       "FAIL: no UPower at start"; follow() setting NoAnswer for no owner -> "FAIL: UPower's last answer stands";
//       run() without set(NoAnswer) for a lost bus -> "FAIL: a lost system bus".
void owner(const fs::path& dir) {
    SystemBus bus(dir, WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    {
        Desk d(fast());
        check(d.settle() && awaitPaused(d, false, 2s) && !status(d).reported, "no UPower at start is mains power, within 2 s");
    }
    auto first = std::make_unique<Peer>(bus.address(), true, true);
    if (!first->ok) return;
    Desk d(fast());
    if (!d.settle() || !waitFor(10s, [&] { return status(d).reported && paused(d); })) return check(false, "UPower's battery is followed");
    if (!first->leave()) return;
    first.reset();
    Peer second(bus.address(), true, true, Peer::Get::Hold);
    if (!second.ok) return;
    if (!waitFor(10s, [&] { return second.gets() > 0; })) return check(false, "UPower's new owner is asked");
    check(d.settle() && paused(d) && status(d).reported, "UPower's last answer stands through its leaving and a new owner");
    second.release();
    bus.stop();
    check(waitFor(10s, [&] { return !paused(d) && !status(d).reported; }), "a lost system bus is mains power");
}

// GOAL (P4.439): a first read that gets no answer, or fails, is asked again.
// WHY-THIS-SHAPE: counted at the stand-in, the only place a second read can be seen. The unanswered read waits the
//       bus's own 25 s call timeout, which the watch does not shorten, so this phase is long.
// CONTROL: control_batch.sh 2026-12-14, NVIDIA, --phase slowRead, held red and restored green;
//       backend/daemon/battery_watch.cpp ask() not looking the owner up again after an unanswered read -> "FAIL: a
//       first read that got no answer is asked again".
void slowRead(const fs::path& dir) {
    SystemBus bus(dir, WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    Peer upower(bus.address(), true, true, Peer::Get::Hold);
    if (!upower.ok) return;
    Desk d(fast());
    if (!d.settle()) return;
    check(waitFor(40s, [&] { return upower.gets() >= 2; }), "a first read that got no answer is asked again");
    check(waitFor(5s, [&] { return paused(d) && status(d).reported; }), "the second read's battery is followed");
}

// GOAL (P4.439): a first read that fails is asked again, once: the retry's own error is not asked again.
// WHY-THIS-SHAPE: counted at the stand-in, which fails every read at once (failing only the first, the retry's
//       answer would hide a second retry). The look ends only when the last error is handled, so by then any third
//       read has reached the stand-in; waiting a while for "no third read" instead would pass on a slow loop.
// CONTROL: control_run.sh 2026-12-14, NVIDIA, --phase failedRead, each held red and restored green;
//       backend/daemon/battery_watch.cpp ask() with no retry after an error -> "FAIL: a first read that failed is
//       asked again"; ask() retrying an Again read too -> "FAIL: a retry that failed is not asked again".
void failedRead(const fs::path& dir) {
    SystemBus bus(dir, WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    Peer upower(bus.address(), true, true, Peer::Get::FailAll);
    if (!upower.ok) return;
    Desk d(fast());
    if (!d.settle()) return;
    if (!waitFor(30s, [&] { return upower.gets() >= 2; })) return check(false, "a first read that failed is asked again");
    check(awaitPaused(d, false) && d.settle() && upower.gets() == 2, "a retry that failed is not asked again");
}

// GOAL (P4.439): UPower is never started by the watch.
// WHY-THIS-SHAPE: the bus can start a stand-in for UPower's name, which counts its starts in a file. After the
//       look has ended the count must be 0; the test then starts it itself, which must count 1, so a stand-in that
//       could never be started cannot pass this.
// CONTROL: control_batch.sh 2026-12-14, NVIDIA, --phase noStart, held red and restored green;
//       backend/daemon/battery_watch.cpp serve() following UPower's well-known name rather than looking its owner up
//       -> "FAIL: UPower is never started".
void noStart(const fs::path& dir) {
    const fs::path starts = dir / "starts";
    ::setenv("WALLPAPERX_BATTERY_STARTS", starts.c_str(), 1);
    SystemBus bus(dir, WALLPAPERX_BATTERY_ACTIVATING_CONF);
    if (!bus.ok) return;
    const auto count = [&] {
        std::ifstream in(starts);
        int n = 0;
        for (std::string line; std::getline(in, line);) ++n;
        return n;
    };
    {
        Desk d(fast());
        if (!paused(d) || !d.settle()) return harnessFailure("the daemon is not held at start, so the end of its look cannot be seen");
        if (!waitFor(10s, [&] { return !paused(d); })) return check(false, "the look ends with no UPower");
        if (!d.settle()) return;
        check(count() == 0, "UPower is never started");
    }
    Peer test(bus.address(), false, false);
    if (!test.ok) return;
    test.run([](sd_bus* b) {
        sd_bus_call_method_async(b, nullptr, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                 "StartServiceByName", nullptr, nullptr, "su", "org.freedesktop.UPower", 0u);
        sd_bus_flush(b);
    });
    if (!waitFor(10s, [&] { return count() == 1; })) harnessFailure("the bus could not start the UPower stand-in at all");
}

// GOAL (P4.440): held at start until the first look ends, and no longer than about 3 s however slow the bus or the
//       read; a condition confirmed at start is not told as a change, one that turns out absent is.
// WHY-THIS-SHAPE: both slow cases hold forever unless the limit ends them, so released between 2.5 s and 4.5 s
//       shows both the hold and its cap; a stand-in whose read is answered at 0 s would only show the cap. What is
//       told is read from the daemon's standard output, where its changes are printed.
// CONTROL: control_batch.sh 2026-12-14, NVIDIA, --phase hold, each held red and restored green (released at 3.02 s
//       restored, 6.03 s and 8.00 s, the wait's own end, under the last two); backend/daemon/wallpaper_manager.cpp
//       settleBatteryLocked() without the
//       quiet Held -> Present -> "FAIL: a battery found at start"; without the Held -> Absent line -> "FAIL: mains
//       power found at start"; backend/daemon/battery_watch.cpp kFirstLookLimit 6 s -> "FAIL: a silent system
//       bus"; wait() never ending the look -> "FAIL: a read UPower never answers".
void hold(const fs::path& dir) {
    {
        SystemBus bus(dir / "a", WALLPAPERX_ISOLATED_SESSION_CONF);
        if (!bus.ok) return;
        Peer upower(bus.address(), true, true);
        if (!upower.ok) return;
        StreamCapture out(STDOUT_FILENO);
        {
            Desk d(fast());
            check(paused(d), "held at start before anything is read");
            check(d.settle() && waitFor(10s, [&] { return status(d).reported; }) && d.settle() && paused(d) &&
                      out.count("the computer runs on") == 0,
                  "a battery found at start is not told as a change");
        }
        upower.signal(kPath, "org.freedesktop.UPower", false);
        Desk d(fast());
        check(d.settle() && waitFor(10s, [&] { return status(d).reported && !paused(d); }) &&
                  out.count("the computer runs on mains power\n") == 1 && out.count("again") == 0,
              "mains power found at start is told once, and not as \"again\"");
    }
    {
        SilentBus silent;
        if (!silent.ok) return;
        const auto from = Clock::now();
        Desk d(fast());
        const bool released = paused(d) && d.settle() && awaitPaused(d, false, 8s);
        const double at = since(from);
        std::fprintf(stderr, "  silent bus: released after %.2f s\n", at);
        check(released && at >= 2.5 && at <= 4.5, "a silent system bus holds the wallpapers for about 3 s");
    }
    SystemBus bus(dir / "b", WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    Peer upower(bus.address(), true, true, Peer::Get::Hold);
    if (!upower.ok) return;
    const auto from = Clock::now();
    Desk d(fast());
    const bool released = paused(d) && d.settle() && awaitPaused(d, false, 8s);
    const double at = since(from);
    std::fprintf(stderr, "  unanswered read: released after %.2f s\n", at);
    check(released && at >= 2.5 && at <= 4.5 && upower.gets() == 1, "a read UPower never answers holds them for about 3 s");
}

// GOAL (P4.441): nothing waits on a system bus that takes the connection and never answers: drawing, a change of
//       the setting and the end.
// WHY-THIS-SHAPE: the bus never answers, so anything that waits on it waits past every limit here; each limit is
//       far above the work's own time and far below the 25 to 90 s sd-bus would wait. The end is timed on a thread of its
//       own, so a hung end is reported rather than hanging the test.
// CONTROL: control_batch.sh 2026-12-14, NVIDIA, --phase noWait, each held red and restored green;
//       backend/daemon/battery_watch.cpp the constructor also making sdbus-c++'s blocking system bus connection ->
//       "FAIL: drawing is not held up" and, run again, "FAIL: a change of the setting is not held up" (62 s for
//       the switches); wait() not polling the stop signal -> "FAIL: the end is not held up".
void noWait(const fs::path&) {
    // The graphics driver reaches the system bus for itself on the render thread and hangs on a silent one, so the
    // silent bus is only put in place once the video draws, and the watch made after it.
    auto d = std::make_unique<Desk>(fast());
    battery(*d, "keep_running");
    d->screen(0, "DP-1", kSizes[0]);
    d->wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    if (!drawn(*d, {0}, "P4.441") || !d->moves(0)) return;
    SilentBus silent;
    if (!silent.ok) return;
    const auto switched = Clock::now();
    battery(*d, "pause");
    const bool round1 = d->settle();
    check(d->moves(0, 5, 2s), "drawing is not held up by the system bus");
    battery(*d, "keep_running");
    const bool round2 = d->settle();
    battery(*d, "pause");
    const bool round3 = d->settle();
    std::fprintf(stderr, "  three switches and rounds took %.2f s\n", since(switched));
    check(round1 && round2 && round3 && Clock::now() - switched < 3s, "a change of the setting is not held up by the system bus");
    // COVERAGE-ASSERT: a watch reached the silent bus, so the limits above were met against it.
    if (silent.connections() < 1) harnessFailure("no watch connected to the silent bus, so nothing above waited on it");
    std::packaged_task<void()> end([&] { d.reset(); });
    std::future<void> ended = end.get_future();
    std::jthread ender(std::move(end));
    check(ended.wait_for(2s) == std::future_status::ready, "the end is not held up by the system bus");
}

// GOAL (P4.442): the choice is absent from the file until made, and until then Pause is in force; a choice, the
//       default included, is in the file and in force after a restart; a value this build does not know is kept as
//       read, through another setting's save, and Pause is in force with it.
// WHY-THIS-SHAPE: as other_app_audio_test's saved, but Pause is the default, so "in force" is read as paused once
//       a UPower stand-in that says battery has been read: the status flag alone is false for Keep running whatever
//       is saved. The file is read after each manager has ended, so a save still being written is not missed.
// CONTROL: control_batch.sh 2026-12-14 (T51b), NVIDIA, --phase saved, each alone, held red and restored green;
//       backend/daemon/wallpaper_manager.cpp: the constructor taking Pause into the setting when the file has none
//       -> "FAIL: with no choice made Pause is in force"; it dropping the saved choice -> "FAIL: a choice survives a
//       restart"; setOnBattery() keeping the default as none -> "FAIL: a choice of the default is in the file
//       too"; onBatteryLocked() applying an unknown value as Keep running -> "FAIL: a choice this build does not
//       know is named as none"; the save leaving out an unknown value -> "FAIL: a choice this build does not know
//       is kept". The saved choice dropped and the unknown value left out run again 2026-12-16 (T56a).
void saved(const fs::path& dir) {
    constexpr const char* kKey = "on_battery";
    SystemBus bus(dir / "a", WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    Peer upower(bus.address(), true, true);
    if (!upower.ok) return;
    WallpaperManager::Config c = fast();
    c.configFile = dir / "saved.json";
    const auto onDisk = [&] {
        std::ifstream in(c.configFile);
        return nlohmann::json::parse(in, nullptr, false);
    };
    const auto pausedOnBattery = [](Desk& d) { return d.settle() && waitFor(10s, [&] { return status(d).reported; }) && paused(d); };
    bool unchosen = false;
    {
        Desk d(c);
        d.manager.setSound(false);
        unchosen = status(d).action == wallpaperx::BatteryAction::Pause && pausedOnBattery(d);
    }
    check(unchosen && onDisk().is_object() && onDisk().contains("sound") && !onDisk().contains(kKey),
          ("with no choice made Pause is in force (" + std::to_string(unchosen) + ") and the file holds none: " + onDisk().dump()).c_str());
    {
        Desk d(c);
        battery(d, "keep_running");
    }
    {
        Desk d(c);
        check(status(d).action == wallpaperx::BatteryAction::KeepRunning && d.settle() && !paused(d) && !status(d).reported,
              "a choice survives a restart");
        battery(d, "pause");
    }
    check(onDisk().value(kKey, "") == "pause", "a choice of the default is in the file too");
    const nlohmann::json newer = {{"dim", 0.5}};
    nlohmann::json edited = onDisk();
    if (!edited.is_object()) return harnessFailure("the config file could not be read back");
    edited[kKey] = newer;
    std::ofstream(c.configFile) << edited.dump();
    {
        Desk d(c);
        check(!status(d).action && pausedOnBattery(d), "a choice this build does not know is named as none and applies as Pause");
        d.manager.setSound(true);
    }
    check(!onDisk().contains("sound") && onDisk().value(kKey, nlohmann::json()) == newer,
          "a choice this build does not know is kept as it was read");
}

// GOAL (P4.442): GetStatus's on_battery tells the choice, whether UPower's answer stands and whether the pause is
//       in force, as the daemon acts: on battery, on mains, with Keep running, and with a choice it does not know.
// WHY-THIS-SHAPE: the real daemon, as the reply is made in dbus_service.cpp from the manager's state. Each state is
//       waited for as the whole object, so a field that is wrong stays wrong until the wait fails and is printed.
// CONTROL: control_batch.sh 2026-12-14 (T51b), NVIDIA, --phase statusOverBus, each alone, held red and restored
//       green; backend/daemon/dbus_service.cpp getStatus(): on_battery always false -> "FAIL: GetStatus tells pause,
//       answered and in force on battery"; on_battery told from `reported` -> "FAIL: GetStatus tells pause, answered
//       and not in force on mains"; a known choice always named pause -> "FAIL: GetStatus tells keep_running";
//       an unknown one named as the default -> "FAIL: GetStatus tells a choice this build does not know as none".
void statusOverBus(const fs::path& dir) {
    SystemBus bus(dir / "b", WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    Peer upower(bus.address(), true, true);
    if (!upower.ok) return;
    NameWatcher names;
    const fs::path home = dir / "status";
    std::error_code ec;
    fs::create_directories(home / "wallpaperx", ec);
    const auto start = [&](const nlohmann::json& saved) {
        nlohmann::json file = {{"version", 1}, {"monitors", nlohmann::json::array()}};
        if (!saved.is_null()) file["on_battery"] = saved;
        std::ofstream(home / "wallpaperx" / "config.json") << file.dump();
        return std::make_unique<scene_rig::Rig>(names, std::vector<std::string>{"XDG_CONFIG_HOME=" + home.string()}, false);
    };
    nlohmann::json last;
    const auto tells = [&](scene_rig::Rig& rig, const nlohmann::json& want) {
        return waitFor(10s, [&] {
            last = getStatus(rig.proxy()).json().value("on_battery", nlohmann::json());
            return last == want;
        });
    };
    const auto told = [&](const std::string& what, bool ok) { check(ok, (what + " (it told " + last.dump() + ")").c_str()); };
    {
        auto rig = start(nullptr);
        if (!rig->up()) return;
        told("GetStatus tells pause, answered and in force on battery",
             tells(*rig, {{"action", "pause"}, {"reported", true}, {"on_battery", true}}));
        if (!upower.signal(kPath, "org.freedesktop.UPower", false)) return;
        told("GetStatus tells pause, answered and not in force on mains",
             tells(*rig, {{"action", "pause"}, {"reported", true}, {"on_battery", false}}));
        if (!upower.signal(kPath, "org.freedesktop.UPower", true)) return;
        try {
            rig->proxy().callMethod("SetOnBattery").onInterface(wallpaperx::DbusService::kInterface).withArguments(std::string("keep_running"));
        } catch (const sdbus::Error& e) {
            return harnessFailure(std::string("SetOnBattery keep_running was refused: ") + e.what());
        }
        told("GetStatus tells keep_running, not asked and not in force on battery",
             tells(*rig, {{"action", "keep_running"}, {"reported", false}, {"on_battery", false}}));
        rig->stop();
    }
    auto rig = start({{"dim", 0.5}});
    if (!rig->up()) return;
    told("GetStatus tells a choice this build does not know as none, answered and in force on battery",
         tells(*rig, {{"action", nullptr}, {"reported", true}, {"on_battery", true}}));
    rig->stop();
}

}  // namespace

// The finished copies folders in `pictures`.
std::size_t preparedIn(const fs::path& pictures) {
    std::error_code ec;
    std::size_t n = 0;
    for (const auto& entry : fs::directory_iterator(pictures, ec)) {
        const std::string name = entry.path().filename().string();
        n += entry.is_directory() && name.size() == 40 ? 1 : 0;
    }
    return n;
}
std::size_t entriesIn(const fs::path& folder) {
    std::error_code ec;
    return static_cast<std::size_t>(std::distance(fs::directory_iterator(folder, ec), fs::directory_iterator()));
}

// GOAL (P4.445): no scene is got ready in the background while the wallpapers are stopped for a fullscreen application
//       or paused on battery, and the work goes on after. scene_preparer_test shows a held preparer does nothing; this
//       is that the manager holds it.
// WHY-THIS-SHAPE: a preparer of the test, over a folder of its own and not held, gets the same item ready meanwhile: its
//       end is the later event. A wait of a guessed length could pass before a wrongly working preparer was done.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, battery --phase preparing, each alone held red and restored
//       green; in backend/daemon/wallpaper_manager.cpp preparationHeldLocked(): without the stop -> "FAIL: no scene
//       is got ready while the wallpapers are stopped"; without the battery -> "FAIL: no scene is got ready while
//       paused on battery"; holding for good after a stop -> "FAIL: the scene is got ready once they are not"; after
//       battery power -> "FAIL: the scene is got ready back on mains power".
void preparing(const Wallpapers& w, const fs::path& dir) {
    SystemBus bus(dir, WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    Peer upower(bus.address(), true, false);
    if (!upower.ok) return;
    if (!we_item::addClockItem(w.library, "102")) return harnessFailure("a third item could not be written");
    const std::vector<std::string> items = {w.extra(), w.moving(), w.library.item("102").string()};
    WallpaperManager::Config c = fast();
    const fs::path pictures = c.pictureCacheDir = dir / "pictures";
    Desk d(c);
    if (!d.settle() || !waitFor(10s, [&] { return status(d).reported && !paused(d); })) return check(false, "UPower's mains power is followed");
    d.choose("stop");
    d.screen(0, "DP-1", kSizes[0]);
    d.manager.startPreparing();
    d.manager.prepareScenes({items[0]}, false);
    if (!waitFor(30s, [&] { return preparedIn(pictures) == 1; })) return check(false, "a listed scene is got ready in the background");

    // `next`, listed while held, is left alone until `release`.
    const auto held = [&](std::size_t next, const char* leftAlone, const char* after, const std::function<void()>& release) {
        if (!d.settle()) return;
        const std::size_t entries = entriesIn(pictures);
        d.manager.prepareScenes({items.begin(), items.begin() + std::ptrdiff_t(next) + 1}, false);
        const fs::path other = dir / ("other" + std::to_string(next));
        {
            wallpaperx::ScenePreparer free(wallpaperx::ScenePreparer::Config{other, {}, {}, {}});
            free.setLibrary({items[next]}, false);
            free.start();
            free.hold(false);
            if (!waitFor(30s, [&] { return preparedIn(other) == 1; })) return harnessFailure("a preparer that is not held did not get a scene ready");
        }
        check(entriesIn(pictures) == entries && preparedIn(pictures) == next, leftAlone);
        release();
        check(waitFor(30s, [&] { return preparedIn(pictures) == next + 1; }), after);
    };
    d.fullscreen("DP-1", true);
    if (!d.awaitStopped(true)) return check(false, "a fullscreen application stops the wallpapers");
    held(1, "no scene is got ready while the wallpapers are stopped", "the scene is got ready once they are not", [&] { d.fullscreen("DP-1", false); });
    if (!d.awaitStopped(false) || !upower.signal(kPath, "org.freedesktop.UPower", true) || !awaitPaused(d, true)) {
        return check(false, "UPower's battery is followed");
    }
    held(2, "no scene is got ready while paused on battery", "the scene is got ready back on mains power",
         [&] { upower.signal(kPath, "org.freedesktop.UPower", false); });
}

// GOAL (P4.450): a scene is not built again for its pictures while paused on battery, and is once back on mains power.
// WHY-THIS-SHAPE: battery and not a fullscreen application, whose stop gives the scene back, so that it is built anew after.
//       The half second is for a wrong build, of some 10 ms, to show: the render thread runs tasks while it builds, so none
//       can tell that it is over. A right daemon cannot fail it.
// CONTROL: control_batch.sh, T52b, NVIDIA, each restored green, battery --phase copiesHeld, in
//       backend/daemon/wallpaper_manager_scenes.cpp: what is owed taken as looked at while held (b_held) -> "FAIL: what
//       was owed on battery ..."; the hold not asked about (b_early) -> "FAIL: a scene is not built again ...".
void copiesHeld(const Wallpapers& w, const fs::path& dir) {
    SystemBus bus(dir, WALLPAPERX_ISOLATED_SESSION_CONF);
    if (!bus.ok) return;
    Peer upower(bus.address(), true, false);
    if (!upower.ok) return;
    WallpaperManager::Config c = fast();
    c.pictureCacheDir = dir / "pictures";
    Desk d(c);
    if (!d.settle() || !waitFor(10s, [&] { return status(d).reported && !paused(d); })) return check(false, "UPower's mains power is followed");
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "scene", w.extra());
    if (!drawn(d, {0}, "P4.450")) return;
    // The scene's one picture is 1 x 1; only a copy of it is BC7.
    const auto copies = [] { return imagesOf({1, 1}, VK_FORMAT_BC7_UNORM_BLOCK); };
    d.manager.startPreparing();
    if (!waitFor(30s, [&] { return copies() == 1; })) return check(false, "a scene shown takes its copies");
    if (!upower.signal(kPath, "org.freedesktop.UPower", true) || !awaitPaused(d, true)) return check(false, "UPower's battery is followed");
    d.manager.setPictureCompression("off");
    d.worker.wake();
    if (!d.settle()) return;
    check(!waitFor(500ms, [&] { return copies() == 0; }) && d.manager.snapshot().monitors.at(0).hasFrame, "a scene is not built again for its pictures while paused on battery");
    upower.signal(kPath, "org.freedesktop.UPower", false);
    check(waitFor(20s, [&] { return copies() == 0; }) && d.moves(0), "what was owed on battery is done back on mains power");
}

int main() {
    g_testName = "battery_test";
    if (!listingPhasesOnly()) {
        if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    }
    ScratchDir scratch("battery");
    const ScratchStateHome stateHome;
    const Wallpapers w(scratch.path());
    const fs::path dir = scratch.path() / "bus";
    std::error_code ec;
    g_configFile = scratch.path() / "config" / "config.json";
    fs::create_directories(g_configFile.parent_path(), ec);
    fs::create_directories(dir / "a", ec);
    fs::create_directories(dir / "b", ec);
    if (!scratch.ok() || !stateHome.ok() || !w.ok || ec) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else if (!fs::exists(asset("wallpaper_tone.mp4"))) {
        notVerified("P4.437 to P4.441", "the video fixtures were not generated");
    } else {
        if (phaseSelected("pauses")) guardedPhase("pauses", [&] { pauses(w, dir); });
        if (phaseSelected("onlyManager")) guardedPhase("onlyManager", [&] { onlyManager(dir); });
        if (phaseSelected("owner")) guardedPhase("owner", [&] { owner(dir); });
        if (phaseSelected("slowRead")) guardedPhase("slowRead", [&] { slowRead(dir); });
        if (phaseSelected("failedRead")) guardedPhase("failedRead", [&] { failedRead(dir); });
        if (phaseSelected("noStart")) guardedPhase("noStart", [&] { noStart(dir); });
        if (phaseSelected("hold")) guardedPhase("hold", [&] { hold(dir); });
        if (phaseSelected("noWait")) guardedPhase("noWait", [&] { noWait(dir); });
        if (phaseSelected("preparing")) guardedPhase("preparing", [&] { preparing(w, dir); });
        if (phaseSelected("copiesHeld")) guardedPhase("copiesHeld", [&] { copiesHeld(w, dir); });
        if (phaseSelected("saved")) guardedPhase("saved", [&] { saved(dir); });
        if (phaseSelected("statusOverBus")) guardedPhase("statusOverBus", [&] { statusOverBus(dir); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in battery_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
