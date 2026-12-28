// SPDX-License-Identifier: GPL-3.0-or-later

// wpxctl, the command-line tool, run as its own process against the real daemon on the private bus,
// and against a stand-in for Plasma's desktop shell that owns org.kde.plasmashell there and records
// the script it is sent. Each command is graded on its exit status and on what the daemon then
// reports, never on wpxctl's word alone.

#include "support/test_image.h"
#include "tests/client/daemon_client.h"
#include "tests/client/scratch_dir.h"
#include "tests/name_watcher.h"
#include "tests/private_test_bus.h"
#include "tests/spawned_daemon.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include <sdbus-c++/sdbus-c++.h>

#include "other_app_setting.h"
#include "scene_quality_setting.h"

#include <nlohmann/json.hpp>
#include <vulkan/vulkan.h>

#include <atomic>
#include <format>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {

namespace fs = std::filesystem;
using nlohmann::json;
using wallpaperx::testing::check;
using wallpaperx::testing::guardedPhase;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::NameWatcher;
using wallpaperx::testing::notVerified;
using wallpaperx::testing::phaseSelected;
using wallpaperx::testing::ScratchDir;
using wallpaperx::testing::SpawnedDaemon;
using wallpaperx::testing::StatusReply;

constexpr auto kRunTimeout = std::chrono::seconds(60);

struct Run {
    // -1: it did not exit by itself in time, or could not be started.
    int status = -1;
    std::string out;
    std::string err;
};

std::string drain(int fd) {
    std::string text;
    ::lseek(fd, 0, SEEK_SET);
    char buf[4096];
    for (ssize_t n; (n = ::read(fd, buf, sizeof buf)) > 0;) text.append(buf, static_cast<size_t>(n));
    ::close(fd);
    return text;
}

// wpxctl with `args`, in this process's environment and so on its private bus. Reports nothing, so
// it could run on a thread of its own; `fault` says what went wrong in the harness, if anything.
Run spawnWpxctl(const std::vector<std::string>& args, std::string& fault) {
    Run run;
    const int outFd = ::memfd_create("wpxctl-out", MFD_CLOEXEC);
    const int errFd = ::memfd_create("wpxctl-err", MFD_CLOEXEC);
    if (outFd < 0 || errFd < 0) {
        fault = "memfd_create failed for wpxctl's output";
        if (outFd >= 0) ::close(outFd);
        if (errFd >= 0) ::close(errFd);
        return run;
    }
    std::vector<std::string> storage{WALLPAPERX_WPXCTL_BINARY};
    storage.insert(storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (std::string& arg : storage) argv.push_back(arg.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, outFd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, errFd, STDERR_FILENO);
    pid_t pid = -1;
    const int spawned = ::posix_spawn(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (spawned != 0) {
        fault = std::string("wpxctl could not be started: ") + std::strerror(spawned);
        ::close(outFd);
        ::close(errFd);
        return run;
    }
    const auto deadline = std::chrono::steady_clock::now() + kRunTimeout;
    int status = 0;
    pid_t reaped = 0;
    const auto reapNow = [&] {
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    };
    for (;;) {
        reaped = ::waitpid(pid, &status, WNOHANG);
        if (reaped < 0 && errno == EINTR) continue;
        if (reaped != 0 || std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (reaped < 0) {
        const int error = errno;
        // ECHILD: nothing of ours is left under that pid, which may already name another process.
        if (error != ECHILD) {
            ::kill(pid, SIGKILL);
            reapNow();
        }
        fault = std::string("waitpid on wpxctl failed: ") + std::strerror(error);
        run.out = drain(outFd);
        run.err = drain(errFd);
        return run;
    }
    if (reaped == 0) {
        ::kill(pid, SIGKILL);
        reapNow();
        run.out = drain(outFd);
        run.err = drain(errFd);
        run.err += "\n(killed: it had not exited within 60 s)";
        return run;
    }
    if (reaped == pid && WIFEXITED(status)) run.status = WEXITSTATUS(status);
    run.out = drain(outFd);
    run.err = drain(errFd);
    return run;
}

Run wpxctl(const std::vector<std::string>& args) {
    std::string fault;
    Run run = spawnWpxctl(args, fault);
    if (!fault.empty()) harnessFailure(fault);
    return run;
}

std::string joined(const std::vector<std::string>& args) {
    std::string text = "wpxctl";
    for (const std::string& arg : args) text += " " + arg;
    return text;
}

// Runs wpxctl and grades its exit status, printing what it said when the status is not `want`.
Run expectExit(const std::vector<std::string>& args, int want) {
    Run run = wpxctl(args);
    const std::string what = joined(args) + " exits " + std::to_string(want) + " (got " + std::to_string(run.status) + ")";
    check(run.status == want, what.c_str());
    if (run.status != want) std::fprintf(stderr, "  stdout: %s\n  stderr: %s\n", run.out.c_str(), run.err.c_str());
    return run;
}

void expectText(const Run& run, bool inOut, const std::string& needle, const std::string& what) {
    const std::string& text = inOut ? run.out : run.err;
    const bool found = text.find(needle) != std::string::npos;
    check(found, what.c_str());
    if (!found) std::fprintf(stderr, "  looked for \"%s\" in: %s\n", needle.c_str(), text.c_str());
}

// ---- the daemon --------------------------------------------------------------------------------------

struct Session {
    NameWatcher& names;
    std::unique_ptr<SpawnedDaemon> daemon;
    std::unique_ptr<sdbus::IProxy> proxy;

    // The daemon, started on first use with two named screens: DP-3 as monitor 0, HDMI-A-1 as 1.
    // Null, with a not-verified line, when it does not start.
    sdbus::IProxy* client() {
        if (proxy) return proxy.get();
        if (daemon) return nullptr;
        daemon = std::make_unique<SpawnedDaemon>(std::vector<std::string>{"WALLPAPERX_VALIDATION=0"},
                                                 SpawnedDaemon::Stdout::Captured, std::string(), 0,
                                                 std::vector<std::string>{"--config-port", "0"});
        if (!names.waitFor(true)) {
            harnessFailure("the daemon did not take its bus name");
            return nullptr;
        }
        // Kept only once both screens are named: a daemon without them would fail every later phase
        // for this one fault, which is the harness's.
        try {
            auto named = sdbus::createProxy(sdbus::ServiceName{wallpaperx::kDaemonBusName},
                                            sdbus::ObjectPath{wallpaperx::kDaemonObjectPath});
            // GOAL: S17.26 -- a name answered SavePending (bound, its save late on a loaded disk) is sent
            //       again by the harness, not reported as a harness fault; any other error still is.
            // CONTROL: backend/daemon/wallpaper_manager.cpp setMonitorOutput(), 2026-11-10: a SavePending
            //       thrown after the bind, before requirePersisted() -> wpxctl.settings green, printing
            //       "naming DP-3: its save was not on disk in time, naming it again" (the retry, which the
            //       daemon then answers as unchanged); one thrown at the top of every call (control_batch)
            //       -> red, "FAIL (harness): the daemon's screens could not be named:
            //       [io.wallpaperx.Daemon.Error.SavePending] control: not on disk yet".
            wallpaperx::testing::setMonitorOutput(*named, 0, "DP-3");
            wallpaperx::testing::setMonitorOutput(*named, 1, "HDMI-A-1");
            proxy = std::move(named);
        } catch (const std::exception& e) {
            harnessFailure(std::string("the daemon's screens could not be named: ") + e.what());
            return nullptr;
        }
        return proxy.get();
    }

    // Whether this host can draw: false only when a still, set straight through the test's own client on
    // a monitor no phase grades, drew nothing and this process's own Vulkan instance lists no device. A
    // refused set, or no picture on a host with a device, is a failure, and the drawing checks still run.
    // Asked once.
    // GOAL: S17.20, S17.22 -- a refused probe set, or no picture on a host with a Vulkan device, fails
    //       the run instead of turning it into exit 77 -- including a daemon whose own GPU start failed.
    // WHY-THIS-SHAPE: the daemon's GetStatus reports only gpu.initialized, false both on a host with no
    //       device and after a GPU start that threw, so the daemon cannot be asked which it was; the
    //       host is asked instead, as cross_process_import_test asks it.
    // CONTROL: 2026-11-10: the probe's type made "nonsense" by hand (harness input; reverted) -> red,
    //       wpxctl.setFile Failed, "FAIL: the daemon takes a still set on monitor 9";
    //       backend/daemon/dbus_service.cpp emitFrameReady() returning at once for monitor 9
    //       (control_batch) -> red, "FAIL: a daemon with a GPU draws ..." (that message since renamed);
    //       backend/daemon/wallpaper_manager.cpp throwing before `new Device(...)` (control_batch,
    //       2026-11-10; NVIDIA) -> red, "FAIL: a host with a Vulkan device draws and announces a still
    //       set on monitor 9", where it had printed NOT VERIFIED before.
    bool draws(const std::string& png) {
        if (drawsHere) return *drawsHere;
        if (client() == nullptr) return false;
        wallpaperx::testing::FrameReadyLog log;
        const auto listener = wallpaperx::testing::subscribeFrameReady(log);
        if (!wallpaperx::testing::trySetWallpaper(*listener, "static", png, kProbeMonitor)) {
            check(false, std::format("the daemon takes a still set on monitor {}", kProbeMonitor).c_str());
            return *(drawsHere = true);
        }
        if (log.waitAtLeast(kProbeMonitor, 1)) return *(drawsHere = true);
        const uint32_t devices = hostVulkanDevices();
        check(devices == 0,
              std::format("a host with a Vulkan device draws and announces a still set on monitor {}", kProbeMonitor).c_str());
        if (devices > 0) std::fprintf(stderr, "  %u device(s); the daemon's gpu: %s\n", devices, status().value("gpu", json::object()).dump().c_str());
        return *(drawsHere = devices > 0);
    }

    // The devices this process's own Vulkan loader lists; 0 when it cannot make an instance at all.
    static uint32_t hostVulkanDevices() {
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        info.pApplicationInfo = &app;
        VkInstance instance = VK_NULL_HANDLE;
        if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS) return 0;
        uint32_t count = 0;
        if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS) count = 0;
        vkDestroyInstance(instance, nullptr);
        return count;
    }

    static constexpr int32_t kProbeMonitor = 9;
    std::optional<bool> drawsHere;

    json status() {
        sdbus::IProxy* p = client();
        if (p == nullptr) return json::object();
        const StatusReply reply = wallpaperx::testing::getStatus(*p);
        if (!reply.ok()) harnessFailure("GetStatus failed: " + reply.error());
        return reply.json();
    }

    void stop() {
        proxy.reset();
        if (!daemon) return;
        daemon->shutdown(SIGTERM);
        if (!names.waitFor(false)) harnessFailure("the bus name is still owned after the daemon was stopped");
        daemon.reset();
    }
};

json wallpaperOf(const json& status, const char* monitor) {
    const auto wallpapers = status.find("wallpapers");
    if (wallpapers == status.end() || !wallpapers->contains(monitor)) return json::object();
    return (*wallpapers)[monitor];
}

json propertiesOf(const json& status, const char* monitor) {
    return wallpaperOf(status, monitor).value("properties", json::object());
}

void writeFile(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

// ---- phases ------------------------------------------------------------------------------------------

void usage() {
    Run help = expectExit({"--help"}, 0);
    expectText(help, true, "Commands:", "wpxctl --help lists the commands");
    for (const char* command : {"status", "monitors", "set", "props", "pause", "sound", "fps", "activate"}) {
        Run run = expectExit({command, "--help"}, 0);
        expectText(run, true, std::string("Usage: wpxctl ") + command, std::string("wpxctl ") + command + " --help");
    }
    expectExit({}, 2);
    expectExit({"bogus"}, 2);
    expectExit({"status", "extra"}, 2);
    expectExit({"set", "0"}, 2);
    expectExit({"set", "0", "/nonexistent/file.png"}, 2);
    expectExit({"pause", "0", "sometimes"}, 2);
    expectExit({"sound", "loud"}, 2);
    expectExit({"fps", "45"}, 2);
    // GOAL: S17.10 -- `fps off` with no screen is a usage error (exit 2) before any call: there is no
    //       "off" for the rate every screen shares.
    // WHY-THIS-SHAPE: run with no daemon on the bus, so a wpxctl that sent SetFrameRate(0) instead
    //       exits 3 and the 2 can only come from the local refusal.
    // CONTROL: backend/wpxctl/main.cpp runFps(), `if (off && parsed.positional.size() == 1)` made
    //       `if (false)` (control_batch, 2026-12-13) -> red, "FAIL: wpxctl fps off exits 2 (got 3)".
    Run fpsOff = expectExit({"fps", "off"}, 2);
    expectText(fpsOff, false, "name the screen", "wpxctl fps off says a screen must be named");
    // GOAL: S17.10 -- the removed --keep-higher is an unknown option: exit 2, named, and nothing sent.
    // WHY-THIS-SHAPE: no daemon on the bus, as above, so an option taken and the rate sent exits 3.
    // CONTROL: backend/wpxctl/main.cpp runFps() taking --keep-higher (control_batch, 2026-12-13, T44b) -> red, "FAIL:
    //       wpxctl fps 60 --keep-higher exits 2 (got 3)".
    Run keepHigher = expectExit({"fps", "60", "--keep-higher"}, 2);
    expectText(keepHigher, false, "--keep-higher", "the removed --keep-higher is refused by name");
    expectExit({"set", "0", "/nonexistent", "--frobnicate"}, 2);
}

void notRunning() {
    // GOAL: S17.2 -- with no daemon on the bus every command that needs it exits 3 and says the
    //       daemon is not running, rather than 1 (a refusal) or a crash.
    // CONTROL: backend/wpxctl/main.cpp daemonFailed(), the unreachable() branch made kRefused
    //       (control_batch, 2026-11-07) -> red, "FAIL: wpxctl status exits 3 (got 1)".
    for (const char* command : {"status", "monitors"}) {
        Run run = expectExit({command}, 3);
        expectText(run, false, "not running", std::string("wpxctl ") + command + " says the daemon is not running");
    }
    expectExit({"sound", "on"}, 3);
}

void statusAndMonitors(Session& session) {
    if (session.client() == nullptr) return notVerified("wpxctl status and monitors", "the daemon did not start");
    // GOAL: S17.7 -- `monitors` pairs each monitor number with the connector the daemon binds to it.
    // CONTROL: backend/wpxctl/main.cpp runMonitors(), the printed `monitor` made `monitor + 1`
    //       (control_batch, 2026-11-07) -> red, "FAIL: wpxctl monitors lists DP-3 as monitor 0".
    Run monitors = expectExit({"monitors"}, 0);
    expectText(monitors, true, "0\tDP-3", "wpxctl monitors lists DP-3 as monitor 0");
    expectText(monitors, true, "1\tHDMI-A-1", "wpxctl monitors lists HDMI-A-1 as monitor 1");

    Run raw = expectExit({"status", "--json"}, 0);
    const json parsed = json::parse(raw.out, nullptr, false);
    check(parsed.is_object() && parsed.value("outputs", json::object()).value("DP-3", -1) == 0,
          "wpxctl status --json prints the daemon's status document");

    Run text = expectExit({"status"}, 0);
    expectText(text, true, "DP-3 (monitor 0)", "wpxctl status names DP-3 and its monitor");
    expectText(text, true, "Every screen:", "wpxctl status prints the settings for every screen");
}

void setFile(Session& session, const fs::path& root) {
    if (session.client() == nullptr) return notVerified("wpxctl set with a file", "the daemon did not start");
    const std::string png = wallpaperx::testing::writeSolidPng((root / "blue.png").string(), 8, 8, {0, 0, 255, 255});
    const std::string other = wallpaperx::testing::writeSolidPng((root / "never.png").string(), 8, 8, {1, 2, 3, 255});

    // GOAL: S17.1, S17.7 -- `set DP-3 <png> --position fit` sends SetWallpaperWithProperties for
    //       monitor 0 (the connector resolved), type static from the file, the path, and exactly
    //       {position: fit}.
    // WHY-THIS-SHAPE: graded on the daemon's GetStatus, not wpxctl's "Set ..." line, and DP-3 is
    //       bound to 0 while 1 is also named, so an off-by-one monitor lands on a real other screen.
    // CONTROL: backend/wpxctl/main.cpp runSet(), the monitor sent made `monitor + 1` (control_batch,
    //       2026-11-07) -> red, "FAIL: wpxctl set DP-3 <png> sets a still image on monitor 0".
    const bool draws = session.draws(png);
    if (draws) {
        Run run = expectExit({"set", "DP-3", png, "--position", "fit", "--wait"}, 0);
        expectText(run, true, "Drawn on DP-3", "wpxctl set --wait reports the picture drawn");
    } else {
        notVerified("wpxctl set --wait returning once the picture is drawn",
                    "the daemon brought no GPU up on this host, so it draws nothing");
        expectExit({"set", "DP-3", png, "--position", "fit"}, 0);
    }
    json status = session.status();
    json entry = wallpaperOf(status, "0");
    check(entry.value("type", "") == "static" && entry.value("path_literal", "") == png,
          "wpxctl set DP-3 <png> sets a still image on monitor 0");
    check(propertiesOf(status, "0") == json{{"position", "fit"}}, "wpxctl set --position sends position=fit alone");
    if (draws) check(entry.value("has_frame", false), "after wpxctl set --wait the monitor holds a picture");

    expectExit({"set", "1", png}, 0);
    check(wallpaperOf(session.status(), "1").value("path_literal", "") == png, "wpxctl set 1 <png> sets monitor 1");

    // GOAL: S17.4 -- a value outside what the wallpaper allows is refused with exit 2 and the reason,
    //       and nothing is sent.
    // WHY-THIS-SHAPE: the refused sets name a different file, so a call that went out anyway shows as
    //       a changed path; comparing properties alone misses a call the daemon would also accept.
    // CONTROL: backend/wpxctl/main.cpp allowedValue(), `else if (!soundOrSpeed(key))` made
    //       `else if (true)`, so a still's speed is sent (control_batch, 2026-11-10; re-run 2026-12-09,
    //       T33b, and 2026-12-10, T34a) -> red, "FAIL: a refused wpxctl set sends nothing".
    Run refused = expectExit({"set", "DP-3", other, "--speed", "2"}, 2);
    expectText(refused, false, "applies to a video only", "a speed for a still image is refused with the reason");
    // GOAL: `set` refusals keep their own text: allowedValue() now returns its reason and runSet() prints
    //       it, never through props' "<screen> shows the ..." prefix.
    // CONTROL: control_batch.sh, wpxctl.setFile --phase '^setFile$', backend/wpxctl/main.cpp runSet()
    //       (T34a, 2026-12-10): the refusal printed as `"DP-3 shows the x. " + error` -> "FAIL: a refused
    //       wpxctl set does not name a screen's wallpaper".
    check(refused.err.find("shows the") == std::string::npos, "a refused wpxctl set does not name a screen's wallpaper");
    expectText(refused, false, "Nothing was sent.", "a refused wpxctl set says nothing was sent");
    expectExit({"set", "DP-3", other, "--position", "sideways"}, 2);
    expectExit({"set", "DP-3", other, "--volume", "150"}, 2);
    expectExit({"set", "DP-3", other, "--position", "tile", "--speed", "0.5"}, 2);
    status = session.status();
    check(wallpaperOf(status, "0").value("path_literal", "") == png && propertiesOf(status, "0") == json{{"position", "fit"}},
          "a refused wpxctl set sends nothing");

    // GOAL: S17.3, S17.5 -- a plain file's type comes from what the file holds, and --speed, --mute
    //       and --volume N reach the daemon, the volume as N/100; a render that fails makes --wait
    //       exit 1 with the daemon's last_error.
    // CONTROL: backend/wpxctl/main.cpp, each through control_batch, 2026-11-07: `*volume / 100.0`
    //       made `*volume` -> red, "FAIL: --speed, --volume (as 0 to 1) and --mute reach the daemon";
    //       fileType() returning "static" for video/* -> red, "FAIL: a .mp4 file is set as a video";
    //       awaitPicture()'s last_error branch made `if (false)` -> red, "FAIL: wpxctl set 1
    //       .../not-really.mp4 ... exits 1 (got 4)".
    const fs::path clip = root / "not-really.mp4";
    writeFile(clip, "not a video");
    Run video = expectExit({"set", "1", clip.string(), "--speed", "0.5", "--volume", "40", "--mute", "--wait",
                            "--timeout", "5"},
                           1);
    expectText(video, false, "could not draw", "wpxctl set --wait reports a render that failed, with the daemon's error");
    const json videoEntry = wallpaperOf(session.status(), "1");
    check(videoEntry.value("type", "") == "video", "a .mp4 file is set as a video");
    check(propertiesOf(session.status(), "1") == json{{"speed", 0.5}, {"volume", 0.4}, {"mute", true}},
          "--speed, --volume (as 0 to 1) and --mute reach the daemon");
}

void setLibrary(Session& session, const fs::path& root) {
    if (session.client() == nullptr) return notVerified("wpxctl set with a library folder", "the daemon did not start");
    const fs::path still = root / "library" / "still";
    wallpaperx::testing::writeSolidPng((still / "assets" / "pic.png").string(), 8, 8, {255, 0, 0, 255});
    writeFile(still / "wallpaper.json", R"({"schema_version": "1", "type": "static", "title": "Red",
        "preview": "assets/pic.png", "file": "assets/pic.png",
        "properties": {"tint": {"type": "color", "default": "#ff8800"},
                       "strength": {"type": "float", "min": 0, "max": 1, "default": 0.25}}})");
    // GOAL: S17.3 -- `set` with a library folder sends the file wallpaper.json names as the folder's
    //       absolute path without "." parts, links not resolved (the path the app's library knows),
    //       and exactly its declared defaults, overridden by the flags given.
    // WHY-THIS-SHAPE: the folder is passed through a "." component, so a path sent as given differs
    //       from the expected one; whole property maps are compared.
    // CONTROL: backend/wpxctl/main.cpp runSet(), each through control_batch, 2026-11-10: the defaults
    //       loop deleted -> red, "FAIL: a library folder's declared defaults are sent"; `asset =
    //       library->asset` made `(given / "assets" / "pic.png").string()` -> red, "FAIL: a library
    //       folder is set as the file its wallpaper.json names".
    expectExit({"set", "DP-3", (root / "library" / "." / "still").string(), "--position", "center"}, 0);
    const json status = session.status();
    check(wallpaperOf(status, "0").value("path_literal", "") ==
              fs::absolute(still / "assets" / "pic.png").lexically_normal().string(),
          "a library folder is set as the file its wallpaper.json names");
    check(propertiesOf(status, "0") == json{{"tint", "#ff8800"}, {"strength", 0.25}, {"position", "center"}},
          "a library folder's declared defaults are sent");
    // GOAL: S17.4 -- a library wallpaper's declared speed and volume ranges are enforced locally, the
    //       volume reason given in percent, and nothing is sent.
    // CONTROL: backend/wpxctl/main.cpp, each through control_batch, 2026-11-10: allowedValue()'s
    //       `kept = manifest::acceptValue(...)` made `kept = value` (re-run 2026-12-09, T33b; 2026-12-10, T34a) -> red, "FAIL: wpxctl set DP-3
    //       .../moving --speed 2 exits 2 (got 0)" and the --volume 90 line; refusal()'s
    //       `percent(declared->minimum)` made `percent(declared->maximum)` -> red, "FAIL: a volume
    //       outside the declared range is refused in percent". The range rules themselves
    //       (shared/wallpaper_manifest.cpp Property::accept()/choices()) are controlled in wpx_package_test.

    const fs::path moving = root / "library" / "moving";
    writeFile(moving / "clip.mp4", "never decoded");
    writeFile(moving / "wallpaper.json", R"({"schema_version": 1, "type": "video", "title": "Clip",
        "preview": "clip.mp4", "file": "clip.mp4",
        "properties": {"speed": {"type": "float", "min": 0.5, "max": 1, "default": 1},
                       "volume": {"type": "float", "min": 0.2, "max": 0.8, "default": 0.5}}})");
    Run speed = expectExit({"set", "DP-3", moving.string(), "--speed", "2"}, 2);
    expectText(speed, false, "plays at 0.5 or 1", "a speed outside the declared range is refused with the range");
    Run volume = expectExit({"set", "DP-3", moving.string(), "--volume", "90"}, 2);
    expectText(volume, false, "from 20 to 80", "a volume outside the declared range is refused in percent");
    check(propertiesOf(session.status(), "0") == json{{"tint", "#ff8800"}, {"strength", 0.25}, {"position", "center"}},
          "a refused library set leaves monitor 0 as it was");

    writeFile(root / "library" / "broken" / "wallpaper.json",
              R"({"schema_version": "1", "type": "video", "title": "Broken", "preview": "clip.mp4"})");
    Run broken = expectExit({"set", "DP-3", (root / "library" / "broken").string()}, 2);
    expectText(broken, false, "has no \"file\"", "a wallpaper.json without a file is refused with the reason");

    // GOAL: S17.12 -- `set` on a link to a library folder sets it, and sends the path through the link,
    //       not the link's target.
    // WHY-THIS-SHAPE: the link and its target hold the same wallpaper, so only path_literal tells a
    //       resolved path from the one given.
    // CONTROL: backend/wpxctl/main.cpp, each through control_batch, 2026-11-10: openFolder() given
    //       O_NOFOLLOW -> red, "FAIL: wpxctl set DP-3 .../library-link exits 0 (got 2)"; readLibrary()
    //       passing `fs::canonical(folder)` -> red, "FAIL: a library folder reached through a link is
    //       set by the path through the link". The app's refusal of a linked folder is S15.34 in
    //       wpx_package_test (re-run the same day).
    const fs::path link = fs::absolute(root / "library-link").lexically_normal();
    std::error_code linkError;
    fs::create_directory_symlink(still, link, linkError);
    if (linkError) {
        harnessFailure("the link to the library folder could not be made: " + linkError.message());
    } else {
        expectExit({"set", "DP-3", link.string()}, 0);
        check(wallpaperOf(session.status(), "0").value("path_literal", "") == (link / "assets" / "pic.png").string(),
              "a library folder reached through a link is set by the path through the link");
    }

    // GOAL: S17.13 -- `set a/link/../x.png` checks, reads and sends a/x.png, the file its text names,
    //       where the kernel would reach elsewhere/x.png, which does not exist.
    // WHY-THIS-SHAPE: with nothing at the kernel's answer, a check made on the path as given refuses the
    //       set, and a path sent as given is caught by path_literal.
    // CONTROL: backend/wpxctl/main.cpp runSet(), `fs::is_regular_file(where, error)` made
    //       `(given, error)` (control_batch, 2026-11-10) -> red, "FAIL: wpxctl set DP-3
    //       .../dotdot/a/link/../x.png exits 0 (got 2)". fileType() has no control here: the MIME
    //       guess goes by the name's extension, the same for both paths.
    const fs::path a = fs::absolute(root / "dotdot" / "a").lexically_normal();
    const std::string named = wallpaperx::testing::writeSolidPng((a / "x.png").string(), 8, 8, {4, 5, 6, 255});
    fs::create_directories(root / "dotdot" / "elsewhere" / "deep");
    fs::create_directory_symlink(fs::absolute(root / "dotdot" / "elsewhere" / "deep"), a / "link", linkError);
    if (linkError) {
        harnessFailure("the link for a/link/../x.png could not be made: " + linkError.message());
    } else {
        expectExit({"set", "DP-3", (a / "link" / ".." / "x.png").string()}, 0);
        check(wallpaperOf(session.status(), "0").value("path_literal", "") == named,
              "wpxctl set a/link/../x.png sets a/x.png");
    }
}

void props(Session& session, const fs::path& root) {
    if (session.client() == nullptr) return notVerified("wpxctl props", "the daemon did not start");
    const std::string png = wallpaperx::testing::writeSolidPng((root / "props.png").string(), 8, 8, {0, 255, 0, 255});
    const fs::path still = root / "library" / "props";
    wallpaperx::testing::writeSolidPng((still / "pic.png").string(), 8, 8, {0, 255, 0, 255});
    writeFile(still / "wallpaper.json", R"({"schema_version": "1", "type": "static", "title": "Green",
        "preview": "pic.png", "file": "pic.png",
        "properties": {"tint": {"type": "color", "default": "#00ff00"},
                       "strength": {"type": "float", "min": 0, "max": 1, "default": 0.25}}})");
    expectExit({"set", "DP-3", still.string()}, 0);

    // GOAL: S17.1, S17.5 (props) -- `props` sends the current properties with the given ones changed
    //       and `key=` ones removed; for a library wallpaper, values outside its wallpaper.json are
    //       refused and nothing is sent; volume=N reaches the daemon as N/100.
    // WHY-THIS-SHAPE: whole property maps from GetStatus are compared after each call, so a dropped
    //       key and a stray one are both caught; the refusals are followed by a map that must not move.
    // CONTROL: backend/wpxctl/main.cpp runProps(), each through control_batch, 2026-11-10: the loop
    //       copying the current properties deleted -> red, "FAIL: wpxctl props changes the named
    //       properties and keeps the others"; `values.erase(key)` deleted -> red, "FAIL: wpxctl props
    //       key= removes that property"; the props volume `/ 100.0` deleted -> red, "FAIL: wpxctl
    //       props volume=40 reaches the daemon as 0.4"; libraryOfAsset() returning std::nullopt at
    //       once (re-run on the rewritten function, control_batch 2026-11-10) -> red, "FAIL: wpxctl
    //       props DP-3 strength=2 exits 2 (got 0)".
    expectExit({"props", "DP-3", "strength=0.5", "position=center"}, 0);
    check(propertiesOf(session.status(), "0") == json{{"tint", "#00ff00"}, {"strength", 0.5}, {"position", "center"}},
          "wpxctl props changes the named properties and keeps the others");
    expectExit({"props", "DP-3", "tint="}, 0);
    check(propertiesOf(session.status(), "0") == json{{"strength", 0.5}, {"position", "center"}},
          "wpxctl props key= removes that property");

    // GOAL: every per-value `props` refusal that depends on the wallpaper starts by naming the screen and
    //       what it shows -- allowedValue()'s range and no-such-property refusals and the not-a-number one --
    //       while a malformed argument ("is not key=value"), which does not depend on it, does not.
    // WHY-THIS-SHAPE: the whole prefix, from "wpxctl: ", is matched before each reason, so a refusal that
    //       loses the prefix or puts it after the reason fails; the reason alone (the older check) passes both.
    // CONTROL: control_batch.sh, wpxctl.props --phase '^props$', backend/wpxctl/main.cpp runProps()
    //       (T34a, 2026-12-10): `if (!allowed) refuse(allowed.error())` made `fail(kUsage, allowed.error())`
    //       -> "FAIL: a props range refusal names the screen's wallpaper first"; the not-a-number
    //       `refuse(` made `fail(kUsage, ` -> "FAIL: a props not-a-number refusal names the screen's
    //       wallpaper first"; "is not key=value" given `shows +` -> "FAIL: a malformed props argument is
    //       refused without naming the wallpaper".
    const std::string shows = "wpxctl: DP-3 (monitor 0) shows the static " + (still / "pic.png").string() + ". ";
    Run range = expectExit({"props", "DP-3", "strength=2"}, 2);
    expectText(range, false, "goes from 0 to 1", "wpxctl props refuses a value outside the declared range");
    expectText(range, false, shows + "strength", "a props range refusal names the screen's wallpaper first");
    Run notScene = expectExit({"props", "DP-3", "scene.bocchi=false"}, 2);
    expectText(notScene, false, shows + "This wallpaper has no property \"scene.bocchi\"; it has tint, strength",
               "a props refusal names the screen's wallpaper before its keys");
    Run notNumber = expectExit({"props", "DP-3", "strength=lots"}, 2);
    expectText(notNumber, false, shows + "The value of strength, \"lots\", is not a number",
               "a props not-a-number refusal names the screen's wallpaper first");
    Run malformed = expectExit({"props", "DP-3", "strength"}, 2);
    expectText(malformed, false, "wpxctl: \"strength\" is not key=value.",
               "a malformed props argument is refused without naming the wallpaper");
    expectExit({"props", "DP-3", "glow=1"}, 2);
    expectExit({"props", "DP-3", "tint=orange"}, 2);
    check(propertiesOf(session.status(), "0") == json{{"strength", 0.5}, {"position", "center"}},
          "a refused wpxctl props sends nothing");

    expectExit({"set", "1", png}, 0);
    expectExit({"props", "1", "glow=1.5", "position=tile"}, 0);
    check(propertiesOf(session.status(), "1") == json{{"glow", 1.5}, {"position", "tile"}},
          "wpxctl props on a plain file passes keys the daemon only carries");

    const fs::path clip = root / "props-clip.mp4";
    writeFile(clip, "not decoded");
    expectExit({"set", "1", clip.string()}, 0);
    expectExit({"props", "1", "volume=40"}, 0);
    const json volume = propertiesOf(session.status(), "1");
    check(volume.contains("volume") && volume["volume"].is_number() && volume["volume"].get<double>() == 0.4,
          "wpxctl props volume=40 reaches the daemon as 0.4");

    // GOAL: S17.14 -- a library video that declares no speed takes 0.5, 1 and 2, on `set` and on
    //       `props`, and refuses 3 on both with the standard speeds named.
    // WHY-THIS-SHAPE: each accepted speed is read back from GetStatus; the refusals are followed by a
    //       speed that must not have moved.
    // CONTROL: backend/wpxctl/main.cpp, each through control_batch, 2026-11-10: allowedValue()'s
    //       `rules = nullptr` line for an undeclared speed deleted (re-run 2026-12-09, T33b; 2026-12-10, T34a) -> red, "FAIL: wpxctl set DP-3
    //       .../nospeed --speed 0.5 exits 0 (got 2)" (and 1, 2); plainVideoValue() keeping any speed
    //       -> red, "FAIL: props speed=3 on a library video declaring no speed names the speeds"; that
    //       and runSet()'s own --speed test cut to `!speed` -> red, "FAIL: wpxctl set DP-3 .../nospeed
    //       --speed 3 exits 2 (got 1)" (the daemon refused what went out).
    const fs::path nospeed = root / "library" / "nospeed";
    writeFile(nospeed / "clip.mp4", "never decoded");
    writeFile(nospeed / "wallpaper.json", R"({"schema_version": "1", "type": "video", "title": "No speed",
        "preview": "clip.mp4", "file": "clip.mp4"})");
    const auto speedOn0 = [&session] {
        const json held = propertiesOf(session.status(), "0");
        return held.contains("speed") && held["speed"].is_number() ? held["speed"].get<double>() : -1.0;
    };
    for (const char* speed : {"0.5", "1", "2"}) {
        expectExit({"set", "DP-3", nospeed.string(), "--speed", speed}, 0);
        check(speedOn0() == std::stod(speed), (std::string("a library video declaring no speed is set at speed ") + speed).c_str());
    }
    Run setThree = expectExit({"set", "DP-3", nospeed.string(), "--speed", "3"}, 2);
    expectText(setThree, false, "0.5, 1 or 2", "set --speed 3 on a library video declaring no speed names the speeds");
    expectExit({"props", "DP-3", "speed=1"}, 0);
    check(speedOn0() == 1.0, "wpxctl props speed=1 on a library video declaring no speed is taken");
    Run propsThree = expectExit({"props", "DP-3", "speed=3"}, 2);
    expectText(propsThree, false, "speed must be 0.5, 1 or 2.", "props speed=3 on a library video declaring no speed names the speeds");
    check(speedOn0() == 1.0, "a refused speed on a library video declaring no speed sends nothing");

    // GOAL: S17.15 -- `props` on a library wallpaper whose preview has gone still holds values to its
    //       wallpaper.json; one whose wallpaper.json still names the asset but no longer passes the
    //       rules refuses (exit 2) and sends nothing.
    // WHY-THIS-SHAPE: a plain file's rules pass any key and any number, so a fall back to them shows as
    //       an exit 0 and a moved property map.
    // CONTROL: backend/wpxctl/main.cpp libraryOfAsset(), each through control_batch, 2026-11-10:
    //       `if (!readLibrary(folder)) return std::nullopt;` added before parse(), a whole-folder read
    //       falling back to plain-file rules -> red, "FAIL: wpxctl props DP-3 glow=1 exits 2 (got 0)";
    //       `if (!parsed) refuse(...)` made `return std::nullopt` -> red, "FAIL: wpxctl props DP-3
    //       strength=0.75 exits 2 (got 0)".
    const fs::path damaged = root / "library" / "damaged";
    wallpaperx::testing::writeSolidPng((damaged / "pic.png").string(), 8, 8, {7, 7, 7, 255});
    wallpaperx::testing::writeSolidPng((damaged / "shot.png").string(), 8, 8, {8, 8, 8, 255});
    writeFile(damaged / "wallpaper.json", R"({"schema_version": "1", "type": "static", "title": "Damaged",
        "preview": "shot.png", "file": "pic.png",
        "properties": {"strength": {"type": "float", "min": 0, "max": 1, "default": 0.25}}})");
    expectExit({"set", "DP-3", damaged.string()}, 0);
    fs::remove(damaged / "shot.png");
    expectExit({"props", "DP-3", "glow=1"}, 2);
    expectExit({"props", "DP-3", "strength=2"}, 2);
    check(propertiesOf(session.status(), "0") == json{{"strength", 0.25}},
          "with its preview gone, a library wallpaper's undeclared key and out-of-range value are refused");
    expectExit({"props", "DP-3", "strength=0.5"}, 0);
    writeFile(damaged / "wallpaper.json", R"({"schema_version": "1", "type": "static", "file": "pic.png"})");
    Run unreadable = expectExit({"props", "DP-3", "strength=0.75"}, 2);
    expectText(unreadable, false, "cannot be checked",
               "props under a wallpaper.json naming the asset but breaking the rules says it cannot be checked");
    check(propertiesOf(session.status(), "0") == json{{"strength", 0.5}},
          "props under a wallpaper.json naming the asset but breaking the rules sends nothing");

    // GOAL: S17.23 -- `props` on a plain file below a wallpaper.json that cannot be parsed, cannot be
    //       opened, names another file, or names it by a path that is not plain and relative (absolute,
    //       "../"), exits 0, sends the value, and prints one stderr line naming that wallpaper.json.
    // WHY-THIS-SHAPE: every stray file but the unparseable one is a valid manifest declaring strength 0
    //       to 1, so a wpxctl that took it as the asset's would refuse strength=5 (exit 2) instead of
    //       sending it; the line is counted, not just found. The "../" row is also rejected by
    //       libraryOfAsset()'s path comparison (folder/"../stray/pic.png" is never the asset's text),
    //       so only the absolute row is controlled on assetNameIn().
    // CONTROL: control_batch, 2026-11-10: backend/wpxctl/main.cpp libraryOfAsset(), `if (!text) return
    //       plain(...)` made `fail(kUsage, ...)` -> red, "FAIL: props beside an unreadable wallpaper.json
    //       sends the value"; `if (!named) return plain(...)` made a refusal -> red, "... an unparseable
    //       wallpaper.json sends the value"; the `plain()` fprintf deleted -> red, "FAIL: props beside an
    //       unparseable wallpaper.json says once which file it did not take"; shared/wallpaper_manifest.cpp
    //       assetNameIn()'s `!isPlainRelativePath(...)` term dropped -> red, "FAIL: props beside an
    //       absolute-path wallpaper.json sends the value".
    const fs::path stray = root / "stray";
    const std::string strayPng = wallpaperx::testing::writeSolidPng((stray / "pic.png").string(), 8, 8, {9, 9, 9, 255});
    const fs::path strayJson = stray / "wallpaper.json";
    const auto declaring = [](const std::string& file) {
        return R"({"schema_version": "1", "type": "static", "title": "Stray", "preview": ")" + file + R"(", "file": ")" +
               file + R"(", "properties": {"strength": {"type": "float", "min": 0, "max": 1, "default": 0.25}}})";
    };
    struct Stray {
        const char* label;
        std::string text;
        const char* why;
        bool unreadable = false;
    };
    const std::vector<Stray> strays{
        {"an unparseable", "{not json", "It names no file"},
        {"an unreadable", declaring("pic.png"), "", true},
        {"another file's", declaring("other.png"), "It names other.png"},
        {"an absolute-path", declaring(strayPng), "It names no file"},
        {"a ../-path", declaring("../stray/pic.png"), "It names no file"},
    };
    expectExit({"set", "1", strayPng}, 0);
    int strayRows = 0;
    for (const Stray& row : strays) {
        writeFile(strayJson, row.text);
        if (row.unreadable) {
            fs::permissions(strayJson, fs::perms::none);
            if (::access(strayJson.c_str(), R_OK) == 0) {
                notVerified("S17.23 (unreadable row)", "this process can read a mode-000 file, so it cannot be made unreadable");
                fs::permissions(strayJson, fs::perms::owner_read | fs::perms::owner_write);
                continue;
            }
        }
        Run run = expectExit({"props", "1", "strength=5"}, 0);
        if (row.unreadable) fs::permissions(strayJson, fs::perms::owner_read | fs::perms::owner_write);
        const json held = propertiesOf(session.status(), "1");
        check(held.contains("strength") && held["strength"] == 5,
              (std::string("props beside ") + row.label + " wallpaper.json sends the value").c_str());
        std::size_t lines = 0;
        for (std::size_t at = 0; (at = run.err.find("is not taken as this wallpaper's", at)) != std::string::npos; ++at) ++lines;
        const bool named = run.err.find(strayJson.string() + " is not taken") != std::string::npos &&
                           run.err.find(row.why) != std::string::npos;
        check(lines == 1 && named,
              (std::string("props beside ") + row.label + " wallpaper.json says once which file it did not take").c_str());
        if (lines != 1 || !named) std::fprintf(stderr, "  stderr: %s\n", run.err.c_str());
        expectExit({"props", "1", "strength="}, 0);
        ++strayRows;
    }
    // COVERAGE-ASSERT: a row skipped for a readable mode-000 file prints NOT VERIFIED above; the rest ran.
    check(strayRows >= 4, "at least the four stray rows that need no permission ran");

    // GOAL: S17.24 -- a wallpaper.json that names the asset but declares a sound key malformed (mute
    //       as a number) ends `props` with exit 2, and nothing is sent.
    // CONTROL: control_batch, 2026-11-10: backend/wpxctl/main.cpp libraryOfAsset(), the
    //       settleSoundFor() refusal made to fall through -> red, "FAIL: wpxctl props 1 speed=1 exits
    //       2 (got 0)".
    const fs::path loud = root / "library" / "loud";
    writeFile(loud / "clip.mp4", "never decoded");
    writeFile(loud / "wallpaper.json", R"({"schema_version": "1", "type": "video", "title": "Loud",
        "preview": "clip.mp4", "file": "clip.mp4"})");
    expectExit({"set", "1", loud.string()}, 0);
    const json loudBefore = propertiesOf(session.status(), "1");
    writeFile(loud / "wallpaper.json", R"({"schema_version": "1", "type": "video", "title": "Loud",
        "preview": "clip.mp4", "file": "clip.mp4",
        "properties": {"mute": {"type": "float", "min": 0, "max": 1, "default": 0}}})");
    Run badSound = expectExit({"props", "1", "speed=1"}, 2);
    expectText(badSound, false, "cannot be checked", "props under malformed sound keys says the values cannot be checked");
    check(propertiesOf(session.status(), "1") == loudBefore, "props under malformed sound keys sends nothing");

    // GOAL: S17.25 -- for the same library wallpaper, `set` and `props` offer the same sound keys: a
    //       video's set sends mute and volume and props takes volume; a still's set sends neither and
    //       props refuses volume.
    // WHY-THIS-SHAPE: set's offer is read from what it sent (GetStatus), props's from whether volume=40
    //       is taken; the two readers settle sound separately (readFolder() and libraryOfAsset()), so
    //       one drifting shows as a disagreement on the video row.
    // CONTROL: control_batch, 2026-11-10: backend/wpxctl/main.cpp libraryOfAsset()'s settleSoundFor()
    //       given `[] { return AudioStreams::Absent; }` -> red, "FAIL: wpxctl props 1 volume=40 exits 0
    //       (got 2)" (S17.24's rows above red too: Absent strips the malformed key instead of refusing
    //       it); takenToHaveSound() returning Absent -> red, "FAIL: set on a library video sends mute and
    //       volume".
    writeFile(loud / "wallpaper.json", R"({"schema_version": "1", "type": "video", "title": "Loud",
        "preview": "clip.mp4", "file": "clip.mp4"})");
    expectExit({"set", "1", loud.string()}, 0);
    const json videoSent = propertiesOf(session.status(), "1");
    check(videoSent.contains("mute") && videoSent.contains("volume"), "set on a library video sends mute and volume");
    expectExit({"props", "1", "volume=40"}, 0);
    const fs::path quiet = root / "library" / "quiet";
    wallpaperx::testing::writeSolidPng((quiet / "pic.png").string(), 8, 8, {3, 3, 3, 255});
    writeFile(quiet / "wallpaper.json", R"({"schema_version": "1", "type": "static", "title": "Quiet",
        "preview": "pic.png", "file": "pic.png",
        "properties": {"volume": {"type": "float", "min": 0, "max": 1, "default": 0.5}}})");
    expectExit({"set", "1", quiet.string()}, 0);
    const json stillSent = propertiesOf(session.status(), "1");
    check(!stillSent.contains("mute") && !stillSent.contains("volume"), "set on a library still sends no sound keys");
    expectExit({"props", "1", "volume=40"}, 2);
}

// The scene.* keys of a monitor's properties.
json sceneKeysOf(const json& properties) {
    json out = json::object();
    for (const auto& [key, value] : properties.items()) {
        if (key.starts_with("scene.")) out[key] = value;
    }
    return out;
}

void scenes(Session& session, const fs::path& root) {
    if (session.client() == nullptr) return notVerified("wpxctl with scenes", "the daemon did not start");
    namespace we_item = wallpaperx::testing::we_item;
    const we_item::Library library(root / "welib");
    // schemecolor is the accent colour the app does not offer; mode is a choice whose values are digits.
    const std::string project = R"({"type": "scene", "file": "scene.json", "title": "Settings", "general": {"properties": {
        "schemecolor": {"order": 0, "text": "ui_browse_properties_scheme_color", "type": "color", "value": "0.1 0.2 0.3"},
        "speed": {"order": 1, "text": "Speed", "type": "slider", "min": 0, "max": 10, "value": 5},
        "mode": {"order": 2, "text": "Mode", "type": "combo", "value": "1",
                 "options": [{"label": "One", "value": "1"}, {"label": "Two", "value": "2"}]},
        "caption": {"order": 3, "text": "Caption", "type": "textinput", "value": "hi"}}}})";
    const bool written = library.addAsset("shaders/unused.vert", we_item::kVertex) &&
                         library.addItem("5000", project, {}, we_item::sceneJson("")) &&
                         we_item::writeFile(library.item("5001") / "project.json", project);
    if (!written) return harnessFailure("the synthetic scene items could not be written");
    const fs::path item = library.item("5000");

    // GOAL: P4.247 -- `set` on a scene item folder sets it as a scene by its folder and sends none of
    //       the scene's declared values: the daemon draws the item's own unless told otherwise.
    // CONTROL: backend/wpxctl/main.cpp runSet(), control_batch.sh, --phase '^scenes$', 2026-12-09 (T33b),
    //       restored: `if (manifest::sendsFallbacks(type))` made `if (true)` -> this line.
    expectExit({"set", "DP-3", item.string()}, 0);
    const json status = session.status();
    check(wallpaperOf(status, "0").value("type", "") == "scene" &&
              wallpaperOf(status, "0").value("path_literal", "") == item.string(),
          "wpxctl set on a scene item folder sets it as a scene by its folder");
    check(sceneKeysOf(propertiesOf(status, "0")).empty(), "wpxctl set on a scene item folder sends no scene defaults");

    // GOAL: P4.247 -- a scene folder without its scene.pkg is refused by `set` and nothing is sent.
    // CONTROL: backend/wpxctl/main.cpp readScene(), control_batch.sh, --phase '^scenes$', 2026-12-09 (T33b),
    //       restored: `if (package == ScenePackage::Needed)` made `if (false)` -> "wpxctl set DP-3 .../5001 exits 2".
    expectExit({"set", "DP-3", library.item("5001").string()}, 2);
    check(wallpaperOf(session.status(), "0").value("path_literal", "") == item.string(),
          "a refused scene set sends nothing");

    // GOAL: P4.247 -- `props` takes a value for a declared setting the app does not offer (schemecolor), and a
    //       choice is sent as the text written, not as a number.
    // CONTROL: backend/wpxctl/main.cpp, control_batch.sh, --phase '^scenes$', 2026-12-09 (T33b), each restored:
    //       allowedValue()'s `library->sceneSetting(key)` made `nullptr` (re-run 2026-12-10, T34a, held) -> "wpxctl props DP-3
    //       scene.schemecolor=#ff0000 exits 0"; runProps() parsing the value with `false && asText` -> "...as
    //       the text written".
    expectExit({"props", "DP-3", "scene.schemecolor=#ff0000"}, 0);
    expectExit({"props", "DP-3", "scene.mode=2", "scene.caption=true"}, 0);
    const json sent = sceneKeysOf(propertiesOf(session.status(), "0"));
    check(sent == json{{"scene.schemecolor", "#ff0000"}, {"scene.mode", "2"}, {"scene.caption", "true"}},
          "wpxctl props sends an un-offered setting's value, and a choice and a text setting as the text written");
    if (sent != json{{"scene.schemecolor", "#ff0000"}, {"scene.mode", "2"}, {"scene.caption", "true"}}) {
        std::fprintf(stderr, "  sent: %s\n", sent.dump().c_str());
    }

    // GOAL: P4.247 -- a value of the wrong kind for a scene setting is refused with the daemon's rule
    //       (we::settingValue) and sceneRefusal's sentence, and nothing is sent.
    // CONTROL: backend/wpxctl/main.cpp allowedValue(), control_batch.sh, --phase '^scenes$', 2026-12-09 (T33b),
    //       restored: `if (!we::settingValue(*setting, value)) return std::unexpected(...)` made `if (false && ...)`
    //       (re-run 2026-12-10, T34a, held) -> "wpxctl props DP-3 scene.schemecolor=true exits 2".
    // ...and names the screen and the scene first.
    // CONTROL: control_batch.sh, wpxctl.scenes --phase '^scenes$', backend/wpxctl/main.cpp runProps()
    //       (T34a, 2026-12-10): `if (!allowed) refuse(allowed.error())` made `fail(kUsage, allowed.error())`
    //       -> "FAIL: a wrong-kind scene value's refusal names the screen's scene first".
    const std::string showsScene = "wpxctl: DP-3 (monitor 0) shows the scene " + item.string() + ". ";
    Run wrong = expectExit({"props", "DP-3", "scene.schemecolor=true"}, 2);
    expectText(wrong, false, "scene.schemecolor must be a colour written #rrggbb. Nothing was sent.",
               "a wrong-kind scene value is refused with the setting's sentence");
    expectText(wrong, false, showsScene + "scene.schemecolor must be",
               "a wrong-kind scene value's refusal names the screen's scene first");
    check(sceneKeysOf(propertiesOf(session.status(), "0")) == sent, "a refused scene value sends nothing");

    // GOAL: P4.247 -- `props` on a scene already set reads its settings from project.json alone, the package
    //       gone: the daemon holds the scene built.
    // CONTROL: backend/wpxctl/main.cpp runProps(), control_batch.sh, --phase '^scenes$', 2026-12-09 (T33b),
    //       restored: `ScenePackage::NotAsked` made `ScenePackage::Needed` -> "wpxctl props DP-3
    //       scene.schemecolor=#00ff00 exits 0".
    std::error_code removed;
    fs::remove(item / "scene.pkg", removed);
    if (removed) return harnessFailure("the scene's package could not be removed: " + removed.message());
    expectExit({"props", "DP-3", "scene.schemecolor=#00ff00"}, 0);
    check(sceneKeysOf(propertiesOf(session.status(), "0")).value("scene.schemecolor", "") == "#00ff00",
          "wpxctl props on a scene whose package is gone still sends a declared setting's value");

    // GOAL: a scene whose project.json can no longer be read refuses a scene value, naming the screen and
    //       the scene first, and sends nothing.
    // CONTROL: control_batch.sh, wpxctl.scenes --phase '^scenes$', backend/wpxctl/main.cpp runProps()
    //       (T34a, 2026-12-10): the unreadable-scene `refuse(` made `fail(kUsage, ` -> "FAIL: an
    //       unreadable scene's refusal names the screen's scene first".
    if (!we_item::writeFile(item / "project.json", "{")) return harnessFailure("the scene's project.json could not be spoiled");
    Run unread = expectExit({"props", "DP-3", "scene.schemecolor=#0000ff"}, 2);
    expectText(unread, false, showsScene + "The scene's settings cannot be read",
               "an unreadable scene's refusal names the screen's scene first");
    check(sceneKeysOf(propertiesOf(session.status(), "0")).value("scene.schemecolor", "") == "#00ff00",
          "a value refused for an unreadable scene sends nothing");
    if (!we_item::writeFile(item / "project.json", project)) return harnessFailure("the scene's project.json could not be put back");

    // GOAL: P4.247 -- `props` takes a switch, a choice and a colour on a real item's shape: Workshop item
    //       2896906752's project.json (switches, colours with a condition, a choice of digits, an HTML "text"
    //       heading, schemecolor, two settings sharing an order).
    // CONTROL: none: it passed on the code before P4-9A too, so the live refusal of
    //       `wpxctl props DP-4 scene.bocchi=false` was not this item's shape.
    const std::string bocchi = R"({"type": "scene", "file": "scene.json", "title": "Bocchi", "preview": "preview.gif",
        "general": {"supportsaudioprocessing": true, "properties": {
        "barcolor": {"condition": "", "index": 3, "order": 103, "text": "bar color", "type": "color",
                     "value": "0.9176470588235294 0.6705882352941176 0.9686274509803922"},
        "barstyle": {"index": 2, "options": [{"label": "bar", "value": "0"}, {"label": "curve", "value": "1"},
                     {"label": "none", "value": "2"}], "order": 102, "text": "Bar Style", "type": "combo", "value": "0"},
        "bloom": {"index": 4, "order": 104, "text": "Bloom", "type": "bool", "value": true},
        "bloomcolor": {"condition": "bloom.value == true", "index": 5, "order": 105, "text": "bloom color",
                       "type": "color", "value": "0 0 0"},
        "bocchi": {"index": 1, "order": 101, "text": "Bocchi", "type": "bool", "value": true},
        "musicplayer": {"index": 0, "order": 100, "text": "Music Player", "type": "bool", "value": true},
        "newproperty": {"index": 6, "order": 106, "text": "<hr><center><a href='https://example.invalid/'><img src='https://example.invalid/visit.png'></a></center>",
                        "type": "text"},
        "schemecolor": {"index": 0, "order": 100, "text": "ui_browse_properties_scheme_color", "type": "color",
                        "value": "0 0 0"}}}})";
    if (!library.addItem("5002", bocchi, {}, we_item::sceneJson(""))) {
        return harnessFailure("the Bocchi-shaped scene item could not be written");
    }
    expectExit({"set", "DP-3", library.item("5002").string()}, 0);
    expectExit({"props", "DP-3", "scene.bocchi=false", "scene.barstyle=1", "scene.bloomcolor=#102030"}, 0);
    const json real = sceneKeysOf(propertiesOf(session.status(), "0"));
    const json realWant{{"scene.bocchi", false}, {"scene.barstyle", "1"}, {"scene.bloomcolor", "#102030"}};
    check(real == realWant, "wpxctl props sends a switch, a choice and a colour of a real item's shape");
    if (real != realWant) std::fprintf(stderr, "  sent: %s\n", real.dump().c_str());
}

// GOAL (P4.685): `props` sets a PNG picture, a GIF and an MP4 video for a scene's picture setting by its path, "key=" takes it back, and `status` names the
//       file that is not shown, and only while there is one.
// WHY-THIS-SHAPE: the GIF and the video are files that only look like one, which wpxctl cannot know and the service cannot show, so `status` has
//       one to name. A line that has the path and not the setting's key is looked for, as the settings held are listed too, shown or not.
// CONTROL: control_batch.sh 2026-12-26 (T78b), each red on its own line and restored green, Lavapipe: backend/wpxctl/main.cpp, pictureChosen() without the PNG, the GIF or the MP4 kind (ctl_png, ctl_gif,
//       ctl_mp4) -> "FAIL: wpxctl props sets a .png file ...", and so for each; "key=" removing nothing (ctl_keeps) -> "... key= takes a chosen picture back"; the note
//       not printed (ctl_note) -> "... status names the .mp4 file ..."; backend/daemon/we_render/scene_renderer.cpp, the last path kept on once none is chosen (ctl_stale) ->
//       "... status names no file once it is taken back".
// COVERAGE-ASSERT: all three files are graded.
void ownPicture(Session& session, const fs::path& root) {
    if (session.client() == nullptr) return notVerified("wpxctl with a picture setting", "the daemon did not start");
    namespace we_item = wallpaperx::testing::we_item;
    const std::string png = wallpaperx::testing::writeSolidPng((root / "own" / "a picture.png").string(), 16, 16, {0, 255, 0, 255});
    const fs::path gif = root / "own" / "moving.gif", video = root / "own" / "film.mp4";
    writeFile(gif, "GIF89a and nothing more");
    writeFile(video, "not a video");
    we_item::Files files = {{"shaders/plain.vert", we_item::kVertex}, {"shaders/plain.frag", we_item::kPlain}, {"materials/white.tex", we_item::texture({255, 255, 255, 255})}};
    we_item::addLayerKind(files, "card", R"("shader": "plain", "blending": "translucent", "textures": ["white"], "usertextures": ["card"])");
    const we_item::Library library(root / "ownlib");
    if (!library.addAsset("shaders/unused.vert", we_item::kVertex) ||
        !library.addItem("5003", R"({"type": "scene", "file": "scene.json", "title": "Frame", "general": {"properties": {
            "card": {"order": 1, "text": "Card", "type": "scenetexture", "value": ""}}}})", files,
                         we_item::sceneJson(R"({"id": 1, "image": "models/card.json", "origin": "50 25 0", "size": "40 40"})"))) {
        return harnessFailure("the scene with a picture setting could not be written");
    }
    const bool draws = session.draws(png);
    expectExit({"set", "DP-3", library.item("5003").string()}, 0);
    // Whether `status` has, or comes to have, a line naming the file as one not shown.
    const auto named = [&](const std::string& file, bool wanted) {
        std::string text;
        for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20); std::chrono::steady_clock::now() < until;
             std::this_thread::sleep_for(std::chrono::milliseconds(50))) {
            text = wpxctl({"status"}).out;
            bool found = false;
            std::istringstream lines(text);
            for (std::string line; std::getline(lines, line);) found = found || (line.find(file) != std::string::npos && line.find("scene.card") == std::string::npos);
            // Drawn anew for the last change by then, so that a note late to come is not taken for none.
            if (found == wanted && wallpaperOf(session.status(), "0").value("has_frame", false)) return true;
        }
        std::fprintf(stderr, "  status said: %s\n", text.c_str());
        return false;
    };
    int graded = 0;
    for (const auto& [file, shown] : {std::pair{png, true}, {gif.string(), false}, {video.string(), false}}) {
        const std::string kind = fs::path(file).extension().string();
        expectExit({"props", "DP-3", "scene.card=" + file}, 0);
        check(sceneKeysOf(propertiesOf(session.status(), "0")) == json{{"scene.card", file}}, ("wpxctl props sets a " + kind + " file for a picture setting").c_str());
        if (draws && !shown) check(named(file, true), ("wpxctl status names the " + kind + " file that is not shown").c_str());
        ++graded;
    }
    check(graded == 3, "three kinds of file were set for the picture setting");
    expectExit({"props", "DP-3", "scene.card="}, 0);
    check(sceneKeysOf(propertiesOf(session.status(), "0")).empty(), "wpxctl props key= takes a chosen picture back");
    if (draws) check(named(video.string(), false), "wpxctl status names no file once it is taken back");
}

void settings(Session& session) {
    if (session.client() == nullptr) return notVerified("wpxctl pause, sound and fps", "the daemon did not start");
    // GOAL: S17.1 -- `pause` takes the short mode names (backend/daemon/pause_mode.h kPauseModes) and
    //       sends SetMonitorPause with the daemon's name for that mode, to the screen named.
    // CONTROL: backend/wpxctl/main.cpp runPause(), the mode sent made PauseMode::Always (control_batch,
    //       2026-11-10) -> red, "FAIL: wpxctl pause DP-3 focused".
    expectExit({"pause", "DP-3", "focused"}, 0);
    expectExit({"pause", "1", "maximized"}, 0);
    json status = session.status();
    check(status["pause"]["0"].value("mode", "") == "paused_while_focused", "wpxctl pause DP-3 focused");
    check(status["pause"]["1"].value("mode", "") == "paused_while_maximized", "wpxctl pause 1 maximized");
    // GOAL: S17.16 -- a daemon name for a mode is refused (exit 2) with the four short names, and nothing
    //       is sent.
    // CONTROL: each through control_batch, 2026-11-10: backend/daemon/pause_mode.h
    //       pauseModeFromShortName() also matching `row.name` -> red, "FAIL: wpxctl pause DP-3
    //       paused_while_maximized exits 2 (got 0)"; backend/wpxctl/main.cpp runPause()'s refusal
    //       listing `PauseModeNames::name` -> red, "FAIL: a long pause name is refused with the short names".
    Run longName = expectExit({"pause", "DP-3", "paused_while_maximized"}, 2);
    expectText(longName, false, "play, always, focused or maximized", "a long pause name is refused with the short names");
    check(session.status()["pause"]["0"].value("mode", "") == "paused_while_focused", "a refused pause name sends nothing");

    // GOAL: S17.1 -- `sound off <screen>` sends SetMonitorSound for that screen only and `sound off`
    //       sends SetSound.
    // WHY-THIS-SHAPE: the screen's own setting goes first and the shared one is checked still on, so
    //       a per-screen call sent as SetSound is visible; the other order hides it.
    // CONTROL: backend/wpxctl/main.cpp runSound(), each through control_batch, 2026-11-07: the
    //       per-screen branch sending SetSound(on) -> red, "FAIL: wpxctl sound off HDMI-A-1 leaves
    //       sound on for every screen"; the shared branch sending SetMonitorSound(0, on) -> red,
    //       "FAIL: wpxctl sound off switches sound off for every screen".
    expectExit({"sound", "off", "HDMI-A-1"}, 0);
    status = session.status();
    check(status["sound"]["monitors"]["1"]["enabled"] == false, "wpxctl sound off HDMI-A-1 switches monitor 1's off");
    check(status["sound"]["enabled"] == true, "wpxctl sound off HDMI-A-1 leaves sound on for every screen");
    expectExit({"sound", "off"}, 0);
    status = session.status();
    check(status["sound"]["enabled"] == false, "wpxctl sound off switches sound off for every screen");

    // GOAL: S17.1, S17.10 -- `fps <n>` sends SetFrameRate, `fps <n> <screen>` SetMonitorFrameRate,
    //       `screen` for the rate sends -1 either way, and `off` sends 0 so the screen follows the shared rate.
    // WHY-THIS-SHAPE: one screen is given `screen` while every screen is at 120, and every screen while that one
    //       follows, so a call sent the other way shows.
    // CONTROL: backend/wpxctl/main.cpp runFps(), each through control_batch, 2026-12-13 (T44b): SetFrameRate
    //       sent 60 -> red, "FAIL: wpxctl fps 120 sets the rate for every screen"; `off` sending 30 -> red, "FAIL:
    //       wpxctl fps off DP-3 drops monitor 0's rate"; `screen` sending 60 -> red, "FAIL: wpxctl fps screen DP-3 sets
    //       monitor 0 alone ..." and "FAIL: wpxctl fps screen sets every screen ...".
    expectExit({"fps", "120"}, 0);
    expectExit({"fps", "30", "DP-3"}, 0);
    status = session.status();
    check(status["frame_rate"]["rate"] == 120, "wpxctl fps 120 sets the rate for every screen");
    check(status["frame_rate"]["monitors"]["0"]["rate"] == 30, "wpxctl fps 30 DP-3 sets monitor 0's rate");
    expectExit({"fps", "screen", "DP-3"}, 0);
    status = session.status();
    check(status["frame_rate"]["monitors"]["0"]["rate"] == "screen" && status["frame_rate"]["rate"] == 120,
          "wpxctl fps screen DP-3 sets monitor 0 alone to as fast as the screen");
    expectExit({"fps", "off", "DP-3"}, 0);
    expectExit({"fps", "screen"}, 0);
    status = session.status();
    check(status["frame_rate"]["rate"] == "screen", "wpxctl fps screen sets every screen to as fast as it refreshes");
    check(status["frame_rate"]["monitors"]["0"]["follows_global"] == true, "wpxctl fps off DP-3 drops monitor 0's rate");
}

// The rest of `status`'s line that begins with `start`; empty when there is none.
std::string lineAfter(const Run& run, const std::string& start) {
    const std::size_t at = run.out.find(start);
    if (at == std::string::npos) return {};
    const std::size_t from = at + start.size();
    return run.out.substr(from, run.out.find('\n', from) - from);
}
// `status`'s lines on what a fullscreen application and another one's audio do, without their first words.
std::string fullscreenLine(const Run& run) { return lineAfter(run, "While an application is fullscreen: "); }
std::string otherAudioLine(const Run& run) { return lineAfter(run, "While another application plays audio: "); }

void fullscreen(Session& session) {
    if (session.client() == nullptr) return notVerified("wpxctl's fullscreen choice", "the daemon did not start");
    const auto action = [&] {
        const json status = session.status();
        const auto found = status.find("other_app_fullscreen");
        return found != status.end() && found->is_object() ? found->value("action", "") : std::string("(none)");
    };
    // GOAL: P4.400 -- `fullscreen` takes each of the five short names, has the daemon hold that choice, and
    //       `status` then shows the same name.
    // WHY-THIS-SHAPE: the names are written out, not read from shared/other_app_setting.h, so two rows
    //       exchanged there are seen. The default is not first, where a command that sent nothing would pass it.
    // CONTROL: control_batch.sh, 2026-12-13 (T48b), each alone, reverted (bytes restored, green again), in
    //       backend/wpxctl/main.cpp: runChoice() sending "mute" for every choice (again T50b) -> "wpxctl fullscreen run
    //       has the daemon hold keep_running (it holds mute)" red; runStatus() printing the daemon's name for
    //       the choice -> "wpxctl status shows pause-all and ..." red.
    // COVERAGE-ASSERT: five choices graded, as many as the shared table has.
    const std::vector<std::pair<std::string, std::string>> choices = {
        {"run", "keep_running"}, {"mute", "mute"}, {"pause", "pause_per_monitor"}, {"pause-all", "pause_all"}, {"stop", "stop"}};
    for (const auto& [given, name] : choices) {
        expectExit({"fullscreen", given}, 0);
        const std::string held = action();
        check(held == name, std::format("wpxctl fullscreen {} has the daemon hold {} (it holds {})", given, name, held).c_str());
        const std::string line = fullscreenLine(expectExit({"status"}, 0));
        check(line == given + ", but nothing tells the daemon when one is",
              std::format("wpxctl status shows {} and that nobody reports (\"{}\")", given, line).c_str());
    }
    check(choices.size() == std::size(wallpaperx::kOtherAppActions), "every choice of the shared table is graded");

    // GOAL: P4.400 -- any other word is refused (exit 2) with the five names, and nothing is sent: the daemon's
    //       own name for a choice, another letter case, none and two.
    // CONTROL: control_batch.sh, 2026-12-13 (T48b), each alone, reverted (bytes restored, green again), in
    //       runChoice() (backend/wpxctl/main.cpp, both again T50b): "pause_all" taken -> "a refused choice sends nothing"
    //       red; the refusal listing the daemon's names -> "... is refused with the five names" red.
    expectExit({"fullscreen", "mute"}, 0);
    for (const char* wrong : {"pause_all", "Stop", "off", ""}) {
        const Run refusal = expectExit({"fullscreen", wrong}, 2);
        expectText(refusal, false, "run, mute, pause, pause-all or stop", std::format("\"{}\" is refused with the five names", wrong));
    }
    expectExit({"fullscreen"}, 2);
    expectExit({"fullscreen", "stop", "DP-3"}, 2);
    check(action() == "mute", "a refused choice sends nothing");

    // GOAL: P4.400 -- `status` says on which screen an application is fullscreen, drops "nothing tells the
    //       daemon" once somebody does, and says when the wallpapers are stopped.
    // WHY-THIS-SHAPE: the report is made from this test's own connection, as the plugin makes it, for DP-3
    //       alone, and the two screens' blocks are read apart.
    // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again), in
    //       runStatus() (backend/wpxctl/main.cpp): the per-screen line printed whatever `fullscreen` says ->
    //       "... on DP-3 and not on HDMI-A-1" red; "nothing tells the daemon" printed whatever `reported` says
    //       -> "... no more than the choice ..." red; `stopped` printing nothing -> "... the wallpapers are
    //       stopped" red.
    const auto report = [&](bool covered) {
        session.client()->callMethod("SetOutputFullscreen").onInterface(wallpaperx::kDaemonInterface).withArguments(std::string("DP-3"), covered);
    };
    expectExit({"pause", "DP-3", "focused"}, 0);
    expectExit({"pause", "HDMI-A-1", "focused"}, 0);
    report(true);
    const Run covered = expectExit({"status"}, 0);
    const std::size_t dp3 = covered.out.find("DP-3 (monitor 0)");
    const std::size_t hdmi = covered.out.find("HDMI-A-1 (monitor 1)");
    const std::size_t said = covered.out.find("an application is fullscreen here");
    check(dp3 < hdmi && hdmi != std::string::npos && said > dp3 && said < hdmi &&
              covered.out.find("an application is fullscreen here", said + 1) == std::string::npos,
          "wpxctl status says an application is fullscreen on DP-3 and not on HDMI-A-1");
    check(fullscreenLine(covered) == "mute", ("wpxctl status says no more than the choice once somebody reports (\"" +
                                              fullscreenLine(covered) + "\")").c_str());
    expectExit({"fullscreen", "stop"}, 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    bool stopped = false;
    while (!stopped && std::chrono::steady_clock::now() < deadline) {
        stopped = session.status()["other_app_fullscreen"].value("stopped", false);
        if (!stopped) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!stopped) {
        harnessFailure("the daemon never reported the wallpapers stopped, so how status shows it was not graded");
    } else {
        const std::string line = fullscreenLine(expectExit({"status"}, 0));
        check(line == "stop, stopped now", ("wpxctl status says the wallpapers are stopped (\"" + line + "\")").c_str());
    }
    report(false);
    expectExit({"fullscreen", "pause"}, 0);
}

void otherAudio(Session& session) {
    if (session.client() == nullptr) return notVerified("wpxctl's other-audio choice", "the daemon did not start");
    const auto action = [&] {
        const json status = session.status();
        const auto found = status.find("other_app_audio");
        return found != status.end() && found->is_object() ? found->value("action", "") : std::string("(none)");
    };
    // GOAL: P4.416 -- `other-audio` takes each of the three short names, has the daemon hold that choice, and
    //       `status` then shows the same name, and that no sound server tells the daemon who plays where one is needed.
    // WHY-THIS-SHAPE: as the fullscreen phase: names written out. No sound server runs here. Mute being the default, a daemon starts
    //       with it in force until it knows whether another application plays, which status says too: that is waited out first.
    // CONTROL: control_batch.sh, 2026-12-13 (T48b), each alone, reverted (bytes restored, green again), --phase
    //       otherAudio, in backend/wpxctl/main.cpp: runOtherAudio() calling SetOtherAppFullscreen -> "wpxctl
    //       other-audio mute has the daemon hold mute ..." red; runStatus() naming the sound server under every
    //       choice -> "wpxctl status shows run for another application's audio ..." red. 2026-12-27 (T86): the second
    //       again, the same; and the sentence of before, that the daemon is not connected -> "... shows mute ..." red.
    // COVERAGE-ASSERT: three choices graded, as many as the shared table has.
    const auto started = std::chrono::steady_clock::now();
    while (session.status()["other_app_audio"].value("playing", true)) {
        if (std::chrono::steady_clock::now() - started > std::chrono::seconds(15)) {
            return harnessFailure("the daemon never let go of the mute it starts with, so how status words a choice was not graded");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const std::vector<std::pair<std::string, std::string>> choices = {{"mute", "mute"}, {"pause", "pause"}, {"run", "keep_running"}};
    for (const auto& [given, name] : choices) {
        expectExit({"other-audio", given}, 0);
        const std::string held = action();
        check(held == name, std::format("wpxctl other-audio {} has the daemon hold {} (it holds {})", given, name, held).c_str());
        const std::string line = otherAudioLine(expectExit({"status"}, 0));
        check(line == given + (given == "run" ? "" : ", but the sound server does not tell the daemon whether one does"),
              std::format("wpxctl status shows {} for another application's audio (\"{}\")", given, line).c_str());
    }
    check(choices.size() == std::size(wallpaperx::kOtherAudioActions), "every other-audio choice of the shared table is graded");

    // GOAL: P4.416 -- any other word is refused (exit 2) with the three names, and nothing is sent: the daemon's own
    //       name for a choice, another letter case, a choice only the fullscreen setting has, none and two.
    // CONTROL: control_batch.sh, 2026-12-13 (T48b), each alone, reverted (bytes restored, green again), --phase
    //       otherAudio, in runChoice() (backend/wpxctl/main.cpp, both again T50b): the daemon's names taken too -> "a refused
    //       other-audio choice sends nothing" red; the refusal listing them -> "... is refused with the three
    //       names" red.
    expectExit({"other-audio", "mute"}, 0);
    for (const char* wrong : {"keep_running", "Pause", "stop", ""}) {
        const Run refusal = expectExit({"other-audio", wrong}, 2);
        expectText(refusal, false, "run, mute or pause", std::format("\"{}\" is refused with the three names", wrong));
    }
    expectExit({"other-audio"}, 2);
    expectExit({"other-audio", "pause", "DP-3"}, 2);
    check(action() == "mute", "a refused other-audio choice sends nothing");
    expectExit({"other-audio", "run"}, 0);
}

std::string batteryLine(const Run& run) { return lineAfter(run, "While on battery: "); }

void onBattery(Session& session) {
    if (session.client() == nullptr) return notVerified("wpxctl's battery choice", "the daemon did not start");
    const auto action = [&] {
        const json status = session.status();
        const auto found = status.find("on_battery");
        return found != status.end() && found->is_object() ? found->value("action", "") : std::string("(none)");
    };
    // GOAL: P4.443 -- `battery` takes each of the two short names, has the daemon hold that choice, and `status`
    //       then shows the same name, and that UPower does not tell the daemon where it is asked.
    // WHY-THIS-SHAPE: as the other-audio phase: names written out, the default (pause) last. The entry's system bus
    //       is a dead address, so UPower never answers here and Pause shows the "does not tell" words.
    // CONTROL: control_batch.sh 2026-12-14 (T51b), NVIDIA, --phase onBattery, each alone, held red and restored
    //       green, in backend/wpxctl/main.cpp: runBattery() calling SetOtherAppAudio -> "wpxctl battery run has the
    //       daemon hold keep_running" red; runStatus() printing the UPower words under every choice -> "wpxctl
    //       status shows run while on battery" red.
    // COVERAGE-ASSERT: two choices graded, as many as the shared table has.
    const std::vector<std::pair<std::string, std::string>> choices = {{"run", "keep_running"}, {"pause", "pause"}};
    for (const auto& [given, name] : choices) {
        expectExit({"battery", given}, 0);
        const std::string held = action();
        check(held == name, std::format("wpxctl battery {} has the daemon hold {} (it holds {})", given, name, held).c_str());
        const std::string line = batteryLine(expectExit({"status"}, 0));
        check(line == given + (given == "run" ? "" : ", but UPower does not tell the daemon"),
              std::format("wpxctl status shows {} while on battery (\"{}\")", given, line).c_str());
    }
    check(choices.size() == std::size(wallpaperx::kBatteryActions), "every battery choice of the shared table is graded");

    // GOAL: P4.443 -- any other word is refused (exit 2) with the two names, and nothing is sent: the daemon's own
    //       name for a choice, another letter case, a choice only another setting has, none and two.
    // CONTROL: control_batch.sh 2026-12-14 (T51b), NVIDIA, --phase onBattery, each alone, held red and restored
    //       green, in runChoice() (backend/wpxctl/main.cpp): the daemon's names taken too -> "a refused battery
    //       choice sends nothing" red; the refusal listing the daemon's names -> "... is refused with the two
    //       names" red.
    for (const char* wrong : {"keep_running", "Pause", "mute", ""}) {
        const Run refusal = expectExit({"battery", wrong}, 2);
        expectText(refusal, false, "run or pause", std::format("\"{}\" is refused with the two names", wrong));
    }
    expectExit({"battery"}, 2);
    expectExit({"battery", "run", "DP-3"}, 2);
    check(action() == "pause", "a refused battery choice sends nothing");
}

void displayAsleep(Session& session, const fs::path& root) {
    if (session.client() == nullptr) return notVerified("wpxctl's display-asleep choice", "the daemon did not start");
    const auto setting = [&] { return session.status().value("display_asleep", json::object()); };
    const auto line = [&] { return lineAfter(expectExit({"status"}, 0), "While a display is asleep: "); };
    // GOAL: P4.471 -- `display-asleep` has the daemon hold each choice, and `status` then shows it.
    // WHY-THIS-SHAPE: the default (stop) last, so each is seen set and not only left.
    // CONTROL: control_batch.sh 2026-12-16 (T56a), NVIDIA, --phase displayAsleep, restored green: runDisplayAsleep()
    //       (backend/wpxctl/main.cpp) calling SetOnBattery -> "FAIL: wpxctl display-asleep pause is held by the daemon".
    // COVERAGE-ASSERT: two choices graded, as many as the shared table has.
    const std::vector<std::string> choices = {"pause", "stop"};
    for (const std::string& given : choices) {
        expectExit({"display-asleep", given}, 0);
        const std::string held = setting().value("action", ""), shown = line();
        check(held == given && shown == given + ", but nothing tells the daemon when one is",
              std::format("wpxctl display-asleep {} is held by the daemon and shown ({}, \"{}\")", given, held, shown).c_str());
    }
    check(choices.size() == std::size(wallpaperx::kDisplayAsleepActions), "every display-asleep choice of the shared table is graded");

    // GOAL: P4.471 -- while every display sleeps, `set` sets the wallpaper and says why it is not drawn.
    // GOAL: P4.470 -- the daemon drops what a connection said once it has gone and the next speaks: else a plasmashell
    //       that died with the displays asleep would keep every wallpaper stopped for good.
    // WHY-THIS-SHAPE: the reporters are connections of their own, as plasmashell's is. The stop outlasts the first
    //       one, so only the second one's word can end it.
    // CONTROL: control_batch.sh 2026-12-16 (T56a), NVIDIA, --phase displayAsleep, each alone, each restored green, in
    //       backend/wpxctl/main.cpp unless named: runStatus() never saying "stopped now" -> "FAIL: wpxctl status says the
    //       wallpapers are stopped for the sleep"; runSet() not looking at the sleep -> "FAIL: wpxctl set says why nothing is
    //       drawn"; backend/daemon/dbus_service.cpp forgetClient() not calling forgetOutputsAsleep() -> "FAIL: the next
    //       connection's word that the displays are on ends the stop".
    struct Reporter {
        std::unique_ptr<sdbus::IConnection> bus = sdbus::createSessionBusConnection();
        std::unique_ptr<sdbus::IProxy> proxy = sdbus::createProxy(*bus, sdbus::ServiceName{wallpaperx::kDaemonBusName},
                                                                 sdbus::ObjectPath{wallpaperx::kDaemonObjectPath});
        void says(bool asleep) {
            const std::map<std::string, bool> displays{{"DP-3", asleep}, {"HDMI-A-1", asleep}};
            proxy->callMethod("SetOutputsAsleep").onInterface(wallpaperx::kDaemonInterface).withArguments(displays);
        }
    };
    const auto awaitStopped = [&](bool want) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (setting().value("stopped", !want) != want) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return true;
    };
    const std::string png = wallpaperx::testing::writeSolidPng((root / "asleep.png").string(), 8, 8, {0, 0, 255, 255});
    expectExit({"set", "DP-3", png}, 0);
    expectExit({"set", "HDMI-A-1", png}, 0);
    auto reporter = std::make_unique<Reporter>();
    reporter->says(true);
    if (!awaitStopped(true)) return check(false, "both displays reported asleep over the bus stop the wallpapers");
    const std::string shown = line();
    check(shown == "stop, stopped now", ("wpxctl status says the wallpapers are stopped for the sleep (\"" + shown + "\")").c_str());
    const std::string why = "It is drawn once a display is reported awake: the wallpapers are stopped until then.";
    expectText(expectExit({"set", "DP-3", png}, 0), true, why, "wpxctl set says why nothing is drawn while the displays sleep");
    reporter = std::make_unique<Reporter>();
    reporter->says(false);
    check(awaitStopped(false), "the next connection's word that the displays are on ends the stop");
}

std::string compressLine(const Run& run) { return lineAfter(run, "Wallpaper Engine scenes' pictures compressed: "); }

void compression(Session& session) {
    if (session.client() == nullptr) return notVerified("wpxctl's picture compression", "the daemon did not start");
    const auto action = [&] {
        const json status = session.status();
        const auto found = status.find("picture_compression");
        return found != status.end() && found->is_object() ? found->value("action", "") : std::string("(none)");
    };
    // GOAL: P4.452 -- `compress on` and `compress off` have the daemon hold that choice, which GetStatus tells, and `status` then
    //       shows it; any other word is refused (exit 2) with the two, and nothing is sent.
    // WHY-THIS-SHAPE: as the battery phase; on, the default, last, so it is seen set and not only left.
    // CONTROL: control_batch.sh 2026-12-15 (T52c), each alone, restored green, --phase compression; in backend/wpxctl/main.cpp:
    //       runCompress() calling SetOtherAppAudio (c_other) -> "wpxctl compress off has the daemon hold it ..."; runStatus() showing on
    //       for any (c_shown) -> "wpxctl status shows off ..."; in runChoice(), the refusal without the words (c_words) -> "compress
    //       "Off" is refused with the two words", and off sent before refusing (c_sends) -> "a refused picture compression sends
    //       nothing". backend/daemon/dbus_service.cpp getStatus() telling the post-processing (c_status) -> "wpxctl compress on has
    //       the daemon hold it ..." red.
    // COVERAGE-ASSERT: two choices graded, as many as the shared table has.
    const std::vector<std::string> choices = {"off", "on"};
    for (const std::string& given : choices) {
        expectExit({"compress", given}, 0);
        const std::string held = action();
        check(held == given, std::format("wpxctl compress {} has the daemon hold it (it holds {})", given, held).c_str());
        const std::string line = compressLine(expectExit({"status"}, 0));
        check(line == given, std::format("wpxctl status shows {} for picture compression (\"{}\")", given, line).c_str());
    }
    check(choices.size() == std::size(wallpaperx::kPictureCompressions), "every picture compression of the shared table is graded");
    for (const char* wrong : {"Off", "yes", ""}) {
        expectText(expectExit({"compress", wrong}, 2), false, "off or on", std::format("compress \"{}\" is refused with the two words", wrong));
    }
    expectExit({"compress"}, 2);
    check(action() == "on", "a refused picture compression sends nothing");
}

void media(Session& session) {
    if (session.client() == nullptr) return notVerified("wpxctl's music in scenes", "the daemon did not start");
    const auto action = [&] {
        const json status = session.status();
        const auto found = status.find("media_integration");
        return found != status.end() && found->is_object() ? found->value("action", "") : std::string("(none)");
    };
    // GOAL: P4.475 -- `media off` and `media on` have the daemon hold that choice, and `status` then shows it; any other word is
    //       refused with the two, and nothing is sent.
    // WHY-THIS-SHAPE: as the compression phase; on, the default, last, so it is seen set and not only left.
    // CONTROL: control_batch.sh 2026-12-16 (T60a), each alone, restored green, --phase media, backend/wpxctl/main.cpp:
    //       runMedia() calling SetPictureCompression (w_other) -> "FAIL: wpxctl media off has the daemon hold it ...";
    //       runStatus() showing on for any (w_shown) -> "FAIL: wpxctl status shows off ..."; runChoice()'s refusal without the
    //       words (w_words) -> "FAIL: media "Off" is refused with the two words", and off sent before it (w_sends) -> "FAIL: a
    //       refused choice for the music playing sends nothing".
    const std::vector<std::string> choices = {"off", "on"};
    for (const std::string& given : choices) {
        expectExit({"media", given}, 0);
        const std::string held = action();
        check(held == given, std::format("wpxctl media {} has the daemon hold it (it holds {})", given, held).c_str());
        const std::string line = lineAfter(expectExit({"status"}, 0), "Wallpaper Engine scenes show the music playing: ");
        check(line == given, std::format("wpxctl status shows {} for the music playing (\"{}\")", given, line).c_str());
    }
    check(choices.size() == std::size(wallpaperx::kMediaIntegrations), "every choice for the music playing of the shared table is graded");
    expectText(expectExit({"media", "Off"}, 2), false, "off or on", "media \"Off\" is refused with the two words");
    check(action() == "on", "a refused choice for the music playing sends nothing");
}

std::string scenesLine(const Run& run) { return lineAfter(run, "Wallpaper Engine scenes: "); }

void sceneQuality(Session& session) {
    if (session.client() == nullptr) return notVerified("wpxctl's settings for scenes", "the daemon did not start");
    // What the daemon holds: post-processing, textures, the frame rate of every screen.
    const auto held = [&] {
        const json status = session.status();
        const auto action = [&](const char* key) {
            const auto found = status.find(key);
            return found != status.end() && found->is_object() ? found->value("action", "") : std::string("(none)");
        };
        const auto rate = status.find("frame_rate");
        return std::format("{} {} {}", action("post_processing"), action("texture_resolution"),
                           rate != status.end() && rate->is_object() ? rate->value("rate", json()).dump() : "(none)");
    };
    // GOAL: P4.434 -- `post-processing`, `textures` and `preset` take each of their names, have the daemon hold what that
    //       name stands for and nothing else changed, and `status` then shows the two settings and the preset they come to.
    // WHY-THIS-SHAPE: as the fullscreen phase: every name and value written out. Each line of the table is compared whole
    //       with all three settings, so one sent as another, or a preset that also sets the textures, shows. None of the
    //       three is at its default when the table ends on it, and "quality", the default, follows another choice.
    // CONTROL: control_batch.sh, T50b, each restored green, --phase sceneQuality, backend/wpxctl/main.cpp: runChoice()
    //       sending the table's second name for every choice (ctl-one-choice) -> "FAIL: wpxctl textures quality has the daemon
    //       hold ..."; runPreset() always sending low (ctl-one-preset) -> "FAIL: wpxctl preset medium has the daemon hold ...";
    //       runStatus() finding the preset by the frame rate alone (ctl-status-preset) -> "FAIL: wpxctl status after textures
    //       quality: ...". T50c: runChoice() sending nothing for "quality" (ctl-quality-unsent) -> "FAIL: wpxctl textures quality has
    //       the daemon hold ...".
    // COVERAGE-ASSERT: as many choices graded as the shared tables have.
    struct Row {
        const char* command;
        const char* given;
        const char* holds;
        const char* shows;
    };
    const Row rows[] = {
        {"textures", "auto", "ultra automatic 25", "post-processing ultra, textures auto, preset none"},
        {"textures", "quality", "ultra high_quality 25", "post-processing ultra, textures quality, preset none"},
        {"textures", "performance", "ultra high_performance 25", "post-processing ultra, textures performance, preset none"},
        {"post-processing", "disabled", "disabled high_performance 25", "post-processing disabled, textures performance, preset none"},
        {"post-processing", "ultra", "ultra high_performance 25", "post-processing ultra, textures performance, preset none"},
        {"post-processing", "enabled", "enabled high_performance 25", "post-processing enabled, textures performance, preset high"},
        {"preset", "low", "disabled high_performance 15", "post-processing disabled, textures performance, preset low"},
        {"preset", "medium", "enabled high_performance 15", "post-processing enabled, textures performance, preset medium"},
        {"preset", "ultra", "ultra high_performance 30", "post-processing ultra, textures performance, preset ultra"},
        {"preset", "high", "enabled high_performance 25", "post-processing enabled, textures performance, preset high"},
    };
    expectExit({"fps", "25"}, 0);
    for (const Row& row : rows) {
        expectExit({row.command, row.given}, 0);
        const std::string now = held();
        check(now == row.holds, std::format("wpxctl {} {} has the daemon hold \"{}\" (it holds \"{}\")", row.command, row.given, row.holds, now).c_str());
        const std::string line = scenesLine(expectExit({"status"}, 0));
        check(line == row.shows, std::format("wpxctl status after {} {}: \"{}\"", row.command, row.given, line).c_str());
    }
    check(std::size(rows) == std::size(wallpaperx::kTextureResolutions) + std::size(wallpaperx::kPostProcessing) + std::size(wallpaperx::kPresets),
          "every choice for scenes of the shared tables is graded");

    // GOAL: P4.434 -- any other word is refused by each (exit 2) with its names, and nothing is sent.
    // CONTROL: as above: the daemon's names taken too (ctl-long-names) -> "FAIL: wpxctl textures high_quality exits 2 ..."; the
    //       refusal listing them (ctl-refusal-names) -> "FAIL: wpxctl textures "Auto" is refused with the names it takes"; a
    //       preset's naming none (ctl-preset-refusal) -> "FAIL: wpxctl preset "Low" is refused with ..."; an unknown preset
    //       sent as low before it is refused (ctl-preset-unchecked) -> "FAIL: a word refused sends nothing ...".
    struct Refusal {
        const char* command;
        const char* names;
        std::vector<const char*> wrong;
    };
    const Refusal refusals[] = {{"textures", "quality, performance or auto", {"high_quality", "Auto", ""}},
                                {"post-processing", "disabled, enabled or ultra", {"off", "Ultra", ""}},
                                {"preset", "low, medium, high or ultra", {"Low", "none", ""}}};
    const std::string before = held();
    for (const Refusal& refusal : refusals) {
        for (const char* word : refusal.wrong) {
            const Run run = expectExit({refusal.command, word}, 2);
            expectText(run, false, refusal.names, std::format("wpxctl {} \"{}\" is refused with the names it takes", refusal.command, word));
        }
        expectExit({refusal.command}, 2);
    }
    const std::string after = held();
    check(after == before, std::format("a word refused sends nothing (\"{}\", then \"{}\")", before, after).c_str());
}

void refused(Session& session, const fs::path& root) {
    if (session.client() == nullptr) return notVerified("wpxctl's refusals", "the daemon did not start");
    // GOAL: S17.2 -- a daemon refusal exits 1 and prints the daemon's error name and message; an
    //       unknown connector exits 2 naming it, before any call.
    // CONTROL: backend/wpxctl/main.cpp, each through control_batch, 2026-11-07: daemonFailed()'s
    //       ` (" + name + ")` dropped -> red, "FAIL: a daemon refusal prints the error's name";
    //       resolveScreen()'s fail(kUsage, ...) made kRefused -> red, "FAIL: wpxctl set NOPE-1
    //       .../unnamed.png exits 2 (got 1)".
    Run run = expectExit({"pause", "40", "play"}, 1);
    expectText(run, false, "org.freedesktop.DBus.Error.InvalidArgs", "a daemon refusal prints the error's name");
    expectText(run, false, "The daemon refused SetMonitorPause: ", "a daemon refusal prints the method it refused");
    const std::string png = wallpaperx::testing::writeSolidPng((root / "unnamed.png").string(), 8, 8, {9, 9, 9, 255});
    Run unknown = expectExit({"set", "NOPE-1", png}, 2);
    expectText(unknown, false, "knows no screen named NOPE-1", "an unknown connector is a usage error naming it");
}

// Owns org.kde.plasmashell on the private bus, records each script and answers as told.
class ShellStandIn {
public:
    ShellStandIn() {
        m_connection = sdbus::createBusConnection(sdbus::ServiceName{"org.kde.plasmashell"});
        m_object = sdbus::createObject(*m_connection, sdbus::ObjectPath{"/PlasmaShell"});
        m_object
            ->addVTable(sdbus::registerMethod("evaluateScript")
                            .implementedAs([this](const std::string& script) -> std::string {
                                std::lock_guard<std::mutex> lock(m_mutex);
                                m_scripts.push_back(script);
                                if (!m_errorName.empty()) throw sdbus::Error(sdbus::Error::Name{m_errorName}, m_answer);
                                return m_answer;
                            })
                            .withInputParamNames("script")
                            .withOutputParamNames("output"))
            .forInterface("org.kde.PlasmaShell");
        m_connection->enterEventLoopAsync();
    }

    ~ShellStandIn() {
        m_object.reset();
        m_connection->leaveEventLoop();
    }

    void answer(std::string printed) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_errorName.clear();
        m_answer = std::move(printed);
    }

    void refuse(std::string name, std::string message) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_errorName = std::move(name);
        m_answer = std::move(message);
    }

    std::vector<std::string> scripts() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_scripts;
    }

private:
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_object;
    std::mutex m_mutex;
    std::vector<std::string> m_scripts;
    std::string m_errorName;
    std::string m_answer;
};

// The activation script as written out by hand, `connector` already a JavaScript string literal: an
// expectation that does not come from shared/plasma_activation.h, which builds what wpxctl sends.
std::string expectedScript(const std::string& connector) {
    return "(function () {\n"
           "    var connector = " + connector + ";\n" + R"js(    function fail(why) { throw new Error("[wallpaperx]" + why + "[/wallpaperx]"); }
    if (!("WallpaperX" in knownWallpaperPlugins()))
        fail("The WallpaperX wallpaper plugin is not installed for Plasma");
    if (typeof screenForConnector !== "function")
        fail("This Plasma cannot find a screen by its connector name");
    var screen = screenForConnector(connector);
    if (typeof screen !== "number" || screen < 0)
        fail("Plasma shows no desktop of its own on " + connector);
    var all = desktops();
    var switched = 0;
    for (var i = 0; i < all.length; ++i) {
        var d = all[i];
        var on = d.screen >= 0 ? d.screen : parseInt(d.readConfig("lastScreen", -1), 10);
        if (on !== screen)
            continue;
        d.wallpaperPlugin = "com.wallpaperx.wallpaper";
        ++switched;
    }
    if (switched === 0)
        fail("Plasma has no desktop on " + connector + " yet");
    print("wallpaperx-switched=" + switched);
})();
)js";
}

void activate(Session& session) {
    // GOAL: S17.8 -- with no org.kde.plasmashell on the bus, `activate` exits 3 saying plasmashell is
    //       not running.
    // CONTROL: backend/wpxctl/main.cpp runActivate(), the unreachable() branch made kRefused
    //       (control_batch, 2026-11-07) -> red, "FAIL: wpxctl activate DP-3 exits 3 (got 1)".
    Run absent = expectExit({"activate", "DP-3"}, 3);
    expectText(absent, false, "plasmashell) is not running", "wpxctl activate without plasmashell exits 3 saying so");

    ShellStandIn shell;
    shell.answer("wallpaperx-switched=2");
    // GOAL: S17.8, S17.9 -- `activate DP-3` sends evaluateScript with exactly the activation script for
    //       DP-3, and reports the count Plasma printed; a connector outside printable ASCII, or holding
    //       a quote, reaches the script escaped by UTF-16 code unit.
    // WHY-THIS-SHAPE: the stand-in records the bytes on the wire and they are compared whole with a
    //       script written out in this file, not with plasmaActivationScript(): an expectation built
    //       by the code under test changes with it and cannot catch a fault in it.
    // CONTROL: backend/wpxctl/main.cpp runActivate(), the script sent made `plasmaActivationScript(wide)
    //       + "\n"` (control_batch, 2026-11-10) -> red, "FAIL: wpxctl activate DP-3 sends the activation
    //       script for DP-3". No break inside shared/plasma_activation.h has been run against it.
    Run named = expectExit({"activate", "DP-3"}, 0);
    expectText(named, true, "2 desktops on DP-3", "wpxctl activate reports the desktops Plasma switched");
    std::vector<std::string> scripts = shell.scripts();
    check(scripts.size() == 1 && scripts.back() == expectedScript("\"DP-3\""),
          "wpxctl activate DP-3 sends the activation script for DP-3");
    expectExit({"activate", "\xC3\x89\"x"}, 0);
    scripts = shell.scripts();
    // É as its UTF-16 escape, then the quote escaped: split so nothing reads it as a C++ escape.
    check(scripts.size() == 2 && scripts.back() == expectedScript("\"\\" "u00c9\\\"x\""),
          "wpxctl activate escapes a connector's non-ASCII letters and quotes");

    // GOAL: S17.7, S17.8 -- `activate <number>` activates the connector the daemon binds to that
    //       monitor, as it was set (outputs_literal), and a monitor with no connector is a usage error.
    // CONTROL: backend/wpxctl/main.cpp runActivate(), `connector = std::move(*named);` deleted
    //       (control_batch, 2026-11-10) -> red, "FAIL: wpxctl activate 1 activates the connector the
    //       daemon binds to monitor 1".
    if (session.client() == nullptr) {
        notVerified("wpxctl activate by monitor number", "the daemon did not start");
    } else {
        expectExit({"activate", "1"}, 0);
        scripts = shell.scripts();
        check(!scripts.empty() && scripts.back() == expectedScript("\"HDMI-A-1\""),
              "wpxctl activate 1 activates the connector the daemon binds to monitor 1");
        expectExit({"activate", "7"}, 2);
    }

    // GOAL: S17.8 -- each Plasma failure maps to its exit and sentence: the script's own thrown
    //       sentence (exit 1, the sentence alone), a reply not confirming the switch (exit 1), no answer
    //       (exit 3), and a shell that takes no desktop scripts (exit 1).
    // CONTROL: each through control_batch, 2026-11-07: shared/plasma_activation.h
    //       plasmaActivationFailure() returning std::nullopt at once -> red, "FAIL: a script's own
    //       failure is printed"; plasmaActivationSwitched()'s final `return 0;` made `return 1;` ->
    //       red, "FAIL: wpxctl activate DP-3 exits 1 (got 0)"; backend/wpxctl/main.cpp runActivate(),
    //       the noAnswer() branch made kRefused -> red, "FAIL: wpxctl activate DP-3 with no answer
    //       exits 3"; the UnknownMethod branch deleted -> red, "FAIL: a shell without desktop scripts
    //       is named as such".
    shell.refuse("org.freedesktop.DBus.Error.Failed",
                 "Error: [wallpaperx]Plasma shows no desktop of its own on DP-3[/wallpaperx] at line 9");
    Run thrown = expectExit({"activate", "DP-3"}, 1);
    expectText(thrown, false, "wpxctl: Plasma shows no desktop of its own on DP-3.\n", "a script's own failure is printed");
    shell.answer("");
    Run silent = expectExit({"activate", "DP-3"}, 1);
    expectText(silent, false, "did not say it had", "a reply that does not confirm the switch is a failure");
    shell.refuse("org.freedesktop.DBus.Error.NoReply", "no reply");
    Run quiet = wpxctl({"activate", "DP-3"});
    check(quiet.status == 3, "wpxctl activate DP-3 with no answer exits 3");
    expectText(quiet, false, "did not answer", "wpxctl activate with no answer says the shell did not answer");
    shell.refuse("org.freedesktop.DBus.Error.UnknownMethod", "No such method");
    Run foreign = expectExit({"activate", "DP-3"}, 1);
    expectText(foreign, false, "does not take Plasma's desktop scripts", "a shell without desktop scripts is named as such");
}

// Owns the daemon's name on the private bus in its place: GetStatus names DP-3 as monitor 0, and
// SetWallpaperWithProperties announces the given pictures on that monitor, then replies with
// `accepted` -- or with nothing, as a daemon older than the frame number does.
class DaemonStandIn {
public:
    // `settings` is more of GetStatus's object, a comma before each key.
    DaemonStandIn(std::optional<uint64_t> accepted, std::vector<uint64_t> announced, const std::string& settings = {})
        : m_accepted(accepted), m_announced(std::move(announced)) {
        m_connection = sdbus::createBusConnection(sdbus::ServiceName{wallpaperx::kDaemonBusName});
        m_object = sdbus::createObject(*m_connection, sdbus::ObjectPath{wallpaperx::kDaemonObjectPath});
        auto status = sdbus::registerMethod("GetStatus")
                          .implementedAs([settings] {
                              return R"({"outputs": {"DP-3": 0}, "outputs_literal": {"DP-3": 0}, "wallpapers": {})" + settings + "}";
                          })
                          .withOutputParamNames("status");
        auto frame = sdbus::registerSignal("FrameReady").withParameters<int32_t, uint64_t>("monitor_id", "frame_generation");
        using Wire = std::map<std::string, sdbus::Variant>;
        if (m_accepted) {
            auto set = sdbus::registerMethod("SetWallpaperWithProperties")
                           .implementedAs([this](const std::string&, const std::string&, int32_t monitor, const Wire&) {
                               announce(monitor);
                               return *m_accepted;
                           });
            m_object->addVTable(std::move(status), std::move(frame), std::move(set)).forInterface(wallpaperx::kDaemonInterface);
        } else {
            auto set = sdbus::registerMethod("SetWallpaperWithProperties")
                           .implementedAs([this](const std::string&, const std::string&, int32_t monitor, const Wire&) {
                               announce(monitor);
                           });
            m_object->addVTable(std::move(status), std::move(frame), std::move(set)).forInterface(wallpaperx::kDaemonInterface);
        }
        m_connection->enterEventLoopAsync();
    }

    ~DaemonStandIn() {
        m_object.reset();
        m_connection->leaveEventLoop();
    }

    int calls() const { return m_calls.load(); }

private:
    void announce(int32_t monitor) {
        ++m_calls;
        for (const uint64_t picture : m_announced) {
            m_object->emitSignal("FrameReady").onInterface(wallpaperx::kDaemonInterface).withArguments(monitor, picture);
        }
    }

    std::optional<uint64_t> m_accepted;
    std::vector<uint64_t> m_announced;
    std::atomic<int> m_calls{0};
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_object;
};

void waitStandIn(NameWatcher& names, const fs::path& root) {
    const std::string png = wallpaperx::testing::writeSolidPng((root / "standin.png").string(), 8, 8, {3, 3, 3, 255});
    // wpxctl's `set DP-3 <png> --wait --timeout 1` against a stand-in; nothing, with a harness fault, when
    // the stand-in was not reached or its announcements did not go out.
    const auto against = [&](std::optional<uint64_t> accepted, std::vector<uint64_t> announced,
                             const std::string& what) -> std::optional<Run> {
        std::unique_ptr<DaemonStandIn> standIn;
        wallpaperx::testing::FrameReadyLog log;
        std::unique_ptr<sdbus::IProxy> listener;
        try {
            standIn = std::make_unique<DaemonStandIn>(accepted, announced);
            listener = wallpaperx::testing::subscribeFrameReady(log);
        } catch (const std::exception& e) {
            harnessFailure(what + ": the stand-in daemon could not take the daemon's name: " + e.what());
            return std::nullopt;
        }
        Run run = wpxctl({"set", "DP-3", png, "--wait", "--timeout", "1"});
        const bool heard = announced.empty() || log.wait(0, announced.back());
        const int calls = standIn->calls();
        listener.reset();
        standIn.reset();
        if (!names.waitFor(false)) harnessFailure("the stand-in daemon's name is still owned after it was stopped");
        if (calls != 1 || !heard) {
            harnessFailure(what + ": the stand-in got " + std::to_string(calls) + " SetWallpaperWithProperties call(s)" +
                           (heard ? "" : " and its announcements were not heard on the bus"));
            std::fprintf(stderr, "  stdout: %s\n  stderr: %s\n", run.out.c_str(), run.err.c_str());
            return std::nullopt;
        }
        return run;
    };

    // GOAL: S17.17 -- `set --wait` waits for a picture numbered above exactly the reply's frame number:
    //       pictures at and below it, announced before the reply, never satisfy it, and one above it does.
    // WHY-THIS-SHAPE: a stand-in, because the real daemon offers no way to re-announce an older picture
    //       on demand (S17.11); its announcements are checked heard on the bus, so the exit 4 cannot come
    //       from a stand-in that announced nothing.
    // CONTROL: backend/wpxctl/main.cpp FrameWatch::wait(), each through control_batch, 2026-11-10:
    //       `> accepted` made `>=` -> red, "FAIL: pictures at or below the reply's frame number do not
    //       end set --wait (exit 0, want 4)"; made `> accepted + 1` -> red, "FAIL: a picture above the
    //       reply's frame number ends set --wait (exit 4, want 0)".
    if (const auto held = against(7, {6, 7}, "pictures 6 and 7, reply 7")) {
        check(held->status == 4, ("pictures at or below the reply's frame number do not end set --wait (exit " +
                                  std::to_string(held->status) + ", want 4)").c_str());
        if (held->status != 4) std::fprintf(stderr, "  stdout: %s\n  stderr: %s\n", held->out.c_str(), held->err.c_str());
        expectText(*held, false, "No picture was drawn on DP-3", "set --wait not satisfied says no picture was drawn");
    }
    if (const auto drawn = against(7, {7, 8}, "pictures 7 and 8, reply 7")) {
        check(drawn->status == 0, ("a picture above the reply's frame number ends set --wait (exit " +
                                   std::to_string(drawn->status) + ", want 0)").c_str());
        expectText(*drawn, true, "Drawn on DP-3 (monitor 0): picture 8.", "set --wait reports the picture above the reply's number");
    }

    // GOAL: S17.18 -- against a daemon whose reply carries no frame number, `set --wait` exits 4 with
    //       the sentence that the wallpaper was applied but its drawing cannot be reported.
    // CONTROL: backend/wpxctl/main.cpp runSet(), the no-number branch's `fail(kTimedOut, ...)` made
    //       `kRefused` (control_batch, 2026-11-10) -> red, "FAIL: set --wait against a reply with no
    //       frame number exits 4 (got 1)".
    if (const auto older = against(std::nullopt, {}, "a reply with no frame number")) {
        check(older->status == 4, ("set --wait against a reply with no frame number exits 4 (got " +
                                   std::to_string(older->status) + ")").c_str());
        expectText(*older, true, "Set " + png, "set --wait against an older daemon says the wallpaper was set");
        expectText(*older, false, "The wallpaper was applied, but this daemon cannot report when it is drawn",
                   "set --wait against an older daemon says why it cannot wait");
    }
}

void statusWords(NameWatcher& names) {
    // GOAL: P4.416 -- `status` words both settings for what is in force, for nobody to tell the daemon, and for an
    //       action this wpxctl does not know, be it a new name, none, or no text; and says nothing of a setting the
    //       daemon does not have.
    // WHY-THIS-SHAPE: a stand-in daemon, since the real one reports no action it does not know and hears no other
    //       application's audio here. Each line is compared whole, so a word too many shows.
    // CONTROL: control_batch.sh, 2026-12-13 (T48b), each alone, reverted (bytes restored, green again), --phase
    //       statusWords, in backend/wpxctl/main.cpp: runStatus() printing nothing for `playing`, and for `stopped`
    //       -> "... on other audio, in force" and "... on fullscreen applications, in force" red; nobody telling the
    //       daemon printed whatever `reported` says, for each setting -> the "not in force" lines red; actionIn()
    //       taking an unknown action for the first one -> "..., a new action" red, and a missing one or one that is
    //       no text -> "..., no action" red; the audio line printed for a daemon without the setting -> "..., a
    //       daemon older than both settings" red. 2026-12-27 (T86): the audio's of whatever `reported` says again, the same; and
    //       the sentence of before, that the daemon is not connected -> "... on other audio, nobody to tell the daemon" red.
    struct Row {
        const char* what;
        const char* fullscreen;  // the setting's object; null for a daemon without it
        const char* fullscreenSays;
        const char* audio;
        const char* audioSays;
    };
    const char* const kUnknown = "not known to this wpxctl";
    const Row rows[] = {
        {"in force", R"({"action": "stop", "reported": true, "stopped": true})", "stop, stopped now",
         R"({"action": "pause", "reported": true, "playing": true})", "pause, in force now"},
        {"not in force", R"({"action": "pause_all", "reported": true, "stopped": false})", "pause-all",
         R"({"action": "mute", "reported": true, "playing": false})", "mute"},
        {"nobody to tell the daemon", R"({"action": "mute", "reported": false, "stopped": false})",
         "mute, but nothing tells the daemon when one is", R"({"action": "pause", "reported": false, "playing": false})",
         "pause, but the sound server does not tell the daemon whether one does"},
        {"a new action", R"({"action": "dim", "reported": true, "stopped": false})", kUnknown,
         R"({"action": "dim", "reported": true, "playing": false})", kUnknown},
        {"no action", R"({"reported": true, "stopped": false})", kUnknown, R"({"reported": true, "playing": false})", kUnknown},
        {"an action that is no text", R"({"action": 3, "reported": true, "stopped": false})", kUnknown,
         R"({"action": null, "reported": true, "playing": false})", kUnknown},
        {"a daemon older than both settings", nullptr, "", nullptr, ""},
    };
    for (const Row& row : rows) {
        std::string settings;
        if (row.fullscreen != nullptr) settings += std::string(R"(, "other_app_fullscreen": )") + row.fullscreen;
        if (row.audio != nullptr) settings += std::string(R"(, "other_app_audio": )") + row.audio;
        std::unique_ptr<DaemonStandIn> standIn;
        try {
            standIn = std::make_unique<DaemonStandIn>(std::nullopt, std::vector<uint64_t>{}, settings);
        } catch (const std::exception& e) {
            return harnessFailure(std::string("the stand-in daemon could not take the daemon's name: ") + e.what());
        }
        const Run run = expectExit({"status"}, 0);
        standIn.reset();
        if (!names.waitFor(false)) return harnessFailure("the stand-in daemon's name is still owned after it was stopped");
        check(fullscreenLine(run) == row.fullscreenSays,
              std::format("wpxctl status on fullscreen applications, {}: \"{}\"", row.what, fullscreenLine(run)).c_str());
        check(otherAudioLine(run) == row.audioSays,
              std::format("wpxctl status on other audio, {}: \"{}\"", row.what, otherAudioLine(run)).c_str());
    }
}

// GOAL: P4.434 -- `status` says "not known" of a choice this wpxctl does not know, and then names no preset; and nothing of
//       scenes for a daemon that has neither setting.
// WHY-THIS-SHAPE: a stand-in daemon, as the real one reports no such choice; each line compared whole.
// CONTROL: control_batch.sh, T50b, each restored green, --phase sceneQualityWords, backend/wpxctl/main.cpp runStatus(): an unknown
//       post-processing worded as ultra (ctl-unknown-glow), an unknown resolution as auto (ctl-unknown-textures), the line
//       printed whatever the daemon has (ctl-older-daemon) -> each the FAIL line of its own row.
void sceneQualityWords(NameWatcher& names) {
    struct Row {
        const char* what;
        const char* settings;
        const char* says;
    };
    const Row rows[] = {
        {"a new post-processing", R"(, "frame_rate": {"rate": 15}, "post_processing": {"action": "cinematic"}, "texture_resolution": {"action": "automatic"})",
         "post-processing not known to this wpxctl, textures auto, preset none"},
        {"no texture resolution known", R"(, "frame_rate": {"rate": 30}, "post_processing": {"action": "ultra"}, "texture_resolution": {"action": null})",
         "post-processing ultra, textures not known to this wpxctl, preset ultra"},
        {"a daemon older than both", R"(, "frame_rate": {"rate": 30})", ""},
    };
    for (const Row& row : rows) {
        std::unique_ptr<DaemonStandIn> standIn;
        try {
            standIn = std::make_unique<DaemonStandIn>(std::nullopt, std::vector<uint64_t>{}, row.settings);
        } catch (const std::exception& e) {
            return harnessFailure(std::string("the stand-in daemon could not take the daemon's name: ") + e.what());
        }
        const std::string line = scenesLine(expectExit({"status"}, 0));
        standIn.reset();
        if (!names.waitFor(false)) return harnessFailure("the stand-in daemon's name is still owned after it was stopped");
        check(line == row.says, std::format("wpxctl status on scenes, {}: \"{}\"", row.what, line).c_str());
    }
}

// GOAL: P4.451, P4.452 -- `status` gives the daemon's reason why a scene's pictures are not compressed under the screen that has one,
//       and no such line for one that has none; it says "not known" of a compression this wpxctl does not know, and nothing of it
//       for a daemon older than the setting.
// WHY-THIS-SHAPE: a stand-in daemon with two screens on scenes, the first with the note: the line is looked for after its own
//       screen's heading and counted over the whole output.
// CONTROL: control_batch.sh 2026-12-15 (T52c), each alone, restored green, --phase compressionWords, backend/wpxctl/main.cpp runStatus():
//       the note not printed (w_note, again T76b with its row of kNotes renamed), an unknown compression shown as on (w_unknown), the line printed whatever the daemon has
//       (w_older) -> each the FAIL line of its own row.
void compressionWords(NameWatcher& names) {
    const std::string note = "its pictures are drawn as the item holds them: no memory";
    const std::string screens = R"(, "outputs": {"DP-3": 0, "DP-4": 1}, "outputs_literal": {"DP-3": 0, "DP-4": 1}, "wallpapers": {
        "0": {"type": "scene", "path_literal": "/s", "has_frame": true, "scene": {"moving": true, "pictures_not_compressed": ")" + note + R"("}},
        "1": {"type": "scene", "path_literal": "/s", "has_frame": true, "scene": {"moving": true}}})";
    struct Row {
        const char* what;
        std::string settings;
        const char* says;
        std::size_t notes;
    };
    const Row rows[] = {
        {"a screen with the note and one without", screens + R"(, "picture_compression": {"action": "on"})", "on", 1},
        {"a new compression", R"(, "picture_compression": {"action": "half"})", "not known to this wpxctl", 0},
        {"a daemon older than the setting", "", "", 0},
    };
    for (const Row& row : rows) {
        std::unique_ptr<DaemonStandIn> standIn;
        try {
            standIn = std::make_unique<DaemonStandIn>(std::nullopt, std::vector<uint64_t>{}, row.settings);
        } catch (const std::exception& e) {
            return harnessFailure(std::string("the stand-in daemon could not take the daemon's name: ") + e.what());
        }
        const Run run = expectExit({"status"}, 0);
        standIn.reset();
        if (!names.waitFor(false)) return harnessFailure("the stand-in daemon's name is still owned after it was stopped");
        check(compressLine(run) == row.says, std::format("wpxctl status on picture compression, {}: \"{}\"", row.what, compressLine(run)).c_str());
        std::size_t lines = 0;
        for (std::size_t at = run.out.find("scene pictures: "); at != std::string::npos; at = run.out.find("scene pictures: ", at + 1)) ++lines;
        const std::size_t at = run.out.find("  scene pictures: " + note + "\n"), second = run.out.find("DP-4");
        check(lines == row.notes && (row.notes == 0 || at < second),
              std::format("wpxctl status on pictures not compressed, {}: {} lines, in:\n{}", row.what, lines, run.out).c_str());
    }
}

// GOAL (P4.656): `status` gives the sentence and both notes of a scene, each on a line of its own under the screen that has them, and no such line for a screen without.
// WHY-THIS-SHAPE: whole lines, and how many there are in all: the second screen, of an older daemon that has no such fields, would show an empty one or the first's.
// CONTROL: control_batch.sh 2026-12-24 (T76b), each restored green, --phase gapWords, backend/wpxctl/main.cpp runStatus(): the sentence not printed (w_sentence), either note's row gone (w_storage, w_settings), a note printed though empty (w_empty) -> "FAIL: wpxctl status on what a scene misses: <the sentence, storage, settings, lines in all>".
void gapWords(NameWatcher& names) {
    const std::string sentence = "partly supported, not drawn yet: camera shake", storage = "What you move or choose is forgotten.", settings = "Some of its settings cannot be changed here.";
    const std::string screens = R"(, "outputs": {"DP-3": 0, "DP-4": 1}, "outputs_literal": {"DP-3": 0, "DP-4": 1}, "wallpapers": {
        "0": {"type": "scene", "path_literal": "/s", "has_frame": true, "scene": {"moving": true, "partly_supported": ")" + sentence + R"(", "choices_forgotten": ")" + storage + R"(", "settings_left_out": ")" + settings + R"("}},
        "1": {"type": "scene", "path_literal": "/s", "has_frame": true, "scene": {"moving": true}}})";
    std::unique_ptr<DaemonStandIn> standIn;
    try {
        standIn = std::make_unique<DaemonStandIn>(std::nullopt, std::vector<uint64_t>{}, screens);
    } catch (const std::exception& e) {
        return harnessFailure(std::string("the stand-in daemon could not take the daemon's name: ") + e.what());
    }
    const Run run = expectExit({"status"}, 0);
    standIn.reset();
    if (!names.waitFor(false)) return harnessFailure("the stand-in daemon's name is still owned after it was stopped");
    const std::size_t second = run.out.find("DP-4");
    bool ok = second != std::string::npos;
    const auto line = [&](const char* what, const std::string& text) {
        const bool there = run.out.find("  " + text + "\n") < second;
        check(there, (std::string("wpxctl status on what a scene misses: ") + what).c_str());
        ok = ok && there;
    };
    line("the sentence", "scene: moving, " + sentence);
    line("storage", "scene storage: " + storage);
    line("settings", "scene settings: " + settings);
    std::size_t lines = 0;
    for (std::size_t at = run.out.find("\n  scene "); at != std::string::npos; at = run.out.find("\n  scene ", at + 1)) ++lines;
    check(lines == 2, "wpxctl status on what a scene misses: lines in all");
    if (!ok || lines != 2) std::fprintf(stderr, "%s\n", run.out.c_str());
}

// GOAL: P4.434 -- a texture change the daemon has not answered within two minutes ends wpxctl with exit 3 and the sentence
//       that it is still at it or does not answer, and where to look.
// WHY-THIS-SHAPE: nobody waits two minutes: bus_wait_shim.cpp cuts a limit of exactly that to 300 ms inside wpxctl and leaves
//       every other alone. The stand-in holds its answer until wpxctl has gone, or 10 s: with another limit wpxctl is
//       still waiting then, gets a yes, and exits 0. LIMIT: that the bus itself ends a wait of two minutes is taken as given.
// CONTROL: control_batch.sh, T50b, each restored green, --phase texturesLate, backend/wpxctl/main.cpp: runTextures() giving one
//       minute (ctl-one-minute) -> "FAIL: a texture change unanswered for two minutes ends wpxctl with exit 3 (got 0)";
//       callWithin() with no sentence of its own (ctl-late-sentence) -> "FAIL: ... is told as one the daemon may still be at".
void texturesLate(NameWatcher& names) {
    std::mutex mutex;
    std::condition_variable gone;
    bool over = false;
    std::atomic<int> asked{0};
    auto connection = sdbus::createBusConnection(sdbus::ServiceName{wallpaperx::kDaemonBusName});
    auto object = sdbus::createObject(*connection, sdbus::ObjectPath{wallpaperx::kDaemonObjectPath});
    object
        ->addVTable(sdbus::registerMethod("SetTextureResolution").implementedAs([&](const std::string&) {
            ++asked;
            std::unique_lock<std::mutex> lock(mutex);
            gone.wait_for(lock, std::chrono::seconds(10), [&] { return over; });
        }))
        .forInterface(wallpaperx::kDaemonInterface);
    connection->enterEventLoopAsync();
    const char* const inherited = std::getenv("LD_PRELOAD");
    const std::string before = inherited != nullptr ? inherited : "";
    ::setenv("LD_PRELOAD", (before.empty() ? std::string(WALLPAPERX_BUS_WAIT_SHIM) : before + ":" + WALLPAPERX_BUS_WAIT_SHIM).c_str(), 1);
    const Run run = wpxctl({"textures", "quality"});
    if (before.empty()) {
        ::unsetenv("LD_PRELOAD");
    } else {
        ::setenv("LD_PRELOAD", before.c_str(), 1);
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        over = true;
    }
    gone.notify_all();
    object.reset();
    connection->leaveEventLoop();
    connection.reset();
    if (!names.waitFor(false)) harnessFailure("the stand-in daemon's name is still owned after it was stopped");
    if (asked != 1) return harnessFailure(std::format("the stand-in was asked for {} texture changes, not one", asked.load()));
    check(run.status == 3, std::format("a texture change unanswered for two minutes ends wpxctl with exit 3 (got {})", run.status).c_str());
    const std::string sentence = "The WallpaperX daemon has not finished SetTextureResolution: it is still at it, or it does not answer. "
                                 "wpxctl status shows the setting it has.";
    expectText(run, false, sentence, "a texture change unanswered for two minutes is told as one the daemon may still be at");
}

}  // namespace

int main() {
    wallpaperx::testing::g_testName = "wpxctl_test";
    // From the environment isolated_run.sh sets, not the parent process: the whole-binary entry runs
    // this under phase_entry.sh rather than straight under dbus-run-session.
    if (const std::optional<int> refusedRun = wallpaperx::testing::refuseOffPrivateTestBus()) return *refusedRun;
    try {
        ScratchDir root("wpxctl");
        if (!root.ok()) {
            notVerified("every goal in this file", "a scratch directory could not be created");
            return wallpaperx::testing::reportNotVerifiedOrPassed();
        }
        NameWatcher names;
        Session session{names, nullptr, nullptr};
        if (phaseSelected("usage")) guardedPhase("usage", usage);
        // Before anything starts the daemon.
        if (phaseSelected("notRunning")) guardedPhase("notRunning", notRunning);
        if (phaseSelected("statusAndMonitors")) guardedPhase("statusAndMonitors", [&] { statusAndMonitors(session); });
        if (phaseSelected("setFile")) guardedPhase("setFile", [&] { setFile(session, root.path()); });
        if (phaseSelected("setLibrary")) guardedPhase("setLibrary", [&] { setLibrary(session, root.path()); });
        if (phaseSelected("props")) guardedPhase("props", [&] { props(session, root.path()); });
        if (phaseSelected("scenes")) guardedPhase("scenes", [&] { scenes(session, root.path()); });
        if (phaseSelected("ownPicture")) guardedPhase("ownPicture", [&] { ownPicture(session, root.path()); });
        if (phaseSelected("settings")) guardedPhase("settings", [&] { settings(session); });
        if (phaseSelected("fullscreen")) guardedPhase("fullscreen", [&] { fullscreen(session); });
        if (phaseSelected("otherAudio")) guardedPhase("otherAudio", [&] { otherAudio(session); });
        if (phaseSelected("onBattery")) guardedPhase("onBattery", [&] { onBattery(session); });
        if (phaseSelected("displayAsleep")) guardedPhase("displayAsleep", [&] { displayAsleep(session, root.path()); });
        if (phaseSelected("sceneQuality")) guardedPhase("sceneQuality", [&] { sceneQuality(session); });
        if (phaseSelected("compression")) guardedPhase("compression", [&] { compression(session); });
        if (phaseSelected("media")) guardedPhase("media", [&] { media(session); });
        if (phaseSelected("refused")) guardedPhase("refused", [&] { refused(session, root.path()); });
        if (phaseSelected("activate")) guardedPhase("activate", [&] { activate(session); });
        session.stop();
        // After the daemon has gone: the stand-in takes its name.
        if (phaseSelected("waitStandIn")) guardedPhase("waitStandIn", [&] { waitStandIn(names, root.path()); });
        if (phaseSelected("statusWords")) guardedPhase("statusWords", [&] { statusWords(names); });
        if (phaseSelected("sceneQualityWords")) guardedPhase("sceneQualityWords", [&] { sceneQualityWords(names); });
        if (phaseSelected("compressionWords")) guardedPhase("compressionWords", [&] { compressionWords(names); });
        if (phaseSelected("gapWords")) guardedPhase("gapWords", [&] { gapWords(names); });
        if (phaseSelected("texturesLate")) guardedPhase("texturesLate", [&] { texturesLate(names); });
    } catch (const std::exception& e) {
        check(false, (std::string("unexpected exception: ") + e.what()).c_str());
    }
    if (wallpaperx::testing::reportCheckFailures()) return 1;
    if (wallpaperx::testing::reportHarnessFaults("in this test's harness, not in wpxctl")) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
