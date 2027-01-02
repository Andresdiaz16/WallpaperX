// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "config_store.h"
#include "config_writer.h"
#include "crash_record.h"
#include "decode_load.h"
#include "frame_rate_setting.h"
#include "kept_rows.h"
#include "log_escape.h"
#include "memory_return.h"
#include "other_app_setting.h"
#include "pause_mode.h"
#include "processor_check.h"
#include "scene_quality_setting.h"
#include "scene_storage.h"
#include "scene_wallpaper.h"
#include "screen_focus.h"
#include "sound_setting.h"
// How many images a monitor has: separate because the KDE plugin sizes its import cache against the
// most of them and cannot include this header.
#include "ring_depth.h"
#include "daemon/we_scripts/pointer.h"
#include "video/picture_skip.h"
#include "video/stream_position.h"
#include "vulkan/frame_export.h"
#include "vulkan/owned_device.h"
#include "wallpaper_properties.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace wallpaperx {

class ScenePreparer;

class AudioOutput;
class BatteryWatch;
class MediaWatch;
class SoundWatch;
class OtherSound;
class AudioTrack;
class Device;
class OffscreenTargetManager;
struct OffscreenTarget;
class StillImage;
class VideoPipeline;
namespace we {
enum class CanvasShortfall;
enum class GlowKind;
struct MediaState;
struct SoundLevels;
}

// A request that was malformed rather than one that failed to render. Its own type so the
// DBus layer can answer with InvalidArgs instead of a generic failure.
struct InvalidRequest : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// This consumer will not be given an acquire timeline, and asking again will not change that while
// the daemon runs: the GPU cannot export one, or the caller has no bus name to key it on. It goes on
// waiting on per-picture sync_fds.
struct TimelineUnavailable : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Every acquire-timeline slot is taken. Clears when a holder leaves the bus; until then the consumer
// waits on per-picture sync_fds and may ask again.
struct TimelineLimitReached : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// This consumer has been sent kMaxTimelineCopiesPerClient copies of its acquire timeline. Lasts as
// long as its connection does.
struct TimelineCopyLimitReached : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A screen size reported under a connector name no monitor answers to. Its own type because the
// cure is elsewhere: the name has to be bound first.
struct UnknownOutput : InvalidRequest {
    using InvalidRequest::InvalidRequest;
};

// A change whose reply promises it is on disk, refused because its save has not come back within the
// writer's deadline. The change stands for this run and its save goes on; asking again is the retry.
struct SavePending : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// One reply handing an image over that has not been given back and carried descriptors -- 1 or 2,
// depending on whether the consumer already had the memory and which acquire went with it. They
// count against the consumer until a release covers that reply.
struct HandoverCharge {
    uint64_t handover = 0;
    uint32_t descriptors = 0;
};

// One image a consumer holds. Every hand-over is numbered from one daemon-wide sequence, and a
// release names the newest one the consumer has read, giving back that one and every earlier one --
// never a hand-over whose reply was still on its way when the release was sent. The claim stands
// while any is outstanding, numbered above `released` up to `newest`, so `released < newest`.
struct HeldBuffer {
    uint64_t id = 0;
    uint64_t newest = 0;
    uint64_t released = 0;
    // Outstanding hand-overs that carried descriptors, oldest first. Each costs at least one, so
    // kMaxDescriptorsPerClient bounds the list.
    std::vector<HandoverCharge> charges;
};

// One recorded hand-over: the number its reply carries, and what an undo of it needs.
struct HandoverRecord {
    uint64_t number = 0;  // what the reply's `handover` field says, and a release names
    // The newest hand-over of this image to this caller before this one; 0 when this began the claim.
    uint64_t previous = 0;
};

// One consumer's claim on a monitor's images: the buffers it has been handed and has not given
// back, oldest first. A holder disappears when its last claim ends, so a monitor's list is
// exactly the consumers currently reading it.
struct BufferHold {
    std::string client;  // DBus unique name
    std::vector<HeldBuffer> buffers;
};

// GetAcquireTimeline refused because the caller already has its fill of descriptors not given
// back. `firstRefusal`: the first since it was last under the cap, and so worth a line.
struct DescriptorLimitReached : std::runtime_error {
    DescriptorLimitReached(const std::string& what, bool first) : std::runtime_error(what), firstRefusal(first) {}
    bool firstRefusal;
};

// What a built scene is, for a client to show: what of it this build does not draw yet, and what in
// it moves as its settings stand.
struct SceneStatus {
    // we::partlySupported()'s sentence; empty when everything in the scene is drawn. A screen's
    // own, and empty in a session's.
    std::string partlySupported;
    // Something moved by itself when last looked at: a keyframe animation, a timed sprite sheet or a shader that moves with
    // the time. Only moving() is kept up with.
    bool animated = false;
    // Its scripts have something to do some time: the scene may move by them.
    bool scripted = false;
    // It takes notice of the music, so another song may change it.
    bool followsMedia = false;
    // It takes notice of the sound the computer plays, so that may move it.
    bool followsSound = false;
    // Something in it follows the pointer (SceneRenderer::followsPointer()), so the screen's desktop is to report it.
    bool followsPointer = false;
    // A screen's own, and empty in a session's: why the picture does not show this screen's setting
    // values, or is laid out for another screen's size, in the daemon's words and escaped as lastError is. Set while
    // the screen is drawn by a session other screens are in because it could not be given one of its own; empty
    // when its values are the ones drawn, for its size. Not a failure: the screen has its frame and no error.
    std::string settingsNotApplied;
    // Why the screen's scene is drawn from the item's own pictures while compressed copies of them are
    // wanted, escaped as lastError is; empty when it is not. Its session's (SceneSession::copiesFailed),
    // told to every screen in it. Not a failure either.
    std::string picturesNotCompressed;
    // Which picture the user chose for the scene does not show as it is, and why, escaped as lastError is; empty when all do. A
    // session's, but for a screen kept in one without the pictures chosen for that screen, which has its own. Not a failure either.
    std::string picturesNotShown;
    // Some of the item's settings are not offered or change nothing, which is so from the start; and its scripts asked to keep
    // something which nothing keeps: there is no Config::stateDir, or it is for a screen without a name. snapshot() has the second
    // also while what they keep cannot be written. A client is told we::kSettingsLeftOut and we::kChoicesForgotten.
    bool settingsLeftOut = false;
    bool choicesForgotten = false;

    bool moving() const { return animated || scripted; }
    // Whether a client has the same to show of both.
    bool saysAs(const SceneStatus& other) const {
        return partlySupported == other.partlySupported && moving() == other.moving() && followsMedia == other.followsMedia &&
               followsSound == other.followsSound && followsPointer == other.followsPointer &&
               settingsNotApplied == other.settingsNotApplied && picturesNotCompressed == other.picturesNotCompressed &&
               picturesNotShown == other.picturesNotShown &&
               settingsLeftOut == other.settingsLeftOut && choicesForgotten == other.choicesForgotten;
    }
};

// The files the user chose for a scene's pictures, as they were when looked at; nothing for one that was not there.
struct ChosenFile {
    std::optional<FileIdentity> file;
    // Not so of one on a share that said nothing for long.
    bool answers = true;
    bool operator==(const ChosenFile&) const = default;
};
using ChosenFiles = std::map<std::string, ChosenFile>;
// Whether one of them is another file by now. One gone since, or that does not answer, is not: what was read of it stays shown.
inline bool anotherNow(const ChosenFiles& was, const ChosenFiles& now) {
    for (const auto& [path, file] : now) {
        const auto before = was.find(path);
        if (before != was.end() && file.file && before->second != file) return true;
    }
    return false;
}

// What a monitor was last asked to display, and what came of it. `generation` is monotonic
// per monitor and never resets, so a consumer can tell a fresh frame from a repeat; `hasFrame`
// is separate because a failed render clears the flag without rewinding the counter.
struct MonitorStatus {
    std::string type;
    std::string path;
    WallpaperProperties properties;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t generation = 0;
    bool hasFrame = false;
    // Counts the times this monitor was given a wallpaper.
    uint64_t wallpaperSeq = 0;
    // The generation of the present wallpaper's first picture, or the one it will have. The same for as long as the
    // wallpaper is set.
    uint64_t drawnFrom = 0;

    // What the next render draws at: the size this monitor's screen reported, or the configured
    // default until one has.
    OutputSize targetSize;
    bool targetSizeReported = false;

    // Why the most recent request produced no frame, or empty if it produced one or is still
    // rendering. The only channel a failure has: SetWallpaper replies before the render runs.
    std::string lastError;

    // Whether that failure is the daemon's to answer for, as opposed to the image being
    // unreadable. Only the daemon's own failures make /health report a broken daemon.
    bool lastErrorIsDaemonFault = false;

    // A render has been accepted and no pass has run for it yet -- "the daemon owes an answer",
    // as against "this monitor has no picture", which is also true of a superseded render.
    bool renderOutstanding = false;

    // Renders refused since the last committed frame because every image on this monitor was
    // in a consumer's hands. Published because a producer quietly drawing less often than it
    // was asked to is otherwise indistinguishable from one that is keeping up.
    uint32_t deferredRenders = 0;

    // Hand-overs refused since the last one this monitor served. The published sign that a
    // consumer has stopped giving images back: the daemon then renders and commits as normal
    // while no consumer can fetch, which reads from every other field like a desktop that is
    // keeping up.
    uint32_t refusedHandovers = 0;

    // Who is reading this monitor's images. Published because a count of refusals says a
    // hand-over was declined but not who is holding what it wanted, and an image is only ever
    // given back by its holder -- so this is the whole diagnosis of a frozen screen.
    std::vector<BufferHold> holds;

    // What this monitor's screen last reported about being drawn, and whether anything is
    // collecting its pictures. A video advances only while `watched`, so these two are the
    // answer to "why has this wallpaper stopped moving".
    bool screenVisible = true;
    bool watched = false;

    // For a video: whether parts of it are decoded by the processor on this machine.
    std::optional<ProcessorDecodingStatus> processorDecoding;

    // For a scene, once it has been built for this monitor.
    std::optional<SceneStatus> scene;
    // For one that follows the pointer: the most times a second it is drawn, which is as often as the pointer is worth reporting.
    std::optional<double> pointerRate;
};

// The object GetStatus and /config carry as a wallpaper's "scene": "partly_supported", "moving",
// "scripted", "follows_media", "follows_sound", "follows_pointer", and "settings_not_applied", "pictures_not_compressed", "pictures_not_shown", "settings_left_out" and
// "choices_forgotten" only while there is something to say.
nlohmann::json toJson(const SceneStatus& scene);

// A monitor's pause setting and what it comes to now. Apart from MonitorStatus because a screen can
// be set to pause before any wallpaper is chosen for it.
struct PauseStatus {
    // Nothing for a setting a newer build wrote, which this one keeps and does not apply.
    std::optional<PauseMode> mode = PauseMode::Play;
    bool paused = false;
    // What the screen bound to this monitor last reported; None and false when it has not.
    ScreenFocus focus = ScreenFocus::None;
    bool windowMaximized = false;
    // Whether another application is fullscreen there, as far as anyone has reported.
    bool fullscreen = false;
};

// How Wallpaper Engine scenes are drawn and what they are told on every screen. Each is nothing for a setting a newer build wrote, which
// this one keeps and applies as the default.
struct SceneQualityStatus {
    std::optional<PostProcessing> postProcessing = kDefaultPostProcessing;
    std::optional<TextureResolution> textureResolution = kDefaultTextureResolution;
    std::optional<PictureCompression> pictureCompression = kDefaultPictureCompression;
    std::optional<MediaIntegration> mediaIntegration = kDefaultMediaIntegration;
};

// What the wallpapers do while another application is fullscreen, and where that stands.
struct OtherAppFullscreenStatus {
    // Nothing for a setting a newer build wrote, which this one keeps and applies as the default.
    std::optional<OtherAppAction> action = kDefaultOtherAppFullscreen;
    // Whether anyone connected has said of any screen that an application is, or is not, fullscreen there.
    // With nobody to say so the setting does nothing.
    bool reported = false;
    // Every screen is stopped for one, its graphics memory given back, and nothing is drawn. Not while a
    // daemon that has just started waits to hear of one.
    bool stopped = false;
};

// What the wallpapers do while another application plays audio, and where that stands.
struct OtherAppAudioStatus {
    // Nothing for a setting a newer build wrote, which this one keeps and applies as the default.
    std::optional<OtherAudioAction> action = kDefaultOtherAudio;
    // Whether the sound server is connected and has told what plays. Never while the action is KeepRunning,
    // when it is not asked.
    bool reported = false;
    // The action is being carried out. False for KeepRunning.
    bool playing = false;
};

// What the wallpapers do while a display is asleep, and where that stands.
struct DisplayAsleepStatus {
    // Nothing for a setting a newer build wrote, which this one keeps and applies as the default.
    std::optional<DisplayAsleepAction> action = kDefaultDisplayAsleep;
    // Whether anything is known of the displays: from someone connected, or kept from the last of them to leave.
    // With nothing known all are taken to be awake.
    bool reported = false;
    // The displays known to be asleep and those known to be awake, whatever the action, by connector name.
    std::vector<std::string> asleep;
    std::vector<std::string> awake;
    // As OtherAppFullscreenStatus::stopped, for every display being asleep. At most one of the two is true.
    bool stopped = false;
};

// What the wallpapers do while the computer runs on battery, and where that stands.
struct OnBatteryStatus {
    // Nothing for a setting a newer build wrote, which this one keeps and applies as the default.
    std::optional<BatteryAction> action = kDefaultBattery;
    // Whether what UPower last said stands; it does while UPower is away, not once the system bus is lost.
    // Never while the action is KeepRunning, when it is not asked.
    bool reported = false;
    // The action is being carried out. False for KeepRunning.
    bool onBattery = false;
};

// A monitor's sound setting and what the three levels come to on it now.
struct MonitorSoundStatus {
    // Nothing for a setting a newer build wrote, which this one keeps and treats as on.
    std::optional<bool> enabled = true;
    // Sound is on globally, on this screen and for its wallpaper, a window or the desktop on this
    // screen has the focus, no window on it is maximized, no other application has it muted, and its wallpaper
    // runs: it has a picture, is not paused or stopped, and its screen is looked at. Says nothing about whether
    // the wallpaper has sound to play.
    bool heard = false;
};

// A monitor's frame-rate setting and what it comes to with its screen's refresh rate.
struct MonitorFrameRateStatus {
    // The monitor's own setting; nothing when it follows the global one, or holds a value a newer
    // build wrote, which this one keeps and does not apply.
    std::optional<int> rate;
    bool followsGlobal = true;
    // What its screen last reported; nothing when not known.
    std::optional<double> refreshRate;
    // The most pictures a second its wallpaper is drawn at now.
    double target = kDefaultFrameRate;
};

// True once a config read has been abandoned mid-call. That thread is still blocked in the
// kernel and may wake during static destruction, into library code being torn down, so main()
// ends the process rather than unwind past it.
bool configLoadAbandoned();

// The GPU the daemon resolved, once it has resolved one.
struct GpuStatus {
    bool initialized = false;
    std::string name;
    std::string descriptorTier;

    // Whether GetFrame's sync_fds carries a descriptor the consumer must wait on before it
    // samples the frame. The one thing a consumer cannot work out for itself: it sees an empty
    // array either because this daemon cannot produce one or because it chose not to, and the two
    // call for different reports to the user.
    bool frameSync = false;

    // Device::videoInlineParameters(): whether a parameter-set change off a reset point stays on the device.
    bool videoInlineParameters = false;
};

// Pending is a real answer: nothing has been tried yet. Since restoreSaved() renders at
// startup, for shaders and gpu that describes a daemon with no saved config.
enum class HealthStatus { Pending, Ok, Fail };

const char* toString(HealthStatus status);

struct HealthCheck {
    HealthStatus status = HealthStatus::Pending;
    // Sanitized at the recording site: it can embed $WALLPAPERX_SHADER_DIR and reaches JSON.
    std::string detail;
};

// Recorded as the daemon tries its dependencies, never probed on demand -- stat()ing a path
// inside the health handler would let a hung mount wedge the endpoint.
struct DaemonHealth {
    HealthCheck shaders;
    HealthCheck gpu;

    // Deliberately absent from /health's checks: a bind failure means /health is answered by
    // whatever took the port, so there it could only ever read ok. GetStatus carries it,
    // because the bus name cannot be taken from a running daemon.
    HealthCheck configServer;

    // Whether the wallpaper choice will survive a restart. A failed save leaves SetWallpaper
    // succeeding, so this is the only channel that says the choice will be lost.
    HealthCheck persistence;
};

// One hand-over: the memory, the descriptor the consumer waits on before reading it, and which
// render it is. The two descriptors are produced together and are the caller's to close (or to
// hand to something that will).
//
// Paired here rather than inside ExportedFrame because only one of them is a property of the
// image: exportFrame() reads a target and submits nothing, while the acquire descriptor is a
// binary semaphore signalled per hand-over, since the first wait consumes it. Building both in one
// place is what stops a consumer being given memory with no way to acquire it.
struct FrameHandle {
    // frame.fd is -1 when the consumer said it can still draw this image and the hand-over carries
    // an acquire; the rest of `frame` describes the image all the same.
    ExportedFrame frame;
    uint64_t generation = 0;

    // -1 when the GPU cannot export one, which leaves the consumer reading without the
    // queue-family acquire, which is undefined. Also -1 for a picture asked for on the caller's
    // acquire timeline, which is given `acquireValue` instead.
    int acquireFd = -1;

    // The value to wait for on the consumer's acquire timeline, already reached when this is
    // handed out. 0 when the consumer has none, which is what acquireFd is for.
    uint64_t acquireValue = 0;

    // The hand-over this reply records against the caller's claim on frame.bufferId; empty when no
    // claim was recorded, as for an unnamed caller. What withdrawHandover() takes back.
    std::optional<HandoverRecord> handover;
};

// What a type is drawn with. The single answer to "can this build draw this type" too: a
// renderable type is exactly one that names a drawer, so the render dispatch, the GetFrame
// reason and the GetStatus field cannot drift apart.
enum class Drawable { Still, Clip, Scene };

inline std::optional<Drawable> drawableType(const std::string& type) {
    if (type == "static") return Drawable::Still;
    if (type == "video") return Drawable::Clip;
    // A Wallpaper Engine scene item's folder (scene_wallpaper.h).
    if (type == "scene") return Drawable::Scene;
    return std::nullopt;
}

inline bool isRenderableType(const std::string& type) { return drawableType(type).has_value(); }

// The path a client may act on: the bytes as stored, or nothing when they are not valid
// UTF-8 and so cannot be carried by JSON at all. Published beside the escaped `path`, which
// stays display-safe.
inline std::optional<std::string> literalPath(const std::string& path) {
    if (!isValidUtf8(path)) return std::nullopt;
    return path;
}

enum class NoFrameReason {
    NeverRequested,  // nothing has ever been set on this monitor
    NotRendered,     // a request is recorded but no frame has committed -- still queued
                     // or still rendering. Temporary by definition: retrying is correct.
    RenderFailed,    // the last render was attempted and failed; lastError says why
    Unsupported,     // the recorded type (shader) cannot be rendered by this build,
                     // so no amount of waiting or retrying will produce a frame
    NoFreeImage,     // there IS a frame, but no image may be handed over: it would leave the
                     // producer nowhere to draw, this consumer already holds its fill, or it would
                     // be the second and the images two need could not be made.
                     // Temporary: a release frees the ring, and every release is announced with
                     // FrameReady, as are those images once there is memory for them.
    TooManyDescriptors,  // there is a frame, but this consumer has kMaxDescriptorsPerClient
                         // descriptors it has not given back. Its own doing, and temporary: a
                         // release or leaving the bus ends them.
    Stopped,         // no frame, and none until no application is fullscreen any more, or a display is
                     // awake again: the user has every wallpaper stopped meanwhile. Also while a daemon
                     // that has just started waits to hear whether either is so (Config::awaitReports)
};

// The result of asking for a monitor's current frame: the frame, or the reason it was not
// handed over.
struct FrameExport {
    std::optional<FrameHandle> handle;

    // Both meaningful only when `handle` is empty. lastError is non-empty exactly when
    // reason is RenderFailed -- Unsupported deliberately does not carry one, because it
    // is not a failure; it carries `type` instead, the wallpaper type this build cannot draw.
    NoFrameReason reason = NoFrameReason::NeverRequested;
    std::string lastError;
    std::string type;

    // Whether this refusal is worth a log line: the first for THIS consumer, or the first in a
    // while. Per consumer, not per monitor, because a second consumer being refused is its own
    // diagnosis. Rate-limited rather than armed by a hand-over, because a consumer holding its fill
    // is served and refused alternately while a video plays. For TooManyDescriptors: the first
    // since this consumer was last under the cap. Meaningful only for those two.
    bool firstRefusal = false;
};

// The render worker's other work, for a long renderPending() to let through: the clock's round when it is
// due, and the hand-overs that need not wait for that render. Called on the render thread, from inside
// renderPending(), but for interrupt().
class OtherWork {
public:
    // One turn of it, which ends however much more is asked for meanwhile. False, with nothing begun,
    // once the worker is stopping. Takes m_gpuMutex and m_stateMutex, so neither may be held.
    virtual bool run() = 0;
    // Until run() may have something to do, or an interrupt() since the last run().
    virtual void wait() = 0;
    // Any thread.
    virtual void interrupt() = 0;

protected:
    ~OtherWork() = default;
};

// What renderPending() did, so the caller knows whether to announce a new frame.
struct RenderOutcome {
    bool rendered = false;
    uint64_t generation = 0;
};

// A frame that is already committed and should be announced again, because a claim on one of
// its monitor's images has just ended. A consumer refused for want of a free image has no other
// trigger to ask again: nothing new will be rendered for a monitor whose request is already
// serviced, so without this the refusal would stand until the user set another wallpaper.
struct FrameAvailable {
    int monitorId = 0;
    uint64_t generation = 0;
};

// What one round of the video clock did: the pictures it committed, each to be announced like a
// render's frame, the monitors owed a render again -- playback failed, or the session their
// pictures need was freed while nobody was looking -- and when it next has work. `nextDue` covers
// a session or a kept still image waiting to be freed as well as a picture waiting to be shown; no
// `nextDue` means none is pending, and only a render or a wake can start one.
struct ClockRound {
    struct Shown {
        int monitorId = 0;
        uint64_t generation = 0;
    };
    std::vector<Shown> shown;

    // A failure the clock recorded leaves the monitor owing a render, since it is the only thing
    // that can open the file again. The caller posts these.
    std::vector<int> retry;

    std::optional<std::chrono::steady_clock::time_point> nextDue;
};

// What a report or a withdrawal did to the layouts in force.
//
// `changed` is not "toRender is non-empty": a change that condemns no monitor still has to be
// announced, because whether some other consumer's refused report would now be accepted depends
// on the set, not on whether anything needed redrawing.
struct ImportModifierUpdate {
    bool changed = false;
    std::vector<int> toRender;
};

// Owns the renderer for the daemon: one Vulkan Device, one OffscreenTargetManager keyed by
// monitor, and the per-monitor bookkeeping behind SetWallpaper/GetFrame. Request and render
// are separate phases because rendering is slow and the DBus event loop is single-threaded.
//
// Two locks, strictly ordered: m_gpuMutex before m_stateMutex, never the reverse.
//
//   m_gpuMutex   the Device, the offscreen targets, and all GPU submission; held for a whole
//                render, but for the breaks it gives other work (PassBreaks). Also what makes export safe: it reads the Device's live-allocation
//                map and a target that a render's create/destroy can replace underneath it.
//   m_stateMutex the per-monitor bookkeeping only -- a map lookup or a string copy -- so
//                GetStatus never waits on a render.
class WallpaperManager {
public:
    // Bounds worst-case GPU memory: each successful render retains a ~9 MB exportable image
    // until the daemon exits, so an unbounded id space is an unbounded allocation any client
    // on the session bus can drive. Finite, not tight.
    static constexpr int kMaxMonitors = 32;

    // Bounds the import-modifier list a client may report. Mesa publishes tens per format, so
    // this is far above any real driver and exists only to keep a client from sizing daemon
    // state.
    static constexpr size_t kMaxImportModifiers = 512;

    // How many consumers may hold images on one monitor. Bounds what peers can make the daemon
    // remember; a further one is refused like any other hand-over. Unlike the reserve it can
    // refuse while images are free -- four consumers sharing one image leave four unheld -- which
    // is the price of not evicting a holder to make room for the fifth.
    static constexpr size_t kMaxHoldersPerMonitor = 4;

    // Descriptors one consumer may have been sent and not given back: a frame reply's from when it
    // is sent until the claim on its image ends, a timeline's until the consumer leaves the bus.
    // dbus-broker keeps every descriptor of a reply its recipient has not read in its own file
    // table, one table for the whole bus and limited to 1024, and when that fills it disconnects
    // the sender of the next one -- this daemon, blanking every screen. So a consumer that stops
    // reading is refused here instead. A well-behaved one needs at most 4 per monitor and 1 for its
    // timeline, and none for a picture drawn into an image it already holds an import of.
    static constexpr uint32_t kMaxDescriptorsPerClient = 64;

    // What one holder's claims on one monitor count against kMaxDescriptorsPerClient: the
    // descriptors its replies actually carried.
    static uint32_t descriptorsOf(const BufferHold& hold);

    // Consumers holding an acquire timeline at once, departed ones not yet freed included. Bounds
    // what peers can make the daemon keep; one past it is told to ask again later, and meanwhile
    // uses sync_fds, which still works.
    static constexpr size_t kMaxAcquireTimelines = 8;

    // Copies of its acquire timeline one consumer is sent per connection, the first included. Bounds
    // the descriptors a consumer that keeps asking and never reads the replies can leave in the bus's
    // table, which kMaxDescriptorsPerClient does not: the timeline counts there once however often it
    // is sent. A well-behaved one asks once per daemon.
    static constexpr uint32_t kMaxTimelineCopiesPerClient = 4;

    // Requests one consumer may have waiting on the render worker at once: its share of the
    // worker's queue, so one consumer's burst cannot fill it and refuse everyone else. A
    // well-behaved one has one frame request out per screen and one timeline request, which this
    // covers up to the 15 screens kMaxDescriptorsPerClient does.
    static constexpr int kMaxQueuedRequestsPerClient = 16;

    // Decode sessions open at once: a ceiling on the video memory decoders hold, not a hardware
    // session limit. Screens showing one file at one speed share a session, so this counts files
    // being played, not screens. Monitor ids are the client's to choose and each session holds a
    // decoder and its picture pool sized by the stream, so kMaxMonitors is not a usable bound.
    //
    // A ceiling, not an allowance: what the card can actually hold is decided by trying, since a
    // decoder's pool is ffmpeg's to size and no query predicts it. Room for a new session is made
    // by closing one that is not playing -- which includes one whose file held a single picture,
    // since it will never show another -- both when this cap is reached and when an open runs out
    // of memory. A playing video is never taken back, so a screen never freezes for another's sake,
    // and with nothing free to close the new wallpaper is refused and says so.
    static constexpr size_t kMaxVideoSessions = 8;

    // Scenes built at once: a ceiling on the graphics memory they hold, each up to
    // we::sceneMemoryLimit(). Screens showing one item with the same setting values share one,
    // so this counts different pictures, not screens -- but for a scene whose effects keep canvases,
    // built once per screen showing it, which counts once per screen. Room for another is made by
    // freeing one nothing wants, which keeps its picture; with none, the new scene is refused and
    // says so. A count, not a shortage: nothing else is freed for it.
    static constexpr size_t kMaxSceneSessions = 8;

    // How long a published picture may sit uncollected before the monitor stops counting as
    // watched. Measured from the announcement, never from wall time: a consumer can only collect
    // what has been announced, so "time since the last hand-over" would be the file's own frame
    // interval and a video with pictures seconds apart would call its own consumer gone.
    //
    // Two seconds is far past any scheduling hiccup on the consumer's side and short enough that a
    // desktop that has gone stops the decoder almost at once. A monitor wrongly called unwatched
    // costs one paused picture: the next hand-over starts it again.
    static constexpr std::chrono::seconds kUnwatchedAfter{2};

    // How long a decode session stays open after its monitor stops being watched. Stopping already
    // ends the cost of playing, so what this trades is the video memory a decoder and its picture
    // pool hold against the cost of coming back: a file open, a
    // stream probe, and a seek back to the picture it stopped on, which decodes up to a keyframe
    // interval before anything is shown. The last picture stays on screen throughout.
    //
    // Five seconds is past every transient -- a menu, a notification, a window animation, a screen
    // redrawn at a new size -- and far below the absences whose memory is worth having back: a
    // locked screen, a fullscreen window, a session switched away.
    static constexpr std::chrono::seconds kIdleSessionRelease{5};

    // The same while the monitor's pause setting stops it, whether or not it is also unwatched.
    // Longer, because a focus mode pauses and resumes with every change of window focus, and one
    // coming back inside this carries on from the open decoder at once.
    static constexpr std::chrono::seconds kPausedSessionRelease{30};

    // How long a stop, OtherAppAction's or DisplayAsleepAction's, must have been called for, or no longer, before
    // the memory is given back or the wallpapers are loaded again, which a display that wakes does not wait
    // for; they stand still meanwhile. A game opening its window, a
    // video's fullscreen button and a look at the desktop each change the answer more than once within
    // a second or so, and every change acted on costs a scene's whole load.
    static constexpr std::chrono::seconds kStopSettle{2};
    // How long another application must have played audio, or have been silent, before the wallpapers follow:
    // longer than a notification's sound, or the gap between two songs. What plays already when the setting is
    // turned on, or when a server late at the daemon's start first tells, is followed at once.
    static constexpr std::chrono::seconds kOtherAudioSettle{2};
    // How long the sound is still heard once no scene seen and playing takes notice of it: a layer that reads it may be
    // hidden only for a moment, and hearing again begins with nothing heard and the loudness unknown.
    static constexpr std::chrono::seconds kSoundKeptFor{5};
    // How long OtherAppAction::Stop outlasts whoever reported the fullscreen application leaving the bus, with
    // none reported on that screen since: longer than plasmashell takes to start again and list the windows,
    // and bounded for an application that ended meanwhile. Likewise how long displays last said to be asleep count
    // as such once somebody shows a wallpaper and says nothing of them (LeftAsleep).
    static constexpr std::chrono::seconds kStopUnansweredFor{30};
    // How long a starting daemon goes on waiting once it has heard whether a window is fullscreen on every screen
    // with a wallpaper: the plugin may say no for one a few milliseconds before it has listed the windows.
    static constexpr std::chrono::milliseconds kStartHeardSettle{250};

    // How often one consumer's refusal on one monitor is worth a line. A consumer that holds its
    // fill of a playing video is refused for every picture it does not release in time, so this is
    // the difference between one line and sixty a second. It is also how long a consumer must have
    // been quiet before another may take its slot in reportConsumer().
    static constexpr std::chrono::seconds kRefusalLogInterval{60};

    // Times the clock reopens one wallpaper after playback fails without a picture having been
    // shown in between. Three, because one retry can be lost to a fault that was genuinely
    // momentary, while three failures with nothing shown between them is a file that cannot get
    // past that point -- and each try costs a decoder open, so spending more buys no better
    // evidence. A file that fails on its second picture therefore settles in about a tenth of a
    // second instead of reopening tens of times a second for ever. Every picture shown restores
    // the budget, so a video that hiccups once an hour keeps recovering.
    static constexpr uint32_t kPlaybackRetries = 3;

    // Reopens after the daemon ran short, each of which first evicts an idle session if there is
    // one. More than kPlaybackRetries because a real shortage clears as other screens release
    // theirs; bounded because a file whose own demand exceeds the device is reported as a shortage
    // every time.
    static constexpr uint32_t kShortageRetries = 10;

    // Fatal signals caught while a thread was working on one video's content -- decoding its
    // pictures or its sound, drawing it, or freeing it after its own failure -- before the next
    // start refuses it.
    // Counted across every stop, never for a death that names no video, and cleared when the video
    // is set again or has played kCleanPlayAfter. Two, so one crash that merely landed there -- a
    // driver fault while drawing it -- never costs a working wallpaper, while a file that kills
    // every run it plays in is stopped on the third start.
    static constexpr int kPlaybackDeaths = 2;

    // Pictures shown for this long clear a video's death count: a file that crashes at some picture
    // reaches it within one loop, and wallpaper loops are seconds to a few minutes. Measured in
    // pictures delivered, not time since it was set, so a video nobody watched earns nothing.
    static constexpr std::chrono::minutes kCleanPlayAfter{10};

    // How long a still's decoded image is kept after the last pass that drew it, so a redraw at a new
    // layout or size -- a position control being dragged, a screen reporting its size after a start --
    // draws from it instead of decoding the file again. It trades the image's video memory, four bytes
    // a pixel per screen, against decoding the file again. Thirty seconds spans the pauses of someone
    // adjusting a layout; past it the memory goes back.
    static constexpr std::chrono::seconds kStillKeptFor{30};

    // How long the daemon runs before it restarts itself, at the first moment no screen is seen. What
    // it sheds is host memory the GPU driver takes on every queue submission and never gives back,
    // which only the end of the process returns: the device can be rebuilt, but an instance built
    // again in one process runs out of static TLS after a few dozen.
    static constexpr std::chrono::hours kRestartAfter{4};

    // How long no screen must have been seen before that restart. A screen comes back unseen for a
    // moment far more often than for this long, and the restart leaves a few seconds with no daemon,
    // which someone returning inside them would see as the plugin saying it is not running.
    static constexpr std::chrono::seconds kRestartQuiet{60};

    // The longest a Config may set any of the waits above to.
    static constexpr std::chrono::hours kMaxTiming{24};

    struct Config {
        // What a monitor is drawn at until its screen reports a size through setOutputSize().
        // Tests override it to keep software-rasterised runs fast.
        uint32_t width = 1920;
        uint32_t height = 1080;

        // Off by default: the validation layers cost real time and are not guaranteed
        // installed on a user's machine. Tests turn them on as their correctness oracle.
        bool enableValidation = false;

        // Where the compiled SPIR-V lives. Empty means "resolve at first use" --
        // $WALLPAPERX_SHADER_DIR if set, else the build-time default.
        std::string shaderDir;

        // The wallpaperx-shader-compiler a scene's shaders are compiled by; empty means the one beside
        // this executable (defaultShaderCompilerPath()).
        std::filesystem::path shaderCompiler;

        // The wallpaperx-scene-scripts a scene's scripts run in; empty means the one beside this executable
        // (defaultSceneScriptsPath()).
        std::filesystem::path sceneScripts;

        // Where compiled scene shaders are kept between runs; empty keeps none, so every scene built
        // compiles again. Empty is the default for configFile's reason: production opts in via
        // we::defaultShaderCacheFolder().
        std::filesystem::path shaderCacheDir;

        // Where scenes got ready ahead of being applied keep their compressed pictures, and what says which are
        // ready (ScenePreparer); empty gets none ready and compresses none. Empty is the default for configFile's
        // reason: production opts in via we::defaultPictureCacheFolder().
        std::filesystem::path pictureCacheDir;

        // Where wallpaper choices are persisted; empty disables persistence. Empty is the
        // default and production opts in via defaultConfigPath(), so a test that says nothing
        // about config cannot read or overwrite the developer's own.
        std::filesystem::path configFile;

        // Where the records of the wallpaper being applied and of the videos a run started with
        // live, so a start after a crash can refuse what the last runs did not survive. Empty
        // disables that refusal, and is the default for the same reason configFile's is:
        // production opts in via defaultStateDir(), so a test that says nothing about state
        // cannot leave a record in the developer's own directory for the real daemon's next
        // start to honour.
        std::filesystem::path stateDir;

        // The waits above, overridable so a test can run them in milliseconds; the constants are
        // what production gets. Each must be positive and at most kMaxTiming, or the constructor
        // throws std::invalid_argument: zero would make a monitor unwatched the moment it publishes
        // and lift the once-per-interval limit on resume credits. The ceiling is a sanity bound far
        // below the ~292 years at which adding one to now() would overflow; some bound is needed.
        std::chrono::steady_clock::duration unwatchedAfter = kUnwatchedAfter;
        std::chrono::steady_clock::duration idleSessionRelease = kIdleSessionRelease;
        std::chrono::steady_clock::duration pausedSessionRelease = kPausedSessionRelease;
        std::chrono::steady_clock::duration stopSettle = kStopSettle;
        std::chrono::steady_clock::duration otherAudioSettle = kOtherAudioSettle;
        std::chrono::steady_clock::duration soundKeptFor = kSoundKeptFor;
        std::chrono::steady_clock::duration stopUnansweredFor = kStopUnansweredFor;

        // Whether somebody will say what is fullscreen and which displays are asleep, so that a start with
        // OtherAppAction::Stop or DisplayAsleepAction::Stop waits to hear it. Off by default for configFile's
        // reason: the daemon opts in under Plasma, whose wallpaper plugin alone says it.
        bool awaitReports = false;

        std::chrono::steady_clock::duration refusalLogInterval = kRefusalLogInterval;
        std::chrono::steady_clock::duration cleanPlayAfter = kCleanPlayAfter;
        std::chrono::steady_clock::duration stillKeptFor = kStillKeptFor;

        // The planned restart: after `restartAfter` from construction, once no screen has been seen for
        // `restartQuiet`, planRestart() records where each video stands and calls onPlannedRestart. Off
        // when restartAfter is empty, which is the default for configFile's reason: production opts in.
        // Both bounded as the waits above are.
        std::optional<std::chrono::steady_clock::duration> restartAfter;
        std::chrono::steady_clock::duration restartQuiet = kRestartQuiet;
        // Asks for the stop, on the render worker's thread with no lock of this manager's held. Must not
        // block; the stop it starts is the caller's. Returns whether the resume record may stay, which
        // is whether the next start is a restart of this run; false removes it. Called again only
        // after it throws.
        std::function<bool()> onPlannedRestart;

        // Handed to the Device: runs the moment a GPU call first answers VK_ERROR_DEVICE_LOST, on
        // whichever thread made it, usually with the GPU lock held: the stop starts while the job
        // that saw the loss is still unwinding, which a hung or crashing driver may never let it
        // finish. Must not block or call into this manager.
        std::function<void()> onDeviceLost;
    };

    explicit WallpaperManager(Config config);
    ~WallpaperManager();

    WallpaperManager(const WallpaperManager&) = delete;
    WallpaperManager& operator=(const WallpaperManager&) = delete;

    // Records a request; GPU-free. Throws InvalidRequest for a malformed one, and everything
    // that can only fail on the GPU fails later in renderPending(). The caller must then post
    // the monitor to the render worker, types this build cannot draw included -- those still
    // need their target released. `properties` replace whatever the previous wallpaper had.
    //
    // Returns the monitor's generation at the moment the request was recorded. No render of an earlier
    // request commits after that moment, so every picture numbered above it is this request's or a
    // later one's.
    uint64_t requestWallpaper(const std::string& type, const std::string& path, int monitorId,
                              const WallpaperProperties& properties = {});

    // Replaces the properties of the wallpaper this monitor holds, keeping the wallpaper: a video
    // plays on from the picture it is at. Throws InvalidRequest for a bad id, a set
    // propertiesError() or positionError() refuses, or a monitor holding no wallpaper. The caller
    // wakes the render worker, whose next round times the waiting picture at the new speed and lays
    // it out anew. The write is queued, not waited on, since a slider sends a stream of these.
    // Idempotent.
    //
    // Returns whether the monitor is now owed a render, which the caller posts: a changed layout on
    // anything but a playing video, whose next picture shows it; and on a still whose last render
    // failed, only once its file has changed since. `replaced`, when given, receives the properties
    // an accepted call replaced.
    bool setWallpaperProperties(int monitorId, const WallpaperProperties& properties,
                                WallpaperProperties* replaced = nullptr);

    // Records the connector name a monitor is known by -- "DP-3". Throws InvalidRequest for a
    // bad id or a name outputNameError() rejects, SavePending when its save has not come back in
    // time, and std::runtime_error when the name did not reach the config file: the binding stands
    // for this run in each case, and only the write makes it outlive a restart. Idempotent; a call
    // that changes nothing already on disk does not write, since the write parks the calling thread.
    //
    // A name carries its screen's reported size, so binding one can change what two monitors are
    // drawn at. Those are recorded as owed a render and put in `redraw` before anything can throw;
    // the caller posts them on success and on a failed write alike, since the binding stands.
    //
    // Returns whether the call moved a name: what /config answers changed. A throw leaves the
    // caller not knowing, since a failed write keeps the binding it made.
    bool setMonitorOutput(int monitorId, const std::string& outputName, std::vector<int>& redraw);

    // Records the size the screen named `outputName` is drawn at. The monitor whose drawing size
    // that changes is recorded as owed a render and put in `redraw` before anything can throw; the
    // caller posts it on success and failure alike, since the size stands either way. Throws
    // InvalidRequest for a name or size the shared validators reject, and UnknownOutput for a name
    // no monitor answers to. Idempotent. The write is queued, not waited on -- a size lost to a
    // failed write costs one redraw after a restart, and a stalled disk must not delay this one.
    void setOutputSize(const std::string& outputName, uint32_t width, uint32_t height, std::vector<int>& redraw);

    // Records whether the screen named `outputName` is actually being drawn -- its desktop is not
    // behind a lock screen or another session, nor, from a plugin older than setOutputFullscreen(), a
    // fullscreen window. The daemon can see none of
    // that for itself, so a screen that never reports is taken to be drawn and behaves as it
    // always has. A video on a screen that is not drawn stops on the next round and keeps its last
    // picture; nothing a consumer does starts it again while that stands, so the caller wakes the
    // render worker whatever the answer. Throws InvalidRequest for a name the shared validator
    // rejects and UnknownOutput for one no monitor answers to. Idempotent: only the change from
    // covered to drawn credits the monitor with having been seen. Returns whether the screen's
    // answer changed.
    //
    // `reporter` is the caller's bus name. Each reporter's latest report stands until it leaves the
    // bus, and the screen is drawn while any of them says so: the lock screen draws a screen the
    // desktop beneath it reports hidden.
    bool setOutputVisible(const std::string& outputName, bool visible, const std::string& reporter);

    // Records where the pointer went over the screen named `outputName`, for the scene shown there to take at its next round
    // if it follows it (SceneStatus::followsPointer). Throws InvalidRequest for a bad name or a position outside the screen;
    // a name no monitor answers to is dropped there, not refused, as it is told without m_stateMutex. Not persisted. Returns
    // whether the last scene round took the pointer there for a scene that follows it, when the caller wakes the render
    // worker; any other is still kept as where the pointer is, for a scene that comes to follow it.
    bool setOutputPointer(const std::string& outputName, const we::Pointer& pointer);

    // Sets when this monitor's video stops on the picture it shows, by PauseMode name. Throws
    // InvalidRequest for a bad id or an unknown name. Survives every wallpaper change. All or
    // nothing up to the queued save, which is then waited on without an answer, as requestWallpaper()
    // does: a failed write is reported in persistence health. The caller wakes the render worker.
    // Idempotent. Returns whether the setting changed.
    bool setMonitorPause(int monitorId, const std::string& mode);

    // Records what the screen named `outputName` reports about its windows: what holds the focus
    // there, and whether a window there is maximized. Not persisted. A screen that has
    // never reported, or whose reporter `client` has since left the bus, is taken to have neither,
    // so the focus modes play until a report says otherwise. At most one screen holds the focus: a
    // report of some focus here ends any other screen's, as a report of none from it would, and
    // leaves its maximized window recorded. Throws as setOutputVisible() does. The caller wakes the
    // render worker. Idempotent.
    void setOutputFocus(const std::string& client, const std::string& outputName, ScreenFocus focus,
                        bool windowMaximized);

    // Drops every focus report `client` made, because it left the bus. Returns whether any went,
    // which may have ended a pause, so the caller wakes the render worker.
    bool forgetOutputFocus(const std::string& client);
    // Likewise its visibility reports. Returns whether a screen's answer changed.
    bool forgetOutputVisibility(const std::string& client);

    // Records whether another application is fullscreen on the screen named `outputName`. Each reporter's
    // latest word stands until it leaves the bus or the name moves to another monitor, and one saying yes is
    // enough: the lock screen sees no windows. A screen nobody speaks for has none, though one whose reporter left
    // the bus keeps a Stop in force until one is reported there again, for kStopUnansweredFor at most. Not
    // persisted. Throws as setOutputVisible() does. Returns whether the screen's answer changed, or it was the last
    // one a daemon still starting waited for, when the caller wakes the render worker.
    bool setOutputFullscreen(const std::string& outputName, bool fullscreen, const std::string& reporter);
    // Drops every such report `client` made. Returns whether a screen's answer changed. Before
    // forgetOutputVisibility() for the same client, whose reports say whether the window was covering.
    bool forgetOutputFullscreen(const std::string& client);

    // Records all `reporter` knows of the displays: by connector name, whether each is asleep. One that disconnected
    // in its sleep is among them while no other is awake. It replaces what the same reporter said before; empty,
    // it cannot tell. Any saying a display is asleep is enough, and one nobody speaks for is awake. Not persisted,
    // and a name may be one no monitor answers to. Throws InvalidRequest for a name the shared validator rejects and
    // for more displays than kMaxMonitors. Returns whether any of it moved, or it was the last word a daemon still
    // starting waited for, when the caller wakes the render worker.
    //
    // Apart from setOutputVisible(), which the same reporter also answers with no: that says a picture is not
    // seen, which stops its wallpaper and soon its decoder; this says why, which the user has a setting for.
    bool setOutputsAsleep(const std::map<std::string, bool>& outputs, const std::string& reporter);
    // Drops what `client` said, which is kept as LeftAsleep where it was the last to speak, and that it asked for
    // pictures. Returns whether the caller wakes the render worker.
    bool forgetOutputsAsleep(const std::string& client);

    // Sets what every screen does while another application is fullscreen on any of them, by OtherAppAction
    // name. Throws InvalidRequest for an unknown one. Persisted, saved and waited on as setSound() is. The
    // caller wakes the render worker. Returns whether the setting changed.
    bool setOtherAppFullscreen(const std::string& action);
    // The same of what every screen does while another application plays audio, by OtherAudioAction name. The
    // sound server is connected to, and left, on the clock round the caller's wake brings.
    bool setOtherAppAudio(const std::string& action);
    // The same of what a screen does while its display is asleep, by DisplayAsleepAction name.
    bool setDisplayAsleep(const std::string& action);
    // The same of what every screen does while the computer runs on battery, by BatteryAction name, and the
    // system bus for UPower.
    bool setOnBattery(const std::string& action);

    // Switches sound on or off for every screen, above each screen's own setting. Persisted, saved
    // and waited on as setMonitorPause() does, all or nothing up to the queued save. Returns whether
    // the setting changed. Idempotent.
    bool setSound(bool on);

    // The same for one monitor, below the global setting and above its wallpaper's `mute`. Survives
    // every wallpaper change. Throws InvalidRequest for a bad id.
    bool setMonitorSound(int monitorId, bool on);

    // Sets the most pictures a second every screen draws of a moving wallpaper that is not a video, one of
    // kFrameRates or kScreenFrameRate; a monitor's own setting replaces it there. Throws InvalidRequest for
    // any other value. Persisted, saved and waited on as setSound() is. The caller wakes the render worker.
    // Returns whether the setting changed.
    bool setFrameRate(int rate);

    // The same for one monitor, above the global setting; 0 drops the monitor's own so the global one
    // applies again. Survives every wallpaper change. Throws InvalidRequest for a bad id or a rate that
    // is neither 0 nor a setting setFrameRate() takes.
    bool setMonitorFrameRate(int monitorId, int rate);

    // The glow of Wallpaper Engine scenes on every screen, by PostProcessing name. Throws InvalidRequest for
    // an unknown one. Persisted, saved and waited on as setSound() is. `redraw` gets every monitor whose scene
    // the change shows in, owed a pass that only draws again, for the caller to post. Returns whether the
    // setting changed.
    bool setPostProcessing(const std::string& action, std::vector<int>& redraw);
    // Throws InvalidRequest for one setTextureResolution() would. Any thread.
    static void requireTextureResolution(const std::string& action);
    // How large the pictures of scenes are held, by TextureResolution name: changed only where every scene on
    // screen can be drawn with it, which are built here, so it takes as long as they do. Otherwise throws why,
    // the setting and every picture as they were. A scene on screen is one whose picture is up, its screen
    // hidden or not. While the wallpapers are stopped (Stop) none is built, and the
    // setting changes at once, unless a picture still up is of a scene past its limit with it. Whatever is not
    // built here is when next needed, and fails then like any. The save is queued and not waited on, as drawing
    // would wait too.
    // Larger pictures are built beside the old ones, with all their first frame needs, and take over once all
    // are there. For smaller ones the old are given back first, once everything but the memory is known to do,
    // and built again should the new fail after all; a moving scene stands still meanwhile.
    // `redraw` as above, also where it throws, with the scenes that had failed for themselves or for memory.
    // On the render thread and outside any pass, giving way through `other` as renderPending() does.
    bool setTextureResolution(const std::string& action, std::vector<int>& redraw, OtherWork* other = nullptr);
    // The frame rate of every screen and the post-processing of a Preset, by its name: one change, saved whole
    // or not at all. A monitor's own frame rate stays. Otherwise as setPostProcessing(); the caller wakes the
    // render worker.
    bool setPreset(const std::string& name, std::vector<int>& redraw);

    // Has what the scripts of the scene item in `folder` keep (localStorage) for the screen named `outputName`, and what they
    // keep for all screens together, forgotten for good, as Wallpaper Engine's Reset does. Every scene whose scripts had either
    // starts over at the clock's next round, on any screen, each with what that screen keeps for itself; one that keeps nothing
    // plays on. Screens on which that item failed or stands still, which no round draws again, are tried once more: they are put
    // in `redraw`, for the caller to post. Throws InvalidRequest for a name the shared validator rejects.
    void forgetSceneData(const std::string& folder, const std::string& outputName, std::vector<int>& redraw);

    // Whether scenes' pictures are drawn from their compressed copies, by PictureCompression name. Throws
    // InvalidRequest for an unknown one. Persisted, saved and waited on as setSound() is. A scene on screen takes
    // the change at the clock's next round, built again beside what it shows; the caller wakes the render worker.
    // Returns whether the setting changed.
    bool setPictureCompression(const std::string& action);
    // Whether scenes are told what plays on the computer, by MediaIntegration name. `redraw` as setPostProcessing(), with the
    // scenes that take notice of it, so that one standing still shows no song any more either; the caller wakes the render worker.
    bool setMediaIntegration(const std::string& action, std::vector<int>& redraw);
    // The folders of Wallpaper Engine scene items of the library, to be got ready in the background: shaders
    // compiled and pictures compressed (ScenePreparer). Replaces the list given before. `whole`: they are every
    // one, so what is kept for any other may be removed; a list read while part of the library could not be is
    // not. Nothing without Config::pictureCacheDir. Any thread.
    void prepareScenes(std::vector<std::string> folders, bool whole);
    // Has the preparer begin (ScenePreparer::start()). Call once, after the bus name is held: it counts the last
    // run's death in records a running daemon owns. Without a thread for it, nothing is got ready.
    void startPreparing();

    // Records how many times a second the screen named `outputName` refreshes, 0 for not known. Not
    // persisted: a rate left from another session would cap a screen that has since changed below what
    // it shows. Until the plugin or the app reports one, a video and kScreenFrameRate take it as
    // kUnknownScreenRate, and any other setting is drawn as it is. Kept by name as a size is.
    // Throws InvalidRequest for a name the shared validator rejects or a rate refreshRateError()
    // refuses, and UnknownOutput for a name no monitor answers to. Returns whether the recorded rate
    // changed, when the caller wakes the render worker.
    bool setOutputRefreshRate(const std::string& outputName, double rate);

    // Records what the consumer named by `client` says it can import, and returns the monitors
    // to re-post so their images are rebuilt against it. GPU-free, like requestWallpaper: the
    // set is applied on the render thread at the next render.
    //
    // The daemon cannot answer this for itself -- Vulkan's importable bit describes Vulkan, and
    // the importer is EGL in another process -- so the consumer reports and the exporter
    // intersects. Frames already exported keep their layout until re-rendered, which is why
    // this returns work rather than doing it.
    //
    // `client` is the caller's DBus unique name. Several consumers may report at once and every
    // one of them has to be able to read the frame, so what takes effect is the intersection.
    // The name is also what forgetImportModifiers() later withdraws: a set that outlived its
    // reporter would narrow the exporter on behalf of a process that no longer exists.
    //
    // Throws InvalidRequest for a format this daemon does not export, an implausibly long list,
    // or a set that leaves no layout every reporting consumer can read. Idempotent: an
    // unchanged intersection reports no change and no monitors.
    ImportModifierUpdate setImportModifiers(const std::string& client, uint32_t drmFormat,
                                           const std::vector<uint64_t>& modifiers);

    // Drops what `client` reported, because it left the bus. Widening the intersection cannot
    // invalidate an image, but it does un-block a monitor the departed consumer's set left with
    // no frame at all -- and nothing else will ever retry it.
    ImportModifierUpdate forgetImportModifiers(const std::string& client);

    // Applies the config file's wallpapers, returning the monitor ids to post to the worker.
    // Call once. Writes nothing: a repair it computed is held for writeRepairedConfig().
    std::vector<int> restoreSaved();

    // Starts the processor check of each video among `monitorIds`, which restoreSaved() returned, handing it the
    // answer the scan record holds for its path. Call once, after recordStartingVideos() and before their renders
    // are posted: a scan rewrites the scan record and names its video in the playing record, both the running
    // daemon's. Throws std::bad_alloc.
    void startRestoredScans(const std::vector<int>& monitorIds);

    // Moves an unreadable config aside, or copies one whose rows this run rejected or is about
    // to rewrite, and records the outcome in the persistence health. Separate from the
    // constructor because it writes, and a duplicate instance must not touch the running
    // daemon's config: call once, after the bus name is held.
    void preserveUnreadableConfig();

    // Queues the repair restoreSaved() computed. Does not wait: the caller holds the bus name
    // and has no event loop yet, and the writer reports a failed write on stderr itself. Call
    // once, after preserveUnreadableConfig(), which copies the bytes this rewrite replaces.
    void writeRepairedConfig();

    // Replaces the playing record the last run left with the counts restoreSaved() carried forward,
    // and holds it open until this manager is destroyed. Call once, after restoreSaved() and after
    // the bus name is held: it overwrites state a running daemon owns.
    void recordStartingVideos();

    // Stops counting deaths, because an orderly stop has begun; the counts stay. Call as the stop
    // starts, not at the end of teardown, which the stop deadline may cut short. Idempotent;
    // destruction does it too.
    void endPlayingRecord();

    // Removes the record of where videos stood that restoreSaved() read, so a start after this run
    // does not resume from it. Call once, after the bus name is held: it is the running daemon's.
    void forgetResumeRecord();

    // Whether the planned restart is due: Config::restartAfter has passed and no screen has been seen
    // for Config::restartQuiet, and no wallpaper is heard. A screen is seen while a consumer holds one of its
    // monitor's images, it has not reported itself undrawn -- see setOutputVisible() -- and no fullscreen
    // application covers it, whatever the wallpapers do about one. When due, writes the resume record
    // and calls Config::onPlannedRestart, after which this answers nothing again; a failure before that
    // call has returned is asked about again after Config::restartQuiet. Otherwise returns when
    // to ask again, or nothing while only a change of what is seen can make it due: the caller is woken
    // for those. Render worker thread only; never throws.
    std::optional<std::chrono::steady_clock::time_point> planRestart(std::chrono::steady_clock::time_point now) noexcept;

    // Writes a save still waiting for later changes to join it, bounded by the write deadline, and at the same time what the
    // scripts of scenes keep, within kStorageFlushLimit of `stopBegan`, when the daemon was asked to stop: a bus call under way
    // then may have used some of that up. Call before the teardown, for endPlayingRecord()'s reason; destruction does it too,
    // in what is then left of that time.
    void flushConfig(std::chrono::steady_clock::time_point stopBegan = std::chrono::steady_clock::now()) noexcept;

    // Called on the config writer's thread whenever a write returns, which is when the persistence
    // health snapshot() reports can change without any call; empty stops it. See
    // ConfigWriter::onWritten for the lock rule.
    void onConfigWritten(std::function<void()> written) { m_writer.onWritten(std::move(written)); }

    // Called on the scan's thread, or on the render thread with m_gpuMutex held, whenever a video wallpaper's
    // processor_decoding may have changed; never with m_stateMutex held. Empty stops it: see ChangeNotice.
    void onProcessorDecodingChanged(std::function<void()> changed) { m_processorNotice.set(std::move(changed)); }

    // Called on the render thread with m_gpuMutex held, never m_stateMutex, when a render, a playing video
    // or a scene's clock has changed what GetStatus reports of a monitor's picture: its SceneStatus, the
    // first for a wallpaper included, or its last_error appearing, changing or clearing; and when every
    // screen stops, or starts again, for a fullscreen application or for the displays' sleep. Once per render or
    // clock round that changed one, never for one that changed nothing. Not for a request's own change,
    // which the request announces. Empty stops it: see ChangeNotice.
    void onPictureReportChanged(std::function<void()> changed) { m_pictureReportNotice.set(std::move(changed)); }

    // Renders the monitor's current request, on the render worker's thread and never the DBus
    // one. rendered=true only when the frame is still the one that was asked for: a request
    // arriving mid-render supersedes this one, and committing anyway would flag the monitor as
    // holding pixels of the previous wallpaper. Failures land in lastError; nobody is waiting.
    //
    // Building a scene or decoding a still gives `other` its turns, between its steps and while it waits,
    // and ends early, with the request left owing, once the screen has been given another wallpaper or
    // the worker is stopping (PassBreaks). Without `other` nothing else runs meanwhile.
    RenderOutcome renderPending(int monitorId, OtherWork* other = nullptr);

    // Moves every playing video on by at most one picture, on the render worker's thread: decodes
    // the next picture of one whose picture is on screen, and shows one whose next picture is due.
    // A video plays only while its monitor is settled -- showing a frame of this wallpaper with no
    // render owed -- so a request or a resize stops it until that render has run. Never touches
    // requestSeq: a picture is not a render anyone asked for. Failures land in lastError, as a
    // render's do, and stop that video. Also frees the kept still images whose time has run out.
    ClockRound advanceVideo(std::chrono::steady_clock::time_point now);

    // What asks the render worker for a clock round when something only a round acts on changes off
    // its thread -- a video's sound found to be there or gone, a picture decoded ahead. Set by the
    // worker while it runs and emptied before it stops; must not block, nor call into this manager.
    // Any thread.
    void setClockWake(std::function<void()> wake);

    // Whether the device this manager built has been lost and Config::onDeviceLost, which the loss
    // has already called, is set: the process is stopping for it. Permanent: the device is built
    // once and never rebuilt. Without a handler a lost device only fails renders, which is what
    // in-process tests that inject a loss rely on. Render worker thread.
    bool stopsForLostDevice() const;

    // Exports the monitor's most recent frame as a fresh fd. An empty handle means nothing was
    // handed over, with `reason` saying which state that is; a thrown exception means the
    // export itself went wrong.
    //
    // A successful export records `client` -- its DBus unique name -- as holding that image,
    // and no render draws into a held image. The claim ends at ReleaseBuffer or when the client
    // leaves the bus, and nowhere else.
    //
    // Every bound on the holds is a refusal, reported as NoFreeImage: the hand-over that would
    // take the producer's last free image, the one past kMaxHeldPerClient, the one from a
    // consumer past kMaxHoldersPerMonitor, and a second consumer's first where the ring cannot be
    // made deep enough for two (deepenRingLocked()). Nothing may be taken back from a consumer that could
    // still be sampling it, so declining the request is the only bound that does not risk
    // drawing into an image being read. One past kMaxDescriptorsPerClient is refused as
    // TooManyDescriptors, before any of those.
    //
    // The default is for a caller that is not a bus peer, and it records no claim: there would
    // be no name to withdraw it under, and a claim nothing can end takes an image out of the
    // ring for the life of the daemon. A frame exported that way can be redrawn under its
    // reader.
    //
    // `onTimeline` is the caller saying it can wait on its acquire timeline for this picture. The
    // picture carries a value only then, and only while `client` holds a live one; otherwise a new
    // binary semaphore. The consumer chooses per request, so a timeline it never received or could
    // not import cannot leave it with a value it has no way to wait on.
    //
    // `knownBuffers` are the images the caller says it can still draw. The memory descriptor is
    // left out only when the image handed over is one of them and the picture carries an acquire,
    // since waiting on that is what tells the caller's driver the memory holds a new picture. Asked
    // per request and never remembered: a consumer drops imports on its own, and only it knows.
    // Throws InvalidRequest past kMaxKnownBuffers.
    //
    // An export is not yet a delivery: a hand-over counts as someone collecting this monitor's
    // pictures -- what keeps a video playing -- only once its reply is out, so one that never
    // reaches its caller cannot keep a video decoding. The caller follows every export that
    // returns a handle with handoverDelivered() or withdrawHandover().
    //
    // A failed export takes its own hand-over back. When that ends the claim, the image is
    // reported as a release reports it: the renders now owed go into `toRender`, and `announce`,
    // when given, receives the frames to announce. Both are filled only on that path, before the
    // throw, so a caller must act on them in its catch.
    //
    // Once the export has succeeded nothing in here throws, so a claim recorded is always one whose
    // handle reaches the caller.
    FrameExport exportCurrentFrame(int monitorId, const std::string& client, bool onTimeline,
                                   const std::vector<uint64_t>& knownBuffers, std::vector<int>& toRender,
                                   std::vector<FrameAvailable>* announce = nullptr);

    // The hand-over exportCurrentFrame() made to `client` reached it, which is what counts as this
    // monitor's picture being collected. True when this monitor's video or scene session has served
    // this consumer before: one of many a second, not worth a log line. Call on the render worker,
    // before it runs another export.
    bool handoverDelivered(int monitorId, const std::string& client) noexcept;

    // Throws InvalidRequest for a list exportCurrentFrame() would refuse, so a bus handler can
    // refuse it before queueing.
    static void requireKnownBuffers(const std::vector<uint64_t>& knownBuffers);

    // Gives back `client`'s hand-overs of one image numbered up to `handover`, the newest it says it
    // has read and stopped reading. The claim ends only when that covers the newest hand-over made;
    // a later one, whose reply crossed the release, keeps it -- the consumer is about to read it.
    // Returns the monitors whose deferred render should be retried now that an image may be free.
    // Silent about a claim it does not hold: a consumer releasing twice, or releasing one
    // already dropped for it, is not making an error. Throws InvalidRequest for a bad monitor id
    // and for a hand-over number never issued.
    //
    // `announce`, when given, receives the monitors holding a frame a consumer can still read --
    // the freed image has to be published, or a consumer refused for want of one never learns it
    // may ask again. A monitor can be in both: a redraw at a new size is owed while the frame it
    // replaces is still served.
    //
    // Wakes the clock when this leaves a monitor held by nobody, which can make planRestart() due, or by one
    // consumer of several, whose ring is then deeper than it needs (settleRingsLocked()). Only then: a playing
    // video's pictures are released one per frame while the next is held.
    std::vector<int> releaseBuffer(const std::string& client, int monitorId, uint64_t bufferId, uint64_t handover,
                                   std::vector<FrameAvailable>* announce = nullptr);

    // The same for every image on every monitor, because `client` left the bus. Without it a
    // consumer that crashed holding a frame would keep that image out of the ring forever --
    // and plasmashell restarts are routine, while this daemon does not. Wakes the clock as
    // releaseBuffer() does.
    std::vector<int> forgetHeldBuffers(const std::string& client, std::vector<FrameAvailable>* announce = nullptr);

    // Takes back the hand-over exportCurrentFrame() recorded for `handle`, because its reply never
    // reached the bus: that reply's descriptors only, and the claim itself only if no earlier
    // hand-over is outstanding. Nothing if a release or departure ended the claim meanwhile. Returns, announces and
    // wakes the clock as releaseBuffer() does when the claim ends.
    //
    // Call on the render worker, before it runs another export: the undo is exact only while no
    // other export can have ended and re-created this claim.
    std::vector<int> withdrawHandover(int monitorId, const std::string& client, const FrameHandle& handle,
                                      std::vector<FrameAvailable>* announce = nullptr);

    // A descriptor for `client`'s acquire timeline, created on its first request and kept until it
    // leaves the bus. It only makes the timeline available: a picture carries a value on it only
    // when the request for that picture asks. Each call is a new copy of the same timeline, and a
    // connection is sent at most kMaxTimelineCopiesPerClient of them, so a consumer keeps and
    // duplicates the one it has rather than asking again. The timeline counts as one descriptor
    // against kMaxDescriptorsPerClient until the consumer leaves, however often it is sent: no call
    // gives a copy back, so counting each would only ever grow. GPU work: call from the render
    // worker, and follow a descriptor that reached its caller with timelineCopyDelivered().
    // Throws TimelineUnavailable, TimelineLimitReached, TimelineCopyLimitReached,
    // DescriptorLimitReached, and GpuFailure when the driver fails.
    int acquireTimelineFd(const std::string& client);

    // The descriptor acquireTimelineFd() returned is out on the bus, which is what counts against
    // kMaxTimelineCopiesPerClient: a reply that failed to send leaves nothing in the bus's table.
    // Call on the render worker, before it runs another acquireTimelineFd(): the limit's check and
    // this count are one step only while nothing runs between them.
    void timelineCopyDelivered(const std::string& client) noexcept;

    // `client` has left the bus, so its timeline goes. Only marked here, under the state lock; the
    // GPU thread destroys it at its next export or registration. Posting a worker task per
    // departure instead would let short-lived bus clients fill the bounded queue and refuse frame
    // requests. Bus thread.
    void forgetAcquireTimeline(const std::string& client);

    // A request from `client` queued on the render worker can create state for it -- a hold, a
    // timeline -- after it has left the bus, and the departure that should end that state has then
    // already been handled. These close that window. admitRequest() runs on the bus thread before
    // the post; noteRequestDone() when an admitted request has been answered or refused, and
    // returns true when `client` left while it was queued and this was its last: the departure is
    // then applied again, over whatever the requests created. noteDeparted() runs with the
    // departure. Bounded by the worker's queue.
    //
    // The same count is the client's share of that queue: a request finding kMaxQueuedRequestsPerClient
    // already waiting is not admitted, and nothing is counted for it. FirstRefusal opens a run of
    // refusals, which ends after kRequestRefusalQuiet without one or when the client leaves.
    enum class Admission { Admitted, Refused, FirstRefusal };
    [[nodiscard]] Admission admitRequest(const std::string& client);
    [[nodiscard]] bool noteRequestDone(const std::string& client);
    void noteDeparted(const std::string& client);

    // One consistent snapshot of everything GetStatus reports. Deliberately not two accessors:
    // separate lock acquisitions let a render commit in between, producing a reply that claims
    // no GPU beside a monitor that already has a frame.
    struct Snapshot {
        GpuStatus gpu;
        DaemonHealth health;
        std::map<int, MonitorStatus> monitors;

        // Connector name -> monitor id. Its own field: a named monitor need not have a
        // wallpaper.
        std::map<std::string, int> outputs;

        // Every monitor holding a wallpaper or a pause setting.
        std::map<int, PauseStatus> pause;

        OtherAppFullscreenStatus otherAppFullscreen;
        OtherAppAudioStatus otherAppAudio;
        DisplayAsleepStatus displayAsleep;
        // Every screen is stopped, for whichever reason.
        bool stopped() const { return otherAppFullscreen.stopped || displayAsleep.stopped; }
        OnBatteryStatus onBattery;
        SceneQualityStatus sceneQuality;

        // The global sound setting; nothing for a value a newer build wrote, applied as on.
        std::optional<bool> sound = true;

        // Every monitor holding a wallpaper or a sound setting.
        std::map<int, MonitorSoundStatus> monitorSound;

        // The global frame-rate setting; nothing for a value a newer build wrote, applied as the default.
        std::optional<int> frameRate = kDefaultFrameRate;

        // Every monitor holding a wallpaper or a frame-rate setting, or answering to a screen name.
        std::map<int, MonitorFrameRateStatus> monitorFrameRate;
    };
    Snapshot snapshot() const;

    // Private with a single friend rather than public: a claim any caller could revoke would
    // let a second server stamp its own bind failure over one that is serving.
private:
    friend class HttpServer;

    // Called from HttpServer's constructor with the bind result, from its serving thread
    // if the accept loop later dies, and from its registration on the way out. `detail` names
    // the port bound, or why none is.
    void recordConfigServer(bool listening, const std::string& detail);

    // Retracts a live record on the way out, and only that. A bind failure or a dead accept
    // loop already named its own cause, and that diagnosis is the only place a port conflict
    // is reported at all.
    void recordConfigServerShutdown(const std::string& detail);

    bool tryAttachConfigServer();
    void detachConfigServer();

public:
    // The renderer's validation-warning counter, or null before a device exists. Shared so it
    // outlives this manager and its Device, which is when the layer emits its teardown
    // complaints. Not surfaced by GetStatus: both take m_gpuMutex, which a render holds for its
    // whole duration, so status would wait on an image decode.
    std::shared_ptr<const std::atomic<int>> validationCounter() const;
    bool validationLayerActive() const;

private:
    // What withHandover() decided. One value with three states rather than a flag beside a
    // maybe-filled list: `holds` is meaningless unless the hand-over was allowed.
    struct Handover {
        enum class Outcome { Granted, AlreadyHeld, Refused };

        std::vector<BufferHold> holds;  // the claims that would be in force; empty if Refused
        Outcome outcome = Outcome::Refused;
        uint64_t previous = 0;  // the claim's newest hand-over before this one, if AlreadyHeld
    };

    // One consumer of one monitor, as both the refusal log and the hand-over log remember it. Two
    // times, because a slot is asked two different things: whether its holder is still there, and
    // whether a line about it is due again.
    struct ConsumerReport {
        std::string client;
        std::chrono::steady_clock::time_point heard;
        std::chrono::steady_clock::time_point logged;
    };

    // Whether `client` is worth a line now, recording it if so. At most kMaxHoldersPerMonitor
    // consumers are remembered, so peer-chosen bus names cannot size the list, and one that cannot
    // be given a slot is reported not at all -- which is what bounds the log when more consumers
    // than slots take turns on one monitor. Every call keeps the caller's slot, and a slot goes to
    // a newcomer only once its holder has been silent for `interval` or has left the bus.
    // The cost is deliberate: while four consumers keep reading one monitor, a fifth is never
    // named, which is one missing line rather than a stream of false ones.
    //
    // Periodic reports a consumer that already holds a slot again once per interval: a refusal
    // still happening is still worth saying. Once reports it only when it takes a slot, since
    // starting to read is a single event. The caller's lock is whichever one guards `reports`.
    enum class Repeat { Periodic, Once };
    static bool reportConsumer(std::vector<ConsumerReport>& reports, const std::string& client, Repeat repeat,
                               std::chrono::steady_clock::time_point now,
                               std::chrono::steady_clock::duration interval);

    // Who answers for a failure: the file, the daemon, or the daemon for want of a resource that
    // closing a session can give back -- memory, a decoder, a descriptor.
    enum class Fault { File, Daemon, Shortage };

    // What a path named when a session opened it, so a screen asking for the same path later joins
    // that session only while the path still names those bytes: a file rewritten in place must not
    // be shown from a decoder opened on what it held before.
    using FileIdentity = wallpaperx::FileIdentity;

    struct MonitorState {
        std::string type;
        std::string path;
        // Changed without a new request, so a playing video keeps its session through a change.
        WallpaperProperties properties;

        // Counts accepted requests, where generation counts completed renders: the worker
        // snapshots requestSeq before rendering and refuses to commit if it has moved.
        uint64_t requestSeq = 0;

        // The requestSeq already rendered for, successfully or not: what makes renderPending()
        // idempotent per request. The worker's queue can legitimately hold a monitor twice, and
        // a second pass would burn a generation and re-announce a frame already imported.
        uint64_t servicedSeq = 0;

        // The requestSeq by which a file chosen for a scene was chosen again: one not serviced yet looks at them afresh.
        uint64_t filesAgainSeq = 0;

        // Counts the times this monitor was given a wallpaper, where requestSeq counts renders
        // owed: a resize or an import-modifier report bumps that one and leaves this alone. What
        // a retained decode session belongs to, since it may survive a re-post but never a new
        // wallpaper -- and comparing paths instead would call a file rewritten in place the same
        // wallpaper, leaving a decoder open on bytes that are gone.
        uint64_t wallpaperSeq = 0;
        // A client's apply of a scene whose restart has not been done: the apply's first pass that is not deferred or
        // held back by a stop starts the scene over on every screen showing it (restartAppliedSceneLocked), and clears
        // this whether it got that far or failed before. restoreSaved() moves wallpaperSeq alone, so a wallpaper
        // restored restarts nothing.
        struct RestartOwed {
            uint64_t wallpaperSeq = 0;
            // When the apply was asked for.
            std::chrono::steady_clock::time_point requested;
        };
        std::optional<RestartOwed> restartOwed;

        // The latest unbroken run of requestSeq bumps made by a layout change alone: those in
        // (from, to]. It stands only while `to` is still requestSeq, so any other bump ends it.
        struct RelaidRun {
            uint64_t from = 0;
            uint64_t to = 0;
        } relaid;

        uint64_t generation = 0;
        // The generation of the first picture of the wallpaper `forSeq` names; of an earlier one until the present has a picture.
        struct FirstDrawn {
            uint64_t forSeq = 0;
            uint64_t generation = 0;
        } firstDrawn;
        bool hasFrame = false;
        // The layout the committed frame was drawn with. Meaningless unless hasFrame.
        Placement shownPlacement;
        std::string lastError;
        Fault lastErrorFault = Fault::File;  // meaningless while lastError is empty
        // What a still's path named when its failed pass began, nothing when it could not be asked.
        // Meaningless while lastError is empty, and for a failure that was not a still's pass.
        std::optional<FileIdentity> failedStillFile;

        // The saved request was not applied because the last run died applying it, or because
        // kPlaybackDeaths deaths were caught while playing it, and no pass may decode it -- a
        // re-post for any other reason must not either. Set only by restoreSaved(), cleared only
        // by requestWallpaper(): a client asking for this wallpaper again is a different statement
        // from a config being restored.
        bool quarantined = false;

        // Copied from the target at commit time, so status() can report the frame's size
        // without touching GPU state and therefore without waiting behind a render.
        uint32_t width = 0;
        uint32_t height = 0;

        // The memory layout the committed frame was built with, copied at commit time for the
        // same reason as the size: a bus handler must decide whether a new import-modifier
        // report invalidates this frame without taking the GPU lock. kDrmModifierInvalid means
        // the frame was exported as an opaque fd, which carries no layout for a report to
        // exclude. Meaningless unless hasFrame.
        uint64_t frameModifier = kDrmModifierInvalid;

        // Who is reading which of this monitor's images. The one authority on it: which images
        // a render may draw into is derived from this list rather than recorded a second time.
        // Emptied whenever the ring is rebuilt, since the ids then name images that are gone.
        std::vector<BufferHold> holds;

        // Renders refused for want of a free image since the last committed frame. Reset by a
        // commit, so it reads as how far behind this monitor is now rather than as a total.
        // Reads zero for as long as the reserve holds -- a non-zero count means a hand-over got
        // past exportCurrentFrame()'s refusal, so it is a report on that invariant and not on
        // the consumers. What a consumer holding images produces is refusedHandovers below.
        uint32_t deferredRenders = 0;

        // Hand-overs refused since the last one served. Reset by a hand-over rather than by a
        // commit, because what it reports on is the consumers and not the renders: a monitor
        // that keeps committing while this climbs is one whose images are not coming back.
        uint32_t refusedHandovers = 0;

        // When each consumer's refusal was last reported. Kept beside the count rather than derived
        // from it: the count is one number for the monitor, and which consumer was refused is what
        // the report is about.
        std::vector<ConsumerReport> refusalsReported;

        // The consumers this monitor's current video or scene session has handed a picture to, so the log
        // records a consumer starting to read rather than every picture it takes; a single name
        // would not do, since two readers would each find the other there. About the session, and
        // emptied when this monitor joins one. Kept here and not on the session so a consumer leaving
        // the bus can be forgotten under this lock alone: the bus thread must never wait on m_gpuMutex.
        std::vector<ConsumerReport> served;

        // When this monitor published a picture that nothing has collected since, or nothing while
        // its newest picture is in a consumer's hands. The evidence that something is looking, and
        // deliberately anchored to the OLDEST uncollected picture: "time since the last hand-over"
        // is the file's own frame interval, or the span of the pictures skipped, which can be seconds, so
        // a slow video would have declared its own consumer gone between two pictures.
        //
        // A refusal does not clear it: a consumer that has stopped giving images back asks at
        // display rate and is refused every time, so counting a refusal as collection would keep a
        // frozen screen decoding at display rate.
        std::optional<std::chrono::steady_clock::time_point> uncollectedSince;

        // What a screen reporting it is being drawn again buys. It has to buy something, or a
        // stopped video would wait for a hand-over that only a picture can prompt -- but the report
        // is a peer's word, so it is worth one picture and no more: it lapses as soon as this
        // monitor publishes one, and whether the consumer then takes that picture is what says
        // whether playback goes on. It takes effect at most once per unwatchedAfter, since the
        // report is free to send; without that, a client that collects nothing would keep a decoder
        // running at the file's full rate by saying hidden and then shown again.
        //
        // It carries no deadline of its own: only a picture can spend it, and a monitor waiting on
        // a GPU that has just failed or on a decode session slot may take longer than any deadline
        // to publish one -- after which no further report would come, the screen already being
        // drawn. What bounds it instead is resumeCreditStands(): it counts only while this monitor
        // holds a video or scene that can still publish that picture.
        struct ResumeCredit {
            // When it comes due. Never earlier than the report that granted it, and later than that
            // when the report landed inside the interval since the last one.
            std::optional<std::chrono::steady_clock::time_point> at;
            // This monitor's generation when it was granted; any picture since has spent it.
            uint64_t generation = 0;
        };
        ResumeCredit resumeCredit;

        // Where the wallpaper `forSeq` names stood when this monitor left its session keeping its
        // picture, so the session that replaces it starts on the picture that stayed on screen. Held
        // here because the session is gone; spent by the next session this monitor opens or joins.
        // `file` is the session's: a position means nothing in other bytes, whatever the path names now.
        struct ReleasedAt {
            uint64_t forSeq = 0;
            StreamPosition shown;
            std::optional<FileIdentity> file;
            // VideoSession::passStart() then: a session opened at `shown` never sees the first picture.
            std::optional<std::chrono::nanoseconds> passFirst;
        };
        std::optional<ReleasedAt> releasedAt;

        // The wallpaper whose file held a single picture: it is on screen and there is nothing
        // after it, so no clock advances it and no session is opened to play it. Keyed by
        // wallpaperSeq for ReopenBudget's reason, and held here rather than on the session
        // because the session is freed while the fact stays true.
        uint64_t parkedWallpaperSeq = 0;
        // Why the parked wallpaper `forSeq` names gave no sound when it was wanted, so its released
        // session is not opened again for nothing. Silent: the file has none, and it is never opened
        // again for it. Failed: what failed may not fail again, so it is opened again while the
        // reopen budget lasts, and the record is spent by that reopen. Keyed as parkedWallpaperSeq is.
        struct NoSound {
            enum class Why { Silent, Failed };
            uint64_t forSeq = 0;
            Why why = Why::Silent;
        };
        NoSound noSound;

        // Reopens the clock has spent on the wallpaper `forSeq` names. Keyed by the wallpaper
        // rather than reset when one arrives: a count whose key names a wallpaper this monitor no
        // longer holds has nothing to say about the one it does, so no caller has to remember to
        // clear it.
        struct ReopenBudget {
            uint64_t forSeq = 0;
            uint32_t failures = 0;   // against kPlaybackRetries
            uint32_t shortages = 0;  // against kShortageRetries, and never the file's

            // Spends one reopen after `failure` from the allowance it belongs to; false once spent.
            bool spend(Fault failure);
        };
        ReopenBudget reopens;

        // How long the wallpaper `forSeq` names has played in this run: the gaps between consecutive
        // clock pictures, each drawn on time. `lastShown` is dropped whenever play stops -- the
        // screen reported hidden, the clock finding it not playing, a failure, a new session -- so
        // no stop, however short, adds anything. `cleared` once it reached Config::cleanPlayAfter
        // and its death count was cleared.
        struct CleanPlay {
            uint64_t forSeq = 0;
            std::chrono::steady_clock::duration played{};
            std::optional<std::chrono::steady_clock::time_point> lastShown;
            bool cleared = false;
        };
        CleanPlay cleanPlay;

        // What decides the video's processor_decoding. Set afresh for every video wallpaper given.
        ProcessorUse processorUse;

        // What the scene `forSeq` names was found to be when a pass last drew it here.
        struct SceneBuilt {
            uint64_t forSeq = 0;
            SceneStatus status;
            // Its renderer's glowKind() and texturesUnder(), known also once that is given back.
            we::GlowKind glow{};
            std::array<std::optional<uint64_t>, std::size(kTextureResolutions)> texturesUnder;
            // Its files, as its session had opened them.
            SceneItemFiles opened;
            // Every setting the user chose a file for, and that file; empty where it is not shown.
            std::map<std::string, std::string> chosen;
            // What its scripts keep, known also once they are gone: one forgotten since is of a picture to be drawn anew.
            we::ScriptStorage storage;
            // The item's sounds were started over for that: once, as another screen may have begun them again before this is drawn.
            bool soundsStartedOver = false;
        };
        SceneBuilt sceneBuilt;

        // Where the clock of the scene `forSeq` names stood when this monitor's session was freed or
        // closed, or when it left one, so the session built for it next carries on from there. Only
        // for a monitor a pass has shown that scene on (sceneBuilt). `moves`: the picture was due to
        // change, so a session is built again as soon as this monitor plays, as one is for a scene that follows the
        // music while it is told of it; a scene with nothing due keeps its picture with none. `seconds` is nothing where an apply
        // started the scene over, or a reset of its data on another screen: the screen takes the time of a session showing it then,
        // or 0. It is 0 where the data forgotten was this screen's. `pointer`: what that session's
        // renderer knew of the pointer over this monitor, for the next one's; nothing where the scene starts over, or was shared.
        struct SceneLeftAt {
            uint64_t forSeq = 0;
            std::optional<double> seconds;
            bool moves = false;
            std::optional<we::PointerKept> pointer;
        };
        std::optional<SceneLeftAt> sceneLeftAt;

        // Its picture is of a scene whose scripts' data was forgotten since: one to start over.
        bool showsForgotten() const { return sceneBuilt.forSeq == wallpaperSeq && sceneBuilt.storage.forgotten(); }
    };

    // Creates the Device and target manager on first use, so a machine with no working Vulkan
    // still starts and reports a clean error. Called with m_gpuMutex held.
    void ensureGpu();

    // Both called with m_gpuMutex held, and both drop the monitor's holds and frame when they
    // change which images exist: a claim on an image that has been freed names an id nothing
    // will ever hand out again.
    // ensureTargets() answers whether it replaced the images. It makes the ring kLeastDepth deep; the consumers
    // make it deeper, below. One that a stop left with an image several hold is made deep enough for them, or replaced
    // where that cannot be.
    bool ensureTargets(int monitorId, OutputSize size);
    void releaseTarget(int monitorId);

    // Whether this monitor has images at `size`, which ensureTargets() then keeps, adding any missing from
    // the set. Caller must hold m_gpuMutex.
    bool targetsSized(int monitorId, OutputSize size) const;

    // A ring is ringDepthFor() the consumers that hold images of it: made deeper before a second one is handed its
    // first, and as deep as for one again once that has been alone for a while. Where a second one came or was refused
    // it is one of these, guarded by m_gpuMutex:
    struct RingShared {};
    struct RingAlone {
        std::chrono::steady_clock::time_point since;
    };
    // The images for it could not be made, for want of memory or by a fault of the GPU. Only settleRingsLocked() ends this, and tells
    // everyone who was refused: once they are made, or a stop has left the one image that is anyone's.
    struct RingShort {
        std::chrono::steady_clock::time_point again;
        std::chrono::seconds wait{};
        // After the longest wait they were told all the same: nobody having asked by `again`, that is the last try.
        bool lastCall = false;
    };
    using RingState = std::variant<RingShared, RingAlone, RingShort>;
    // Makes the ring as deep as `client` and those that hold images of it need; false where that cannot be and `client`
    // holds none. One that is RingShort already is tried again only by the clock. May move the images. Caller must hold
    // m_gpuMutex and not m_stateMutex.
    bool deepenRingLocked(int monitorId, const std::string& client);
    enum class Relief;
    // That attempt, whoever asks; `wait` is RingShort's after a failure.
    bool refillRingLocked(int monitorId, std::chrono::seconds wait, Relief relief);
    // The rest of the above, once a round: rings made shallower, the images that took out of them freed once the GPU has
    // finished with them, and those that are short tried again.
    // Caller must hold m_gpuMutex and not m_stateMutex.
    void settleRingsLocked(std::chrono::steady_clock::time_point now, ClockRound& round);

    // One attempt at renderPending()'s work. `superseded` means a newer request overtook it before
    // it committed. `rebuilt` is set when this attempt replaced the images. Caller must hold
    // m_gpuMutex.
    struct RenderPass {
        RenderOutcome outcome;
        bool superseded = false;
    };
    RenderPass renderPassLocked(int monitorId, bool& rebuilt, OtherWork* other);

    // How a pass gives way (pass_breaks.h).
    class PassBreaks;

    struct VideoSession;
    // A screen a session draws. A monitor is a member of at most one session, for the wallpaper
    // `wallpaperSeq` names.
    struct VideoSessionMember {
        int monitorId = 0;
        uint64_t wallpaperSeq = 0;
        // Where the picture on that screen lies in the file, once known: the position it joined or
        // was opened at, then each picture its session draws there.
        std::optional<StreamPosition> shown;
    };

    // Publishes the frame just drawn into `target` laid out as `drawnWith`, returning its generation,
    // or records why a render or a picture produced none. Caller must hold m_stateMutex.
    uint64_t commitFrameLocked(MonitorState& state, const OffscreenTarget& target, const Placement& drawnWith);
    // Whether every request since `seq` was a layout change alone. Caller must hold m_stateMutex.
    static bool relaidOnlySince(const MonitorState& state, uint64_t seq);
    // `stillFile` is a still's pass's, for MonitorState::failedStillFile.
    void recordFailureLocked(MonitorState& state, const std::string& error, Fault fault,
                             std::optional<FileIdentity> stillFile = std::nullopt);

    // What a failed render or picture was: the message, and who answers for it. Built by
    // rethrowing, so every site sorts the same three kinds the same way rather than carrying its
    // own copy of the order. Call from inside a catch of std::exception.
    struct RenderFailure {
        std::string error;
        bool daemonFault = false;
        // The GPU itself, so the caller re-records GPU health -- under whichever lock it holds.
        bool gpuFault = false;
        // A host or device resource ran out: freeing something may make the same work possible.
        bool exhausted = false;

        Fault fault() const { return exhausted ? Fault::Shortage : daemonFault ? Fault::Daemon : Fault::File; }
    };
    static RenderFailure classifyFailure();

    // The reopens this monitor's current wallpaper has spent, zeroed if the count was another
    // wallpaper's. Caller must hold m_stateMutex.
    static MonitorState::ReopenBudget& playbackBudgetLocked(MonitorState& state);

    // Records that the held picture was just drawn. One drawn more than its own interval at
    // `speed` after it was due -- a stall, not jitter -- restarts the schedule from `now`, so a long stall is not
    // followed by pictures shown back to back.
    static void markShown(VideoSession& session, std::chrono::steady_clock::time_point now, double speed);

    // Credits `state`'s wallpaper with the play since its last clock picture, for the picture shown at
    // `now` -- nothing when that one was not `onTime`. True exactly once per wallpaper, when that play
    // first reaches Config::cleanPlayAfter. Caller must hold m_stateMutex.
    bool creditCleanPlayLocked(MonitorState& state, std::chrono::steady_clock::time_point now, bool onTime) const;

    // The screens creditCleanPlayLocked() has just answered true for, whose death counts save()
    // clears in the playing record. Saved on destruction too, so a throw between the credit and the
    // save cannot leave one marked as given and never written. save() blocks on the state
    // directory: declare this, and call that, outside m_stateMutex.
    class CleanPlayCredits {
    public:
        explicit CleanPlayCredits(PlayingRecord& record) : m_record(record) {}
        CleanPlayCredits(const CleanPlayCredits&) = delete;
        CleanPlayCredits& operator=(const CleanPlayCredits&) = delete;
        ~CleanPlayCredits() { save(); }

        // At most once per monitor between saves, which a round's one frame per screen keeps to.
        void add(int monitorId) noexcept {
            if (m_count < m_monitors.size()) m_monitors[m_count++] = monitorId;
        }
        void save() noexcept {
            for (std::size_t i = 0; i < m_count; ++i) m_record.clear(m_monitors[i]);
            m_count = 0;
        }

    private:
        PlayingRecord& m_record;
        std::array<int, kMaxMonitors> m_monitors{};
        std::size_t m_count = 0;
    };

    // advanceVideo() for one session: when it next needs a round, or nothing while none of its
    // screens is playing. Each picture is drawn into every screen playing it. Screens that no longer
    // hold the wallpaper they joined for leave first, and so do those whose speed has moved away from
    // the session's, keeping their picture for a session of their own. Appends to `round` what it
    // showed and what it left owed. A decode dropping pictures on the way to its next one stops at
    // `catchUpUntil`, having dropped at least one, and carries on next round. Caller must hold
    // m_gpuMutex.
    std::optional<std::chrono::steady_clock::time_point> advanceSessionLocked(
        uint64_t sessionId, std::chrono::steady_clock::time_point now,
        std::chrono::steady_clock::time_point catchUpUntil, ClockRound& round);

    // A CatchingUp session caught up in one go, for a pass that must draw now. A failure that gives the
    // position up closes the session and opens the file again at its first picture; any other closes it
    // and is rethrown. `blame` is the pass's own playingBlameLine(). Throws what videoSessionLocked() throws.
    VideoSession& caughtUpSessionLocked(int monitorId, VideoSession& session, const std::string& path,
                                        uint64_t wallpaperSeq, bool keepsPicture, const std::string& blame);

    // Whether `failure`, met by a CatchingUp session on its way to its saved position, gives that
    // position up so the file plays from its first picture: a content error, since the position may be
    // what failed, or a shortage, since only an open runs under retryOnShortageLocked(). Logs when
    // it does. The caller has closed the session; the open that follows starts at the first picture,
    // the position having been spent by the one before.
    static bool givesUpPosition(int monitorId, const RenderFailure& failure);

    // The ends of a decode session and of a monitor's place in one, all on the GPU thread with
    // m_gpuMutex held. A routine teardown -- a screen gone dark, an eviction, a wallpaper replaced --
    // re-enters ffmpeg and the driver but blames nothing: it is not the file's content running, so
    // a death in it must not refuse a working wallpaper. A caller that holds a record keeps it.
    void closeVideoSessionLocked(uint64_t sessionId);

    // The same for a session freed only to have its memory back, which the next session for the
    // same wallpaper resumes from: it records each screen's picture as its MonitorState::releasedAt.
    // Takes m_stateMutex.
    void releaseVideoSessionLocked(uint64_t sessionId);

    // The same after `failure` broke the session, freed under `blame` -- the session's own line when
    // null -- only when the failure was the file's: freeing a pipeline on a device that has just
    // failed can itself crash the driver, and that death says nothing about the video. The members in
    // `failing` are the caller's to report. Every other member still holding its wallpaper keeps its
    // picture and resumes at it, as after a release -- from the first picture if the session was still
    // catching up, since that position may be what failed; reopenVideosLocked() posts those that play.
    // After a GPU fault they lose their frames too, with nothing posted. Returns the members. Takes
    // m_stateMutex.
    std::vector<VideoSessionMember> closeFailedVideoSessionLocked(uint64_t sessionId, const RenderFailure& failure,
                                                                  const std::bitset<kMaxMonitors>& failing,
                                                                  const std::string* blame = nullptr);

    // Takes `monitorId` out of its session, closing the session if no screen is left in it. With
    // `keepPosition` the picture it shows is recorded as its releasedAt, as a release does. Takes
    // m_stateMutex.
    void leaveVideoSessionLocked(int monitorId, bool keepPosition);

    // Keeps this monitor in its session only if a pass for this wallpaper would draw with it. Called
    // before the branches that draw or release a target, so no type and no failure leaves a decoder
    // and its picture pool open for a file nothing shows.
    void dropStaleVideoSessionLocked(int monitorId, std::optional<Drawable> kind, uint64_t wallpaperSeq);

    // The session drawing `monitorId` and its key; a null session when it has none. Caller must hold
    // m_gpuMutex.
    struct VideoSessionRef {
        uint64_t id = 0;
        VideoSession* session = nullptr;
    };
    VideoSessionRef videoSessionOfLocked(int monitorId);

    // Points the session's blame at its first member, the screen a death while the clock works on it
    // is counted against. Costs a compare when it already does; a rebuild that fails is tried again
    // at the next call.
    static void blameFirstMember(VideoSession& session) noexcept;

    // Whether every member still showing the session's wallpaper asks for the session's speed. Until
    // it does, the session's own round has a speed change to apply, so no screen joins or merges into
    // it. Caller must hold m_stateMutex.
    bool speedSettledLocked(const VideoSession& session) const;

    // Folds sessions playing the same file at the same settled speed into one, so a screen that left
    // to keep its own picture, or to play at another speed, rejoins the others' playback -- once a
    // screen of either moves: until then a stopped screen keeps the picture it left for. Caller must
    // hold m_gpuMutex and not m_stateMutex.
    void mergeSharedSessionsLocked();

    // The request whose committed frame a video of `wallpaperSeq` still shows, or nothing when it
    // shows something else: no frame, a render owed, another wallpaper since, or a file with one
    // picture. Caller must hold m_stateMutex.
    std::optional<uint64_t> currentSeqLocked(int monitorId, uint64_t wallpaperSeq) const;

    // The same, watched and not paused: what the clock advances, and what decides a session is worth
    // reopening. Eviction deliberately asks the narrower pair instead -- currentSeqLocked() and
    // screenDrawnLocked() -- because a consumer that has not fetched for a moment must not cost its
    // screen the decoder it is visibly playing. Caller must hold m_stateMutex.
    std::optional<uint64_t> playingSeqLocked(int monitorId, uint64_t wallpaperSeq) const;

    // Whether this monitor's wallpaper is set "paused", or its pause setting, against what its screen
    // last reported, stops its video now. Caller must hold m_stateMutex.
    bool pausedBySettingLocked(int monitorId) const;
    // That, seen or not, or another application's audio or the battery has it paused in plain sight: drawn, and
    // neither under a fullscreen application, on a display asleep nor stopped. Caller must hold m_stateMutex.
    bool pausedInSightLocked(int monitorId) const;
    // That, or other applications have it paused or stopped. Caller must hold m_stateMutex.
    bool pausedLocked(int monitorId) const;

    // Which fullscreen windows a question is about: every one reported, or those with nothing drawn over them.
    // A reporter whose own wallpaper is hidden, while another process that reports no fullscreen window speaks
    // for the screen too, is behind a lock screen, its windows with it.
    enum class Fullscreen { Reported, Covering };
    // What the settings yieldLocked() weighs have a monitor's wallpaper do now, weakest first.
    enum class Yield { Nothing, Mute, Pause, Stop };
    // The strongest any setting about other applications, its display's sleep or the battery comes to on this
    // monitor: a further one is another term of it. Caller must hold m_stateMutex.
    Yield yieldLocked(int monitorId, Fullscreen which = Fullscreen::Covering) const;
    // The same of what leaves the screen unseen, or its picture unmoving whoever looks: a stop in force, a
    // fullscreen application or its display's sleep. Caller must hold m_stateMutex.
    Yield yieldOutOfSightLocked(int monitorId, Fullscreen which) const;
    // The same of each setting alone. Caller must hold m_stateMutex.
    Yield yieldToFullscreenLocked(int monitorId, Fullscreen which) const;
    Yield yieldToSleepLocked(int monitorId) const;
    Yield yieldToAudioLocked() const;
    Yield yieldToBatteryLocked() const;
    // Whether scenes are not got ready, nor take their copies: while every wallpaper is stopped, or paused on
    // battery or with every display asleep. Caller must hold m_stateMutex.
    bool preparationHeldLocked() const;
    // Likewise for m_pictureCompression and m_mediaIntegration.
    PictureCompression pictureCompressionLocked() const;
    MediaIntegration mediaIntegrationLocked() const;
    // The strongest of those that hold for every screen alike. Caller must hold m_stateMutex.
    Yield yieldEverywhereLocked() const;
    // Saves a setting about other applications, `setting` being its member, and waits for the save. Returns
    // whether it changed. Caller must not hold m_stateMutex.
    bool commitOtherAppSetting(std::string& setting, std::string json);
    // The action in force for m_otherAppFullscreen. Caller must hold m_stateMutex.
    OtherAppAction otherAppFullscreenLocked() const;
    // Likewise for m_otherAppAudio, m_displayAsleep and m_onBatterySetting.
    OtherAudioAction otherAppAudioLocked() const;
    DisplayAsleepAction displayAsleepActionLocked() const;
    BatteryAction onBatteryLocked() const;
    // Likewise for m_postProcessing and m_textureResolution.
    PostProcessing postProcessingLocked() const;
    TextureResolution textureResolutionLocked() const;
    // Runs `commit`, a commitLocked() that may change the post-processing, with m_stateMutex held, and waits
    // for the save; `redraw` as setPostProcessing() gives it. Returns whether anything changed. Caller must not
    // hold m_stateMutex.
    template <class Commit>
    bool commitGlow(Commit commit, std::vector<int>& redraw);
    // Has every scene drawn again whose glow is drawn otherwise than with `before`: asks for its pass and adds
    // it to `redraw`, which must have room for every monitor. Caller must hold m_stateMutex.
    void requestGlowLocked(PostProcessing before, std::vector<int>& redraw) noexcept;
    // The same of every scene but those `same` says, of their MonitorState::SceneBuilt, the change does not touch.
    template <class Same>
    void requestScenesLocked(std::vector<int>& redraw, Same same) noexcept;
    bool anyFullscreenLocked(Fullscreen which) const;
    bool fullscreenOnLocked(int monitorId, Fullscreen which) const;
    // Runs `change`, which may move what yieldLocked() or screenDrawnLocked() answers, and tells
    // noteDrawnChangeLocked() of each monitor the two together stopped or let go: a stop and its end between
    // two clock rounds is not counted as played, and a video let go may show a picture even though its last
    // was never collected. Caller must hold m_stateMutex.
    template <class Change>
    void changeStandstillLocked(Change&& change);

    // OtherAppAction::Stop or DisplayAsleepAction::Stop, settled. inForce(): nothing is loaded or drawn, and each
    // monitor keeps no more than the picture it shows. `cause`: what last asked for it; a fullscreen application
    // where both do, so that the displays waking under one changes nothing. `differsSince`: since when being in
    // force or not has not been what the settings and the reports ask for; nothing while it is. Every screen
    // stands still from the moment Stop is asked for until it is no longer in force. `unanswered`: screens a fullscreen application covered when its reporter
    // left the bus, each counted as covered until one is reported there again, or until the time given:
    // plasmashell starting again during a game must not load everything under it, and says there is none until
    // it has listed the windows.
    //
    // `phase` is moved only by settleStopLocked() and the constructor, so a pass finds it changed only across its own
    // breaks. A daemon starting with either setting on Stop is Starting until its reporters have had time to
    // speak (Config::awaitReports): one restarted during a game, or while the displays sleep, would otherwise load
    // everything only to free it. That ends as any stop does, so a screen nobody speaks for, such as an unplugged
    // one, holds it no longer than that; hearLocked() has it end sooner, once all it waits for is heard.
    struct Stop {
        enum class Phase { Ended, Starting, InForce };
        enum class Cause { Fullscreen, Asleep };
        Phase phase = Phase::Ended;
        Cause cause = Cause::Fullscreen;
        bool inForce() const { return phase != Phase::Ended; }
        // What the wallpapers are stopped for; nothing while they are not, or only Starting.
        std::optional<Cause> carriedOutFor() const { return phase == Phase::InForce ? std::optional(cause) : std::nullopt; }
        std::optional<std::chrono::steady_clock::time_point> differsSince;
        std::map<std::string, std::chrono::steady_clock::time_point> unanswered;
    };
    // What asks for it now, if anything does. Caller must hold m_stateMutex.
    std::optional<Stop::Cause> stopWantedLocked() const;
    // Whether all a starting daemon waits for has been said: for the one setting on Stop, of every screen with a
    // wallpaper whether a window is fullscreen there; for the other, anything of the displays, as one report names
    // them all. Caller must hold m_stateMutex.
    bool startHeardLocked() const;
    // changeStandstillLocked() for a report, ending the wait if it was the last word waited for. Returns whether it
    // was. Caller must hold m_stateMutex.
    template <class Report>
    bool hearLocked(Report&& report);
    // Puts Stop in force or ends it once that has been asked for long enough, posting what was held back,
    // and while it is in force gives back all it can. Caller must hold m_gpuMutex and not m_stateMutex.
    void settleStopLocked(ClockRound& round);
    void giveBackEverythingLocked();

    // A condition the wallpapers give way to, as last followed. Held: in force from the start, before anything
    // was read, so that it being found true is no change and its end is not told as the condition ending. Unread:
    // not in force, before anything was read, where the first reading is followed at once.
    enum class Condition : unsigned char { Absent, Present, Held, Unread };
    static constexpr bool inForce(Condition condition) {
        return condition == Condition::Present || condition == Condition::Held;
    }

    // Another application playing audio, settled; the rest as in Stop. A daemon starting with Mute or Pause
    // in force starts with it Held, or a wallpaper's sound would be heard over the other's meanwhile. Unread while
    // the setting is off, and until the sound server has told what plays once it is turned on or a hold has run
    // out unanswered.
    struct OtherAudio {
        Condition heard = Condition::Unread;
        std::optional<std::chrono::steady_clock::time_point> differsSince;
    };
    // Listens to the sound server while the setting asks for it and only then, and follows what it says once
    // that has stood long enough, or at once where nothing was read before. Caller must hold m_gpuMutex and not
    // m_stateMutex.
    void settleOtherAudioLocked(ClockRound& round);
    // Watches for the battery while the setting asks for it and only then, and follows what UPower says at
    // once: unlike sound, a change of power source does not come and go within seconds. A daemon starting with
    // Pause chosen starts with it in force until the watch's first look has ended. Caller must hold m_gpuMutex
    // and not m_stateMutex.
    void settleBatteryLocked(ClockRound& round);
    // Follows the media players while the setting lets it and a scene on screen takes notice of them, and only then. Caller
    // must hold m_gpuMutex and not m_stateMutex.
    void settleMediaLocked(ClockRound& round);
    bool anySceneFollowsMediaLocked() const;
    // Hears what plays while `wanted`, a scene seen and playing taking notice of it, and for Config::soundKeptFor
    // after. Caller must hold m_gpuMutex and not m_stateMutex.
    void settleSoundLocked(ClockRound& round, bool wanted);
    // What scenes are given of the sound at `now`: silence while nothing hears it. Caller must hold m_gpuMutex.
    we::SoundLevels soundToTellLocked(std::chrono::steady_clock::time_point now) noexcept;
    // What scenes are to be told of now: not enabled while the setting is off, and null until a player has said
    // something. Caller must hold m_gpuMutex and not m_stateMutex.
    std::shared_ptr<const we::MediaState> mediaToTellLocked();

    // A watcher a setting needs, made and ended by keepWatcherLocked().
    template <class Watcher>
    struct Watched {
        // Null while the setting does not ask for it. Written under m_gpuMutex and m_stateMutex, read under either.
        std::unique_ptr<Watcher> watcher;
        // Not made again before this, once making it failed. Guarded by m_gpuMutex.
        std::chrono::steady_clock::time_point notBefore{};
        // Where one no longer wanted ends. Guarded by m_gpuMutex.
        std::jthread ending;
    };
    // Keeps `watched` while `wanted()` says the setting asks for it, and ends it elsewhere, with `wanted()` having
    // cleared what it fed, once not. Then gives `follow(watcher, now)` the watcher, null where it could not be
    // made, to follow; it returns what changed, for the log, or null. `what` names the failure to make one.
    // `wanted` and `follow` run under m_stateMutex, the making outside it as its thread may start connecting.
    // Caller must hold m_gpuMutex and not m_stateMutex.
    template <class Watcher, class Wanted, class Follow>
    void keepWatcherLocked(Watched<Watcher>& watched, const char* what, Wanted wanted, Follow follow,
                           ClockRound& round);
    // Whether a state that is not what is asked for has been so for `settle`, when it is to change;
    // `differs` is whether it is not. Until then, asks for a round at that time.
    static bool settled(std::optional<std::chrono::steady_clock::time_point>& differsSince, bool differs,
                        std::chrono::steady_clock::time_point now, std::chrono::steady_clock::duration settle,
                        ClockRound& round);

    // Whether this monitor would be heard as long as its wallpaper runs (motionLocked()). Caller must hold m_stateMutex.
    bool soundHeardLocked(int monitorId) const;
    // Whether this monitor would be heard but for its focus, which it lost less than kFocusHandOver
    // before `now` with no screen taking it since. Caller must hold m_stateMutex.
    bool soundLingersLocked(int monitorId, std::chrono::steady_clock::time_point now) const;
    // The sound switches and the wallpaper's own mute let this monitor be heard. Caller must hold
    // m_stateMutex.
    bool soundAllowedLocked(int monitorId) const;

    // Ends the clean-play stretch of a monitor that is paused now. Called by every change that can
    // pause one, so a pause and its end landing between two clock rounds is not counted as played.
    // Caller must hold m_stateMutex.
    void endPlayIfPausedLocked(int monitorId);

    // Whether anything can see this monitor: its screen is being drawn and nothing it published is
    // sitting uncollected. Reads the clock itself, so no caller can ask with a stale one. Caller
    // must hold m_stateMutex.
    bool watchedLocked(int monitorId, const MonitorState& state) const;
    // When watchedLocked() turns false with nothing but time passing; nothing when time alone never
    // turns it. Caller must hold m_stateMutex.
    std::optional<std::chrono::steady_clock::time_point> unwatchedAtLocked(const MonitorState& state) const;

    // Whether this monitor's resume credit is unspent and could still be spent: it holds a frame of
    // a video that has more than one picture, or of a scene something moves in or that follows the
    // music, which may stand still all the same: advanceScenesLocked() asks for its picture. Anything
    // else -- a still, a one-picture file, a scene nothing changes in, a failed render -- will never
    // publish the picture that spends it, and would read as watched for ever. Caller must hold m_stateMutex.
    bool resumeCreditStands(const MonitorState& state) const;
    // Of a scene freed while it held this monitor's wallpaper, whether it has a picture of its own to come: one that
    // moves, or follows the music while the daemon tells of it. Only such a one is built again (advanceScenesLocked()).
    // Nothing for a monitor with no scene freed so. Caller must hold m_stateMutex.
    std::optional<bool> freedSceneMovesLocked(const MonitorState& state) const;

    // Whether the screen bound to this monitor is being drawn, which is true of one that has never
    // said otherwise. Caller must hold m_stateMutex.
    bool screenDrawnLocked(int monitorId) const;

    // Whether any monitor's picture may be in front of someone: a consumer holds one of its images, its
    // screen has not reported itself undrawn, and no fullscreen application covers it. Caller must hold
    // m_stateMutex.
    bool anyScreenSeenLocked() const;
    // That, or a wallpaper's sound is playing, which a restart would cut. Caller must hold m_gpuMutex and
    // m_stateMutex.
    bool restartNoticedLocked() const;

    // Records that a hand-over delivered to `client` collected this monitor's newest picture, which
    // is what makes it watched, and returns handoverDelivered()'s answer. Nothing for an unnamed
    // caller: a diagnostic poll no claim can be charged to must not keep a video decoding. `seenAgain`: set
    // to collectedLocked()'s answer. Caller must hold m_gpuMutex and not m_stateMutex.
    bool recordDeliveredLocked(int monitorId, const std::string& client, bool& seenAgain) noexcept;
    // The newest picture was collected. True where the screen had counted as unwatched, which the clock is to
    // hear of: nothing else may bring a round for a scene that only sounds. Caller must hold m_stateMutex.
    bool collectedLocked(MonitorState& state) const;
    // wakeClock() at scope exit if `owed`: declared before the locks it must not be called under.
    struct ClockWakeAtExit {
        WallpaperManager& manager;
        bool owed = false;
        ~ClockWakeAtExit();
    };

    // Posts the videos that would be playing if they had a decode session: one whose session was
    // freed while nobody was looking, and -- only when this round freed one, so a failure cannot
    // spin -- one that never got a session because every slot was taken. Caller must hold
    // m_gpuMutex and not m_stateMutex.
    void reopenVideosLocked(std::chrono::steady_clock::time_point now, bool freedSession, ClockRound& round);

    // Closes the least recently drawn session whose monitor is not playing, to make room for
    // another. False when every open session is playing, which is the only case a caller cannot
    // resolve. Caller must hold m_gpuMutex and not m_stateMutex.
    bool evictIdleVideoSessionLocked();

    // When a video or scene session that stopped being wanted at `idleSince` -- set to `now` when
    // it only just did -- gives back what it holds: the paused wait while one of its screens is
    // paused in plain sight, else the idle one, which a fullscreen application gets as any other
    // screen hidden does. Caller must hold m_gpuMutex.
    std::chrono::steady_clock::time_point idleReleaseAt(std::optional<std::chrono::steady_clock::time_point>& idleSince,
                                                        std::chrono::steady_clock::time_point now, bool paused) const;

    // What a shortage may be relieved with, besides images out of every ring, the canvases and text pictures scenes have
    // replaced and the memory their canvases are to move out of, which always go first. Kept stills give back only video memory; an idle session gives back a
    // scene's textures, or a video's decoder and the file descriptor it holds. An attempt holding a
    // session pointer must not close one of that kind, since the session it closes may be that one; a pass
    // with a scene marks it as not idle first.
    enum class Relief { KeptStills, KeptStillsThenIdleScene, KeptStillsThenIdleSession };

    // Runs `attempt`, and each time it fails for want of a resource, frees the next of what there is --
    // the images taken out of rings, then what scenes replaced or are to move out of, each waiting for the frames
    // drawn with it; then, as `relief` allows, every kept still, one idle scene session, with what that leaves the others
    // to move out of, and one idle video session, each step once; the scene first since its picture stays and it is
    // rebuilt from cached shaders -- and runs it again. A scene freed
    // does not spare the video: they give back different things. What the last attempt throws
    // propagates, and what a failed device throws at the wait. Caller must hold m_gpuMutex and not
    // m_stateMutex.
    template <typename Attempt>
    void retryOnShortageLocked(Relief relief, Attempt&& attempt) {
        retryOnShortageLocked(
            relief, [](void* held) { (*static_cast<std::remove_reference_t<Attempt>*>(held))(); }, &attempt);
    }
    // The same, for a caller in either source file: `attempt(context)` is the attempt.
    void retryOnShortageLocked(Relief relief, void (*attempt)(void*), void* context);

    // The three ends of a kept still image, all with m_gpuMutex held: every one, for memory, answering
    // whether there was any; one for anything but this still wallpaper, called beside
    // dropStaleVideoSessionLocked() for its reason; and those past their time, folding the earliest
    // left into `round.nextDue`.
    bool dropKeptStillsLocked();
    void dropStaleKeptStillLocked(int monitorId, std::optional<Drawable> kind, uint64_t wallpaperSeq);
    void releaseExpiredStillsLocked(std::chrono::steady_clock::time_point now, ClockRound& round);

    // The session to draw this monitor's video with: the one it is in; else one already playing the
    // same file at the same speed, which it joins; else one opened and decoded into -- so a re-post
    // costs the blit of the picture already held. One opened where a released session stood is left
    // CatchingUp, with nothing decoded. `keepsPicture`: the monitor is not playing, so one holding a
    // picture of its own to return to opens a session at that picture rather than join one showing
    // another. Never advances a session that exists: that is advanceVideo()'s alone. ensureGpu()
    // and this pass's dropStaleVideoSessionLocked() must have run: a session found here is reused
    // without asking which wallpaper it was opened for. Throws what VideoPipeline's constructor and
    // decodeNext() throw, retaining nothing when it does.
    VideoSession& videoSessionLocked(int monitorId, const std::string& path, uint64_t wallpaperSeq,
                                     bool keepsPicture);

    // Drops every claim on a monitor whose images have just been freed or replaced, and the
    // frame they held: hasFrame promises an export that the images it names still exist. Takes
    // m_stateMutex itself, so the caller must hold only m_gpuMutex.
    void forgetImages(int monitorId);

    // The size the screen bound to this monitor reported, if it has. Caller must hold
    // m_stateMutex.
    std::optional<OutputSize> reportedSizeLocked(int monitorId) const;
    // The name of the screen this monitor is, or null where none was given. Caller must hold m_stateMutex, for as
    // long as it reads the name.
    const std::string* outputNameLocked(int monitorId) const;
    // The same, "" for none.
    std::string screenNameLocked(int monitorId) const;

    // What this monitor is drawn at: the reported size, else the configured default. Caller
    // must hold m_stateMutex.
    OutputSize targetSizeLocked(int monitorId) const;

    // Re-requests a monitor whose drawing size is no longer `before`, appending it to `toRender`.
    // Bumping requestSeq is what keeps a render already under way at the old size from
    // committing. Cannot throw once `toRender` has room for one more. Caller must hold
    // m_stateMutex.
    void redrawIfResizedLocked(int monitorId, OutputSize before, std::vector<int>& toRender);

    // Drops what names no monitor answers to reported, until no more than kMaxMonitors of each are
    // held. Caller must hold m_stateMutex.
    void pruneOutputReportsLocked();

    // The memory, unless `sendMemory` is false, and its acquire -- a value on `timeline` when the
    // consumer has one, a new binary semaphore otherwise -- or neither and a throw with the GPU
    // health recorded. Caller must hold m_gpuMutex, which is what keeps `target` and `timeline`
    // alive across the export.
    FrameHandle exportHandle(const OffscreenTarget& target, AcquireTimeline* timeline, bool sendMemory);

    // The images `monitorId` has handed out and not got back. Caller must hold m_stateMutex.
    std::vector<uint64_t> heldBuffersLocked(int monitorId) const;

    // The claims that would be in force if `client` were handed `bufferId` as hand-over `handover`, in
    // a reply carrying `descriptors`, or Refused when a cap stands in the way. `client` must not be
    // empty, and `handover` must be newer than every number recorded. Pure, and it only ever adds:
    // its result is both what the reserve is tested against and what is stored, so the admission
    // test cannot disagree with the bookkeeping, and no caller can end a claim through it.
    static Handover withHandover(std::vector<BufferHold> holds, const std::string& client, uint64_t bufferId,
                                 uint64_t handover, uint32_t descriptors);

    // Gives back `client`'s hand-overs of `bufferId` numbered up to `handover`, as releaseBuffer()
    // describes. Reports whether that ended the claim. Caller must hold m_stateMutex.
    static bool releaseHandoversLocked(MonitorState& state, const std::string& client, uint64_t bufferId,
                                       uint64_t handover);

    // Takes back `record`, for a reply that was never sent: the claim ends if no earlier hand-over
    // is outstanding, and otherwise only its charge goes -- an image the client already held is one
    // it is still reading. Nothing if a release ended the claim meanwhile. Reports whether the claim
    // ended. Caller must hold m_stateMutex.
    static bool undoHandoverLocked(MonitorState& state, const std::string& client, uint64_t bufferId,
                                   const HandoverRecord& record);

    // Descriptors `client` has been sent and not given back, as kMaxDescriptorsPerClient counts
    // them. Caller must hold m_stateMutex.
    uint32_t descriptorsInFlightLocked(const std::string& client) const;

    // Whether `client` would pass kMaxDescriptorsPerClient with `more`. When it would, it is recorded
    // as refused and the result says whether that starts a new episode; when not, the episode
    // ends. Caller must hold m_stateMutex.
    struct DescriptorAdmission {
        bool admitted = true;
        bool firstRefusal = false;
    };
    DescriptorAdmission admitDescriptorsLocked(const std::string& client, uint32_t more);

    // Every id in `holds`, which nextUnheld() takes as its membership test. Duplicates are left
    // in: two consumers may hold the same image, and both claims are real.
    static std::vector<uint64_t> flattenHolds(const std::vector<BufferHold>& holds);
    // The same into `out`, replacing what it held: no allocation once it has grown to fit.
    static void flattenHolds(const std::vector<BufferHold>& holds, std::vector<uint64_t>& out);

    // What an image coming free on `monitorId` is worth: a render if one is owed, an announcement
    // if a readable frame exists. Caller must hold m_stateMutex.
    void reportFreedImageLocked(int monitorId, const MonitorState& state, std::vector<int>& toRender,
                                std::vector<FrameAvailable>* announce) const;

    // Reads the config on a thread this can walk away from. Linux gives no way to bound a
    // filesystem call -- a hard network mount is uninterruptible by design -- so the only
    // way to stop a stalled read holding startup is to stop waiting for it.
    LoadResult loadWithDeadline() const;

    // Whether a live monitor holds a wallpaper for this id. Caller must hold m_stateMutex.
    bool liveHolds(int monitorId) const;

    // The live state the persistence side needs, and all it needs. Read under
    // m_stateMutex wherever a render or a bus call could be running beside it.
    LiveWallpapers liveWallpapers() const;

    // What the next save writes: the kept rows merged with live state, and the root settings. Caller
    // must hold m_stateMutex.
    PersistedConfig configToWriteLocked() const;

    // What committing a persisted setting did. Skipped: unchanged and known to be on disk, so nothing
    // was queued. Rewritten: unchanged, but queued, since the file is not known to hold it.
    enum class SettingCommit { Skipped, Rewritten, Changed };
    // Puts `next` in a persisted setting and queues the save, all or nothing: a save that cannot be
    // queued puts the old value back and rethrows. The root's setting is text, empty for absent; a
    // monitor's is an entry in `settings`, nothing for absent. Caller must hold m_stateMutex, and
    // waits for the write after releasing it unless Skipped.
    SettingCommit commitSettingLocked(std::string& setting, std::string next);
    SettingCommit commitSettingLocked(std::map<int, std::string>& settings, int monitorId,
                                      std::optional<std::string> next);
    // Both through this: `exchange` swaps the old and new values, so calling it again undoes it.
    template <class Exchange>
    SettingCommit commitLocked(bool changed, Exchange exchange);

    // The persistence report, over that live state. Same locking rule.
    std::string keptDetail(const std::string& base) const;

    // Hands `entries` to the writer without waiting; a refusal or a missing thread reaches
    // persistence health through the writer's outcome. Never blocks, so a change can be queued
    // under m_stateMutex and undone there if this throws: nothing is handed over in that case.
    void queuePersist(PersistedConfig config);

    // The writer's bounded wait for what was last queued, throwing unless it is known to be on disk:
    // SavePending while the write has not come back, std::runtime_error when it failed, with the
    // write's own reason, sanitized, or `unsaved` when it gives none. Parks the calling thread for
    // up to the writer's deadline, so never under m_stateMutex or on the render thread -- and never at
    // startup, which is why restoreSaved()'s repair is only queued.
    void requirePersisted(const char* unsaved);
    // The same wait with no answer, for a caller that has already committed its change and so
    // must not throw, under the same rules.
    void awaitPersisted() noexcept;

    // Folds the writer's answer, and the losses outliving it, into a health copy rather
    // than m_health: the writer's thread cannot touch this object.
    void applyPersistOutcomeLocked(DaemonHealth& health) const;

    // Displaced: the bind took the name off another monitor, or took another name off this one.
    enum class BindResult { Unchanged, Bound, Displaced };

    // Binds a name to a monitor, releasing any binding either side already had. Caller must
    // hold m_stateMutex and must have validated the name.
    BindResult bindOutputLocked(int monitorId, const std::string& outputName);


    const Config m_config;
    const ConfigStore m_store;

    // Owns getting choices onto disk and answers whether they got there. Declared before
    // the state it reports on, so it outlives every path that asks.
    ConfigWriter m_writer;

    // The rows this run could not apply, and the tally of what the config lost.
    KeptRows m_kept{kMaxMonitors};

    // Everything from here to the mutexes is guarded by m_stateMutex, except the load results
    // below, which are written before the event loop starts and only read after.

    // What load() returned, until restoreSaved() consumes it.
    std::vector<PersistedWallpaper> m_restore;

    // The repair restoreSaved() computed, until writeRepairedConfig() takes it out.
    std::optional<PersistedConfig> m_repair;

    // The counts restoreSaved() carried forward, until recordStartingVideos() puts them on disk.
    // Written and read before the event loop starts.
    std::vector<PlayingVideo> m_startingVideos;
    PlayingRecord m_playing;

    // The planned restart while it is still to come; empty when it is off or has been asked for.
    // `unseenSince` is when planRestart() first found no screen seen, nothing while one is. Render
    // worker thread only.
    struct PlannedRestart {
        std::chrono::steady_clock::time_point at;
        std::optional<std::chrono::steady_clock::time_point> unseenSince;
    };
    std::optional<PlannedRestart> m_plannedRestart;

    // A copy of the pre-repair file exists. Written by preserveUnreadableConfig(), read by
    // writeRepairedConfig(); both run before the event loop.
    bool m_repairCopied = false;

    // A copy this run needed could not be taken, so the rewrite after it removed rows held
    // nowhere else. Sticky: a later write succeeding says nothing about what the first
    // destroyed, and health returning to ok is what hides it.
    bool m_preserveFailed = false;

    // What the load found, held for preserveUnreadableConfig() to act on later.
    bool m_loadPreservable = false;
    int m_loadMalformed = 0;
    std::string m_loadError;

    // Order matters: m_gpuMutex may be taken before m_stateMutex, never the reverse. m_pointerMutex is taken last of all, and
    // nothing is taken under it.
    mutable std::mutex m_gpuMutex;
    mutable std::mutex m_stateMutex;

    // What setOutputPointer() was told, by output name, apart from m_stateMutex: it comes at the frame rate, which the scene
    // round holds that through a draw at. Where it is now, and where it went since the round last took it there. A name no
    // monitor answers to goes at the round's end. Guarded by m_pointerMutex.
    struct PointerReports {
        we::PointerTrail<we::PointerOver> trail;
        we::Pointer last;
        // The last round took the trail for a scene that follows the pointer, so a report is worth waking the next. True for
        // a name no round has looked at yet, so that its first report wakes one, which decides.
        bool wanted = true;
    };
    std::map<std::string, PointerReports> m_pointers;
    // Another wallpaper is shown on that output from now on: where the pointer went before is not told to it, only where it is.
    void dropPointerTrail(const std::string& outputName);
    std::mutex m_pointerMutex;

    // Guarded by m_gpuMutex. Declaration order is destruction order reversed: targets
    // hold a Device&, so the Device must outlive them. Leaked instead of freed once a video's
    // decode thread was left running: before the video sessions, so that is known by then.
    OwnedDevice m_device;
    std::unique_ptr<OffscreenTargetManager> m_targets;
    // By monitor, of rings that a second consumer came to.
    std::map<int, RingState> m_rings;

    // Each consumer's acquire timeline, by DBus unique name. Split between the two locks: the list
    // and `departed` are m_stateMutex's, so the bus thread can mark a departure without touching the
    // GPU; the timeline object is created, signalled and destroyed only under m_gpuMutex. An entry is
    // removed only under both, which is what keeps a pointer the GPU thread holds valid. After
    // m_device, which the timelines reference.
    struct ConsumerTimeline {
        std::string client;
        std::unique_ptr<AcquireTimeline> timeline;
        bool departed = false;
        uint32_t copiesSent = 0;
    };
    std::vector<ConsumerTimeline> m_acquireTimelines;

    // Consumers refused by kMaxDescriptorsPerClient and not back under it since, so each run of
    // refusals is logged once. Entries go when the consumer is next admitted or leaves the bus.
    // Guarded by m_stateMutex.
    std::set<std::string> m_descriptorRefusals;

    // The number of the latest hand-over recorded, across every monitor and consumer; 0 before the
    // first. Guarded by m_stateMutex.
    uint64_t m_lastHandover = 0;

    // The live timeline `client` registered, or null. Caller holds m_gpuMutex and not m_stateMutex.
    AcquireTimeline* liveAcquireTimeline(const std::string& client);
    // Its entry, or null. Caller holds m_stateMutex; the pointer stays valid while m_gpuMutex is held.
    ConsumerTimeline* liveTimelineEntryLocked(const std::string& client);

    // Destroys the timelines of consumers that have left. Caller holds m_gpuMutex and not
    // m_stateMutex: a timeline whose last signal did not finish waits for it.
    void reapDepartedTimelinesLocked();

    // See admitRequest(). Guarded by m_stateMutex. An entry lives while its client has a request
    // admitted and unanswered, or is in a run of refusals and still on the bus.
    struct QueuedRequests {
        int count = 0;
        bool departed = false;
        std::optional<std::chrono::steady_clock::time_point> lastRefusal;
        bool refusing(std::chrono::steady_clock::time_point now) const;
    };
    // A run of refusals ends after this long without one.
    static constexpr std::chrono::seconds kRequestRefusalQuiet{10};
    std::map<std::string, QueuedRequests> m_queuedRequests;
    std::string m_resolvedShaderDir;

    // One open video file, looping, and the screens showing it at one speed: the decoder, its
    // picture pool, one converted picture and where that picture stands against the clock. Every
    // screen playing is drawn each picture its own rate shows, with its own placement into its own images; one that is
    // not keeps the picture it has. Held so a re-post -- a screen reporting its size, a consumer
    // reporting its layouts -- draws the held picture instead of rebuilding a decode session for
    // it. A resize keeps it: nothing in a session is sized to the target, since the blit that shows
    // the picture scales to whatever extent it is given.
    //
    // Guarded by m_gpuMutex and not m_stateMutex, which is why it cannot live in MonitorState: a
    // pipeline is GPU-thread-only, destruction included, while MonitorState is read by bus
    // handlers. Declared after the Device and the targets so it is destroyed before them, which is
    // also what frees the pipelines at shutdown -- on the thread ~WallpaperManager adopts, and
    // before the Device they were built on. Holds at most kMaxVideoSessions entries.
    struct VideoSession {
        using Member = VideoSessionMember;
        // Never empty while the session is in the map.
        std::vector<Member> members;
        // What its pictures are timed at; a member set to another speed leaves.
        double speed = 1.0;
        // Which draw this session was last wanted for, against m_videoSessionUse. Eviction picks
        // the smallest.
        uint64_t lastUsed = 0;
        // The file this pipeline opened, which its teardown is attributed to. Not a copy of a
        // monitor's path: that names what the monitor has been asked for since.
        std::string path;
        // Nothing when the path could not be asked about, which no screen then joins.
        std::optional<FileIdentity> file;
        // What names this session to the fatal-signal handler while the clock or the pipeline's
        // decode thread works on it: its first member's monitor and the path, so a death counts
        // against a screen still showing it. A render pass names its own monitor instead. Replaced
        // whole, never edited: a thread naming the old line holds it until its work is done. On the
        // heap so its address stays put when the session is moved: the decode thread reads it there.
        struct BlameLine {
            std::atomic<std::shared_ptr<const std::string>> line;
        };
        std::unique_ptr<BlameLine> blame;
        // The monitor `blame` names: the first member's, unless rebuilding the line ran out of memory.
        int blamed = -1;
        std::unique_ptr<VideoPipeline> pipeline;
        // Opened at a MonitorState::releasedAt, so its first picture drawn delivers the render that
        // opened it.
        bool openedAtPosition = false;

        // The held picture: the first, never drawn; the one on screen, whose successor is decoded
        // next; or that successor, waiting for `due`. `timeline` is a picture's place on the file's
        // own schedule, which the next is timed from; `due` is when it may be drawn, which the cap
        // holds at least kMinPictureInterval after the previous picture's `due` but which never
        // moves the schedule. Measured from `due` and not from the draw, so wake-up latency is not
        // charged to the next picture. A pass drawing a waiting picture shows it early and leaves
        // the schedule where it was.
        //
        // CatchingUp is a session opened at `openedAt` that has not yet decoded the picture there. It
        // holds no picture: the monitor's frame is the one on screen when the session it replaces was
        // released, which is that same picture. Clock rounds decode toward it a slice at a time.
        struct CatchingUp {};
        struct Undrawn {};
        struct OnScreen {
            std::chrono::steady_clock::time_point timeline;
            std::chrono::steady_clock::time_point due;
        };
        // Keeps what is left of its distance from the picture on screen in the file's own time,
        // running at `speed` from `from`. A speed change re-times the rest of the wait and keeps
        // the part already waited, so the picture neither leaves at the old rate nor becomes due
        // at a moment that had already passed when the speed changed.
        struct Waiting {
            OnScreen previous;
            std::chrono::steady_clock::time_point from;
            std::chrono::nanoseconds left{};
            double speed = 1.0;
            // Where the file is, on the pass of the picture on screen, when the wait ends. Not the
            // waiting picture's own time when that picture starts a new pass. Empty when the picture
            // on screen has no time.
            std::optional<std::chrono::nanoseconds> reaches;
            // When a round first left a picture the sound had played past still held, its slice
            // spent: the screen has been kept on its picture since, to land on the sound rather than
            // run through late ones. Ends when the picture is no longer behind, or is drawn.
            std::optional<std::chrono::steady_clock::time_point> catchingUpSince;
            // A short pass's sound has been handed on to the pass this picture starts.
            bool handedOn = false;

            // Re-times the rest of the wait from `now` when `speed` differs. A picture already
            // due stays due where it was.
            void retime(std::chrono::steady_clock::time_point now, double newSpeed);
            OnScreen planned() const;
            // Where the waiting picture stands once drawn at `now`, `interval` being its own at the
            // current speed.
            OnScreen shownAt(std::chrono::steady_clock::time_point now, std::chrono::nanoseconds interval) const;
        };
        std::variant<Undrawn, OnScreen, Waiting, CatchingUp> clock;

        // When the clock first found none of this session's screens playing, or nothing while one
        // is. The whole off switch: a video nobody can see stops at once and keeps its picture, and
        // this is what says how long it has been stopped, whatever stopped it. Which release delay
        // runs from it is decided each round by what stops it then: the paused one while any of its
        // screens is paused.
        std::optional<std::chrono::steady_clock::time_point> idleSince;

        // The file's sound, made the first time one of its screens is heard and kept, silent, while
        // none is; it moves on, playing, to another of its screens heard. While it plays it is the
        // session's clock. Its anchor is the one record of where the sound was told to be.
        std::unique_ptr<AudioTrack> audio;
        // The monitor `audio` was last heard on, is named after and blames.
        int audioScreen = -1;
        // Where every pass through the file starts and ends in its own time, for a pass long enough that
        // its sound is handed to the next ahead of time: until the first loop, from a first picture seen to
        // the end the container declares; as measured from then on.
        struct Pass {
            enum class Source { Declared, Measured };
            std::chrono::nanoseconds first{};
            std::chrono::nanoseconds end{};
            Source source = Source::Measured;
        };
        std::optional<Pass> pass;
        // Where the file's next pass starts, as far as is known, for every play's AudioTrack::Anchor::next.
        std::optional<std::chrono::nanoseconds> passStart() const {
            return pass ? std::optional(pass->first) : std::nullopt;
        }
        // The sound's last clock reading -- the file's time `file` heard at `at` -- and the track
        // request it was read for: where the sound is known to be while its clock is missing. A newer
        // request makes it no one's.
        struct Heard {
            uint64_t request = 0;
            std::chrono::nanoseconds file{};
            std::chrono::steady_clock::time_point at;
            double rate = 1.0;
        };
        std::optional<Heard> heard;

        DecodeLoad decodeLoad;
        // overflowsCap()'s answer and what it was asked of: the playing screens' spacings, in order, and
        // the cap's at the session's speed. Asked again only when those change, since it walks every
        // point of every grid.
        struct CapVerdict {
            std::array<std::chrono::nanoseconds, kMaxMonitors> spacings{};
            size_t count = 0;
            std::chrono::nanoseconds cap{};
            bool over = false;
        };
        std::optional<CapVerdict> capVerdict;
    };
    // Before the output and the sessions, whose threads call it until they are destroyed.
    std::mutex m_clockWakeMutex;
    std::function<void()> m_clockWake;
    // Calls m_clockWake, if set. Any thread.
    void wakeClock();
    // Before the sessions, whose tracks it must outlive.
    std::unique_ptr<AudioOutput> m_audio;
    // By settleOtherAudioLocked(), settleBatteryLocked(), settleMediaLocked() and settleSoundLocked().
    Watched<OtherSound> m_otherSound;
    Watched<BatteryWatch> m_batteryWatch;
    Watched<MediaWatch> m_mediaWatch;
    Watched<SoundWatch> m_soundWatch;
    // Since when m_soundWatch has been unwanted. Guarded by m_gpuMutex.
    std::optional<std::chrono::steady_clock::time_point> m_soundUnwantedSince;
    // By a number of their own, since a session outlives any one of its screens.
    std::map<uint64_t, VideoSession> m_videoSessions;
    uint64_t m_lastVideoSessionId = 0;

    // A still's decoded image, kept past the pass that drew it for Config::stillKeptFor, and only for
    // the wallpaper it was decoded for. A pass for any other, or one that fails, lets it go; one for
    // the same wallpaper still opens the file and decodes it again if it has changed. Guarded by
    // m_gpuMutex, and after the Device for VideoSession's reason.
    struct KeptStill {
        uint64_t wallpaperSeq = 0;
        std::shared_ptr<const StillImage> image;
        std::chrono::steady_clock::time_point until;
    };
    std::map<int, KeptStill> m_keptStills;

    // Wallpaper Engine scenes (scene_sessions.h): screens showing one item with the same setting
    // values share one session, as screens showing one video do. Guarded by m_gpuMutex, and after the
    // Device for VideoSession's reason.
    struct SceneSession;
    struct SceneState;
    // Whether what some script keeps began or ceased to be written since the clock's last round, and clients are to be told.
    // Any thread.
    std::atomic<bool> m_savingMoved{false};
    // What their scripts keep. Before m_scenes, whose end may add to it.
    SceneStorage m_storage;
    // Until when the end of the daemon waits for the disk; nothing before flushConfig(). The owner's thread only.
    std::optional<std::chrono::steady_clock::time_point> m_flushUntil;
    std::unique_ptr<SceneState> m_scenes;

    // Asked by the clock's round after a scene was built or something given back, and once scenes were got ready. Before the
    // preparer, whose thread asks it.
    MemoryReturn m_memoryReturn;

    // Gets scenes ready in the background, from startPreparing() on; null without Config::pictureCacheDir. Its
    // thread wakes the clock, so it is ended first.
    std::unique_ptr<ScenePreparer> m_preparer;
    // Moves whenever what a scene would take as its copies may have: a set finished or removed, the setting
    // changed, or a session's switch to them put off while preparation was held. Any thread.
    std::atomic<uint64_t> m_copiesMoved{0};
    // m_copiesMoved and m_givenBack as they were when the sessions were last compared with what they would
    // take. Guarded by m_gpuMutex.
    struct CopiesSeen {
        uint64_t moved = 0;
        uint64_t givenBack = 0;
    };
    CopiesSeen m_copiesSeen;
    // Every monitor's id and wallpaperSeq as they were when the preparer was last told what is on screen.
    // Guarded by m_gpuMutex.
    std::optional<std::vector<std::pair<int, uint64_t>>> m_preparerTold;

    // Counts what the daemon gave back that a build may have failed for want of: a scene session
    // freed, closed or losing a screen (but see leaveSceneSessionLocked()), a video session closed,
    // a kept still dropped, a monitor's images freed or its ring made shallower. Only compared for having moved. Guarded by m_gpuMutex.
    uint64_t m_givenBack = 0;
    // As it was when m_memoryReturn was last asked; nothing once a scene has been built since, for what that took.
    // Guarded by m_gpuMutex.
    std::optional<uint64_t> m_givenBackReturned = 0;

    struct SceneSessionRef {
        uint64_t id = 0;
        SceneSession* session = nullptr;
    };
    SceneSessionRef sceneSessionOfLocked(int monitorId);

    // The session to draw this monitor's scene with, its renderer holding the setting values the
    // monitor's properties give: the one it is in when that already does; else another showing the
    // same item with those values, which it joins; else its own given them, when no other screen is
    // in it -- nothing is rebuilt; else one built for it, which carries on from the time of the one
    // it shared or last had. It leaves the session it is in only for another that has all its first frame needs.
    // Building reads the item, compiles and uploads: under the crash record until a pass has shown the
    // scene on this screen, and counted as a death while playing after that. Reading and building are each tried
    // again after a shortage, as retryOnShortageLocked() does; kMaxSceneSessions is not one. Throws
    // what openSceneItem() and SceneRenderer's constructor throw, ResourceExhausted at that limit,
    // and std::runtime_error when the shader compiler cannot be started. `own` is told what was
    // wanted of a session of the screen's own, and when none was attempted (SceneOwnBuild). One built
    // makes its effects' canvases for `drawnOn`, the pass's target and layout, as far as there is room.
    // It is refused as the item's own fault, shown before or not, where covering the largest of that
    // target and every screen named with a size takes it past we::sceneMemoryLimit(), as the texture
    // resolution allows. Building gives way through `breaks`, so what the caller knows of other sessions
    // may no longer hold after it. Preconditions as below.
    struct SceneOwnBuild;
    struct SceneTarget {
        OutputSize size;
        Placement placement;
        // screenNameLocked().
        std::string output{};
    };
    SceneSession& findOrBuildSceneSessionLocked(int monitorId, const std::string& path, uint64_t wallpaperSeq,
                                                const SceneTarget& drawnOn, SceneOwnBuild& own, PassBreaks& breaks);
    // The copies folder a scene of this item is to be built with now: none while the setting is off, the device
    // samples no block format, or they are not finished. Nothing while that is being settled
    // (ScenePreparer::copiesOf()): m_copiesMoved moves after. Caller must hold m_gpuMutex and not m_stateMutex.
    std::optional<std::filesystem::path> wantedCopiesLocked(const SceneItemFiles& item);
    // Whether `session` is to be built again to take `wanted`: they are not its copies, and no build with them
    // failed that is not to be tried again yet. Forgets a failure with other copies, and tells its screens so.
    // Caller must hold m_gpuMutex and not m_stateMutex.
    bool owesCopiesLocked(SceneSession& session, const std::filesystem::path& wanted);
    // Gives every screen `session` has drawn its SceneStatus::picturesNotCompressed as `session.copiesFailed` has it.
    // Caller must hold m_gpuMutex and m_stateMutex.
    void tellCopiesFailedLocked(const SceneSession& session) noexcept;
    // Tells the preparer whether it is held and what is on screen, and has every session whose copies are not
    // those wanted owed a pass to take them (findOrBuildSceneSessionLocked()). Caller must hold m_gpuMutex and not
    // m_stateMutex.
    void followPreparationLocked(ClockRound& round);
    // Builds the scene of `in`, which `monitorId` is in, again with the copies wanted, beside it, and puts that in
    // its place for every screen of it, each going on from where it was. Where that fails but for the device, the
    // session stays as it is (SceneSession::copiesFailed). Returns the session `monitorId` is now in.
    SceneSessionRef retakeCopiesLocked(SceneSessionRef in, int monitorId, uint64_t wallpaperSeq, const SceneTarget& drawnOn,
                                       PassBreaks& breaks);
    // The same, for a pass to draw with. Where that throws for a screen still in a session other
    // screens are in, and the device has not failed, this logs why (once per reason) and answers
    // that session: the screen goes on being drawn with the others' setting values and for their size, in step with
    // them, and reports a frame and no error, though its properties may hold values the picture does
    // not show. `notApplied` is then given what SceneStatus::settingsNotApplied is to say, and is
    // left alone otherwise.
    //
    // The failed build is remembered (SceneSession::Member::kept) and not attempted again by later
    // passes, which draw with that session at once, until the screen's setting values change, its
    // wallpaper is set again, m_givenBack moves, or it is left alone in that session -- and for
    // the last two advanceScenesLocked() asks for the pass itself. A shortage that ends outside the
    // daemon moves nothing here: the screen then stays as it is until one of those, since nothing
    // polls for it. Nor is an item changed on disk seen before one of them has it opened again.
    //
    // ensureGpu() and this pass's dropStaleSceneSessionLocked() must have run. Caller must hold
    // m_gpuMutex and not m_stateMutex, and no pointer to a scene session.
    SceneSession& sceneSessionLocked(int monitorId, const std::string& path, uint64_t wallpaperSeq,
                                     const SceneTarget& drawnOn, std::string& notApplied, PassBreaks& breaks);

    // The steps of building a scene. Caller must hold m_gpuMutex and not m_stateMutex, and no pointer to a
    // scene session; all but the first relieve a shortage, and all give way through `breaks`.
    struct SceneBuild;
    void startSceneCompilerLocked(PassBreaks& breaks);
    // Opens `build`'s item, its settings at the values `properties` gives.
    void openSceneLocked(SceneBuild& build, const WallpaperProperties& properties, PassBreaks& breaks);
    // Reads the description of `build`'s scene, opened.
    void readSceneLocked(SceneBuild& build, PassBreaks& breaks);
    // A session for `build`, opened, in no screen's hands yet and its clock at 0. `ready` runs on it as part of
    // each attempt, so that a shortage in there is relieved too.
    SceneSession buildSceneLocked(SceneBuild& build, const SceneTarget& drawnOn, PassBreaks& breaks,
                                  const std::function<void(SceneSession&)>& ready = {});

    // Throws SceneStands where the screen `build` is for shows a file the user chose, and would show none for that setting
    // with it, the one chosen now being in `notShown`: files, each with why. Takes m_stateMutex.
    void keepShownLocked(const SceneBuild& build, const std::map<std::string, std::string>& notShown);

    // Gives back every scene whose scripts' data was forgotten (forgetSceneData()), all at once so that none goes on from another,
    // and has each screen that showed one forget its place: the one whose own data it was begins at 0, any other in step with one
    // that has begun again, or at 0. Their sounds start over as an apply's do. advanceScenesLocked() has them drawn. Before
    // anything is found or built, in a pass and in a round. Caller must hold m_gpuMutex and not m_stateMutex, and no pointer to
    // a scene session.
    void restartForgottenScenesLocked();
    // The item's sounds start over with the sessions `restarting`, unless another is heard with them, on a screen other than
    // `monitorId`. Before those are given back, or they would leave their place to another.
    void startSoundsOverLocked(const std::string& path, const std::vector<uint64_t>& restarting, std::optional<int> monitorId);

    // setTextureResolution() with m_gpuMutex held. Every session held has the textures of the resolution in
    // force before and after it, but one that would lose a picture the user chose (SceneSession::textures), whose screens
    // are owed a pass that tells them; those it makes meanwhile are held apart, and not counted against kMaxSceneSessions, which those taking the place of given-back ones can pass until
    // they are idle again.
    SettingCommit changeTexturesLocked(TextureResolution to, OtherWork* other, std::vector<int>& redraw);
    // The scenes on screen whose textures the two hold differently. Throws WallpaperContentError where one would
    // be refused with `to`, while the wallpapers are stopped too: its picture can stay only with `from`. Takes
    // m_stateMutex.
    struct SceneOnScreen;
    std::vector<SceneOnScreen> scenesToChangeLocked(TextureResolution from, TextureResolution to);
    // Adds to `made` a session for `scene`, opened, or its screens to one there that shows the same.
    void rebuildSceneLocked(SceneOnScreen& scene, TextureResolution textures, std::map<uint64_t, SceneSession>& made,
                            PassBreaks& breaks);
    // Builds what the next frame of every screen in `session` needs. Takes m_stateMutex.
    void prepareScreensLocked(SceneSession& session);
    // Where the scene's clock stands for the screen with that wallpaper, or stood when its session was given back; nothing
    // for one that has not shown it, or that an apply started over since. Takes m_stateMutex.
    std::optional<double> placeInSceneLocked(int monitorId, uint64_t wallpaperSeq);
    // An apply starts the scene from 0, as Wallpaper Engine's does, on every screen showing it: run by the apply's pass
    // on `monitorId` just before its session is found or built, with the scene folder, the values applied and when the
    // apply was asked for. Every session drawing it with the values those resolve to is given back, as Restarted, and
    // every screen holding it whose own values resolve to those forgets its place, so that the pass builds it at 0 and
    // the screens that move join it. One kept in a session drawn with other values is not started over: it stays on that
    // session's clock, and carries that time on into a session of its own. A session whose clock has stood at 0 since
    // `requested` stays, and the pass joins it: it is already where a restart would put it. A screen without a session resolves
    // values against the item's project.json as it is now, read as a build reads it; one in a session, against that
    // session's. Gives way across the read, and changes nothing when it throws. Caller must hold m_gpuMutex, not
    // m_stateMutex.
    void restartAppliedSceneLocked(int monitorId, const std::string& path, const WallpaperProperties& properties,
                                   std::chrono::steady_clock::time_point requested, PassBreaks& breaks);

    // Why a session's renderer was given back, as logSceneGivenBack() words it.
    enum class SceneGivenBack {
        Idle,            // "idle": nothing wanted it for idleReleaseAt()'s wait
        StillKept,       // "still kept": nothing changes in it, on a watched screen, for Config::stillKeptFor
        SceneLimit,      // "scene limit": to build another at kMaxSceneSessions
        Shortage,        // "memory shortage": retryOnShortageLocked()'s relief
        LastScreenLeft,  // "last screen left"
        Stopped,         // "stopped": Stop in force
        Failed,          // "failed": its draw, its device, or the last screen in it failing
        Textures,        // "texture resolution": for one with the textures of another
        Copies,          // "compressed pictures": for one with its pictures compressed, or no longer
        Chosen,          // "another picture chosen for it": for one with that
        Restarted,       // "restarted": by an apply of its scene (restartAppliedSceneLocked), or as its data was forgotten
    };
    // The one line saying a session's renderer is given back: the screens whose scene it was, why,
    // how long after its last draw, and the item. Every path that frees a session writes it, once.
    // Never under m_stateMutex. A line lost to a failed allocation is not written.
    static void logSceneGivenBack(const SceneSession& session, const std::bitset<kMaxMonitors>& screens, SceneGivenBack why,
                                  std::chrono::steady_clock::time_point now) noexcept;

    // Takes `monitorId` out of its session, freeing the session when no screen is left in it, which
    // is logged as given back for `ifLast`. The scene's time is recorded as its sceneLeftAt
    // (SceneSession::Member::rememberTimeLocked()), so whatever builds a session for it next carries
    // on. Takes m_stateMutex.
    void leaveSceneSessionLocked(int monitorId, SceneGivenBack ifLast);
    // What a screen new to a session starts afresh: who has been served its pictures, and its clean
    // play. Takes m_stateMutex.
    void joinedSceneSessionLocked(int monitorId);
    // Before a session just built is first drawn with or its clock looked at: its renderer goes on with what the last one of its only
    // screen knew of the pointer (MonitorState::sceneLeftAt), if that showed the same wallpaper there. Takes m_stateMutex.
    void putToUseLocked(SceneSession& made);
    // Keeps this monitor in its session only if a pass for this wallpaper would draw with it.
    void dropStaleSceneSessionLocked(int monitorId, std::optional<Drawable> kind, uint64_t wallpaperSeq);
    // Frees a session only to have its memory back: each screen keeps its picture, and the scene's
    // time as its sceneLeftAt. Takes m_stateMutex.
    void releaseSceneSessionLocked(uint64_t sessionId, SceneGivenBack why);
    // The same for the one longest idle (SceneSession::idleSince) that no pass is owed for; false
    // when there is none. Caller must hold m_gpuMutex, not m_stateMutex, and no pointer to a scene
    // session it could be.
    bool releaseIdleSceneSessionLocked(SceneGivenBack why);
    // Frees a session whose renderer threw mid-draw or whose device failed, under the session's
    // blame only when the failure was the item's. The members in `failing` are the caller's to
    // report. Every other member still holding its wallpaper keeps its picture and the scene's time
    // as its sceneLeftAt, as after a release -- advanceScenesLocked() posts those that move. After a
    // GPU fault they lose their frames too, with nothing posted; those are returned. Takes
    // m_stateMutex.
    std::bitset<kMaxMonitors> closeFailedSceneSessionLocked(uint64_t sessionId, const RenderFailure& failure,
                                                            const std::bitset<kMaxMonitors>& failing);
    // Records `failure` for a screen whose frame the clock could not draw, if it still holds
    // `wallpaperSeq`, and leaves it owing a render while its retry budget lasts. False when it
    // holds another wallpaper by now. Caller must hold m_gpuMutex and not m_stateMutex.
    bool failSceneScreenLocked(int monitorId, uint64_t wallpaperSeq, const RenderFailure& failure, ClockRound& round);
    // Points the session's blame at its first member, as the video one does.
    static void blameFirstMember(SceneSession& session) noexcept;

    // Reads again what the session's scene is found to be, as its renderer was last prepared, and tells
    // it of every screen a pass has shown it on. Still owed (SceneSession::statusOwed) while the text
    // shown is not the one asked for, or when it ran out of memory: never a reason to lose the picture.
    // Caller must hold m_gpuMutex and m_stateMutex.
    void settleSceneStatusLocked(SceneSession& session) noexcept;
    // Frees what the sessions' renderers replaced and still hold, waiting for the GPU, and moves their canvases out of memory
    // they are to leave, due yet or not (SceneRenderer::moveCanvases()). True where there was something to free before the
    // moves, or less is held after them. Not counted in m_givenBack: a moving scene makes more of it
    // all the time, so a build kept back until that moves would be tried without end. Caller must hold m_gpuMutex and not m_stateMutex.
    bool dropRetiredScenePartsLocked();

    // Puts the session's renderer at the moment `now` and builds what drawSceneLocked() needs for a target of `size`
    // laid out as `drawnWith`, its glow as `postProcessing` says, unless it holds it already, growing its
    // effects' canvases and laying out its text first (SceneRenderer::prepare()).
    // Allocates, never waits for the GPU, so may run under m_stateMutex; `shortfall` is DrawSmaller
    // there, where no shortage can be relieved. A throw is this screen's alone: the renderer draws the
    // others as before. Caller must hold m_gpuMutex.
    void prepareSceneViewLocked(SceneSession& session, OutputSize size, const Placement& drawnWith,
                                std::chrono::steady_clock::time_point now, PostProcessing postProcessing,
                                we::CanvasShortfall shortfall);
    // Runs the scene's scripts for the moment `now` if they have something to do by then, waiting kScriptsWait for them
    // at most, and not at all for an answer already late: what comes later is taken by the next call. Logs what they have
    // to say. Not under m_stateMutex, which the wait would hold up. Caller must hold m_gpuMutex.
    void runSceneScriptsLocked(SceneSession& session, std::chrono::steady_clock::time_point now);
    // Finds the one screen a scene is heard on, for the whole round, by the rule a video's is, and returns it: SceneSession::heard of its
    // session, or of another of the item where it has none now, and nothing in any other. The item's sounds go on there from wherever they
    // are (takeSoundsLocked()), so before any session's sounds are brought on. Caller must hold m_gpuMutex and not m_stateMutex.
    std::optional<int> settleHeardSceneLocked(ClockRound& round) noexcept;
    // Brings the scene's sounds to its time `at`, with what its scripts said last, heard as SceneSession::heard says. Waits for nothing.
    // When they next want a round of their own, in the scene's time. Caller must hold m_gpuMutex and not m_stateMutex.
    std::optional<double> bringSoundsLocked(SceneSession& session, double at) noexcept;
    // Has the session hold its item's place in its sounds (SceneState::ItemSounds), going on from where that is. Throws std::bad_alloc,
    // with nothing changed. Caller must hold m_gpuMutex.
    void takeSoundsLocked(SceneSession& session, std::chrono::steady_clock::time_point now);
    // The session is about to be freed: the place it holds goes to another session of the item, or is kept until there is one. Not while
    // a build goes on with its sounds. Caller must hold m_gpuMutex.
    void leaveSoundsLocked(const SceneSession& session, std::chrono::steady_clock::time_point now) noexcept;
    // Draws the scene into `target`, for the screen `monitorId`, which must be in `session`, as the last
    // prepareSceneViewLocked() left it: that must have been for this target, `drawnWith` and `now`. Does
    // not wait for the GPU. `slot` is what the screen's
    // frame-rate cap spaces its next frame from. A throw past prepareSceneViewLocked() leaves the
    // renderer unusable. Caller must hold m_gpuMutex.
    void drawSceneLocked(SceneSession& session, int monitorId, const OffscreenTarget& target, const Placement& drawnWith,
                         std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point slot);
    // Logs the exception being handled after `what` failed, and, for `faultIsHealth`, records a GPU fault in the gpu
    // health. Only from a catch block, and not under m_stateMutex.
    void noteSceneFailure(const char* what, bool faultIsHealth = true) noexcept;
    // Tells the session's renderer which views its screens are drawn at, so it keeps what it built
    // for those, frees the rest and shrinks its effects' canvases to them, freeing every canvas block a
    // growth or shrink replaced (SceneRenderer::keep()). Waits for the GPU and allocates, so never under
    // m_stateMutex, which it takes to record a GPU fault in the gpu health. A failure is logged and
    // leaves the renderer drawing as before, what it would have freed or remade waiting for the next
    // call; a lost device fails the next draw.
    void keepSceneViewsLocked(SceneSession& session) noexcept;
    // Makes the session's effect canvases exactly the size its screens show them at (SceneRenderer::fitExactly()) and,
    // where they were made again, asks a frame of each of its screens: the clock's of one it has drawn (Drawn::refit),
    // waking it in `round`, else a pass; true when one is owed. A failure is logged and
    // leaves them as they were. Never under m_stateMutex, which it takes. Caller must hold m_gpuMutex.
    bool fitSceneCanvasesLocked(SceneSession& session, ClockRound& round);
    // SceneRenderer::moveCanvases(), a failure only logged, a GPU fault too: the scene draws as before. Caller must hold
    // m_gpuMutex and not m_stateMutex.
    bool moveSceneCanvasesLocked(SceneSession& session) noexcept;

    // advanceVideo() for scenes: runs each session's clock while one of its screens moves, its scripts as often as
    // the highest of those screens' frame-rate caps, draws each
    // moving screen whose next frame is due -- when the picture next differs, never more often than its
    // frame-rate cap allows, pictures missed not made up for --, and once more a screen standing still whose last frame the
    // scripts' answer was late for, and frees a session nothing wants once it
    // has been so for the wait its state calls for. A scene nothing changes in asks for no round at all. A
    // frame that fails costs its own screen its picture and leaves a render owed, as a video's does.
    // Appends to `round` what it showed, the monitors owed a session again or, kept in a shared one,
    // another try at their own (sceneSessionLocked()), and when it next has work. Allocates nothing
    // while drawing. Caller must hold m_gpuMutex and not m_stateMutex.
    void advanceScenesLocked(ClockRound& round);

    // What a session's monitor lets it do, the reasons its pictures stand still told apart where its
    // sound treats them differently: a render owed redraws the same video and leaves the sound be,
    // and a file whose one picture is on screen plays its sound alone. Stopped is everything else:
    // paused, unwatched, no frame, or another wallpaper set. Caller holds m_stateMutex.
    enum class Motion { Playing, RenderOwed, Parked, Stopped };
    Motion motionLocked(int monitorId, uint64_t wallpaperSeq) const;

    // What a session's sound should do this round. `heard` is soundHeardLocked().
    struct SoundWanted {
        bool heard = false;
        double speed = 1.0;
        float volume = 1.0f;
        // Whatever the file: it plays at the speed, stretched with its pitch kept, and the pictures follow
        // it. At volume 0 nothing is heard, so nothing is decoded or kept open for it.
        bool audible() const { return heard && volume > 0.0f; }
    };
    // The session's track, made if need be and at the wanted volume, or null -- having stopped any
    // -- when its sound is not to be heard. Throws only on making or renaming a track. Caller holds
    // m_gpuMutex and not m_stateMutex.
    AudioTrack* heardTrackLocked(int monitorId, VideoSession& session, const SoundWanted& wanted);
    // What the sound server lists the sound heard on that screen as: the screen, which outlasts any one file. Caller must not hold m_stateMutex.
    std::string soundName(int monitorId) const;
    // What steering the sound made of the waiting picture.
    struct SoundPace {
        // The sound's clock timed it this round, so once the sound has played past it, it is dropped.
        bool timesPicture = false;
        // A round wanted before the picture is due, to hand the sound to the next pass.
        std::optional<std::chrono::steady_clock::time_point> roundAt;
        // A sound starting with a picture drawn this round: the file's `from` is heard where the picture
        // is placed on screen, which only the draw settles. With `restart` that place is the draw itself,
        // and the pictures' schedule starts again there.
        struct DrawPlay {
            std::chrono::nanoseconds from{};
            bool restart = false;
        };
        std::optional<DrawPlay> playAtDraw;
    };
    // Starts a playing session's sound on the picture schedule `waiting` belongs to, hands it to each
    // new pass, or silences it. Once started the sound is the session's clock: it is never moved for the
    // pictures, only handed to the next pass where it ends the one it plays -- ahead of time for a pass of
    // kShortestHandedPass or more once its length is known (VideoSession::pass), else as the next pass's
    // first picture waits -- and while it is heard playing `waiting` is moved onto it, so the pictures follow
    // the sound card. Two exceptions put the sound on a pass's first picture instead. A file that its
    // decoder's deepest skip cannot keep up with shows its pictures as they are decoded, and its sound,
    // never handed on, waits silent at the file's end for each pass's first picture. And a declared pass
    // the first loop measures more than kCatchUpHold off has handed the sound on at the wrong time, which
    // is put right once there. Never fails the session: sound is lost before a picture is. Caller holds
    // m_gpuMutex and not m_stateMutex.
    SoundPace steerSoundLocked(int monitorId, VideoSession& session, VideoSession::Waiting& waiting,
                               const SoundWanted& wanted, std::chrono::steady_clock::time_point now) noexcept;
    // Hands a session's playing sound to the next pass once the one it plays ends within kHandOverLead,
    // and says when to look again; nothing for no pass known, no sound playing, or a file whose pictures
    // cannot keep up, whose sound waits for theirs. Run without a picture waiting too, so a slow decode
    // never holds the sound up. Caller holds m_gpuMutex.
    static std::optional<std::chrono::steady_clock::time_point> handSoundOn(
        VideoSession& session, std::chrono::steady_clock::time_point now) noexcept;
    // Plays a parked session's sound on its own, looping, when it would be heard, and returns its
    // track; null, with the sound stopped, otherwise. Caller holds m_gpuMutex and not m_stateMutex.
    AudioTrack* loopParkedSoundLocked(int monitorId, VideoSession& session, const SoundWanted& wanted,
                                      std::chrono::steady_clock::time_point now) noexcept;

    // Counts draws that wanted a session, so the least recently wanted one can be told from the
    // rest. Guarded by m_gpuMutex with the map it orders.
    uint64_t m_videoSessionUse = 0;

    // Guarded by m_stateMutex. m_gpuStatus is a copy of what the Device reported,
    // published once at initialisation, so status() can answer without touching the
    // Device and therefore without waiting for a render to finish.
    std::map<int, MonitorState> m_monitors;

    // Connector name -> monitor id, and the only authority on which is which. Guarded by
    // m_stateMutex.
    std::map<std::string, int> m_outputs;

    // Connector name -> the size that screen last reported. Kept apart from m_outputs so a size
    // outlives its name being unbound: the plugin that sent it cannot tell the name was unbound
    // and bound again, so it never sends it twice. Guarded by m_stateMutex.
    std::map<std::string, OutputSize> m_outputSizes;

    // What each reporter said about whether a screen is drawn; it is not behind a lock screen or in a
    // session switched away. By name for the same reason a size is, and not on the
    // monitor: a screen can be named before a wallpaper is chosen for it, and a report dropped
    // there would be answered with success and never sent again. Name -> reporter -> its report; a
    // screen is drawn while no reporter holds a report or any says drawn (outputDrawnLocked()).
    // Guarded by m_stateMutex.
    std::map<std::string, std::map<std::string, bool>> m_outputsDrawn;
    bool outputDrawnLocked(const std::string& outputName) const;
    // On every hidden answer, repeats included, and when a screen becomes drawn again, and for a screen
    // other applications pause or let go: hidden ends its stretch of clean play, drawn again credits it
    // with being seen (MonitorState::ResumeCredit). The hidden side must stay safe to repeat.
    void noteDrawnChangeLocked(int monitorId, bool drawn);

    // What each reporter said about whether another application is fullscreen on a screen, kept and dropped as
    // m_outputsDrawn is. Guarded by m_stateMutex.
    std::map<std::string, std::map<std::string, bool>> m_outputsFullscreen;
    bool outputFullscreenLocked(const std::string& outputName, Fullscreen which) const;
    // All that the reports about a screen come to. A report that moves any of it wakes the render worker.
    struct ScreenAnswer {
        bool drawn = true;
        bool reported = false;  // Fullscreen::Reported
        bool covering = false;  // Fullscreen::Covering
        bool operator==(const ScreenAnswer&) const = default;
    };
    ScreenAnswer screenAnswerLocked(const std::string& outputName) const;
    // What to do about it, as the config root carries it: JSON text, kept as read for pause's reason, empty for
    // never chosen (other_app_setting.h). Guarded by m_stateMutex.
    std::string m_otherAppFullscreen;
    // Guarded by m_stateMutex; `phase` is written under m_gpuMutex too.
    Stop m_stop;
    // The same two for another application playing audio.
    std::string m_otherAppAudio;
    OtherAudio m_otherAudio;
    // What each reporter on the bus said of every display it knows, kept as setOutputsAsleep() says; empty for one
    // that cannot tell. By reporter first, as each says everything at once and a display it names no more is gone.
    std::map<std::string, std::map<std::string, bool>> m_outputsAsleep;
    // What the last of them said, if a display was asleep then, until another speaks: plasmashell going wakes no
    // display, and the next may say nothing for as long as none is connected. A display that is on ends it in the
    // next one's first report. `until`: while somebody shows a wallpaper, how long that report is waited for.
    // Never beside a row of m_outputsAsleep.
    struct LeftAsleep {
        std::map<std::string, bool> displays;
        std::optional<std::chrono::steady_clock::time_point> until;
    };
    std::optional<LeftAsleep> m_leftAsleep;
    // By client on the bus, the screens it has asked for a picture of: it shows wallpapers there, though it may say
    // nothing of visibility. Kept from before LeftAsleep too, as one told to wait for a picture does not ask again.
    std::map<std::string, std::bitset<kMaxMonitors>> m_askedForPictures;
    // Whether a display is asleep; nothing for one nobody speaks for, which counts as awake.
    std::optional<bool> displayAsleepLocked(const std::string& outputName) const;
    // All of them at once.
    std::map<std::string, bool> displaysLocked() const;
    // Whether every display spoken for that has a wallpaper of ours is asleep, and there is one. A screen nobody
    // speaks for, such as one unplugged while awake, is left out.
    bool everyDisplayAsleepLocked() const;
    // The setting about it, as m_otherAppFullscreen. All guarded by m_stateMutex.
    std::string m_displayAsleep;
    // And for the battery: the setting, and whether the computer was on battery as of the last clock round,
    // Absent while nobody asks; Held from the start with Pause chosen, until the first look has ended.
    std::string m_onBatterySetting;
    Condition m_onBattery = Condition::Absent;

    // Monitor id -> its pause setting as the config row carries it, JSON text; absent means play.
    // Text so a setting a newer build wrote is kept as read -- pauseModeFromJson() says which mode
    // it is, if any. Guarded by m_stateMutex.
    std::map<int, std::string> m_pauseSettings;

    // The global sound setting as the config root carries it, and each monitor's as its row does:
    // JSON text, absent or empty meaning on, kept as read for pause's reason (sound_setting.h).
    // Guarded by m_stateMutex.
    std::string m_sound;
    std::map<int, std::string> m_soundSettings;

    // The global frame-rate setting and each monitor's own, as the config carries them
    // (frame_rate_setting.h): JSON text kept as read for pause's reason, empty or absent for none.
    // Guarded by m_stateMutex.
    std::string m_frameRate;
    std::map<int, std::string> m_frameRateSettings;

    // How scenes are drawn, as the config root carries it: JSON text kept as read for pause's reason, empty for
    // never chosen (scene_quality_setting.h). Guarded by m_stateMutex.
    std::string m_postProcessing;
    std::string m_textureResolution;
    std::string m_pictureCompression;
    std::string m_mediaIntegration;

    // Connector name -> how many times a second that screen refreshes, as last reported; absent is not
    // known. By name, and pruned, as m_outputSizes is. Guarded by m_stateMutex.
    std::map<std::string, double> m_outputRefreshRates;

    // The refresh rate of the screen bound to this monitor, if reported. Caller must hold m_stateMutex.
    std::optional<double> refreshRateLocked(int monitorId) const;
    // The most pictures a second this monitor's wallpaper is drawn at: videoRate() for a video, else its
    // frame-rate setting on its screen, as drawnRate() works it out. Caller must hold m_stateMutex.
    double targetRateLocked(int monitorId) const;

    // What each screen reported about its windows, by name for m_outputsDrawn's reason, and who
    // reported it, so the report dies with its reporter. Only a report of some focus or a maximized
    // window is held: absent means neither. At most one holds a focus (setOutputFocus()). Every key
    // is a bound name -- bindOutputLocked() drops a name's report with its binding. Guarded by
    // m_stateMutex.
    struct FocusReport {
        std::string reporter;
        ScreenFocus focus = ScreenFocus::None;
        bool windowMaximized = false;
    };
    std::map<std::string, FocusReport> m_outputFocus;
    // The screen whose focus was last withdrawn while its sound could be heard, and when; emptied
    // when any screen takes the focus. Guarded by m_stateMutex.
    struct FocusLeft {
        std::string output;
        std::chrono::steady_clock::time_point at;
    };
    std::optional<FocusLeft> m_focusLeft;

    // The report for the screen bound to this monitor, or null. Caller must hold m_stateMutex.
    const FocusReport* focusReportLocked(int monitorId) const;

    // What each consumer reported it can import, keyed by its DBus unique name, and the
    // intersection currently in force. Per-consumer because the daemon must satisfy all of
    // them at once, and because a set has to die with the process that reported it -- one
    // left behind by a crashed consumer would narrow the exporter for its replacement.
    //
    // Guarded by m_stateMutex; the render thread reads and clears the flag under m_gpuMutex
    // first, so the two locks keep their declared order.
    std::map<std::string, std::vector<uint64_t>> m_importModifiersByClient;
    std::vector<uint64_t> m_importModifiers;
    bool m_importModifiersPending = false;

    // The monitors the pending set invalidates, chosen when it was accepted rather than when
    // it is applied: only these lose their images and re-render. Guarded by m_stateMutex.
    std::vector<int> m_importModifiersInvalidated;

    // Caller must hold m_stateMutex. Empty when no consumer has reported, which is what
    // "unconstrained" means to the exporter.
    std::vector<uint64_t> intersectImportModifiersLocked() const;

    // Whether this monitor's committed frame can still be read under the set in force. Caller
    // must hold m_stateMutex.
    bool frameStillReadableLocked(const MonitorState& state) const;

    // Records `modifiers` as the effective set and marks the monitors it invalidates. Caller
    // must hold m_stateMutex.
    ImportModifierUpdate adoptImportModifiersLocked(std::vector<uint64_t> modifiers);

    // Hands a newly reported import-modifier set to the GPU side and drops the images built
    // against the old one. Render thread, m_gpuMutex held, before any target is created.
    void applyImportModifiersLocked();

    // Member pointer picks the check, so a caller cannot record into a field it did not
    // mean and the sanitizing happens in one place.
    void recordHealth(HealthCheck DaemonHealth::*which, HealthStatus status, const std::string& detail);
    // Caller must hold m_stateMutex, which is not recursive.
    void recordHealthLocked(HealthCheck DaemonHealth::*which, HealthStatus status, const std::string& detail);

    GpuStatus m_gpuStatus;
    DaemonHealth m_health;
    bool m_configServerAttached = false;

    // onProcessorDecodingChanged()'s callback.
    ChangeNotice m_processorNotice;
    // onPictureReportChanged()'s callback.
    ChangeNotice m_pictureReportNotice;
    // Set, under m_stateMutex, by whatever changes a monitor's last_error, its reported SceneStatus or
    // m_stop.phase off a request; announcePictureReport() sends it.
    bool m_pictureReportOwed = false;
    // Calls m_pictureReportNotice once if a change is owed. Takes m_stateMutex, so the caller holds
    // m_gpuMutex and not m_stateMutex.
    void announcePictureReport() noexcept;
    // announcePictureReport() at scope exit, a throw's included: every render-thread entry point that
    // can record a change declares one right after its m_gpuMutex guard.
    struct PictureReportAtExit {
        WallpaperManager& manager;
        ~PictureReportAtExit() { manager.announcePictureReport(); }
    };

    // Starts `path`'s scan for the wallpaper `wallpaperSeq` names on `monitorId`; a scan that cannot be started
    // is recorded as failed. Never under m_stateMutex, which recordScan() takes.
    void checkVideo(int monitorId, uint64_t wallpaperSeq, const std::string& path,
                    std::optional<FileScan> saved = std::nullopt) noexcept;
    void recordScan(int monitorId, uint64_t wallpaperSeq, ProcessorCheck::Found found);
    // Rewrites the scan record from the answers the monitors' videos hold now, so it keeps none for a wallpaper
    // since replaced. Takes m_scanRecordMutex, then m_stateMutex. Throws std::bad_alloc.
    void saveScans();
    // Records how the first picture drawn for this monitor's wallpaper was decoded; true when this was it.
    // Caller holds m_stateMutex and m_gpuMutex, under which `pipeline` drew it.
    static bool noteFirstPictureLocked(MonitorState& state, const VideoPipeline& pipeline);
    // The answer `state`'s video holds for its path, its scan's or the one carried while that runs, with the bytes
    // it was found for; null when none. Caller holds m_stateMutex.
    static const FileScan* heldScanLocked(const MonitorState& state);
    // Any monitor's for `path` that was found for the bytes it names `now`. Caller holds m_stateMutex.
    std::optional<FileScan> knownScanLocked(const std::string& path, const std::optional<FileIdentity>& now) const;

    // Orders saveScans()' writes, so the last to land holds the newest answers.
    std::mutex m_scanRecordMutex;
    // Last, so it is destroyed first: its thread reports into the state above.
    ProcessorCheck m_processorCheck;
};

}
