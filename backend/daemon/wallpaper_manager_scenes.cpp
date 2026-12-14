// SPDX-License-Identifier: GPL-2.0-or-later

// WallpaperManager's Wallpaper Engine scenes: the sessions screens share, and their clock.

#include "scene_sessions.h"

#include "crash_record.h"
#include "log_escape.h"
#include "pass_breaks.h"
#include "vulkan/device.h"
#include "vulkan/offscreen.h"
#include "wallpaper_file.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <expected>
#include <format>
#include <functional>
#include <span>
#include <stop_token>
#include <utility>

namespace wallpaperx {

namespace {

using SteadyTime = std::chrono::steady_clock::time_point;

// The longest what a frame replaced is left for the next frame to free, rather than waiting for the GPU.
constexpr std::chrono::seconds kRetiredHeld{5};

static_assert(WallpaperManager::kMaxMonitors <= static_cast<int>(we::SceneRenderer::kMaxViews),
              "the view of every screen sharing a scene can be kept at once");

SceneStatus statusOf(const we::SceneRenderer& renderer) {
    const we::SceneRenderer::Motion motion = renderer.motion();
    return SceneStatus{we::partlySupported(renderer.notDrawn()), motion.keyframed, motion.spriteSheets, motion.timeShaders, {}};
}

std::chrono::nanoseconds seconds(double span) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(span));
}

}  // namespace

nlohmann::json toJson(const SceneStatus& scene) {
    nlohmann::json out = {{"partly_supported", scene.partlySupported},
                          {"moving", scene.moving()},
                          {"keyframed", scene.keyframed},
                          {"sprite_sheets", scene.spriteSheets},
                          {"time_shaders", scene.timeShaders}};
    // Absent, not empty, when the screen's values are the ones drawn: a note, not a state.
    if (!scene.settingsNotApplied.empty()) out["settings_not_applied"] = scene.settingsNotApplied;
    return out;
}

WallpaperManager::SceneSessionRef WallpaperManager::sceneSessionOfLocked(int monitorId) {
    for (auto& [id, session] : m_scenes->sessions) {
        if (session.member(monitorId) != nullptr) return {id, &session};
    }
    return {};
}

void WallpaperManager::blameFirstMember(SceneSession& session) noexcept {
    if (session.members.empty() || session.members.front().monitorId == session.blamed) return;
    // Losing the new line to a failed allocation leaves the old one, which still names the item.
    try {
        const int monitorId = session.members.front().monitorId;
        session.blame = playingBlameLine(monitorId, session.path);
        session.blamed = monitorId;
    } catch (const std::bad_alloc&) {
    }
}

void WallpaperManager::keepSceneViewsLocked(SceneSession& session) noexcept {
    std::array<we::SceneRenderer::View, we::SceneRenderer::kMaxViews> views;
    std::size_t count = 0;
    for (const SceneSession::Member& member : session.members) {
        if (member.view && count < views.size()) views[count++] = *member.view;
    }
    try {
        // Text is drawn again here, from the item's own fonts.
        const PlayingBlame drawing(session.blame);
        session.renderer->keep(std::span(views.data(), count));
    } catch (const std::exception&) {
        try {
            const RenderFailure failure = classifyFailure();
            if (failure.gpuFault) recordHealth(&DaemonHealth::gpu, HealthStatus::Fail, failure.error);
            std::fprintf(stderr,
                         "wallpaperx-daemon: a scene could not fit what it holds to the screens showing it -- what "
                         "it could not free stays held, and its effects keep their canvases' size, until it is tried "
                         "again: %s\n",
                         sanitizeForLog(failure.error, 1024).c_str());
        } catch (const std::exception&) {
        }
    }
}

void WallpaperManager::joinedSceneSessionLocked(int monitorId) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) {
        it->second.served.clear();
        it->second.cleanPlay.lastShown.reset();
    }
}

void WallpaperManager::logSceneGivenBack(const SceneSession& session, const std::bitset<kMaxMonitors>& screens,
                                         SceneGivenBack why, SteadyTime now) noexcept {
    const auto word = [why] {
        switch (why) {
            case SceneGivenBack::Idle: return "idle";
            case SceneGivenBack::StillKept: return "still kept";
            case SceneGivenBack::SceneLimit: return "scene limit";
            case SceneGivenBack::Shortage: return "memory shortage";
            case SceneGivenBack::LastScreenLeft: return "last screen left";
            case SceneGivenBack::Stopped: return "stopped";
            case SceneGivenBack::Failed: return "failed";
            case SceneGivenBack::Textures: return "texture resolution";
        }
        return "";
    };
    try {
        std::string ids;
        for (std::size_t id = 0; id < screens.size(); ++id) {
            if (!screens.test(id)) continue;
            if (!ids.empty()) ids += ',';
            ids += std::to_string(id);
        }
        char age[64] = "never drawn";
        if (session.lastDrawn) {
            std::snprintf(age, sizeof age, "%.3f s after its last draw",
                          std::chrono::duration<double>(now - *session.lastDrawn).count());
        }
        std::printf("wallpaperx-daemon: monitor %s scene given back: %s, %s, item %s\n", ids.c_str(), word(), age,
                    sanitizeForLog(session.path).c_str());
        std::fflush(stdout);
    } catch (const std::bad_alloc&) {
    }
}

void WallpaperManager::leaveSceneSessionLocked(int monitorId, SceneGivenBack ifLast) {
    const SceneSessionRef ref = sceneSessionOfLocked(monitorId);
    if (ref.session == nullptr) return;
    SceneSession& session = *ref.session;
    const SceneSession::Member left = *session.member(monitorId);
    std::erase_if(session.members, [monitorId](const SceneSession::Member& m) { return m.monitorId == monitorId; });
    // Not a screen kept here going its own way while the session stays: that gives back nothing
    // another kept screen was short of.
    if (session.members.empty() || !left.kept) ++m_givenBack;
    const SteadyTime now = std::chrono::steady_clock::now();
    {
        const double at = session.time(now);
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) left.rememberTimeLocked(it->second, at);
    }
    if (session.members.empty()) {
        std::bitset<kMaxMonitors> last;
        last.set(static_cast<size_t>(monitorId));
        logSceneGivenBack(session, last, ifLast, now);
        m_scenes->sessions.erase(ref.id);
    } else {
        blameFirstMember(session);
        keepSceneViewsLocked(session);
    }
}

void WallpaperManager::dropStaleSceneSessionLocked(int monitorId, std::optional<Drawable> kind, uint64_t wallpaperSeq) {
    const SceneSessionRef ref = sceneSessionOfLocked(monitorId);
    if (ref.session == nullptr) return;
    if (kind == Drawable::Scene && ref.session->member(monitorId)->wallpaperSeq == wallpaperSeq) return;
    leaveSceneSessionLocked(monitorId, SceneGivenBack::LastScreenLeft);
}

std::bitset<WallpaperManager::kMaxMonitors> WallpaperManager::closeFailedSceneSessionLocked(
    uint64_t sessionId, const RenderFailure& failure, const std::bitset<kMaxMonitors>& failing) {
    const auto it = m_scenes->sessions.find(sessionId);
    if (it == m_scenes->sessions.end()) return {};
    SceneSession session = std::move(it->second);
    m_scenes->sessions.erase(it);
    ++m_givenBack;
    const SteadyTime now = std::chrono::steady_clock::now();
    const double at = session.time(now);
    {
        // Named only when the item is what failed, for closeFailedVideoSessionLocked()'s reason.
        std::optional<PlayingBlame> freeing;
        if (failure.fault() == Fault::File) freeing.emplace(session.blame);
        session.renderer.reset();
    }
    logSceneGivenBack(session, session.screens(), SceneGivenBack::Failed, now);

    std::bitset<kMaxMonitors> lost;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const SceneSession::Member& member : session.members) {
            if (failing.test(static_cast<size_t>(member.monitorId))) continue;
            const auto state = m_monitors.find(member.monitorId);
            if (state == m_monitors.end() || state->second.wallpaperSeq != member.wallpaperSeq) continue;
            if (failure.gpuFault) {
                recordFailureLocked(state->second, failure.error, failure.fault());
                lost.set(static_cast<size_t>(member.monitorId));
                continue;
            }
            member.rememberTimeLocked(state->second, at);
        }
    }
    for (const SceneSession::Member& member : session.members) {
        if (!lost.test(static_cast<size_t>(member.monitorId))) continue;
        std::fprintf(stderr, "wallpaperx-daemon: monitor %d stopped drawing its scene: %s\n", member.monitorId,
                     sanitizeForLog(failure.error, 1024).c_str());
        releaseTarget(member.monitorId);
    }
    return lost;
}

WallpaperManager::SceneSession& WallpaperManager::sceneSessionLocked(int monitorId, const std::string& path,
                                                                    uint64_t wallpaperSeq, const SceneTarget& drawnOn,
                                                                    std::string& notApplied, PassBreaks& breaks) {
    SceneOwnBuild own;
    SceneSession* session = nullptr;
    try {
        session = &findOrBuildSceneSessionLocked(monitorId, path, wallpaperSeq, drawnOn, own, breaks);
        // Its values are the ones drawn, so a later failure is a new one.
        if (!own.notTried) session->member(monitorId)->kept.reset();
    } catch (const std::exception&) {
        // Still in the session it shared, when it was to join another or have one built: one nothing above
        // changed, since only a session of this screen's own is given new values, and it draws this
        // screen as it did. Left alone in it meanwhile, the next round has those values applied. A
        // failed device is no session's to draw on.
        const SceneSessionRef shared = sceneSessionOfLocked(monitorId);
        if (shared.session == nullptr || (shared.session->members.size() == 1 && !own.wanted)) throw;
        const RenderFailure failure = classifyFailure();
        if (failure.gpuFault) throw;
        session = shared.session;
        SceneSession::Member& self = *session->member(monitorId);
        // The reason embeds the client's path, so it is escaped here as a failure's is where it
        // is recorded; the diagnosis comes first and survives the cut.
        std::string note = sanitizeForLog("this screen's setting values are not applied -- it is drawn with those of the "
                                          "screens sharing its scene -- because it could not be given a scene with its own: " +
                                              failure.error,
                                          1024, LogFraming::Bare);
        if (!self.kept || self.kept->note != note) {
            std::fprintf(stderr,
                         "wallpaperx-daemon: monitor %d keeps its scene as the screens it shares it with show it: it "
                         "could not be given a session holding its own setting values: %s\n",
                         monitorId, sanitizeForLog(failure.error, 1024).c_str());
        }
        // The count as it stands after the attempt, as what its own relief freed is no news to it; but
        // what others gave back while it was built is.
        self.kept = SceneSession::Member::Kept{std::move(own.wanted), std::move(note), m_givenBack - breaks.givenBack()};
    }
    if (const auto& kept = session->member(monitorId)->kept) notApplied = kept->note;
    return *session;
}

WallpaperManager::SceneSession& WallpaperManager::findOrBuildSceneSessionLocked(int monitorId, const std::string& path,
                                                                               uint64_t wallpaperSeq, const SceneTarget& drawnOn,
                                                                               SceneOwnBuild& own, PassBreaks& breaks) {
    SceneState& scenes = *m_scenes;
    WallpaperProperties properties;
    SceneBuild build;
    build.monitorId = monitorId;
    build.path = path;
    PostProcessing postProcessing = kDefaultPostProcessing;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) {
            properties = it->second.properties;
            build.shownHere = it->second.sceneBuilt.forSeq == wallpaperSeq;
        }
        // Stays so for the whole pass: only changeTexturesLocked() changes it, on this thread.
        build.textures = textureResolutionLocked();
        postProcessing = postProcessingLocked();
    }
    // A scene whose effects keep canvases is never shared: it is known built before anyone could join
    // it, so such a session holds one screen all its life.
    const auto showing = [&](const SceneItemFiles& opened, const std::vector<we::Setting>& wanted, uint64_t except,
                             bool joinable) {
        for (auto& [id, session] : scenes.sessions) {
            if (id != except && session.path == path && session.opened == opened && session.settings == wanted &&
                (!joinable || !session.renderer->keepsCanvases())) {
                return &session;
            }
        }
        return static_cast<SceneSession*>(nullptr);
    };
    const auto sharing = [&](const SceneItemFiles& opened, const std::vector<we::Setting>& wanted, uint64_t except) {
        return showing(opened, wanted, except, true);
    };
    // From whichever session it is in, left only once all its first frame in the other needs is there. The
    // relief ends no session, as it could be the one joined.
    const auto join = [&](SceneSession& session) -> SceneSession& {
        SceneSession::Member joining{monitorId, wallpaperSeq};
        if (sceneSessionOfLocked(monitorId).session != nullptr) {
            retryOnShortageLocked(Relief::KeptStills, [&] {
                prepareSceneViewLocked(session, drawnOn.size, drawnOn.placement, std::chrono::steady_clock::now(),
                                       postProcessing, we::CanvasShortfall::DrawSmaller);
            });
            joining.view = session.renderer->viewFor(drawnOn.size.width, drawnOn.size.height, drawnOn.placement);
        }
        session.members.reserve(session.members.size() + 1);
        leaveSceneSessionLocked(monitorId, SceneGivenBack::LastScreenLeft);
        session.members.push_back(std::move(joining));
        joinedSceneSessionLocked(monitorId);
        return session;
    };

    if (const SceneSessionRef in = sceneSessionOfLocked(monitorId); in.session != nullptr) {
        SceneSession& session = *in.session;
        std::vector<we::Setting> wanted = sceneSettings(session.declared, properties, build.ignored);
        if (wanted == session.settings) return session;
        const bool alone = session.members.size() == 1;
        if (!alone) own.wanted = wanted;
        if (SceneSession* other = sharing(session.opened, wanted, in.id)) {
            try {
                return join(*other);
            } catch (const std::exception&) {
                // Alone, its own session takes the values instead.
                if (!alone || classifyFailure().gpuFault) throw;
            }
        }
        if (alone) {
            const PlayingBlame applying(session.blame);
            // Told of once the pass has laid the text out with them.
            session.statusOwed = true;
            session.renderer->apply(wanted);
            session.settings = std::move(wanted);
            return session;
        }
        // Other screens keep these values, so this one is drawn by a session of its own from here on.
        // It stays in theirs until that one is built, and while it cannot be: the caller sees to
        // that, and a build that failed for these values with nothing given back since is not
        // run again.
        const std::optional<SceneSession::Member::Kept>& kept = session.member(monitorId)->kept;
        if (kept && kept->wanted == own.wanted && kept->givenBack == m_givenBack) {
            own.notTried = true;
            return session;
        }
    }

    startSceneCompilerLocked(breaks);
    openSceneLocked(build, properties, breaks);
    if (SceneSession* other = sharing(build.item->opened, build.settings, 0)) return join(*other);

    while (scenes.sessions.size() >= kMaxSceneSessions) {
        // One nothing wants gives its textures back and keeps its picture.
        if (releaseIdleSceneSessionLocked(SceneGivenBack::SceneLimit)) continue;
        // A limit of this daemon's, so it answers for it; freeing memory would not lift it.
        throw ResourceExhausted("this daemon draws at most " + std::to_string(kMaxSceneSessions) +
                                " scenes at once and every one of them is in use; stop one to draw " + path);
    }

    SceneSession built = buildSceneLocked(build, drawnOn, breaks, [&](SceneSession& made) {
        made.members = {SceneSession::Member{monitorId, wallpaperSeq}};
        // All its first frame needs, while the session it shared can still draw it. Looked up on each attempt,
        // as that one may end between them.
        const SceneSession* shared = sceneSessionOfLocked(monitorId).session;
        if (shared == nullptr) return;
        const SteadyTime now = std::chrono::steady_clock::now();
        made.elapsed = shared->time(now);
        prepareSceneViewLocked(made, drawnOn.size, drawnOn.placement, now, postProcessing, we::CanvasShortfall::DrawSmaller);
        made.members.front().view = made.renderer->viewFor(drawnOn.size.width, drawnOn.size.height, drawnOn.placement);
    });
    // A screen carries on from its own place in the scene, the one it shows (taken below) or left,
    // rather than jump to another's. One new to it starts in step with a session showing it with
    // these values -- one keeping canvases, or it would have joined it -- and looked for after the
    // build, which may have freed it. Pausing or hiding either can still part their clocks.
    std::optional<double> resumeAt;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        // Where it stood when this screen was last drawn by a session: read here, as the one it shared may
        // have ended during the build.
        if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) {
            const auto& left = it->second.sceneLeftAt;
            if (left && left->forSeq == wallpaperSeq) resumeAt = left->seconds;
        }
    }
    if (resumeAt) {
        built.elapsed = *resumeAt;
    } else if (const SceneSession* peer = showing(built.opened, built.settings, 0, false)) {
        built.elapsed = peer->time(std::chrono::steady_clock::now());
    }

    // The clock of the session it shared has run on through the build, and this one starts in step.
    if (const SceneSessionRef shared = sceneSessionOfLocked(monitorId); shared.session != nullptr) {
        built.elapsed = shared.session->time(std::chrono::steady_clock::now());
        leaveSceneSessionLocked(monitorId, SceneGivenBack::LastScreenLeft);
    }
    SceneSession& made = scenes.sessions.emplace(++scenes.lastSessionId, std::move(built)).first->second;
    joinedSceneSessionLocked(monitorId);
    return made;
}

void WallpaperManager::startSceneCompilerLocked(PassBreaks& breaks) {
    SceneState& scenes = *m_scenes;
    if (!scenes.compiler) {
        const std::filesystem::path program =
            m_config.shaderCompiler.empty() ? defaultShaderCompilerPath() : m_config.shaderCompiler;
        std::optional<we::ShaderCache> cache;
        if (!m_config.shaderCacheDir.empty()) cache.emplace(m_config.shaderCacheDir);
        auto made = we::ShaderCompiler::create(program, std::move(cache));
        if (!made) throw std::runtime_error("a scene cannot be drawn without the shader compiler: " + made.error());
        scenes.compiler.emplace(std::move(*made));
    }
    // The daemon's, not this pass's: one still starting when the pass is given up is there for the next.
    if (!scenes.compiler->started()) {
        std::expected<void, std::string> ready;
        breaks.await([&](std::stop_token stop) { ready = scenes.compiler->start(std::move(stop)); });
        // The daemon's own to answer for: its install is missing a part, whatever the item.
        if (!ready) throw std::runtime_error("a scene cannot be drawn without the shader compiler: " + ready.error());
    }
}

void WallpaperManager::openSceneLocked(SceneBuild& build, const WallpaperProperties& properties, PassBreaks& breaks) {
    retryOnShortageLocked(Relief::KeptStillsThenIdleSession, [&] {
        const SceneBuild::Named named(m_config.stateDir, build);
        build.ignored = 0;
        breaks.await([&](std::stop_token) { build.item.emplace(openSceneItem(build.path)); });
        build.settings = sceneSettings(build.item->declared, properties, build.ignored);
    });
}

void WallpaperManager::readSceneLocked(SceneBuild& build, PassBreaks& breaks) {
    retryOnShortageLocked(Relief::KeptStillsThenIdleSession, [&] {
        const SceneBuild::Named named(m_config.stateDir, build);
        breaks.await([&](std::stop_token) { build.scene.emplace(readSceneOf(*build.item, build.path)); });
    });
}

WallpaperManager::SceneSession WallpaperManager::buildSceneLocked(SceneBuild& build, const SceneTarget& drawnOn,
                                                                  PassBreaks& breaks,
                                                                  const std::function<void(SceneSession&)>& ready) {
    we::SceneRenderer::FirstTarget first{drawnOn.size.width, drawnOn.size.height, drawnOn.placement, {}};
    PostProcessing postProcessing = kDefaultPostProcessing;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        postProcessing = postProcessingLocked();
        // One connected later and larger gets canvases as large as the room left allows, and is counted
        // when the scene is next built.
        for (const auto& [name, boundId] : m_outputs) {
            if (const auto size = m_outputSizes.find(name); size != m_outputSizes.end()) {
                first.screens.push_back({size->second.width, size->second.height});
            }
        }
    }
    SceneSession built;
    built.path = build.path;
    built.blame = playingBlameLine(build.monitorId, build.path);
    built.blamed = build.monitorId;
    built.opened = build.item->opened;
    built.declared = build.item->declared;
    built.settings = build.settings;
    if (!build.scene) readSceneLocked(build, breaks);
    retryOnShortageLocked(Relief::KeptStillsThenIdleSession, [&] {
        const SceneBuild::Named named(m_config.stateDir, build);
        // What a try before this one built goes first.
        built.renderer.reset();
        built.renderer = std::make_unique<we::SceneRenderer>(
            *m_device, *build.scene, build.item->files, *m_scenes->compiler, build.settings, first, breaks,
            we::SceneMemory{.limit = std::nullopt, .textures = build.textures});
        built.renderer->setPostProcessing(postProcessing);
        if (ready) ready(built);
        // For the line below. The screens are told by the pass that first draws with it, if it is put to use.
        built.status = statusOf(*built.renderer);
    });

    const we::SceneRenderer::TextureMemory& textures = built.renderer->textureMemory();
    const double buildMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - build.started).count();
    std::printf("wallpaperx-daemon: monitor %d scene built in %.0f ms: canvas %ux%u, textures %.1f MiB (%zu at half "
                "size), %s%s%s%s\n",
                build.monitorId, buildMs, built.renderer->canvasWidth(), built.renderer->canvasHeight(),
                static_cast<double>(textures.held) / (1 << 20), textures.shrunk.size(),
                built.status.moving() ? "moving" : "still", built.status.partlySupported.empty() ? "" : "; ",
                built.status.partlySupported.c_str(),
                build.ignored == 0 ? "" : "; some property values are not of their setting's kind and were left at the item's own");
    std::fflush(stdout);
    return built;
}

std::vector<WallpaperManager::SceneOnScreen> WallpaperManager::scenesToChangeLocked(TextureResolution from,
                                                                                    TextureResolution to) {
    const auto at = [](const we::TexturesUnder& under, TextureResolution resolution) {
        return under[static_cast<std::size_t>(resolution)];
    };
    const auto differs = [&](const we::TexturesUnder& under) { return at(under, from) != at(under, to); };
    const auto requireFits = [&](const we::TexturesUnder& under, int monitorId) {
        if (at(under, to)) return;
        throw WallpaperContentError(std::format("the scene on monitor {} would need more graphics memory than the limit for one "
                                                "scene on this graphics card, {} MiB",
                                                monitorId, we::sceneMemoryLimit(*m_device) >> 20));
    };
    std::vector<SceneOnScreen> scenes;
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    for (const auto& [id, session] : m_scenes->sessions) {
        const we::TexturesUnder& under = session.renderer->texturesUnder();
        if (!differs(under)) continue;
        SceneOnScreen scene;
        scene.session = id;
        scene.smaller = at(under, to) < at(under, from);
        scene.build.path = session.path;
        scene.build.settings = session.settings;
        for (const SceneSession::Member& member : session.members) {
            const auto it = m_monitors.find(member.monitorId);
            if (it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq) continue;
            requireFits(under, member.monitorId);
            scene.build.shownHere = it->second.sceneBuilt.forSeq == member.wallpaperSeq;
            scene.members.push_back(SceneSession::Member{member.monitorId, member.wallpaperSeq, std::nullopt, member.kept});
        }
        // Also with no screen left in it, as it is to go with the others.
        scenes.push_back(std::move(scene));
    }
    // And a picture that stays up though what drew it has been given back.
    for (const auto& [monitorId, state] : m_monitors) {
        const MonitorState::SceneBuilt& built = state.sceneBuilt;
        if (drawableType(state.type) != Drawable::Scene || !state.hasFrame || built.forSeq != state.wallpaperSeq ||
            sceneSessionOfLocked(monitorId).session != nullptr || !differs(built.texturesUnder)) {
            continue;
        }
        requireFits(built.texturesUnder, monitorId);
        SceneOnScreen scene;
        scene.build.path = state.path;
        scene.build.shownHere = true;
        scene.properties = state.properties;
        scene.members.push_back(SceneSession::Member{monitorId, state.wallpaperSeq});
        scenes.push_back(std::move(scene));
    }
    return scenes;
}

void WallpaperManager::prepareScreensLocked(SceneSession& session) {
    struct Screen {
        SceneSession::Member* member;
        SceneTarget on;
    };
    std::vector<Screen> screens;
    PostProcessing postProcessing = kDefaultPostProcessing;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        postProcessing = postProcessingLocked();
        for (SceneSession::Member& member : session.members) {
            const auto it = m_monitors.find(member.monitorId);
            if (it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq) continue;
            screens.push_back({&member, {targetSizeLocked(member.monitorId), placement(it->second.properties)}});
        }
    }
    const SteadyTime now = std::chrono::steady_clock::now();
    session.renderer->setTime(session.time(now));
    // Named first, or preparing one would free what was prepared for another.
    std::vector<we::SceneRenderer::View> views;
    for (const auto& [member, on] : screens) {
        member->view = session.renderer->viewFor(on.size.width, on.size.height, on.placement);
        views.push_back(*member->view);
    }
    session.renderer->keep(views);
    for (const auto& [member, on] : screens) {
        prepareSceneViewLocked(session, on.size, on.placement, now, postProcessing, we::CanvasShortfall::DrawSmaller);
    }
}

void WallpaperManager::rebuildSceneLocked(SceneOnScreen& scene, TextureResolution textures,
                                          std::map<uint64_t, SceneSession>& made, PassBreaks& breaks) {
    for (auto& [id, session] : made) {
        if (session.path != scene.build.path || session.opened != scene.build.item->opened ||
            session.settings != scene.build.settings || session.renderer->keepsCanvases()) {
            continue;
        }
        const std::size_t before = session.members.size();
        session.members.insert(session.members.end(), scene.members.begin(), scene.members.end());
        try {
            retryOnShortageLocked(Relief::KeptStillsThenIdleSession, [&] { prepareScreensLocked(session); });
        } catch (...) {
            session.members.resize(before);
            throw;
        }
        return;
    }
    SceneTarget drawnOn;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const MonitorState& state = m_monitors.at(scene.build.monitorId);
        drawnOn = {targetSizeLocked(scene.build.monitorId), placement(state.properties)};
    }
    scene.build.textures = textures;
    scene.build.started = std::chrono::steady_clock::now();
    made.emplace(++m_scenes->lastSessionId, buildSceneLocked(scene.build, drawnOn, breaks, [&](SceneSession& built) {
                     built.members = scene.members;
                     built.elapsed = sceneTimeLocked(scene);
                     prepareScreensLocked(built);
                 }));
}

double WallpaperManager::sceneTimeLocked(const SceneOnScreen& scene) {
    if (scene.session) {
        if (const auto it = m_scenes->sessions.find(*scene.session); it != m_scenes->sessions.end()) {
            return it->second.time(std::chrono::steady_clock::now());
        }
    }
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    for (const SceneSession::Member& member : scene.members) {
        const auto it = m_monitors.find(member.monitorId);
        if (it == m_monitors.end()) continue;
        const auto& left = it->second.sceneLeftAt;
        if (left && left->forSeq == member.wallpaperSeq) return left->seconds;
    }
    return 0;
}

WallpaperManager::SettingCommit WallpaperManager::changeTexturesLocked(TextureResolution to, OtherWork* other,
                                                                       std::vector<int>& redraw) {
    std::string json = toJsonText(to);
    TextureResolution from = kDefaultTextureResolution;
    bool stopped = false;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        from = textureResolutionLocked();
        if (from == to) return commitSettingLocked(m_textureResolution, std::move(json));
        stopped = m_stop.inForce();
    }
    std::vector<SceneOnScreen> scenes = scenesToChangeLocked(from, to);
    std::map<uint64_t, SceneSession> made;

    // The screen whose scene is worked on, for the reason to name.
    std::optional<int> workingOn;
    // Runs `work`, giving way for the first of the scene's screens; not at all once none shows it any more.
    const auto forItsScreens = [&](SceneOnScreen& scene, const auto& work) {
        while (!scene.members.empty()) {
            scene.build.monitorId = scene.members.front().monitorId;
            workingOn = scene.build.monitorId;
            PassBreaks breaks(*this, other, scene.members.front().monitorId, scene.members.front().wallpaperSeq);
            try {
                return work(breaks);
            } catch (const BuildAbandoned& abandoned) {
                if (abandoned.why != BuildAbandoned::Why::Replaced) throw;
                scene.members.erase(scene.members.begin());
            }
        }
    };
    const auto rebuild = [&](SceneOnScreen& scene, TextureResolution textures) {
        forItsScreens(scene, [&](PassBreaks& breaks) { rebuildSceneLocked(scene, textures, made, breaks); });
    };
    // Has the sessions made draw their screens from here on, each owed a pass to do it.
    const auto takeOver = [&] {
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            for (auto& [id, session] : made) {
                std::erase_if(session.members, [&](const SceneSession::Member& member) {
                    const auto it = m_monitors.find(member.monitorId);
                    return it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq;
                });
                // Where the session each takes the place of stood as it was given back, whose clock ran on
                // until then.
                for (const SceneSession::Member& member : session.members) {
                    const auto& left = m_monitors.at(member.monitorId).sceneLeftAt;
                    if (!left || left->forSeq != member.wallpaperSeq) continue;
                    session.elapsed = left->seconds;
                    break;
                }
            }
        }
        std::erase_if(made, [](const auto& entry) { return entry.second.members.empty(); });
        for (auto& [id, session] : made) {
            blameFirstMember(session);
            for (const SceneSession::Member& member : session.members) joinedSceneSessionLocked(member.monitorId);
        }
        m_scenes->sessions.merge(made);
    };
    const auto owePassLocked = [&](const SceneOnScreen& scene) {
        for (const SceneSession::Member& member : scene.members) {
            const auto it = m_monitors.find(member.monitorId);
            if (it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq) continue;
            ++it->second.requestSeq;
            redraw.push_back(member.monitorId);
        }
    };

    SettingCommit committed = SettingCommit::Skipped;
    try {
        try {
            if (!stopped) {
                // All that can be found wrong without the memory, before any is given back.
                for (SceneOnScreen& scene : scenes) {
                    forItsScreens(scene, [&](PassBreaks& breaks) {
                        startSceneCompilerLocked(breaks);
                        if (scene.session) {
                            std::vector<we::Setting> held = scene.build.settings;
                            openSceneLocked(scene.build, {}, breaks);
                            scene.build.settings = std::move(held);
                        } else {
                            openSceneLocked(scene.build, scene.properties, breaks);
                        }
                        readSceneLocked(scene.build, breaks);
                    });
                }
                for (SceneOnScreen& scene : scenes) {
                    if (!scene.session || !scene.smaller || scene.members.empty()) continue;
                    const auto it = m_scenes->sessions.find(*scene.session);
                    // Of an item changed on disk since, what it takes now is not known before it is built, and
                    // the old one could not be had back.
                    if (it == m_scenes->sessions.end() || it->second.opened != scene.build.item->opened) continue;
                    releaseSceneSessionLocked(*scene.session, SceneGivenBack::Textures);
                    scene.gaveBack = true;
                }
                for (SceneOnScreen& scene : scenes) rebuild(scene, to);
            }
        } catch (const BuildAbandoned& abandoned) {
            if (abandoned.why == BuildAbandoned::Why::Stopping) throw std::runtime_error("the daemon is stopping");
            // Every scene has been given back for another application, and is built when that ends.
            made.clear();
        }
        workingOn.reset();
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        committed = commitSettingLocked(m_textureResolution, std::move(json));
    } catch (const std::exception&) {
        const RenderFailure failure = classifyFailure();
        if (failure.gpuFault) recordHealth(&DaemonHealth::gpu, HealthStatus::Fail, failure.error);
        made.clear();
        const std::string why =
            workingOn ? std::format("the scene on monitor {} could not be built with it: {}", *workingOn, failure.error)
                      : failure.error;
        try {
            for (SceneOnScreen& scene : scenes) {
                if (!scene.gaveBack || failure.gpuFault) continue;
                try {
                    rebuild(scene, from);
                } catch (const std::exception& e) {
                    // Its picture stays up, and a pass tries again where it moves.
                    std::fprintf(stderr, "wallpaperx-daemon: a scene given back to make room could not be built again: %s\n",
                                 sanitizeForLog(e.what(), 1024).c_str());
                }
            }
        } catch (const BuildAbandoned&) {
            made.clear();
        }
        takeOver();
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            for (const SceneOnScreen& scene : scenes) {
                // Built again: its screens are in one session, whichever of them have another wallpaper by now.
                const bool back = std::ranges::any_of(scene.members, [this](const SceneSession::Member& member) {
                    return sceneSessionOfLocked(member.monitorId).session != nullptr;
                });
                if (scene.gaveBack && back) owePassLocked(scene);
            }
        }
        throw std::runtime_error(why);
    }

    for (const SceneOnScreen& scene : scenes) {
        if (scene.session) releaseSceneSessionLocked(*scene.session, SceneGivenBack::Textures);
    }
    takeOver();
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    for (const SceneOnScreen& scene : scenes) owePassLocked(scene);
    // One that failed, for itself or for memory, may be had with the other resolution.
    for (auto& [monitorId, state] : m_monitors) {
        if (drawableType(state.type) != Drawable::Scene || state.quarantined || state.lastError.empty() ||
            state.lastErrorFault == Fault::Daemon || state.requestSeq != state.servicedSeq) {
            continue;
        }
        ++state.requestSeq;
        redraw.push_back(monitorId);
    }
    return committed;
}

void WallpaperManager::releaseSceneSessionLocked(uint64_t sessionId, SceneGivenBack why) {
    const auto it = m_scenes->sessions.find(sessionId);
    if (it == m_scenes->sessions.end()) return;
    const SteadyTime now = std::chrono::steady_clock::now();
    {
        const double at = it->second.time(now);
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const SceneSession::Member& member : it->second.members) {
            if (const auto state = m_monitors.find(member.monitorId); state != m_monitors.end()) {
                member.rememberTimeLocked(state->second, at);
            }
        }
    }
    logSceneGivenBack(it->second, it->second.screens(), why, now);
    m_scenes->sessions.erase(it);
    ++m_givenBack;
}

bool WallpaperManager::releaseIdleSceneSessionLocked(SceneGivenBack why) {
    std::optional<uint64_t> victim;
    SteadyTime since = SteadyTime::max();
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const auto& [id, session] : m_scenes->sessions) {
            if (!session.idleSince || *session.idleSince >= since) continue;
            // A pass asked for since the round that found it idle will draw with it.
            const bool owed = std::ranges::any_of(session.members, [this](const SceneSession::Member& member) {
                const auto it = m_monitors.find(member.monitorId);
                return it != m_monitors.end() && it->second.wallpaperSeq == member.wallpaperSeq &&
                       it->second.requestSeq != it->second.servicedSeq;
            });
            if (owed) continue;
            victim = id;
            since = *session.idleSince;
        }
    }
    if (!victim) return false;
    releaseSceneSessionLocked(*victim, why);
    return true;
}

void WallpaperManager::settleSceneStatusLocked(SceneSession& session) noexcept {
    try {
        session.status = statusOf(*session.renderer);
        for (const SceneSession::Member& member : session.members) {
            const auto it = m_monitors.find(member.monitorId);
            if (it == m_monitors.end() || it->second.sceneBuilt.forSeq != member.wallpaperSeq) continue;
            SceneStatus& told = it->second.sceneBuilt.status;
            SceneStatus now = session.status;
            now.settingsNotApplied = told.settingsNotApplied;
            if (now == told) continue;
            told = std::move(now);
            m_pictureReportOwed = true;
        }
        session.statusOwed = session.renderer->textShort();
    } catch (const std::exception&) {
        session.statusOwed = true;
        std::fputs("wallpaperx-daemon: no memory to say what a scene does not draw; said again with a later frame\n", stderr);
    }
}

bool WallpaperManager::dropRetiredScenePartsLocked() {
    bool dropped = false;
    for (auto& [id, session] : m_scenes->sessions) {
        if (!session.renderer->holdsRetired()) continue;
        session.renderer->dropRetired();
        dropped = true;
    }
    return dropped;
}

void WallpaperManager::prepareSceneViewLocked(SceneSession& session, OutputSize size, const Placement& drawnWith,
                                              SteadyTime now, PostProcessing postProcessing, we::CanvasShortfall shortfall) {
    // Text is drawn again here, from the item's own fonts.
    const PlayingBlame drawing(session.blame);
    session.renderer->place(drawnWith);
    session.renderer->setTime(session.time(now));
    if (session.renderer->setPostProcessing(postProcessing)) session.statusOwed = true;
    session.renderer->prepare(size.width, size.height, shortfall);
}

void WallpaperManager::drawSceneLocked(SceneSession& session, int monitorId, const OffscreenTarget& target,
                                       const Placement& drawnWith, SteadyTime now, SteadyTime slot) {
    SceneSession::Member& member = *session.member(monitorId);
    we::SceneRenderer& renderer = *session.renderer;
    // As prepared, so the text laid out then is what this moment shows.
    const double at = renderer.time();
    m_targets->render(renderer, target);
    session.lastDrawn = now;
    member.view = renderer.viewFor(target.width, target.height, drawnWith);
    member.drawn = SceneSession::Member::Drawn{drawnWith, at, renderer.nextChange(), slot};
}

void WallpaperManager::advanceScenesLocked(ClockRound& round) {
    SceneState& scenes = *m_scenes;
    const auto sooner = [&round](SteadyTime at) {
        if (!round.nextDue || at < *round.nextDue) round.nextDue = at;
    };
    struct Screen {
        SceneSession::Member* member = nullptr;
        uint64_t playing = 0;
        std::chrono::nanoseconds interval{};
    };
    struct Drawing {
        int monitorId = 0;
        uint64_t wallpaperSeq = 0;
    };

    for (auto next = scenes.sessions.begin(); next != scenes.sessions.end();) {
        const uint64_t sessionId = next->first;
        SceneSession& session = (next++)->second;

        // What each screen lets the session do, for the whole round, as a video's round takes it.
        std::array<Screen, kMaxMonitors> screens;
        std::size_t playing = 0;
        bool moving = false;
        bool paused = false;
        bool owed = false;
        std::bitset<kMaxMonitors> gone;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            std::erase_if(session.members, [&](const SceneSession::Member& member) {
                const auto it = m_monitors.find(member.monitorId);
                const bool stays = it != m_monitors.end() && it->second.wallpaperSeq == member.wallpaperSeq &&
                                   drawableType(it->second.type) == Drawable::Scene;
                if (!stays) gone.set(static_cast<size_t>(member.monitorId));
                return !stays;
            });
            for (SceneSession::Member& member : session.members) {
                MonitorState& state = m_monitors.at(member.monitorId);
                const Motion motion = motionLocked(member.monitorId, member.wallpaperSeq);
                moving = moving || motion != Motion::Stopped;
                paused = paused || pausedInSightLocked(member.monitorId);
                // Whatever its motion: a pass is coming that draws with this session.
                owed = owed || state.requestSeq != state.servicedSeq;
                // Stopped play ends the stretch the next frame's time is counted from.
                if (motion != Motion::Playing) state.cleanPlay.lastShown.reset();
                if (motion != Motion::Playing || playing == screens.size()) continue;
                screens[playing++] =
                    Screen{&member, state.requestSeq, seconds(1.0 / targetRateLocked(member.monitorId))};
            }
        }
        const bool left = gone.any();
        if (left) ++m_givenBack;
        if (session.members.empty()) {
            logSceneGivenBack(session, gone, SceneGivenBack::LastScreenLeft, std::chrono::steady_clock::now());
            scenes.sessions.erase(sessionId);
            continue;
        }
        if (left) {
            blameFirstMember(session);
            keepSceneViewsLocked(session);
        }

        // The clock stops with the last screen that moves, and no frame is due while it stands.
        const SteadyTime now = std::chrono::steady_clock::now();
        if (moving) {
            session.run(now);
        } else {
            session.stop(now);
        }
        const double sceneNow = session.time(now);
        // When the picture changes, or once the cap allows it if that is later; past when that is past.
        const auto dueOf = [&](const Screen& screen) {
            const SceneSession::Member::Drawn& drawn = *screen.member->drawn;
            return std::max(drawn.slot + screen.interval, now + seconds(*drawn.next - sceneNow));
        };

        bool changes = false;
        // Whose frame a failure costs, and whether the renderer was drawing when it came: one that
        // threw mid-frame is not drawn with again, by any screen.
        std::optional<Drawing> drawing;
        bool broken = false;
        // Saved as this session's turn ends, however it ends, and so outside the state lock.
        CleanPlayCredits playedClean(m_playing);
        try {
            // Inside the try, so it is withdrawn before the failure path frees the session it names.
            const PlayingBlame working(session.blame);
            for (std::size_t i = 0; i < playing; ++i) {
                const Screen& screen = screens[i];
                SceneSession::Member& member = *screen.member;
                if (!member.changes()) continue;
                changes = true;
                const SteadyTime due = dueOf(screen);
                if (due > now) {
                    sooner(due);
                    continue;
                }
                drawing = Drawing{member.monitorId, member.wallpaperSeq};
                // Checked and drawn under one acquisition, as a render's commit is.
                std::lock_guard<std::mutex> stateLock(m_stateMutex);
                const auto state = m_monitors.find(member.monitorId);
                if (state == m_monitors.end() || playingSeqLocked(member.monitorId, member.wallpaperSeq) != screen.playing) {
                    if (state != m_monitors.end()) state->second.cleanPlay.lastShown.reset();
                    drawing.reset();
                    continue;
                }
                flattenHolds(state->second.holds, scenes.held);
                const OffscreenTarget* target = m_targets->nextUnheld(member.monitorId, scenes.held);
                // The reserve exportCurrentFrame() keeps makes this unreachable; the frame waits.
                if (target == nullptr) {
                    sooner(now + screen.interval);
                    drawing.reset();
                    continue;
                }
                // Built by the pass that drew this screen and kept since, so this finds it; were it
                // gone, building it again can fail without harm to the renderer.
                const Placement drawnWith = member.drawn->placement;
                prepareSceneViewLocked(session, {target->width, target->height}, drawnWith, now, postProcessingLocked(),
                                       we::CanvasShortfall::DrawSmaller);
                // The text a pass had no memory for is there now, and the note a pass could not give.
                if (session.statusOwed && !session.renderer->textShort()) settleSceneStatusLocked(session);
                // A frame drawn more than its interval late is not clean play, and takes the place nearest to
                // now among those an interval apart from when it was due, so the next comes no sooner than
                // half an interval from now. Any other keeps its own place: moved on, a screen always a
                // little late would miss every other frame.
                const std::chrono::nanoseconds late = now - due;
                const bool onTime = late <= screen.interval;
                const SteadyTime slot =
                    onTime ? due : due + (late + screen.interval / 2) / screen.interval * screen.interval;
                broken = true;
                drawSceneLocked(session, member.monitorId, *target, drawnWith, now, slot);
                broken = false;
                round.shown.push_back(
                    ClockRound::Shown{member.monitorId, commitFrameLocked(state->second, *target, drawnWith)});
                // A frame shown is the scene working, so the retries start again from here.
                playbackBudgetLocked(state->second) = {state->second.wallpaperSeq};
                if (creditCleanPlayLocked(state->second, now, onTime)) playedClean.add(member.monitorId);
                drawing.reset();
                if (member.changes()) sooner(dueOf(screen));
            }
        } catch (const std::exception&) {
            const RenderFailure failure = classifyFailure();
            if (failure.gpuFault) recordHealth(&DaemonHealth::gpu, HealthStatus::Fail, failure.error);
            // A failed device is every screen's. Any other failure is the screen's being drawn: the
            // others keep their pictures, and where the renderer went with it the round's end asks
            // for those that move to be built again.
            std::bitset<kMaxMonitors> failed;
            if (broken || failure.gpuFault || !drawing) {
                std::bitset<kMaxMonitors> failing;
                if (drawing && !failure.gpuFault) failing.set(static_cast<size_t>(drawing->monitorId));
                failed = closeFailedSceneSessionLocked(sessionId, failure, failing);
            } else {
                leaveSceneSessionLocked(drawing->monitorId, SceneGivenBack::Failed);
                sooner(now);
            }
            if (drawing && !failure.gpuFault &&
                failSceneScreenLocked(drawing->monitorId, drawing->wallpaperSeq, failure, round)) {
                failed.set(static_cast<size_t>(drawing->monitorId));
            }
            // A frame this round committed and a GPU fault then took is not announced.
            std::erase_if(round.shown, [&](const ClockRound::Shown& s) { return failed.test(static_cast<size_t>(s.monitorId)); });
            continue;
        }
        // What this turn's frames replaced -- canvases, text pictures -- is held until they are done. The
        // next frame's prepare frees it without a wait; with none coming soon, this does, waiting for them.
        const bool frameSoon = std::any_of(screens.begin(), screens.begin() + static_cast<std::ptrdiff_t>(playing),
                                           [&](const Screen& s) { return s.member->changes() && dueOf(s) < now + kRetiredHeld; });
        if (!frameSoon && session.renderer->holdsRetired()) keepSceneViewsLocked(session);

        if (changes || owed) {
            session.idleSince.reset();
            continue;
        }
        // Nothing wants it, now or ever as things stand. What it holds is kept for as long as coming
        // back to it is likely, then given back; the pictures on screen stay. A video session's
        // waits, and one more: a scene nothing changes in, on a screen that is looked at, is kept as
        // long as a still's decoded picture is.
        if (!session.idleSince) session.idleSince = now;
        const bool watchedStill = moving && !paused;
        const SteadyTime releaseAt = watchedStill ? *session.idleSince + m_config.stillKeptFor
                                                  : idleReleaseAt(session.idleSince, now, paused);
        if (now < releaseAt) {
            sooner(releaseAt);
        } else {
            releaseSceneSessionLocked(sessionId, watchedStill ? SceneGivenBack::StillKept : SceneGivenBack::Idle);
        }
    }

    // A scene that would be moving and has no session: freed while it stood still, or closed by
    // another screen's failure, and only a pass builds it again. The pass either builds one or
    // records a failure, which takes the frame, and both end this.
    //
    // And one kept in a shared session with something given back since the build of its own failed,
    // or left alone in it, where its values are simply applied: once for each time that is so,
    // since the pass builds it, records the count afresh, or fails and takes it out.
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (m_health.gpu.status == HealthStatus::Fail) return;
    for (auto& [monitorId, state] : m_monitors) {
        if (drawableType(state.type) != Drawable::Scene) continue;
        bool owed = false;
        if (SceneSession* session = sceneSessionOfLocked(monitorId).session; session == nullptr) {
            owed = state.sceneLeftAt && state.sceneLeftAt->forSeq == state.wallpaperSeq && state.sceneLeftAt->moves &&
                   playingSeqLocked(monitorId, state.wallpaperSeq);
        } else {
            const SceneSession::Member& member = *session->member(monitorId);
            owed = member.kept && (member.kept->givenBack != m_givenBack || session->members.size() == 1) &&
                   member.wallpaperSeq == state.wallpaperSeq && state.requestSeq == state.servicedSeq;
        }
        if (!owed) continue;
        round.retry.push_back(monitorId);
        ++state.requestSeq;
    }
}

bool WallpaperManager::failSceneScreenLocked(int monitorId, uint64_t wallpaperSeq, const RenderFailure& failure,
                                             ClockRound& round) {
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(monitorId);
        if (it == m_monitors.end() || it->second.wallpaperSeq != wallpaperSeq) return false;
        recordFailureLocked(it->second, failure.error, failure.fault());
        // Left owing a render while the budget lasts, for a video's reason: a frame dropped with
        // none owed is a screen blank until the user acts. The pass builds the scene again.
        if (playbackBudgetLocked(it->second).spend(failure.fault())) {
            round.retry.push_back(monitorId);
            ++it->second.requestSeq;
        }
    }
    std::fprintf(stderr, "wallpaperx-daemon: monitor %d stopped drawing its scene: %s\n", monitorId,
                 sanitizeForLog(failure.error, 1024).c_str());
    releaseTarget(monitorId);
    return true;
}

}  // namespace wallpaperx
