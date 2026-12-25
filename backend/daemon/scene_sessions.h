// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// WallpaperManager's scene sessions, for its own two source files only.

#include "daemon/we_compat/shader_compiler.h"
#include "daemon/we_render/scene_renderer.h"
#include "crash_record.h"
#include "scene_wallpaper.h"
#include "wallpaper_manager.h"

#include <algorithm>
#include <bitset>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wallpaperx {

// The longest anything that draws waits for a scene's scripts, which take well under a millisecond: every other screen
// waits with it. Past it the frame goes without what they change, and another follows once they have answered
// (Drawn::awaits).
inline constexpr std::chrono::milliseconds kScriptsWait{4};

// The longest a screen that could share a scene waits for its scripts' first answer, which says whether it can, while the
// other screens draw. Past it the screen is given a scene of its own.
inline constexpr std::chrono::seconds kShareScriptsWait{2};

// How long the size a scene's effects' canvases are asked for stands still before they are made exactly that size
// (SceneRenderer::unfittedSince(), fitExactly()): a zoom being dragged changes it with every move.
inline constexpr std::chrono::milliseconds kCanvasSettle{300};

// One scene built, and the screens showing it with one set of setting values: its textures, its
// programs, its scripts' process and its clock. Only one screen when its renderer is forOneScreen(), and only screens of
// one size once a script has read the size (suits()): where either comes to be so while it has more, the scene round parts
// them. Each screen is drawn
// at its own size and placement, when its own frame-rate cap allows, into its own images. Guarded
// by m_gpuMutex, as a video session is and for its reason.
struct WallpaperManager::SceneSession {
    using Clock = std::chrono::steady_clock;

    struct Member {
        int monitorId = 0;
        uint64_t wallpaperSeq = 0;
        // Its frame on screen; nothing until a pass has drawn one.
        struct Drawn {
            // How the canvas was laid on it.
            Placement placement;
            // The scene's time in that frame, and when the picture next differs from it: nothing
            // for never, as SceneRenderer::nextChange() answers.
            double shown = 0;
            std::optional<double> next;
            // SceneRenderer::scriptRevision() in that frame, and SceneScripts::answerOwed(): of that answer the screen gets
            // one more frame, though it stands still. 0 once it has.
            we::SceneRenderer::ScriptRevision scripts{};
            uint64_t awaits = 0;
            // SceneRenderer::pointerRevision() in that frame.
            uint64_t pointer = 0;
            // What the cap spaces the next frame from, so waking late is not charged to it: when a pass drew
            // this one, or for the clock when it was due; drawn more than an interval after that, the time
            // nearest to its drawing among those whole intervals after it was due.
            Clock::time_point slot;
            // The effects' canvases were made again since (SceneRenderer::fitExactly()): the clock draws it once more,
            // at its next slot, whatever its motion.
            bool refit = false;
        };
        std::optional<Drawn> drawn;

        // Set while it stays here drawn with the session's values, or its scripts' for another size of screen, not
        // having been given one of its own, built or joined: the values that one was to hold, what
        // SceneStatus::settingsNotApplied says of it, and m_givenBack as that failed. Not built again for those values
        // until that count has moved. Gone once its values are the ones drawn, for its size.
        struct Kept {
            // Nothing when the failure came before they were known; the next pass then tries again.
            std::optional<std::vector<we::Setting>> wanted;
            std::string note;
            uint64_t givenBack = 0;
        };
        std::optional<Kept> kept;

        // What the renderer keeps built for it: the view it was last drawn at, or the one made ready for its
        // first frame here.
        std::optional<we::SceneRenderer::View> view;

        // Records `at`, the scene's time as a session stops drawing this screen, as `state`'s
        // sceneLeftAt, while it still holds the wallpaper. `moves` is the session's moves() of it; where this session
        // never drew it, also whether something moved by itself in the build that did, which the session cannot answer
        // for a screen it has no frame of. Caller must hold m_stateMutex.
        void rememberTimeLocked(MonitorState& state, double at, bool moves) const {
            if (state.wallpaperSeq != wallpaperSeq || state.sceneBuilt.forSeq != wallpaperSeq) return;
            state.sceneLeftAt = MonitorState::SceneLeftAt{wallpaperSeq, at, moves || (!drawn && state.sceneBuilt.status.animated)};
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
    // to share this session. Its textures are always those of the texture resolution in force.
    std::vector<we::Setting> settings;
    std::unique_ptr<we::SceneRenderer> renderer;
    // The compressed copies its renderer was built with; empty: every picture as the item holds it.
    std::filesystem::path copies;
    // Copies a build of it with them failed with, and m_givenBack as that failed: not tried again while they are
    // what wantedCopiesLocked() answers, until that count moves -- never, where the item is what failed (nothing). Switching the setting off and on tries them
    // again. `note`: what SceneStatus::picturesNotCompressed says of it.
    struct CopiesFailed {
        std::filesystem::path copies;
        std::optional<uint64_t> givenBack;
        std::string note;

        // With its note, saying `error`, why the build failed.
        static CopiesFailed of(std::filesystem::path copies, std::optional<uint64_t> givenBack, const std::string& error);
    };
    std::optional<CopiesFailed> copiesFailed;
    std::string_view copiesNote() const { return copiesFailed ? std::string_view(copiesFailed->note) : std::string_view(); }
    // What settleSceneStatusLocked() last found, and whether it is to look again: the renderer was given
    // other values or other post-processing since, or had no memory for the text they ask for; or the scripts have
    // something to say, or began or ceased to go on by themselves; or something in the scene began or ceased to move.
    SceneStatus status;
    bool statusOwed = true;

    std::string partlySupportedOn(OutputSize size) const { return we::partlySupported(renderer->toTell(size.width, size.height)); }

    // The scene's clock, the daemon's to run: `elapsed` seconds, and more since `runningSince`
    // while one of its screens moves.
    double elapsed = 0;
    std::optional<Clock::time_point> runningSince;
    // When the clock first ran from 0; nothing while it still stands there, or where it was started past 0.
    std::optional<Clock::time_point> leftZero;
    // When its scripts last ran, or for the clock when they were due to: what their next run is spaced from.
    Clock::time_point scriptsRan{};
    // When a round first found nothing wanting it: no frame due for any screen, now or ever as things
    // stand, and no pass owed that would draw with it. Nothing while something does. What it holds
    // may be given back while this is set, and only then.
    std::optional<Clock::time_point> idleSince;
    // When it last drew a frame, for any screen, those that have left it included.
    std::optional<Clock::time_point> lastDrawn;

    // Puts the clock of a session not running yet at `seconds`, but never before what its scripts and its particles were run
    // for, which would stand still until it got there: the session that time was taken from may be gone.
    void startAt(double seconds) {
        const we::SceneScripts* scripts = renderer->scripts();
        const we::SceneParticles* particles = renderer->sharedParticles().get();
        elapsed = std::max({seconds, scripts != nullptr ? scripts->time() : 0.0, particles != nullptr ? particles->time() : 0.0});
    }
    double time(Clock::time_point now) const {
        return elapsed + (runningSince ? std::chrono::duration<double>(now - *runningSince).count() : 0.0);
    }
    // Whether its clock has stood at 0 at `since` or later: it has not left 0, or left it then or after.
    bool atStartSince(Clock::time_point since) const { return leftZero ? *leftZero >= since : elapsed == 0; }
    void run(Clock::time_point now) {
        if (runningSince) return;
        runningSince = now;
        if (!leftZero && elapsed == 0) leftZero = now;
        if (we::SceneScripts* scripts = renderer->scripts()) scripts->resume();
    }
    void stop(Clock::time_point now) {
        elapsed = time(now);
        runningSince.reset();
        if (we::SceneScripts* scripts = renderer->scripts()) scripts->halt();
    }
    // When its scripts next have something to do, in the scene's time; nothing for never as things stand.
    std::optional<double> scriptsNext() const {
        const we::SceneScripts* scripts = renderer->scripts();
        return scripts != nullptr ? scripts->nextChange() : std::nullopt;
    }
    // The scripts, or the pointer, changed something since the frame on that screen was drawn.
    bool outdated(const Member& m) const {
        return m.drawn && (m.drawn->scripts != renderer->scriptRevision() || m.drawn->pointer != renderer->pointerRevision());
    }
    // The answer its frame was drawn without is still to come.
    bool awaiting(const Member& m) const {
        const we::SceneScripts* scripts = renderer->scripts();
        // Where the process was lost meanwhile, one answer of the next does for two.
        return m.drawn && scripts != nullptr && scripts->answerOwed() != 0 && scripts->answers() < m.drawn->awaits;
    }
    // Whether the clock has a frame to draw for it, some time.
    bool changes(const Member& m) const { return m.drawn && (m.drawn->next || outdated(m)); }
    // The same, or may have once the scripts have run or sound comes. Scripts that hear are run by scriptsNext(), or never.
    bool moves(const Member& m) const { return changes(m) || scriptsNext() || renderer->soundSeen(); }
    // Whether a screen of this size can be drawn with the scripts' values.
    bool suits(OutputSize size) const {
        const we::SceneScripts* scripts = renderer->scripts();
        return scripts == nullptr || !scripts->screenRead() || scripts->screen() == pixels(size);
    }
    // Tells the scripts the size of the only screen here. They may have been started for another's, gone since.
    void fit(OutputSize size) {
        if (we::SceneScripts* scripts = renderer->scripts()) scripts->resize(pixels(size));
    }
    static we::Vec2 pixels(OutputSize size) { return {static_cast<double>(size.width), static_cast<double>(size.height)}; }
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
    // The values it is to be drawn with: set before any attempt to join a session holding them or build one.
    std::optional<std::vector<we::Setting>> wanted;
    // The answer is the session it is in with nothing attempted: its Member::kept stands.
    bool notTried = false;
};

// One scene to build: what buildSceneLocked() is given, and what it has read of it.
struct WallpaperManager::SceneBuild {
    // The screen it is built for, which the log, the crash record and the blame name.
    int monitorId = 0;
    std::string path;
    // A pass of this run has shown this scene on that screen.
    bool shownHere = false;
    TextureResolution textures = kDefaultTextureResolution;
    // Set by openSceneLocked(), but where the caller knows the values.
    std::optional<SceneItem> item;
    std::vector<we::Setting> settings;
    int ignored = 0;
    // Set by readSceneLocked().
    std::optional<we::Scene> scene;
    // The copies to build with, as the caller found them; nothing: wantedCopiesLocked() at the build.
    std::optional<std::filesystem::path> copies;
    // How its scripts are run: the time they start at, or those of the session this one takes the place of, which
    // then go on as if nothing had happened. buildSceneLocked() fills in the rest.
    we::SceneScripting scripting;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    // Names the item across the spans in which its content is what runs -- reading it, then compiling
    // its shaders, decoding and uploading its textures -- and not while something else is freed to
    // make room, which is not this item's doing. Under the crash record until a pass has shown the
    // scene on this screen; after that a death in a build is counted against the scene as one while
    // it plays is. Per attempt, as a video's open is and for its reason.
    class Named {
    public:
        Named(const std::filesystem::path& stateDir, const SceneBuild& build) {
            if (build.shownHere) {
                m_line = playingBlameLine(build.monitorId, build.path);
                m_playing.emplace(m_line);
            } else {
                m_applying.emplace(stateDir, build.monitorId, "scene", build.path);
            }
        }

        Named(const Named&) = delete;
        Named& operator=(const Named&) = delete;

    private:
        std::optional<ApplyingRecord> m_applying;
        // Before m_playing, which points to it until destroyed.
        std::string m_line;
        std::optional<PlayingBlame> m_playing;
    };
};

// A scene on screen that a change of the texture resolution builds again.
struct WallpaperManager::SceneOnScreen {
    SceneBuild build;
    // The screens it is for, as its session had them. One given another wallpaper meanwhile is dropped.
    std::vector<SceneSession::Member> members;
    // The session it takes the place of; nothing where that had been given back before, and the values are
    // then those `properties` give.
    std::optional<uint64_t> session;
    // That session's, which the build carries on.
    std::optional<SceneSession::Clock::time_point> leftZero;
    WallpaperProperties properties;
    // It takes less memory than that session.
    bool smaller = false;
    // That session was given back by the change, to make room.
    bool gaveBack = false;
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
