// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// WallpaperManager's scene sessions, for its own two source files only.

#include "daemon/we_compat/shader_compiler.h"
#include "daemon/we_render/scene_renderer.h"
#include "scene_wallpaper.h"
#include "wallpaper_manager.h"

#include <bitset>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace wallpaperx {

// One scene built, and the screens showing it with one set of setting values: its textures, its
// programs and its clock. Only one screen when its renderer keepsCanvases(). Each screen is drawn
// at its own size and placement, when its own frame-rate cap allows, into its own images. Guarded
// by m_gpuMutex, as a video session is and for its reason.
struct WallpaperManager::SceneSession {
    using Clock = std::chrono::steady_clock;

    struct Member {
        int monitorId = 0;
        uint64_t wallpaperSeq = 0;
        // Its frame on screen; nothing until a pass has drawn one.
        struct Drawn {
            // What the renderer keeps built for it, and how the canvas was laid on it.
            we::SceneRenderer::View view;
            Placement placement;
            // The scene's time in that frame, and when the picture next differs from it: nothing
            // for never, as SceneRenderer::nextChange() answers.
            double shown = 0;
            std::optional<double> next;
            // What the cap spaces the next frame from, so waking late is not charged to it: when a pass drew
            // this one, or for the clock when it was due; drawn more than an interval after that, the time
            // nearest to its drawing among those whole intervals after it was due.
            Clock::time_point slot;
        };
        std::optional<Drawn> drawn;

        // Set while it stays here drawn with the session's values, a session holding its own not
        // having been built: the values that one was to hold, what SceneStatus::settingsNotApplied
        // says of it, and m_givenBack as the build failed. Not built again for those values until
        // that count has moved. Gone once its values are the ones drawn.
        struct Kept {
            // Nothing when the failure came before they were known; the next pass then tries again.
            std::optional<std::vector<we::Setting>> wanted;
            std::string note;
            uint64_t givenBack = 0;
        };
        std::optional<Kept> kept;

        // Whether the clock has a frame to draw for it, some time.
        bool changes() const { return drawn && drawn->next; }

        // Records `at`, the scene's time as a session stops drawing this screen, as `state`'s
        // sceneLeftAt: while it still holds the wallpaper, and only once a pass has shown the scene
        // on it -- a screen never drawn on has no place in the scene to carry on from. Caller must
        // hold m_stateMutex.
        void rememberTimeLocked(MonitorState& state, double at) const {
            if (state.wallpaperSeq != wallpaperSeq || state.sceneBuilt.forSeq != wallpaperSeq) return;
            state.sceneLeftAt = MonitorState::SceneLeftAt{wallpaperSeq, at, changes()};
        }
    };
    // Never empty while the session is held.
    std::vector<Member> members;

    std::string path;
    // What names the scene to the fatal-signal handler while the clock works on it, a
    // playingBlameLine() for the member `blamed`: the screen a death there is counted against.
    std::string blame;
    int blamed = 0;
    SceneItemFiles opened;
    std::vector<we::Setting> declared;
    // What the renderer was last given: with `path` and `opened`, what another screen must ask for
    // to share this session.
    std::vector<we::Setting> settings;
    std::unique_ptr<we::SceneRenderer> renderer;
    // What settleSceneStatusLocked() last found, and whether it is to look again: the renderer was given
    // other values since, or had no memory for the text they ask for.
    SceneStatus status;
    bool statusOwed = true;

    // The scene's clock, the daemon's to run: `elapsed` seconds, and more since `runningSince`
    // while one of its screens moves.
    double elapsed = 0;
    std::optional<Clock::time_point> runningSince;
    // When a round first found nothing wanting it: no frame due for any screen, now or ever as things
    // stand, and no pass owed that would draw with it. Nothing while something does. What it holds
    // may be given back while this is set, and only then.
    std::optional<Clock::time_point> idleSince;
    // When it last drew a frame, for any screen, those that have left it included.
    std::optional<Clock::time_point> lastDrawn;

    double time(Clock::time_point now) const {
        return elapsed + (runningSince ? std::chrono::duration<double>(now - *runningSince).count() : 0.0);
    }
    void run(Clock::time_point now) {
        if (!runningSince) runningSince = now;
    }
    void stop(Clock::time_point now) {
        elapsed = time(now);
        runningSince.reset();
    }
    Member* member(int monitorId) {
        for (Member& m : members) {
            if (m.monitorId == monitorId) return &m;
        }
        return nullptr;
    }
    std::bitset<kMaxMonitors> screens() const {
        std::bitset<kMaxMonitors> in;
        for (const Member& m : members) in.set(static_cast<size_t>(m.monitorId));
        return in;
    }
};

// What findOrBuildSceneSessionLocked() tells sceneSessionLocked() of a screen in a session other
// screens are in, whose own setting values are not the ones it holds.
struct WallpaperManager::SceneOwnBuild {
    // The values a session of its own is to hold: set before any attempt to build one.
    std::optional<std::vector<we::Setting>> wanted;
    // The answer is the session it is in with nothing attempted: its Member::kept stands.
    bool notTried = false;
};

struct WallpaperManager::SceneState {
    // Made at the first scene and kept. Its process is not: that ends after a short time without work.
    std::optional<we::ShaderCompiler> compiler;
    // By a number of their own, as video sessions are.
    std::map<uint64_t, SceneSession> sessions;
    uint64_t lastSessionId = 0;
    // The images a screen's consumers hold, listed afresh for each frame the clock draws: kept so
    // that listing them allocates nothing.
    std::vector<uint64_t> held;
};

}  // namespace wallpaperx
