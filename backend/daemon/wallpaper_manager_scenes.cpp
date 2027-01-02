// SPDX-License-Identifier: GPL-3.0-or-later

// WallpaperManager's Wallpaper Engine scenes: the sessions screens share, and their clock.

#include "scene_sessions.h"

#include "chosen_picture.h"
#include "crash_record.h"
#include "log_escape.h"
#include "pass_breaks.h"
#include "scene_preparer.h"
#include "vulkan/device.h"
#include "vulkan/offscreen.h"
#include "wallpaper_file.h"

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <system_error>
#include <thread>
#include <utility>

namespace wallpaperx {

namespace {

using SteadyTime = std::chrono::steady_clock::time_point;

// The longest what a frame replaced is left for the next frame to free, rather than waiting for the GPU.
constexpr std::chrono::seconds kRetiredHeld{5};

// How long after a frame of a scene with scripts another is taken for coming.
constexpr std::chrono::seconds kScriptedFrameSoon{1};

static_assert(WallpaperManager::kMaxMonitors <= static_cast<int>(we::SceneRenderer::kMaxViews),
              "the view of every screen sharing a scene can be kept at once");

// `values`, but for the pictures the user chose, which are as in `built`.
std::vector<we::Setting> withPicturesOf(std::vector<we::Setting> values, const std::vector<we::Setting>& built) {
    for (we::Setting& value : values) {
        if (value.type != we::Setting::Type::SceneTexture) continue;
        const auto was = std::ranges::find(built, value.name, &we::Setting::name);
        if (was != built.end()) value.value = was->value;
    }
    return values;
}

// What a disk that was asleep, or a share across a slow network, may take to answer.
constexpr std::chrono::seconds kFileAnswers{10};

// One look at a file. On a thread of its own, left to itself once given up: nothing ends a thread that waits for a share whose machine
// has gone.
struct FileLook {
    std::mutex mutex;
    std::condition_variable_any changed;
    std::optional<ChosenFile> found;
    bool givenUp = false;

    // Read as well, since what a share said of a file lately is known without asking it.
    static ChosenFile look(const std::string& path) {
        struct stat is {};
        if (::stat(path.c_str(), &is) == 0 && S_ISREG(is.st_mode)) {
            if (const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC); fd >= 0) {
                char first = 0;
                static_cast<void>(::pread(fd, &first, 1, 0));
                ::close(fd);
            }
        }
        return {fileIdentityOf(path)};
    }

    // The one under way for `path`, or a new one.
    static std::shared_ptr<FileLook> at(const std::string& path) {
        struct Running {
            std::mutex mutex;
            std::map<std::string, std::weak_ptr<FileLook>> looks;
        };
        // Never destroyed: a thread left to itself may outlive what is.
        static Running& running = *new Running;
        std::lock_guard<std::mutex> lock(running.mutex);
        std::erase_if(running.looks, [](const auto& entry) { return entry.second.expired(); });
        if (const auto it = running.looks.find(path); it != running.looks.end()) {
            if (auto known = it->second.lock()) return known;
        }
        auto made = std::make_shared<FileLook>();
        running.looks.insert_or_assign(path, made);
        try {
            std::thread([made, path] {
                const ChosenFile found = look(path);
                std::lock_guard<std::mutex> told(made->mutex);
                made->found = found;
                made->changed.notify_all();
            }).detach();
        } catch (const std::system_error&) {
            // No thread to spare, and a look made here could wait without end.
            made->found = ChosenFile{std::nullopt, false};
        }
        return made;
    }

    // Waits until `end`, or until `stop` is asked; not at all for one given up before.
    ChosenFile wait(std::chrono::steady_clock::time_point end, const std::stop_token& stop) {
        std::unique_lock<std::mutex> lock(mutex);
        if (!givenUp) changed.wait_until(lock, stop, end, [this] { return found.has_value(); });
        if (found) return *found;
        givenUp = givenUp || !stop.stop_requested();
        return {std::nullopt, false};
    }
};

// Has `files` hold every file those choose, as it is now where it holds it not yet.
void lookAtChosen(ChosenFiles& files, const std::vector<we::Setting>& values, GiveWay& breaks) {
    std::vector<std::string> paths;
    for (const we::Setting& setting : values) {
        const auto* path = std::get_if<std::string>(&setting.value);
        if (setting.type == we::Setting::Type::SceneTexture && path != nullptr && !path->empty() && !files.contains(*path)) paths.push_back(*path);
    }
    if (paths.empty()) return;
    breaks.await([&](const std::stop_token& stop) {
        std::vector<std::shared_ptr<FileLook>> looks;
        for (const std::string& path : paths) looks.push_back(FileLook::at(path));
        const auto end = std::chrono::steady_clock::now() + kFileAnswers;
        for (std::size_t i = 0; i < paths.size(); ++i) files.emplace(paths[i], looks[i]->wait(end, stop));
    });
}

// Of `files`, for keepShownLocked() and the builder.
constexpr const char* kNoAnswer = "it could not be read in time: its disk or network folder may not be answering";
std::map<std::string, std::string> unanswered(const ChosenFiles& files) {
    std::map<std::string, std::string> why;
    for (const auto& [path, file] : files) {
        if (!file.answers) why.emplace(path, std::string("is not shown, ") + kNoAnswer);
    }
    return why;
}

// SceneStatus::picturesNotShown, of videos too. The reason comes before the path, so it survives the cut.
std::string picturesNotShown(const we::SceneRenderer& renderer) {
    const auto& amiss = renderer.chosenAmiss();
    if (amiss.empty()) return {};
    const std::string more = amiss.size() == 1 ? "" : std::format(" (and {} more)", amiss.size() - 1);
    return sanitizeForLog(std::format("A picture or video you chose {}{}: {}", amiss.front().what, more, amiss.front().path), 1024, LogFraming::Bare);
}

// But for the sentence, which is a screen's own.
SceneStatus statusOf(const we::SceneRenderer& renderer, bool settingsLeftOut) {
    const we::SceneScripts* const scripts = renderer.scripts();
    return SceneStatus{.animated = !renderer.motion().still(),
                       .scripted = scripts != nullptr && scripts->goesOn(),
                       .followsMedia = renderer.followsMedia(),
                       .followsSound = renderer.takesSound(),
                       .followsPointer = renderer.followsPointer(),
                       .picturesNotShown = picturesNotShown(renderer),
                       .settingsLeftOut = settingsLeftOut,
                       .choicesForgotten = scripts != nullptr && scripts->storageAsked()};
}

std::chrono::nanoseconds seconds(double span) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(span));
}

}  // namespace

WallpaperManager::SceneSession::CopiesFailed WallpaperManager::SceneSession::CopiesFailed::of(std::filesystem::path copies,
                                                                                             std::optional<uint64_t> givenBack,
                                                                                             const std::string& error) {
    // Escaped as a failure's reason is where it is recorded; the diagnosis comes first and survives the cut.
    std::string note = sanitizeForLog(std::string("its pictures are drawn as the item holds them, which takes more graphics "
                                                  "memory, because they could not be taken compressed") +
                                          (givenBack ? " (tried again once the daemon has given something back)" : "") + ": " +
                                          error,
                                      1024, LogFraming::Bare);
    return CopiesFailed{std::move(copies), givenBack, std::move(note)};
}

nlohmann::json toJson(const SceneStatus& scene) {
    nlohmann::json out = {{"partly_supported", scene.partlySupported},
                          {"moving", scene.moving()},
                          {"scripted", scene.scripted},
                          {"follows_media", scene.followsMedia},
                          {"follows_sound", scene.followsSound},
                          {"follows_pointer", scene.followsPointer}};
    // Absent, not empty, when the screen is drawn as its own: a note, not a state.
    if (!scene.settingsNotApplied.empty()) out["settings_not_applied"] = scene.settingsNotApplied;
    if (!scene.picturesNotCompressed.empty()) out["pictures_not_compressed"] = scene.picturesNotCompressed;
    if (!scene.picturesNotShown.empty()) out["pictures_not_shown"] = scene.picturesNotShown;
    if (scene.settingsLeftOut) out["settings_left_out"] = we::kSettingsLeftOut;
    if (scene.choicesForgotten) out["choices_forgotten"] = we::kChoicesForgotten;
    return out;
}

WallpaperManager::SceneSessionRef WallpaperManager::sceneSessionOfLocked(int monitorId) {
    for (auto& [id, session] : m_scenes->sessions) {
        if (session.member(monitorId) != nullptr) return {id, &session};
    }
    return {};
}

bool WallpaperManager::anySceneFollowsMediaLocked() const {
    return std::ranges::any_of(m_scenes->sessions, [](const auto& entry) { return entry.second.renderer->followsMedia(); });
}

void WallpaperManager::blameFirstMember(SceneSession& session) noexcept {
    if (session.members.empty() || session.members.front().monitorId == session.blamed) return;
    // Losing the new line to a failed allocation leaves the old one, which still names the item.
    try {
        const int monitorId = session.members.front().monitorId;
        session.blame->line.store(std::make_shared<const std::string>(playingBlameLine(monitorId, session.path)));
        session.blamed = monitorId;
    } catch (const std::bad_alloc&) {
    }
}

void WallpaperManager::noteSceneFailure(const char* what, bool faultIsHealth) noexcept {
    try {
        const RenderFailure failure = classifyFailure();
        if (faultIsHealth && failure.gpuFault) recordHealth(&DaemonHealth::gpu, HealthStatus::Fail, failure.error);
        std::fprintf(stderr, "wallpaperx-daemon: %s: %s\n", what, sanitizeForLog(failure.error, 1024).c_str());
    } catch (const std::exception&) {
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
        const SceneSession::Working drawing(session);
        session.renderer->keep(std::span(views.data(), count));
    } catch (const std::exception&) {
        noteSceneFailure("a scene could not fit what it holds to the screens showing it -- what it could not free stays held, "
                         "and its effects keep their canvases' size, until it is tried again");
    }
}

bool WallpaperManager::fitSceneCanvasesLocked(SceneSession& session, ClockRound& round) {
    try {
        const SceneSession::Working drawing(session);
        if (!session.renderer->fitExactly()) return false;
    } catch (const std::exception&) {
        noteSceneFailure("a scene's effects could not be made the size of the screen; drawn as they were until its size changes again");
        return false;
    }
    // Every screen shows the canvases before until it is drawn again, a playing one too: its next change may be far off.
    bool owed = false;
    const SteadyTime now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    for (SceneSession::Member& member : session.members) {
        const auto it = m_monitors.find(member.monitorId);
        if (it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq) continue;
        owed = true;
        // One owed already draws with them.
        if (it->second.requestSeq != it->second.servicedSeq) continue;
        // The clock draws one it has a frame of, though it stops meanwhile; a pass would run the scripts once more.
        if (member.drawn) {
            member.drawn->refit = true;
            if (!round.nextDue || now < *round.nextDue) round.nextDue = now;
            continue;
        }
        ++it->second.requestSeq;
        round.retry.push_back(member.monitorId);
    }
    return owed;
}

bool WallpaperManager::moveSceneCanvasesLocked(SceneSession& session) noexcept {
    try {
        const SceneSession::Working moving(session);
        return session.renderer->moveCanvases();
    } catch (const std::exception&) {
        noteSceneFailure("a scene's effects could not be brought together with the others' in graphics memory", /*faultIsHealth=*/false);
        return false;
    }
}

void WallpaperManager::putToUseLocked(SceneSession& made) {
    if (made.members.size() == 1) {
        const SceneSession::Member& member = made.members.front();
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(member.monitorId);
        if (it != m_monitors.end() && it->second.sceneLeftAt && it->second.sceneLeftAt->forSeq == member.wallpaperSeq &&
            it->second.sceneLeftAt->pointer) {
            made.renderer->goOnFrom(*it->second.sceneLeftAt->pointer, made.time(std::chrono::steady_clock::now()));
        }
    }
    made.renderer->putToUse();
    // Of an older package in the same folder, which nothing shows any more.
    std::erase_if(m_scenes->sounds, [&](const SceneState::ItemSounds& other) {
        return other.path == made.path && other.opened != made.opened && other.held.expired();
    });
    if (made.renderer->sounds() == nullptr) return;
    const SceneState::ItemSounds* item = m_scenes->soundsOf(made);
    if (item == nullptr || item->held.expired()) takeSoundsLocked(made, std::chrono::steady_clock::now());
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
            case SceneGivenBack::Copies: return "compressed pictures";
            case SceneGivenBack::Chosen: return "another picture chosen for it";
            case SceneGivenBack::Restarted: return "restarted";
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
    const bool moves = session.moves(left);
    const SteadyTime now = std::chrono::steady_clock::now();
    const double at = session.time(now);
    const std::optional<we::PointerKept> pointer = session.pointerKept(at);
    std::erase_if(session.members, [monitorId](const SceneSession::Member& m) { return m.monitorId == monitorId; });
    // Not a screen kept here going its own way while the session stays: that gives back nothing
    // another kept screen was short of.
    if (session.members.empty() || !left.kept) ++m_givenBack;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) left.rememberTimeLocked(it->second, at, moves, pointer);
    }
    if (session.members.empty()) {
        std::bitset<kMaxMonitors> last;
        last.set(static_cast<size_t>(monitorId));
        logSceneGivenBack(session, last, ifLast, now);
        leaveSoundsLocked(session, now);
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
    const std::optional<we::PointerKept> pointer = session.pointerKept(at);
    leaveSoundsLocked(session, now);
    std::bitset<kMaxMonitors> moving;
    for (const SceneSession::Member& member : session.members) moving.set(static_cast<size_t>(member.monitorId), session.moves(member));
    {
        // Named only when the item is what failed, for closeFailedVideoSessionLocked()'s reason.
        std::optional<SceneSession::Working> freeing;
        if (failure.fault() == Fault::File) freeing.emplace(session);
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
            member.rememberTimeLocked(state->second, at, moving.test(static_cast<size_t>(member.monitorId)), pointer);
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
        const bool sameValues = own.wanted && *own.wanted == session->settings;
        const bool forSize = sameValues && !session->suits(drawnOn.size);
        std::string note = sanitizeForLog(
            (own.pictures ? "This screen's scene stays as it was for now, because it could not be built again: "
             : forSize    ? "this screen's scene is laid out for the size of another screen sharing it, because it could not be given a "
                            "scene of its own: "
             : sameValues ? "this screen's scene does not follow the pointer over it -- other screens share it -- because it could "
                            "not be given a scene of its own: "
                          : "this screen's setting values are not applied -- it is drawn with those of the "
                            "screens sharing its scene -- because it could not be given a scene with its own: ") +
                failure.error,
            1024, LogFraming::Bare);
        if (!self.kept || self.kept->note != note) {
            std::fprintf(stderr, "wallpaperx-daemon: monitor %d keeps its scene as %s: %s\n", monitorId,
                         own.pictures ? "it is: it could not be built again"
                                      : "the screens it shares it with show it: it could not be given a session of its own",
                         sanitizeForLog(failure.error, 1024).c_str());
        }
        // The count as it stands after the attempt, as what its own relief freed is no news to it; but
        // what others gave back while it was built is.
        self.kept = SceneSession::Member::Kept{std::move(own.wanted), std::move(note), m_givenBack - breaks.givenBack(), own.pictures,
                                               std::move(own.files)};
    }
    notApplied = session->member(monitorId)->keptSettingsNote();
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
    // The user chose a file again, which may be another one by now. Any other change goes by what is known of them.
    bool again = false;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) {
            properties = it->second.properties;
            again = it->second.filesAgainSeq > it->second.servicedSeq;
            build.shownHere = it->second.sceneBuilt.forSeq == wallpaperSeq;
        }
        // Stays so for the whole pass: only changeTexturesLocked() changes it, on this thread.
        build.textures = textureResolutionLocked();
        postProcessing = postProcessingLocked();
    }
    // A scene whose effects keep canvases is never shared: it is known built before anyone could join it, so such a session
    // holds one screen all its life. Nor one that follows the pointer, which may begin to once shared: the round then parts it.
    const auto showsSame = [&](const SceneSession& session, const SceneItemFiles& opened, const std::vector<we::Setting>& wanted) {
        return sameItem(session, ItemNamed{path, opened}) && session.settings == wanted && session.texturesAs(build.textures) &&
               !anotherNow(session.chosenFiles, own.files);
    };
    const auto showing = [&](const SceneItemFiles& opened, const std::vector<we::Setting>& wanted, uint64_t except,
                             bool joinable) {
        for (auto& [id, session] : scenes.sessions) {
            if (id != except && showsSame(session, opened, wanted) &&
                (!joinable || (!session.renderer->forOneScreen() && session.suits(drawnOn.size)))) {
                return &session;
            }
        }
        return static_cast<SceneSession*>(nullptr);
    };
    const auto sharing = [&](const SceneItemFiles& opened, const std::vector<we::Setting>& wanted, uint64_t except) {
        return showing(opened, wanted, except, true);
    };
    // Scripts that have not answered yet may turn out to follow the pointer, so nothing joins their scene until they do: a
    // screen that could join it otherwise waits for that answer, up to kShareScriptsWait, the other screens drawing meanwhile.
    const auto awaitScripts = [&](const SceneItemFiles& opened, const std::vector<we::Setting>& wanted) {
        const auto unanswered = [&]() -> SceneSession* {
            for (auto& [id, session] : scenes.sessions) {
                const we::SceneScripts* scripts = session.renderer->scripts();
                if (showsSame(session, opened, wanted) && scripts != nullptr &&
                    !scripts->ready() && !session.renderer->carriesOneScreen() && session.suits(drawnOn.size) &&
                    session.member(monitorId) == nullptr) {
                    return &session;
                }
            }
            return nullptr;
        };
        const SteadyTime until = std::chrono::steady_clock::now() + kShareScriptsWait;
        while (sharing(opened, wanted, 0) == nullptr) {
            SceneSession* session = unanswered();
            const SteadyTime now = std::chrono::steady_clock::now();
            if (session == nullptr || now >= until) return;
            {
                const SceneSession::Working running(*session);
                session->renderer->scripts()->update(session->time(now), kScriptsWait);
            }
            // What the answer says of the scene is told as a round tells it.
            runSceneScriptsLocked(*session, now);
            breaks.step();
        }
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

    // The session of this screen alone that the one built takes the place of, scripts, particles and clock carried on; 0 for none.
    uint64_t replaced = 0;
    SceneSessionRef in = sceneSessionOfLocked(monitorId);
    if (in.session != nullptr && !in.session->storesFor(drawnOn.output)) {
        // Its scripts began with what another screen keeps.
        leaveSceneSessionLocked(monitorId, SceneGivenBack::LastScreenLeft);
        in = {};
    }
    if (in.session != nullptr) in = retakeCopiesLocked(in, monitorId, wallpaperSeq, drawnOn, breaks);
    std::vector<we::Setting> wanted;
    if (in.session != nullptr) {
        wanted = sceneSettings(in.session->declared, properties, build.ignored);
        if (!again) {
            const auto& kept = in.session->member(monitorId)->kept;
            own.files = kept ? kept->files : in.session->chosenFiles;
        }
        lookAtChosen(own.files, wanted, breaks);
        // Given back meanwhile, maybe.
        in = sceneSessionOfLocked(monitorId);
    }
    if (in.session != nullptr) {
        SceneSession& session = *in.session;
        const bool alone = session.members.size() == 1;
        if (alone) session.fit(drawnOn.size);
        const bool asBuilt = session.texturesAs(build.textures) && !anotherNow(session.chosenFiles, own.files);
        const bool drawsIt = wanted == session.settings && session.suits(drawnOn.size) && (alone || !session.renderer->forOneScreen());
        if (drawsIt && asBuilt) return session;
        if (!alone) {
            own.wanted = wanted;
            own.pictures = drawsIt;
        }
        if (SceneSession* other = sharing(session.opened, wanted, in.id)) {
            try {
                return join(*other);
            } catch (const std::exception&) {
                // Alone, its own session takes the values instead.
                if (!alone || classifyFailure().gpuFault) throw;
            }
        }
        if (alone) {
            std::vector<we::Setting> applied = withPicturesOf(wanted, session.settings);
            if (applied != session.settings) {
                const SceneSession::Working applying(session);
                // Told of once the pass has laid the text out with them.
                session.statusOwed = true;
                session.renderer->apply(applied);
                session.settings = std::move(applied);
            }
            if (session.settings == wanted && asBuilt) return session;
            own.wanted = std::move(wanted);
            own.pictures = true;
            replaced = in.id;
        }
        // Other screens keep these values, or the scripts' for another size, so this one is drawn by a session of its own from here on.
        // It stays in theirs until that one is built, and while it cannot be: the caller sees to
        // that, and a build that failed for these values with nothing given back since is not
        // run again: nor one for these pictures, whatever else is set meanwhile, as that is applied here.
        const std::optional<SceneSession::Member::Kept>& kept = session.member(monitorId)->kept;
        const auto sameAsKept = [&] {
            if (!kept->wanted || kept->pictures != own.pictures || anotherNow(kept->files, own.files)) return false;
            return own.pictures ? withPicturesOf(*own.wanted, *kept->wanted) == *own.wanted : kept->wanted == own.wanted;
        };
        if (kept && kept->givenBack == m_givenBack && sameAsKept()) {
            own.notTried = true;
            return session;
        }
    }

    startSceneCompilerLocked(breaks);
    openSceneLocked(build, properties, breaks);
    // What is built is recorded with the files as they are now.
    if (!again) own.files.clear();
    lookAtChosen(own.files, build.settings, breaks);
    build.files = own.files;
    awaitScripts(build.item->opened, build.settings);
    if (SceneSession* other = sharing(build.item->opened, build.settings, 0)) return join(*other);
    // Looked up each time: a break in between may have ended it.
    const auto takenPlaceOf = [&]() -> SceneSession* {
        const auto it = scenes.sessions.find(replaced);
        return it != scenes.sessions.end() && it->second.opened == build.item->opened ? &it->second : nullptr;
    };
    std::optional<SteadyTime> leftZero;
    SteadyTime scriptsRan{};
    if (const SceneSession* old = takenPlaceOf()) {
        old->renderer->handOn(build.scripting);
        build.replaces = replaced;
        leftZero = old->leftZero;
        scriptsRan = old->scriptsRan;
    }

    while (scenes.sessions.size() - scenes.sessions.count(replaced) >= kMaxSceneSessions) {
        // One nothing wants gives its textures back and keeps its picture.
        if (releaseIdleSceneSessionLocked(SceneGivenBack::SceneLimit)) continue;
        // A limit of this daemon's, so it answers for it; freeing memory would not lift it.
        throw ResourceExhausted("this daemon draws at most " + std::to_string(kMaxSceneSessions) +
                                " scenes at once and every one of them is in use; stop one to draw " + path);
    }

    // A screen carries on from its own place in the scene, the one it shows or left, rather than jump to another's.
    // One new to it starts in step with a session showing it with these values -- one keeping canvases, or it
    // would have joined it. Asked again after the build, for which time has passed and sessions may have gone.
    // Pausing or hiding either can still part their clocks.
    const auto placeInScene = [&]() -> double {
        if (const auto own = placeInSceneLocked(monitorId, wallpaperSeq)) return *own;
        const SceneSession* peer = showing(build.item->opened, build.settings, 0, false);
        return peer != nullptr ? peer->time(std::chrono::steady_clock::now()) : 0;
    };
    build.scripting.seconds = placeInScene();
    const auto ready = [&](SceneSession& made) {
        made.members = {SceneSession::Member{monitorId, wallpaperSeq}};
        // All its first frame needs, while the session it shared can still draw it. Looked up on each attempt,
        // as that one may end between them.
        const SceneSession* shared = sceneSessionOfLocked(monitorId).session;
        if (shared == nullptr) return;
        const SteadyTime now = std::chrono::steady_clock::now();
        made.startAt(shared->time(now));
        prepareSceneViewLocked(made, drawnOn.size, drawnOn.placement, now, postProcessing, we::CanvasShortfall::DrawSmaller);
        made.members.front().view = made.renderer->viewFor(drawnOn.size.width, drawnOn.size.height, drawnOn.placement);
    };
    SceneSession built = [&] {
        try {
            return buildSceneLocked(build, drawnOn, breaks, ready);
        } catch (const std::exception&) {
            const RenderFailure failure = classifyFailure();
            if (failure.gpuFault || !(failure.exhausted || build.gaveBack) || sceneSessionOfLocked(monitorId).session != nullptr) throw;
            // The picture its last session left there is better than none.
            {
                std::lock_guard<std::mutex> stateLock(m_stateMutex);
                const auto it = m_monitors.find(monitorId);
                if (it == m_monitors.end() || !it->second.hasFrame || it->second.sceneBuilt.forSeq != wallpaperSeq) throw;
            }
            throw SceneStands(failure.error);
        }
    }();
    built.startAt(placeInScene());
    built.leftZero = leftZero;
    built.scriptsRan = scriptsRan;
    if (const SceneSessionRef shared = sceneSessionOfLocked(monitorId); shared.session != nullptr) {
        if (const SceneSession* old = takenPlaceOf()) {
            built.leftZero = old->leftZero;
            built.scriptsRan = old->scriptsRan;
        }
        const bool livesOn = shared.session->members.size() > 1;
        const uint64_t before = m_givenBack;
        leaveSceneSessionLocked(monitorId, takenPlaceOf() != nullptr ? SceneGivenBack::Chosen : SceneGivenBack::LastScreenLeft);
        // That closes none of its files, which is what reading the copies was short of.
        if (livesOn && built.copiesFailed && built.copiesFailed->givenBack) *built.copiesFailed->givenBack += m_givenBack - before;
    }
    SceneSession& made = scenes.sessions.emplace(++scenes.lastSessionId, std::move(built)).first->second;
    putToUseLocked(made);
    joinedSceneSessionLocked(monitorId);
    return made;
}

std::optional<std::filesystem::path> WallpaperManager::wantedCopiesLocked(const SceneItemFiles& item) {
    const std::filesystem::path none;
    if (!m_preparer || !m_device || !m_device->textureCompressionBC()) return none;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (pictureCompressionLocked() != PictureCompression::On) return none;
    }
    return m_preparer->copiesOf(item.package);
}

bool WallpaperManager::owesCopiesLocked(SceneSession& session, const std::filesystem::path& wanted) {
    std::optional<SceneSession::CopiesFailed>& failed = session.copiesFailed;
    if (failed && failed->copies != wanted) {
        failed.reset();
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        tellCopiesFailedLocked(session);
    }
    if (wanted == session.copies) return false;
    return !failed || (failed->givenBack && *failed->givenBack != m_givenBack);
}

void WallpaperManager::tellCopiesFailedLocked(const SceneSession& session) noexcept {
    const std::string_view note = session.copiesNote();
    for (const SceneSession::Member& member : session.members) {
        const auto it = m_monitors.find(member.monitorId);
        if (it == m_monitors.end() || it->second.sceneBuilt.forSeq != member.wallpaperSeq) continue;
        std::string& told = it->second.sceneBuilt.status.picturesNotCompressed;
        if (told == note) continue;
        try {
            told = note;
        } catch (const std::bad_alloc&) {
            // Said by the screen's next pass instead.
            told.clear();
        }
        m_pictureReportOwed = true;
    }
}

void WallpaperManager::followPreparationLocked(ClockRound& round) {
    if (!m_preparer) return;
    bool held = false;
    std::optional<std::vector<std::string>> onScreen;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        held = preparationHeldLocked();
        // Every request moves its monitor's wallpaperSeq, so this differs whenever what is on screen may have.
        const bool same = m_preparerTold && std::ranges::equal(m_monitors, *m_preparerTold, [](const auto& monitor, const auto& told) {
            return monitor.first == told.first && monitor.second.wallpaperSeq == told.second;
        });
        if (!same) {
            m_preparerTold.emplace();
            onScreen.emplace();
            for (const auto& [monitorId, state] : m_monitors) {
                m_preparerTold->emplace_back(monitorId, state.wallpaperSeq);
                if (drawableType(state.type) == Drawable::Scene && !std::ranges::contains(*onScreen, state.path)) {
                    onScreen->push_back(state.path);
                }
            }
        }
    }
    // The list first: once released, the preparer may clean by it at once.
    if (onScreen) m_preparer->setOnScreen(std::move(*onScreen));
    m_preparer->hold(held);
    const CopiesSeen now{m_copiesMoved.load(), m_givenBack};
    // Looked at again once not held, as the end of a hold moves nothing.
    if (held || (now.moved == m_copiesSeen.moved && now.givenBack == m_copiesSeen.givenBack)) return;
    m_copiesSeen = now;
    for (auto& [id, session] : m_scenes->sessions) {
        const std::optional<std::filesystem::path> wanted = wantedCopiesLocked(session.opened);
        if (!wanted || !owesCopiesLocked(session, *wanted)) continue;
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const SceneSession::Member& member : session.members) {
            const auto it = m_monitors.find(member.monitorId);
            if (it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq) continue;
            ++it->second.requestSeq;
            round.retry.push_back(member.monitorId);
        }
    }
}

WallpaperManager::SceneSessionRef WallpaperManager::retakeCopiesLocked(SceneSessionRef in, int monitorId, uint64_t wallpaperSeq,
                                                                       const SceneTarget& drawnOn, PassBreaks& breaks) {
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (preparationHeldLocked()) {
            // So that followPreparationLocked() looks again once the hold ends.
            ++m_copiesMoved;
            return in;
        }
    }
    const std::optional<std::filesystem::path> found = wantedCopiesLocked(in.session->opened);
    if (!found || !owesCopiesLocked(*in.session, *found)) return in;
    const std::filesystem::path& wanted = *found;
    // Found again after every break, in which a round may have given it back.
    const uint64_t replaced = in.id;
    const auto current = [&]() -> SceneSession* {
        const auto it = m_scenes->sessions.find(replaced);
        return it == m_scenes->sessions.end() ? nullptr : &it->second;
    };
    SceneBuild build;
    build.monitorId = monitorId;
    build.path = in.session->path;
    build.copies = wanted;
    in.session->renderer->handOn(build.scripting);
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        build.textures = textureResolutionLocked();
        if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) {
            build.shownHere = it->second.sceneBuilt.forSeq == wallpaperSeq;
        }
    }
    const SceneItemFiles opened = in.session->opened;
    std::vector<we::Setting> settings = in.session->settings;
    try {
        startSceneCompilerLocked(breaks);
        openSceneLocked(build, {}, breaks);
        build.settings = std::move(settings);
        // Changed on disk since: what it is now is built when its screens are next given it.
        if (build.item->opened != opened) throw WallpaperContentError("its files changed while it was being built again");
        // Its screens go on as they were, their frames on screen and the scene's clock included: the new
        // renderer draws the same scene, so the clock goes on drawing them with it and no pass is owed.
        const auto carryOn = [](SceneSession& made, const SceneSession& old) {
            made.elapsed = old.elapsed;
            made.runningSince = old.runningSince;
            made.leftZero = old.leftZero;
            made.idleSince = old.idleSince;
            made.lastDrawn = old.lastDrawn;
            made.scriptsRan = old.scriptsRan;
        };
        SceneSession built = buildSceneLocked(build, drawnOn, breaks, [&](SceneSession& made) {
            if (const SceneSession* old = current()) {
                made.members = old->members;
                carryOn(made, *old);
            } else {
                made.members = {SceneSession::Member{monitorId, wallpaperSeq}};
                made.startAt(placeInSceneLocked(monitorId, wallpaperSeq).value_or(0));
            }
            prepareScreensLocked(made);
        });
        if (SceneSession* old = current()) {
            // As they stand after the build, whose breaks the clock may have drawn in; the views stay the new
            // renderer's.
            carryOn(built, *old);
            for (SceneSession::Member& member : built.members) {
                if (const SceneSession::Member* had = old->member(member.monitorId)) member.drawn = had->drawn;
            }
            releaseSceneSessionLocked(replaced, SceneGivenBack::Copies);
        }
        {
            // Those given another wallpaper meanwhile, or another session, keep what they have now.
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            std::erase_if(built.members, [&](const SceneSession::Member& member) {
                const auto it = m_monitors.find(member.monitorId);
                return it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq ||
                       sceneSessionOfLocked(member.monitorId).session != nullptr;
            });
        }
        if (built.members.empty()) return sceneSessionOfLocked(monitorId);
        SceneSession& made = m_scenes->sessions.emplace(++m_scenes->lastSessionId, std::move(built)).first->second;
        putToUseLocked(made);
        blameFirstMember(made);
        for (const SceneSession::Member& member : made.members) joinedSceneSessionLocked(member.monitorId);
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        tellCopiesFailedLocked(made);
    } catch (const std::exception&) {
        const RenderFailure failure = classifyFailure();
        if (failure.gpuFault) throw;
        // The screen keeps a picture drawn right, so this is not its failure: tried again once something is given
        // back, or for the item never with these copies.
        const bool item = failure.fault() == Fault::File;
        std::fprintf(stderr, "wallpaperx-daemon: monitor %d keeps its scene's pictures as they are, %s: %s\n", monitorId,
                     item ? "for these pictures" : "until the daemon has given something back",
                     sanitizeForLog(failure.error, 1024).c_str());
        if (SceneSession* old = current()) {
            old->copiesFailed = SceneSession::CopiesFailed::of(
                wanted, item ? std::nullopt : std::optional<uint64_t>(m_givenBack), failure.error);
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            tellCopiesFailedLocked(*old);
        }
    }
    return sceneSessionOfLocked(monitorId);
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
    // However it ends, and then: what reading and unpacking takes is the caller's, and this function's, until after it.
    struct Took {
        std::optional<uint64_t>& returned;
        ~Took() { returned.reset(); }
    } took{m_givenBackReturned};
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
    built.blame = std::make_shared<VideoSession::BlameLine>();
    built.blame->line.store(std::make_shared<const std::string>(playingBlameLine(build.monitorId, build.path)));
    built.blamed = build.monitorId;
    built.opened = build.item->opened;
    built.declared = build.item->declared;
    built.settings = build.settings;
    built.textures = build.textures;
    lookAtChosen(build.files, build.settings, breaks);
    keepShownLocked(build, unanswered(build.files));
    built.chosenFiles = build.files;
    built.copies = build.copies ? *build.copies : wantedCopiesLocked(build.item->opened).value_or(std::filesystem::path());
    std::optional<we::PictureCopies> copies;
    if (!built.copies.empty()) copies.emplace(built.copies);
    if (!build.scene) readSceneLocked(build, breaks);
    build.scripting.program = m_config.sceneScripts.empty() ? defaultSceneScriptsPath() : m_config.sceneScripts;
    build.scripting.language = we::userLanguage();
    build.scripting.media = mediaToTellLocked();
    build.scripting.storage = {};
    if (we::SceneScripts::mayStore(*build.scene)) {
        breaks.await([&](std::stop_token) {
            build.scripting.storage.global = m_storage.open(build.path, {});
            // With nothing kept there is no reason to draw it for one screen only.
            if (m_config.stateDir.empty()) return;
            const std::string& output = drawnOn.output;
            build.scripting.storage.storedFor = output;
            // One without a name could not be told from another at the next start.
            if (!output.empty()) build.scripting.storage.screen = m_storage.open(build.path, output);
        });
    }
    we::ChosenTextureReader chosen = [&build](const std::string& path, const we::ChosenShape& shape,
                                              std::stop_token stop) -> decltype(readChosenPicture(path, shape, stop)) {
        if (const auto it = build.files.find(path); it != build.files.end() && !it->second.answers) {
            return std::unexpected(kNoAnswer);
        }
        return readChosenPicture(path, shape, std::move(stop));
    };
    we::SceneVideoMeans videos{m_resolvedShaderDir, {}};
    videos.hooks.around = [named = built.blame](const std::function<void()>& step) {
        const std::shared_ptr<const std::string> line = named->line.load();
        const PlayingBlame decoding(*line);
        step();
    };
    videos.hooks.ready = [this] { wakeClock(); };
    bool hasVideos = false;
    videos.met = &hasVideos;
    if (!m_scenes->sharing) m_scenes->sharing = std::make_shared<we::SceneSharing>(m_device->memory());
    const auto attempt = [&] {
        retryOnShortageLocked(Relief::KeptStillsThenIdleSession, [&] {
            const SceneBuild::Named named(m_config.stateDir, build);
            // What a try before this one built goes first.
            built.renderer.reset();
            built.renderer = std::make_unique<we::SceneRenderer>(
                *m_device, *build.scene, build.item->files, *m_scenes->compiler, build.settings, first, breaks,
                we::SceneMemory{.limit = std::nullopt, .textures = build.textures, .copies = copies ? &*copies : nullptr, .sharing = m_scenes->sharing},
                &build.scripting, chosen, videos);
            built.renderer->setPostProcessing(postProcessing);
            if (ready) ready(built);
            // For the line below. The screens are told by the pass that first draws with it, if it is put to use.
            built.status = statusOf(*built.renderer, we::settingsLeftOut(build.item->unmet) || we::settingsLeftOut(built.renderer->unmet()));
        });
    };
    const auto givesBackReplaced = [&] {
        const auto it = m_scenes->sessions.find(std::exchange(build.replaces, 0));
        // Of an item changed on disk since, the old one could not be had back.
        if (it == m_scenes->sessions.end() || it->second.opened != build.item->opened) return false;
        releaseSceneSessionLocked(it->first, SceneGivenBack::Shortage);
        return build.gaveBack = true;
    };
    // Whatever of a scene with videos runs short: past the relief of each attempt the session it takes the place of goes, then
    // its videos' decoders.
    const auto withItsVideos = [&] {
        videos.withoutRoom = false;
        for (;;) {
            try {
                return attempt();
            } catch (const we::PictureCopyShort&) {
                throw;
            } catch (const std::exception&) {
                // What is built only to take the compressed copies loses no video to them.
                if (!hasVideos || build.copies || videos.withoutRoom || !classifyFailure().exhausted) throw;
                videos.withoutRoom = !givesBackReplaced();
            }
        }
    };
    const auto make = [&] {
        try {
            withItsVideos();
        } catch (const we::PictureCopyUnreadable&) {
            throw;
        } catch (const WallpaperContentError& e) {
            // A scene that can be drawn without them is not lost to the pictures chosen for it; one that cannot says so itself.
            if (built.chosenFiles.empty()) throw;
            const bool tooLarge = dynamic_cast<const we::SceneTooLarge*>(&e) != nullptr;
            std::fprintf(stderr, "wallpaperx-daemon: monitor %d scene could not be built with the pictures chosen for it, trying without them: %s\n", build.monitorId,
                         sanitizeForLog(e.what(), 1024).c_str());
            chosen = [why = std::string(tooLarge ? "the scene would need more graphics memory with it than one scene may take"
                                                 : "the scene cannot be drawn with it")](const std::string&, const we::ChosenShape&, std::stop_token) {
                return std::unexpected(why);
            };
            withItsVideos();
        }
    };
    try {
        make();
    } catch (const we::PictureCopyUnreadable& e) {
        // Built again from its own pictures; and the copies are put out of every build's reach, so none fails so.
        std::fprintf(stderr, "wallpaperx-daemon: monitor %d scene could not be built with the compressed copies of its pictures, "
                             "trying with its own: %s\n",
                     build.monitorId, sanitizeForLog(e.what(), 1024).c_str());
        if (m_preparer) m_preparer->discard(built.copies);
        built.copies.clear();
        copies.reset();
        make();
    } catch (const we::PictureCopyShort& e) {
        // After every relief. The copies stay, and are taken once something is given back. A build made only to
        // take them (build.copies) gains nothing from the item's own pictures, which its scene draws already.
        if (build.copies) throw;
        std::fprintf(stderr, "wallpaperx-daemon: monitor %d scene could not be built with the compressed copies of its pictures, as the "
                             "daemon is short of what reading them takes, trying with its own: %s\n",
                     build.monitorId, sanitizeForLog(e.what(), 1024).c_str());
        built.copiesFailed = SceneSession::CopiesFailed::of(built.copies, m_givenBack, e.what());
        built.copies.clear();
        copies.reset();
        make();
    }

    // With the one that shows them gone there is nothing to keep them by.
    if (!build.gaveBack) {
        std::map<std::string, std::string> notShown;
        for (const auto& amiss : built.renderer->chosenAmiss()) {
            if (!amiss.shown) notShown.emplace(amiss.path, amiss.what);
        }
        keepShownLocked(build, notShown);
    }

    const we::SceneRenderer::TextureMemory& textures = built.renderer->textureMemory();
    // For the log alone, so a shortage costs the build no more than these words.
    std::string partly;
    std::vector<std::string> asks;
    try {
        partly = built.partlySupported();
        // The same scene built again for its compressed copies has nothing more to say.
        if (!build.copies) {
            we::UnmetList unmet = build.item->unmet;
            unmet.add(built.renderer->unmet());
            asks = we::unmetLines(unmet);
        }
    } catch (const std::exception&) {
        std::fputs("wallpaperx-daemon: no memory to log what a scene does not draw\n", stderr);
    }
    const double buildMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - build.started).count();
    std::printf("wallpaperx-daemon: monitor %d scene built in %.0f ms: canvas %ux%u, textures %.1f MiB (%zu at half "
                "size%s), %s%s%s%s\n",
                build.monitorId, buildMs, built.renderer->canvasWidth(), built.renderer->canvasHeight(),
                static_cast<double>(textures.held) / (1 << 20), textures.shrunk.size(),
                built.copies.empty() ? "" : ", pictures compressed where there is a copy",
                built.status.moving() ? "moving" : "still", partly.empty() ? "" : "; ", partly.c_str(),
                build.ignored == 0 ? "" : "; some property values are not of their setting's kind and were left at the item's own");
    for (const std::string& line : asks) {
        std::printf("wallpaperx-daemon: monitor %d scene asks for what is not done, %s\n", build.monitorId, line.c_str());
    }
    std::fflush(stdout);
    return built;
}

void WallpaperManager::keepShownLocked(const SceneBuild& build, const std::map<std::string, std::string>& notShown) {
    if (notShown.empty()) return;
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const auto it = m_monitors.find(build.monitorId);
    if (it == m_monitors.end() || !it->second.hasFrame || it->second.path != build.path || it->second.sceneBuilt.forSeq != it->second.wallpaperSeq) return;
    for (const we::Setting& setting : build.settings) {
        const auto* path = std::get_if<std::string>(&setting.value);
        const auto shown = it->second.sceneBuilt.chosen.find(setting.name);
        if (path == nullptr || shown == it->second.sceneBuilt.chosen.end() || shown->second.empty()) continue;
        if (const auto lost = notShown.find(*path); lost != notShown.end()) {
            throw SceneStands("a picture or video you chose " + lost->second + ": " + lost->first);
        }
    }
}

std::vector<WallpaperManager::SceneOnScreen> WallpaperManager::scenesToChangeLocked(TextureResolution from,
                                                                                    TextureResolution to) {
    const auto at = [](const we::TexturesUnder& under, TextureResolution resolution) {
        return under[static_cast<std::size_t>(resolution)];
    };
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
        if (session.texturesAs(to)) continue;
        SceneOnScreen scene;
        scene.session = id;
        scene.from = session.textures;
        scene.smaller = at(under, to) < at(under, session.textures);
        scene.build.path = session.path;
        scene.build.settings = session.settings;
        scene.leftZero = session.leftZero;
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
            sceneSessionOfLocked(monitorId).session != nullptr || at(built.texturesUnder, from) == at(built.texturesUnder, to)) {
            continue;
        }
        requireFits(built.texturesUnder, monitorId);
        SceneOnScreen scene;
        scene.from = from;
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
    const auto sizeOf = [this](int monitorId) {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        return targetSizeLocked(monitorId);
    };
    for (auto& [id, session] : made) {
        if (session.path != scene.build.path || session.opened != scene.build.item->opened ||
            session.settings != scene.build.settings || session.textures != textures || session.renderer->forOneScreen() ||
            !session.suits(sizeOf(scene.build.monitorId))) {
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
        drawnOn = {targetSizeLocked(scene.build.monitorId), placement(state.properties), screenNameLocked(scene.build.monitorId)};
    }
    scene.build.textures = textures;
    scene.build.replaces = scene.session.value_or(0);
    scene.build.started = std::chrono::steady_clock::now();
    const auto place = [&] {
        for (const SceneSession::Member& member : scene.members) {
            if (const auto at = placeInSceneLocked(member.monitorId, member.wallpaperSeq)) return *at;
        }
        return 0.0;
    };
    scene.build.scripting.seconds = place();
    made.emplace(++m_scenes->lastSessionId, buildSceneLocked(scene.build, drawnOn, breaks, [&](SceneSession& built) {
                     built.members = scene.members;
                     built.startAt(place());
                     built.leftZero = scene.leftZero;
                     prepareScreensLocked(built);
                 }));
}

std::optional<double> WallpaperManager::placeInSceneLocked(int monitorId, uint64_t wallpaperSeq) {
    if (SceneSession* session = sceneSessionOfLocked(monitorId).session;
        session != nullptr && session->member(monitorId)->wallpaperSeq == wallpaperSeq) {
        return session->time(std::chrono::steady_clock::now());
    }
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const auto it = m_monitors.find(monitorId);
    if (it == m_monitors.end()) return std::nullopt;
    const auto& left = it->second.sceneLeftAt;
    return left && left->forSeq == wallpaperSeq ? left->seconds : std::nullopt;
}

void WallpaperManager::startSoundsOverLocked(const std::string& path, const std::vector<uint64_t>& restarting,
                                             std::optional<int> monitorId) {
    const bool heardOn = std::ranges::any_of(m_scenes->sessions, [&](const auto& entry) {
        const auto& [id, session] = entry;
        return session.path == path && session.heard && session.heard->monitorId != monitorId && !std::ranges::contains(restarting, id);
    });
    if (!heardOn) std::erase_if(m_scenes->sounds, [&](const SceneState::ItemSounds& item) { return item.path == path; });
}

void WallpaperManager::restartForgottenScenesLocked() {
    std::vector<uint64_t> restarting;
    for (const auto& [id, session] : m_scenes->sessions) {
        if (session.forgotten()) restarting.push_back(id);
    }
    for (const uint64_t id : restarting) startSoundsOverLocked(m_scenes->sessions.at(id).path, restarting, std::nullopt);
    for (const uint64_t id : restarting) releaseSceneSessionLocked(id, SceneGivenBack::Restarted);

    // Those given back before for another reason as well, until each is drawn anew.
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    for (auto& [monitorId, state] : m_monitors) {
        if (!state.showsForgotten()) continue;
        const bool soundsStartedOver = std::exchange(state.sceneBuilt.soundsStartedOver, true);
        if (sceneSessionOfLocked(monitorId).session != nullptr) continue;
        if (!soundsStartedOver) {
            std::erase_if(m_scenes->sounds, [&](const SceneState::ItemSounds& item) { return item.path == state.path && item.held.expired(); });
        }
        if (!state.sceneLeftAt) continue;
        state.sceneLeftAt->seconds = state.sceneBuilt.storage.screenForgotten() ? std::optional(0.0) : std::nullopt;
        state.sceneLeftAt->pointer.reset();
    }
}

void WallpaperManager::restartAppliedSceneLocked(int monitorId, const std::string& path, const WallpaperProperties& properties,
                                                 SteadyTime requested, PassBreaks& breaks) {
    // What a screen with no session opens when it is next drawn. Read as a build reads it; first, as relief and the
    // breaks may change what is drawn.
    std::vector<we::Setting> current;
    retryOnShortageLocked(Relief::KeptStillsThenIdleSession, [&] {
        const ApplyingRecord reading(m_config.stateDir, monitorId, "scene", path);
        breaks.await([&](std::stop_token) { current = sceneDeclaredSettings(path); });
    });

    // Everything else that can throw comes next, so a failure gives nothing back and forgets no place.
    const auto applied = [&](const std::vector<we::Setting>& declared) {
        int ignored = 0;
        return sceneSettings(declared, properties, ignored);
    };
    std::vector<uint64_t> drawing;
    for (const auto& [id, session] : m_scenes->sessions) {
        if (session.path == path && session.settings == applied(session.declared) && !session.atStartSince(requested)) {
            drawing.push_back(id);
        }
    }
    // Each screen by its own values: a session's member may be one kept there with others while it waits for its own.
    std::vector<SceneSession::Member> restarting;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const auto& [id, state] : m_monitors) {
            if (drawableType(state.type) != Drawable::Scene || state.path != path) continue;
            SceneSession* session = sceneSessionOfLocked(id).session;
            if (session != nullptr && session->member(id)->wallpaperSeq != state.wallpaperSeq) session = nullptr;
            const std::vector<we::Setting>& declared = session != nullptr ? session->declared : current;
            int ignored = 0;
            if (sceneSettings(declared, state.properties, ignored) == applied(declared)) {
                restarting.push_back(SceneSession::Member{id, state.wallpaperSeq});
            }
        }
    }

    // The item's sounds start over with it, unless another screen, whose own scene does not, is heard with them now.
    startSoundsOverLocked(path, drawing, monitorId);
    for (const uint64_t id : drawing) releaseSceneSessionLocked(id, SceneGivenBack::Restarted);
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    for (const SceneSession::Member& screen : restarting) {
        const auto it = m_monitors.find(screen.monitorId);
        if (it == m_monitors.end() || it->second.wallpaperSeq != screen.wallpaperSeq) continue;
        std::optional<MonitorState::SceneLeftAt>& left = it->second.sceneLeftAt;
        if (!left || left->forSeq != screen.wallpaperSeq) continue;
        left->seconds.reset();
        left->pointer.reset();
    }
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
    // The same, and it stays as it is where it would lose a picture chosen for it.
    const auto unlessLost = [](SceneOnScreen& scene, const auto& work) {
        if (scene.stays) return;
        try {
            work();
        } catch (const SceneStands&) {
            scene.stays = true;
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
                // until then; else no earlier than what it goes on with was run for meanwhile.
                double at = session.elapsed;
                for (const SceneSession::Member& member : session.members) {
                    const auto& left = m_monitors.at(member.monitorId).sceneLeftAt;
                    if (!left || left->forSeq != member.wallpaperSeq || !left->seconds) continue;
                    at = *left->seconds;
                    break;
                }
                session.startAt(at);
            }
        }
        std::erase_if(made, [](const auto& entry) { return entry.second.members.empty(); });
        for (auto& [id, session] : made) {
            putToUseLocked(session);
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
                    unlessLost(scene, [&] { forItsScreens(scene, [&](PassBreaks& breaks) {
                        startSceneCompilerLocked(breaks);
                        if (scene.session) {
                            std::vector<we::Setting> held = scene.build.settings;
                            openSceneLocked(scene.build, {}, breaks);
                            scene.build.settings = std::move(held);
                        } else {
                            openSceneLocked(scene.build, scene.properties, breaks);
                        }
                        lookAtChosen(scene.build.files, scene.build.settings, breaks);
                        keepShownLocked(scene.build, unanswered(scene.build.files));
                        readSceneLocked(scene.build, breaks);
                        // Held from here on, as the session may be given back before it is built again.
                        if (!scene.session) return;
                        const auto it = m_scenes->sessions.find(*scene.session);
                        if (it != m_scenes->sessions.end() && it->second.opened == scene.build.item->opened) {
                            it->second.renderer->handOn(scene.build.scripting);
                        }
                    }); });
                }
                for (SceneOnScreen& scene : scenes) {
                    if (!scene.session || !scene.smaller || scene.stays || scene.members.empty()) continue;
                    const auto it = m_scenes->sessions.find(*scene.session);
                    // Of an item changed on disk since, what it takes now is not known before it is built, and
                    // the old one could not be had back.
                    if (it == m_scenes->sessions.end() || it->second.opened != scene.build.item->opened) continue;
                    releaseSceneSessionLocked(*scene.session, SceneGivenBack::Textures);
                    scene.build.gaveBack = true;
                }
                for (SceneOnScreen& scene : scenes) unlessLost(scene, [&] { rebuild(scene, to); });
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
                if (!scene.build.gaveBack || failure.gpuFault) continue;
                try {
                    rebuild(scene, scene.from);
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
                if (scene.build.gaveBack && back) owePassLocked(scene);
            }
        }
        throw std::runtime_error(why);
    }

    for (const SceneOnScreen& scene : scenes) {
        if (scene.session && !scene.stays) releaseSceneSessionLocked(*scene.session, SceneGivenBack::Textures);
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
        const std::optional<we::PointerKept> pointer = it->second.pointerKept(at);
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const SceneSession::Member& member : it->second.members) {
            if (const auto state = m_monitors.find(member.monitorId); state != m_monitors.end()) {
                member.rememberTimeLocked(state->second, at, it->second.moves(member), pointer);
            }
        }
    }
    logSceneGivenBack(it->second, it->second.screens(), why, now);
    leaveSoundsLocked(it->second, now);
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
        session.status = statusOf(*session.renderer, session.status.settingsLeftOut);
        const std::string partly = session.partlySupported();
        for (const SceneSession::Member& member : session.members) {
            const auto it = m_monitors.find(member.monitorId);
            if (it == m_monitors.end() || it->second.sceneBuilt.forSeq != member.wallpaperSeq) continue;
            SceneStatus& told = it->second.sceneBuilt.status;
            SceneStatus now = session.status;
            now.partlySupported = partly;
            now.settingsNotApplied = told.settingsNotApplied;
            now.picturesNotCompressed = session.copiesNote();
            if (const std::string_view note = member.keptPicturesNote(); !note.empty()) now.picturesNotShown = note;
            if (!now.saysAs(told)) m_pictureReportOwed = true;
            told = std::move(now);
        }
        session.statusOwed = session.renderer->textShort();
    } catch (const std::exception&) {
        session.statusOwed = true;
        std::fputs("wallpaperx-daemon: no memory to say what a scene does not draw; said again with a later frame\n", stderr);
    }
}

bool WallpaperManager::dropRetiredScenePartsLocked() {
    const bool retired = std::ranges::any_of(m_scenes->sessions, [](const auto& entry) { return entry.second.renderer->holdsRetired(); });
    const VkDeviceSize before = m_device->memory().held();
    const auto drop = [&] {
        for (auto& [id, session] : m_scenes->sessions) session.renderer->dropRetired();
    };
    // First, as a move takes memory before it gives any back.
    drop();
    // All of them before what they left goes: the last to leave a block is what frees it.
    for (auto& [id, session] : m_scenes->sessions) moveSceneCanvasesLocked(session);
    drop();
    return retired || m_device->memory().held() < before;
}

void WallpaperManager::prepareSceneViewLocked(SceneSession& session, OutputSize size, const Placement& drawnWith,
                                              SteadyTime now, PostProcessing postProcessing, we::CanvasShortfall shortfall) {
    // Text is drawn again here, from the item's own fonts.
    const SceneSession::Working drawing(session);
    session.renderer->place(drawnWith);
    session.renderer->setTime(session.time(now));
    if (session.renderer->setPostProcessing(postProcessing)) session.statusOwed = true;
    session.renderer->prepare(size.width, size.height, shortfall);
    if (session.renderer->thinnedAnew() || session.renderer->tellsAnew()) session.statusOwed = true;
}

void WallpaperManager::runSceneScriptsLocked(SceneSession& session, SteadyTime now) {
    we::SceneScripts* const scripts = session.renderer->scripts();
    if (scripts == nullptr) return;
    const SceneSession::Working running(session);
    // What is late already is not waited for again; what is asked anew is, or every answer after a late one would be late.
    scripts->collect();
    session.renderer->dropUnseenPushes();
    if (!scripts->pending()) {
        session.renderer->tellTextBoxes();
        scripts->update(session.time(now), kScriptsWait);
        session.renderer->dropUnseenPushes();
    }
    // Whether they follow the pointer is known from their answers, which may change it either way.
    session.statusOwed = session.statusOwed || scripts->goesOn() != session.status.scripted ||
                         session.renderer->followsPointer() != session.status.followsPointer;
    for (const we::ScriptNote& note : scripts->takeNotes()) {
        using Kind = we::ScriptNote::Kind;
        // What they ran into, and asked for the first time, may be told of the screens too.
        session.statusOwed = session.statusOwed || note.kind != Kind::Console;
        if (note.text.empty()) continue;
        const bool stopped = note.kind == Kind::Stopped || note.kind == Kind::Broken;
        const char* what = stopped                      ? " is stopped: "
                           : note.kind == Kind::Failed  ? " failed, and goes on: "
                           : note.kind == Kind::Asked   ? " asks for what is not there yet: "
                           : note.kind == Kind::Console ? " says: "
                                                        : "";
        try {
            const std::string who = note.target ? "the script of " + scripts->nameOf(*note.target) : note.kind == Kind::Process ? "" : "a script";
            std::fprintf(stderr, "wallpaperx-daemon: scene scripts: %s%s%s, item %s\n", sanitizeForLog(who, 256, LogFraming::Bare).c_str(),
                         what, note.text.c_str(), sanitizeForLog(session.path).c_str());
        } catch (const std::bad_alloc&) {
            // Not worth the scene's picture; the words are there already.
            std::fprintf(stderr, "wallpaperx-daemon: scene scripts: a script%s%s\n", what, note.text.c_str());
        }
    }
}

void WallpaperManager::takeSoundsLocked(SceneSession& session, SteadyTime now) {
    using Item = SceneState::ItemSounds;
    const std::shared_ptr<we::SceneSounds>& own = session.renderer->sharedSounds();
    Item* item = m_scenes->soundsOf(session);
    if (item == nullptr) {
        item = &m_scenes->sounds.emplace_back(Item{.path = session.path, .opened = session.opened, .held = own});
        return;
    }
    if (const std::shared_ptr<we::SceneSounds> holder = item->held.lock()) {
        if (holder == own) return;
        const auto its = std::ranges::find_if(m_scenes->sessions, [&](const auto& entry) { return entry.second.renderer->sharedSounds() == holder; });
        own->goOnFrom(*holder, its != m_scenes->sessions.end() ? its->second.time(now) : item->at, session.time(now));
    } else {
        own->goOnFrom(item->kept, item->at, session.time(now));
    }
    item->held = own;
    item->kept.clear();
}

void WallpaperManager::leaveSoundsLocked(const SceneSession& session, SteadyTime now) noexcept {
    SceneState::ItemSounds* const item = m_scenes->soundsOf(session);
    const std::shared_ptr<we::SceneSounds>& own = session.renderer->sharedSounds();
    if (item == nullptr || own == nullptr || item->held.lock() != own) return;
    try {
        item->at = session.time(now);
        item->kept = own->kept(item->at);
        // A build holds them, and goes on with them: settleHeardSceneLocked() sees to them until then.
        if (own.use_count() > 1) return;
        for (auto& [id, other] : m_scenes->sessions) {
            if (&other != &session && sameItem(other, session) && other.renderer->sounds() != nullptr) return takeSoundsLocked(other, now);
        }
    } catch (const std::bad_alloc&) {
        // They begin anew, or go on from `kept`.
    }
}

std::optional<int> WallpaperManager::settleHeardSceneLocked(ClockRound& round) noexcept {
    auto& sessions = m_scenes->sessions;
    if (m_scenes->sounds.empty() && std::ranges::none_of(sessions, [](const auto& entry) { return entry.second.renderer->sounds() != nullptr; })) return std::nullopt;
    const SteadyTime now = std::chrono::steady_clock::now();
    const auto due = [&round](SteadyTime at) {
        if (!round.nextDue || at < *round.nextDue) round.nextDue = at;
    };
    std::optional<int> screen;
    SceneSession* on = nullptr;
    try {
        float volume = 0;
        std::string path;
        SceneItemFiles opened;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            // It was heard, has just lost the focus with none having it yet, and may lose it to another screen with the same item: by its
            // folder, as that screen may not have shown its first picture of it yet.
            const auto lingers = [&](int monitorId, const MonitorState& state) {
                return soundLingersLocked(monitorId, now) &&
                       std::ranges::any_of(sessions, [&](const auto& entry) { return entry.second.heard && entry.second.heard->monitorId == monitorId; }) &&
                       std::ranges::any_of(m_monitors, [&](const auto& other) {
                           return other.first != monitorId && drawableType(other.second.type) == Drawable::Scene && other.second.path == state.path;
                       });
            };
            for (const auto& [monitorId, state] : m_monitors) {
                // Given anew, it is heard from its first picture on.
                if (drawableType(state.type) != Drawable::Scene || state.sceneBuilt.forSeq != state.wallpaperSeq ||
                    motionLocked(monitorId, state.wallpaperSeq) == Motion::Stopped) {
                    continue;
                }
                const SoundWanted wanted{soundHeardLocked(monitorId) || lingers(monitorId, state), 1.0, wallpaperVolume(state.properties)};
                if (!wanted.audible()) continue;
                screen = monitorId;
                volume = wanted.volume;
                path = state.path;
                opened = state.sceneBuilt.opened;
            }
            if (screen) on = sceneSessionOfLocked(*screen).session;
            if (screen && on == nullptr) {
                // Its own was given back and is being built again: the sounds go on in another session of the item meanwhile.
                const auto other = std::ranges::find_if(sessions, [&](const auto& entry) {
                    const SceneSession& session = entry.second;
                    return sameItem(session, ItemNamed{path, opened}) && session.renderer->sounds() != nullptr &&
                           std::ranges::any_of(session.members, [&](const SceneSession::Member& member) {
                               return motionLocked(member.monitorId, member.wallpaperSeq) != Motion::Stopped;
                           });
                });
                if (other != sessions.end()) on = &other->second;
            }
        }
        if (on != nullptr && on->renderer->sounds() == nullptr) on = nullptr;
        for (auto& [id, session] : sessions) {
            if (&session != on) session.heard.reset();
        }
        if (on != nullptr) {
            takeSoundsLocked(*on, now);
            if (!on->heard || on->heard->monitorId != *screen) {
                on->heard = SceneSession::Heard{*screen, soundName(*screen), playingBlameLine(*screen, on->path)};
            }
            on->heard->volume = volume;
        }
        // Those only a build holds play on for a screen still to hear them, and no session's turn would silence them for any other.
        for (const SceneState::ItemSounds& item : m_scenes->sounds) {
            const std::shared_ptr<we::SceneSounds> held = item.held.lock();
            if (held == nullptr || (screen && sameItem(item, ItemNamed{path, opened})) ||
                std::ranges::any_of(sessions, [&](const auto& entry) { return entry.second.renderer->sharedSounds() == held; })) {
                continue;
            }
            if (const auto next = held->advance(item.at, nullptr)) due(now + seconds(*next - item.at));
        }
    } catch (const std::bad_alloc&) {
        for (auto& [id, session] : sessions) session.heard.reset();
        due(now + std::chrono::seconds(1));
    }
    return screen;
}

std::optional<double> WallpaperManager::bringSoundsLocked(SceneSession& session, double at) noexcept {
    we::SceneSounds* const sounds = session.renderer->sounds();
    if (sounds == nullptr) return std::nullopt;
    try {
        std::optional<we::SceneSounds::Heard> heard;
        if (session.heard) heard.emplace(*m_audio, session.heard->name, session.heard->tag, session.heard->volume);
        const std::optional<double> next = sounds->advance(at, heard ? &*heard : nullptr);
        for (const std::string& note : sounds->takeNotes()) {
            session.statusOwed = true;
            std::fprintf(stderr, "wallpaperx-daemon: scene sounds: %s, item %s\n", note.c_str(), sanitizeForLog(session.path).c_str());
        }
        return next;
    } catch (const std::bad_alloc&) {
        // They stay as they were until then.
        return at + 1;
    }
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
    const uint64_t awaits = renderer.scripts() != nullptr ? renderer.scripts()->answerOwed() : 0;
    // First, as a video's next picture may come between the two (SceneVideo::waited()).
    const we::SceneRenderer::ScriptRevision scripts = renderer.scriptRevision();
    const std::optional<double> move = renderer.nextMove();
    // Scripts start and stop what moves, and what plays once ends by itself. What rests moves again with the next touch, and is not
    // said to have stopped.
    if ((move || renderer.resting() || session.status.scripted) != session.status.moving()) session.statusOwed = true;
    member.drawn = SceneSession::Member::Drawn{drawnWith, at, renderer.orSooner(move), scripts, awaits, renderer.pointerRevision(), slot};
}

void WallpaperManager::advanceScenesLocked(ClockRound& round) {
    SceneState& scenes = *m_scenes;
    const auto sooner = [&round](SteadyTime at) {
        if (!round.nextDue || at < *round.nextDue) round.nextDue = at;
    };
    // One the round may draw on: playing, or standing still with a frame the scripts' answer was late for.
    struct Screen {
        SceneSession::Member* member = nullptr;
        bool plays = false;
        uint64_t requestSeq = 0;
        std::chrono::nanoseconds interval{};
    };
    struct Drawing {
        int monitorId = 0;
        uint64_t wallpaperSeq = 0;
    };

    const std::shared_ptr<const we::MediaState> media = mediaToTellLocked();
    const bool music = media == nullptr || media->enabled;
    // Worked out once a round, and only in one where a scene playing can take notice of it.
    std::optional<we::SoundLevels> heard;
    const auto sound = [&]() -> const we::SoundLevels& {
        if (!heard) heard = soundToTellLocked(std::chrono::steady_clock::now());
        return *heard;
    };
    // Some scene seen and playing takes notice of the sound.
    bool hears = false;
    // What becomes of the pointer's trail over each screen as the round ends: dropped; kept for the round after the pass that
    // screen is owed, which comes without a report waking it; or taken this round, when the next report wakes another.
    enum class Trail { Past, PutOff, Taken };
    std::array<Trail, kMaxMonitors> trails{};

    if (m_savingMoved.exchange(false)) {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        m_pictureReportOwed = true;
    }
    restartForgottenScenesLocked();
    const std::optional<int> heardOn = settleHeardSceneLocked(round);
    for (auto next = scenes.sessions.begin(); next != scenes.sessions.end();) {
        const uint64_t sessionId = next->first;
        SceneSession& session = (next++)->second;

        // What each screen lets the session do, for the whole round, as a video's round takes it.
        std::array<Screen, kMaxMonitors> screens;
        std::size_t drawable = 0;
        std::size_t playing = 0;
        bool moving = false;
        bool paused = false;
        bool pausedInView = false;
        bool owed = false;
        std::bitset<kMaxMonitors> gone;
        // Where the pointer went over the screen, of a session that has one and plays, and where it is now; that screen's size.
        // And its id, set also while it only owes a render: the scene goes on, so the pointer is put off, not missed.
        we::PointerTrail<we::PointerOver> pointer;
        we::Pointer pointerNow;
        OutputSize pointerOn{};
        std::optional<int> pointerFrom;
        const bool hasSounds = session.renderer->sounds() != nullptr;
        // When its picture counts as not looked at, which no frame of a scene that stands still would bring a round for.
        std::optional<SteadyTime> unwatchedAt;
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
                // Also for a fullscreen application on another screen, which does not keep what it holds for longer.
                pausedInView = pausedInView || (pausedLocked(member.monitorId) && screenDrawnLocked(member.monitorId) &&
                                                !fullscreenOnLocked(member.monitorId, Fullscreen::Covering));
                if (hasSounds && motion != Motion::Stopped) {
                    if (const auto unwatched = unwatchedAtLocked(state); unwatched && (!unwatchedAt || *unwatched < *unwatchedAt)) unwatchedAt = unwatched;
                }
                // Whatever its motion: a pass is coming that draws with this session.
                owed = owed || state.requestSeq != state.servicedSeq;
                // Stopped play ends the stretch the next frame's time is counted from.
                const bool plays = motion == Motion::Playing;
                if (!plays) state.cleanPlay.lastShown.reset();
                // A session that follows it has one screen, or is about to be parted. One that stands still hears nothing of it,
                // and is told where it is once it plays.
                if (session.members.size() == 1 && (plays || motion == Motion::RenderOwed)) pointerFrom = member.monitorId;
                if (plays && pointerFrom) {
                    if (const std::string* output = outputNameLocked(member.monitorId)) {
                        std::lock_guard<std::mutex> pointerLock(m_pointerMutex);
                        if (const auto held = m_pointers.find(*output); held != m_pointers.end()) {
                            pointer = std::exchange(held->second.trail, {});
                            pointerNow = held->second.last;
                        }
                    }
                    pointerOn = targetSizeLocked(member.monitorId);
                }
                const bool late = member.drawn && (member.drawn->awaits != 0 || member.drawn->refit) &&
                                  currentSeqLocked(member.monitorId, member.wallpaperSeq);
                if ((!plays && !late) || drawable == screens.size()) continue;
                if (plays) ++playing;
                screens[drawable++] =
                    Screen{&member, plays, state.requestSeq, seconds(1.0 / targetRateLocked(member.monitorId))};
            }
            // A pass owed tells them itself, with the images it draws on.
            if (session.members.size() == 1 && !owed) session.fit(targetSizeLocked(session.members.front().monitorId));
        }
        const bool left = gone.any();
        if (left) ++m_givenBack;
        if (session.members.empty()) {
            logSceneGivenBack(session, gone, SceneGivenBack::LastScreenLeft, std::chrono::steady_clock::now());
            leaveSoundsLocked(session, std::chrono::steady_clock::now());
            scenes.sessions.erase(sessionId);
            continue;
        }
        if (left) {
            if (session.heard && gone.test(static_cast<size_t>(session.heard->monitorId))) session.heard.reset();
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
            const SteadyTime changed = session.outdated(*screen.member) ? session.scriptsRan
                                       : drawn.refit                   ? now
                                                                       : now + seconds(*drawn.next - sceneNow);
            return std::max(drawn.slot + screen.interval, changed);
        };
        // A frame more than its interval late takes the place nearest to now among those an interval apart from
        // when it was due, so the next comes no sooner than half an interval from now. Any other keeps its own
        // place: moved on, a screen always a little late would miss every other frame.
        const auto slotOf = [now](SteadyTime due, std::chrono::nanoseconds interval) {
            const std::chrono::nanoseconds late = now - due;
            return late <= interval ? due : due + (late + interval / 2) / interval * interval;
        };

        std::chrono::nanoseconds shortest = std::chrono::nanoseconds::max();
        for (std::size_t i = 0; i < drawable; ++i) shortest = std::min(shortest, screens[i].interval);

        bool changes = false;
        bool sounding = false;
        // Whose frame a failure costs, and whether the renderer was drawing when it came: one that
        // threw mid-frame is not drawn with again, by any screen.
        std::optional<Drawing> drawing;
        bool broken = false;
        // Saved as this session's turn ends, however it ends, and so outside the state lock.
        CleanPlayCredits playedClean(m_playing);
        // Whether the renderer follows the pointer, asked again once the scripts ran: anything else that changes it waits for
        // the next round.
        bool follows = false;
        try {
            // Inside the try, so it is withdrawn before the failure path frees the session it names.
            const SceneSession::Working working(session);
            // The scripts first, at most once in the shortest interval any of its screens is drawn at, whatever their
            // number: one that moves something at each call moves it at that pace. The same spacing as a frame's, so
            // that the frame they change is drawn in the round they ran in. With no screen playing, only to have the
            // answer a screen is owed.
            const auto awaited = [&] {
                return std::any_of(screens.begin(), screens.begin() + static_cast<std::ptrdiff_t>(drawable),
                                   [&](const Screen& s) { return session.awaiting(*s.member); });
            };
            // For that answer alone there is no frame to keep up with: each look comes after as long again as it has been awaited,
            // up to what one look counts of that wait.
            const auto spacing = [&]() -> std::chrono::nanoseconds {
                if (playing > 0) return shortest;
                return std::max(shortest, std::min<std::chrono::nanoseconds>(session.renderer->scripts()->waited(), we::kScriptUnlooked));
            };
            // Before they are asked what is due. One standing still is told when it goes on, or by a pass.
            if (playing > 0) {
                session.renderer->setMedia(media);
                if (session.renderer->takesSound()) session.renderer->setSound(sound());
            } else if ((paused || pausedInView) && !owed && media != nullptr && session.renderer->media() == nullptr && session.renderer->followsMedia()) {
                // The last pass had nothing to tell it yet, as when the setting was just switched on.
                std::lock_guard<std::mutex> stateLock(m_stateMutex);
                for (const SceneSession::Member& member : session.members) {
                    ++m_monitors.at(member.monitorId).requestSeq;
                    round.retry.push_back(member.monitorId);
                }
                owed = true;
            }
            const auto tellPointer = [&] {
                follows = session.renderer->followsPointer();
                if (!pointerFrom || !follows) {
                    session.renderer->pointerStood();
                    return;
                }
                if (playing == 0) return;
                // One built, played again or come to follow it since it was last told is told where it is.
                if (pointer.empty() && session.renderer->pointerTold() != pointerNow) pointer.add(pointerNow);
                session.renderer->point(pointer.states(), pointerOn.width, pointerOn.height, sceneNow);
            };
            tellPointer();
            const auto scriptsDue = [&]() -> std::optional<SteadyTime> {
                const std::optional<double> wanted = session.scriptsNext();
                if (!wanted || (playing == 0 && !awaited())) return std::nullopt;
                return std::max(session.scriptsRan + spacing(), now + seconds(*wanted - sceneNow));
            };
            if (const auto due = scriptsDue(); due && *due <= now) {
                session.scriptsRan = slotOf(*due, spacing());
                runSceneScriptsLocked(session, now);
                // At once if they made it follow the pointer: the next round may come with a press, which must not be the first it hears.
                if (follows) {
                    follows = session.renderer->followsPointer();
                } else {
                    tellPointer();
                }
            }
            if (hasSounds) {
                // Before the frames, which take a while.
                const std::optional<double> next = bringSoundsLocked(session, sceneNow);
                sounding = session.heard && session.renderer->sounds()->goesOn();
                if (next) sooner(now + seconds(*next - sceneNow));
                if (sounding && unwatchedAt) sooner(*unwatchedAt);
            }
            if (pointerFrom && follows) trails[static_cast<size_t>(*pointerFrom)] = playing > 0 ? Trail::Taken : Trail::PutOff;
            if (const auto due = scriptsDue()) {
                changes = true;
                sooner(*due);
            }
            for (std::size_t i = 0; i < drawable; ++i) {
                const Screen& screen = screens[i];
                SceneSession::Member& member = *screen.member;
                if (!screen.plays) {
                    if (session.awaiting(member)) continue;
                    if (!session.outdated(member)) member.drawn->awaits = 0;
                }
                const bool refit = member.drawn && member.drawn->refit;
                if (!refit && (screen.plays ? !session.changes(member) : member.drawn->awaits == 0)) continue;
                changes = true;
                const SteadyTime due = dueOf(screen);
                if (due > now) {
                    sooner(due);
                    continue;
                }
                drawing = Drawing{member.monitorId, member.wallpaperSeq};
                // Before the state lock: one opened again takes a while.
                session.renderer->setTime(session.time(now));
                session.renderer->advanceVideos();
                // Checked and drawn under one acquisition, as a render's commit is.
                std::lock_guard<std::mutex> stateLock(m_stateMutex);
                const auto state = m_monitors.find(member.monitorId);
                if (state == m_monitors.end() || (screen.plays ? playingSeqLocked(member.monitorId, member.wallpaperSeq)
                                                               : currentSeqLocked(member.monitorId, member.wallpaperSeq)) != screen.requestSeq) {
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
                // One late past its interval is not clean play.
                const bool onTime = now - due <= screen.interval;
                broken = true;
                drawSceneLocked(session, member.monitorId, *target, drawnWith, now, slotOf(due, screen.interval));
                broken = false;
                round.shown.push_back(
                    ClockRound::Shown{member.monitorId, commitFrameLocked(state->second, *target, drawnWith)});
                // A frame shown is the scene working, so the retries start again from here.
                playbackBudgetLocked(state->second) = {state->second.wallpaperSeq};
                if (screen.plays && creditCleanPlayLocked(state->second, now, onTime)) playedClean.add(member.monitorId);
                drawing.reset();
                // Once only: scripts beside a screen that plays owe an answer at any time.
                if (!screen.plays) member.drawn->awaits = 0;
                if (screen.plays && session.changes(member)) {
                    sooner(dueOf(screen));
                } else if (!scriptsDue()) {
                    // For this round not to be the last, which left it as one something is wanted of.
                    sooner(now);
                }
            }
            // What the scripts ran into, where no frame came of it, and what the last frame found ended.
            if (session.statusOwed && !session.renderer->textShort()) {
                std::lock_guard<std::mutex> stateLock(m_stateMutex);
                settleSceneStatusLocked(session);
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
        hears = hears || (playing > 0 && session.renderer->followsSound());
        // What this turn's frames replaced -- canvases, text pictures -- is held until they are done. The
        // next frame's prepare frees it without a wait; with none coming soon, this does, waiting for them. What
        // scripts will change is not known, so where they run a frame is taken for coming until none has for a while.
        const bool frameSoon = std::any_of(screens.begin(), screens.begin() + static_cast<std::ptrdiff_t>(drawable),
                                           [&](const Screen& s) {
                                               // As the loop above draws it: a stopped screen awaiting the scripts is not.
                                               const bool refit = s.member->drawn && s.member->drawn->refit &&
                                                                  (s.plays || !session.awaiting(*s.member));
                                               return (refit || (s.plays && session.changes(*s.member))) && dueOf(s) < now + kRetiredHeld;
                                           }) ||
                               (changes && session.scriptsNext() && session.lastDrawn && now - *session.lastDrawn < kScriptedFrameSoon);
        if (!frameSoon && session.renderer->holdsRetired()) keepSceneViewsLocked(session);
        // After every keep of the round, any of which can change what the canvases are asked.
        if (const auto since = session.renderer->unfittedSince(); since && *since + kCanvasSettle <= std::chrono::steady_clock::now()) {
            owed = fitSceneCanvasesLocked(session, round) || owed;
        }
        if (const auto due = session.renderer->canvasMoveDue(); due && *due <= std::chrono::steady_clock::now()) {
            // No frame is owed for it, and with none soon the next round lets go of the memory they were in.
            if (moveSceneCanvasesLocked(session) && !frameSoon) sooner(now);
        }

        // Asked after the scripts ran, as nothing need bring another round.
        const bool parts = session.members.size() > 1 && (session.renderer->carriesOneScreen() || follows);
        if (parts || (session.members.size() > 1 && session.renderer->scripts() != nullptr && session.renderer->scripts()->screenRead())) {
            // A script has read the size of the screen since they came together: each of another size is given its own,
            // once for each time that can have changed. Or it has come to follow the pointer, and each is given its own.
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            for (const SceneSession::Member& member : session.members) {
                const auto found = m_monitors.find(member.monitorId);
                if (found == m_monitors.end() || found->second.wallpaperSeq != member.wallpaperSeq) continue;
                MonitorState& state = found->second;
                if (member.kept || state.requestSeq != state.servicedSeq || (!parts && session.suits(targetSizeLocked(member.monitorId)))) {
                    continue;
                }
                ++state.requestSeq;
                round.retry.push_back(member.monitorId);
                owed = true;
            }
        }

        if (session.renderer->scripts() != nullptr && session.renderer->scripts()->storedFor()) {
            // Its screen has another name now: a pass has it begin with what is kept for that.
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            for (const SceneSession::Member& member : session.members) {
                const auto found = m_monitors.find(member.monitorId);
                if (found == m_monitors.end() || found->second.wallpaperSeq != member.wallpaperSeq ||
                    found->second.requestSeq != found->second.servicedSeq || session.storesFor(screenNameLocked(member.monitorId))) {
                    continue;
                }
                ++found->second.requestSeq;
                round.retry.push_back(member.monitorId);
                owed = true;
            }
        }

        // One that follows the music may change with the next song, though nothing says when, as long as it is told of any; one
        // showing a draw that reads the sound with the next sound, which a scene kept through the silence draws with no build
        // first; and one that follows the pointer at its next move. Scripts that hear keep it by asking to run, so whether what
        // they change is seen decides nothing here.
        if (changes || owed || sounding ||
            (playing > 0 && ((music && session.renderer->followsMedia()) || session.renderer->soundSeen() ||
                             follows))) {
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

    // When to fit or move next. After every turn: a later one, or the end of a session, may have changed which memory is best for an
    // earlier one's canvases.
    for (const auto& [id, session] : scenes.sessions) {
        if (const auto since = session.renderer->unfittedSince()) sooner(*since + kCanvasSettle);
        if (const auto due = session.renderer->canvasMoveDue()) sooner(*due);
    }

    // After the frames, which may have shown or hidden what reads it.
    settleSoundLocked(round, hears);

    // A scene that would be moving and has no session: freed while it stood still, or closed by
    // another screen's failure, and only a pass builds it again. The pass either builds one or
    // records a failure, which takes the frame, and both end this.
    //
    // And one kept in a shared session with something given back since the build of its own failed,
    // or left alone in it, where its values are simply applied: once for each time that is so,
    // since the pass builds it, records the count afresh, or fails and takes it out.
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    // One given back goes on from there once built again: until then its pointer is put off too, unless it stands still.
    for (auto& [monitorId, state] : m_monitors) {
        if (!state.sceneLeftAt || !state.sceneLeftAt->pointer || sceneSessionOfLocked(monitorId).session != nullptr) continue;
        we::PointerKept& pointer = *state.sceneLeftAt->pointer;
        if (motionLocked(monitorId, state.sceneLeftAt->forSeq) == Motion::Stopped) pointer.stand();
        if (!pointer.stood) trails[static_cast<size_t>(monitorId)] = Trail::PutOff;
    }
    {
        std::lock_guard<std::mutex> pointerLock(m_pointerMutex);
        std::erase_if(m_pointers, [&](auto& held) {
            const auto bound = m_outputs.find(held.first);
            if (bound == m_outputs.end()) return true;
            const Trail trail = trails[static_cast<size_t>(bound->second)];
            held.second.wanted = trail == Trail::Taken;
            if (trail == Trail::Past) held.second.trail.clear();
            return false;
        });
    }
    std::erase_if(scenes.sounds, [&](const SceneState::ItemSounds& item) {
        return std::ranges::none_of(m_monitors, [&](const auto& entry) {
            return drawableType(entry.second.type) == Drawable::Scene && entry.second.path == item.path;
        });
    });
    if (m_health.gpu.status == HealthStatus::Fail) return;
    for (auto& [monitorId, state] : m_monitors) {
        if (drawableType(state.type) != Drawable::Scene) continue;
        bool owed = false;
        if (SceneSession* session = sceneSessionOfLocked(monitorId).session; session == nullptr) {
            // One that follows the music may have missed a song, and one that follows the pointer is to be there for it. Only
            // these have a picture of their own to come, so none other is built again to spend a resume credit, only to stand still.
            const std::optional<bool> moves = freedSceneMovesLocked(state);
            const bool sounds = moves && heardOn == monitorId && std::ranges::any_of(scenes.sounds, [&](const SceneState::ItemSounds& item) {
                                    return sameItem(item, shownItem(state)) && item.goesOn();
                                });
            owed = moves && (*moves || state.sceneBuilt.status.followsPointer || sounds) && playingSeqLocked(monitorId, state.wallpaperSeq);
            if (state.showsForgotten() && state.hasFrame && state.requestSeq == state.servicedSeq) {
                // Whether it plays or not. The screen whose own data it was first, for the others to be in step with it.
                round.retry.insert(state.sceneBuilt.storage.screenForgotten() ? round.retry.begin() : round.retry.end(), monitorId);
                ++state.requestSeq;
                continue;
            }
        } else {
            const SceneSession::Member& member = *session->member(monitorId);
            owed = member.kept && (member.kept->givenBack != m_givenBack || (session->members.size() == 1 && !member.kept->pictures)) &&
                   member.wallpaperSeq == state.wallpaperSeq && state.requestSeq == state.servicedSeq;
            // Or shown again with a picture nobody took: another, which spends the credit. Whether that one is taken says
            // whether anybody looks, and the scene may have none of its own to come.
            owed = owed || (state.uncollectedSince && resumeCreditStands(state) &&
                            std::chrono::steady_clock::now() >= *state.resumeCredit.at && playingSeqLocked(monitorId, state.wallpaperSeq));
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
