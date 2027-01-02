// SPDX-License-Identifier: GPL-3.0-or-later

#include "wallpaper_manager.h"

#include "audio/audio_output.h"
#include "audio/other_sound.h"
#include "battery_watch.h"
#include "config_preserve.h"
#include "crash_record.h"
#include "kept_rows.h"
#include "log_escape.h"
#include "media_watch.h"
#include "sound_watch.h"
#include "pass_breaks.h"
#include "renderers/static_renderer.h"
#include "resume_record.h"
#include "scan_record.h"
#include "scene_preparer.h"
#include "scene_sessions.h"
#include "video/video_pipeline.h"
#include "vulkan/device.h"
#include "wallpaper_file.h"
#include "vulkan/offscreen.h"
#include "vulkan/tier_selection.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <new>
#include <set>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>

#include <sys/stat.h>
#include <unistd.h>

#if !defined(WALLPAPERX_DEFAULT_SHADER_DIR) || !defined(WALLPAPERX_BUILD_RUNTIME_DIR) || \
    !defined(WALLPAPERX_INSTALLED_SHADER_DIR_FROM_BINDIR)
#error "the shader directory defaults must be defined by the build -- see backend/CMakeLists.txt"
#endif

namespace wallpaperx {

namespace {

// The types the DBus contract enumerates. Anything else is a client bug, and
// silently recording it would surface much later as "my wallpaper never appears".
bool isKnownType(const std::string& type) {
    return type == "static" || type == "video" || type == "scene" || type == "shader";
}

// Long enough that a slow disk is not cut off -- a healthy read measures in microseconds --
// and short enough that a stalled mount does not visibly stall a login.
constexpr std::chrono::seconds kLoadDeadline{2};

std::atomic<bool> g_loadAbandoned{false};

// Applied identically by every entry point. Validating on SetWallpaper but not on
// GetFrame would report a bad id as "no frame yet" -- a state a polling consumer is
// told to retry, so an off-by-one monitor id becomes an infinite retry loop with a
// blank wallpaper instead of an immediate error.
void requireValidMonitorId(int monitorId) {
    if (monitorId < 0 || monitorId >= WallpaperManager::kMaxMonitors) {
        throw InvalidRequest("monitor id must be a 0-based index below " +
                             std::to_string(WallpaperManager::kMaxMonitors) + ", got " +
                             std::to_string(monitorId));
    }
}

void requireValidOutputName(const std::string& outputName) {
    if (const std::string why = outputNameError(outputName); !why.empty()) {
        throw InvalidRequest(why + ": " + sanitizeForLog(outputName));
    }
}

// The build tree's shaders for an executable still in the build tree; otherwise the installed ones,
// where the install put them relative to the executable. Decided by where the executable is rather
// than by which directory exists, so neither can quietly load the other's shaders.
std::string defaultShaderDir() {
    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) return WALLPAPERX_DEFAULT_SHADER_DIR;
    const std::filesystem::path exeDir = exe.parent_path();
    // False, not an error, once the build tree is gone -- which is the usual state of an install.
    if (std::filesystem::equivalent(exeDir, WALLPAPERX_BUILD_RUNTIME_DIR, ec)) return WALLPAPERX_DEFAULT_SHADER_DIR;
    return (exeDir / WALLPAPERX_INSTALLED_SHADER_DIR_FROM_BINDIR).lexically_normal().string();
}

std::string resolveShaderDir(const std::string& configured) {
    std::string dir = configured;
    if (dir.empty()) {
        if (const char* env = std::getenv("WALLPAPERX_SHADER_DIR"); env != nullptr && *env != '\0') {
            dir = env;
        } else {
            dir = defaultShaderDir();
        }
    }

    // Checked once, here, rather than left to the first shader open: a missing directory
    // deserves a message that names it and the override, not a bare "failed to open" on
    // some .spv path.
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        throw std::runtime_error("WallpaperManager: shader directory '" + dir +
                                 "' does not exist (set WALLPAPERX_SHADER_DIR to override)");
    }
    return dir;
}

using SteadyTime = std::chrono::steady_clock::time_point;

// Bounds on the time between two pictures of a video; a scene's are spaced by targetRateLocked() alone,
// which may ask for more. The floor is a budget, not a display fact: 120 pictures a second per monitor on
// the one thread that also answers every monitor's frame request, and the most a video is drawn at
// (videoRate()); a lower refresh rate thins the pictures shown instead (showSpacing()). It is held between
// the times successive pictures are due, not imposed on each gap in the file: timestamps rounded to whole
// milliseconds put a 120 a second file at 8, 8, 9 ms, and raising every 8 without lowering the 9 plays it
// slow. The cost is real: a file authored above 120 on a 144, 165 or 240 Hz screen is played slower than its
// author meant. The ceiling reads a longer gap in the timestamps as a discontinuity rather than a pause, so a
// timestamp jump cannot freeze a wallpaper.
constexpr int kPictureRateCap = 120;
constexpr std::chrono::nanoseconds kMinPictureInterval{1'000'000'000 / kPictureRateCap};
constexpr std::chrono::nanoseconds kMaxPictureInterval = std::chrono::seconds(5);
// For a picture neither the file nor its stream gives a duration.
constexpr std::chrono::nanoseconds kFallbackPictureInterval{1'000'000'000 / 30};

std::chrono::nanoseconds ownInterval(const PictureTiming& picture) {
    if (!picture.duration || *picture.duration <= std::chrono::nanoseconds::zero()) return kFallbackPictureInterval;
    return std::clamp(*picture.duration, kMinPictureInterval, kMaxPictureInterval);
}

// How long after `before` its successor `after` is due on the file's own timeline: their
// timestamps' difference where that is usable -- for a loop's first picture, the distance to where
// the pass before ended -- else `before`'s own duration, which a timestamp going backwards or one
// jumping past the ceiling gets. The ceiling is one step's, plus `before`'s own duration for each
// picture skipped between them, so skipping deeper never lets a real jump through. Not floored: the
// floor is applied against when the previous picture was drawn.
std::chrono::nanoseconds gapBetween(const PictureTiming& before, const PictureTiming& after) {
    const std::optional<std::chrono::nanoseconds> next = after.startsPass ? after.passEnded : after.presentation;
    if (before.presentation && next) {
        const std::chrono::nanoseconds gap = *next - *before.presentation;
        const std::chrono::nanoseconds ceiling = kMaxPictureInterval + ownInterval(before) * (after.readSince - 1);
        if (gap > std::chrono::nanoseconds::zero() && gap <= ceiling) return gap;
    }
    return ownInterval(before);
}

// A span of the file's own time as it passes on screen at `speed`, which playbackSpeed() bounds.
std::chrono::nanoseconds atSpeed(std::chrono::nanoseconds span, double speed) {
    return std::chrono::nanoseconds(std::llround(static_cast<double>(span.count()) / speed));
}

// The file's own time between two pictures a screen drawing `rate` a second shows at `speed`.
std::chrono::nanoseconds showSpacing(double rate, double speed) {
    return std::chrono::nanoseconds(std::llround(1e9 * speed / rate));
}

// Whether displays at `spacings`, their grids laid from one origin, ask for pictures closer than
// `cap`, the spacing of kPictureRateCap a second, more often than the floor under the due times can
// make up: as many points a second as the cap's grid has, or more, that are not all on it. Counted
// over one second on screen. The floor would then hold each picture back further than the last, and
// the file would play slow. Points under kSamePoint apart are one: grids of nested rates drift a
// nanosecond a point from rounding their spacings.
bool overflowsCap(std::span<const std::chrono::nanoseconds> spacings, std::chrono::nanoseconds cap) {
    constexpr int64_t kSamePoint = 1000;
    const auto onGrid = [](int64_t at, int64_t step) {
        const int64_t past = at % step;
        return std::min(past, step - past) < kSamePoint;
    };
    const int64_t second = cap.count() * kPictureRateCap - kSamePoint;
    int points = 0;
    bool offCap = false;
    for (size_t i = 0; i < spacings.size(); ++i) {
        const int64_t step = spacings[i].count();
        for (int64_t k = 0; k * step < second; ++k) {
            const int64_t at = k * step;
            if (std::any_of(spacings.begin(), spacings.begin() + static_cast<std::ptrdiff_t>(i),
                            [&](std::chrono::nanoseconds earlier) { return onGrid(at, earlier.count()); })) {
                continue;
            }
            ++points;
            offCap = offCap || !onGrid(at, cap.count());
        }
    }
    return offCap && points >= kPictureRateCap;
}

// How long `picture` holds the screen at `speed`. Floored again after dividing: the due times are
// never closer than kMinPictureInterval, so an allowance or a wait under it measures a spacing the
// schedule never uses.
std::chrono::nanoseconds intervalAtSpeed(const PictureTiming& picture, double speed) {
    return std::max(atSpeed(ownInterval(picture), speed), kMinPictureInterval);
}

// The GPU lock one clock round spends on pictures decoded and dropped to reach a picture -- a session
// resuming where it stood, or software taking over from a failed hardware decoder -- before the rest of
// the round and every request queued behind it get their turn. Shared by every session in the round,
// and each still drops one picture per round, so none stalls. Well under a 60 Hz frame.
constexpr std::chrono::milliseconds kCatchUpSlice{4};
// How long a heard screen keeps its picture while dropping, a slice a round, to reach its sound; past
// it the picture held is drawn late, so a decode only just faster than the file still moves.
constexpr std::chrono::milliseconds kCatchUpHold{100};

// How far a pass's sound may sit from its first picture and still be taken as already on that pass:
// either way for a short pass, and starting after it for a file whose pictures cannot keep up. Well
// inside what anyone notices, and far above the rounding in the picture schedule.
constexpr std::chrono::milliseconds kSoundDrift{20};
// How far ahead of a pass's start its sound is asked for: past a stream's own lookahead -- the server's
// delay and a cycle -- at a desktop's usual 1024-frame quantum, so the switch lands on time.
constexpr std::chrono::milliseconds kHandOverLead{100};
// The shortest pass whose sound is handed to the next one that early, wherever its pictures are: long
// enough that pictures a catch-up hold off the sound are never taken for another pass's.
constexpr std::chrono::milliseconds kShortestHandedPass = 2 * (kHandOverLead + kCatchUpHold);
// Longer than any wallpaper: a declared length past this is ignored, as an undeclared one is, and the first
// loop measures the pass. Also keeps a garbage end clear of overflow in the sound clock's arithmetic.
constexpr std::chrono::hours kLongestDeclaredPass{10};
// How long a screen that lost the focus stays heard for another screen of its session to take it: a
// focus moving between screens comes as one report from each, the withdrawal possibly first, and a
// clock round between them would stop the sound only for it to start again. Far above two reports
// sent together; short enough that a focus leaving for no screen is still heard to stop with it.
constexpr std::chrono::milliseconds kFocusHandOver{250};

// Where a track's sound is: as last heard on its latest request, else where that request asked it to be.
// `heard` is VideoSession::heard; the track must have a play asked of it.
template <typename Heard>
AudioTrack::Clock soundAt(const AudioTrack& track, const std::optional<Heard>& heard) {
    if (heard && heard->request == track.request()) return {heard->file, heard->at, heard->rate};
    return {track.anchor()->from, track.anchor()->at, track.rate()};
}

// The pipeline's next picture, dropping one picture at a time on the way until `until`, and at least one;
// never waiting for its decode thread.
VideoPipeline::Decode decodeUntil(VideoPipeline& pipeline, SteadyTime until, PictureSkip skip) {
    for (;;) {
        const VideoPipeline::Decode step = pipeline.takeReady(skip);
        if (step != VideoPipeline::Decode::Dropping || std::chrono::steady_clock::now() >= until) return step;
    }
}

WallpaperManager::Config withCheckedTiming(WallpaperManager::Config config) {
    const auto check = [](std::chrono::steady_clock::duration value, const char* name) {
        if (value <= std::chrono::steady_clock::duration::zero() || value > WallpaperManager::kMaxTiming) {
            throw std::invalid_argument(std::string("WallpaperManager::Config::") + name +
                                        " must be positive and at most kMaxTiming");
        }
    };
    check(config.unwatchedAfter, "unwatchedAfter");
    check(config.idleSessionRelease, "idleSessionRelease");
    check(config.pausedSessionRelease, "pausedSessionRelease");
    check(config.stopSettle, "stopSettle");
    check(config.otherAudioSettle, "otherAudioSettle");
    check(config.soundKeptFor, "soundKeptFor");
    check(config.stopUnansweredFor, "stopUnansweredFor");
    check(config.refusalLogInterval, "refusalLogInterval");
    check(config.cleanPlayAfter, "cleanPlayAfter");
    check(config.stillKeptFor, "stillKeptFor");
    if (config.restartAfter) check(*config.restartAfter, "restartAfter");
    check(config.restartQuiet, "restartQuiet");
    return config;
}

// Built whole before it is stored, so a throw while sanitizing leaves the recorded check as it
// was, and moving it in cannot throw.
HealthCheck healthCheck(HealthStatus status, const std::string& detail) {
    return HealthCheck{status, sanitizeForLog(detail, 1024, LogFraming::Bare)};
}

}  // namespace

bool configLoadAbandoned() { return g_loadAbandoned.load(std::memory_order_acquire); }

WallpaperManager::WallpaperManager(Config config)
    : m_config(withCheckedTiming(std::move(config))),
      m_store(m_config.configFile),
      m_writer(m_store),
      m_playing(m_config.stateDir),
      m_plannedRestart(m_config.restartAfter ? std::optional(PlannedRestart{std::chrono::steady_clock::now() +
                                                                            *m_config.restartAfter})
                                             : std::nullopt),
      m_audio(std::make_unique<AudioOutput>(
          [](const std::string& line) {
              std::fprintf(stderr, "wallpaperx-daemon: %s\n", sanitizeForLog(line, 1024, LogFraming::Bare).c_str());
          },
          // A track's tag is the blame line of the screen it is heard on, so a death in its sound
          // counts against the video as one in its pictures does.
          [](const std::string& blame, const std::function<void()>& work) {
              const PlayingBlame decoding(blame);
              work();
          },
          // A parked session's lifetime and the planned restart rest on the sound being there, which only a
          // round reads.
          [this] { wakeClock(); })),
      m_storage(m_config.stateDir.empty() ? std::filesystem::path() : m_config.stateDir / "scene-storage",
                [this] {
                    m_savingMoved = true;
                    wakeClock();
                }),
      m_scenes(std::make_unique<SceneState>()),
      m_processorCheck([this](int monitorId, uint64_t wallpaperSeq, ProcessorCheck::Found found) {
          recordScan(monitorId, wallpaperSeq, std::move(found));
      }) {
    if (!m_config.pictureCacheDir.empty()) {
        m_preparer = std::make_unique<ScenePreparer>(ScenePreparer::Config{
            m_config.pictureCacheDir, m_config.shaderCompiler, m_config.shaderCacheDir, [this] {
                ++m_copiesMoved;
                wakeClock();
            },
            [this] { m_memoryReturn.ask(); }});
    }
    if (!m_store.enabled()) {
        // Ok, not Fail: this feeds a worst-wins aggregate, so Fail would make every daemon
        // that never opted in report itself broken.
        recordHealth(&DaemonHealth::persistence, HealthStatus::Ok, "disabled");
        return;
    }

    // Read-only. Everything that writes to the config directory is deferred to
    // preserveUnreadableConfig() and writeRepairedConfig(), which main() calls once this
    // process owns the bus name -- a second instance must not move or rewrite the running
    // daemon's config before it finds out it has no right to run.
    const LoadResult loaded = loadWithDeadline();
    m_restore = loaded.config.monitors;
    // An explicit on is no setting at all, as play is for pause.
    if (soundFromJson(loaded.config.soundJson) != true) m_sound = loaded.config.soundJson;
    m_frameRate = loaded.config.frameRateJson;
    m_otherAppFullscreen = loaded.config.otherAppFullscreenJson;
    m_otherAppAudio = loaded.config.otherAppAudioJson;
    if (otherAppAudioLocked() != OtherAudioAction::KeepRunning) m_otherAudio.heard = Condition::Held;
    m_displayAsleep = loaded.config.displayAsleepJson;
    if (m_config.awaitReports && (otherAppFullscreenLocked() == OtherAppAction::Stop ||
                                  displayAsleepActionLocked() == DisplayAsleepAction::Stop)) {
        m_stop = Stop{Stop::Phase::Starting, Stop::Cause::Fullscreen, std::chrono::steady_clock::now(), {}};
    }
    m_onBatterySetting = loaded.config.onBatteryJson;
    if (onBatteryLocked() != BatteryAction::KeepRunning) m_onBattery = Condition::Held;
    m_postProcessing = loaded.config.postProcessingJson;
    m_textureResolution = loaded.config.textureResolutionJson;
    m_pictureCompression = loaded.config.pictureCompressionJson;
    m_mediaIntegration = loaded.config.mediaIntegrationJson;
    if (m_preparer) m_preparer->setCompress(pictureCompressionLocked() == PictureCompression::On);
    m_loadPreservable = loaded.preservable;
    m_loadMalformed = loaded.malformedEntries;
    m_loadError = loaded.error;

    // Raw, not sanitized: healthCheck() is the single sanitizer, and escaping twice
    // turns one backslash in a path into two in what the user reads.
    if (loaded.malformedEntries > 0) {
        m_kept.note(std::to_string(loaded.malformedEntries) + " malformed entries ignored");
    }

    if (!loaded.error.empty()) {
        // Set before any preservation is attempted, and cleared only if the file is
        // actually moved aside: until then, overwriting it would destroy the user's only
        // copy of every other monitor.
        m_writer.refuse(m_store.file().string() +
                        ": not saved, this run could not read it and will not overwrite it");
        recordHealth(&DaemonHealth::persistence, HealthStatus::Fail,
                     keptDetail(loaded.error));
        return;
    }

    recordHealth(&DaemonHealth::persistence, HealthStatus::Ok,
                 keptDetail(m_store.file().string()));
}

void WallpaperManager::preserveUnreadableConfig() {
    if (!m_store.enabled()) return;

    // The render worker is already running when main() calls this, so every touch of this
    // object's state below is under m_stateMutex. The copy itself is filesystem work and stays
    // outside it: a stalled mount must not hold up a render.
    if (m_loadError.empty()) {
        // A pending repair means a rewrite from live state is coming, and a row the manager
        // rejected parses cleanly, lives nowhere else, and is what that rewrite removes.
        bool repairPending = false;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            repairPending = m_repair.has_value();
        }
        if (!m_loadPreservable || (m_loadMalformed == 0 && !repairPending)) return;

        // Copied, not moved: the entries this build understood are restored from this same file.
        const PreservedCopy copy = preserveConfig(m_store.file(), /*move=*/false);

        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        m_repairCopied = !copy.kept.empty();
        m_kept.note(copy.kept.empty() ? "not copied: " + copy.why : "copied to " + copy.kept);
        // Sticky: the rejected rows exist in this file alone and the rewrite removing them
        // is coming. Saving is not refused over it -- later wallpaper changes are the larger
        // loss -- so a write that succeeds later must not clear the record of that loss.
        if (!m_repairCopied) m_preserveFailed = true;
        recordHealthLocked(&DaemonHealth::persistence,
                           m_repairCopied ? HealthStatus::Ok : HealthStatus::Fail,
                           keptDetail(m_store.file().string()));
        return;
    }

    PreservedCopy copy;
    if (m_loadPreservable) copy = preserveConfig(m_store.file(), /*move=*/true);

    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (m_loadPreservable) {
        if (copy.kept.empty()) {
            m_kept.note("not kept: " + copy.why);
        } else {
            // Safe to save over it now: the bytes are at `kept` whether or not the original
            // went, and `why` says so when it did not.
            m_writer.allow();
            m_kept.note(copy.why.empty() ? "kept as " + copy.kept
                                                : "kept as " + copy.kept + "; " + copy.why);
        }
    }
    // Every path reports. Saying the config could not be read while staying silent about
    // whether a copy survived sends the user looking for a file that is not there.
    if (m_writer.refusing()) m_kept.note("not saving over it");
    recordHealthLocked(&DaemonHealth::persistence, HealthStatus::Fail, keptDetail(m_loadError));
}

void WallpaperManager::writeRepairedConfig() {
    std::optional<PersistedConfig> repair;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        repair.swap(m_repair);
    }
    if (!repair) return;

    // Written whether or not a copy was taken: the next ordinary save rebuilds the file from
    // the same live state, so refusing this one write protects nothing while refusing every
    // write costs every later wallpaper choice. m_preserveFailed reports it instead.
    //
    // Queued, not waited on: the bus name is held and no event loop exists yet, so a wait here
    // answers nothing.
    queuePersist(std::move(*repair));
}

void WallpaperManager::recordStartingVideos() {
    std::vector<PlayingVideo> videos;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        videos.swap(m_startingVideos);
    }
    m_playing.start(videos);
}

void WallpaperManager::endPlayingRecord() { m_playing.end(); }

void WallpaperManager::forgetResumeRecord() { removeResumeRecord(m_config.stateDir); }

bool WallpaperManager::anyScreenSeenLocked() const {
    // Holds, not a frame or a wallpaper: a monitor nobody has collected from, like one whose screen has
    // gone with its consumer, is in front of nobody and must not hold the restart off for ever.
    for (const auto& [monitorId, state] : m_monitors) {
        if (!state.holds.empty() && screenDrawnLocked(monitorId) && !fullscreenOnLocked(monitorId, Fullscreen::Covering) &&
            yieldToSleepLocked(monitorId) == Yield::Nothing) {
            return true;
        }
    }
    return false;
}

bool WallpaperManager::restartNoticedLocked() const {
    // The track's own word, not MonitorSoundStatus::heard, which holds for a wallpaper with no sound too.
    // Unknown is a file still being opened to find out.
    const auto sounds = [](const auto& entry) {
        const AudioTrack* track = entry.second.audio.get();
        return track != nullptr && track->anchor() &&
               (track->content() == AudioTrack::Content::Unknown ||
                (track->content() == AudioTrack::Content::Sound && track->served()));
    };
    const auto sceneSounds = [](const auto& entry) {
        const we::SceneSounds* scene = entry.second.renderer->sounds();
        return scene != nullptr && scene->served();
    };
    return anyScreenSeenLocked() || std::any_of(m_videoSessions.begin(), m_videoSessions.end(), sounds) ||
           std::ranges::any_of(m_scenes->sessions, sceneSounds);
}

std::optional<SteadyTime> WallpaperManager::planRestart(SteadyTime now) noexcept {
    if (!m_plannedRestart) return std::nullopt;
    try {
        {
            // Settles nearly every round without the lock the frame hand-overs wait for. A scope of its own:
            // m_gpuMutex is never taken inside m_stateMutex.
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            if (anyScreenSeenLocked()) {
                m_plannedRestart->unseenSince.reset();
                return std::nullopt;
            }
        }

        // Where each screen's video stands: the picture its session shows there, or the one it was
        // released at, each with the identity of the bytes it was decoded from, which the path may no
        // longer name. A position without one cannot be checked on resuming, so it is not kept.
        std::vector<ResumePoint> points;
        const auto stand = [&points](int monitorId, const std::string& path, StreamPosition at,
                                     const std::optional<FileIdentity>& file,
                                     std::optional<std::chrono::nanoseconds> passFirst) {
            if (!file) return;
            std::optional<int64_t> storedFirst;
            if (passFirst) storedFirst = passFirst->count();
            points.push_back(ResumePoint{monitorId, path, file->device, file->inode, file->size, file->modifiedNs,
                                         at.stored(), storedFirst});
        };
        {
            std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            if (restartNoticedLocked()) {
                m_plannedRestart->unseenSince.reset();
                return std::nullopt;
            }
            if (!m_plannedRestart->unseenSince) m_plannedRestart->unseenSince = now;
            const SteadyTime due = std::max(m_plannedRestart->at, *m_plannedRestart->unseenSince + m_config.restartQuiet);
            if (now < due) return due;
            for (const auto& [monitorId, state] : m_monitors) {
                if (drawableType(state.type) != Drawable::Clip) continue;
                if (const VideoSessionRef ref = videoSessionOfLocked(monitorId); ref.session != nullptr) {
                    for (const VideoSession::Member& member : ref.session->members) {
                        if (member.monitorId != monitorId || member.wallpaperSeq != state.wallpaperSeq || !member.shown) continue;
                        stand(monitorId, state.path, *member.shown, ref.session->file, ref.session->passStart());
                    }
                } else if (state.releasedAt && state.releasedAt->forSeq == state.wallpaperSeq) {
                    stand(monitorId, state.path, state.releasedAt->shown, state.releasedAt->file,
                          state.releasedAt->passFirst);
                }
            }
        }

        // Outside the locks, which a stalled disk would hold up. A record that could not be written costs
        // each video its place, never the restart: the memory it frees is the reason for it.
        try {
            const std::string why = m_config.stateDir.empty() ? std::string() : writeResumeRecord(m_config.stateDir, points);
            if (!why.empty()) {
                std::fprintf(stderr, "wallpaperx-daemon: the videos will start from their first picture after the "
                                     "planned restart: %s\n", sanitizeForLog(why, 1024).c_str());
            }
        } catch (...) {
            std::fprintf(stderr, "wallpaperx-daemon: the videos will start from their first picture after the "
                                 "planned restart: the record of where they stand could not be written\n");
        }
        // Written before the stop is asked for, so the stop never races the write; taken back when the
        // stop under way is one whose next start must not resume from it.
        bool keep = false;
        try {
            keep = m_config.onPlannedRestart && m_config.onPlannedRestart();
        } catch (...) {
            removeResumeRecord(m_config.stateDir);
            throw;
        }
        if (!keep) removeResumeRecord(m_config.stateDir);
        m_plannedRestart.reset();
        return std::nullopt;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wallpaperx-daemon: the planned restart could not be prepared, asking again later: %s\n",
                     sanitizeForLog(e.what(), 1024).c_str());
    } catch (...) {
        std::fprintf(stderr, "wallpaperx-daemon: the planned restart could not be prepared, asking again later\n");
    }
    return now + m_config.restartQuiet;
}

bool WallpaperManager::liveHolds(int monitorId) const {
    // The same rule LiveWallpapers::holds applies, asked directly of the map. Kept apart
    // because restoreSaved() asks it once per config row -- up to about 28,000 of them, on the
    // startup thread -- and because that loop fills m_monitors as it goes, so a snapshot taken
    // before it would answer for a state that has since moved on.
    const auto live = m_monitors.find(monitorId);
    return live != m_monitors.end() && (!live->second.type.empty() || !live->second.path.empty());
}

LiveWallpapers WallpaperManager::liveWallpapers() const {
    LiveWallpapers live;
    live.rows.reserve(m_monitors.size());
    for (const auto& [monitorId, state] : m_monitors) {
        PersistedWallpaper row;
        row.monitorId = monitorId;
        row.type = state.type;
        row.path = state.path;
        row.propertiesJson = toJsonText(state.properties);
        live.rows.push_back(std::move(row));
    }
    for (const auto& [name, monitorId] : m_outputs) {
        const auto size = m_outputSizes.find(name);
        live.outputs.emplace(name, OutputBinding{monitorId, size == m_outputSizes.end()
                                                                ? std::nullopt
                                                                : std::optional<OutputSize>(size->second)});
    }
    live.pause = m_pauseSettings;
    live.sound = m_soundSettings;
    live.frameRate = m_frameRateSettings;
    return live;
}

PersistedConfig WallpaperManager::configToWriteLocked() const {
    return PersistedConfig{.monitors = m_kept.rowsToWrite(liveWallpapers()),
                           .soundJson = m_sound,
                           .frameRateJson = m_frameRate,
                           .otherAppFullscreenJson = m_otherAppFullscreen,
                           .otherAppAudioJson = m_otherAppAudio,
                           .displayAsleepJson = m_displayAsleep,
                           .onBatteryJson = m_onBatterySetting,
                           .postProcessingJson = m_postProcessing,
                           .textureResolutionJson = m_textureResolution,
                           .pictureCompressionJson = m_pictureCompression,
                           .mediaIntegrationJson = m_mediaIntegration};
}

std::string WallpaperManager::keptDetail(const std::string& base) const {
    return m_kept.detail(base, liveWallpapers());
}

// Out of line, and non-trivial for a reason: Device and OffscreenTargetManager are
// only forward-declared in the header, so the unique_ptr deleters need their
// definitions, which are visible here.
WallpaperManager::~WallpaperManager() {
    // First, before the sessions are torn down: a death in that teardown is counted for nobody.
    m_playing.end();
    // Its thread works on no wallpaper shown, and wakes the clock.
    m_preparer.reset();

    // Before the teardown below, which can hang. The scripts' processes answer side by side, so one wait does for all.
    const SteadyTime lastAnswers = std::chrono::steady_clock::now() + we::kLastAnswerWait;
    for (auto& [id, session] : m_scenes->sessions) {
        if (we::SceneScripts* scripts = session.renderer->scripts()) scripts->finish(lastAnswers);
    }
    const SteadyTime now = std::chrono::steady_clock::now();
    m_storage.flush(std::max(m_flushUntil.value_or(now + kStorageFlushLimit), now + kLeastFlushWait));

    // The Device was created on the render thread but destroyed on the owner's, which is
    // GPU work on the wrong thread. Legitimate only because the worker is joined first
    // (~DbusService stops it, and main declares the service after the manager). Adopting
    // explicitly, rather than not checking teardown, keeps the affinity check where
    // use-after-free actually lives.
    if (m_device) {
        m_device->adoptGpuThread();
    }

    // Sessions are freed by member destruction, with no crash record: one left by a stop main's
    // teardown alarm abandoned would refuse a wallpaper that drew. That alarm is all that bounds
    // this teardown, which can enter ffmpeg's unbounded wait.
}

const char* toString(HealthStatus status) {
    switch (status) {
        case HealthStatus::Pending: return "pending";
        case HealthStatus::Ok: return "ok";
        case HealthStatus::Fail: return "fail";
    }
    return "unknown";
}

void WallpaperManager::recordHealth(HealthCheck DaemonHealth::*which, HealthStatus status,
                                    const std::string& detail) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    recordHealthLocked(which, status, detail);
}

void WallpaperManager::recordHealthLocked(HealthCheck DaemonHealth::*which, HealthStatus status,
                                          const std::string& detail) {
    m_health.*which = healthCheck(status, detail);
}

void WallpaperManager::recordConfigServer(bool listening, const std::string& detail) {
    recordHealth(&DaemonHealth::configServer, listening ? HealthStatus::Ok : HealthStatus::Fail, detail);
}

void WallpaperManager::recordConfigServerShutdown(const std::string& detail) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (m_health.configServer.status != HealthStatus::Ok) return;
    recordHealthLocked(&DaemonHealth::configServer, HealthStatus::Fail, detail);
}

bool WallpaperManager::tryAttachConfigServer() {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (m_configServerAttached) return false;
    m_configServerAttached = true;
    return true;
}

void WallpaperManager::detachConfigServer() {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    m_configServerAttached = false;
}

void WallpaperManager::ensureGpu() {
    if (m_device) return;

    // Each phase records its outcome before rethrowing, so /health names which dependency
    // failed rather than burying it in one monitor's lastError. The shader directory is
    // resolved first because it is the cheapest of the three, and a missing one would
    // otherwise be reported only after a full Vulkan device creation and teardown.
    try {
        m_resolvedShaderDir = resolveShaderDir(m_config.shaderDir);
    } catch (const std::exception& e) {
        bool newlyFailed = false;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            newlyFailed = m_health.shaders.status != HealthStatus::Fail;
            recordHealthLocked(&DaemonHealth::shaders, HealthStatus::Fail, e.what());
        }
        // Once per failure, not per render: every render retries this.
        if (newlyFailed) {
            std::fprintf(stderr, "wallpaperx-daemon: nothing can be drawn: %s\n",
                         sanitizeForLog(e.what(), 1024).c_str());
        }
        throw;
    }
    recordHealth(&DaemonHealth::shaders, HealthStatus::Ok, m_resolvedShaderDir);

    // Built into locals and only committed on full success. Assigning m_device first
    // would leave a half-initialised manager if the target manager throws: m_device set,
    // m_targets null, and every later call taking the "already initialised" early return
    // straight into a null dereference.
    OwnedDevice device;
    std::unique_ptr<OffscreenTargetManager> targets;
    try {
        device.reset(new Device(m_config.enableValidation, m_config.onDeviceLost));
        targets = std::make_unique<OffscreenTargetManager>(*device);
    } catch (const std::exception& e) {
        recordHealth(&DaemonHealth::gpu, HealthStatus::Fail, e.what());
        throw;
    }

    // targets holds a Device& to the object the local unique_ptr owns; moving the
    // pointer does not move the object, so that reference stays valid.
    m_device = std::move(device);
    m_targets = std::move(targets);

    // Published as a plain copy so status() can report the GPU without taking m_gpuMutex
    // -- which a render holds for its whole duration, and GetStatus must not wait on.
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        m_gpuStatus.initialized = true;
        m_gpuStatus.name = m_device->info().gpuName;
        m_gpuStatus.descriptorTier = toString(m_device->descriptorTier());
        m_gpuStatus.frameSync = m_device->info().hasExternalSemaphoreFd;
        m_gpuStatus.videoInlineParameters = m_device->videoInlineParameters();
    }
    recordHealth(&DaemonHealth::gpu, HealthStatus::Ok,
                 m_gpuStatus.name + " (" + m_gpuStatus.descriptorTier + ")");

    // Here rather than at startup: the device is created lazily, so a tier printed earlier
    // would be a guess. Format matches wallpaperx-device-probe, to be comparable line for line.
    std::printf("wallpaperx-daemon: GPU: %s | Vendor: %s | Descriptor tier: %s\n",
                m_device->info().gpuName.c_str(), toString(m_device->info().vendor),
                toString(m_device->descriptorTier()));
    // Said either way when asked for: no [vulkan] line is a clean run only if something was listening.
    if (m_config.enableValidation) {
        std::fputs(m_device->validationLayerActive()
                       ? "wallpaperx-daemon: Vulkan validation layer active\n"
                       : "wallpaperx-daemon: Vulkan validation was asked for but the layer is not active -- "
                         "nothing is checking this run\n",
                   stdout);
    }
    std::fflush(stdout);
}

bool WallpaperManager::stopsForLostDevice() const {
    if (!m_config.onDeviceLost) return false;
    std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
    return m_device && m_device->lost();
}

bool WallpaperManager::targetsSized(int monitorId, OutputSize size) const {
    // Keyed on the dimensions, not on mere existence: create() replaces and waits for idle, so
    // reuse is worth it, and a screen that reported a new size is not drawn at the old one.
    return m_targets->has(monitorId) && m_targets->get(monitorId).width == size.width &&
           m_targets->get(monitorId).height == size.height;
}

namespace {

// How long a consumer has had a monitor to itself before the images a second one needed go.
constexpr std::chrono::seconds kAloneFor{10};
// How soon after the images for a second consumer could not be made it is tried again: doubled each time up to the last,
// and from the first again whenever that consumer asks, as it does while the picture moves.
constexpr std::chrono::seconds kShortRingWait{2};
constexpr std::chrono::seconds kLongestShortRingWait{16};
// For images out of every ring that the GPU may still draw into; where something plays, a round comes sooner.
constexpr std::chrono::seconds kRetiredImagesWait{1};

// Whether the clock is to look at a ring that many consumers held images of, now that `left` do: it may be deeper than it
// needs, or its monitor held by nobody.
bool clockOwed(std::size_t before, std::size_t left) { return left < before && left < 2; }

}  // namespace

bool WallpaperManager::ensureTargets(int monitorId, OutputSize size) {
    if (targetsSized(monitorId, size)) {
        // settleStopLocked() leaves a monitor the one it shows, which stays up and in its readers' hands.
        std::size_t readers = 0;
        if (m_targets->depth(monitorId) < 2) {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) readers = it->second.holds.size();
        }
        if (readers < 2) {
            m_targets->refill(monitorId, kLeastDepth);
            return false;
        }
        if (refillRingLocked(monitorId, kShortRingWait, Relief::KeptStillsThenIdleScene)) return false;
        // With fewer than they need, one that gives nothing back would leave the other without a picture to come.
        // New images are in nobody's hands: the first to ask has enough, and the next is the newcomer.
    }

    m_targets->create(monitorId, size.width, size.height, kLeastDepth);
    forgetImages(monitorId);
    return true;
}

bool WallpaperManager::deepenRingLocked(int monitorId, const std::string& client) {
    std::size_t consumers = 0;
    bool holds = false;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(monitorId);
        if (it == m_monitors.end()) return true;
        holds = std::ranges::contains(it->second.holds, client, &BufferHold::client);
        consumers = it->second.holds.size() + (holds ? 0 : 1);
    }
    if (consumers < 2) return true;
    const std::size_t depth = m_targets->depth(monitorId);
    if (depth >= ringDepthFor(consumers)) {
        m_rings.insert_or_assign(monitorId, RingShared{});
        return true;
    }
    // The one image settleStopLocked() left is anyone's: a render makes others before it draws.
    if (depth < 2) return true;
    if (const auto ring = m_rings.find(monitorId); ring != m_rings.end()) {
        if (RingShort* const shortOf = std::get_if<RingShort>(&ring->second)) {
            // Left to the clock, which tells everyone refused; only brought forward.
            *shortOf = RingShort{std::min(shortOf->again, std::chrono::steady_clock::now() + kShortRingWait), kShortRingWait};
            return holds;
        }
    }
    // One that holds images already goes by what is free, as ever: it is a newcomer that waits.
    return refillRingLocked(monitorId, kShortRingWait, Relief::KeptStills) || holds;
}

bool WallpaperManager::refillRingLocked(int monitorId, std::chrono::seconds wait, Relief relief) {
    RingState& ring = m_rings[monitorId];
    try {
        retryOnShortageLocked(relief, [&] { m_targets->refill(monitorId, kTargetDepth); });
        ring = RingShared{};
        return true;
    } catch (const std::exception& e) {
        // A fault is not recorded as the GPU's health, on which every screen stands still until a render is asked for.
        if (!std::holds_alternative<RingShort>(ring)) {
            std::fprintf(stderr, "wallpaperx-daemon: monitor %d cannot have the %u images a second consumer needs, which waits for them: %s\n",
                         monitorId, kTargetDepth, sanitizeForLog(e.what(), 1024).c_str());
        }
        ring = RingShort{std::chrono::steady_clock::now() + wait, wait};
        return false;
    }
}

void WallpaperManager::settleRingsLocked(SteadyTime now, ClockRound& round) {
    if (!m_targets) return;
    const auto sooner = [&round](SteadyTime at) {
        if (!round.nextDue || at < *round.nextDue) round.nextDue = at;
    };
    const uint64_t givenBack = m_givenBack;
    for (auto next = m_rings.begin(); next != m_rings.end();) {
        const auto entry = next++;
        const int monitorId = entry->first;
        RingState& ring = entry->second;
        std::size_t consumers = 0;
        // Of a ring that is short: someone asks for its pictures and holds none.
        bool waited = false;
        std::optional<uint64_t> readable;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) {
                const std::vector<BufferHold>& holds = it->second.holds;
                consumers = holds.size();
                waited = std::holds_alternative<RingShort>(ring) && std::ranges::any_of(m_askedForPictures, [&](const auto& asker) {
                    return asker.second.test(static_cast<std::size_t>(monitorId)) && !std::ranges::contains(holds, asker.first, &BufferHold::client);
                });
                if (frameStillReadableLocked(it->second)) readable = it->second.generation;
            }
        }
        // For whoever was refused to ask again. With no picture to take, the next one tells them.
        const auto tell = [&] {
            const auto told = [&](const ClockRound::Shown& picture) { return picture.monitorId == monitorId; };
            if (readable && std::ranges::none_of(round.shown, told)) round.shown.push_back(ClockRound::Shown{monitorId, *readable});
        };
        const std::size_t depth = m_targets->depth(monitorId);
        if (depth < 2) {
            // Gone, or a stop has left the one that is anyone's, whatever a reader was refused for.
            if (!std::holds_alternative<RingAlone>(ring)) tell();
            m_rings.erase(entry);
            continue;
        }
        if (const RingShort* const shortOf = std::get_if<RingShort>(&ring)) {
            // Whoever was refused is gone or was served since, or those that kept it from what there is are gone, which told it.
            if (consumers == 0 || (consumers == 1 && !waited)) {
                m_rings.erase(entry);
                continue;
            }
            if (now < shortOf->again) {
                sooner(shortOf->again);
                continue;
            }
            const RingShort tried = *shortOf;
            if (!refillRingLocked(monitorId, std::min(2 * tried.wait, kLongestShortRingWait), Relief::KeptStills)) {
                if (tried.lastCall) {
                    m_rings.erase(entry);
                    continue;
                }
                RingShort& again = std::get<RingShort>(ring);
                // One that still wants the picture asks at this, which starts the tries over. One that does not is no reason for more.
                if (tried.wait == kLongestShortRingWait) {
                    again.lastCall = true;
                    tell();
                }
                sooner(again.again);
                continue;
            }
            tell();
        } else if (depth <= kLeastDepth) {
            m_rings.erase(entry);
            continue;
        }
        if (consumers > 1) {
            ring = RingShared{};
            continue;
        }
        if (!std::holds_alternative<RingAlone>(ring)) ring = RingAlone{now};
        if (const SteadyTime at = std::get<RingAlone>(ring).since + kAloneFor; now < at) {
            sooner(at);
            continue;
        }
        // None can come to be held before shrink(): that takes m_gpuMutex.
        std::vector<uint64_t> held;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            held = heldBuffersLocked(monitorId);
        }
        m_targets->shrink(monitorId, kLeastDepth, held);
        m_rings.erase(entry);
    }
    if (m_targets->freeRetired()) ++m_givenBack;
    if (m_targets->holdsRetired()) sooner(now + kRetiredImagesWait);
    // What waits for that was looked at earlier in the round.
    if (m_givenBack != givenBack) sooner(now);
}

void WallpaperManager::releaseTarget(int monitorId) {
    if (m_targets && m_targets->has(monitorId)) {
        m_targets->destroy(monitorId);
        if (!m_targets->has(monitorId)) ++m_givenBack;
        forgetImages(monitorId);
    }
}

// Takes m_stateMutex itself, so its callers hold m_gpuMutex and not m_stateMutex.
void WallpaperManager::forgetImages(int monitorId) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    auto it = m_monitors.find(monitorId);
    if (it == m_monitors.end()) return;
    it->second.holds.clear();
    // With every image replaced there is nothing left to refuse a consumer for, so a refusal
    // after this is a new episode rather than the one these reports covered.
    it->second.refusalsReported.clear();
    it->second.hasFrame = false;
}

std::string WallpaperManager::screenNameLocked(int monitorId) const {
    const std::string* const name = outputNameLocked(monitorId);
    return name != nullptr ? *name : std::string();
}

const std::string* WallpaperManager::outputNameLocked(int monitorId) const {
    // A scan, not an index: bindOutputLocked() gives each monitor at most one name, so this
    // holds no more entries than there are monitors.
    const auto bound = std::ranges::find(m_outputs, monitorId, [](const auto& output) { return output.second; });
    return bound == m_outputs.end() ? nullptr : &bound->first;
}

std::optional<OutputSize> WallpaperManager::reportedSizeLocked(int monitorId) const {
    const std::string* name = outputNameLocked(monitorId);
    if (name == nullptr) return std::nullopt;
    const auto size = m_outputSizes.find(*name);
    if (size == m_outputSizes.end()) return std::nullopt;
    return size->second;
}

std::optional<double> WallpaperManager::refreshRateLocked(int monitorId) const {
    const std::string* name = outputNameLocked(monitorId);
    if (name == nullptr) return std::nullopt;
    const auto rate = m_outputRefreshRates.find(*name);
    if (rate == m_outputRefreshRates.end()) return std::nullopt;
    return rate->second;
}

double WallpaperManager::targetRateLocked(int monitorId) const {
    const std::optional<double> refresh = refreshRateLocked(monitorId);
    if (const auto shown = m_monitors.find(monitorId);
        shown != m_monitors.end() && drawableType(shown->second.type) == Drawable::Clip) {
        return videoRate(refresh);
    }
    std::optional<int> setting;
    if (const auto own = m_frameRateSettings.find(monitorId); own != m_frameRateSettings.end()) {
        setting = frameRateFromJson(own->second);
    }
    return drawnRate(setting.value_or(frameRateFromJson(m_frameRate).value_or(kDefaultFrameRate)), refresh);
}

// Bound names number at most kMaxMonitors, so past that there is always an unbound one to drop.
// Which goes does not matter at any real connector count; the bound is against a client cycling
// through names.
void WallpaperManager::pruneOutputReportsLocked() {
    const auto limit = static_cast<std::size_t>(kMaxMonitors);
    const auto prune = [&](auto& reports, auto nameOf) {
        for (auto it = reports.begin(); it != reports.end() && reports.size() > limit;) {
            if (m_outputs.count(nameOf(*it)) != 0) {
                ++it;
                continue;
            }
            it = reports.erase(it);
        }
    };
    const auto key = [](const auto& entry) -> const std::string& { return entry.first; };
    prune(m_outputSizes, key);
    prune(m_outputRefreshRates, key);
    prune(m_outputsDrawn, key);
    prune(m_outputsFullscreen, key);
}

OutputSize WallpaperManager::targetSizeLocked(int monitorId) const {
    return reportedSizeLocked(monitorId).value_or(OutputSize{m_config.width, m_config.height});
}

void WallpaperManager::redrawIfResizedLocked(int monitorId, OutputSize before, std::vector<int>& toRender) {
    if (targetSizeLocked(monitorId) == before) return;
    auto it = m_monitors.find(monitorId);
    // A quarantined request is never drawn, so a pass for it would draw nothing.
    if (it == m_monitors.end() || !isRenderableType(it->second.type) || it->second.quarantined) return;
    // Recorded before the bump, so a render owed is never lost to an allocation failure.
    toRender.push_back(monitorId);
    // The frame stays until the pass that redraws it rebuilds the images; renderPending() does not
    // let a pass overtaken after that leave the monitor without one. A pass that fails is reported
    // like any failed render.
    ++it->second.requestSeq;
}

std::vector<uint64_t> WallpaperManager::flattenHolds(const std::vector<BufferHold>& holds) {
    std::vector<uint64_t> held;
    flattenHolds(holds, held);
    return held;
}

void WallpaperManager::flattenHolds(const std::vector<BufferHold>& holds, std::vector<uint64_t>& out) {
    out.clear();
    for (const BufferHold& hold : holds) {
        for (const HeldBuffer& buffer : hold.buffers) out.push_back(buffer.id);
    }
}

std::vector<uint64_t> WallpaperManager::heldBuffersLocked(int monitorId) const {
    auto it = m_monitors.find(monitorId);
    if (it == m_monitors.end()) return {};
    return flattenHolds(it->second.holds);
}

WallpaperManager::Handover WallpaperManager::withHandover(std::vector<BufferHold> holds, const std::string& client,
                                                          uint64_t bufferId, uint64_t handover, uint32_t descriptors) {
    auto holder = std::find_if(holds.begin(), holds.end(),
                               [&client](const BufferHold& hold) { return hold.client == client; });
    if (holder == holds.end()) {
        if (holds.size() >= kMaxHoldersPerMonitor) return {};
        holds.push_back(BufferHold{client, {}});
        holder = holds.end() - 1;
    }

    std::vector<HandoverCharge> charges;
    if (descriptors != 0) charges.push_back(HandoverCharge{handover, descriptors});

    // The same image again -- a consumer fetching the frame it is already showing -- is the claim it
    // already has, not a second one; only the reply is recorded.
    const auto held = std::find_if(holder->buffers.begin(), holder->buffers.end(),
                                   [bufferId](const HeldBuffer& buffer) { return buffer.id == bufferId; });
    if (held != holder->buffers.end()) {
        const uint64_t previous = std::exchange(held->newest, handover);
        held->charges.insert(held->charges.end(), charges.begin(), charges.end());
        return Handover{std::move(holds), Handover::Outcome::AlreadyHeld, previous};
    }

    // Refused rather than trimmed: this consumer's oldest image is one it has given no sign of
    // having stopped reading, and a claim taken back here is a render drawn under a reader.
    if (holder->buffers.size() >= kMaxHeldPerClient) return {};

    holder->buffers.push_back(HeldBuffer{bufferId, handover, 0, std::move(charges)});
    return Handover{std::move(holds), Handover::Outcome::Granted};
}

namespace {

// `client`'s record of `bufferId` in `holds`, or nothing.
std::optional<std::pair<std::vector<BufferHold>::iterator, std::vector<HeldBuffer>::iterator>> findHeld(
    std::vector<BufferHold>& holds, const std::string& client, uint64_t bufferId) {
    const auto holder =
        std::find_if(holds.begin(), holds.end(), [&client](const BufferHold& hold) { return hold.client == client; });
    if (holder == holds.end()) return std::nullopt;
    const auto held = std::find_if(holder->buffers.begin(), holder->buffers.end(),
                                   [bufferId](const HeldBuffer& buffer) { return buffer.id == bufferId; });
    if (held == holder->buffers.end()) return std::nullopt;
    return std::pair{holder, held};
}

void endClaim(std::vector<BufferHold>& holds, std::vector<BufferHold>::iterator holder,
              std::vector<HeldBuffer>::iterator held) {
    holder->buffers.erase(held);
    if (holder->buffers.empty()) holds.erase(holder);
}

}  // namespace

bool WallpaperManager::releaseHandoversLocked(MonitorState& state, const std::string& client, uint64_t bufferId,
                                              uint64_t handover) {
    const auto found = findHeld(state.holds, client, bufferId);
    if (!found) return false;
    const auto [holder, held] = *found;
    if (handover >= held->newest) {
        endClaim(state.holds, holder, held);
        return true;
    }
    held->released = std::max(held->released, handover);
    std::erase_if(held->charges, [handover](const HandoverCharge& charge) { return charge.handover <= handover; });
    return false;
}

bool WallpaperManager::undoHandoverLocked(MonitorState& state, const std::string& client, uint64_t bufferId,
                                          const HandoverRecord& record) {
    const auto found = findHeld(state.holds, client, bufferId);
    if (!found) return false;
    const auto [holder, held] = *found;
    // Only an export makes a hand-over newer than this one, and every caller runs before another
    // export could; a different number means the claim this record was added to has ended.
    if (held->newest != record.number) return false;
    if (record.previous <= held->released) {
        endClaim(state.holds, holder, held);
        return true;
    }
    held->newest = record.previous;
    std::erase_if(held->charges,
                  [&record](const HandoverCharge& charge) { return charge.handover == record.number; });
    return false;
}

uint32_t WallpaperManager::descriptorsOf(const BufferHold& hold) {
    uint32_t total = 0;
    for (const HeldBuffer& buffer : hold.buffers) {
        for (const HandoverCharge& charge : buffer.charges) total += charge.descriptors;
    }
    return total;
}

uint32_t WallpaperManager::descriptorsInFlightLocked(const std::string& client) const {
    uint32_t total = 0;
    for (const auto& [monitorId, state] : m_monitors) {
        for (const BufferHold& hold : state.holds) {
            if (hold.client == client) total += descriptorsOf(hold);
        }
    }
    for (const ConsumerTimeline& entry : m_acquireTimelines) {
        if (!entry.departed && entry.client == client) ++total;
    }
    return total;
}

WallpaperManager::DescriptorAdmission WallpaperManager::admitDescriptorsLocked(const std::string& client,
                                                                               uint32_t more) {
    if (descriptorsInFlightLocked(client) + more <= kMaxDescriptorsPerClient) {
        m_descriptorRefusals.erase(client);
        return {};
    }
    return DescriptorAdmission{false, m_descriptorRefusals.insert(client).second};
}

// The one place that decides what an image coming free is worth: a render if one is owed,
// otherwise a repeat of the announcement, so a consumer refused for want of a free image hears
// that the ring has moved. Caller must hold m_stateMutex.
void WallpaperManager::reportFreedImageLocked(int monitorId, const MonitorState& state, std::vector<int>& toRender,
                                              std::vector<FrameAvailable>* announce) const {
    // Independent: a redraw at a new size is owed while the frame it replaces is still served, and
    // that frame is what a refused consumer can take now.
    if (state.requestSeq != state.servicedSeq) toRender.push_back(monitorId);
    if (announce != nullptr && frameStillReadableLocked(state)) {
        announce->push_back(FrameAvailable{monitorId, state.generation});
    }
}

std::vector<int> WallpaperManager::releaseBuffer(const std::string& client, int monitorId, uint64_t bufferId,
                                                 uint64_t handover, std::vector<FrameAvailable>* announce) {
    requireValidMonitorId(monitorId);

    std::vector<int> toRender;
    bool owed = false;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        // Refused rather than read as "everything": a number past the latest would end claims on
        // hand-overs not yet made, which is the release this numbering exists to make impossible.
        if (handover == 0 || handover > m_lastHandover) {
            throw InvalidRequest("hand-over " + std::to_string(handover) + " has not been made");
        }
        auto it = m_monitors.find(monitorId);
        if (it == m_monitors.end()) return {};

        const std::size_t before = it->second.holds.size();
        if (!releaseHandoversLocked(it->second, client, bufferId, handover)) return {};
        owed = clockOwed(before, it->second.holds.size());
        reportFreedImageLocked(monitorId, it->second, toRender, announce);
    }
    if (owed) wakeClock();
    return toRender;
}

std::vector<int> WallpaperManager::forgetHeldBuffers(const std::string& client, std::vector<FrameAvailable>* announce) {
    std::vector<int> toRender;
    bool owed = false;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        m_descriptorRefusals.erase(client);
        for (auto& [monitorId, state] : m_monitors) {
            // Whether or not it held anything: a consumer that left is neither refused nor reading, and
            // its name would otherwise hold a slot the next consumer needs to be named by.
            const auto departed = [&client](const ConsumerReport& report) { return report.client == client; };
            std::erase_if(state.refusalsReported, departed);
            std::erase_if(state.served, departed);
            const size_t before = state.holds.size();
            std::erase_if(state.holds, [&client](const BufferHold& hold) { return hold.client == client; });
            if (state.holds.size() == before) continue;
            owed = owed || clockOwed(before, state.holds.size());
            reportFreedImageLocked(monitorId, state, toRender, announce);
        }
    }
    if (owed) wakeClock();
    return toRender;
}

std::vector<int> WallpaperManager::withdrawHandover(int monitorId, const std::string& client,
                                                    const FrameHandle& handle, std::vector<FrameAvailable>* announce) {
    if (!handle.handover) return {};

    ClockWakeAtExit wake{*this};
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    auto it = m_monitors.find(monitorId);
    if (it == m_monitors.end()) return {};
    const std::size_t before = it->second.holds.size();
    if (!undoHandoverLocked(it->second, client, handle.frame.bufferId, *handle.handover)) return {};
    wake.owed = clockOwed(before, it->second.holds.size());

    std::vector<int> toRender;
    reportFreedImageLocked(monitorId, it->second, toRender, announce);
    return toRender;
}

int WallpaperManager::acquireTimelineFd(const std::string& client) {
    if (client.empty()) {
        throw TimelineUnavailable("a caller with no bus name has nothing its timeline could be kept under");
    }

    std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
    ensureGpu();
    // First, so the departed do not count against the limit below.
    reapDepartedTimelinesLocked();

    try {
        // Already counted, as the one descriptor a live timeline is. Valid after the lock is let go:
        // an entry is added or removed only under m_gpuMutex, held here.
        ConsumerTimeline* existing = nullptr;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            existing = liveTimelineEntryLocked(client);
            if (existing != nullptr && existing->copiesSent >= kMaxTimelineCopiesPerClient) {
                throw TimelineCopyLimitReached(
                    "caller " + sanitizeForLog(client) + " has been sent " +
                    std::to_string(kMaxTimelineCopiesPerClient) +
                    " copies of its acquire timeline, as many as one connection is sent; each is the same "
                    "timeline, so keep one and duplicate it rather than asking again. A new connection may ask "
                    "for a timeline of its own");
            }
        }
        if (existing != nullptr) return existing->timeline->exportFd();

        if (!AcquireTimeline::supported(*m_device)) {
            throw TimelineUnavailable("this GPU cannot export a timeline semaphore");
        }
        // Checked here and charged by the entry pushed below, under two acquisitions: every export
        // holds m_gpuMutex, so nothing can add to this client's count between them, and a release
        // only lowers it.
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            const DescriptorAdmission admission = admitDescriptorsLocked(client, 1);
            if (!admission.admitted) {
                throw DescriptorLimitReached("too many descriptors not given back", admission.firstRefusal);
            }
            if (m_acquireTimelines.size() >= kMaxAcquireTimelines) {
                throw TimelineLimitReached("this daemon already keeps an acquire timeline for " +
                                           std::to_string(kMaxAcquireTimelines) + " consumers; ask again later");
            }
        }

        auto timeline = std::make_unique<AcquireTimeline>(*m_device);
        const int fd = timeline->exportFd();
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            try {
                m_acquireTimelines.push_back(ConsumerTimeline{client, std::move(timeline), false, 0});
            } catch (...) {
                ::close(fd);
                throw;
            }
        }
        // Once per consumer, not per request. Whether its pictures then use it is per request, and the
        // per-picture line says which form each one took.
        std::printf("wallpaperx-daemon: handed %s an acquire timeline\n", sanitizeForLog(client).c_str());
        std::fflush(stdout);
        return fd;
    } catch (const GpuFailure& e) {
        recordHealth(&DaemonHealth::gpu, HealthStatus::Fail, e.what());
        throw;
    }
}

void WallpaperManager::timelineCopyDelivered(const std::string& client) noexcept {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (ConsumerTimeline* entry = liveTimelineEntryLocked(client)) ++entry->copiesSent;
}

void WallpaperManager::forgetAcquireTimeline(const std::string& client) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    for (ConsumerTimeline& entry : m_acquireTimelines) {
        if (entry.client == client) entry.departed = true;
    }
}

void WallpaperManager::reapDepartedTimelinesLocked() {
    std::vector<ConsumerTimeline> departed;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (std::none_of(m_acquireTimelines.begin(), m_acquireTimelines.end(),
                         [](const ConsumerTimeline& entry) { return entry.departed; })) {
            return;
        }
        const auto live = std::stable_partition(m_acquireTimelines.begin(), m_acquireTimelines.end(),
                                                [](const ConsumerTimeline& entry) { return !entry.departed; });
        std::move(live, m_acquireTimelines.end(), std::back_inserter(departed));
        m_acquireTimelines.erase(live, m_acquireTimelines.end());
    }
}

bool WallpaperManager::QueuedRequests::refusing(std::chrono::steady_clock::time_point now) const {
    return lastRefusal && now - *lastRefusal < kRequestRefusalQuiet;
}

WallpaperManager::Admission WallpaperManager::admitRequest(const std::string& client) {
    if (client.empty()) return Admission::Admitted;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    QueuedRequests& queued = m_queuedRequests[client];
    if (queued.count >= kMaxQueuedRequestsPerClient) {
        const bool first = !queued.refusing(now);
        queued.lastRefusal = now;
        return first ? Admission::FirstRefusal : Admission::Refused;
    }
    ++queued.count;
    return Admission::Admitted;
}

bool WallpaperManager::noteRequestDone(const std::string& client) {
    if (client.empty()) return false;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const auto it = m_queuedRequests.find(client);
    if (it == m_queuedRequests.end() || --it->second.count > 0) return false;
    const bool departed = it->second.departed;
    // Kept through a run of refusals: a flood drains its share between batches, and forgetting
    // the run there would log every batch. noteDeparted() removes it at the latest.
    if (departed || !it->second.refusing(now)) m_queuedRequests.erase(it);
    return departed;
}

void WallpaperManager::noteDeparted(const std::string& client) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const auto it = m_queuedRequests.find(client);
    if (it == m_queuedRequests.end()) return;
    if (it->second.count == 0) {
        m_queuedRequests.erase(it);
    } else {
        it->second.departed = true;
    }
}

AcquireTimeline* WallpaperManager::liveAcquireTimeline(const std::string& client) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    ConsumerTimeline* entry = liveTimelineEntryLocked(client);
    return entry == nullptr ? nullptr : entry->timeline.get();
}

WallpaperManager::ConsumerTimeline* WallpaperManager::liveTimelineEntryLocked(const std::string& client) {
    const auto it = std::find_if(m_acquireTimelines.begin(), m_acquireTimelines.end(),
                                 [&client](const ConsumerTimeline& entry) {
                                     return !entry.departed && entry.client == client;
                                 });
    return it == m_acquireTimelines.end() ? nullptr : &*it;
}

std::vector<uint64_t> WallpaperManager::intersectImportModifiersLocked() const {
    std::vector<uint64_t> shared;
    bool first = true;
    for (const auto& [client, reported] : m_importModifiersByClient) {
        if (first) {
            shared = reported;
            first = false;
            continue;
        }
        std::vector<uint64_t> both;
        for (uint64_t candidate : shared) {
            if (std::find(reported.begin(), reported.end(), candidate) != reported.end()) {
                both.push_back(candidate);
            }
        }
        shared = std::move(both);
        if (shared.empty()) break;
    }
    return shared;
}

bool WallpaperManager::frameStillReadableLocked(const MonitorState& state) const {
    if (!state.hasFrame) return false;
    // Empty is "nobody is reporting", which constrains nothing; kDrmModifierInvalid is an
    // opaque-fd frame, which carries no layout for a report to exclude.
    if (m_importModifiers.empty() || state.frameModifier == kDrmModifierInvalid) return true;
    return std::find(m_importModifiers.begin(), m_importModifiers.end(), state.frameModifier) !=
           m_importModifiers.end();
}

ImportModifierUpdate WallpaperManager::adoptImportModifiersLocked(std::vector<uint64_t> modifiers) {
    if (m_importModifiers == modifiers) {
        return {};  // idempotent: several plugin instances share one process and one answer
    }
    m_importModifiers = std::move(modifiers);
    m_importModifiersPending = true;

    // A statement about the set in force, so it is re-derived whenever that set changes rather
    // than accumulated: an entry the new set makes readable again would otherwise still cost the
    // device-idle wait, the rebuild and a visible flicker to arrive back at a frame that was
    // already fine.
    std::erase_if(m_importModifiersInvalidated, [this](int id) {
        auto it = m_monitors.find(id);
        return it != m_monitors.end() && frameStillReadableLocked(it->second);
    });

    // Not every monitor: only those the new set actually costs something. A frame whose layout
    // the set still allows stays readable, so rebuilding it would burn a render and a GPU stall
    // to arrive back where it started -- and a consumer withdrawing one layout it never used
    // would blank every monitor. A monitor with no frame is re-posted regardless: its last
    // attempt produced nothing, and a different set may be exactly what it was missing.
    //
    // Bumping requestSeq is what makes renderPending() act -- it refuses to re-render a request
    // it has already serviced.
    std::vector<int> toRender;
    for (auto& [id, state] : m_monitors) {
        if (frameStillReadableLocked(state)) continue;

        // Condemned whatever its type. A monitor that cannot be drawn right now still owns an
        // image built under the old set, and ensureTargets() reuses an image whose size matches
        // -- so skipping it here leaves a layout the consumer refused to be exported the moment
        // the monitor becomes renderable again, permanently.
        if (std::find(m_importModifiersInvalidated.begin(), m_importModifiersInvalidated.end(), id) ==
            m_importModifiersInvalidated.end()) {
            m_importModifiersInvalidated.push_back(id);
        }

        // Only a renderable one is asked to draw: posting the rest buys a pass that cannot
        // produce a frame.
        if (!isRenderableType(state.type)) continue;
        ++state.requestSeq;
        toRender.push_back(id);
    }
    return ImportModifierUpdate{true, std::move(toRender)};
}

ImportModifierUpdate WallpaperManager::forgetImportModifiers(const std::string& client) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (m_importModifiersByClient.erase(client) == 0) return {};

    // Through the same path as an accepted report, not a hand-rolled copy of it. Widening cannot
    // invalidate an image, but it does un-block a monitor left with no frame at all by the
    // departed consumer's set -- and that monitor recovers only if something re-renders it.
    return adoptImportModifiersLocked(intersectImportModifiersLocked());
}

ImportModifierUpdate WallpaperManager::setImportModifiers(const std::string& client, uint32_t drmFormat,
                                                          const std::vector<uint64_t>& modifiers) {
    // Only the format this daemon exports is meaningful. A report about another one is a
    // client mistake, and silently keeping it would leave the exporter narrowed by a set that
    // describes a different pixel layout.
    const uint32_t exported = drmFourccForVkFormat(OffscreenTargetManager::kFormat);
    if (drmFormat != exported) {
        throw InvalidRequest("import modifiers were reported for DRM format " + std::to_string(drmFormat) +
                             ", but this daemon exports " + std::to_string(exported));
    }
    // Bounded for the same reason every other client-supplied length is: this is copied into
    // daemon state and walked per image creation. A driver publishing more than this is not a
    // case worth carrying.
    if (modifiers.size() > kMaxImportModifiers) {
        throw InvalidRequest("too many import modifiers reported (" + std::to_string(modifiers.size()) +
                             ", limit " + std::to_string(kMaxImportModifiers) + ")");
    }
    if (modifiers.empty()) {
        // An empty set means "I can import nothing", which no consumer means. Refused rather
        // than stored, because storing it reads identically to "nobody has reported yet" and
        // would silently restore the unnegotiated behaviour.
        throw InvalidRequest("the reported import modifier set is empty");
    }

    // Sorted and deduplicated so that what is stored is the set, not one spelling of it. The
    // "has it changed?" test below compares vectors, and an order-sensitive answer let a client
    // re-report the same layouts in a different order to bump every frameless monitor's request
    // sequence -- which supersedes the render in flight, so no monitor ever committed a frame.
    // The length cap above stays on the raw list, so a huge all-duplicates report is still
    // refused rather than collapsed into a short one.
    std::vector<uint64_t> canonical = modifiers;
    std::sort(canonical.begin(), canonical.end());
    canonical.erase(std::unique(canonical.begin(), canonical.end()), canonical.end());

    std::lock_guard<std::mutex> stateLock(m_stateMutex);

    auto previous = m_importModifiersByClient.find(client);
    const bool hadPrevious = previous != m_importModifiersByClient.end();
    std::vector<uint64_t> restore;
    if (hadPrevious) restore = previous->second;

    m_importModifiersByClient[client] = std::move(canonical);
    std::vector<uint64_t> shared = intersectImportModifiersLocked();
    if (shared.empty()) {
        // Counted before the rollback, which puts the caller back and would make it count itself
        // among the others.
        const size_t others = m_importModifiersByClient.size() - 1;
        // Refused rather than stored: an empty intersection means no image can be created that
        // every reporting consumer could read, so accepting it would fail every later render
        // with the cause an unrelated call away. Undone so the caller's own report is what
        // failed, not the others'.
        if (hadPrevious) {
            m_importModifiersByClient[client] = std::move(restore);
        } else {
            m_importModifiersByClient.erase(client);
        }
        throw InvalidRequest("the reported import modifier set shares no layout with the " +
                             std::to_string(others) + " already reported by other frame consumers");
    }

    return adoptImportModifiersLocked(std::move(shared));
}

// Runs on the render thread with m_gpuMutex held, before any target is created.
void WallpaperManager::applyImportModifiersLocked() {
    std::vector<uint64_t> modifiers;
    std::vector<int> monitorIds;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (!m_importModifiersPending) return;
        modifiers = m_importModifiers;
        m_importModifiersPending = false;
        monitorIds = std::move(m_importModifiersInvalidated);
        m_importModifiersInvalidated.clear();
        for (int id : monitorIds) {
            auto it = m_monitors.find(id);
            if (it != m_monitors.end()) it->second.hasFrame = false;
        }
    }
    m_device->memory().setConsumerModifiers(std::move(modifiers));

    // Existing images keep the modifier they were created with, so a new set only affects
    // images made after it. Dropping them is what makes it take effect; ensureTargets()
    // rebuilds each on its next render. Only the monitors the set condemned -- the rest hold
    // a layout it still allows.
    for (int id : monitorIds) releaseTarget(id);
}

uint64_t WallpaperManager::requestWallpaper(const std::string& type, const std::string& path, int monitorId,
                                            const WallpaperProperties& properties) {
    if (!isKnownType(type)) {
        // Sanitized because this message is echoed to the log and returned over the bus,
        // and `type` is whatever the client sent -- a 200 000-character type string was
        // reproduced in full through both channels.
        // No quotes of our own around the sanitized text -- sanitizeForLog supplies them,
        // and a second pair would be a frame the client's payload could imitate.
        throw InvalidRequest("unknown wallpaper type " + sanitizeForLog(type) +
                             " (expected static, video, scene or shader)");
    }
    requireValidMonitorId(monitorId);
    if (const std::string why = propertiesError(properties); !why.empty()) throw InvalidRequest(why);
    if (const std::string why = positionError(properties, type); !why.empty()) throw InvalidRequest(why);

    // An early-out, not a guarantee: rendering is asynchronous, so without this the commonest
    // user error returns success and then silence. Both halves matter -- the type check alone
    // would send a mode-000 file down the render path.
    //
    // Known and accepted: this runs on the DBus event-loop thread, so a stalled mount blocks
    // every method. The filesystem check goes first and asks only the mount table, so a path on a
    // network or FUSE mount is refused without being looked up; what still reaches a stalled mount
    // is a path the table cannot place, such as an automount not yet mounted.
    //
    // The daemon running short gives no verdict here: the request is accepted, and the render's
    // own open checks again, where a shortage is retried.
    constexpr const char* kComponent = "WallpaperManager";
    std::optional<std::string> refusal;
    try {
        // A scene's path is its item's folder, and what must be there is the item's project.json.
        const bool item = drawableType(type) == Drawable::Scene;
        const WallpaperOpen opened = openWallpaper(item ? sceneProjectFile(path) : path, kComponent);
        if (const auto* file = std::get_if<WallpaperOpen::Opened>(&opened.result)) {
            ::close(file->fd);
        } else if (const auto* refused = std::get_if<WallpaperOpen::Refused>(&opened.result)) {
            refusal = refused->reason;
        } else {
            refusal = item ? "the wallpaper is not a folder holding a readable project.json"
                           : "the wallpaper is not a readable file";
        }
    } catch (const ResourceExhausted&) {
    }
    if (refusal) throw InvalidRequest(describeRejection(kComponent, *refusal, sanitizeForLog(path)));

    uint64_t wallpaperSeq = 0;
    uint64_t acceptedAt = 0;
    const bool video = drawableType(type) == Drawable::Clip;
    const std::optional<FileIdentity> now = video ? fileIdentityOf(path) : std::nullopt;
    std::optional<FileScan> known;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        // Before the swap below, while every monitor's answer still belongs to the path it names.
        if (video) known = knownScanLocked(path, now);

        // All or nothing, so an error reply means nothing changed: the wallpaper is swapped in to
        // build its save, and swapped back if queueing that throws.
        std::string nextType = type;
        std::string nextPath = path;
        WallpaperProperties nextProperties = properties;
        const bool existed = m_monitors.count(monitorId) != 0;
        MonitorState& state = m_monitors[monitorId];
        const auto swapWallpaper = [&] {
            state.type.swap(nextType);
            state.path.swap(nextPath);
            state.properties.swap(nextProperties);
        };
        swapWallpaper();
        try {
            // Before the kept row below is cleared, which changes nothing here: a live monitor's
            // wallpaper already wins over a kept row for the same id.
            queuePersist(configToWriteLocked());
        } catch (...) {
            swapWallpaper();
            if (!existed) m_monitors.erase(monitorId);
            throw;
        }

        ++state.requestSeq;
        acceptedAt = state.generation;
        // Bumped even when type and path are what this monitor already held: the same path can
        // name different bytes, and a decode session opened on the old ones must not be reused.
        ++state.wallpaperSeq;
        if (const std::string* output = outputNameLocked(monitorId)) dropPointerTrail(*output);
        state.restartOwed = MonitorState::RestartOwed{state.wallpaperSeq, std::chrono::steady_clock::now()};
        state.lastError.clear();
        state.quarantined = false;
        wallpaperSeq = state.wallpaperSeq;
        state.processorUse = ProcessorUse{wallpaperSeq, ProcessorUse::Scanning{known}};

        // Cleared before the render, not after a failure. Whatever happens next, the frame
        // this monitor currently holds no longer matches the request just recorded, and
        // handing out a frame of the previous wallpaper under the new path is a worse
        // failure than reporting no frame at all. The generation counter is left alone --
        // it counts renders, and no render has happened yet.
        state.hasFrame = false;

        // A row kept for a newer build loses its monitor to this request, and the save above
        // drops it. Erased and reported once, here: the same collision is counted when the
        // config is restored, and a client claiming the id later cost the user the same
        // picture with nothing anywhere saying so.
        const auto kept = std::find_if(
            m_kept.carried().begin(), m_kept.carried().end(),
            [monitorId](const PersistedWallpaper& row) { return row.monitorId == monitorId; });
        if (kept != m_kept.carried().end() && KeptRows::dropWallpaper(*kept)) m_kept.countReplacedKept();
    }

    // Any request, whatever it names: it is a new statement about this monitor.
    m_playing.clear(monitorId);

    if (video) {
        checkVideo(monitorId, wallpaperSeq, path, std::move(known));
    } else {
        m_processorCheck.forget(monitorId);
    }

    // Outside the lock, and before the render: what the user asked for is worth keeping
    // whether or not it turns out to draw. The no-answer wait, which cannot throw: the change is
    // committed, and an error reply now would leave it saved and never drawn.
    awaitPersisted();
    return acceptedAt;
}

void WallpaperManager::forgetSceneData(const std::string& folder, const std::string& outputName, std::vector<int>& redraw) {
    requireValidOutputName(outputName);
    redraw.reserve(redraw.size() + kMaxMonitors);
    m_storage.forget(folder, outputName);
    {
        // Asked here and not by the clock, whose rounds would try a scene that keeps failing without end.
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (auto& [monitorId, state] : m_monitors) {
            if (drawableType(state.type) != Drawable::Scene || state.path != folder || state.quarantined) continue;
            // One that stands still owes a pass nobody posted.
            if (state.lastError.empty() && state.requestSeq == state.servicedSeq) continue;
            ++state.requestSeq;
            redraw.push_back(monitorId);
        }
    }
    wakeClock();
}

bool WallpaperManager::setWallpaperProperties(int monitorId, const WallpaperProperties& properties,
                                              WallpaperProperties* replaced) {
    requireValidMonitorId(monitorId);
    if (const std::string why = propertiesError(properties); !why.empty()) throw InvalidRequest(why);

    // Outside the lock, as requestWallpaper() asks the filesystem: what a failed still's path names now.
    std::string failedStill;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(monitorId);
        if (it != m_monitors.end() && drawableType(it->second.type) == Drawable::Still &&
            !it->second.lastError.empty()) {
            failedStill = it->second.path;
        }
    }
    const std::optional<FileIdentity> stillFile = failedStill.empty() ? std::nullopt : fileIdentityOf(failedStill);

    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const auto it = m_monitors.find(monitorId);
    if (it == m_monitors.end() || it->second.type.empty()) {
        throw InvalidRequest("monitor " + std::to_string(monitorId) +
                             " holds no wallpaper; properties are set with SetWallpaperWithProperties");
    }
    MonitorState& state = it->second;
    if (const std::string why = positionError(properties, state.type); !why.empty()) throw InvalidRequest(why);
    // The rule re-asserting a screen's size follows: unchanged writes only while the file is not
    // known to hold it. Which is why a save that cannot be queued undoes the change: kept, it
    // would make the retry look unchanged and on disk.
    // The same file chosen again may be another one by now. The pass looks, not this thread, which every client waits for.
    const bool chosenAgain = drawableType(state.type) == Drawable::Scene && state.sceneBuilt.forSeq == state.wallpaperSeq &&
                             !state.sceneBuilt.chosen.empty() && state.properties == properties;
    const bool saved = state.properties == properties && m_writer.outcome().onDisk();
    if (saved && !chosenAgain) {
        if (replaced != nullptr) *replaced = properties;
        return false;
    }
    const bool relaid = placement(state.properties) != placement(properties);
    // A scene's own settings: its renderer is given the new values by a pass, which draws them.
    const bool resettled =
        drawableType(state.type) == Drawable::Scene && (chosenAgain || sceneSettingsDiffer(state.properties, properties));
    WallpaperProperties next = properties;
    state.properties.swap(next);
    try {
        if (!saved) queuePersist(configToWriteLocked());
    } catch (...) {
        state.properties.swap(next);
        throw;
    }
    if (replaced != nullptr) *replaced = std::move(next);
    endPlayIfPausedLocked(monitorId);

    // A playing video lays out each picture as it draws it, so its next one shows the change.
    // Anything else is drawn again, or the frame laid out the old way would stay.
    // A monitor whose last render failed has no frame to lay out again; the paths that retry it
    // draw with these properties. A still that failed for its file is the exception once its path
    // names other bytes than the failed pass found: an unchanged broken file is not decoded on every
    // change, and one edited since, or read half-written, is shown. Never after the daemon's or the
    // device's own failure, which no file change answers.
    if ((!relaid && !resettled) || !isRenderableType(state.type) || state.quarantined) return false;
    // A scene's pass still owed may have read the values before, whatever the last one came to.
    if (!state.lastError.empty() && !(resettled && state.requestSeq != state.servicedSeq) &&
        (failedStill.empty() || state.path != failedStill || drawableType(state.type) != Drawable::Still ||
         state.lastErrorFault != Fault::File || stillFile == state.failedStillFile)) {
        return false;
    }
    if (drawableType(state.type) == Drawable::Clip && motionLocked(monitorId, state.wallpaperSeq) == Motion::Playing) {
        return false;
    }
    // Not a layout change alone: a pass already under way holds the old values, and must not be
    // taken as having drawn these.
    if (resettled) {
        ++state.requestSeq;
        if (chosenAgain) state.filesAgainSeq = state.requestSeq;
        return true;
    }
    if (state.relaid.to != state.requestSeq) state.relaid.from = state.requestSeq;
    state.relaid.to = ++state.requestSeq;
    return true;
}

bool WallpaperManager::setMonitorOutput(int monitorId, const std::string& outputName, std::vector<int>& redraw) {
    requireValidMonitorId(monitorId);
    requireValidOutputName(outputName);

    BindResult bound = BindResult::Unchanged;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        // At most two monitors change size: this one, and the one the name leaves.
        const auto previous = m_outputs.find(outputName);
        const int leaving = previous != m_outputs.end() ? previous->second : monitorId;
        const OutputSize sizeHere = targetSizeLocked(monitorId);
        const OutputSize sizeLeaving = targetSizeLocked(leaving);
        redraw.reserve(redraw.size() + 2);

        // Idempotent is advertised, so a client may re-assert every name on each screen
        // change; awaitPersisted() parks this thread -- the bus event loop -- on the write. Skipped
        // only when the file is known to hold what the map holds: any other answer, including a
        // write still outstanding, means re-asserting is the only retry a client can reach.
        //
        // Which is why a bind whose save cannot be queued is undone: kept, it would make that
        // retry look unchanged and on disk. Both maps are bounded by the monitor limit.
        std::map<std::string, int> outputsBefore = m_outputs;
        auto drawnBefore = m_outputsDrawn;
        auto fullscreenBefore = m_outputsFullscreen;
        auto unansweredBefore = m_stop.unanswered;
        std::map<std::string, FocusReport> focusBefore = m_outputFocus;
        try {
            changeStandstillLocked([&] { bound = bindOutputLocked(monitorId, outputName); });
            if (bound == BindResult::Unchanged && m_writer.outcome().onDisk()) return false;
            // Before the kept name below is cleared, which changes nothing here: a name bound
            // live already wins over a kept row carrying it.
            queuePersist(configToWriteLocked());
        } catch (...) {
            m_outputs.swap(outputsBefore);
            m_outputsDrawn.swap(drawnBefore);
            m_outputsFullscreen.swap(fullscreenBefore);
            m_stop.unanswered.swap(unansweredBefore);
            m_outputFocus.swap(focusBefore);
            throw;
        }

        redrawIfResizedLocked(monitorId, sizeHere, redraw);
        if (leaving != monitorId) redrawIfResizedLocked(leaving, sizeLeaving, redraw);

        // A name carried for a build with more monitors is taken over by this one, and the save
        // above drops it. Erased and reported here for the reason its wallpaper sibling in
        // requestWallpaper() is: rowsToWrite() is const, runs on every save, and cannot say what
        // it dropped. Unchanged means the name was already this monitor's, so nothing new is
        // superseded.
        if (bound != BindResult::Unchanged) {
            const auto kept = std::find_if(
                m_kept.carried().begin(), m_kept.carried().end(),
                [&outputName](const PersistedWallpaper& row) { return row.output == outputName; });
            if (kept != m_kept.carried().end() && !kept->output.empty()) {
                kept->output.clear();
                kept->outputSizeJson.clear();
                m_kept.countTakenOverName();
            }
        }
    }

    // Outside the lock. Persisted because only the app can name a screen again, and it may not
    // run for weeks. Reported on this call's own write rather than on persistence health, which
    // is an aggregate carrying other monitors' failures: the contract is that an accepted reply
    // means this mapping reached the file.
    requirePersisted("the screen name did not reach the config file");
    return bound != BindResult::Unchanged;
}

void WallpaperManager::setOutputSize(const std::string& outputName, uint32_t width, uint32_t height,
                                     std::vector<int>& redraw) {
    requireValidOutputName(outputName);
    const OutputSize size{width, height};
    if (const std::string why = outputSizeError(size); !why.empty()) throw InvalidRequest(why);

    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const auto bound = m_outputs.find(outputName);
    if (bound == m_outputs.end()) {
        throw UnknownOutput("no monitor answers to output " + sanitizeForLog(outputName) +
                            "; it must be named with SetMonitorOutput first");
    }
    // The same rule as re-asserting a name, and undone on a save that cannot be queued for the
    // same reason.
    const auto known = m_outputSizes.find(outputName);
    if (known != m_outputSizes.end() && known->second == size && m_writer.outcome().onDisk()) return;
    const std::optional<OutputSize> sizeBefore =
        known != m_outputSizes.end() ? std::optional<OutputSize>(known->second) : std::nullopt;

    redraw.reserve(redraw.size() + 1);
    const OutputSize before = targetSizeLocked(bound->second);
    const auto stored = m_outputSizes.insert_or_assign(outputName, size).first;
    try {
        queuePersist(configToWriteLocked());
    } catch (...) {
        if (sizeBefore) {
            stored->second = *sizeBefore;
        } else {
            m_outputSizes.erase(stored);
        }
        throw;
    }
    // After the save: it prunes only names no monitor answers to, which the file never holds.
    pruneOutputReportsLocked();
    redrawIfResizedLocked(bound->second, before, redraw);
}

bool WallpaperManager::setOutputVisible(const std::string& outputName, bool visible, const std::string& reporter) {
    requireValidOutputName(outputName);

    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const auto bound = m_outputs.find(outputName);
    if (bound == m_outputs.end()) {
        throw UnknownOutput("no monitor answers to output " + sanitizeForLog(outputName) +
                            "; it must be named with SetMonitorOutput first");
    }
    // Not persisted: what a screen was doing when the daemon last ran says nothing about what it
    // is doing now.
    const ScreenAnswer before = screenAnswerLocked(outputName);
    changeStandstillLocked([&] { m_outputsDrawn[outputName].insert_or_assign(reporter, visible); });
    pruneOutputReportsLocked();
    const ScreenAnswer after = screenAnswerLocked(outputName);
    // Every hidden answer, a repeat too, as a hide report always has.
    if (!after.drawn) noteDrawnChangeLocked(bound->second, false);
    return after != before;
}

bool WallpaperManager::setOutputPointer(const std::string& outputName, const we::Pointer& pointer) {
    requireValidOutputName(outputName);
    if (pointer && !(pointer->x >= 0 && pointer->x <= 1 && pointer->y >= 0 && pointer->y <= 1)) {
        throw InvalidRequest("a pointer position is a fraction of the screen, 0 to 1 each way");
    }
    std::lock_guard<std::mutex> pointerLock(m_pointerMutex);
    auto held = m_pointers.find(outputName);
    if (held == m_pointers.end()) {
        // The round lets go of names no monitor answers to; until then, a client making names up is held to this.
        if (m_pointers.size() >= static_cast<std::size_t>(2 * kMaxMonitors)) return false;
        held = m_pointers.emplace(outputName, PointerReports{}).first;
    }
    held->second.trail.add(pointer);
    held->second.last = pointer;
    return held->second.wanted;
}

void WallpaperManager::dropPointerTrail(const std::string& outputName) {
    std::lock_guard<std::mutex> pointerLock(m_pointerMutex);
    if (const auto held = m_pointers.find(outputName); held != m_pointers.end()) held->second.trail.clear();
}

WallpaperManager::ScreenAnswer WallpaperManager::screenAnswerLocked(const std::string& outputName) const {
    return ScreenAnswer{outputDrawnLocked(outputName), outputFullscreenLocked(outputName, Fullscreen::Reported),
                        outputFullscreenLocked(outputName, Fullscreen::Covering)};
}

bool WallpaperManager::outputDrawnLocked(const std::string& outputName) const {
    const auto reports = m_outputsDrawn.find(outputName);
    return reports == m_outputsDrawn.end() || reports->second.empty() ||
           std::any_of(reports->second.begin(), reports->second.end(), [](const auto& report) { return report.second; });
}

void WallpaperManager::noteDrawnChangeLocked(int monitorId, bool drawn) {
    const auto it = m_monitors.find(monitorId);
    if (it == m_monitors.end()) return;
    // Here and not only when the clock next looks: a hide and a show landing between two rounds
    // would otherwise go unseen, and the covered time be counted as played.
    if (!drawn) {
        it->second.cleanPlay.lastShown.reset();
        return;
    }
    // See MonitorState::ResumeCredit. A report while a credit is pending or unspent leaves it at its
    // own time -- moving it would let reports in quick succession push it out of reach -- and only
    // takes the current generation, so a picture published meanwhile does not cancel it.
    MonitorState::ResumeCredit& credit = it->second.resumeCredit;
    const SteadyTime now = std::chrono::steady_clock::now();
    const uint64_t generation = it->second.generation;
    if (credit.at && (*credit.at > now || credit.generation == generation)) {
        credit.generation = generation;
        return;
    }
    credit = MonitorState::ResumeCredit{credit.at ? std::max(now, *credit.at + m_config.unwatchedAfter) : now, generation};
}

bool WallpaperManager::forgetOutputVisibility(const std::string& client) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    bool changed = false;
    changeStandstillLocked([&] {
        for (auto& [name, reports] : m_outputsDrawn) {
            const ScreenAnswer before = screenAnswerLocked(name);
            if (reports.erase(client) != 0 && screenAnswerLocked(name) != before) changed = true;
        }
        std::erase_if(m_outputsDrawn, [](const auto& entry) { return entry.second.empty(); });
    });
    return changed;
}

bool WallpaperManager::outputFullscreenLocked(const std::string& outputName, Fullscreen which) const {
    const auto reports = m_outputsFullscreen.find(outputName);
    if (reports == m_outputsFullscreen.end()) return false;
    const auto drawn = m_outputsDrawn.find(outputName);
    const auto behindLockScreen = [&](const std::string& reporter) {
        if (drawn == m_outputsDrawn.end()) return false;
        const auto own = drawn->second.find(reporter);
        if (own == drawn->second.end() || own->second) return false;
        // A lock screen sees no windows, so one that reports a fullscreen window is a second desktop under it.
        // Whether the other is drawn does not matter: a lock screen on a dark display is still over the window.
        return std::any_of(drawn->second.begin(), drawn->second.end(), [&](const auto& other) {
            if (other.first == reporter) return false;
            const auto said = reports->second.find(other.first);
            return said == reports->second.end() || !said->second;
        });
    };
    return std::any_of(reports->second.begin(), reports->second.end(), [&](const auto& report) {
        return report.second && (which == Fullscreen::Reported || !behindLockScreen(report.first));
    });
}

template <class Change>
void WallpaperManager::changeStandstillLocked(Change&& change) {
    const auto standing = [this] {
        std::bitset<kMaxMonitors> monitors;
        for (const auto& [monitorId, state] : m_monitors) {
            if (!screenDrawnLocked(monitorId) || yieldLocked(monitorId) >= Yield::Pause) {
                monitors.set(static_cast<size_t>(monitorId));
            }
        }
        return monitors;
    };
    const std::bitset<kMaxMonitors> before = standing();
    change();
    const std::bitset<kMaxMonitors> after = standing();
    for (size_t id = 0; id < after.size(); ++id) {
        if (after.test(id) != before.test(id)) noteDrawnChangeLocked(static_cast<int>(id), !after.test(id));
    }
}

bool WallpaperManager::startHeardLocked() const {
    if (displayAsleepActionLocked() == DisplayAsleepAction::Stop && m_outputsAsleep.empty()) return false;
    return otherAppFullscreenLocked() != OtherAppAction::Stop ||
           std::all_of(m_outputs.begin(), m_outputs.end(), [this](const auto& output) {
               return !m_monitors.contains(output.second) || m_outputsFullscreen.contains(output.first);
           });
}

template <class Report>
bool WallpaperManager::hearLocked(Report&& report) {
    const bool waited = m_stop.phase == Stop::Phase::Starting && !startHeardLocked();
    changeStandstillLocked(std::forward<Report>(report));
    if (!waited || !startHeardLocked()) return false;
    // Only a no about windows may be followed by a yes: a display is told of once its state is known.
    const std::chrono::steady_clock::duration settle =
        otherAppFullscreenLocked() == OtherAppAction::Stop ? kStartHeardSettle : std::chrono::milliseconds::zero();
    m_stop.differsSince = std::chrono::steady_clock::now() - m_config.stopSettle + settle;
    return true;
}

bool WallpaperManager::setOutputFullscreen(const std::string& outputName, bool fullscreen, const std::string& reporter) {
    requireValidOutputName(outputName);

    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (m_outputs.count(outputName) == 0) {
        throw UnknownOutput("no monitor answers to output " + sanitizeForLog(outputName) +
                            "; it must be named with SetMonitorOutput first");
    }
    const ScreenAnswer before = screenAnswerLocked(outputName);
    const bool allHeard = hearLocked([&] { m_outputsFullscreen[outputName].insert_or_assign(reporter, fullscreen); });
    // A no ends nothing: plasmashell starting says it before it has listed the windows.
    if (fullscreen) m_stop.unanswered.erase(outputName);
    pruneOutputReportsLocked();
    return allHeard || screenAnswerLocked(outputName) != before;
}

bool WallpaperManager::forgetOutputFullscreen(const std::string& client) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    bool changed = false;
    const SteadyTime giveUpAt = std::chrono::steady_clock::now() + m_config.stopUnansweredFor;
    changeStandstillLocked([&] {
        for (auto& [name, reports] : m_outputsFullscreen) {
            const ScreenAnswer before = screenAnswerLocked(name);
            if (reports.erase(client) == 0) continue;
            const ScreenAnswer after = screenAnswerLocked(name);
            if (after != before) changed = true;
            if (m_stop.inForce() && before.covering && !after.reported) m_stop.unanswered.insert_or_assign(name, giveUpAt);
        }
        std::erase_if(m_outputsFullscreen, [](const auto& entry) { return entry.second.empty(); });
    });
    return changed;
}

bool WallpaperManager::setOutputsAsleep(const std::map<std::string, bool>& outputs, const std::string& reporter) {
    if (outputs.size() > static_cast<std::size_t>(kMaxMonitors)) {
        throw InvalidRequest("more than " + std::to_string(kMaxMonitors) + " displays");
    }
    for (const auto& [name, asleep] : outputs) requireValidOutputName(name);

    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const std::map<std::string, bool> before = displaysLocked();
    const bool allHeard = hearLocked([&] {
        m_outputsAsleep.insert_or_assign(reporter, outputs);
        m_leftAsleep.reset();
    });
    return allHeard || displaysLocked() != before;
}

bool WallpaperManager::forgetOutputsAsleep(const std::string& client) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const bool asked = m_askedForPictures.erase(client) != 0;
    const auto said = m_outputsAsleep.find(client);
    if (said == m_outputsAsleep.end()) return asked && m_leftAsleep.has_value();
    const std::map<std::string, bool> before = displaysLocked();
    changeStandstillLocked([&] {
        std::map<std::string, bool> last = std::move(said->second);
        m_outputsAsleep.erase(said);
        const bool asleep = std::ranges::any_of(last, [](const auto& display) { return display.second; });
        if (m_outputsAsleep.empty() && asleep) m_leftAsleep = LeftAsleep{std::move(last), std::nullopt};
    });
    // Kept, it changes nothing yet, but the round is what looks for a wallpaper shown with nobody to say more.
    return m_leftAsleep.has_value() || displaysLocked() != before;
}

std::optional<bool> WallpaperManager::displayAsleepLocked(const std::string& outputName) const {
    if (m_leftAsleep) {
        const auto said = m_leftAsleep->displays.find(outputName);
        return said == m_leftAsleep->displays.end() ? std::nullopt : std::optional(said->second);
    }
    std::optional<bool> answer;
    for (const auto& [reporter, outputs] : m_outputsAsleep) {
        if (const auto said = outputs.find(outputName); said != outputs.end()) answer = answer.value_or(false) || said->second;
    }
    return answer;
}

std::map<std::string, bool> WallpaperManager::displaysLocked() const {
    if (m_leftAsleep) return m_leftAsleep->displays;
    std::map<std::string, bool> displays;
    for (const auto& [reporter, outputs] : m_outputsAsleep) {
        for (const auto& [name, asleep] : outputs) displays[name] = displays[name] || asleep;
    }
    return displays;
}

bool WallpaperManager::everyDisplayAsleepLocked() const {
    bool any = false;
    for (const auto& [name, monitorId] : m_outputs) {
        const auto monitor = m_monitors.find(monitorId);
        if (monitor == m_monitors.end() || monitor->second.type.empty()) continue;
        const std::optional<bool> asleep = displayAsleepLocked(name);
        if (asleep == false) return false;
        any = any || asleep == true;
    }
    return any;
}

namespace {

template <NamedChoice Action>
Action requireAction(const std::string& action) {
    const std::optional<Action> parsed = actionFrom<Action>(action);
    if (!parsed) {
        throw InvalidRequest("unknown action " + sanitizeForLog(action) + " (expected " +
                             actionsText<Action>(&ChoiceNames<Action>::name) + ")");
    }
    return *parsed;
}

}  // namespace

bool WallpaperManager::setOtherAppFullscreen(const std::string& action) {
    return commitOtherAppSetting(m_otherAppFullscreen, toJsonText(requireAction<OtherAppAction>(action)));
}

bool WallpaperManager::setOtherAppAudio(const std::string& action) {
    return commitOtherAppSetting(m_otherAppAudio, toJsonText(requireAction<OtherAudioAction>(action)));
}

bool WallpaperManager::setDisplayAsleep(const std::string& action) {
    return commitOtherAppSetting(m_displayAsleep, toJsonText(requireAction<DisplayAsleepAction>(action)));
}

bool WallpaperManager::setOnBattery(const std::string& action) {
    return commitOtherAppSetting(m_onBatterySetting, toJsonText(requireAction<BatteryAction>(action)));
}

bool WallpaperManager::commitOtherAppSetting(std::string& setting, std::string json) {
    SettingCommit commit = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        changeStandstillLocked([&] { commit = commitSettingLocked(setting, std::move(json)); });
    }
    if (commit == SettingCommit::Skipped) return false;
    awaitPersisted();
    return commit == SettingCommit::Changed;
}

bool WallpaperManager::setMonitorPause(int monitorId, const std::string& mode) {
    requireValidMonitorId(monitorId);
    const std::optional<PauseMode> parsed = pauseModeFromName(mode);
    if (!parsed) {
        throw InvalidRequest("unknown pause mode " + sanitizeForLog(mode) + " (expected " +
                             pauseModesText(&PauseModeNames::name) + ")");
    }
    // Play is no setting at all, so a config that never paused anything is written as before.
    std::optional<std::string> next;
    if (*parsed != PauseMode::Play) next = toJsonText(*parsed);

    SettingCommit commit = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        commit = commitSettingLocked(m_pauseSettings, monitorId, std::move(next));
        if (commit == SettingCommit::Skipped) return false;
        endPlayIfPausedLocked(monitorId);
    }

    // As requestWallpaper() waits: the setting is committed, so a failed write is persistence
    // health's to report, not this call's.
    awaitPersisted();
    return commit == SettingCommit::Changed;
}

bool WallpaperManager::setSound(bool on) {
    SettingCommit commit = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        commit = commitSettingLocked(m_sound, soundJsonText(on));
    }
    if (commit == SettingCommit::Skipped) return false;
    awaitPersisted();
    return commit == SettingCommit::Changed;
}

bool WallpaperManager::setMonitorSound(int monitorId, bool on) {
    requireValidMonitorId(monitorId);
    std::optional<std::string> next;
    if (!on) next = soundJsonText(false);
    SettingCommit commit = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        commit = commitSettingLocked(m_soundSettings, monitorId, std::move(next));
    }
    if (commit == SettingCommit::Skipped) return false;
    awaitPersisted();
    return commit == SettingCommit::Changed;
}

namespace {

void requireFrameRate(int rate) {
    if (!isFrameRate(rate)) {
        throw InvalidRequest("unknown frame rate " + std::to_string(rate) + " (expected " + frameRateChoices() + ", or " +
                             std::to_string(kScreenFrameRate) + " for as fast as the screen refreshes)");
    }
}

}  // namespace

bool WallpaperManager::setFrameRate(int rate) {
    requireFrameRate(rate);
    SettingCommit commit = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        commit = commitSettingLocked(m_frameRate, frameRateJsonText(rate));
    }
    if (commit == SettingCommit::Skipped) return false;
    awaitPersisted();
    return commit == SettingCommit::Changed;
}

bool WallpaperManager::setMonitorFrameRate(int monitorId, int rate) {
    requireValidMonitorId(monitorId);
    std::optional<std::string> next;
    if (rate != 0) {
        requireFrameRate(rate);
        next = frameRateJsonText(rate);
    }
    SettingCommit commit = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        commit = commitSettingLocked(m_frameRateSettings, monitorId, std::move(next));
    }
    if (commit == SettingCommit::Skipped) return false;
    awaitPersisted();
    return commit == SettingCommit::Changed;
}

void WallpaperManager::requestGlowLocked(PostProcessing before, std::vector<int>& redraw) noexcept {
    const PostProcessing now = postProcessingLocked();
    if (now == before) return;
    const bool hdrOnly = now != PostProcessing::Disabled && before != PostProcessing::Disabled;
    requestScenesLocked(redraw, [hdrOnly](const MonitorState::SceneBuilt& built) {
        return hdrOnly ? built.glow != we::GlowKind::Hdr : built.glow == we::GlowKind::None;
    });
}

template <class Same>
void WallpaperManager::requestScenesLocked(std::vector<int>& redraw, Same same) noexcept {
    for (auto& [monitorId, state] : m_monitors) {
        if (drawableType(state.type) != Drawable::Scene || state.quarantined) continue;
        // A pass still owed may have read the value before, whatever the last one came to.
        if (state.requestSeq == state.servicedSeq && !state.lastError.empty()) continue;
        if (state.sceneBuilt.forSeq == state.wallpaperSeq && same(state.sceneBuilt)) continue;
        ++state.requestSeq;
        redraw.push_back(monitorId);
    }
}

template <class Commit>
bool WallpaperManager::commitGlow(Commit commit, std::vector<int>& redraw) {
    redraw.reserve(redraw.size() + kMaxMonitors);
    SettingCommit committed = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const PostProcessing before = postProcessingLocked();
        committed = commit();
        requestGlowLocked(before, redraw);
    }
    if (committed == SettingCommit::Skipped) return false;
    awaitPersisted();
    return committed == SettingCommit::Changed;
}

bool WallpaperManager::setPostProcessing(const std::string& action, std::vector<int>& redraw) {
    const PostProcessing chosen = requireAction<PostProcessing>(action);
    return commitGlow([&] { return commitSettingLocked(m_postProcessing, toJsonText(chosen)); }, redraw);
}

void WallpaperManager::requireTextureResolution(const std::string& action) { requireAction<TextureResolution>(action); }

bool WallpaperManager::setTextureResolution(const std::string& action, std::vector<int>& redraw, OtherWork* other) {
    const TextureResolution chosen = requireAction<TextureResolution>(action);
    redraw.reserve(redraw.size() + kMaxMonitors);
    SettingCommit committed = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
        const PictureReportAtExit report{*this};
        committed = changeTexturesLocked(chosen, other, redraw);
    }
    return committed == SettingCommit::Changed;
}

bool WallpaperManager::setPictureCompression(const std::string& action) {
    const PictureCompression chosen = requireAction<PictureCompression>(action);
    SettingCommit commit = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        commit = commitSettingLocked(m_pictureCompression, toJsonText(chosen));
    }
    if (commit == SettingCommit::Skipped) return false;
    if (m_preparer) m_preparer->setCompress(chosen == PictureCompression::On);
    ++m_copiesMoved;
    awaitPersisted();
    return commit == SettingCommit::Changed;
}

bool WallpaperManager::setMediaIntegration(const std::string& action, std::vector<int>& redraw) {
    const MediaIntegration chosen = requireAction<MediaIntegration>(action);
    redraw.reserve(redraw.size() + kMaxMonitors);
    SettingCommit commit = SettingCommit::Skipped;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const MediaIntegration before = mediaIntegrationLocked();
        commit = commitSettingLocked(m_mediaIntegration, toJsonText(chosen));
        if (chosen != before) {
            requestScenesLocked(redraw, [](const MonitorState::SceneBuilt& built) { return !built.status.followsMedia; });
        }
    }
    if (commit == SettingCommit::Skipped) return false;
    awaitPersisted();
    return commit == SettingCommit::Changed;
}

void WallpaperManager::prepareScenes(std::vector<std::string> folders, bool whole) {
    if (m_preparer) m_preparer->setLibrary(std::move(folders), whole);
}

void WallpaperManager::startPreparing() {
    if (!m_preparer) return;
    // std::bad_alloc comes here as well as the std::system_error of a thread that cannot start.
    try {
        m_preparer->start();
    } catch (const std::exception& e) {
        std::fprintf(stderr,
                     "wallpaperx-daemon: scenes are not got ready in the background, nor their pictures compressed: %s\n",
                     sanitizeForLog(e.what(), 1024).c_str());
    }
}

bool WallpaperManager::setPreset(const std::string& name, std::vector<int>& redraw) {
    const Preset* preset = presetNamed(name);
    if (preset == nullptr) {
        throw InvalidRequest("unknown preset " + sanitizeForLog(name) + " (expected " + presetChoices() + ")");
    }
    std::string rate = frameRateJsonText(preset->frameRate);
    std::string postProcessing = toJsonText(preset->postProcessing);
    return commitGlow(
        [&] {
            return commitLocked(m_frameRate != rate || m_postProcessing != postProcessing, [&]() noexcept {
                m_frameRate.swap(rate);
                m_postProcessing.swap(postProcessing);
            });
        },
        redraw);
}

bool WallpaperManager::setOutputRefreshRate(const std::string& outputName, double rate) {
    requireValidOutputName(outputName);
    if (const std::string why = refreshRateError(rate); !why.empty()) throw InvalidRequest(why);

    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (m_outputs.count(outputName) == 0) {
        throw UnknownOutput("no monitor answers to output " + sanitizeForLog(outputName) +
                            "; it must be named with SetMonitorOutput first");
    }
    const auto known = m_outputRefreshRates.find(outputName);
    if (rate == 0.0) {
        if (known == m_outputRefreshRates.end()) return false;
        m_outputRefreshRates.erase(known);
        return true;
    }
    if (known != m_outputRefreshRates.end() && known->second == rate) return false;
    m_outputRefreshRates.insert_or_assign(outputName, rate);
    pruneOutputReportsLocked();
    return true;
}

// Unchanged writes only while the file is not known to hold it, as setOutputSize() does -- which is
// why a save that cannot be queued is undone.
template <class Exchange>
WallpaperManager::SettingCommit WallpaperManager::commitLocked(bool changed, Exchange exchange) {
    if (!changed && m_writer.outcome().onDisk()) return SettingCommit::Skipped;
    exchange();
    try {
        queuePersist(configToWriteLocked());
    } catch (...) {
        exchange();
        throw;
    }
    return changed ? SettingCommit::Changed : SettingCommit::Rewritten;
}

WallpaperManager::SettingCommit WallpaperManager::commitSettingLocked(std::string& setting, std::string next) {
    const bool changed = setting != next;
    return commitLocked(changed, [&setting, &next]() noexcept { setting.swap(next); });
}

WallpaperManager::SettingCommit WallpaperManager::commitSettingLocked(std::map<int, std::string>& settings,
                                                                      int monitorId,
                                                                      std::optional<std::string> next) {
    const auto current = settings.find(monitorId);
    const bool changed = current == settings.end() ? next.has_value() : next != current->second;
    // The new entry is made before anything changes, so the exchange allocates nothing and cannot throw.
    std::map<int, std::string>::node_type held;
    if (next) {
        std::map<int, std::string> made;
        made.emplace(monitorId, std::move(*next));
        held = made.extract(made.begin());
    }
    return commitLocked(changed, [&settings, monitorId, &held]() noexcept {
        auto out = settings.extract(monitorId);
        if (!held.empty()) settings.insert(std::move(held));
        held = std::move(out);
    });
}

void WallpaperManager::setOutputFocus(const std::string& client, const std::string& outputName, ScreenFocus focus,
                                      bool windowMaximized) {
    requireValidOutputName(outputName);

    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const auto bound = m_outputs.find(outputName);
    if (bound == m_outputs.end()) {
        throw UnknownOutput("no monitor answers to output " + sanitizeForLog(outputName) +
                            "; it must be named with SetMonitorOutput first");
    }
    // Not persisted, for setOutputVisible()'s reason.
    if (focus == ScreenFocus::None && !windowMaximized) {
        const auto held = m_outputFocus.find(outputName);
        if (held == m_outputFocus.end()) return;
        // Made before the erase, so a failed allocation changes nothing.
        std::optional<FocusLeft> left;
        if (held->second.focus != ScreenFocus::None && !held->second.windowMaximized) {
            left = FocusLeft{outputName, std::chrono::steady_clock::now()};
        }
        m_outputFocus.erase(held);
        if (left) m_focusLeft = std::move(left);
        return;
    }
    m_outputFocus.insert_or_assign(outputName, FocusReport{client, focus, windowMaximized});
    if (focus != ScreenFocus::None) m_focusLeft.reset();
    // One screen holds the focus, so this report takes it from any other: that screen's own
    // withdrawal may come later, from another client, or never. After the insert, which is all
    // that can throw.
    if (focus != ScreenFocus::None) {
        for (auto it = m_outputFocus.begin(); it != m_outputFocus.end();) {
            if (it->first != outputName && it->second.focus != ScreenFocus::None && !it->second.windowMaximized) {
                it = m_outputFocus.erase(it);
                continue;
            }
            if (it->first != outputName) it->second.focus = ScreenFocus::None;
            ++it;
        }
    }
    endPlayIfPausedLocked(bound->second);
}

bool WallpaperManager::forgetOutputFocus(const std::string& client) {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    return std::erase_if(m_outputFocus, [&client](const auto& entry) { return entry.second.reporter == client; }) > 0;
}

WallpaperManager::BindResult WallpaperManager::bindOutputLocked(int monitorId,
                                                                const std::string& outputName) {
    // What a name reported about being drawn, and about its windows, goes with the binding: no consumer has
    // said anything about the monitor taking it over, and an unreported screen is taken to be drawn with
    // nothing focused. Left behind, a screen that was dark before its name moved would stop the new
    // monitor's video with nothing able to correct it.
    const auto release = [this](std::map<std::string, int>::iterator binding) {
        m_outputsDrawn.erase(binding->first);
        m_outputsFullscreen.erase(binding->first);
        m_stop.unanswered.erase(binding->first);
        m_outputFocus.erase(binding->first);
        dropPointerTrail(binding->first);
        return m_outputs.erase(binding);
    };
    bool displaced = false;
    const auto existing = m_outputs.find(outputName);
    if (existing != m_outputs.end()) {
        if (existing->second == monitorId) return BindResult::Unchanged;
        // Erased, not left: a name on two monitors is two plugin instances answering to one
        // screen, and whichever came back first would decide who shows the wrong picture.
        release(existing);
        displaced = true;
    }

    // A monitor answers to one name too: without this a screen the app renamed would go on
    // answering to its old name.
    for (auto it = m_outputs.begin(); it != m_outputs.end();) {
        if (it->second != monitorId) {
            ++it;
            continue;
        }
        it = release(it);
        displaced = true;
    }

    m_outputs.emplace(outputName, monitorId);
    return displaced ? BindResult::Displaced : BindResult::Bound;
}

LoadResult WallpaperManager::loadWithDeadline() const {
    // A detached thread and a shared promise, NOT std::async: the future std::async returns
    // blocks in its own destructor until the task finishes, which would wait exactly as long
    // as this exists to avoid. Nothing here ever joins.
    //
    // The store is copied in, so the thread outliving this call cannot reach a destroyed one.
    std::future<LoadResult> pending;
    try {
        auto answer = std::make_shared<std::promise<LoadResult>>();
        pending = answer->get_future();
        std::thread([answer, store = m_store] { answer->set_value(store.load()); }).detach();
    } catch (const std::exception& e) {
        // std::exception, not std::system_error: the promise, the future and the thread's copy
        // of the callable all allocate, so std::bad_alloc reaches here -- and config trouble is
        // reported, never a reason the daemon does not boot.
        LoadResult noThread;
        noThread.error =
            m_store.file().string() + ": could not be read, no thread available: " + e.what();
        return noThread;
    }

    if (pending.wait_for(kLoadDeadline) == std::future_status::ready) return pending.get();

    // Abandoned, not cancelled: the thread stays blocked in the kernel until the process
    // exits. Startup continues without a config rather than becoming unstoppable -- the
    // stuck thread is harmless, a stuck main() is not. Recorded because it is only harmless
    // until static destruction: see configLoadAbandoned().
    g_loadAbandoned.store(true, std::memory_order_release);
    LoadResult timedOut;
    timedOut.error = m_store.file().string() + ": did not respond within " +
                     std::to_string(kLoadDeadline.count()) +
                     "s, starting without it";
    return timedOut;
}


// Neither records health: every reader goes through snapshot(), which asks the writer and
// overwrites persistence with its answer. An abandoned wait marks the worker stalled, so that
// is in the answer too.
void WallpaperManager::queuePersist(PersistedConfig config) {
    m_writer.queue(std::move(config));
}

void WallpaperManager::requirePersisted(const char* unsaved) {
    using State = ConfigWriter::Outcome::State;
    const ConfigWriter::Outcome outcome = m_writer.awaitOutcome();
    if (outcome.onDisk()) return;

    // Sanitized here, once, because this one leaves the process: the store composes its errors
    // around a path, and a path is arbitrary bytes the daemon did not choose.
    std::string why = outcome.why.empty() ? std::string(unsaved) : sanitizeForLog(outcome.why, 1024, LogFraming::Bare);
    if (outcome.state == State::Outstanding || outcome.state == State::Stalled) throw SavePending(why);
    throw std::runtime_error(why);
}

void WallpaperManager::awaitPersisted() noexcept {
    (void)m_writer.awaitQueued();
}

void WallpaperManager::flushConfig(SteadyTime stopBegan) noexcept {
    // Side by side, so that the two waits do not add up. The config has its whole time however late this is called: what the user
    // set last is in it.
    const SteadyTime now = std::chrono::steady_clock::now();
    m_flushUntil = std::max(stopBegan + kStorageFlushLimit, now + kLeastFlushWait);
    m_storage.flush(now);
    awaitPersisted();
    m_storage.flush(*m_flushUntil);
}

void WallpaperManager::applyPersistOutcomeLocked(DaemonHealth& health) const {
    using State = ConfigWriter::Outcome::State;
    // One call, so every part of the report describes the same instant.
    const ConfigWriter::Outcome outcome = m_writer.outcome();

    // Written into the caller's copy rather than recorded: the write finishes on a thread
    // that must never reach this object, so the outcome is folded in when someone asks.
    const auto report = [&health](HealthStatus status, const std::string& detail) {
        health.persistence.status = status;
        health.persistence.detail = sanitizeForLog(detail, 1024, LogFraming::Bare);
    };

    switch (outcome.state) {
        case State::Stalled:
        case State::Failed:
            report(HealthStatus::Fail, keptDetail(outcome.why));
            return;
        case State::Outstanding:
            // Pending, not Fail: the startup repair is queued and never waited on, so Fail here
            // warned that wallpapers may not survive a restart on every repaired start. A copy
            // this run could not take is the exception -- that loss is already real, and it
            // must not be downgraded by a write happening to be in flight when someone asks.
            report(m_preserveFailed ? HealthStatus::Fail : HealthStatus::Pending,
                   keptDetail(outcome.why));
            return;
        case State::NeverAsked:
            // Whatever the constructor recorded still stands, and the status alone: that detail
            // was sanitized when recorded, and sanitizeForLog is not idempotent -- a second pass
            // turns one backslash in a path into two.
            if (m_preserveFailed) health.persistence.status = HealthStatus::Fail;
            return;
        case State::OnDisk:
            break;
    }

    const SaveResult& saved = outcome.saved;
    std::string base = m_writer.file().string();
    if (saved.skippedNonUtf8 > 0) {
        // The promise about names is made only when it is true: the two halves of a row fail
        // independently, so a dropped wallpaper says nothing about the name beside it.
        base += " (" + std::to_string(saved.skippedNonUtf8) +
                " wallpapers dropped: a path or type is not valid UTF-8" +
                (saved.skippedNames == 0 ? "; any screen name on those rows was kept)" : ")");
    }
    if (saved.skippedNames > 0) {
        base += " (" + std::to_string(saved.skippedNames) +
                " screen names dropped: not valid UTF-8; those screens must be named again)";
    }
    // Fail, not Ok: the write succeeded but those monitors will not come back, and a
    // health field that reads ok is the only thing that would say otherwise. A copy this run
    // could not take is the same kind of loss, and outlives the write that took it.
    report(saved.skippedNonUtf8 > 0 || saved.skippedNames > 0 || m_preserveFailed
               ? HealthStatus::Fail
               : HealthStatus::Ok,
           keptDetail(base));
}

void WallpaperManager::startRestoredScans(const std::vector<int>& monitorIds) {
    std::map<std::string, FileScan> saved;
    for (SavedScan& scan : readScanRecord(m_config.stateDir)) {
        saved.insert_or_assign(std::move(scan.path), FileScan{scan.found, scan.file});
    }
    struct Video {
        int monitorId;
        uint64_t wallpaperSeq;
        std::string path;
        std::optional<FileScan> saved;
    };
    std::vector<Video> videos;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const int monitorId : monitorIds) {
            const auto it = m_monitors.find(monitorId);
            if (it == m_monitors.end()) continue;
            MonitorState& state = it->second;
            // Not a video nothing may decode.
            if (drawableType(state.type) != Drawable::Clip || state.quarantined) continue;
            const auto entry = saved.find(state.path);
            Video& video = videos.emplace_back(Video{monitorId, state.wallpaperSeq, state.path,
                                                     entry != saved.end() ? std::optional(entry->second) : std::nullopt});
            state.processorUse = ProcessorUse{state.wallpaperSeq, ProcessorUse::Scanning{video.saved}};
        }
    }
    // Otherwise the first scan to end rewrites the record without the entries no video claimed.
    if (videos.empty()) removeScanRecord(m_config.stateDir);
    for (Video& video : videos) checkVideo(video.monitorId, video.wallpaperSeq, video.path, std::move(video.saved));
}

std::vector<int> WallpaperManager::restoreSaved() {
    std::vector<int> monitorIds;
    std::vector<PersistedWallpaper> pending;
    pending.swap(m_restore);

    // A name lost at load is invisible otherwise: it is in no monitor's status, and the
    // entry it came from may restore perfectly well without it.
    int displacedNames = 0;
    int rejectedNames = 0;
    int duplicateIds = 0;
    // Both settled per monitor or screen, not per row: a later row replacing an earlier one's
    // wallpaper or size makes up for what the earlier one lost, and that loss is a duplicate's.
    std::set<std::string> sizeRejectedFor;
    // Only on rows this build applies: a kept row's values are its newer build's to judge.
    std::map<int, int> droppedPropertiesOn;
    std::map<int, int> clampedVolumesOn;
    std::map<int, int> snappedSpeedsOn;
    // Monitor id -> the last `pause` text a row gave it. Not m_pauseSettings: that erases play,
    // which would make an explicit play indistinguishable from a row that says nothing.
    std::map<int, std::string> pauseRead;
    std::set<int> pauseConflicts;
    // The same for `sound`, whose on is likewise erased.
    std::map<int, std::string> soundRead;
    std::set<int> soundConflicts;
    std::map<int, std::string> frameRateRead;
    std::set<int> frameRateConflicts;

    // Screen name -> the kept row that claimed it last, in file order. The sweep at the end
    // needs "who claimed this name last", which m_kept.carried()'s own order does not carry.
    std::map<std::string, int> keptNameOwner;

    // Monitor id -> its row in m_kept.carried(). Indexed rather than scanned: the file is capped at
    // a mebibyte, roughly 28,000 rows, and a scan per row is that squared in comparisons on the
    // startup path -- before the bus name is claimed, so the desktop has no daemon meanwhile.
    std::map<int, std::size_t> keptIndex;

    // What the last run died applying, per monitor. Read here, outside the lock and once per
    // monitor rather than per row, for the same reason the index above exists.
    std::map<int, std::optional<CrashRecord>> crashes;
    for (const PersistedWallpaper& entry : pending) {
        if (entry.monitorId < 0 || entry.monitorId >= kMaxMonitors || crashes.count(entry.monitorId) != 0) continue;
        crashes.emplace(entry.monitorId, readCrashRecord(m_config.stateDir, entry.monitorId));
    }
    const std::optional<PlayingHistory> played = readPlayingRecord(m_config.stateDir);

    // Where the videos stood when the last run stopped for its planned restart.
    std::map<int, ResumePoint> resumes;
    for (ResumePoint& point : readResumeRecord(m_config.stateDir)) {
        resumes.insert_or_assign(point.monitorId, std::move(point));
    }

    // One refusal whatever the evidence, so the user reads one kind of message and undoes it one
    // way. Nothing is owed: status must not report a render in progress for one that will not be
    // started.
    const auto refuse = [](int monitorId, MonitorState& state, const std::string& reason) {
        state.quarantined = true;
        state.lastError = sanitizeForLog(reason, 1024, LogFraming::Bare);
        state.lastErrorFault = Fault::File;
        state.servicedSeq = state.requestSeq;
        std::fprintf(stderr, "wallpaperx-daemon: monitor %d: %s (%s)\n", monitorId, state.lastError.c_str(),
                     sanitizeForLog(state.path).c_str());
    };

    bool repaired = false;
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    for (const PersistedWallpaper& entry : pending) {
        // Three outcomes for a name, each of them reported: bound here, carried for a build
        // whose limit admits the id, or dropped. Only the id limit earns carrying -- and the
        // byte cap is this build's own constant too, so symmetry alone would carry an over-long
        // name as well. Settled against (S10.22): monitor counts grow, so an id above the limit
        // is a value a later build may accept, while a legitimate 256-byte connector name is not
        // a thing that exists, and carrying one writes bytes no build accepts into every save.
        const bool nameValid = !entry.output.empty() && outputNameError(entry.output).empty();
        const bool nameTravels = nameValid && entry.monitorId >= kMaxMonitors;
        if (!entry.output.empty() && !nameValid && !nameTravels) ++rejectedNames;

        // Dropped, not kept: a kept entry is only ever superseded by a live monitor
        // claiming its id, and a negative id can never be one -- so keeping it means
        // carrying it through every save for the life of the install. An id above this
        // build's limit is different and stays below: a larger kMaxMonitors would take it.
        if (entry.monitorId < 0) {
            // Both halves counted, because a row can lose both: reporting one of two losses
            // sends the user looking for the wrong thing.
            if (!entry.type.empty() || !entry.path.empty() || entry.output.empty()) {
                m_kept.countDroppedEntry();
            }
            if (nameValid) m_kept.countDroppedName();
            continue;
        }

        // Independent halves of a row: this one is restored even when the other cannot be.
        // Last-wins -- file order carries no meaning. What matters is that the loss is
        // reported, not left as two monitors quietly answering to one screen.
        if (nameValid && entry.monitorId < kMaxMonitors) {
            if (bindOutputLocked(entry.monitorId, entry.output) == BindResult::Displaced) ++displacedNames;
            // A row without one does not erase a size an earlier row gave the same screen. Judged
            // only beside a name bound here: a size lost with its name is that name's loss, and one
            // travelling with a kept name is its newer build's to judge.
            if (!entry.outputSizeJson.empty()) {
                const OutputSize size = outputSizeFromJson(entry.outputSizeJson);
                if (outputSizeError(size).empty()) {
                    m_outputSizes.insert_or_assign(entry.output, size);
                } else {
                    sizeRejectedFor.insert(entry.output);
                }
            }
        }

        // The monitor's own, whatever else the row holds, and last wins as a name does. A value
        // this build does not know is kept as read: a newer build wrote it.
        const bool pauseTravels = !entry.pauseJson.empty() && entry.monitorId >= kMaxMonitors;
        if (!entry.pauseJson.empty()) {
            const auto [read, first] = pauseRead.try_emplace(entry.monitorId, entry.pauseJson);
            if (!first && read->second != entry.pauseJson) pauseConflicts.insert(entry.monitorId);
            read->second = entry.pauseJson;
            if (entry.monitorId < kMaxMonitors) {
                if (pauseModeFromJson(entry.pauseJson) == PauseMode::Play) {
                    m_pauseSettings.erase(entry.monitorId);
                } else {
                    m_pauseSettings.insert_or_assign(entry.monitorId, entry.pauseJson);
                }
            }
        }
        const bool soundTravels = !entry.soundJson.empty() && entry.monitorId >= kMaxMonitors;
        if (!entry.soundJson.empty()) {
            const auto [read, first] = soundRead.try_emplace(entry.monitorId, entry.soundJson);
            if (!first && read->second != entry.soundJson) soundConflicts.insert(entry.monitorId);
            read->second = entry.soundJson;
            if (entry.monitorId < kMaxMonitors) {
                if (soundFromJson(entry.soundJson) == true) {
                    m_soundSettings.erase(entry.monitorId);
                } else {
                    m_soundSettings.insert_or_assign(entry.monitorId, entry.soundJson);
                }
            }
        }
        // Any value is a setting: only its absence follows the global one.
        const bool frameRateTravels = !entry.frameRateJson.empty() && entry.monitorId >= kMaxMonitors;
        if (!entry.frameRateJson.empty()) {
            const auto [read, first] = frameRateRead.try_emplace(entry.monitorId, entry.frameRateJson);
            if (!first && read->second != entry.frameRateJson) frameRateConflicts.insert(entry.monitorId);
            read->second = entry.frameRateJson;
            if (entry.monitorId < kMaxMonitors) m_frameRateSettings.insert_or_assign(entry.monitorId, entry.frameRateJson);
        }
        const bool settingTravels = pauseTravels || soundTravels || frameRateTravels;

        // A row with no wallpaper stops here rather than falling into the arm below, whose
        // health text is the user's only notice that a wallpaper did not come back. Only a
        // name or a setting for a bigger build is still worth carrying; a row with nothing left
        // on it would otherwise ride every save for the life of the install.
        if (entry.type.empty() && entry.path.empty() && !nameTravels && !settingTravels) {
            if (entry.output.empty() && !entry.holdsMonitorSettings()) m_kept.countDroppedEntry();
            continue;
        }

        // The manager's own rules, not the store's: a type this build has never heard of, an
        // id a larger kMaxMonitors would admit, or a known type with no path -- which is not a
        // row this build wrote, so it is another writer's or a newer build's. None is rendered
        // here, all are kept, so the next save does not delete what a newer build understands.
        if (!isKnownType(entry.type) || entry.path.empty() || entry.monitorId >= kMaxMonitors) {
            // One row per id, merged half by half: last wins, and a loss is counted only
            // where both rows really filled the same half -- a later row carrying just a name
            // must not delete the wallpaper this arm exists to preserve.
            // One namespace with the rows this build *can* apply, not two: an id a live monitor
            // already holds keeps that wallpaper at the next save, so a kept row for it is
            // dropped. Counted here, while the note the user reads is still being built --
            // otherwise the entry left config.json with nothing anywhere reporting it.
            const bool heldLive = liveHolds(entry.monitorId);

            const auto slot = keptIndex.find(entry.monitorId);
            if (slot == keptIndex.end()) {
                PersistedWallpaper keep = entry;
                if (heldLive && KeptRows::dropWallpaper(keep)) ++duplicateIds;
                if (!nameTravels) keep.output.clear();
                if (!nameTravels) keep.outputSizeJson.clear();
                // Applied above instead.
                if (!pauseTravels) keep.pauseJson.clear();
                if (!soundTravels) keep.soundJson.clear();
                if (!frameRateTravels) keep.frameRateJson.clear();
                // Nothing left to carry. Kept, it would ride every save for the life of the
                // install and come back as a wallpaper that did not return.
                if (keep.type.empty() && keep.path.empty() && keep.output.empty() && !keep.holdsMonitorSettings()) continue;
                if (nameTravels) keptNameOwner[keep.output] = keep.monitorId;
                keptIndex.emplace(entry.monitorId, m_kept.carried().size());
                m_kept.carried().push_back(std::move(keep));
                continue;
            }
            PersistedWallpaper& held = m_kept.carried()[slot->second];
            if (!entry.type.empty() || !entry.path.empty()) {
                if (heldLive || !held.type.empty() || !held.path.empty()) ++duplicateIds;
                if (!heldLive) {
                    held.type = entry.type;
                    held.path = entry.path;
                    held.propertiesJson = entry.propertiesJson;
                }
            }
            if (nameTravels) {
                // The name counter, not the row counter: what was lost here is a screen's
                // name, and duplicateIds counts wallpapers.
                if (!held.output.empty() && held.output != entry.output) ++displacedNames;
                if (held.output != entry.output) held.outputSizeJson.clear();
                held.output = entry.output;
                if (!entry.outputSizeJson.empty()) held.outputSizeJson = entry.outputSizeJson;
                keptNameOwner[entry.output] = entry.monitorId;
            }
            if (pauseTravels) held.pauseJson = entry.pauseJson;
            if (soundTravels) held.soundJson = entry.soundJson;
            if (frameRateTravels) held.frameRateJson = entry.frameRateJson;
            continue;
        }

        MonitorState& state = m_monitors[entry.monitorId];
        // m_monitors is empty when this runs, so anything already here is a row this same loop
        // applied: a second row for one monitor, whose wallpaper this one replaces. Reported
        // for the same reason the kept-row collision one arm above is -- the user is otherwise
        // told the restore was clean over a file that cost them a picture.
        const bool alreadyRestored = !state.type.empty() || !state.path.empty();
        if (alreadyRestored) ++duplicateIds;
        // The same one namespace, the other way round: a row kept for a newer build is
        // superseded by this one, and the next save drops it. Erased here so keptDetail()
        // stops offering it back, and counted so the loss is in the note rather than in silence.
        if (const auto slot = keptIndex.find(entry.monitorId); slot != keptIndex.end()) {
            PersistedWallpaper& held = m_kept.carried()[slot->second];
            if (KeptRows::dropWallpaper(held)) ++duplicateIds;
        }
        state.type = entry.type;
        state.path = entry.path;
        int dropped = 0;
        int clamped = 0;
        int snapped = 0;
        state.properties =
            usableProperties(propertiesFromJson(entry.propertiesJson, dropped), dropped, clamped, snapped);
        if (!positionError(state.properties, entry.type).empty()) {
            state.properties.erase(std::string(kPositionKey));
            ++dropped;
        }
        droppedPropertiesOn[entry.monitorId] = dropped;
        clampedVolumesOn[entry.monitorId] = clamped;
        snappedSpeedsOn[entry.monitorId] = snapped;
        ++state.requestSeq;
        ++state.wallpaperSeq;
        state.lastError.clear();
        state.hasFrame = false;

        // Refused, not rendered: the last run was applying exactly this when it died, and the
        // restart that brought this one up would otherwise re-apply it and die the same way.
        // The record stays on disk until a pass for this monitor replaces it, which only an
        // explicit request causes. Matched on type and path, so a wallpaper set since the crash
        // is applied as normal.
        const std::optional<CrashRecord>& crash = crashes[entry.monitorId];
        state.quarantined = false;
        if (crash && crash->type == entry.type && crash->path == entry.path) {
            refuse(entry.monitorId, state, describeCrash(*crash));
        }
        // Once per monitor: a second entry here is a second full render of one request. A
        // quarantined one is posted too, and its pass is a no-op.
        if (!alreadyRestored) monitorIds.push_back(entry.monitorId);
    }

    // Settled here, not in the save. m_kept.rowsToWrite(liveWallpapers()) is const and runs on every write, so
    // a name it dropped could only vanish in silence -- and keptDetail() would already
    // have promised it back. Decided by keptNameOwner, which records the LAST row in the file
    // to claim each name: a kept row's position records when its id was first seen, which is a
    // different fact, since a later row for that id is merged into the place it already has.
    for (PersistedWallpaper& kept : m_kept.carried()) {
        if (kept.output.empty()) continue;
        const auto owner = keptNameOwner.find(kept.output);
        if (m_outputs.count(kept.output) != 0 || owner == keptNameOwner.end() ||
            owner->second != kept.monitorId) {
            kept.output.clear();
            kept.outputSizeJson.clear();
            ++displacedNames;
        }
    }

    int droppedProperties = 0;
    for (const auto& [monitorId, dropped] : droppedPropertiesOn) droppedProperties += dropped;
    int clampedVolumes = 0;
    for (const auto& [monitorId, clamped] : clampedVolumesOn) clampedVolumes += clamped;
    int snappedSpeeds = 0;
    for (const auto& [monitorId, snapped] : snappedSpeedsOn) snappedSpeeds += snapped;
    int rejectedSizes = 0;
    // Only a name still bound: one a later row took away is counted as displaced, not here.
    for (const std::string& name : sizeRejectedFor) {
        rejectedSizes += m_outputs.count(name) != 0 && m_outputSizes.count(name) == 0 ? 1 : 0;
    }

    // Later rows can unbind names an earlier row sized, and the file holds thousands of rows.
    pruneOutputReportsLocked();

    // Counts carried forward, once every row is in, across orderly stops too: a death is counted only
    // for the video being worked on, so it is evidence however the runs since ended. A record with
    // no video named is a death that says nothing about any of them -- SIGKILL, a power cut, the
    // stop deadline, or a signal on another thread -- and changes none. Setting a monitor's
    // wallpaper again, or its playing cleanly for Config::cleanPlayAfter, zeroes its count; one set
    // from outside is matched on path and starts afresh.
    // Only monitors still holding the video are carried, so the record never outgrows the monitors.
    // A scene is counted as a video is: the clock draws it, and a death there names its folder.
    for (auto& [monitorId, state] : m_monitors) {
        const std::optional<Drawable> kind = drawableType(state.type);
        if (!played || (kind != Drawable::Clip && kind != Drawable::Scene)) continue;
        int deaths = 0;
        for (const PlayingVideo& video : played->videos) {
            if (video.monitorId == monitorId && video.path == state.path) deaths = std::min(video.deaths, kPlaybackDeaths);
        }
        const bool diedHere = played->died && played->died->monitorId == monitorId && played->died->path == state.path;
        if (diedHere) ++deaths;
        if (deaths >= kPlaybackDeaths && !state.quarantined) {
            refuse(monitorId, state,
                   describePlaybackDeaths(deaths, diedHere ? played->signal : std::nullopt,
                                          kind == Drawable::Scene ? Played::Scene : Played::Video));
        }
        if (deaths > 0) {
            m_startingVideos.push_back(PlayingVideo{monitorId, state.path, std::min(deaths, kPlaybackDeaths)});
        }
    }

    // The session the first render opens starts at the picture the last run showed, if the path still
    // names the bytes it was shown from. Not for a video refused above: nothing may decode it.
    for (const auto& [monitorId, resume] : resumes) {
        const auto it = m_monitors.find(monitorId);
        if (it == m_monitors.end() || it->second.quarantined || drawableType(it->second.type) != Drawable::Clip ||
            it->second.path != resume.path) {
            continue;
        }
        std::optional<std::chrono::nanoseconds> passFirst;
        if (resume.passFirst) passFirst = std::chrono::nanoseconds(*resume.passFirst);
        it->second.releasedAt =
            MonitorState::ReleasedAt{it->second.wallpaperSeq, StreamPosition::fromStored(resume.position),
                                     FileIdentity{resume.device, resume.inode, resume.size, resume.modifiedNs}, passFirst};
    }

    if (displacedNames > 0) {
        // Same correction as the entry counter below: a name this build could bind displaces a
        // later row carrying the same name for an id it cannot, so the earlier row wins there.
        m_kept.note(std::to_string(displacedNames) +
                           " screen names displaced by another entry claiming the same name or "
                           "the same screen; the binding this build could make was kept");
    }
    if (rejectedNames > 0) {
        m_kept.note(std::to_string(rejectedNames) +
                           " screen names dropped, unusable; those screens must be named again");
    }
    if (rejectedSizes > 0) {
        m_kept.note(std::to_string(rejectedSizes) +
                    " screen sizes dropped, unusable; those screens are drawn at the default size "
                    "until they report again");
    }
    if (droppedProperties > 0) {
        m_kept.note(std::to_string(droppedProperties) +
                    " wallpaper property values dropped, unusable; those values must be set again");
    }
    if (clampedVolumes > 0) {
        m_kept.note(std::to_string(clampedVolumes) +
                    " wallpaper volumes outside 0 to 1 moved to the nearer of the two; set them again if that "
                    "is not the level wanted");
    }
    if (snappedSpeeds > 0) {
        m_kept.note(std::to_string(snappedSpeeds) +
                    " wallpaper speeds other than " + playbackSpeedsText("and") +
                    " moved to the nearest; set them again if that is not the speed wanted");
    }
    if (duplicateIds > 0) {
        // Not "the last entry won": three collisions feed this counter and one is resolved by
        // the EARLIER row, the one this build can show. The copy is named by its own note
        // rather than located here, since where it lands depends on the state directory.
        // Conditional because that note comes later, from preserveUnreadableConfig(), and can
        // say the copy failed.
        m_kept.note(std::to_string(duplicateIds) +
                           " entries dropped, another entry claimed the same monitor; the one "
                           "this build can show was kept, and the rest survive only if the "
                           "file was copied (see below)");
    }
    if (!pauseConflicts.empty()) {
        m_kept.note(std::to_string(pauseConflicts.size()) +
                    " monitors given conflicting pause settings by several entries; the last entry's "
                    "was kept, and the rest survive only if the file was copied (see below)");
    }
    if (!soundConflicts.empty()) {
        m_kept.note(std::to_string(soundConflicts.size()) +
                    " monitors given conflicting sound settings by several entries; the last entry's "
                    "was kept, and the rest survive only if the file was copied (see below)");
    }
    if (!frameRateConflicts.empty()) {
        m_kept.note(std::to_string(frameRateConflicts.size()) +
                    " monitors given conflicting frame-rate settings by several entries; the last entry's "
                    "was kept, and the rest survive only if the file was copied (see below)");
    }

    // Kept entries are invisible otherwise: they are in no monitor's status and are not
    // malformed, so nothing would tell the user those wallpapers did not come back.
    // Recomposed from the raw path rather than appended to the recorded detail, which is
    // already sanitized and would be escaped a second time.
    // Any rejected size, not only those left uncompensated: the rewrite removes its bytes either way.
    repaired = displacedNames > 0 || rejectedNames > 0 || !sizeRejectedFor.empty() || duplicateIds > 0 ||
               droppedProperties > 0 || clampedVolumes > 0 || snappedSpeeds > 0 || !pauseConflicts.empty() || !soundConflicts.empty() ||
               !frameRateConflicts.empty() ||
               m_kept.anyDropped();
    if ((!m_kept.carried().empty() || repaired) && m_health.persistence.status == HealthStatus::Ok) {
        recordHealthLocked(&DaemonHealth::persistence, HealthStatus::Ok,
                           keptDetail(m_store.file().string()));
    }
    // Held, not written: this runs before the bus name is claimed, and the write would land
    // on a running daemon's config and on top of the bytes preserveUnreadableConfig() has
    // yet to copy aside. main() writes it once both are settled.
    if (repaired) m_repair = configToWriteLocked();
    return monitorIds;
}

void WallpaperManager::blameFirstMember(VideoSession& session) noexcept {
    if (session.members.empty() || session.members.front().monitorId == session.blamed) return;
    // Losing the new line to a failed allocation leaves the old one, which still names the file.
    try {
        const int monitorId = session.members.front().monitorId;
        session.blame->line.store(std::make_shared<const std::string>(playingBlameLine(monitorId, session.path)));
        session.blamed = monitorId;
    } catch (const std::bad_alloc&) {
    }
}

bool WallpaperManager::speedSettledLocked(const VideoSession& session) const {
    return std::all_of(session.members.begin(), session.members.end(), [&](const VideoSession::Member& member) {
        const auto it = m_monitors.find(member.monitorId);
        // One showing something else asks for nothing: the round drops it before choosing the speed.
        if (it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq ||
            drawableType(it->second.type) != Drawable::Clip) {
            return true;
        }
        return playbackSpeed(it->second.properties) == session.speed;
    });
}

WallpaperManager::VideoSessionRef WallpaperManager::videoSessionOfLocked(int monitorId) {
    for (auto& [id, session] : m_videoSessions) {
        for (const VideoSession::Member& member : session.members) {
            if (member.monitorId == monitorId) return {id, &session};
        }
    }
    return {};
}

void WallpaperManager::closeVideoSessionLocked(uint64_t sessionId) {
    m_givenBack += m_videoSessions.erase(sessionId);
}

void WallpaperManager::releaseVideoSessionLocked(uint64_t sessionId) {
    const auto session = m_videoSessions.find(sessionId);
    if (session == m_videoSessions.end()) return;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const VideoSession::Member& member : session->second.members) {
            const auto it = m_monitors.find(member.monitorId);
            if (it == m_monitors.end()) continue;
            MonitorState& state = it->second;
            state.releasedAt.reset();
            if (member.shown && state.wallpaperSeq == member.wallpaperSeq) {
                state.releasedAt = MonitorState::ReleasedAt{state.wallpaperSeq, *member.shown, session->second.file,
                                                            session->second.passStart()};
            }
        }
    }
    closeVideoSessionLocked(sessionId);
}

std::vector<WallpaperManager::VideoSessionMember> WallpaperManager::closeFailedVideoSessionLocked(
    uint64_t sessionId, const RenderFailure& failure, const std::bitset<kMaxMonitors>& failing,
    const std::string* blame) {
    auto it = m_videoSessions.find(sessionId);
    if (it == m_videoSessions.end()) return {};

    VideoSession session = std::move(it->second);
    m_videoSessions.erase(it);
    ++m_givenBack;
    {
        const std::shared_ptr<const std::string> line = session.blame->line.load();
        std::optional<PlayingBlame> freeing;
        if (failure.fault() == Fault::File) freeing.emplace(blame != nullptr ? *blame : *line);
        session.pipeline.reset();
    }

    const bool atPosition = std::holds_alternative<VideoSession::CatchingUp>(session.clock);
    std::bitset<kMaxMonitors> lost;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const VideoSession::Member& member : session.members) {
            if (failing.test(static_cast<size_t>(member.monitorId))) continue;
            const auto state = m_monitors.find(member.monitorId);
            if (state == m_monitors.end() || state->second.wallpaperSeq != member.wallpaperSeq) continue;
            if (failure.gpuFault) {
                recordFailureLocked(state->second, failure.error, failure.fault());
                lost.set(static_cast<size_t>(member.monitorId));
                continue;
            }
            state->second.releasedAt.reset();
            if (member.shown && !atPosition) {
                state->second.releasedAt =
                    MonitorState::ReleasedAt{member.wallpaperSeq, *member.shown, session.file, session.passStart()};
            }
        }
    }
    for (const VideoSession::Member& member : session.members) {
        if (!lost.test(static_cast<size_t>(member.monitorId))) continue;
        std::fprintf(stderr, "wallpaperx-daemon: monitor %d stopped playing: %s\n", member.monitorId,
                     sanitizeForLog(failure.error, 1024).c_str());
        releaseTarget(member.monitorId);
    }
    return std::move(session.members);
}

void WallpaperManager::leaveVideoSessionLocked(int monitorId, bool keepPosition) {
    const VideoSessionRef ref = videoSessionOfLocked(monitorId);
    if (ref.session == nullptr) return;
    std::vector<VideoSession::Member>& members = ref.session->members;
    const auto member = std::find_if(members.begin(), members.end(),
                                     [monitorId](const VideoSession::Member& m) { return m.monitorId == monitorId; });
    const VideoSession::Member left = *member;
    members.erase(member);
    if (keepPosition) {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(monitorId);
        if (it != m_monitors.end()) {
            it->second.releasedAt.reset();
            if (left.shown && it->second.wallpaperSeq == left.wallpaperSeq) {
                it->second.releasedAt =
                    MonitorState::ReleasedAt{left.wallpaperSeq, *left.shown, ref.session->file, ref.session->passStart()};
            }
        }
    }
    if (members.empty()) {
        closeVideoSessionLocked(ref.id);
    } else {
        blameFirstMember(*ref.session);
    }
}

void WallpaperManager::dropStaleVideoSessionLocked(int monitorId, std::optional<Drawable> kind,
                                                   uint64_t wallpaperSeq) {
    const VideoSessionRef ref = videoSessionOfLocked(monitorId);
    if (ref.session == nullptr) return;
    for (const VideoSession::Member& member : ref.session->members) {
        if (member.monitorId == monitorId && kind == Drawable::Clip && member.wallpaperSeq == wallpaperSeq) return;
    }
    leaveVideoSessionLocked(monitorId, false);
}

void WallpaperManager::mergeSharedSessionsLocked() {
    // Which session absorbs the other: one a screen moves in, so a playing screen never jumps to a
    // stopped one's picture; then one holding a picture over one still catching up to its position,
    // then the one more screens are playing from, then the larger, then the older.
    struct Standing {
        bool moves = false;
        bool holdsPicture = false;
        size_t playing = 0;
        size_t members = 0;
        auto operator<=>(const Standing&) const = default;
    };
    for (bool merged = true; merged;) {
        merged = false;
        std::vector<std::pair<uint64_t, Standing>> standing;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            for (const auto& [id, session] : m_videoSessions) {
                if (!speedSettledLocked(session)) continue;
                Standing s{false, !std::holds_alternative<VideoSession::CatchingUp>(session.clock), 0,
                           session.members.size()};
                for (const VideoSession::Member& member : session.members) {
                    const Motion motion = motionLocked(member.monitorId, member.wallpaperSeq);
                    s.moves = s.moves || motion != Motion::Stopped;
                    if (motion == Motion::Playing) ++s.playing;
                }
                standing.emplace_back(id, s);
            }
        }
        for (size_t a = 0; a < standing.size() && !merged; ++a) {
            for (size_t b = a + 1; b < standing.size() && !merged; ++b) {
                VideoSession& first = m_videoSessions.at(standing[a].first);
                VideoSession& second = m_videoSessions.at(standing[b].first);
                if (first.speed != second.speed || first.path != second.path || !first.file ||
                    first.file != second.file) {
                    continue;
                }
                // Where no screen moves, each keeps the picture it has: the join's rule.
                if (!standing[a].second.moves && !standing[b].second.moves) continue;
                // Ids grow with age, so on equal standing the older -- `first` -- stays.
                const bool keepFirst = standing[a].second >= standing[b].second;
                const uint64_t absorbed = keepFirst ? standing[b].first : standing[a].first;
                VideoSession& into = keepFirst ? first : second;
                VideoSession& from = keepFirst ? second : first;
                std::vector<int> moved;
                for (VideoSession::Member& member : from.members) moved.push_back(member.monitorId);
                into.members.insert(into.members.end(), std::make_move_iterator(from.members.begin()),
                                    std::make_move_iterator(from.members.end()));
                from.members.clear();
                into.lastUsed = std::max(into.lastUsed, from.lastUsed);
                {
                    std::lock_guard<std::mutex> stateLock(m_stateMutex);
                    for (const int monitorId : moved) {
                        if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) {
                            it->second.served.clear();
                            it->second.cleanPlay.lastShown.reset();
                        }
                    }
                }
                closeVideoSessionLocked(absorbed);
                merged = true;
            }
        }
    }
}

static_assert(WallpaperManager::kMaxVideoSessions > 0, "the monitor being drawn needs a session of its own");

bool WallpaperManager::screenDrawnLocked(int monitorId) const {
    const std::string* name = outputNameLocked(monitorId);
    return name == nullptr || outputDrawnLocked(*name);
}

const WallpaperManager::FocusReport* WallpaperManager::focusReportLocked(int monitorId) const {
    const std::string* name = outputNameLocked(monitorId);
    if (name == nullptr) return nullptr;
    const auto report = m_outputFocus.find(*name);
    return report == m_outputFocus.end() ? nullptr : &report->second;
}

OtherAppAction WallpaperManager::otherAppFullscreenLocked() const {
    return actionFromJson<OtherAppAction>(m_otherAppFullscreen).value_or(kDefaultOtherAppFullscreen);
}

OtherAudioAction WallpaperManager::otherAppAudioLocked() const {
    return actionFromJson<OtherAudioAction>(m_otherAppAudio).value_or(kDefaultOtherAudio);
}

DisplayAsleepAction WallpaperManager::displayAsleepActionLocked() const {
    return actionFromJson<DisplayAsleepAction>(m_displayAsleep).value_or(kDefaultDisplayAsleep);
}

BatteryAction WallpaperManager::onBatteryLocked() const {
    return actionFromJson<BatteryAction>(m_onBatterySetting).value_or(kDefaultBattery);
}

PostProcessing WallpaperManager::postProcessingLocked() const {
    return actionFromJson<PostProcessing>(m_postProcessing).value_or(kDefaultPostProcessing);
}

PictureCompression WallpaperManager::pictureCompressionLocked() const {
    return actionFromJson<PictureCompression>(m_pictureCompression).value_or(kDefaultPictureCompression);
}

MediaIntegration WallpaperManager::mediaIntegrationLocked() const {
    return actionFromJson<MediaIntegration>(m_mediaIntegration).value_or(kDefaultMediaIntegration);
}

bool WallpaperManager::preparationHeldLocked() const {
    return m_stop.inForce() || yieldToBatteryLocked() >= Yield::Pause ||
           (displayAsleepActionLocked() == DisplayAsleepAction::Pause && everyDisplayAsleepLocked());
}

TextureResolution WallpaperManager::textureResolutionLocked() const {
    return actionFromJson<TextureResolution>(m_textureResolution).value_or(kDefaultTextureResolution);
}

bool WallpaperManager::anyFullscreenLocked(Fullscreen which) const {
    return std::any_of(m_outputsFullscreen.begin(), m_outputsFullscreen.end(),
                       [this, which](const auto& entry) { return outputFullscreenLocked(entry.first, which); });
}

bool WallpaperManager::fullscreenOnLocked(int monitorId, Fullscreen which) const {
    const std::string* name = outputNameLocked(monitorId);
    return name != nullptr && outputFullscreenLocked(*name, which);
}

WallpaperManager::Yield WallpaperManager::yieldToFullscreenLocked(int monitorId, Fullscreen which) const {
    if (!anyFullscreenLocked(which)) return Yield::Nothing;
    switch (otherAppFullscreenLocked()) {
        case OtherAppAction::KeepRunning: return Yield::Nothing;
        case OtherAppAction::Mute: return Yield::Mute;
        case OtherAppAction::PausePerMonitor: return fullscreenOnLocked(monitorId, which) ? Yield::Pause : Yield::Nothing;
        case OtherAppAction::PauseAll: return Yield::Pause;
        case OtherAppAction::Stop: return Yield::Stop;
    }
    return Yield::Nothing;
}

WallpaperManager::Yield WallpaperManager::yieldLocked(int monitorId, Fullscreen which) const {
    return std::max(yieldOutOfSightLocked(monitorId, which), yieldEverywhereLocked());
}

WallpaperManager::Yield WallpaperManager::yieldOutOfSightLocked(int monitorId, Fullscreen which) const {
    if (m_stop.inForce()) return Yield::Stop;
    return std::max(yieldToFullscreenLocked(monitorId, which), yieldToSleepLocked(monitorId));
}

WallpaperManager::Yield WallpaperManager::yieldToSleepLocked(int monitorId) const {
    const std::string* name = outputNameLocked(monitorId);
    if (name == nullptr || displayAsleepLocked(*name) != true) return Yield::Nothing;
    switch (displayAsleepActionLocked()) {
        case DisplayAsleepAction::Pause: return Yield::Pause;
        case DisplayAsleepAction::Stop: return Yield::Stop;
    }
    return Yield::Nothing;
}

WallpaperManager::Yield WallpaperManager::yieldEverywhereLocked() const {
    return std::max(yieldToAudioLocked(), yieldToBatteryLocked());
}

WallpaperManager::Yield WallpaperManager::yieldToBatteryLocked() const {
    if (!inForce(m_onBattery)) return Yield::Nothing;
    switch (onBatteryLocked()) {
        case BatteryAction::KeepRunning: return Yield::Nothing;
        case BatteryAction::Pause: return Yield::Pause;
    }
    return Yield::Nothing;
}

WallpaperManager::Yield WallpaperManager::yieldToAudioLocked() const {
    if (!inForce(m_otherAudio.heard)) return Yield::Nothing;
    switch (otherAppAudioLocked()) {
        case OtherAudioAction::KeepRunning: return Yield::Nothing;
        case OtherAudioAction::Mute: return Yield::Mute;
        case OtherAudioAction::Pause: return Yield::Pause;
    }
    return Yield::Nothing;
}

bool WallpaperManager::pausedLocked(int monitorId) const {
    return yieldLocked(monitorId) >= Yield::Pause || pausedBySettingLocked(monitorId);
}

bool WallpaperManager::pausedInSightLocked(int monitorId) const {
    if (pausedBySettingLocked(monitorId)) return true;
    return yieldEverywhereLocked() >= Yield::Pause && screenDrawnLocked(monitorId) &&
           !fullscreenOnLocked(monitorId, Fullscreen::Covering) &&
           yieldOutOfSightLocked(monitorId, Fullscreen::Covering) < Yield::Pause;
}

bool WallpaperManager::pausedBySettingLocked(int monitorId) const {
    if (const auto monitor = m_monitors.find(monitorId);
        monitor != m_monitors.end() && wallpaperPaused(monitor->second.properties)) {
        return true;
    }
    const auto setting = m_pauseSettings.find(monitorId);
    if (setting == m_pauseSettings.end()) return false;
    const std::optional<PauseMode> mode = pauseModeFromJson(setting->second);
    if (!mode) return false;
    const FocusReport* report = focusReportLocked(monitorId);
    switch (*mode) {
        case PauseMode::Play: return false;
        case PauseMode::Always: return true;
        case PauseMode::WhileWindowFocused: return report != nullptr && report->focus == ScreenFocus::Window;
        case PauseMode::WhileWindowMaximized: return report != nullptr && report->windowMaximized;
    }
    return false;
}

bool WallpaperManager::soundAllowedLocked(int monitorId) const {
    // Every window reported: locking the screen over a game must not start a wallpaper's sound.
    if (!soundOn(m_sound) || yieldLocked(monitorId, Fullscreen::Reported) >= Yield::Mute) return false;
    if (const auto setting = m_soundSettings.find(monitorId); setting != m_soundSettings.end() && !soundOn(setting->second)) {
        return false;
    }
    const auto monitor = m_monitors.find(monitorId);
    return monitor != m_monitors.end() && !monitor->second.type.empty() && !wallpaperMuted(monitor->second.properties);
}

bool WallpaperManager::soundHeardLocked(int monitorId) const {
    if (!soundAllowedLocked(monitorId)) return false;
    const FocusReport* report = focusReportLocked(monitorId);
    return report != nullptr && report->focus != ScreenFocus::None && !report->windowMaximized;
}

bool WallpaperManager::soundLingersLocked(int monitorId, SteadyTime now) const {
    if (!m_focusLeft || now - m_focusLeft->at >= kFocusHandOver) return false;
    const auto bound = m_outputs.find(m_focusLeft->output);
    // A report since -- a maximized window -- says more than the withdrawal did.
    return bound != m_outputs.end() && bound->second == monitorId && focusReportLocked(monitorId) == nullptr &&
           soundAllowedLocked(monitorId);
}

void WallpaperManager::endPlayIfPausedLocked(int monitorId) {
    if (!pausedLocked(monitorId)) return;
    if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) it->second.cleanPlay.lastShown.reset();
}

bool WallpaperManager::resumeCreditStands(const MonitorState& state) const {
    if (!state.resumeCredit.at || state.resumeCredit.generation != state.generation || !state.hasFrame) return false;
    const std::optional<Drawable> kind = drawableType(state.type);
    return (kind == Drawable::Clip && state.parkedWallpaperSeq != state.wallpaperSeq) ||
           (kind == Drawable::Scene && state.sceneBuilt.forSeq == state.wallpaperSeq &&
            (state.sceneBuilt.status.moving() || state.sceneBuilt.status.followsMedia || state.sceneBuilt.status.followsSound) &&
            freedSceneMovesLocked(state).value_or(true));
}

std::optional<bool> WallpaperManager::freedSceneMovesLocked(const MonitorState& state) const {
    if (!state.sceneLeftAt || state.sceneLeftAt->forSeq != state.wallpaperSeq) return std::nullopt;
    return state.sceneLeftAt->moves ||
           (mediaIntegrationLocked() == MediaIntegration::On && state.sceneBuilt.status.followsMedia);
}

bool WallpaperManager::watchedLocked(int monitorId, const MonitorState& state) const {
    if (!screenDrawnLocked(monitorId)) return false;
    // The clock is read here and not passed in: a round samples its time before it decodes, and a
    // caller asking after a decode would be answering with a reading the decode has already
    // outlived.
    const SteadyTime now = std::chrono::steady_clock::now();
    if (resumeCreditStands(state) && now >= *state.resumeCredit.at) return true;
    if (!state.uncollectedSince) return true;
    return now - *state.uncollectedSince < m_config.unwatchedAfter;
}

std::optional<SteadyTime> WallpaperManager::unwatchedAtLocked(const MonitorState& state) const {
    // A credit already due holds until a picture spends it, which is an event of its own.
    if (!state.uncollectedSince ||
        (resumeCreditStands(state) && std::chrono::steady_clock::now() >= *state.resumeCredit.at)) {
        return std::nullopt;
    }
    return *state.uncollectedSince + m_config.unwatchedAfter;
}

std::optional<uint64_t> WallpaperManager::currentSeqLocked(int monitorId, uint64_t wallpaperSeq) const {
    const auto it = m_monitors.find(monitorId);
    if (it == m_monitors.end() || !it->second.hasFrame || it->second.requestSeq != it->second.servicedSeq ||
        it->second.wallpaperSeq != wallpaperSeq) {
        return std::nullopt;
    }
    // A file with one picture is already showing all it has.
    if (it->second.parkedWallpaperSeq == wallpaperSeq) return std::nullopt;
    return it->second.requestSeq;
}

WallpaperManager::Motion WallpaperManager::motionLocked(int monitorId, uint64_t wallpaperSeq) const {
    const auto it = m_monitors.find(monitorId);
    if (it == m_monitors.end() || !it->second.hasFrame || it->second.wallpaperSeq != wallpaperSeq ||
        pausedLocked(monitorId) || !watchedLocked(monitorId, it->second)) {
        return Motion::Stopped;
    }
    // A file with one picture is already showing all it has.
    if (it->second.parkedWallpaperSeq == wallpaperSeq) return Motion::Parked;
    return currentSeqLocked(monitorId, wallpaperSeq) ? Motion::Playing : Motion::RenderOwed;
}

std::optional<uint64_t> WallpaperManager::playingSeqLocked(int monitorId, uint64_t wallpaperSeq) const {
    if (motionLocked(monitorId, wallpaperSeq) != Motion::Playing) return std::nullopt;
    return m_monitors.at(monitorId).requestSeq;
}

bool WallpaperManager::collectedLocked(MonitorState& state) const {
    const std::optional<SteadyTime> since = std::exchange(state.uncollectedSince, std::nullopt);
    return since && std::chrono::steady_clock::now() - *since >= m_config.unwatchedAfter;
}

bool WallpaperManager::recordDeliveredLocked(int monitorId, const std::string& client, bool& seenAgain) noexcept {
    if (client.empty()) return false;
    try {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(monitorId);
        if (it == m_monitors.end()) return false;
        // The newest picture is what a hand-over carries, so there is nothing outstanding after one.
        seenAgain = collectedLocked(it->second);
        // Recorded per consumer rather than derived from the holds: a consumer that gives its image
        // back before asking for the next one holds none at this moment and is reading all the same.
        // Only where pictures follow one another, many a second: any other hand-over is one worth a line.
        if (videoSessionOfLocked(monitorId).session == nullptr && sceneSessionOfLocked(monitorId).session == nullptr) {
            return false;
        }
        return !reportConsumer(it->second.served, client, Repeat::Once, std::chrono::steady_clock::now(),
                               m_config.refusalLogInterval);
    } catch (...) {
        // Only the consumer record allocates, after the evidence above; losing it costs one log line.
        return false;
    }
}

bool WallpaperManager::handoverDelivered(int monitorId, const std::string& client) noexcept {
    ClockWakeAtExit wake{*this};
    try {
        std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
        return recordDeliveredLocked(monitorId, client, wake.owed);
    } catch (...) {
        return false;
    }
}

bool WallpaperManager::evictIdleVideoSessionLocked() {
    const VideoSession* victim = nullptr;
    uint64_t victimId = 0;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const auto& [id, session] : m_videoSessions) {
            // Not the clock's own test: a screen showing a current picture never loses its decoder
            // for another screen's sake, and nobody having fetched for a couple of seconds is a
            // guess about the consumer, not evidence that the screen is gone. A screen that has
            // said it is not being drawn is evidence, and is taken at once, as is one standing still for
            // a fullscreen application or with its display asleep.
            const bool showing = std::any_of(session.members.begin(), session.members.end(), [this](const auto& m) {
                return currentSeqLocked(m.monitorId, m.wallpaperSeq) && screenDrawnLocked(m.monitorId) &&
                       yieldOutOfSightLocked(m.monitorId, Fullscreen::Covering) < Yield::Pause;
            });
            if (showing) continue;
            if (victim != nullptr && victim->lastUsed <= session.lastUsed) continue;
            victim = &session;
            victimId = id;
        }
    }
    if (victim == nullptr) return false;

    // requestSeq is left alone deliberately: bumping it would owe a render for a monitor whose
    // picture is unchanged, which reopens the file this eviction just closed -- and reports a
    // render outstanding until it does. Whatever re-posts the monitor opens a session then.
    releaseVideoSessionLocked(victimId);
    return true;
}

SteadyTime WallpaperManager::idleReleaseAt(std::optional<SteadyTime>& idleSince, SteadyTime now, bool paused) const {
    if (!idleSince) idleSince = now;
    return *idleSince + (paused ? m_config.pausedSessionRelease : m_config.idleSessionRelease);
}

void WallpaperManager::retryOnShortageLocked(Relief relief, void (*attempt)(void*), void* context) {
    // Cheapest first: what was replaced costs nothing, a kept still only a decode to bring back. Each
    // step is tried once, and one that frees nothing is passed over rather than spending a retry.
    enum class Next { RetiredImages, RetiredSceneParts, KeptStills, IdleScene, IdleVideo, Nothing };
    Next next = Next::RetiredImages;
    for (;;) {
        try {
            attempt(context);
            return;
        } catch (const std::exception&) {
            if (!classifyFailure().exhausted) throw;
            bool freed = false;
            if (next == Next::RetiredImages) {
                freed = m_targets->dropRetired();
                if (freed) ++m_givenBack;
                next = Next::RetiredSceneParts;
            }
            if (!freed && next == Next::RetiredSceneParts) {
                freed = dropRetiredScenePartsLocked();
                next = Next::KeptStills;
            }
            if (!freed && next == Next::KeptStills) {
                freed = dropKeptStillsLocked();
                next = relief == Relief::KeptStills ? Next::Nothing : Next::IdleScene;
            }
            // Two steps: they give back different things, so one freed does not stand in for the other.
            if (!freed && next == Next::IdleScene) {
                freed = releaseIdleSceneSessionLocked(SceneGivenBack::Shortage);
                // Its canvases' memory goes only once those still shown have left it.
                if (freed) dropRetiredScenePartsLocked();
                next = relief == Relief::KeptStillsThenIdleSession ? Next::IdleVideo : Next::Nothing;
            }
            if (!freed && next == Next::IdleVideo) {
                freed = evictIdleVideoSessionLocked();
                next = Next::Nothing;
            }
            if (!freed) throw;
        }
    }
}

bool WallpaperManager::dropKeptStillsLocked() {
    const bool dropped = !m_keptStills.empty();
    m_keptStills.clear();
    if (dropped) ++m_givenBack;
    return dropped;
}

void WallpaperManager::dropStaleKeptStillLocked(int monitorId, std::optional<Drawable> kind, uint64_t wallpaperSeq) {
    const auto it = m_keptStills.find(monitorId);
    if (it == m_keptStills.end()) return;
    if (kind == Drawable::Still && it->second.wallpaperSeq == wallpaperSeq) return;
    m_keptStills.erase(it);
    ++m_givenBack;
}

void WallpaperManager::releaseExpiredStillsLocked(SteadyTime now, ClockRound& round) {
    for (auto it = m_keptStills.begin(); it != m_keptStills.end();) {
        if (it->second.until <= now) {
            it = m_keptStills.erase(it);
            ++m_givenBack;
            continue;
        }
        if (!round.nextDue || it->second.until < *round.nextDue) round.nextDue = it->second.until;
        ++it;
    }
}

WallpaperManager::VideoSession& WallpaperManager::videoSessionLocked(int monitorId, const std::string& path,
                                                                    uint64_t wallpaperSeq, bool keepsPicture) {
    if (const VideoSessionRef ref = videoSessionOfLocked(monitorId); ref.session != nullptr) {
        ref.session->lastUsed = ++m_videoSessionUse;
        return *ref.session;
    }

    // Spent by this attempt whether or not it opens, so a failure never repeats at the same position.
    std::optional<MonitorState::ReleasedAt> released;
    double speed = 1.0;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(monitorId);
        if (it != m_monitors.end()) {
            if (it->second.releasedAt && it->second.releasedAt->forSeq == wallpaperSeq) released = it->second.releasedAt;
            it->second.releasedAt.reset();
            speed = playbackSpeed(it->second.properties);
        }
    }

    // A screen joins whatever has this file open at its speed, except that one with a picture of its
    // own to keep joins only where another screen plays, and takes that session's picture.
    const std::optional<FileIdentity> file = fileIdentityOf(path);
    // Only in the bytes it was shown from: in a file replaced since, it would land anywhere.
    std::optional<StreamPosition> startAt;
    if (released && file && released->file == file) startAt = released->shown;
    if (file) {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (auto& [id, session] : m_videoSessions) {
            if (session.path != path || session.file != file) continue;
            if (keepsPicture && startAt &&
                std::none_of(session.members.begin(), session.members.end(), [&](const VideoSession::Member& m) {
                    return motionLocked(m.monitorId, m.wallpaperSeq) != Motion::Stopped;
                })) {
                continue;
            }
            if (session.speed != speed || !speedSettledLocked(session)) continue;
            session.members.push_back(VideoSession::Member{monitorId, wallpaperSeq, startAt});
            session.lastUsed = ++m_videoSessionUse;
            // Its readers are new to this session, and its play starts afresh.
            if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) {
                it->second.served.clear();
                it->second.cleanPlay.lastShown.reset();
            }
            return session;
        }
    }

    while (m_videoSessions.size() >= kMaxVideoSessions) {
        if (evictIdleVideoSessionLocked()) continue;
        // A limit of this daemon's, so it answers for it: the file is fine and would play on a
        // screen whose video was stopped.
        throw ResourceExhausted("this daemon plays at most " + std::to_string(kMaxVideoSessions) +
                                " videos at once and every one of them is showing; stop one to play " + path);
    }

    // What the card can hold is settled by trying: a decoder's images are ffmpeg's to size, so
    // nothing here can predict them.

    auto blame = std::make_unique<VideoSession::BlameLine>();
    blame->line.store(std::make_shared<const std::string>(playingBlameLine(monitorId, path)));
    // The decode thread names the session's line as it stands at each picture it decodes.
    VideoPipeline::DecodeHooks hooks;
    hooks.around = [named = blame.get()](const std::function<void()>& step) {
        const std::shared_ptr<const std::string> line = named->line.load();
        const PlayingBlame decoding(*line);
        step();
    };
    hooks.ready = [this] { wakeClock(); };
    std::unique_ptr<VideoPipeline> pipeline;
    // A first open runs under the crash record, across the open and the first decode: the spans in which
    // the file's content is what runs. An open at `startAt` resumes a file this run has played, so a death
    // in it -- the seek back included -- is counted against the video as one while it plays is, and the
    // next start plays it from its first picture. Neither decodes forward to `startAt`: the clock does.
    // Per attempt, and declared first so a pipeline that fails is freed under it and the record is
    // withdrawn before an eviction frees another file's decoder.
    const auto open = [&] {
        retryOnShortageLocked(Relief::KeptStillsThenIdleSession, [&] {
            const std::shared_ptr<const std::string> line = blame->line.load();
            std::optional<ApplyingRecord> applying;
            std::optional<PlayingBlame> resuming;
            if (startAt) {
                resuming.emplace(*line);
            } else {
                applying.emplace(m_config.stateDir, monitorId, "video", path);
            }
            auto opened = std::make_unique<VideoPipeline>(*m_device, path, m_resolvedShaderDir,
                                                          VideoPipeline::Playback::Loop, startAt, hooks);
            // A file with no picture cannot be drawn at a later pass either, so this fails now.
            if (!startAt && !opened->decodeNext()) {
                throw WallpaperContentError(describeRejection("VideoPipeline", "no picture could be decoded", path));
            }
            pipeline = std::move(opened);
        });
    };
    try {
        open();
    } catch (const WallpaperContentError&) {
        // The position may be what failed, and the file is only blamed for failing from its start.
        if (!startAt) throw;
        startAt.reset();
        open();
    }

    using Clock = decltype(VideoSession::clock);
    VideoSession opened;
    opened.members.push_back(VideoSession::Member{monitorId, wallpaperSeq, startAt});
    opened.speed = speed;
    opened.lastUsed = ++m_videoSessionUse;
    opened.path = path;
    opened.file = file;
    opened.blame = std::move(blame);
    opened.blamed = monitorId;
    opened.pipeline = std::move(pipeline);
    // The first loop's hand-over needs the pass's end kHandOverLead ahead, and measuring it only comes one
    // picture before the loop -- under the sound server's queue at 2x. The container's claim stands in
    // until the first loop measures it.
    // A pass starts at the first picture shown, which the decoder may find past the stream's start; a session
    // opened at a position has not shown it, so takes the one its file was last seen starting at. Never
    // guessed: the first loop takes a start more than kCatchUpHold off as the declaration being wrong.
    const std::optional<std::chrono::nanoseconds> passFirst =
        startAt ? released->passFirst : opened.pipeline->timing().presentation;
    const std::optional<std::chrono::nanoseconds> end = opened.pipeline->declaredEnd();
    if (passFirst && end) {
        const VideoSession::Pass declared{*passFirst, *end, VideoSession::Pass::Source::Declared};
        const std::chrono::nanoseconds length = declared.end - declared.first;
        if (length >= kShortestHandedPass && length <= kLongestDeclaredPass) opened.pass = declared;
    }
    opened.openedAtPosition = startAt.has_value();
    opened.clock = startAt ? Clock(VideoSession::CatchingUp{}) : Clock(VideoSession::Undrawn{});
    const auto entry = m_videoSessions.emplace(++m_lastVideoSessionId, std::move(opened)).first;
    {
        // A new session's readers are all new to it, and its play starts afresh, as they do for a
        // screen joining one.
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (const auto it = m_monitors.find(monitorId); it != m_monitors.end()) {
            it->second.served.clear();
            it->second.cleanPlay.lastShown.reset();
        }
    }
    return entry->second;
}

WallpaperManager::VideoSession& WallpaperManager::caughtUpSessionLocked(int monitorId, VideoSession& session,
                                                                      const std::string& path,
                                                                      uint64_t wallpaperSeq, bool keepsPicture,
                                                                      const std::string& blame) {
    try {
        const PlayingBlame working(blame);
        if (!session.pipeline->decodeNext()) {
            throw WallpaperContentError(describeRejection("VideoPipeline", "no picture could be decoded", path));
        }
        session.clock = VideoSession::Undrawn{};
        return session;
    } catch (const std::exception&) {
        const RenderFailure failure = classifyFailure();
        std::bitset<kMaxMonitors> self;
        self.set(static_cast<size_t>(monitorId));
        closeFailedVideoSessionLocked(videoSessionOfLocked(monitorId).id, failure, self, &blame);
        if (!givesUpPosition(monitorId, failure)) throw;
    }
    return videoSessionLocked(monitorId, path, wallpaperSeq, keepsPicture);
}

bool WallpaperManager::givesUpPosition(int monitorId, const RenderFailure& failure) {
    if (failure.fault() != Fault::File && failure.fault() != Fault::Shortage) return false;
    std::fprintf(stderr,
                 "wallpaperx-daemon: monitor %d could not resume where it stood, so it plays from its first picture: %s\n",
                 monitorId, sanitizeForLog(failure.error, 1024).c_str());
    return true;
}

void WallpaperManager::VideoSession::Waiting::retime(SteadyTime now, double newSpeed) {
    if (newSpeed == speed) return;
    const SteadyTime timeline = from + atSpeed(left, speed);
    // Never before the wait began, and never past the moment it was already due, which a speed
    // change can no longer move.
    const SteadyTime changed = std::clamp(now, from, timeline);
    const std::chrono::nanoseconds waited(std::llround(static_cast<double>((changed - from).count()) * speed));
    left = changed == timeline ? std::chrono::nanoseconds::zero()
                               : std::max(left - waited, std::chrono::nanoseconds::zero());
    from = changed;
    speed = newSpeed;
}

WallpaperManager::VideoSession::OnScreen WallpaperManager::VideoSession::Waiting::planned() const {
    const SteadyTime timeline = from + atSpeed(left, speed);
    return OnScreen{timeline, std::max(timeline, previous.due + kMinPictureInterval)};
}

WallpaperManager::VideoSession::OnScreen WallpaperManager::VideoSession::Waiting::shownAt(
    SteadyTime now, std::chrono::nanoseconds interval) const {
    const OnScreen plan = planned();
    // Late against `due`: under the picture-rate cap `timeline` trails on purpose. The trail is
    // bounded to one interval so a long run at the cap banks no lag to be shown back to back.
    if (now - plan.due <= interval) return {std::max(plan.timeline, plan.due - interval), plan.due};
    return {now, now};
}

void WallpaperManager::markShown(VideoSession& session, SteadyTime now, double speed) {
    using Session = VideoSession;
    // Terminal for the schedule: what is on screen is what the session holds.
    if (std::holds_alternative<Session::OnScreen>(session.clock)) return;
    Session::OnScreen shown{now, now};
    if (auto* waiting = std::get_if<Session::Waiting>(&session.clock)) {
        waiting->retime(now, speed);
        shown = waiting->shownAt(now, intervalAtSpeed(session.pipeline->timing(), speed));
    }
    session.clock = shown;
}

std::string WallpaperManager::soundName(int monitorId) const {
    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    const std::string* name = outputNameLocked(monitorId);
    return "Wallpaper on " + (name != nullptr ? *name : "monitor " + std::to_string(monitorId));
}

AudioTrack* WallpaperManager::heardTrackLocked(int monitorId, VideoSession& session, const SoundWanted& wanted) {
    if (!wanted.audible()) {
        if (session.audio) session.audio->stop();
        return nullptr;
    }
    if (!session.audio) {
        session.audio = m_audio->track(session.path, playingBlameLine(monitorId, session.path), soundName(monitorId));
        session.audioScreen = monitorId;
    } else if (session.audioScreen != monitorId) {
        // Another screen of the session is heard: it shows the same picture, so the same sound goes
        // on without a break, under that screen's name and blame.
        session.audio->rename(soundName(monitorId), playingBlameLine(monitorId, session.path));
        session.audioScreen = monitorId;
    }
    session.audio->setVolume(wanted.volume);
    session.audio->setRate(wanted.speed);
    return session.audio.get();
}

WallpaperManager::SoundPace WallpaperManager::steerSoundLocked(int monitorId, VideoSession& session,
                                                               VideoSession::Waiting& waiting,
                                                               const SoundWanted& wanted, SteadyTime now) noexcept {
    try {
        using Pass = VideoSession::Pass;
        const PictureTiming next = session.pipeline->timing();
        // Within kCatchUpHold the pictures absorb a declared start or end that was off, as they do any late
        // or early picture; further off, they would stand still or run through drops for it.
        bool misdeclared = false;
        if (next.startsPass && next.presentation && waiting.reaches) {
            const Pass measured{*next.presentation, *waiting.reaches};
            const bool declared = session.pass && session.pass->source == Pass::Source::Declared;
            misdeclared = declared && (std::chrono::abs(measured.end - session.pass->end) > kCatchUpHold ||
                                       std::chrono::abs(measured.first - session.pass->first) > kCatchUpHold);
            // A short measurement clears any pass: the loop may have shrunk for good, and a pass cut short once
            // costs only that pass's hand-over ahead of time, the next one being measured again.
            session.pass = measured.end - measured.first >= kShortestHandedPass ? std::optional(measured) : std::nullopt;
        }
        AudioTrack* track = heardTrackLocked(monitorId, session, wanted);
        if (track == nullptr) return {};
        if (!next.presentation) {
            track->stop();
            return {};
        }
        const double rate = track->rate();
        const VideoSession::OnScreen planned = waiting.planned();
        if (!track->anchor()) {
            if (planned.due <= now) {
                // Drawn this round, so heard from where it is shown rather than on a schedule that stood
                // still while play was stopped. Placed at the draw: a draw later than `now` shows it later
                // than the plan says, and with no clock yet nothing would correct the gap.
                return {.playAtDraw = SoundPace::DrawPlay{*next.presentation}};
            } else if (!next.startsPass) {
                track->play({.from = *next.presentation - waiting.left, .at = waiting.from, .next = session.passStart()});
            } else if (waiting.reaches && planned.timeline - now > kHandOverLead) {
                // Sound starting on a pass's last picture plays the rest of that pass, and a round of its
                // own hands it to the next pass in time: a track acts on one play at a time.
                track->play({.from = *waiting.reaches - waiting.left, .at = waiting.from, .next = session.passStart()});
                return {.roundAt = planned.timeline - kHandOverLead};
            } else {
                track->play({.from = *next.presentation, .at = planned.timeline, .next = session.passStart()});
            }
            return {};
        }

        // From here the sound is the clock: nothing below moves it for the pictures' sake. It is only
        // handed to the next pass where it ends the one it plays, and the pictures follow it.
        const std::optional<AudioTrack::Clock> clock = track->clock(now);
        if (clock) session.heard = VideoSession::Heard{track->request(), clock->file, clock->at, clock->rate};
        const AudioTrack::Anchor asked = *track->anchor();
        // How much later than the sound's request has this picture's pass start the pictures start it.
        const auto lead = [&] {
            const AudioTrack::Clock onPictures{asked.from, asked.at, rate};
            return waiting.from - onPictures.heardAt(*next.presentation - waiting.left);
        };
        // The sound put on this pass's first picture: at the draw, the pictures' schedule starting again
        // there, for one drawn this round; else where the picture is planned.
        const auto startWithPicture = [&]() -> SoundPace {
            if (planned.due <= now) return {.playAtDraw = SoundPace::DrawPlay{*next.presentation, true}};
            track->play({.from = *next.presentation, .at = planned.timeline, .next = session.passStart()});
            return {};
        };
        // A file even its key pictures cannot keep up with shows them as they are decoded. Its sound is never
        // handed on, so it waits silent at the file's end, and starts each pass again with its first picture;
        // unless it already plays this pass, handed on before the file fell that far behind.
        if (session.decodeLoad.unpaced()) {
            if (next.startsPass) {
                const std::chrono::nanoseconds onThisPass =
                    session.pass ? atSpeed(session.pass->end - session.pass->first, rate) / 2 : kSoundDrift;
                if (const std::chrono::nanoseconds l = lead(); l < -kSoundDrift || l > onThisPass) {
                    return startWithPicture();
                }
            }
            return {};
        }
        if (misdeclared) return startWithPicture();
        SoundPace pace;
        if (session.pass) {
            const uint64_t before = track->request();
            pace.roundAt = handSoundOn(session, now);
            // Read for the request before it: the next round follows the new one.
            if (track->request() != before) return pace;
        } else if (next.startsPass && !waiting.handedOn) {
            // A pass too short to be handed on ahead is handed on as its first picture waits, where the sound
            // itself ends the pass on screen; unless the sound already plays from this picture.
            waiting.handedOn = true;
            if (std::chrono::abs(lead()) > kSoundDrift) {
                const SteadyTime ends =
                    waiting.reaches ? soundAt(*track, session.heard).heardAt(*waiting.reaches) : planned.timeline;
                if (ends - now > kHandOverLead) {
                    waiting.handedOn = false;
                    return {.roundAt = ends - kHandOverLead};
                }
                // A reading from before the sound ran out: a join aimed into the past is refused.
                if (waiting.reaches && ends <= now) return startWithPicture();
                track->play({.from = *next.presentation, .at = ends, .joins = true, .next = *next.presentation});
                return {};
            }
        }
        if (!clock) return pace;

        // Which pass of the sound the waiting picture belongs to: the one it plays, the one after (the sound
        // still ends the pass before this picture's), or the one before (the sound handed on while this
        // pass's last pictures play out) -- the nearest, a pass being far longer than they ever sit apart.
        const auto behindBy = [&](std::chrono::nanoseconds shift) {
            return clock->heardAt(*next.presentation - waiting.left + shift) - waiting.from;
        };
        std::chrono::nanoseconds behind = behindBy(std::chrono::nanoseconds::zero());
        if (session.pass) {
            const std::chrono::nanoseconds length = session.pass->end - session.pass->first;
            for (const std::chrono::nanoseconds shift : {length, -length}) {
                const std::chrono::nanoseconds other = behindBy(shift);
                if (std::chrono::abs(other) < std::chrono::abs(behind)) behind = other;
            }
        }
        // The pictures wait for a sound behind them and drop to one ahead of them.
        waiting.from += behind;
        pace.timesPicture = true;
        return pace;
    } catch (const std::exception&) {
        // Only making the track allocates. Without one the picture plays on silent, and the next
        // round tries again.
        return {};
    }
}

std::optional<SteadyTime> WallpaperManager::handSoundOn(VideoSession& session, SteadyTime now) noexcept {
    AudioTrack* track = session.audio.get();
    if (!session.pass || session.decodeLoad.unpaced() || track == nullptr || !track->anchor() ||
        track->anchor()->loop) {
        return std::nullopt;
    }
    // Each play lasts to the end of its own pass and asks for the next kHandOverLead before then, so the
    // file's last frame is followed by its first wherever the pictures are.
    const AudioTrack::Clock sound = soundAt(*track, session.heard);
    SteadyTime ends = sound.heardAt(session.pass->end);
    if (ends <= now) {
        // A reading from before the sound ran out: it goes on where it would be by now in the pass it
        // should play, and the boundary after that is joined on time. Aimed into the past, a join is
        // refused and the next round would find the end past again.
        const std::chrono::nanoseconds step = atSpeed(session.pass->end - session.pass->first, sound.rate);
        ends += step * ((now - ends) / step + 1);
        track->play({.from = session.pass->first, .at = ends - step, .next = session.pass->first});
        return ends - kHandOverLead;
    }
    if (ends - now <= kHandOverLead) {
        track->play({.from = session.pass->first, .at = ends, .joins = true, .next = session.pass->first});
        ends = soundAt(*track, session.heard).heardAt(session.pass->end);
    }
    return ends - kHandOverLead;
}

AudioTrack* WallpaperManager::loopParkedSoundLocked(int monitorId, VideoSession& session, const SoundWanted& wanted,
                                                   SteadyTime now) noexcept {
    try {
        AudioTrack* track = heardTrackLocked(monitorId, session, wanted);
        if (track == nullptr) return nullptr;
        // From the picture's time, which is where the file's sound starts too; nothing re-anchors it.
        if (!track->anchor() || !track->anchor()->loop) {
            const PictureTiming shown = session.pipeline->timing();
            track->play({shown.presentation.value_or(std::chrono::nanoseconds::zero()), now, true});
        }
        return track;
    } catch (const std::exception&) {
        if (session.audio) session.audio->stop();
        return nullptr;
    }
}

uint64_t WallpaperManager::commitFrameLocked(MonitorState& state, const OffscreenTarget& target,
                                             const Placement& drawnWith) {
    ++state.generation;
    if (state.firstDrawn.forSeq != state.wallpaperSeq) state.firstDrawn = {state.wallpaperSeq, state.generation};
    const bool hadFrame = state.hasFrame;
    state.hasFrame = true;
    state.shownPlacement = drawnWith;
    // The oldest uncollected picture of this published run. Not this one, because what says a
    // consumer has stopped collecting is how long the first picture it ignored has been waiting;
    // and not an older one either, since a monitor whose frame was thrown away -- a new wallpaper,
    // a failed render, a rebuilt ring -- has had nothing to collect since, so the wait starts here.
    if (!hadFrame || !state.uncollectedSince) state.uncollectedSince = std::chrono::steady_clock::now();
    state.width = target.width;
    state.height = target.height;
    state.frameModifier = target.drmModifier;
    // Cleared here rather than relying on requestWallpaper having cleared it: a monitor must not
    // report has_frame beside a stale last_error, or a client branching on it calls a working
    // wallpaper broken.
    if (!state.lastError.empty()) m_pictureReportOwed = true;
    state.lastError.clear();
    state.lastErrorFault = Fault::File;
    // Refusals since the last frame, so it says how far behind this monitor is now.
    state.deferredRenders = 0;
    return state.generation;
}

bool WallpaperManager::noteFirstPictureLocked(MonitorState& state, const VideoPipeline& pipeline) {
    using FirstPicture = ProcessorUse::FirstPicture;
    ProcessorUse& use = state.processorUse;
    if (use.forSeq != state.wallpaperSeq || use.firstPicture) return false;
    use.firstPicture = !pipeline.shownFromSoftware()  ? FirstPicture::Device
                       : pipeline.softwareFromSetup() ? FirstPicture::SoftwareThroughout
                                                      : FirstPicture::Software;
    return true;
}

const FileScan* WallpaperManager::heldScanLocked(const MonitorState& state) {
    const ProcessorUse& use = state.processorUse;
    if (drawableType(state.type) != Drawable::Clip || use.forSeq != state.wallpaperSeq) return nullptr;
    const FileScan* held = std::get_if<FileScan>(&use.scan);
    if (const auto* scanning = std::get_if<ProcessorUse::Scanning>(&use.scan); scanning && scanning->previous) {
        held = &*scanning->previous;
    }
    return held != nullptr && held->file ? held : nullptr;
}

std::optional<FileScan> WallpaperManager::knownScanLocked(const std::string& path,
                                                          const std::optional<FileIdentity>& now) const {
    for (const auto& [monitorId, state] : m_monitors) {
        const FileScan* held = heldScanLocked(state);
        if (held != nullptr && state.path == path && held->foundFor(now)) return *held;
    }
    return std::nullopt;
}

// A request is committed by the time this runs, so nothing here may throw: a scan not started is a scan failed.
void WallpaperManager::checkVideo(int monitorId, uint64_t wallpaperSeq, const std::string& path,
                                   std::optional<FileScan> saved) noexcept {
    try {
        m_processorCheck.check(monitorId, wallpaperSeq, path, playingBlameLine(monitorId, path), std::move(saved));
        return;
    } catch (...) {
    }
    try {
        recordScan(monitorId, wallpaperSeq, std::string("it could not be queued"));
    } catch (...) {
    }
}

void WallpaperManager::recordScan(int monitorId, uint64_t wallpaperSeq, ProcessorCheck::Found found) {
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(monitorId);
        if (it == m_monitors.end() || it->second.wallpaperSeq != wallpaperSeq ||
            it->second.processorUse.forSeq != wallpaperSeq) {
            return;
        }
        ProcessorUse& use = it->second.processorUse;
        if (const auto* scanned = std::get_if<FileScan>(&found)) {
            use.scan = *scanned;
        } else {
            use.scan = ProcessorUse::ScanFailed{};
        }
    }
    if (const auto* why = std::get_if<std::string>(&found)) {
        std::fprintf(stderr, "wallpaperx-daemon: monitor %d: could not tell whether the processor decodes parts of "
                             "its video: %s\n", monitorId, sanitizeForLog(*why, 1024).c_str());
    }
    saveScans();
    m_processorNotice();
}

void WallpaperManager::saveScans() {
    if (m_config.stateDir.empty()) return;
    std::lock_guard<std::mutex> recordLock(m_scanRecordMutex);
    struct Held {
        FileScan scan;
        bool own;  // the scan's answer, not one carried while it runs
    };
    std::multimap<std::string, Held> held;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const auto& [monitorId, state] : m_monitors) {
            if (const FileScan* scan = heldScanLocked(state)) {
                held.emplace(state.path, Held{*scan, std::holds_alternative<FileScan>(state.processorUse.scan)});
            }
        }
    }
    // Asked outside m_stateMutex, and only of a path held more than once.
    std::vector<SavedScan> scans;
    for (auto first = held.begin(); first != held.end();) {
        const auto [begin, end] = held.equal_range(first->first);
        const std::optional<FileIdentity> now =
            std::next(begin) != end ? fileIdentityOf(begin->first) : std::nullopt;
        // One found for the bytes the path names now, else a scan's own over one carried.
        const auto rank = [&now](const Held& h) { return (h.scan.foundFor(now) ? 2 : 0) + (h.own ? 1 : 0); };
        auto kept = begin;
        for (auto it = std::next(begin); it != end; ++it) {
            if (rank(it->second) > rank(kept->second)) kept = it;
        }
        scans.push_back(SavedScan{kept->first, *kept->second.scan.file, kept->second.scan.found});
        first = end;
    }
    if (scans.empty()) {
        removeScanRecord(m_config.stateDir);
        return;
    }
    if (const std::string why = writeScanRecord(m_config.stateDir, scans); !why.empty()) {
        std::fprintf(stderr, "wallpaperx-daemon: the processor check's answers were not saved: %s\n",
                     sanitizeForLog(why, 1024).c_str());
    }
}

bool WallpaperManager::relaidOnlySince(const MonitorState& state, uint64_t seq) {
    return state.relaid.to == state.requestSeq && state.relaid.from <= seq && seq < state.requestSeq;
}

WallpaperManager::RenderFailure WallpaperManager::classifyFailure() {
    try {
        throw;
    } catch (const GpuFailure& e) {
        // The GPU going wrong rather than the image: the caller re-records gpu health, otherwise a
        // device that dies after one successful render reads ok forever.
        return RenderFailure{e.what(), true, true, false};
    } catch (const WallpaperContentError& e) {
        // The image, not the daemon: a file the user can replace.
        return RenderFailure{e.what(), false, false, false};
    } catch (const ResourceExhausted& e) {
        // The daemon's to answer for like any other unclassified failure, but a caller that can
        // free something may get further by asking again.
        return RenderFailure{e.what(), true, false, true};
    } catch (const std::exception& e) {
        // Unclassified, so it counts against the daemon. Failing closed is the point: this is
        // where an allocation failure or a broken invariant arrives, and treating those as the
        // wallpaper's fault published an ok daemon with no picture on any monitor.
        return RenderFailure{e.what(), true, false, false};
    }
}

bool WallpaperManager::MonitorState::ReopenBudget::spend(Fault failure) {
    const bool shortage = failure == Fault::Shortage;
    uint32_t& spent = shortage ? shortages : failures;
    if (spent >= (shortage ? kShortageRetries : kPlaybackRetries)) return false;
    ++spent;
    return true;
}

WallpaperManager::MonitorState::ReopenBudget& WallpaperManager::playbackBudgetLocked(MonitorState& state) {
    if (state.reopens.forSeq != state.wallpaperSeq) state.reopens = {state.wallpaperSeq};
    return state.reopens;
}

bool WallpaperManager::creditCleanPlayLocked(MonitorState& state, SteadyTime now, bool onTime) const {
    MonitorState::CleanPlay& play = state.cleanPlay;
    if (play.forSeq != state.wallpaperSeq) play = {state.wallpaperSeq};
    if (play.lastShown && onTime) play.played += now - *play.lastShown;
    play.lastShown = now;
    if (play.cleared || play.played < m_config.cleanPlayAfter) return false;
    play.cleared = true;
    return true;
}

void WallpaperManager::recordFailureLocked(MonitorState& state, const std::string& error, Fault fault,
                                           std::optional<FileIdentity> stillFile) {
    // Sanitized where client text enters daemon state, so every consumer inherits it: the message
    // embeds the client's path. 1024 because the field is polled, and safe only because
    // describeRejection() puts the diagnosis before the path -- truncation keeps the head.
    std::string why = sanitizeForLog(error, 1024, LogFraming::Bare);
    // The note is reported only for the wallpaper it was built for.
    SceneStatus& scene = state.sceneBuilt.status;
    if (why != state.lastError || (state.sceneBuilt.forSeq == state.wallpaperSeq &&
                                   (!scene.settingsNotApplied.empty() || !scene.picturesNotCompressed.empty() || !scene.picturesNotShown.empty()))) {
        m_pictureReportOwed = true;
    }
    state.lastError = std::move(why);
    state.lastErrorFault = fault;
    state.failedStillFile = stillFile;
    state.cleanPlay.lastShown.reset();
    // They spoke of the picture this takes.
    scene.settingsNotApplied.clear();
    scene.picturesNotCompressed.clear();
    scene.picturesNotShown.clear();
    // Before the target is freed, which happens after this lock is dropped: a reader in between
    // would otherwise see a frame beside the error that says there is none.
    state.hasFrame = false;
}

void WallpaperManager::announcePictureReport() noexcept {
    bool owed = false;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        owed = std::exchange(m_pictureReportOwed, false);
    }
    if (owed) m_pictureReportNotice();
}

void WallpaperManager::setClockWake(std::function<void()> wake) {
    // Under the lock wakeClock() calls it under, so once this returns the old one is not running.
    std::lock_guard<std::mutex> lock(m_clockWakeMutex);
    m_clockWake = std::move(wake);
}

void WallpaperManager::wakeClock() {
    std::lock_guard<std::mutex> lock(m_clockWakeMutex);
    if (m_clockWake) m_clockWake();
}

WallpaperManager::ClockWakeAtExit::~ClockWakeAtExit() {
    if (!owed) return;
    try {
        manager.wakeClock();
    } catch (...) {
        // The next round, whatever brings it, finds it.
    }
}

ClockRound WallpaperManager::advanceVideo(SteadyTime now) {
    std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
    const PictureReportAtExit report{*this};
    ClockRound round;
    // Reserved before anything is shown, so no allocation can fail between a commit and its
    // announcement, or between a failure and the render it leaves owed.
    // A monitor is in at most one session, so it is shown at most once a round.
    round.shown.reserve(kMaxMonitors);
    round.retry.reserve(3 * kMaxMonitors);
    settleStopLocked(round);
    settleOtherAudioLocked(round);
    settleBatteryLocked(round);
    settleMediaLocked(round);
    followPreparationLocked(round);
    const size_t sessionsBefore = m_videoSessions.size();
    mergeSharedSessionsLocked();
    const SteadyTime catchUpUntil = std::chrono::steady_clock::now() + kCatchUpSlice;
    for (auto it = m_videoSessions.begin(); it != m_videoSessions.end();) {
        // Advanced first: a failing session erases its own entry, and only its own.
        const uint64_t sessionId = it->first;
        const int named = (it++)->second.members.front().monitorId;
        std::optional<SteadyTime> due;
        try {
            due = advanceSessionLocked(sessionId, now, catchUpUntil, round);
        } catch (const std::exception& e) {
            // Only reporting a failure can reach here, and a session whose failure could not be
            // reported still must not be advanced again: its pipeline threw. The failure to report
            // is the daemon's, and no screen's to answer for.
            closeFailedVideoSessionLocked(sessionId, RenderFailure{{}, true}, {});
            std::fprintf(stderr, "wallpaperx-daemon: monitor %d stopped playing, and why could not be recorded: %s\n",
                         named, sanitizeForLog(e.what(), 1024).c_str());
        }
        if (due && (!round.nextDue || *due < *round.nextDue)) round.nextDue = due;
    }
    reopenVideosLocked(now, m_videoSessions.size() < sessionsBefore, round);
    // Before the scenes, which ask in this round for what m_givenBack having moved lets be tried.
    releaseExpiredStillsLocked(now, round);
    advanceScenesLocked(round);
    // A round follows every pass, so what one gave back, or took for a scene and let go of, is seen here too.
    if (std::exchange(m_givenBackReturned, m_givenBack) != m_givenBack) m_memoryReturn.ask();
    // After all that announces a picture, so that none is announced twice.
    settleRingsLocked(now, round);
    return round;
}

bool WallpaperManager::settled(std::optional<SteadyTime>& differsSince, bool differs, SteadyTime now,
                               std::chrono::steady_clock::duration settle, ClockRound& round) {
    if (!differs) {
        differsSince.reset();
        return false;
    }
    if (!differsSince) differsSince = now;
    const SteadyTime at = *differsSince + settle;
    if (now >= at) return true;
    if (!round.nextDue || at < *round.nextDue) round.nextDue = at;
    return false;
}

namespace {

// Elsewhere: the end waits for the watcher's thread, which may be connecting, and every wallpaper waits for the
// caller. The new thread waits for an earlier end too: assigning over a running thread would wait here. Where no
// thread can be had, both end here.
template <class Watcher>
void endElsewhere(std::jthread& ending, std::unique_ptr<Watcher> ended) {
    try {
        ending = std::jthread([earlier = std::move(ending), ended = std::move(ended)]() mutable {
            ended.reset();
            if (earlier.joinable()) earlier.join();
        });
    } catch (const std::exception&) {
    }
}

}  // namespace

template <class Watcher, class Wanted, class Follow>
void WallpaperManager::keepWatcherLocked(Watched<Watcher>& watched, const char* what, Wanted wanted, Follow follow,
                                         ClockRound& round) {
    // Made, or handed over to be ended, outside m_stateMutex.
    std::unique_ptr<Watcher> swapped;
    bool listen = false;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        listen = wanted();
        if (!listen) watched.watcher.swap(swapped);
    }
    if (!listen) {
        watched.notBefore = {};
        if (swapped) endElsewhere(watched.ending, std::move(swapped));
        return;
    }
    const SteadyTime now = std::chrono::steady_clock::now();
    if (watched.watcher == nullptr && now >= watched.notBefore) {
        try {
            swapped = std::make_unique<Watcher>(
                [](const std::string& line) {
                    std::fprintf(stderr, "wallpaperx-daemon: %s\n", sanitizeForLog(line, 1024, LogFraming::Bare).c_str());
                },
                [this] { wakeClock(); });
        } catch (const std::exception& e) {
            std::fprintf(stderr, "wallpaperx-daemon: cannot %s, tried again shortly: %s\n", what,
                         sanitizeForLog(e.what(), 1024).c_str());
            watched.notBefore = now + std::chrono::seconds(30);
        }
    }
    const char* changed = nullptr;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (swapped) watched.watcher.swap(swapped);
        if (watched.watcher == nullptr && (!round.nextDue || watched.notBefore < *round.nextDue)) {
            round.nextDue = watched.notBefore;
        }
        changed = follow(static_cast<const Watcher*>(watched.watcher.get()), now);
    }
    if (changed == nullptr) return;
    std::printf("wallpaperx-daemon: %s\n", changed);
    std::fflush(stdout);
}

void WallpaperManager::settleOtherAudioLocked(ClockRound& round) {
    keepWatcherLocked(
        m_otherSound, "listen for other applications' audio",
        [this] {
            if (otherAppAudioLocked() != OtherAudioAction::KeepRunning) return true;
            m_otherAudio = {};
            return false;
        },
        [this, &round](const OtherSound* sound, SteadyTime now) -> const char* {
            const Condition before = m_otherAudio.heard;
            const bool told = sound != nullptr && sound->connected();
            if (before == Condition::Unread && !told) return nullptr;
            const bool playing = told && sound->playing();
            // A hold ends without the server's word too: there may be no server.
            const bool unanswered = before == Condition::Held && !told;
            const Condition heard = playing ? Condition::Present : unanswered ? Condition::Unread : Condition::Absent;
            // Neither changes what is in force: a hold found true, and a first word that nobody plays.
            if (before == (playing ? Condition::Held : Condition::Unread)) {
                m_otherAudio = OtherAudio{heard, std::nullopt};
                return nullptr;
            }
            if (before != Condition::Unread &&
                !settled(m_otherAudio.differsSince, heard != before, now, m_config.otherAudioSettle, round)) {
                return nullptr;
            }
            changeStandstillLocked([&]() noexcept { m_otherAudio = OtherAudio{heard, std::nullopt}; });
            if (playing) return "another application plays audio";
            if (unanswered) return "the sound server does not tell whether another application plays audio";
            return before == Condition::Held ? "no other application plays audio"
                                             : "no other application plays audio any more";
        },
        round);
}

void WallpaperManager::settleBatteryLocked(ClockRound& round) {
    keepWatcherLocked(
        m_batteryWatch, "watch for the battery",
        [this] {
            if (onBatteryLocked() != BatteryAction::KeepRunning) return true;
            m_onBattery = Condition::Absent;
            return false;
        },
        [this](const BatteryWatch* watch, SteadyTime) -> const char* {
            // Left as it is until the first look has ended: Held from the start, Absent after a switch to Pause.
            if (watch != nullptr && !watch->looked()) return nullptr;
            const bool onBattery = watch != nullptr && watch->onBattery();
            const Condition next = onBattery ? Condition::Present : Condition::Absent;
            if (next == m_onBattery) return nullptr;
            // A hold found true is no change: Held yields as Present does.
            if (m_onBattery == Condition::Held && next == Condition::Present) {
                m_onBattery = Condition::Present;
                return nullptr;
            }
            const Condition before = m_onBattery;
            changeStandstillLocked([&]() noexcept { m_onBattery = next; });
            if (onBattery) return "the computer runs on battery";
            return before == Condition::Held ? "the computer runs on mains power"
                                             : "the computer runs on mains power again";
        },
        round);
}

void WallpaperManager::settleMediaLocked(ClockRound& round) {
    // What plays is not for the log.
    keepWatcherLocked(
        m_mediaWatch, "learn what plays",
        [this] { return mediaIntegrationLocked() == MediaIntegration::On && anySceneFollowsMediaLocked(); },
        [](const MediaWatch*, SteadyTime) -> const char* { return nullptr; }, round);
}

void WallpaperManager::settleSoundLocked(ClockRound& round, bool wanted) {
    const bool unwanted = !wanted && m_soundWatch.watcher != nullptr;
    const bool keep = wanted || (unwanted && !settled(m_soundUnwantedSince, true, std::chrono::steady_clock::now(), m_config.soundKeptFor, round));
    if (!unwanted) m_soundUnwantedSince.reset();
    // The sound is not for the log.
    keepWatcherLocked(
        m_soundWatch, "hear what plays", [keep] { return keep; },
        [](const SoundWatch*, SteadyTime) -> const char* { return nullptr; }, round);
}

we::SoundLevels WallpaperManager::soundToTellLocked(std::chrono::steady_clock::time_point now) noexcept {
    if (m_soundWatch.watcher == nullptr) return {};
    try {
        return m_soundWatch.watcher->levels(now);
    } catch (const std::bad_alloc&) {
        // Silence for this frame: the next tries again.
        return {};
    }
}

std::shared_ptr<const we::MediaState> WallpaperManager::mediaToTellLocked() {
    static const auto off = std::make_shared<const we::MediaState>(we::MediaState{.enabled = false});
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (mediaIntegrationLocked() != MediaIntegration::On) return off;
    }
    return m_mediaWatch.watcher != nullptr ? m_mediaWatch.watcher->state() : nullptr;
}

std::optional<WallpaperManager::Stop::Cause> WallpaperManager::stopWantedLocked() const {
    if (otherAppFullscreenLocked() == OtherAppAction::Stop &&
        (anyFullscreenLocked(Fullscreen::Covering) || !m_stop.unanswered.empty())) {
        return Stop::Cause::Fullscreen;
    }
    if (displayAsleepActionLocked() == DisplayAsleepAction::Stop && everyDisplayAsleepLocked()) return Stop::Cause::Asleep;
    return std::nullopt;
}

void WallpaperManager::settleStopLocked(ClockRound& round) {
    bool inForce = false;
    const char* changed = nullptr;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const SteadyTime now = std::chrono::steady_clock::now();
        std::erase_if(m_stop.unanswered, [now](const auto& entry) { return entry.second <= now; });
        for (const auto& [name, giveUpAt] : m_stop.unanswered) {
            if (!round.nextDue || giveUpAt < *round.nextDue) round.nextDue = giveUpAt;
        }
        if (m_leftAsleep) {
            const bool shown = std::ranges::any_of(m_outputsDrawn, [](const auto& screen) {
                return std::ranges::any_of(screen.second, [](const auto& report) { return report.second; });
            }) || std::ranges::any_of(m_askedForPictures, [this](const auto& asker) {
                for (size_t id = 0; id < asker.second.size(); ++id) {
                    if (asker.second.test(id) && screenDrawnLocked(static_cast<int>(id))) return true;
                }
                return false;
            });
            std::optional<SteadyTime>& until = m_leftAsleep->until;
            if (!shown) until.reset();
            if (!until && shown) until = now + m_config.stopUnansweredFor;
            if (until && *until <= now) {
                changeStandstillLocked([&]() noexcept { m_leftAsleep.reset(); });
            } else if (until && (!round.nextDue || *until < *round.nextDue)) {
                round.nextDue = *until;
            }
        }
        const std::optional<Stop::Cause> cause = stopWantedLocked();
        const bool wanted = cause.has_value();
        const std::optional<Stop::Cause> before = m_stop.carriedOutFor();
        if (wanted) m_stop.cause = *cause;
        if (wanted && m_stop.phase == Stop::Phase::Starting) m_stop.phase = Stop::Phase::InForce;
        // Someone is looking at a display that wakes, and it does not come and go as a window does.
        const bool woken = !wanted && before == Stop::Cause::Asleep;
        if (settled(m_stop.differsSince, wanted != m_stop.inForce(), now,
                    woken ? std::chrono::steady_clock::duration::zero() : m_config.stopSettle, round)) {
            const Stop::Phase next = wanted ? Stop::Phase::InForce : Stop::Phase::Ended;
            changeStandstillLocked([&]() noexcept { m_stop = Stop{next, m_stop.cause, std::nullopt, {}}; });
            // What a pass held back for, whatever asked for it. A video or scene that was showing is
            // posted by the rest of this round, as one released for any other reason is.
            for (const auto& [monitorId, state] : m_monitors) {
                if (!wanted && state.requestSeq != state.servicedSeq) round.retry.push_back(monitorId);
            }
        }
        inForce = m_stop.inForce();
        const std::optional<Stop::Cause> after = m_stop.carriedOutFor();
        if (after != before) m_pictureReportOwed = true;
        if (after.has_value() != before.has_value()) {
            // Not why they start again: a setting changed or a process gone ends a stop too.
            changed = !after                           ? "started again"
                      : *after == Stop::Cause::Asleep ? "stopped, their graphics memory given back: every display is asleep"
                                                      : "stopped, their graphics memory given back: an application is fullscreen";
        }
    }
    // Every round, so one that failed part way is made good by the next.
    if (inForce) giveBackEverythingLocked();
    if (changed == nullptr) return;
    std::printf("wallpaperx-daemon: the wallpapers are %s\n", changed);
    std::fflush(stdout);
}

void WallpaperManager::giveBackEverythingLocked() {
    while (!m_videoSessions.empty()) releaseVideoSessionLocked(m_videoSessions.begin()->first);
    while (!m_scenes->sessions.empty()) releaseSceneSessionLocked(m_scenes->sessions.begin()->first, SceneGivenBack::Stopped);
    dropKeptStillsLocked();
    if (!m_targets) return;

    std::vector<std::pair<int, bool>> monitors;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        for (const auto& [monitorId, state] : m_monitors) monitors.emplace_back(monitorId, state.hasFrame);
    }
    for (const auto& [monitorId, hasFrame] : monitors) {
        if (!hasFrame) {
            releaseTarget(monitorId);
            continue;
        }
        // The picture on screen stays, for a consumer that comes to ask for it; a consumer reading another
        // of them has its own hold on that memory.
        if (m_targets->depth(monitorId) < 2 || !m_targets->keepCurrentOnly(monitorId)) continue;
        const uint64_t kept = m_targets->get(monitorId).bufferId;
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        std::vector<BufferHold>& holds = m_monitors.at(monitorId).holds;
        for (BufferHold& hold : holds) {
            std::erase_if(hold.buffers, [kept](const HeldBuffer& buffer) { return buffer.id != kept; });
        }
        std::erase_if(holds, [](const BufferHold& hold) { return hold.buffers.empty(); });
    }
}

void WallpaperManager::reopenVideosLocked(SteadyTime now, bool freedSession, ClockRound& round) {
    // A budget, not a test: every render posted below will want a slot of its own, and posting
    // more than there are free would send the losers into videoSessionLocked() with a full map --
    // which cannot take a playing session and so refuses, blanking a monitor that was showing a
    // correct picture. What is not posted this round stays eligible for the next.
    size_t free = kMaxVideoSessions - m_videoSessions.size();

    std::lock_guard<std::mutex> stateLock(m_stateMutex);
    if (m_stop.inForce()) return;
    // A resume credit that has not come due yet is a round owed at that moment. Nothing else would
    // wake the worker then -- what it knows about is an idle session's release, or nothing at all
    // -- and the screen that said it was being drawn again would wait that long for its picture.
    for (const auto& [monitorId, state] : m_monitors) {
        const MonitorState::ResumeCredit& credit = state.resumeCredit;
        if (!resumeCreditStands(state) || now >= *credit.at) continue;
        if (!round.nextDue || *credit.at < *round.nextDue) round.nextDue = credit.at;
    }
    // So is the end of a focus hand-over: the sound kept on the screen the focus left stops then, whatever
    // its session is waiting on.
    if (m_focusLeft && now < m_focusLeft->at + kFocusHandOver) {
        const SteadyTime ends = m_focusLeft->at + kFocusHandOver;
        if (!round.nextDue || ends < *round.nextDue) round.nextDue = ends;
    }

    // Nothing is reopened on a device that has just stopped answering: the rule advanceSessionLocked's
    // failure path states, and the recorded health is what carries it across the round boundary. A
    // render somebody asked for still clears it, which is how the daemon finds out the device is back.
    if (m_health.gpu.status == HealthStatus::Fail) return;

    for (auto& [monitorId, state] : m_monitors) {
        // Ahead of the tests below, so a monitor that cannot be posted does not spend the reopen
        // budget one of them takes.
        if (free == 0) break;
        if (drawableType(state.type) != Drawable::Clip || videoSessionOfLocked(monitorId).session != nullptr) continue;

        // A video that would be playing and has nothing to play with: its session was freed while
        // nobody was looking, and only a render opens the file again. Self-limiting -- the render
        // either opens a session or clears the frame, and both end this.
        bool owed = playingSeqLocked(monitorId, state.wallpaperSeq).has_value();

        // Or a file whose one picture is on screen and whose sound would be heard, unless it has
        // been found to have none. Once posted it owes that render, which ends this.
        if (!owed && motionLocked(monitorId, state.wallpaperSeq) == Motion::Parked &&
            state.requestSeq == state.servicedSeq &&
            SoundWanted{soundHeardLocked(monitorId), playbackSpeed(state.properties), wallpaperVolume(state.properties)}
                .audible()) {
            using Why = MonitorState::NoSound::Why;
            if (state.noSound.forSeq != state.wallpaperSeq) {
                owed = true;
            } else if (state.noSound.why == Why::Failed && playbackBudgetLocked(state).spend(Fault::Daemon)) {
                // Spent here, so only another failure of the session this opens records one again.
                state.noSound = {};
                owed = true;
            }
        }

        // Or one that never got a session at all because of the daemon's own failure; a broken file
        // records the file's fault instead. Only in a round that freed a slot -- an open that fails
        // makes no session, so cannot free the one that brings it back -- and only while the budget
        // for that kind of failure lasts. A shortage spends its own, so the daemon running short is
        // never counted against the file's.
        if (!owed && freedSession && !state.hasFrame && state.requestSeq == state.servicedSeq &&
            !state.lastError.empty() && state.lastErrorFault != Fault::File) {
            owed = playbackBudgetLocked(state).spend(state.lastErrorFault);
        }
        if (!owed) continue;

        // Recorded before the bump, as every other re-request is: a render owed must never be lost
        // to an allocation failure.
        round.retry.push_back(monitorId);
        ++state.requestSeq;
        --free;
    }
}

std::optional<SteadyTime> WallpaperManager::advanceSessionLocked(uint64_t sessionId, SteadyTime now,
                                                                 SteadyTime catchUpUntil, ClockRound& round) {
    using Session = VideoSession;
    using Decode = VideoPipeline::Decode;
    Session& session = m_videoSessions.at(sessionId);
    const bool resuming = std::holds_alternative<Session::CatchingUp>(session.clock);

    // What each screen lets the session do. For the whole round: a change arriving meanwhile wakes
    // the worker for another.
    struct Screen {
        int monitorId = 0;
        uint64_t wallpaperSeq = 0;
        Motion motion = Motion::Stopped;
        std::optional<uint64_t> playing;
        // The file's own time between the pictures its targetRateLocked() shows at the session's speed.
        std::chrono::nanoseconds spacing{};
    };
    std::vector<Screen> screens;
    screens.reserve(session.members.size());
    bool paused = false;
    double speed = 1.0;
    SoundWanted sound;
    // The screen whose sound is heard; while none is, no track is made and this names none.
    int heardOn = -1;
    // Sound that plays with no pictures has no picture deadline to bring the round that stops it.
    std::optional<SteadyTime> unwatchedAt;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto stateOf = [this](const Session::Member& member) -> MonitorState* {
            const auto it = m_monitors.find(member.monitorId);
            if (it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq ||
                drawableType(it->second.type) != Drawable::Clip) {
                return nullptr;
            }
            return &it->second;
        };
        // The one rule for the heard screen: its picture must not be stopped.
        const auto hear = [&](const Screen& screen, const MonitorState& state) {
            if (screen.motion == Motion::Stopped) return;
            sound.heard = true;
            sound.volume = wallpaperVolume(state.properties);
            heardOn = screen.monitorId;
        };
        // A screen given another wallpaper leaves; its own render would drop it too, but only once it runs.
        std::erase_if(session.members, [&](const Session::Member& member) { return stateOf(member) == nullptr; });
        // The session plays at one speed. A screen set to another leaves keeping its picture, and plays
        // from a session of its own once reopenVideosLocked() posts it. Which speed stays: the session's
        // while a screen still asks for it, else a playing screen's, else the first screen's -- so only
        // the screens whose speed changed leave.
        if (!session.members.empty()) {
            const auto speedOf = [&](const Session::Member& member) { return playbackSpeed(stateOf(member)->properties); };
            if (std::none_of(session.members.begin(), session.members.end(),
                             [&](const Session::Member& m) { return speedOf(m) == session.speed; })) {
                const auto mover = std::find_if(session.members.begin(), session.members.end(), [&](const Session::Member& m) {
                    return motionLocked(m.monitorId, m.wallpaperSeq) == Motion::Playing;
                });
                session.speed = speedOf(mover != session.members.end() ? *mover : session.members.front());
            }
            speed = session.speed;
            std::erase_if(session.members, [&](const Session::Member& member) {
                if (speedOf(member) == speed) return false;
                MonitorState& state = *stateOf(member);
                state.releasedAt.reset();
                if (member.shown) {
                    state.releasedAt =
                        MonitorState::ReleasedAt{member.wallpaperSeq, *member.shown, session.file, session.passStart()};
                }
                state.cleanPlay.lastShown.reset();
                return true;
            });
        }
        for (const Session::Member& member : session.members) {
            MonitorState& state = *stateOf(member);
            Screen screen{member.monitorId, member.wallpaperSeq, motionLocked(member.monitorId, member.wallpaperSeq),
                          playingSeqLocked(member.monitorId, member.wallpaperSeq),
                          showSpacing(targetRateLocked(member.monitorId), speed)};
            paused = paused || pausedInSightLocked(member.monitorId);
            if (const std::optional<SteadyTime> at = unwatchedAtLocked(state); at && (!unwatchedAt || *at < *unwatchedAt)) {
                unwatchedAt = at;
            }
            // Stopped play ends the stretch the next picture's time is counted from.
            if (!screen.playing) state.cleanPlay.lastShown.reset();
            // One screen holds the focus, so at most one is heard; its sound goes on only while its
            // own picture moves, or a render owed redraws it.
            if (!sound.heard && soundHeardLocked(member.monitorId)) hear(screen, state);
            screens.push_back(screen);
        }
        // The focus moving to another of this session's screens, with the withdrawal reported first: the
        // sound stays where it was heard until the other report lands, and moves on to it unbroken. After
        // the loop, so a screen already reporting the focus wins.
        if (!sound.heard && session.audio && screens.size() > 1) {
            const auto left = std::find_if(screens.begin(), screens.end(),
                                           [&](const Screen& s) { return s.monitorId == session.audioScreen; });
            if (left != screens.end() && soundLingersLocked(left->monitorId, now)) {
                hear(*left, m_monitors.at(left->monitorId));
            }
        }
        sound.speed = speed;
    }
    if (session.members.empty()) {
        closeVideoSessionLocked(sessionId);
        return std::nullopt;
    }
    blameFirstMember(session);

    const auto anyIn = [&](Motion motion) {
        return std::any_of(screens.begin(), screens.end(), [motion](const Screen& s) { return s.motion == motion; });
    };
    const bool playing = anyIn(Motion::Playing);
    const Motion motion = playing                    ? Motion::Playing
                          : anyIn(Motion::Parked)     ? Motion::Parked
                          : anyIn(Motion::RenderOwed) ? Motion::RenderOwed
                                                      : Motion::Stopped;
    // A parked session opened at the picture on screen holds no picture yet, and its sound starts
    // from that picture's time, so it is decoded first, as a playing one would be.
    const bool parkedCatchingUp = motion == Motion::Parked && resuming && sound.audible();
    if (!playing && !parkedCatchingUp) {
        // A file whose one picture is on screen plays its sound alone, and its session is in use
        // while it does. A render owed redraws this same video, so the sound plays on through it.
        // Anything else stops the sound with the pictures; it starts again with the next one shown.
        if (motion == Motion::Parked) {
            using Content = AudioTrack::Content;
            const AudioTrack* track = loopParkedSoundLocked(heardOn, session, sound, now);
            // Null while wanted is a track that could not be made; null otherwise, a sound not to be heard.
            const Content content = track != nullptr ? track->content()
                                    : sound.audible() ? Content::Failed
                                    : Content::None;
            if (content == Content::Unknown || content == Content::Sound) {
                // The output wakes a round when the content changes, which is when this is asked again.
                session.idleSince.reset();
                return unwatchedAt;
            }
            // Recorded for the screen whose sound was wanted: another's was never tried.
            if (sound.audible()) {
                using Why = MonitorState::NoSound::Why;
                std::lock_guard<std::mutex> stateLock(m_stateMutex);
                for (const Screen& screen : screens) {
                    if (screen.monitorId != heardOn) continue;
                    const auto it = m_monitors.find(screen.monitorId);
                    if (it != m_monitors.end() && it->second.wallpaperSeq == screen.wallpaperSeq) {
                        it->second.noSound = {screen.wallpaperSeq, content == Content::Failed ? Why::Failed : Why::Silent};
                    }
                }
            }
        }
        const bool soundPlays = motion == Motion::RenderOwed && sound.audible() && session.audio;
        if (!soundPlays && session.audio) session.audio->stop();
        // Stopped, for whatever reason: paused, nobody can see it, a render is owed, its file held
        // one picture. The pictures on screen stay where they are -- nothing here touches a frame --
        // and all this decides is how long the decoder and its picture pool are kept against playing
        // starting again. The session that replaces a released one seeks back to that picture.
        // Outside the state lock, because freeing them re-enters ffmpeg and the driver and every
        // bus handler would wait behind it. A session whose file held one picture waits the same
        // interval as any other: it draws no picture again, but a resize still redraws that picture
        // from it rather than reopening the file.
        const SteadyTime releaseAt = idleReleaseAt(session.idleSince, now, paused);
        if (now < releaseAt) return soundPlays && unwatchedAt ? std::min(releaseAt, *unwatchedAt) : releaseAt;
        releaseVideoSessionLocked(sessionId);
        return std::nullopt;
    }
    session.idleSince.reset();
    // A picture no playing screen draws is passed over, unconverted, and left undecoded where nothing
    // references it; each screen draws only those its own rate shows, or under the cap those below.
    static_assert(kMaxMonitors <= ShowGrids::kMaxSpacings);
    std::array<std::chrono::nanoseconds, kMaxMonitors> spacingsHeld{};
    size_t spacingCount = 0;
    for (const Screen& screen : screens) {
        if (screen.playing) spacingsHeld[spacingCount++] = screen.spacing;
    }
    const std::span<const std::chrono::nanoseconds> spacings(spacingsHeld.data(), spacingCount);
    // Screens whose grids together ask for more than the cap keep only the cap's own grid, so the file
    // is thinned rather than slowed, and each screen draws the one of those nearest each of its
    // refreshes: a moment on its own cadence, laid from the steady clock's epoch, falls after half a
    // floor past the picture before's due time, and no later than half a floor past this one's. The
    // pictures' due times are a floor apart or more, so every such moment picks one picture, and a
    // screen at the cap draws them all.
    const std::chrono::nanoseconds capSpacing = showSpacing(kPictureRateCap, speed);
    std::optional<Session::CapVerdict>& verdict = session.capVerdict;
    if (!verdict || verdict->cap != capSpacing ||
        !std::ranges::equal(spacings, std::span(verdict->spacings.data(), verdict->count))) {
        verdict = Session::CapVerdict{spacingsHeld, spacingCount, capSpacing, overflowsCap(spacings, capSpacing)};
    }
    const bool overCap = verdict->over;
    const std::span<const std::chrono::nanoseconds> kept = overCap ? std::span(&capSpacing, 1) : spacings;
    const auto drawsUnderCap = [&](const Screen& screen, const Session::Waiting& waiting) {
        const int64_t period = std::max<int64_t>(atSpeed(screen.spacing, speed).count(), 1);
        const auto refreshes = [&](SteadyTime due) {
            return (due + kMinPictureInterval / 2).time_since_epoch().count() / period;
        };
        return refreshes(waiting.planned().due) > refreshes(waiting.previous.due);
    };
    const auto draws = [&](const Screen& screen, const Session::Waiting& waiting) {
        return overCap ? drawsUnderCap(screen, waiting) : session.pipeline->shows({&screen.spacing, 1});
    };
    session.decodeLoad.thinUnder(kept);
    // One decode's sample: the decoder's own time for the picture, on whichever thread it ran, against
    // the time on screen at this round's speed. None for a picture that starts a pass while nothing is
    // skipped: its decode holds the loop's seek and key picture, paid once a pass. Skipping, it may be
    // the pass's only picture, and the level could never come down without it. Returns now, which is
    // what the round's `now` becomes: a slow decode's picture is judged, and shown, after it.
    const auto measureDecode = [&](const PictureTiming& before, const PictureTiming& after,
                                   std::chrono::nanoseconds gap) {
        const SteadyTime ended = std::chrono::steady_clock::now();
        const std::optional<bool> thinned = session.decodeLoad.thinnedHere(after.thinnedUnder);
        if (!thinned) return ended;
        session.decodeLoad.saw(after.skip, after.keptThrough, *thinned);
        if (!after.startsPass || after.skip != PictureSkip::Nothing) {
            session.decodeLoad.add(after.decodeTime, intervalAtSpeed(after, speed),
                                   std::max(atSpeed(gap, speed), kMinPictureInterval), before.skip, after.skip,
                                   session.pipeline->deepestSkip(), after.readSince,
                                   session.decodeLoad.thinnedHere(before.thinnedUnder).value_or(false), *thinned);
        }
        return ended;
    };

    // Whose picture a failure costs: the screen being drawn when one is, else every moving screen not
    // already shown this round's picture.
    std::optional<int> drawing;
    std::bitset<kMaxMonitors> shownNow;
    try {
        // Inside the try, so it is withdrawn before the failure path frees the session it names.
        const std::shared_ptr<const std::string> line = session.blame->line.load();
        const PlayingBlame working(*line);
        session.pipeline->leaveUnshown(kept, session.decodeLoad.thinningNumber());
        // A decode that is still dropping pictures on the way to its own gets the next round: the picture
        // on screen stays, and the rounds between let every other screen and request have the GPU.
        if (resuming) {
            const Decode step = decodeUntil(*session.pipeline, catchUpUntil, session.decodeLoad.skip());
            if (step == Decode::Dropping) return now;
            // The pipeline's ready hook asks for the round that takes it.
            if (step == Decode::Pending) {
                if (!sound.audible() && session.audio) session.audio->stop();
                return std::nullopt;
            }
            if (step == Decode::Exhausted) {
                throw WallpaperContentError(describeRejection("VideoPipeline", "no picture could be decoded", session.path));
            }
            // Parked: the picture is the one on screen, and the next round starts its sound.
            if (!playing) {
                session.clock = Session::Undrawn{};
                return now;
            }
            // Drawn like a render's first picture, though it is usually the one on screen already: the
            // start may have given its position up for an earlier picture.
            session.clock = Session::Undrawn{};
        } else if (const auto* onScreen = std::get_if<Session::OnScreen>(&session.clock)) {
            // No crash record: this runs for as long as the wallpaper is shown, and the handler's
            // single slot cannot name every playing file at once. The guard above names it instead.
            const Session::OnScreen shown = *onScreen;
            const PictureTiming before = session.pipeline->timing();
            const Decode step = decodeUntil(*session.pipeline, catchUpUntil, session.decodeLoad.skip());
            if (step == Decode::Dropping) return now;
            // The ready hook asks for the round that takes the picture; the sound does not wait for it, and one
            // no longer to be heard stops now, with no picture waiting to steer it.
            if (step == Decode::Pending) {
                // The heard screen, volume and speed as wanted now, before the sound is handed on with them.
                AudioTrack* track = nullptr;
                try {
                    track = heardTrackLocked(heardOn, session, sound);
                } catch (const std::exception&) {
                }
                if (track != nullptr) return handSoundOn(session, now);
                if (session.audio) session.audio->stop();
                return std::nullopt;
            }
            if (step == Decode::Exhausted) {
                throw WallpaperContentError(
                    describeRejection("VideoPipeline", "no picture could be decoded when it started again", session.path));
            }
            const PictureTiming after = session.pipeline->timing();
            if (before.startsPass && after.startsPass && before.skip == PictureSkip::Nothing &&
                after.skip == PictureSkip::Nothing) {
                // The pass that just ended held one picture with nothing skipped, so the file does: it is already on
                // screen and there is nothing to show after it. Asking again would decode that
                // same picture for ever and announce it as a new frame each time. Recorded on the
                // monitors, where it outlives the session: the session itself is kept like any other
                // that has stopped, because a resize still redraws that picture from it rather than
                // reopening the file, and the idle release frees it on the same terms.
                //
                // `now`, not nothing: a session that stops here has no round scheduled to start its
                // idle countdown, and the worker would sleep with no deadline and hold the decoder
                // for the life of the daemon. The round this asks for takes the stopped branch
                // above, which owns that countdown.
                std::lock_guard<std::mutex> stateLock(m_stateMutex);
                for (const Screen& screen : screens) {
                    const auto it = m_monitors.find(screen.monitorId);
                    if (it != m_monitors.end() && it->second.wallpaperSeq == screen.wallpaperSeq) {
                        it->second.parkedWallpaperSeq = screen.wallpaperSeq;
                    }
                }
                return now;
            }
            const std::chrono::nanoseconds gap = gapBetween(before, after);
            std::optional<std::chrono::nanoseconds> reaches;
            if (before.presentation) reaches = *before.presentation + gap;
            now = measureDecode(before, after, gap);
            session.clock = Session::Waiting{shown, shown.timeline, gap, speed, reaches};
        }
        // Every draw below passes here first, so what it reads is timed at this round's speed.
        SoundPace pace;
        std::optional<SteadyTime> waitUntil;
        if (auto* waiting = std::get_if<Session::Waiting>(&session.clock)) {
            waiting->retime(now, speed);
            pace = steerSoundLocked(heardOn, session, *waiting, sound, now);
            // A picture whose time the sound has already played through is dropped, not drawn: at least
            // one a round, then while the round's catch-up slice lasts. One still behind when the slice
            // runs out is held for the next round rather than drawn, until kCatchUpHold, so a file slow
            // to decode lands on the sound instead of running through late pictures; then it is drawn
            // late, and the sound plays on regardless. A picture no screen's rate shows is passed over
            // the same way, but whenever it is due and with no hold: it was never to be drawn.
            for (bool dropped = false;; dropped = true) {
                const PictureTiming held = session.pipeline->timing();
                const bool unshown =
                    !held.startsPass && (!session.pipeline->shows(kept) ||
                                         (overCap && std::none_of(screens.begin(), screens.end(), [&](const Screen& s) {
                                              return s.playing && drawsUnderCap(s, *waiting);
                                          })));
                if (!unshown && (!pace.timesPicture || held.startsPass ||
                                 waiting->planned().timeline + intervalAtSpeed(held, speed) > now)) {
                    waiting->catchingUpSince.reset();
                    break;
                }
                const SteadyTime checked = std::chrono::steady_clock::now();
                if (!unshown && waiting->catchingUpSince && checked - *waiting->catchingUpSince >= kCatchUpHold) break;
                // One drop a round whatever the slice holds, as the screens before this one may have
                // spent it; more only within it.
                if (dropped && checked >= catchUpUntil) {
                    if (!unshown && !waiting->catchingUpSince) waiting->catchingUpSince = checked;
                    return now;
                }
                const Decode step = decodeUntil(*session.pipeline, catchUpUntil, session.decodeLoad.skip());
                if (step == Decode::Dropping) return now;
                // The pipeline's ready hook asks for the round that takes the next picture.
                if (step == Decode::Pending && unshown) return pace.roundAt;
                // Held as when the slice runs out, until the next picture is decoded or the hold ends.
                if (step == Decode::Pending) {
                    if (!waiting->catchingUpSince) waiting->catchingUpSince = checked;
                    return std::min(*waiting->catchingUpSince + kCatchUpHold, pace.roundAt.value_or(SteadyTime::max()));
                }
                if (step == Decode::Exhausted) {
                    throw WallpaperContentError(describeRejection("VideoPipeline", "no picture could be decoded", session.path));
                }
                const PictureTiming after = session.pipeline->timing();
                const std::chrono::nanoseconds gap = gapBetween(held, after);
                now = measureDecode(held, after, gap);
                waiting->left += gap;
                waiting->reaches = held.presentation ? std::optional(*held.presentation + gap) : std::nullopt;
                waiting->handedOn = false;
                pace = steerSoundLocked(heardOn, session, *waiting, sound, now);
            }
            if (const SteadyTime due = waiting->planned().due; due > now) waitUntil = std::min(due, pace.roundAt.value_or(due));
        }
        // Converted once chosen, so the draw when due is a blit. A picture dropped in the round that
        // decodes it never is; one converted while it waits is still dropped if the sound passes it.
        session.pipeline->convert();
        if (waitUntil) return *waitUntil;
        // Drawn, and recorded as shown, after whatever this round has decoded and converted.
        now = std::chrono::steady_clock::now();

        // Drawn more than an interval past its time, it was held up by a stop nothing reported, or
        // by a hold or a decode too slow to play: none is clean play. Never more than the file's own
        // interval: slowing playback does not make a stop clean.
        const auto* waiting = std::get_if<Session::Waiting>(&session.clock);
        const PictureTiming timing = session.pipeline->timing();
        const bool onTime = waiting != nullptr && now - waiting->planned().due <=
                                                      std::min(intervalAtSpeed(timing, speed), ownInterval(timing));
        // The first picture of a session opened at a position delivers the render that opened it,
        // which kept the frame and left the drawing to this round, so it clears a GPU failure as
        // that render's commit would. Built before the draws: nothing between a draw and its
        // commit may throw, or a submitted picture is thrown away as a playback failure.
        std::optional<HealthCheck> delivered;
        if (std::holds_alternative<Session::Undrawn>(session.clock) && session.openedAtPosition) {
            delivered = healthCheck(HealthStatus::Ok, m_gpuStatus.name + " (" + m_gpuStatus.descriptorTier + ")");
        }
        CleanPlayCredits playedClean(m_playing);
        bool anyTarget = false;
        bool drew = false;
        bool firstPicture = false;
        for (const Screen& screen : screens) {
            if (!screen.playing) continue;
            // Keeps its picture through those it does not draw: the loop above kept every picture some
            // screen draws.
            if (waiting != nullptr && !timing.startsPass && !draws(screen, *waiting)) continue;
            drawing = screen.monitorId;
            const OffscreenTarget* target = nullptr;
            {
                std::lock_guard<std::mutex> stateLock(m_stateMutex);
                target = m_targets->nextUnheld(screen.monitorId, heldBuffersLocked(screen.monitorId));
            }
            // The reserve exportCurrentFrame() keeps makes this unreachable; if it is reached, that
            // screen skips this picture rather than have it drawn under a reader. Nothing is counted or
            // logged: deferredRenders counts renders owed, and this monitor owes none -- the render
            // path reports the same broken reserve the moment anything posts this monitor.
            if (target == nullptr) continue;
            anyTarget = true;
            // Checked and drawn under one acquisition, as a render's commit is: a request landing
            // in between must not see this wallpaper's picture published after it.
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            const auto it = m_monitors.find(screen.monitorId);
            // Asked again with a fresh reading, since the decode above may have crossed the moment
            // this monitor stopped being watched.
            if (it == m_monitors.end() || playingSeqLocked(screen.monitorId, screen.wallpaperSeq) != screen.playing) {
                if (it != m_monitors.end()) it->second.cleanPlay.lastShown.reset();
                continue;
            }
            const Placement drawnWith = placement(it->second.properties);
            session.pipeline->draw(*m_targets, *target, drawnWith);
            const uint64_t generation = commitFrameLocked(it->second, *target, drawnWith);
            firstPicture = noteFirstPictureLocked(it->second, *session.pipeline) || firstPicture;
            if (delivered) {
                m_health.gpu = std::move(*delivered);
                delivered.reset();
            }
            // A picture shown is playback working, so the reopens start again from here: what the
            // budget bounds is failures with nothing shown between them.
            playbackBudgetLocked(it->second) = {it->second.wallpaperSeq};
            if (creditCleanPlayLocked(it->second, now, onTime)) playedClean.add(screen.monitorId);
            for (Session::Member& member : session.members) {
                if (member.monitorId == screen.monitorId) member.shown = session.pipeline->shownPosition();
            }
            round.shown.push_back(ClockRound::Shown{screen.monitorId, generation});
            shownNow.set(static_cast<size_t>(screen.monitorId));
            drew = true;
        }
        drawing.reset();
        if (firstPicture) m_processorNotice();
        // No screen had a free image: the picture waits one interval. `now`, not nothing, when every
        // screen stopped playing meanwhile: a session that stops here has nothing else scheduled to
        // start its idle countdown.
        if (!anyTarget) return now + intervalAtSpeed(timing, speed);
        if (!drew) return now;
        // Outside the state lock: it writes to the state directory.
        playedClean.save();
        if (pace.playAtDraw && pace.playAtDraw->restart) {
            session.clock = Session::OnScreen{now, now};
        } else {
            markShown(session, now, speed);
        }
        if (pace.playAtDraw && session.audio) {
            session.audio->play({.from = pace.playAtDraw->from,
                                 .at = std::get<Session::OnScreen>(session.clock).timeline,
                                 .next = session.passStart()});
        }
        // The next picture is decoded at once, so its time is known before it is due.
        return now;
    } catch (const std::exception&) {
        const RenderFailure failure = classifyFailure();
        const bool atPosition = std::holds_alternative<Session::CatchingUp>(session.clock);
        // A failed device is every screen's.
        std::bitset<kMaxMonitors> failing;
        for (const Screen& screen : screens) {
            const bool hit = failure.gpuFault ? true
                             : drawing        ? screen.monitorId == *drawing
                                              : screen.motion != Motion::Stopped &&
                                                    !shownNow.test(static_cast<size_t>(screen.monitorId));
            if (hit) failing.set(static_cast<size_t>(screen.monitorId));
        }

        // The session goes before anything that can throw: a pipeline that threw is not usable, and
        // a failure this cannot finish reporting must not leave one to be drawn with again.
        const std::vector<Session::Member> members = closeFailedVideoSessionLocked(sessionId, failure, failing);
        const auto named = std::find_if(members.begin(), members.end(), [&](const Session::Member& m) {
            return failing.test(static_cast<size_t>(m.monitorId));
        });

        // The pictures on screen stay, nothing is recorded, and the render reopens the file.
        if (atPosition && named != members.end() && givesUpPosition(named->monitorId, failure)) {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            for (const Session::Member& member : members) {
                if (!failing.test(static_cast<size_t>(member.monitorId))) continue;
                const auto it = m_monitors.find(member.monitorId);
                if (it != m_monitors.end() && it->second.wallpaperSeq == member.wallpaperSeq) {
                    round.retry.push_back(member.monitorId);
                    ++it->second.requestSeq;
                }
            }
            return std::nullopt;
        }

        if (failure.gpuFault) recordHealth(&DaemonHealth::gpu, HealthStatus::Fail, failure.error);

        // Recorded whenever a failing monitor still holds this wallpaper, whether or not a render is
        // owed, and the monitor is left owing one while the budget lasts: nothing else would ever open
        // the file again, and a frame dropped with no render owed is a screen blank until the user
        // acts. The render starts the file from the beginning -- a pipeline that threw cannot go on --
        // so a file that always fails at the same picture would reopen for ever without the budget.
        // Spent, the error stands as the monitor's answer.
        //
        // Never after a GPU fault: rendering again on a device that has just stopped answering is
        // worse than stopping, and the recorded gpu health is what says so.
        std::bitset<kMaxMonitors> failed;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            for (const Session::Member& member : members) {
                if (!failing.test(static_cast<size_t>(member.monitorId))) continue;
                const auto it = m_monitors.find(member.monitorId);
                if (it == m_monitors.end() || it->second.wallpaperSeq != member.wallpaperSeq) continue;
                recordFailureLocked(it->second, failure.error, failure.fault());
                failed.set(static_cast<size_t>(member.monitorId));
                if (!failure.gpuFault && playbackBudgetLocked(it->second).spend(failure.fault())) {
                    ++it->second.requestSeq;
                    round.retry.push_back(member.monitorId);
                }
            }
        }
        // A picture this round committed and a GPU fault then took is not announced. Allocates nothing.
        std::erase_if(round.shown, [&](const ClockRound::Shown& s) { return failed.test(static_cast<size_t>(s.monitorId)); });
        for (const Session::Member& member : members) {
            if (!failed.test(static_cast<size_t>(member.monitorId))) continue;
            std::fprintf(stderr, "wallpaperx-daemon: monitor %d stopped playing: %s\n", member.monitorId,
                         sanitizeForLog(failure.error, 1024).c_str());
            releaseTarget(member.monitorId);
        }
        return std::nullopt;
    }
}

RenderOutcome WallpaperManager::renderPending(int monitorId, OtherWork* other) {
    // Bounds how long a stream of size changes, each landing mid-draw, can hold the worker. Past it
    // the monitor goes without a frame until the newest request's own post runs.
    constexpr int kAttemptsAfterRebuild = 3;

    std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
    const PictureReportAtExit report{*this};
    bool rebuilt = false;
    for (int attempt = 0;; ++attempt) {
        const RenderPass pass = renderPassLocked(monitorId, rebuilt, other);
        // An attempt overtaken after the images were replaced has already thrown away the frame.
        // So the newer request is drawn now, still under the GPU lock, before any export can see
        // the gap -- rather than after whatever else is queued ahead of its own post.
        if (!pass.superseded || !rebuilt || attempt + 1 >= kAttemptsAfterRebuild) return pass.outcome;
    }
}

WallpaperManager::RenderPass WallpaperManager::renderPassLocked(int monitorId, bool& rebuilt, OtherWork* other) {

    std::string type;
    std::string path;
    uint64_t seq = 0;
    // Which wallpaper this pass is for, as against which render: a re-post for a new size shares
    // the wallpaper of the pass before it and so shares its decode session.
    uint64_t wallpaperSeq = 0;
    // Read with the sequence number: every change to it bumps that number, so a commit that finds
    // the sequence unmoved was drawn at the size still in force.
    OutputSize size;
    // With it: a scene is built for this layout and its view prepared for it, so a pass that builds
    // one draws first at the size its canvases were made for.
    Placement laid;
    // With it too, for a scene: a change of it overtakes this pass where it shows.
    PostProcessing postProcessing = kDefaultPostProcessing;
    // A client's apply of a scene whose restart is owed, and its values.
    std::optional<MonitorState::RestartOwed> restart;
    WallpaperProperties restartWith;
    std::string output;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        auto it = m_monitors.find(monitorId);
        if (it == m_monitors.end()) {
            return {};  // the request was never recorded; nothing to do
        }
        // Already been through a pass for this exact request. The worker's queue can
        // legitimately name a monitor twice -- a request landing after the monitor was
        // dequeued but before this snapshot re-queues it, since the coalescing set no
        // longer holds it -- and rendering the same request again would duplicate the
        // frame, the generation number and the FrameReady.
        if (it->second.servicedSeq == it->second.requestSeq) {
            return {};
        }
        // Left owing: settleStopLocked() posts it when the stop ends.
        if (m_stop.inForce()) return {};
        // Re-posted for some other reason -- an import-modifier report, a freed image -- but
        // still the request the last run died applying. Serviced without being decoded.
        if (it->second.quarantined) {
            it->second.servicedSeq = it->second.requestSeq;
            return {};
        }
        type = it->second.type;
        path = it->second.path;
        seq = it->second.requestSeq;
        wallpaperSeq = it->second.wallpaperSeq;
        size = targetSizeLocked(monitorId);
        laid = placement(it->second.properties);
        postProcessing = postProcessingLocked();
        std::optional<MonitorState::RestartOwed>& owed = it->second.restartOwed;
        if (owed && (owed->wallpaperSeq != wallpaperSeq || drawableType(type) != Drawable::Scene)) owed.reset();
        if (owed) {
            restart = owed;
            restartWith = it->second.properties;
        }
        output = screenNameLocked(monitorId);
    }

    const std::optional<Drawable> kind = drawableType(type);
    dropStaleVideoSessionLocked(monitorId, kind, wallpaperSeq);
    dropStaleSceneSessionLocked(monitorId, kind, wallpaperSeq);
    restartForgottenScenesLocked();
    dropStaleKeptStillLocked(monitorId, kind, wallpaperSeq);
    // Before the read, so a write landing during it -- cp truncates, then writes -- leaves the path
    // naming other bytes than a failure recorded.
    const std::optional<FileIdentity> stillFile = kind == Drawable::Still ? fileIdentityOf(path) : std::nullopt;
    if (!kind) {
        // Recorded only; nothing here draws a shader yet. Release the target --
        // nothing will read it again, and holding a full-size image per monitor for a
        // wallpaper type this build cannot draw is memory kept for no one.
        releaseTarget(monitorId);
        // A record left by a build that could draw this type would otherwise wait here for the
        // next build that can, and refuse a wallpaper this request has since replaced.
        removeCrashRecord(m_config.stateDir, monitorId);

        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        auto it = m_monitors.find(monitorId);
        if (it != m_monitors.end() && it->second.requestSeq == seq) {
            it->second.servicedSeq = seq;
            // Deliberately does NOT write lastError: that field means the request failed,
            // and this one was accepted exactly as asked. Writing it made frontends paint
            // a broken-image state on a wallpaper the daemon had accepted. GetStatus's
            // separate `unsupported` key carries this instead.
        }
        return {};
    }

    PassBreaks breaks(*this, other, monitorId, wallpaperSeq);

    // The restart is the apply's first attempt's to do: once that is done, or has failed, a later pass for this
    // wallpaper -- a retry, a new size or layout -- starts nothing over. A deferred pass, and one held back by a
    // stop, leave it to the same request's next pass.
    const auto restartSettled = [&] {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(monitorId);
        if (it != m_monitors.end() && it->second.restartOwed && it->second.restartOwed->wallpaperSeq == restart->wallpaperSeq) {
            it->second.restartOwed.reset();
        }
    };

    // Everything expensive happens here, outside m_stateMutex: decoding the image,
    // uploading the texture, building the pipeline, creating the target. None of it
    // touches the offscreen image's contents.
    std::optional<RenderFailure> failure;
    bool deferred = false;
    // What names this pass's video to the fatal-signal handler when the work it does on a session
    // is not covered by `applying`: this monitor and the path, whichever screen the session is first for.
    std::string passBlame;
    // On disk while a still's renderer is built, and from the choice of target through the submit
    // and the teardowns after it -- the spans in which the file's content is what runs -- so a
    // start after a fatal signal in any of them refuses this wallpaper. A video's open carries
    // videoSessionLocked()'s own, and a catch-up `passBlame`. Not around ensureGpu() or the
    // images: a driver that dies creating those would be blamed on whichever picture happened to be
    // first, so a pass failing there frees its renderer with no record on disk.
    //
    // Declared before the renderer so a return that skips the teardown below still frees it first.
    std::optional<ApplyingRecord> applying;

    // What draws, one per type. The still's renderer is this pass's own; a video's session
    // outlives the pass, and this only points at the one m_videoSessions holds.
    std::optional<StaticRenderer> still;
    VideoSession* clip = nullptr;
    // The clip's pipeline threw, so the session is unusable for every screen in it; any other
    // failure of this pass costs this screen its place in the session and no more.
    bool clipBroken = false;
    // A scene's session outlives the pass as a video's does. `sceneBroken`: its draw threw, so it
    // is unusable for every screen in it.
    SceneSession* scene = nullptr;
    bool sceneBroken = false;
    // SceneStatus::settingsNotApplied for this pass.
    std::string sceneNotApplied;
    MonitorState::SceneBuilt sceneBuilt;
    // sceneBuilt has the screen's sentence and the note on its pictures; else, for want of memory, neither.
    bool sceneSaid = false;
    // The layout this pass has built the scene's view of its target for.
    std::optional<Placement> sceneViewFor;
    // The moment of the scene this pass prepares and draws: one, as its text is laid out when prepared.
    SteadyTime sceneAt{};
    // The clip is catching up to the picture this monitor already shows, in images this pass keeps:
    // there is nothing to draw, and the clock shows the picture once it is reached.
    bool keepsFrame = false;
    const OffscreenTarget* target = nullptr;
    try {
        ensureGpu();
        // Before the target is acquired, so a set reported since the last render rebuilds the
        // image rather than being applied to one already allocated against the old one.
        applyImportModifiersLocked();

        // A pass that cannot draw anywhere is refused before the decode, so it costs nothing.
        // Only images that are kept can all be held: a rebuild clears every hold, and what
        // settleStopLocked() left is added to below.
        if (targetsSized(monitorId, size) && m_targets->depth(monitorId) > 1) {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            deferred = m_targets->nextUnheld(monitorId, heldBuffersLocked(monitorId)) == nullptr;
        }

        // No video is given back for them: `clip` may be the session an eviction would choose.
        const auto ensureImages = [&] {
            retryOnShortageLocked(Relief::KeptStillsThenIdleScene, [&] {
                if (ensureTargets(monitorId, size)) rebuilt = true;
            });
        };
        if (!deferred) {
            // Whatever is drawn is ready before the images are rebuilt, so a redraw at a new size
            // goes without a frame for the draw only, not for the decode or the upload. The render
            // pass belongs to the manager, not to this monitor's images, and the draw takes its
            // extent from the target.
            //
            // The still's renderer is this pass's alone; only its decoded image is kept, for a
            // redraw at another layout or size. render() does not wait, so what keeps either from
            // being destroyed out from under the GPU is its own destructor, which waits for the
            // device to go idle.
            if (*kind == Drawable::Still) {
                // Out of the map while it is in use, so a failure below leaves nothing kept.
                std::shared_ptr<const StillImage> image;
                if (const auto kept = m_keptStills.find(monitorId); kept != m_keptStills.end()) {
                    image = std::move(kept->second.image);
                    m_keptStills.erase(kept);
                }
                // The record is the attempt's own, so it is off disk while the images are made, for
                // ensureGpu()'s reason: their size is the screen's, and a driver dying on it is not
                // this picture's doing.
                retryOnShortageLocked(Relief::KeptStillsThenIdleSession, [&] {
                    const ApplyingRecord building(m_config.stateDir, monitorId, type, path);
                    image = StillImage::load(*m_device, path, std::move(image), breaks);
                    still.emplace(*m_device, m_targets->renderPass(), image, m_resolvedShaderDir);
                });
                // Losing the copy costs the next redraw a decode, not this one its frame.
                try {
                    m_keptStills.insert_or_assign(
                        monitorId, KeptStill{wallpaperSeq, std::move(image),
                                             std::chrono::steady_clock::now() + m_config.stillKeptFor});
                } catch (const std::bad_alloc&) {
                }
            } else if (*kind == Drawable::Scene) {
                if (restart) {
                    restartAppliedSceneLocked(monitorId, path, restartWith, restart->requested, breaks);
                    restartSettled();
                }
                // Building one carries its own record and its own relief of a shortage, as a video's
                // open does.
                scene = &sceneSessionLocked(monitorId, path, wallpaperSeq, {size, laid, output}, sceneNotApplied, breaks);
                // Not one to give back for memory while this pass draws with it.
                scene->idleSince.reset();
            } else {
                bool playsOn = false;
                {
                    std::lock_guard<std::mutex> stateLock(m_stateMutex);
                    const auto it = m_monitors.find(monitorId);
                    playsOn = it != m_monitors.end() && !pausedLocked(monitorId) && watchedLocked(monitorId, it->second);
                }
                passBlame = playingBlameLine(monitorId, path);
                clip = &videoSessionLocked(monitorId, path, wallpaperSeq, !playsOn);
                // The pipeline holds a picture other than the one on this screen: the one after it,
                // or one another screen has moved on to. It is drawn -- early, when it is this screen's
                // next -- unless this screen is stopped and so is every other: then it leaves for a
                // session reopened at its own picture, as a released session would be, and the
                // catch-up below decodes that picture again. A stopped screen beside a playing one
                // jumps to the others' picture instead: reopening would stall them for the catch-up.
                // A screen that left is folded back into the others' session once one of them moves.
                const auto own = std::find_if(clip->members.begin(), clip->members.end(),
                                              [monitorId](const VideoSession::Member& m) { return m.monitorId == monitorId; });
                const bool elsewhere =
                    own->shown && (std::holds_alternative<VideoSession::Waiting>(clip->clock) ||
                                   (std::holds_alternative<VideoSession::OnScreen>(clip->clock) &&
                                    clip->pipeline->shownPosition() != own->shown));
                if (elsewhere && !playsOn) {
                    bool othersPlay = false;
                    {
                        std::lock_guard<std::mutex> stateLock(m_stateMutex);
                        othersPlay = std::any_of(clip->members.begin(), clip->members.end(),
                                                 [&](const VideoSession::Member& m) {
                                                     return m.monitorId != monitorId &&
                                                            motionLocked(m.monitorId, m.wallpaperSeq) != Motion::Stopped;
                                                 });
                    }
                    if (!othersPlay) {
                        leaveVideoSessionLocked(monitorId, true);
                        clip = &videoSessionLocked(monitorId, path, wallpaperSeq, true);
                    }
                }
                if (std::holds_alternative<VideoSession::CatchingUp>(clip->clock)) {
                    // While the GPU lock is held, only a new request can drop the frame once the images are
                    // ensured, and that supersedes this pass, so a frame found here is the one in place at the commit.
                    if (targetsSized(monitorId, size)) {
                        ensureImages();
                        std::lock_guard<std::mutex> stateLock(m_stateMutex);
                        const auto it = m_monitors.find(monitorId);
                        keepsFrame = it != m_monitors.end() && it->second.hasFrame &&
                                     it->second.wallpaperSeq == wallpaperSeq &&
                                     it->second.shownPlacement == placement(it->second.properties);
                    }
                    if (!keepsFrame) {
                        clip = &caughtUpSessionLocked(monitorId, *clip, path, wallpaperSeq, !playsOn, passBlame);
                    }
                }
            }

            ensureImages();
            if (!keepsFrame) {
                // Nothing can claim an image between here and the submit: a hand-over needs
                // m_gpuMutex, which this pass holds, and a release only ever frees one.
                {
                    std::lock_guard<std::mutex> stateLock(m_stateMutex);
                    target = m_targets->nextUnheld(monitorId, heldBuffersLocked(monitorId));
                }
                deferred = target == nullptr;
                if (!deferred) {
                    applying.emplace(m_config.stateDir, monitorId, type, path);
                    // A picture the clock decoded and has not converted, so the draw below is a blit. A
                    // shortage leaves the pipeline as it was -- retryOnShortageLocked() relies on that --
                    // so it costs this screen alone.
                    if (clip != nullptr) {
                        try {
                            retryOnShortageLocked(Relief::KeptStills, [&] { clip->pipeline->convert(); });
                        } catch (const ResourceExhausted&) {
                            throw;
                        } catch (...) {
                            clipBroken = true;
                            throw;
                        }
                    }
                    // What the scene's renderer keeps for this screen's size, built here so that a
                    // shortage can be relieved and costs this screen alone, and so that the commit,
                    // which holds the state lock and lays out afresh, finds it there.
                    if (scene != nullptr) {
                        // Past what relief frees, drawn with the canvases as they are; a shortage that
                        // leaves nothing to draw with throws again.
                        sceneAt = std::chrono::steady_clock::now();
                        scene->scriptsRan = sceneAt;
                        scene->renderer->setMedia(mediaToTellLocked());
                        if (scene->renderer->takesSound()) scene->renderer->setSound(soundToTellLocked(sceneAt));
                        runSceneScriptsLocked(*scene, sceneAt);
                        const OutputSize drawnAt{target->width, target->height};
                        try {
                            retryOnShortageLocked(Relief::KeptStillsThenIdleScene, [&] {
                                prepareSceneViewLocked(*scene, drawnAt, laid, sceneAt, postProcessing,
                                                       we::CanvasShortfall::Throw);
                            });
                        } catch (const ResourceExhausted&) {
                            prepareSceneViewLocked(*scene, drawnAt, laid, sceneAt, postProcessing,
                                                   we::CanvasShortfall::DrawSmaller);
                        } catch (const std::bad_alloc&) {
                            prepareSceneViewLocked(*scene, drawnAt, laid, sceneAt, postProcessing,
                                                   we::CanvasShortfall::DrawSmaller);
                        }
                        sceneViewFor = laid;
                        // With the text laid out, which the report names the fonts of.
                        if (scene->statusOwed || scene->renderer->textShort()) {
                            std::lock_guard<std::mutex> stateLock(m_stateMutex);
                            settleSceneStatusLocked(*scene);
                        }
                        // Copied here, so recording it at the commit cannot throw.
                        sceneBuilt = MonitorState::SceneBuilt{wallpaperSeq, scene->status, scene->renderer->glowKind(),
                                                              scene->renderer->texturesUnder(), scene->opened, {}, {}};
                        if (const we::SceneScripts* scripts = scene->renderer->scripts()) sceneBuilt.storage = scripts->storage();
                        sceneBuilt.status.settingsNotApplied = std::move(sceneNotApplied);
                        try {
                            std::string partly = scene->partlySupported();
                            sceneBuilt.status.picturesNotCompressed = scene->copiesNote();
                            const SceneSession::Member& self = *scene->member(monitorId);
                            if (const std::string_view note = self.keptPicturesNote(); !note.empty()) sceneBuilt.status.picturesNotShown = note;
                            sceneBuilt.chosen = scene->chosenOn(self);
                            sceneBuilt.status.partlySupported = std::move(partly);
                            sceneSaid = true;
                        } catch (const std::exception&) {
                            // Said with a later frame, as settleSceneStatusLocked() does.
                            scene->statusOwed = true;
                        }
                    }
                }
            }
        }
    } catch (const BuildAbandoned& abandoned) {
        // Only a build gives way, so this pass has published nothing, replaced no image and left nothing
        // of its own behind; what the screen was in or showed is the next pass's to drop.
        const bool replaced = abandoned.why == BuildAbandoned::Why::Replaced;
        const char* why = replaced                                        ? "another wallpaper was set"
                          : abandoned.why == BuildAbandoned::Why::Stopped ? "the wallpapers are stopped"
                                                                          : "the daemon is stopping";
        std::printf("wallpaperx-daemon: monitor %d %s given up while it was built: %s, item %s\n", monitorId, type.c_str(),
                    why, sanitizeForLog(path).c_str());
        std::fflush(stdout);
        return RenderPass{{}, replaced};
    } catch (const SceneStands& stands) {
        // The frame stays, and the request owed: whatever next has this screen drawn builds the scene.
        const std::string why = sanitizeForLog(std::string("This screen's picture stands still for now, because its scene could not be built again: ") + stands.what(),
                                               1024, LogFraming::Bare);
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        const auto it = m_monitors.find(monitorId);
        if (it == m_monitors.end() || it->second.wallpaperSeq != wallpaperSeq) return RenderPass{{}, true};
        std::string& told = it->second.sceneBuilt.status.picturesNotShown;
        if (told != why) {
            std::fprintf(stderr, "wallpaperx-daemon: monitor %d: %s\n", monitorId, why.c_str());
            m_pictureReportOwed = true;
            told = why;
        }
        return RenderPass{{}, it->second.requestSeq != seq};
    } catch (const std::exception&) {
        failure = classifyFailure();
        clipBroken = clipBroken || failure->gpuFault;
        sceneBroken = sceneBroken || failure->gpuFault;
        if (failure->gpuFault) recordHealth(&DaemonHealth::gpu, HealthStatus::Fail, failure->error);
    }

    // A failed pass takes its screen out of the session; a broken pipeline closes it for every screen.
    const auto dropFailedClip = [&] {
        if (clipBroken) {
            std::bitset<kMaxMonitors> self;
            self.set(static_cast<size_t>(monitorId));
            closeFailedVideoSessionLocked(videoSessionOfLocked(monitorId).id, *failure, self, &passBlame);
        } else {
            leaveVideoSessionLocked(monitorId, false);
        }
    };
    // Under this pass's record only when the file is what failed, for closeFailedVideoSessionLocked()'s
    // reason. The kept image goes first, so it is freed with the renderer. Runs before the commit for
    // a failure found there, and again after it, where only a draw's failure leaves anything to do.
    // The same for a scene: this screen leaves, and a renderer whose draw threw goes for every screen,
    // the others keeping their pictures unless the device is what failed.
    const auto dropFailedScene = [&] {
        if (sceneBroken) {
            std::bitset<kMaxMonitors> self;
            self.set(static_cast<size_t>(monitorId));
            closeFailedSceneSessionLocked(sceneSessionOfLocked(monitorId).id, *failure, self);
        } else {
            leaveSceneSessionLocked(monitorId, SceneGivenBack::Failed);
        }
    };
    const auto tearDownFailed = [&] {
        if (failure->fault() != Fault::File) applying.reset();
        m_keptStills.erase(monitorId);
        still.reset();
        dropFailedClip();
        dropFailedScene();
    };

    if (deferred) {
        // Every image on this monitor is in a consumer's hands, which exportCurrentFrame()'s
        // reserve is there to prevent: it admits and records a hand-over in one acquisition, so
        // no recorded claim ever covers the ring. Kept as the backstop because deferring is the
        // only alternative to drawing into an image a consumer is reading, and because
        // deferredRenders is then a report on that invariant rather than a routine count.
        // The request is left outstanding rather than waited on with the GPU lock held --
        // whatever frees an image re-posts this monitor, and until then GetStatus reports the
        // render as still owed.
        uint32_t refusals = 0;
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            auto it = m_monitors.find(monitorId);
            if (it == m_monitors.end() || it->second.requestSeq != seq) return RenderPass{{}, true};
            refusals = ++it->second.deferredRenders;
        }
        // Once per episode: a producer drawing at display rate would otherwise write a line per
        // frame; the running count is in GetStatus for anyone who wants the rest.
        if (refusals == 1) {
            std::fprintf(stderr,
                         "wallpaperx-daemon: monitor %d has no free image -- all %zu are being read, so this "
                         "render waits for a consumer to release one\n",
                         monitorId, m_targets->depth(monitorId));
        }
        return {};
    }
    if (restart) restartSettled();

    // Here, not only after the commit block, which an overtaken pass returns from inside: the newer
    // pass must not draw on a device this failure may have lost, nor reuse what it kept.
    if (failure) tearDownFailed();

    bool committed = false;
    bool firstPicture = false;
    uint64_t generation = 0;
    {
        // Held across the submit deliberately: the submit is what makes this image the
        // monitor's published frame, and a newer request landing between the check and the
        // submit would publish the older wallpaper with nothing on the wire to say so.
        // Atomic check-and-submit makes it "published, or never touched".
        //
        // Bounded by one submit -- a fullscreen quad, or the blit that shows a picture decoded
        // above; decode, upload and pipeline creation are all above, unlocked -- so GetStatus
        // waits on a draw, never on a decode.
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        auto it = m_monitors.find(monitorId);
        // A pass overtaken only by layout changes still draws: it lays out at the commit, so it shows
        // the newest one, and a dragged position control is not left discarding every pass.
        const bool current = it != m_monitors.end() &&
                             (it->second.requestSeq == seq ||
                              (!failure && !keepsFrame && relaidOnlySince(it->second, seq)));
        if (!current) {
            // Superseded. Nothing has been submitted, so kept images still hold exactly what the
            // consumer was last told about; replaced ones hold nothing, and renderPending() draws
            // the newer request at once. Leave servicedSeq alone so the newer request's own pass
            // is not mistaken for one already done.
            return RenderPass{{}, true};
        }

        const Placement drawnWith = placement(it->second.properties);
        if (!failure && !keepsFrame) {
            try {
                // One of the two is always set here: every path that leaves both unset sets
                // `failure`, which the guard above excludes.
                if (*kind == Drawable::Still) {
                    still->place(drawnWith);
                    m_targets->render(*still, *target);
                } else if (*kind == Drawable::Scene) {
                    // Built above unless the layout has changed since; a failure here is still this
                    // screen's alone, and no relief runs under the state lock.
                    if (sceneViewFor != drawnWith) {
                        prepareSceneViewLocked(*scene, {target->width, target->height}, drawnWith, sceneAt, postProcessing,
                                               we::CanvasShortfall::DrawSmaller);
                    }
                    sceneBroken = true;
                    drawSceneLocked(*scene, monitorId, *target, drawnWith, sceneAt, sceneAt);
                    sceneBroken = false;
                } else {
                    clipBroken = true;
                    clip->pipeline->draw(*m_targets, *target, drawnWith);
                    clipBroken = false;
                    // The others in a shared session see this picture when their schedule reaches it.
                    if (clip->members.size() == 1) {
                        markShown(*clip, std::chrono::steady_clock::now(), playbackSpeed(it->second.properties));
                    }
                    for (VideoSession::Member& member : clip->members) {
                        if (member.monitorId == monitorId) member.shown = clip->pipeline->shownPosition();
                    }
                }
            } catch (const std::exception&) {
                // m_stateMutex is held here, so the locked recorder: the same sorting, one lock in.
                failure = classifyFailure();
                clipBroken = clipBroken || failure->gpuFault;
                sceneBroken = sceneBroken || failure->gpuFault;
                if (failure->gpuFault) recordHealthLocked(&DaemonHealth::gpu, HealthStatus::Fail, failure->error);
            }
        }

        // Marked for every outcome, not just success: a failed render must not be
        // retried by a duplicate queue entry either, or a broken image file would be
        // decoded again for every spurious post.
        it->second.servicedSeq = it->second.requestSeq;

        if (failure) {
            recordFailureLocked(it->second, failure->error, failure->fault(), stillFile);
        } else if (!keepsFrame) {
            committed = true;
            generation = commitFrameLocked(it->second, *target, drawnWith);
            if (*kind == Drawable::Clip) firstPicture = noteFirstPictureLocked(it->second, *clip->pipeline);
            if (*kind == Drawable::Scene) {
                // What GetStatus reports as "scene": nothing until this wallpaper's first build.
                MonitorState::SceneBuilt& was = it->second.sceneBuilt;
                // Out of both while they are compared, as moving them takes no memory.
                std::string partly, pictures;
                if (!sceneSaid && was.forSeq == wallpaperSeq) {
                    partly.swap(was.status.partlySupported);
                    pictures.swap(was.status.picturesNotCompressed);
                }
                // With what its scripts keep in another store, whether that is saved may differ too, which no writer tells.
                if (was.forSeq != wallpaperSeq || !was.status.saysAs(sceneBuilt.status) ||
                    was.storage.unsaved() != sceneBuilt.storage.unsaved()) {
                    m_pictureReportOwed = true;
                }
                was = std::move(sceneBuilt);
                if (!sceneSaid) {
                    was.status.partlySupported.swap(partly);
                    was.status.picturesNotCompressed.swap(pictures);
                }
                it->second.sceneLeftAt.reset();
            }
            // A render asked for and delivered is the GPU working, so it clears a failure an
            // earlier one recorded, with the detail ensureGpu() records. Here and not in the
            // commit helper: a video's pictures commit many times a second, unasked, which would
            // wipe a fault recorded for another monitor before anyone could read it.
            recordHealthLocked(&DaemonHealth::gpu, HealthStatus::Ok,
                               m_gpuStatus.name + " (" + m_gpuStatus.descriptorTier + ")");
        }
    }
    // Outside the state lock: freeing a texture waits for the GPU, and an unlink on a stalled
    // filesystem must not hold up GetStatus. A failed pass keeps nothing, and a draw that threw
    // leaves its pipeline unusable.
    if (failure) tearDownFailed();
    still.reset();
    // Outside the state lock: freeing what a size or placement no longer used had built may wait
    // for the GPU.
    if (!failure && scene != nullptr && committed) keepSceneViewsLocked(*scene);
    applying.reset();
    if (firstPicture) m_processorNotice();

    if (failure) {
        // Outside the state lock: destroying a target waits for device idle, which has
        // no business blocking GetStatus. A monitor whose render failed keeps no frame,
        // so its target has no reader, and freeing it means a retry starts clean.
        releaseTarget(monitorId);
        return {};
    }

    return RenderPass{RenderOutcome{committed, generation}, false};
}

FrameHandle WallpaperManager::exportHandle(const OffscreenTarget& target, AcquireTimeline* timeline,
                                           bool sendMemory) {
    FrameHandle handle;
    try {
        handle.frame = sendMemory ? wallpaperx::exportFrame(*m_device, target)
                                  : wallpaperx::describeFrame(*m_device, target);
        try {
            if (timeline != nullptr) {
                handle.acquireValue = timeline->signal(target);
            } else {
                handle.acquireFd = wallpaperx::exportFrameAcquireFd(*m_device, target);
            }
        } catch (...) {
            // The memory descriptor is already open and nothing else will close it. A frame with
            // no acquire beside it is not offered: the consumer would read unowned memory while
            // this daemon reported a mode saying it had been handed the acquire.
            if (handle.frame.fd >= 0) close(handle.frame.fd);
            throw;
        }
    } catch (const GpuFailure& e) {
        recordHealth(&DaemonHealth::gpu, HealthStatus::Fail, e.what());
        throw;
    }
    return handle;
}

bool WallpaperManager::reportConsumer(std::vector<ConsumerReport>& reports, const std::string& client, Repeat repeat,
                                      SteadyTime now, std::chrono::steady_clock::duration interval) {
    const auto seen = std::find_if(reports.begin(), reports.end(),
                                   [&client](const ConsumerReport& report) { return report.client == client; });
    if (seen != reports.end()) {
        seen->heard = now;
        if (repeat == Repeat::Once || now - seen->logged < interval) return false;
        seen->logged = now;
        return true;
    }
    if (reports.size() < kMaxHoldersPerMonitor) {
        reports.push_back(ConsumerReport{client, now, now});
        return true;
    }
    // Nothing is said for a consumer that cannot be recorded: reporting one would be a line for
    // every one of its hand-overs, which is what more consumers than slots taking turns on one
    // monitor produces. A slot whose holder has gone quiet for a whole interval goes to it instead.
    const auto quietest =
        std::min_element(reports.begin(), reports.end(),
                         [](const ConsumerReport& a, const ConsumerReport& b) { return a.heard < b.heard; });
    if (now - quietest->heard < interval) return false;
    *quietest = ConsumerReport{client, now, now};
    return true;
}

void WallpaperManager::requireKnownBuffers(const std::vector<uint64_t>& knownBuffers) {
    if (knownBuffers.size() > kMaxKnownBuffers) {
        throw InvalidRequest("at most " + std::to_string(kMaxKnownBuffers) + " known buffer ids, got " +
                             std::to_string(knownBuffers.size()));
    }
}

FrameExport WallpaperManager::exportCurrentFrame(int monitorId, const std::string& client, bool onTimeline,
                                                 const std::vector<uint64_t>& knownBuffers, std::vector<int>& toRender,
                                                 std::vector<FrameAvailable>* announce) {
    requireValidMonitorId(monitorId);
    requireKnownBuffers(knownBuffers);

    ClockWakeAtExit wake{*this};
    std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
    // Here as well as at registration, so a consumer that left is freed by the next picture anyone
    // asks for rather than only by the next consumer to register.
    reapDepartedTimelinesLocked();

    FrameExport out;
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        if (!client.empty()) m_askedForPictures[client].set(static_cast<size_t>(monitorId));
        auto it = m_monitors.find(monitorId);
        if (it == m_monitors.end()) {
            out.reason = NoFrameReason::NeverRequested;
            return out;
        }
        if (!it->second.hasFrame) {
            // Decided under the lock so the answer cannot be overtaken between reading
            // "no frame" and reading why.
            //
            // Type first, independently of lastError: it is true from the instant the request
            // is recorded, so keying on the worker's progress would answer "not yet" for a
            // window and "never" afterwards for one unchanged request.
            if (!isRenderableType(it->second.type)) {
                out.reason = NoFrameReason::Unsupported;
                out.type = it->second.type;
                return out;
            }
            if (!it->second.lastError.empty()) {
                out.reason = NoFrameReason::RenderFailed;
                out.lastError = it->second.lastError;
            } else if (m_stop.inForce()) {
                out.reason = NoFrameReason::Stopped;
            } else {
                out.reason = NoFrameReason::NotRendered;
            }
            return out;
        }
        generation = it->second.generation;
    }

    // A request can land between releasing m_stateMutex and exporting, which clears
    // hasFrame. That is deliberately not re-checked: what goes out is the last frame
    // actually rendered, labelled with its true generation. The consumer learns about
    // the newer one from FrameReady and re-fetches -- which is what the generation
    // counter exists for.

    // hasFrame is only ever set by a completed render, which creates the target first,
    // so the two cannot disagree -- but the export path is the one place a stale flag
    // would turn into a std::out_of_range from get() rather than a clean DBus error.
    if (!m_targets || !m_targets->has(monitorId)) {
        throw std::runtime_error("monitor " + std::to_string(monitorId) +
                                 " is marked as rendered but has no offscreen target");
    }

    // Before `target` is taken, which this may move.
    const bool roomForClient = client.empty() || deepenRingLocked(monitorId, client);
    // The clock tries again for it.
    wake.owed = !roomForClient;
    const OffscreenTarget& target = m_targets->get(monitorId);

    // What this reply will carry, decided before admission because that is what it is charged.
    // The memory stays home only beside an acquire: without one the caller has nothing telling
    // its driver the import it kept now holds another picture, and would have to draw it stale.
    AcquireTimeline* timeline = onTimeline && !client.empty() ? liveAcquireTimeline(client) : nullptr;
    const bool sendsAcquireFd = timeline == nullptr && m_device->info().hasExternalSemaphoreFd;
    const bool carriesAcquire = timeline != nullptr || sendsAcquireFd;
    const bool sendMemory =
        !carriesAcquire || std::find(knownBuffers.begin(), knownBuffers.end(), target.bufferId) == knownBuffers.end();
    const uint32_t descriptors = (sendMemory ? 1u : 0u) + (sendsAcquireFd ? 1u : 0u);

    // One image stays out of consumers' hands so a render always has somewhere to draw. Asked
    // of nextUnheld(), which is the same question the render itself asks, so the two cannot
    // come to different answers about what is free. Only a named caller is charged with a
    // claim, so only a named caller can be refused one. Not where settleStopLocked() has left one image:
    // a render makes new ones first.
    //
    // Admitting and recording are one act under one acquisition: the claims that pass the test
    // are the claims written back, so a ReleaseBuffer landing later cannot restore a claim the
    // test had dropped and leave the record covering a ring the test found room in. Testing
    // first and recording after the export was two decisions that a release could make disagree.
    //
    // Refusing costs this consumer a frame it must ask for again; granting past a cap would cost
    // the monitor every render until somebody released, and nothing may be taken back from a
    // consumer that could still be reading it.
    //
    // The descriptor bound comes first: it is this consumer's own doing whatever the others hold.
    // It says nothing about this monitor's ring, so it neither counts as a refused hand-over nor
    // as collecting.
    std::optional<HandoverRecord> record;
    if (!client.empty()) {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        auto it = m_monitors.find(monitorId);
        if (it != m_monitors.end()) {
            const DescriptorAdmission admission = admitDescriptorsLocked(client, descriptors);
            if (!admission.admitted) {
                out.firstRefusal = admission.firstRefusal;
                out.reason = NoFrameReason::TooManyDescriptors;
                return out;
            }
            const uint64_t number = m_lastHandover + 1;
            Handover next = withHandover(it->second.holds, client, target.bufferId, number, descriptors);
            if (!roomForClient || next.outcome == Handover::Outcome::Refused ||
                (m_targets->depth(monitorId) > 1 &&
                 m_targets->nextUnheld(monitorId, flattenHolds(next.holds)) == nullptr)) {
                ++it->second.refusedHandovers;
                // Periodic: a consumer stuck being refused is worth saying again, unlike one that is
                // reading normally.
                out.firstRefusal = reportConsumer(it->second.refusalsReported, client, Repeat::Periodic,
                                                  std::chrono::steady_clock::now(), m_config.refusalLogInterval);
                out.reason = NoFrameReason::NoFreeImage;
                // A consumer refused while holding none of this monitor's images is asking for a
                // picture the daemon had none to give -- its own back-pressure -- so it counts as
                // collecting, and the video it would otherwise stop keeps playing for it. A
                // consumer refused while holding images does not: those are the ones it has not
                // given back, which is exactly the state this evidence exists to catch.
                const std::vector<BufferHold>& holders = it->second.holds;
                if (std::none_of(holders.begin(), holders.end(),
                                 [&client](const BufferHold& hold) { return hold.client == client; })) {
                    wake.owed = collectedLocked(it->second) || wake.owed;
                }
                return out;
            }
            it->second.holds = std::move(next.holds);
            it->second.refusedHandovers = 0;
            m_lastHandover = number;
            record = HandoverRecord{number, next.previous};
        }
    }

    FrameHandle handle;
    try {
        handle = exportHandle(target, timeline, sendMemory);
    } catch (...) {
        // The consumer never got the image, so it must not stay charged with a reply it never
        // received, nor with holding one it cannot name to release. Undoing this one hand-over
        // restores the whole record, because withHandover() only ever adds -- and a blind restore
        // of the previous record would instead resurrect a claim a ReleaseBuffer ended while the
        // export ran. An undo that ends the claim frees an image, reported like any release.
        if (record) {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            auto it = m_monitors.find(monitorId);
            const std::size_t before = it != m_monitors.end() ? it->second.holds.size() : 0;
            if (it != m_monitors.end() && undoHandoverLocked(it->second, client, target.bufferId, *record)) {
                wake.owed = wake.owed || clockOwed(before, it->second.holds.size());
                try {
                    reportFreedImageLocked(monitorId, it->second, toRender, announce);
                } catch (...) {
                    // The export's own failure is the one to rethrow.
                }
            }
        }
        throw;
    }

    // From here to the return nothing throws: the claim is recorded and the descriptors are open, and
    // only the caller holding the handle can give either back.
    static_assert(std::is_nothrow_move_constructible_v<FrameHandle>);
    handle.handover = record;
    handle.generation = generation;
    out.handle.emplace(std::move(handle));
    return out;
}

std::shared_ptr<const std::atomic<int>> WallpaperManager::validationCounter() const {
    std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
    return m_device ? m_device->validationCounter() : nullptr;
}

bool WallpaperManager::validationLayerActive() const {
    std::lock_guard<std::mutex> gpuLock(m_gpuMutex);
    return m_device && m_device->validationLayerActive();
}

WallpaperManager::Snapshot WallpaperManager::snapshot() const {
    // One acquisition for both halves. Two would let a render commit between them and
    // produce a reply that reports no GPU beside a monitor that already has a frame.
    std::lock_guard<std::mutex> stateLock(m_stateMutex);

    Snapshot out;
    out.gpu = m_gpuStatus;
    out.health = m_health;
    applyPersistOutcomeLocked(out.health);
    for (const auto& [monitorId, state] : m_monitors) {
        MonitorStatus entry;
        entry.type = state.type;
        entry.path = state.path;
        entry.properties = state.properties;
        entry.generation = state.generation;
        entry.hasFrame = state.hasFrame;
        entry.wallpaperSeq = state.wallpaperSeq;
        entry.drawnFrom = state.firstDrawn.forSeq == state.wallpaperSeq ? state.firstDrawn.generation : state.generation + 1;
        entry.lastError = state.lastError;
        entry.lastErrorIsDaemonFault = state.lastErrorFault != Fault::File;
        entry.renderOutstanding = state.requestSeq != state.servicedSeq;
        entry.deferredRenders = state.deferredRenders;
        entry.refusedHandovers = state.refusedHandovers;
        entry.holds = state.holds;
        entry.screenVisible = screenDrawnLocked(monitorId);
        entry.watched = watchedLocked(monitorId, state);
        if (state.hasFrame) {
            entry.width = state.width;
            entry.height = state.height;
        }
        entry.targetSize = targetSizeLocked(monitorId);
        entry.targetSizeReported = reportedSizeLocked(monitorId).has_value();
        if (drawableType(state.type) == Drawable::Clip && state.processorUse.forSeq == state.wallpaperSeq) {
            entry.processorDecoding = processorDecoding(
                state.processorUse,
                m_gpuStatus.initialized ? std::optional(m_gpuStatus.videoInlineParameters) : std::nullopt);
        }
        if (drawableType(state.type) == Drawable::Scene) {
            const bool built = state.sceneBuilt.forSeq == state.wallpaperSeq;
            if (built) {
                entry.scene = state.sceneBuilt.status;
                entry.scene->choicesForgotten = entry.scene->choicesForgotten || state.sceneBuilt.storage.unsaved();
            }
            // And while it is being built, so the pointer is known when it is: what follows it then would otherwise start
            // where it is not, and the plugin would report it gone meanwhile.
            if (built ? entry.scene->followsPointer : state.requestSeq != state.servicedSeq) entry.pointerRate = targetRateLocked(monitorId);
        }
        out.monitors.emplace(monitorId, std::move(entry));
    }
    out.outputs = m_outputs;

    const auto pauseStatus = [this](int monitorId) {
        PauseStatus status;
        const auto setting = m_pauseSettings.find(monitorId);
        if (setting != m_pauseSettings.end()) status.mode = pauseModeFromJson(setting->second);
        status.paused = pausedLocked(monitorId);
        if (const FocusReport* report = focusReportLocked(monitorId)) {
            status.focus = report->focus;
            status.windowMaximized = report->windowMaximized;
        }
        status.fullscreen = fullscreenOnLocked(monitorId, Fullscreen::Reported);
        return status;
    };
    for (const auto& [monitorId, state] : m_monitors) out.pause.emplace(monitorId, pauseStatus(monitorId));
    for (const auto& [monitorId, setting] : m_pauseSettings) {
        if (!out.pause.contains(monitorId)) out.pause.emplace(monitorId, pauseStatus(monitorId));
    }

    if (!m_otherAppFullscreen.empty()) out.otherAppFullscreen.action = actionFromJson<OtherAppAction>(m_otherAppFullscreen);
    out.otherAppFullscreen.reported = !m_outputsFullscreen.empty();
    out.otherAppFullscreen.stopped = m_stop.carriedOutFor() == Stop::Cause::Fullscreen;
    if (!m_otherAppAudio.empty()) out.otherAppAudio.action = actionFromJson<OtherAudioAction>(m_otherAppAudio);
    if (otherAppAudioLocked() != OtherAudioAction::KeepRunning) {
        out.otherAppAudio.reported = m_otherSound.watcher != nullptr && m_otherSound.watcher->connected();
        out.otherAppAudio.playing = inForce(m_otherAudio.heard);
    }
    if (!m_displayAsleep.empty()) out.displayAsleep.action = actionFromJson<DisplayAsleepAction>(m_displayAsleep);
    const std::map<std::string, bool> displays = displaysLocked();
    out.displayAsleep.reported = !displays.empty();
    for (const auto& [name, asleep] : displays) {
        (asleep ? out.displayAsleep.asleep : out.displayAsleep.awake).push_back(name);
    }
    out.displayAsleep.stopped = m_stop.carriedOutFor() == Stop::Cause::Asleep;
    if (!m_onBatterySetting.empty()) out.onBattery.action = actionFromJson<BatteryAction>(m_onBatterySetting);
    if (onBatteryLocked() != BatteryAction::KeepRunning) {
        out.onBattery.reported = m_batteryWatch.watcher != nullptr && m_batteryWatch.watcher->answered();
        out.onBattery.onBattery = inForce(m_onBattery);
    }

    if (!m_postProcessing.empty()) out.sceneQuality.postProcessing = actionFromJson<PostProcessing>(m_postProcessing);
    if (!m_textureResolution.empty()) {
        out.sceneQuality.textureResolution = actionFromJson<TextureResolution>(m_textureResolution);
    }
    if (!m_pictureCompression.empty()) {
        out.sceneQuality.pictureCompression = actionFromJson<PictureCompression>(m_pictureCompression);
    }
    if (!m_mediaIntegration.empty()) out.sceneQuality.mediaIntegration = actionFromJson<MediaIntegration>(m_mediaIntegration);

    out.sound = soundFromJson(m_sound);
    const auto soundStatus = [this](int monitorId) {
        MonitorSoundStatus status;
        if (const auto setting = m_soundSettings.find(monitorId); setting != m_soundSettings.end()) {
            status.enabled = soundFromJson(setting->second);
        }
        const auto monitor = m_monitors.find(monitorId);
        status.heard = soundHeardLocked(monitorId) && monitor != m_monitors.end() &&
                       motionLocked(monitorId, monitor->second.wallpaperSeq) != Motion::Stopped;
        return status;
    };
    for (const auto& [monitorId, state] : m_monitors) out.monitorSound.emplace(monitorId, soundStatus(monitorId));
    for (const auto& [monitorId, setting] : m_soundSettings) {
        if (!out.monitorSound.contains(monitorId)) out.monitorSound.emplace(monitorId, soundStatus(monitorId));
    }

    out.frameRate = m_frameRate.empty() ? std::optional(kDefaultFrameRate) : frameRateFromJson(m_frameRate);
    const auto frameRateStatus = [this](int monitorId) {
        MonitorFrameRateStatus status;
        if (const auto own = m_frameRateSettings.find(monitorId); own != m_frameRateSettings.end()) {
            status.rate = frameRateFromJson(own->second);
            status.followsGlobal = false;
        }
        status.refreshRate = refreshRateLocked(monitorId);
        status.target = targetRateLocked(monitorId);
        return status;
    };
    std::set<int> frameRateShown;
    for (const auto& [monitorId, state] : m_monitors) frameRateShown.insert(monitorId);
    for (const auto& [monitorId, setting] : m_frameRateSettings) frameRateShown.insert(monitorId);
    for (const auto& [name, monitorId] : m_outputs) frameRateShown.insert(monitorId);
    for (const int monitorId : frameRateShown) out.monitorFrameRate.emplace(monitorId, frameRateStatus(monitorId));
    return out;
}

}
