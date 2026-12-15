// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The spawned daemon with a client that collects its frames, and the pixels it serves, for the tests that
// give it scenes as wallpapers. The binary must call refuseUnlessPrivateBus() first.

#include "daemon/dbus_service.h"
#include "tests/client/daemon_client.h"
#include "tests/name_watcher.h"
#include "tests/served_pixels.h"
#include "tests/spawned_daemon.h"
#include "tests/test_report.h"

#include <nlohmann/json.hpp>
#include <sdbus-c++/sdbus-c++.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace wallpaperx::testing::scene_rig {

using namespace std::chrono_literals;

struct Pixel {
    int r = 0, g = 0, b = 0;
};

// One spawned daemon and a client that collects its frames as the plugin does.
class Rig {
public:
    // `validated`: the daemon runs the validation layers, which a measurement must not pay for.
    explicit Rig(NameWatcher& names, std::vector<std::string> env = {}, bool validated = true,
                 const std::vector<std::string>& args = {})
        : m_names(names) {
        env.push_back("WALLPAPERX_VALIDATION=" +
                      std::string(validated && !validationWaived() ? "1" : "0"));
        m_daemon.emplace(env, SpawnedDaemon::Stdout::Captured, std::string(), 0, args);
        m_up = m_names.waitFor(true);
        check(m_up, "a fresh daemon takes the bus name");
        if (!m_up) return;
        m_proxy = sdbus::createProxy(sdbus::ServiceName{DbusService::kBusName}, sdbus::ObjectPath{DbusService::kObjectPath});
        m_signals = subscribeFrameReady(m_frames);
    }
    // No destructor of its own: a phase left early has its failure already, and the members end the
    // daemon (signals and proxy first) without grading a shutdown the phase never reached.

    bool up() const { return m_up; }
    sdbus::IProxy& proxy() { return *m_proxy; }
    SpawnedDaemon& daemon() { return *m_daemon; }

    // How many scenes the daemon has built for `monitor` so far, by its own log line. The line is
    // written before the frame it is built for is drawn, so it is settled once that frame is seen.
    std::size_t built(int monitor) const {
        const std::string output = m_daemon->output();
        const std::string needle = "monitor " + std::to_string(monitor) + " scene built in";
        std::size_t n = 0;
        for (std::size_t at = output.find(needle); at != std::string::npos; at = output.find(needle, at + 1)) ++n;
        return n;
    }

    // The daemon's output when it has stopped cleanly; graded for every phase that reaches its end.
    std::string stop() {
        if (!m_daemon) return {};
        m_signals.reset();
        m_proxy.reset();
        const int exit = m_daemon->shutdown(SIGTERM);
        check(m_daemon->exitedNormally() && exit == 0, "the daemon stops cleanly after drawing scenes");
        check(m_names.waitFor(false), "the bus name is released when the daemon stops");
        std::string output = m_daemon->output();
        check(output.find("[vulkan] ") == std::string::npos, "drawing scenes raised no Vulkan validation message");
        m_daemon.reset();
        return output;
    }

    uint64_t generation(int monitor) {
        const StatusReply status = getStatus(*m_proxy);
        const nlohmann::json* entry = wallpaperStatus(status, std::to_string(monitor));
        return entry != nullptr && entry->contains("generation") ? (*entry)["generation"].get<uint64_t>() : 0;
    }
    nlohmann::json wallpaper(int monitor) {
        const StatusReply status = getStatus(*m_proxy);
        const nlohmann::json* entry = wallpaperStatus(status, std::to_string(monitor));
        return entry != nullptr ? *entry : nlohmann::json::object();
    }

    // What `monitor` came to within `patience`: nothing for a frame newer than `after`, its
    // last_error, or "(no answer)". The error first, so a screen showing both reads as failed.
    std::string awaitOutcome(int monitor, uint64_t after, std::chrono::milliseconds patience = 30s) {
        const auto deadline = Clock::now() + patience;
        while (Clock::now() < deadline) {
            const nlohmann::json entry = wallpaper(monitor);
            if (entry.contains("last_error")) {
                const std::string error = entry["last_error"].is_string() ? entry["last_error"].get<std::string>() : "";
                return error.empty() ? "(a last_error with no text)" : error;
            }
            if (entry.value("has_frame", false) && entry.value("generation", uint64_t{0}) > after) return {};
            std::this_thread::sleep_for(20ms);
        }
        return "(no answer)";
    }
    bool awaitFrame(int monitor, uint64_t after, std::chrono::milliseconds patience = 30s) {
        const std::string outcome = awaitOutcome(monitor, after, patience);
        if (!outcome.empty()) std::fprintf(stderr, "  no new frame on monitor %d: %s\n", monitor, outcome.c_str());
        return outcome.empty();
    }

    // The newest frame's centre pixel, the frame given back at once; nothing when it cannot be read.
    // The size is the reply's, so it is reported even where the pixels cannot be mapped.
    std::optional<Pixel> centre(int monitor, uint32_t* width = nullptr, uint32_t* height = nullptr) {
        const std::optional<Served> frame = served(monitor, "a scene frame's pixels");
        if (!frame) return std::nullopt;
        if (width != nullptr) *width = frame->width;
        if (height != nullptr) *height = frame->height;
        if (frame->bgra.empty()) return std::nullopt;
        const unsigned char* p = frame->bgra.data() + (std::size_t(frame->height / 2) * frame->width + frame->width / 2) * 4;
        return Pixel{p[2], p[1], p[0]};
    }

    // The newest frame's size and pixels, read as the plugin reads them, the frame given back at once.
    // Nothing when GetFrame fails (a FAIL); no pixels when they cannot be mapped (NOT VERIFIED, as `what`).
    struct Served {
        uint32_t width = 0, height = 0;
        std::vector<unsigned char> bgra;
    };
    std::optional<Served> served(int monitor, const char* what) {
        Frame frame;
        try {
            frame = getFrame(*m_proxy, monitor);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "  GetFrame(%d) failed: %s\n", monitor, e.what());
            check(false, "GetFrame answers for a screen that has a frame");
            return std::nullopt;
        }
        std::string why;
        Served out{frame.width, frame.height, readServedBgra(layoutOf(frame), why)};
        releaseFrame(*m_proxy, monitor, frame);
        if (out.bgra.empty()) notVerified(what, why);
        return out;
    }

    // Collects `monitor`'s frames until one newer than those drawn so far arrives; false after
    // `patience` or when the frame announced cannot be fetched, never true for a stall.
    bool collectUntilNew(int monitor, std::chrono::milliseconds patience = 30s) {
        const uint64_t before = generation(monitor);
        const auto deadline = Clock::now() + patience;
        while (Clock::now() < deadline) {
            if (!m_frames.waitPast(monitor, before, 20ms)) continue;
            try {
                const Frame frame = getFrame(*m_proxy, monitor);
                releaseFrame(*m_proxy, monitor, frame);
                return frame.generation > before;
            } catch (const std::exception& e) {
                std::fprintf(stderr, "  GetFrame(%d) failed: %s\n", monitor, e.what());
                return false;
            }
        }
        return false;
    }

    // Takes `monitor`'s first frame as it is announced and gives it back; false on its error or
    // after `patience`.
    bool collectFirst(int monitor, std::chrono::milliseconds patience) {
        const auto deadline = Clock::now() + patience;
        while (Clock::now() < deadline) {
            if (!m_frames.waitPast(monitor, 0, 20ms)) {
                if (wallpaper(monitor).contains("last_error")) return false;
                continue;
            }
            try {
                const Frame frame = getFrame(*m_proxy, monitor);
                releaseFrame(*m_proxy, monitor, frame);
                return true;
            } catch (const std::exception& e) {
                std::fprintf(stderr, "  GetFrame(%d) failed: %s\n", monitor, e.what());
                return false;
            }
        }
        return false;
    }

    // Takes and gives back the newest frame of screens 0 to n-1, as their consumers do.
    void watch(int n) {
        for (int i = 0; i < n; ++i) {
            try {
                const Frame frame = getFrame(*m_proxy, i);
                releaseFrame(*m_proxy, i, frame);
            } catch (const std::exception&) {
                // No frame yet, or the screen has failed: read from its status by the caller.
            }
        }
    }

    // Collects every frame of `monitor` as it is announced, for `span`; how many new ones were drawn.
    uint64_t collectFor(int monitor, std::chrono::milliseconds span) {
        const uint64_t before = generation(monitor);
        uint64_t seen = before;
        const auto until = Clock::now() + span;
        while (Clock::now() < until) {
            if (!m_frames.waitPast(monitor, seen, 20ms)) continue;
            try {
                const Frame frame = getFrame(*m_proxy, monitor);
                seen = std::max(seen, frame.generation);
                releaseFrame(*m_proxy, monitor, frame);
            } catch (const std::exception& e) {
                // Only a fetched frame moves `seen`, so going on would call GetFrame back to back.
                std::fprintf(stderr, "  GetFrame(%d) failed: %s\n", monitor, e.what());
                check(false, "a frame announced by the daemon can be fetched");
                std::this_thread::sleep_until(until);
                break;
            }
        }
        return generation(monitor) - before;
    }

private:
    NameWatcher& m_names;
    std::optional<SpawnedDaemon> m_daemon;
    bool m_up = false;
    std::unique_ptr<sdbus::IProxy> m_proxy;
    FrameReadyLog m_frames;
    std::unique_ptr<sdbus::IProxy> m_signals;
};

inline bool near(const std::optional<Pixel>& got, Pixel want, int tolerance = 4) {
    return got && std::abs(got->r - want.r) <= tolerance && std::abs(got->g - want.g) <= tolerance &&
           std::abs(got->b - want.b) <= tolerance;
}

inline void checkPixel(const std::optional<Pixel>& got, Pixel want, const std::string& what) {
    if (!got) return;  // reported where the read failed
    const bool ok = near(got, want);
    check(ok, what.c_str());
    if (!ok) std::fprintf(stderr, "  got %d %d %d, wanted %d %d %d\n", got->r, got->g, got->b, want.r, want.g, want.b);
}

inline std::size_t count(const std::string& text, const std::string& needle) {
    std::size_t n = 0;
    for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
}

inline void screen(Rig& rig, int monitor, const std::string& name, uint32_t width, uint32_t height) {
    setMonitorOutput(rig.proxy(), monitor, name);
    setOutputSize(rig.proxy(), name, width, height);
}

// "on" or "off". On, the default, a scene shown before its pictures are compressed is built once more, and drawn
// once more, when they are, at a moment of the background's own: off where a phase counts builds or frames.
inline void setPictureCompression(Rig& rig, const char* action) {
    rig.proxy().callMethod("SetPictureCompression").onInterface(DbusService::kInterface).withTimeout(60s).withArguments(std::string(action));
}

}  // namespace wallpaperx::testing::scene_rig
