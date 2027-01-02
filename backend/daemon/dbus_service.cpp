// SPDX-License-Identifier: GPL-3.0-or-later

#include "dbus_service.h"

#include "daemon_bus.h"
#include "log_escape.h"
#include "wallpaper_manager.h"

#include "../../shared/plasma_activation.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <exception>
#include <format>
#include <memory>
#include <new>
#include <optional>
#include <system_error>
#include <utility>

namespace wallpaperx {

namespace {

// Below the whole queue, or one caller's share would still be all of it.
static_assert(WallpaperManager::kMaxQueuedRequestsPerClient < static_cast<int>(RenderWorker::kMaxQueuedTasks));
constexpr const char* kErrorInvalidArgs = "org.freedesktop.DBus.Error.InvalidArgs";

// What a caller refused as TooManyDescriptors is told, and the line logged once per run of refusals.
std::string descriptorRefusal(const std::string& client) {
    return "caller " + sanitizeForLog(client) + " has been sent " +
           std::to_string(WallpaperManager::kMaxDescriptorsPerClient) +
           " file descriptors it has not given back (the images it holds, each frame fetched again while "
           "held, and one for its acquire timeline, which stays counted until it disconnects); a caller "
           "holding more could make the bus disconnect this daemon. Give images back with ReleaseBuffer, "
           "naming the newest hand-over read of each, or disconnect, then ask again";
}

void logDescriptorRefusal(const std::string& call, const std::string& client) {
    std::printf("wallpaperx-daemon: %s refused for %s until it gives descriptors back -- it has been sent %u "
                "it has not returned\n",
                call.c_str(), sanitizeForLog(client).c_str(), WallpaperManager::kMaxDescriptorsPerClient);
    std::fflush(stdout);
}

std::string requestRefusal(const std::string& client) {
    return "caller " + sanitizeForLog(client) + " already has " +
           std::to_string(WallpaperManager::kMaxQueuedRequestsPerClient) +
           " requests waiting to be answered; wait for their replies, then ask again";
}

// Each value by its D-Bus type -- d, b, or s holding "#rrggbb", a position mode or, for a scene's own
// setting, any text -- and nothing
// converted: an i for a float property is a client that does not know what it is sending. A key given twice is
// refused, since keeping either would accept a value never checked. Which keys and values are
// acceptable is the manager's rule.
WallpaperProperties fromWire(const std::vector<sdbus::DictEntry<std::string, sdbus::Variant>>& wire) {
    // Before the copy, which is what the bound is for.
    if (wire.size() > kMaxProperties) {
        throw InvalidRequest("at most " + std::to_string(kMaxProperties) + " properties, got " +
                             std::to_string(wire.size()));
    }
    WallpaperProperties properties;
    for (const auto& [key, value] : wire) {
        if (properties.contains(key)) {
            throw InvalidRequest("property " + sanitizeForLog(key, 128) + " is given more than once");
        }
        if (value.containsValueOfType<double>()) {
            properties.emplace(key, value.get<double>());
        } else if (value.containsValueOfType<bool>()) {
            properties.emplace(key, value.get<bool>());
        } else if (value.containsValueOfType<std::string>()) {
            std::optional<PropertyValue> text = propertyFromText(key, value.get<std::string>());
            if (!text) {
                throw InvalidRequest("property " + sanitizeForLog(key, 128) +
                                     " is a string but neither a colour \"#rrggbb\" nor a position mode (" +
                                     positionModesText("or") + ")");
            }
            properties.emplace(key, *text);
        } else {
            const char* signature = value.peekValueType();
            throw InvalidRequest("property " + sanitizeForLog(key, 128) + " has D-Bus type " +
                                 sanitizeForLog(signature != nullptr ? signature : "", 64) +
                                 "; expected d, b or s");
        }
    }
    return properties;
}

// For a method whose only effect is its reply. A caller that set the no-reply-expected flag is sent
// nothing -- sd-bus drops the reply without an error -- so a hand-over or descriptor charged to it
// is one it can never name to give back. The flag is read here because sdbus-c++'s Result hides it.
sdbus::MethodVTableItem answeredOnly(sdbus::MethodVTableItem item) {
    item.callbackHandler = [handler = std::move(item.callbackHandler)](sdbus::MethodCall call) {
        if (call.doesntExpectReply()) return;
        handler(std::move(call));
    };
    return item;
}

}  // namespace

DbusService::DbusService(sdbus::IConnection& connection, WallpaperManager& manager)
    : m_manager(manager),
      m_object(sdbus::createObject(connection, sdbus::ObjectPath{kObjectPath})),
      m_worker(manager, [this](int monitorId, uint64_t generation) { emitFrameReady(monitorId, generation); }) {
    // The worker starts idle -- it can only do anything once a handler posts to it, and
    // no handler can be dispatched until the vtable below is registered.
    registerVTable();
    watchClientExits();
    // Last, so a constructor that throws leaves the writer no pointer to this object.
    m_manager.onConfigWritten([this] { announcePersistenceChanged(); });
    m_manager.onProcessorDecodingChanged([this] { announceProcessorDecodingChanged(); });
    m_manager.onPictureReportChanged([this] { announceConfigChanged(); });
}

void DbusService::watchClientExits() {
    m_busWatch = sdbus::createProxy(m_object->getConnection(), sdbus::ServiceName{"org.freedesktop.DBus"},
                                    sdbus::ObjectPath{"/org/freedesktop/DBus"});
    m_busWatch->uponSignal("NameOwnerChanged")
        .onInterface("org.freedesktop.DBus")
        .call([this](const std::string& name, const std::string& oldOwner, const std::string& newOwner) {
            // Only a departure. The same signal announces arrivals and well-known-name handovers,
            // and reacting to those would drop a live consumer's set.
            if (!oldOwner.empty() && newOwner.empty()) {
                m_manager.noteDeparted(name);
                forgetClient(name);
            }
        });
}

void DbusService::forgetClient(const std::string& client) {
    // A monitor the departed consumer's set left with no frame can be drawn again now that the
    // constraint is gone, and this is the only thing that will retry it.
    applyImportModifierUpdate(m_manager.forgetImportModifiers(client));

    // Its acquire timeline goes too: nothing will ever be handed to that name again.
    m_manager.forgetAcquireTimeline(client);

    // And what it said about its screens' windows: with nobody left to say a window is focused
    // there, a pause that rested on it ends.
    // So do its visibility reports, the lock screen's among them once it exits.
    // And what it said of fullscreen applications: nobody else would ever take it back.
    const bool focusGone = m_manager.forgetOutputFocus(client);
    const bool fullscreenGone = m_manager.forgetOutputFullscreen(client);
    // And of the displays, though its going wakes none of them.
    const bool asleepGone = m_manager.forgetOutputsAsleep(client);
    if (m_manager.forgetOutputVisibility(client) || focusGone || fullscreenGone || asleepGone) m_worker.wake();

    // Likewise its claim on the images it was reading. A consumer that crashed holding a frame --
    // plasmashell restarts are routine, this daemon does not -- would otherwise keep those images
    // out of the ring for good.
    std::vector<FrameAvailable> available;
    for (const int monitorId : m_manager.forgetHeldBuffers(client, &available)) m_worker.post(monitorId);
    announceAvailableFrames(available);
}

template <class Call, class Complete>
void DbusService::postCall(int screen, Call call, Complete complete) {
    const char* sender = m_object->getCurrentlyProcessedMessage().getSender();
    const std::string client = sender ? sender : "";
    // Answered here, before anything is recorded or queued, so a burst costs the worker nothing.
    if (const auto admission = m_manager.admitRequest(client); admission != WallpaperManager::Admission::Admitted) {
        if (admission == WallpaperManager::Admission::FirstRefusal) {
            std::printf("wallpaperx-daemon: refusing requests from %s -- it already has %d waiting to be answered\n",
                        sanitizeForLog(client).c_str(), WallpaperManager::kMaxQueuedRequestsPerClient);
            std::fflush(stdout);
        }
        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorTooManyRequests}, requestRefusal(client)));
        return;
    }
    // Counted down on every path, a throw included: a count left above zero means this client's
    // departure is never applied again, and an image it held stays out of the ring for good.
    try {
        m_worker.postTask([this, call = std::move(call), complete = std::move(complete),
                           client](wallpaperx::RenderWorker::TaskState state) mutable {
            std::exception_ptr failed;
            try {
                // Answered rather than dropped: destroying the Result sends nothing, leaving the client
                // blocked for the full reply timeout on a request that will never run.
                switch (state) {
                    case RenderWorker::TaskState::ShuttingDown:
                        call.returnError(
                            sdbus::Error(sdbus::Error::Name{kErrorShuttingDown}, "the daemon is shutting down"));
                        break;
                    case RenderWorker::TaskState::Busy:
                        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorBusy},
                                                      "too many requests are already waiting; retry"));
                        break;
                    case RenderWorker::TaskState::Run:
                        complete(std::move(call), client);
                        break;
                }
            } catch (...) {
                failed = std::current_exception();
            }
            // Not applied at shutdown: the manager goes with the process, and forgetting would only
            // post work and emit signals during teardown.
            if (m_manager.noteRequestDone(client) && state != RenderWorker::TaskState::ShuttingDown) {
                forgetClient(client);
            }
            if (failed) std::rethrow_exception(failed);
        }, screen);
    } catch (...) {
        // postTask throws only before the task is queued, so nothing else will count this one down.
        if (m_manager.noteRequestDone(client)) forgetClient(client);
        throw;
    }
}

DbusService::~DbusService() {
    // Explicit, because neither destruction order alone is correct: handlers may still be
    // dispatching, setWallpaper() posts to m_worker and GetFrame's task touches m_object, so
    // destroying either first leaves the other dangling. stop() joins the render thread, then
    // leaves post() a no-op for any handler still in flight.
    //
    // The bus watch and the writer's notice go first: both reach into this object, and must stop
    // firing before anything else is torn down.
    m_manager.onConfigWritten({});
    m_manager.onProcessorDecodingChanged({});
    m_manager.onPictureReportChanged({});
    m_busWatch->unregister();
    m_worker.stop();
}

void DbusService::registerVTable() {
    m_object
        ->addVTable(
            sdbus::registerMethod("SetWallpaper")
                .implementedAs([this](const std::string& type, const std::string& path, int32_t monitorId) {
                    return setWallpaper("SetWallpaper", type, path, monitorId, {});
                })
                .withInputParamNames("type", "path", "monitor_id")
                .withOutputParamNames("frame_generation"),
            // A method of its own rather than a fourth argument on SetWallpaper: a changed signature
            // is refused by the bus for every client still sending three.
            sdbus::registerMethod("SetWallpaperWithProperties")
                .implementedAs([this](const std::string& type, const std::string& path, int32_t monitorId,
                                      const WireProperties& properties) {
                    return setWallpaper("SetWallpaperWithProperties", type, path, monitorId, properties);
                })
                .withInputParamNames("type", "path", "monitor_id", "properties")
                .withOutputParamNames("frame_generation"),
            sdbus::registerMethod("SetWallpaperProperties")
                .implementedAs([this](int32_t monitorId, const WireProperties& properties) {
                    setWallpaperProperties(monitorId, properties);
                })
                .withInputParamNames("monitor_id", "properties"),
            answeredOnly(sdbus::registerMethod("GetFrame")
                // Async: the handler hands the export to the GPU thread and returns, so
                // the event loop keeps serving while the frame is produced.
                .implementedAs([this](FrameCall&& call, int32_t monitorId, std::vector<uint64_t> knownBuffers,
                                      bool onTimeline) {
                    // Refused here rather than queued, so an oversized list never reaches the worker.
                    try {
                        WallpaperManager::requireKnownBuffers(knownBuffers);
                    } catch (const InvalidRequest& e) {
                        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what()));
                        return;
                    }
                    postCall(monitorId < 0 ? RenderWorker::kNoScreen : monitorId, std::move(call),
                             [this, monitorId, knownBuffers = std::move(knownBuffers),
                              onTimeline](FrameCall&& queued, const std::string& client) {
                                 completeFrame(std::move(queued), monitorId, client, onTimeline, knownBuffers);
                             });
                })
                .withInputParamNames("monitor_id", "known_buffer_ids", "on_timeline")
                .withOutputParamNames("memory_fd", "width", "height", "memory_size", "handle_type", "sync_fds",
                                      "frame_generation", "drm_format", "drm_modifier", "planes", "device_uuid",
                                      "buffer_id", "acquire_value", "handover")),
            answeredOnly(sdbus::registerMethod("GetAcquireTimeline")
                .implementedAs([this](AcquireTimelineCall&& call) {
                    postCall(RenderWorker::kNoScreen, std::move(call), [this](AcquireTimelineCall&& queued, const std::string& client) {
                        completeGetAcquireTimeline(std::move(queued), client);
                    });
                })
                .withOutputParamNames("timeline")),
            sdbus::registerMethod("ReleaseBuffer")
                .implementedAs([this](int32_t monitorId, uint64_t bufferId, uint64_t handover) {
                    const char* sender = m_object->getCurrentlyProcessedMessage().getSender();
                    releaseBuffer(sender ? sender : "", monitorId, bufferId, handover);
                })
                .withInputParamNames("monitor_id", "buffer_id", "handover"),
            sdbus::registerMethod("SetImportModifiers")
                .implementedAs([this](uint32_t drmFormat, const std::vector<uint64_t>& modifiers) {
                    // The sender's unique name, not anything it could put in the arguments: the
                    // bus assigns it, so a consumer cannot report on another's behalf, and it is
                    // what NameOwnerChanged later names when the reporter exits.
                    const char* sender = m_object->getCurrentlyProcessedMessage().getSender();
                    setImportModifiers(sender ? sender : "", drmFormat, modifiers);
                })
                .withInputParamNames("drm_format", "modifiers"),
            sdbus::registerMethod("SetMonitorOutput")
                .implementedAs([this](int32_t monitorId, const std::string& outputName) {
                    setMonitorOutput(monitorId, outputName);
                })
                .withInputParamNames("monitor_id", "output_name"),
            sdbus::registerMethod("SetOutputSize")
                .implementedAs([this](const std::string& outputName, uint32_t width, uint32_t height) {
                    setOutputSize(outputName, width, height);
                })
                .withInputParamNames("output_name", "width", "height"),
            sdbus::registerMethod("SetOutputVisible")
                .implementedAs([this](const std::string& outputName, bool visible) {
                    // By sender, as SetImportModifiers: the report dies with its reporter.
                    const char* sender = m_object->getCurrentlyProcessedMessage().getSender();
                    setOutputVisible(sender ? sender : "", outputName, visible);
                })
                .withInputParamNames("output_name", "visible"),
            // Sent by the plugin without waiting for an answer, at most at the screen's frame rate, while /config says the
            // scene there follows it; so it is not logged.
            sdbus::registerMethod("SetOutputPointer")
                .implementedAs([this](const std::string& outputName, bool over, double x, double y, bool leftDown) {
                    setOutputPointer(outputName, over ? we::Pointer(we::PointerOver{x, y, leftDown}) : std::nullopt);
                })
                .withInputParamNames("output_name", "over", "x", "y", "left_down"),
            sdbus::registerMethod("SetOutputFullscreen")
                .implementedAs([this](const std::string& outputName, bool fullscreen) {
                    // By sender, as SetOutputVisible.
                    const char* sender = m_object->getCurrentlyProcessedMessage().getSender();
                    setOutputFullscreen(sender ? sender : "", outputName, fullscreen);
                })
                .withInputParamNames("output_name", "fullscreen"),
            sdbus::registerMethod("SetOutputsAsleep")
                .implementedAs([this](const std::map<std::string, bool>& outputs) {
                    // By sender, as SetOutputVisible.
                    const char* sender = m_object->getCurrentlyProcessedMessage().getSender();
                    setOutputsAsleep(sender ? sender : "", outputs);
                })
                .withInputParamNames("outputs"),
            sdbus::registerMethod("SetOtherAppFullscreen")
                .implementedAs([this](const std::string& action) { setOtherAppFullscreen(action); })
                .withInputParamNames("action"),
            sdbus::registerMethod("SetOtherAppAudio")
                .implementedAs([this](const std::string& action) { setOtherAppAudio(action); })
                .withInputParamNames("action"),
            sdbus::registerMethod("SetDisplayAsleep")
                .implementedAs([this](const std::string& action) { setDisplayAsleep(action); })
                .withInputParamNames("action"),
            sdbus::registerMethod("SetOnBattery")
                .implementedAs([this](const std::string& action) { setOnBattery(action); })
                .withInputParamNames("action"),
            sdbus::registerMethod("SetMonitorPause")
                .implementedAs([this](int32_t monitorId, const std::string& mode) { setMonitorPause(monitorId, mode); })
                .withInputParamNames("monitor_id", "mode"),
            sdbus::registerMethod("SetSound").implementedAs([this](bool on) { setSound(on); }).withInputParamNames("on"),
            sdbus::registerMethod("SetMonitorSound")
                .implementedAs([this](int32_t monitorId, bool on) { setMonitorSound(monitorId, on); })
                .withInputParamNames("monitor_id", "on"),
            sdbus::registerMethod("SetFrameRate")
                .implementedAs([this](int32_t rate) { setFrameRate(rate); })
                .withInputParamNames("rate"),
            sdbus::registerMethod("SetMonitorFrameRate")
                .implementedAs([this](int32_t monitorId, int32_t rate) { setMonitorFrameRate(monitorId, rate); })
                .withInputParamNames("monitor_id", "rate"),
            sdbus::registerMethod("SetPostProcessing")
                .implementedAs([this](const std::string& action) { setPostProcessing(action); })
                .withInputParamNames("action"),
            sdbus::registerMethod("SetTextureResolution")
                .implementedAs([this](SettingCall&& call, const std::string& action) {
                    setTextureResolution(std::move(call), action);
                })
                .withInputParamNames("action"),
            sdbus::registerMethod("SetPictureCompression")
                .implementedAs([this](const std::string& action) { setPictureCompression(action); })
                .withInputParamNames("action"),
            sdbus::registerMethod("SetMediaIntegration")
                .implementedAs([this](const std::string& action) { setMediaIntegration(action); })
                .withInputParamNames("action"),
            sdbus::registerMethod("PrepareScenes")
                .implementedAs([this](const std::vector<std::string>& folders, bool whole) { prepareScenes(folders, whole); })
                .withInputParamNames("folders", "whole"),
            sdbus::registerMethod("ForgetSceneData")
                .implementedAs([this](const std::string& folder, const std::string& outputName) { forgetSceneData(folder, outputName); })
                .withInputParamNames("folder", "output_name"),
            sdbus::registerMethod("SetPreset")
                .implementedAs([this](const std::string& preset) { setPreset(preset); })
                .withInputParamNames("preset"),
            sdbus::registerMethod("SetOutputRefreshRate")
                .implementedAs([this](const std::string& outputName, double rate) {
                    setOutputRefreshRate(outputName, rate);
                })
                .withInputParamNames("output_name", "refresh_rate"),
            // A plugin that cannot report the desktop's focus. Kept for one built before
            // SetOutputFocusState.
            sdbus::registerMethod("SetOutputFocus")
                .implementedAs([this](const std::string& outputName, bool windowFocused, bool windowMaximized) {
                    // The sender, for SetImportModifiers' reason: it is what a departure names.
                    const char* sender = m_object->getCurrentlyProcessedMessage().getSender();
                    setOutputFocus(sender ? sender : "", outputName,
                                   windowFocused ? ScreenFocus::Window : ScreenFocus::None, windowMaximized);
                })
                .withInputParamNames("output_name", "window_focused", "window_maximized"),
            sdbus::registerMethod("SetOutputFocusState")
                .implementedAs([this](const std::string& outputName, const std::string& focus, bool windowMaximized) {
                    const std::optional<ScreenFocus> parsed = screenFocusFromName(focus);
                    if (!parsed) {
                        const std::string message = "unknown focus " + sanitizeForLog(focus) +
                                                    " (expected none, window or desktop)";
                        std::fprintf(stderr, "wallpaperx-daemon: SetOutputFocusState rejected: %s\n", message.c_str());
                        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, message);
                    }
                    const char* sender = m_object->getCurrentlyProcessedMessage().getSender();
                    setOutputFocus(sender ? sender : "", outputName, *parsed, windowMaximized);
                })
                .withInputParamNames("output_name", "focus", "window_maximized"),
            sdbus::registerMethod("GetStatus").implementedAs([this]() { return getStatus(); }).withOutputParamNames("status"),
            sdbus::registerMethod("GetPlasmaPlugin")
                .implementedAs([this](PlasmaPluginCall&& call) { completeGetPlasmaPlugin(std::move(call)); })
                .withOutputParamNames("loaded"),
            // frame_generation rides along with the monitor id. A bare FrameReady(monitor)
            // was unambiguous only while rendering was synchronous; now that several
            // requests for one monitor can be in flight, a consumer receiving the signal
            // otherwise cannot tell which frame it is being told about, nor whether the
            // one it already holds is the one being announced.
            sdbus::registerSignal("FrameReady").withParameters<int32_t, uint64_t>("monitor_id", "frame_generation"),
            // No parameters: the only thing a consumer can do with it is ask again, and telling
            // it what the set now is would be telling it what the OTHER consumers reported.
            //
            // Exists because a report refused for sharing no layout with another consumer is not
            // refused for anything the caller can fix -- and a consumer that retried on its own
            // schedule would have to poll. This says "the answer may have changed", once.
            sdbus::registerSignal("ImportModifiersChanged"),
            // No parameters, for the same reason: a consumer reads /config again, and that answer
            // is the whole of what changed. Sent for a wallpaper set, a screen named, a pause, sound,
            // frame-rate or any every-screen setting changed, a screen's `scene` status
            // first built or changed, a screen's last_error appearing, changing or clearing, whatever recorded it, and every screen
            // stopping, for a fullscreen application or the displays' sleep, or starting again.
            sdbus::registerSignal("ConfigChanged"),
            // No parameters: GetStatus's `persistence` may have changed, because a config write
            // returned. Apart from ConfigChanged, which has every consumer read /config again and
            // would do so for each step of a slider; a write changes nothing /config answers.
            sdbus::registerSignal("PersistenceChanged"),
            // No parameters, for PersistenceChanged's reason: a wallpaper's processor_decoding in GetStatus
            // may have changed -- its file's scan ended, or its first picture was drawn.
            sdbus::registerSignal("ProcessorDecodingChanged"))
        .forInterface(std::string(kInterface));
}

void DbusService::completeGetPlasmaPlugin(PlasmaPluginCall call) {
    // Shared: the reply callback must be copyable, and a Result is not.
    const auto answer = std::make_shared<PlasmaPluginCall>(std::move(call));
    m_busWatch->callMethodAsync("GetConnectionUnixProcessID")
        .onInterface("org.freedesktop.DBus")
        .withArguments(std::string(kPlasmaShellService))
        .uponReplyInvoke([this, answer](std::optional<sdbus::Error> error, uint32_t pid) {
            const auto send = [answer](PlasmaPlugin plugin) { answer->returnResults(plasmaPluginName(plugin)); };
            if (error) {
                send(error->getName() == "org.freedesktop.DBus.Error.NameHasNoOwner" ? PlasmaPlugin::None : PlasmaPlugin::Unknown);
                return;
            }
            try {
                m_plasmaPlugin.read(static_cast<pid_t>(pid), send);
            } catch (const std::system_error&) {
                // No thread to be had.
                send(PlasmaPlugin::Unknown);
            }
        });
}

void DbusService::restoreSaved() { m_restored = m_manager.restoreSaved(); }

void DbusService::startRestoredScans() { m_manager.startRestoredScans(m_restored); }

void DbusService::renderRestored() {
    for (const int monitorId : m_restored) m_worker.post(monitorId);
    m_restored.clear();
    // With nothing to restore too: what a start takes to be in force, only a clock round settles.
    m_worker.wake();
}

void DbusService::applyImportModifierUpdate(const ImportModifierUpdate& update) {
    for (const int monitorId : update.toRender) m_worker.post(monitorId);
    if (!update.changed) return;

    try {
        m_object->emitSignal("ImportModifiersChanged").onInterface(kInterface);
    } catch (const std::exception& e) {
        // Losing it costs a consumer whose report was refused the chance to retry until the
        // next change, which is worth a line in the journal but is not worth failing the call
        // that succeeded.
        std::fprintf(stderr, "wallpaperx-daemon: failed to emit ImportModifiersChanged: %s\n", e.what());
    }
}

void DbusService::announceConfigChanged() noexcept {
    try {
        m_object->emitSignal("ConfigChanged").onInterface(kInterface);
    } catch (const std::exception& e) {
        // Not the call's failure: what it changed is recorded. A consumer shows the old answer
        // until the next change or daemon restart.
        std::fprintf(stderr, "wallpaperx-daemon: failed to emit ConfigChanged: %s\n", e.what());
    } catch (...) {
    }
}

void DbusService::announcePersistenceChanged() noexcept {
    try {
        m_object->emitSignal("PersistenceChanged").onInterface(kInterface);
    } catch (const std::exception& e) {
        // A consumer shows the old persistence health until the next write returns.
        std::fprintf(stderr, "wallpaperx-daemon: failed to emit PersistenceChanged: %s\n", e.what());
    } catch (...) {
    }
}

void DbusService::announceProcessorDecodingChanged() noexcept {
    try {
        m_object->emitSignal("ProcessorDecodingChanged").onInterface(kInterface);
    } catch (const std::exception& e) {
        // A consumer shows the old answer until it next reads GetStatus.
        std::fprintf(stderr, "wallpaperx-daemon: failed to emit ProcessorDecodingChanged: %s\n", e.what());
    } catch (...) {
    }
}

void DbusService::emitFrameReady(int monitorId, uint64_t generation) {
    // Called on the render worker's thread when a frame commits, and on the event-loop thread
    // when a release frees an image. sdbus-c++ documents signal emission on IObject as
    // thread-safe by design, so neither needs a hop back to the event loop.
    try {
        m_object->emitSignal("FrameReady")
            .onInterface(kInterface)
            .withArguments(static_cast<int32_t>(monitorId), generation);
    } catch (const std::exception& e) {
        // A failed emit must not escape into the worker thread, where it would be
        // std::terminate. The frame itself is fine and GetFrame will still serve it; only
        // the notification was lost, and a consumer shows its older frame until the next one.
        std::fprintf(stderr, "wallpaperx-daemon: failed to emit FrameReady(monitor=%d, generation=%llu): %s\n",
                     monitorId, static_cast<unsigned long long>(generation), e.what());
    }
}

uint64_t DbusService::setWallpaper(const char* method, const std::string& type, const std::string& path,
                                   int32_t monitorId, const WireProperties& properties) {
    // On entry, not on success: most clients drop the error reply, so logging afterwards
    // left failed requests indistinguishable from ones that never arrived. Both strings
    // come off the wire, hence sanitizeForLog -- see log_escape.h.
    // The count only when there are some, so a line with none reads as it always has. One printf:
    // the render thread writes stdout too, and could land inside a line built from several.
    const std::string counted = properties.empty() ? "" : ", properties=" + std::to_string(properties.size());
    std::printf("wallpaperx-daemon: %s(type=%s, path=%s, monitor=%d%s)\n", method, sanitizeForLog(type).c_str(),
                sanitizeForLog(path).c_str(), monitorId, counted.c_str());
    std::fflush(stdout);

    uint64_t acceptedAt = 0;
    try {
        acceptedAt = m_manager.requestWallpaper(type, path, monitorId, fromWire(properties));
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: %s rejected (monitor=%d): %s\n", method, monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wallpaperx-daemon: %s failed (monitor=%d): %s\n", method, monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }

    // Posted for every accepted type, drawable or not: a type this build cannot render still
    // needs its monitor's target released, and that is GPU work, so it belongs on the
    // worker rather than in this handler.
    m_worker.post(monitorId);
    announceConfigChanged();
    return acceptedAt;
}

void DbusService::setWallpaperProperties(int32_t monitorId, const WireProperties& properties) {
    bool redraw = false;
    WallpaperProperties next;
    WallpaperProperties replaced;
    try {
        next = fromWire(properties);
        redraw = m_manager.setWallpaperProperties(monitorId, next, &replaced);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetWallpaperProperties rejected (monitor=%d): %s\n", monitorId,
                     e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetWallpaperProperties failed (monitor=%d): %s\n", monitorId,
                     e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }
    // After the call, unlike setWallpaper(): what changed is only known against what it replaced, and a
    // repeat that changes nothing is not logged. Keys are checked safe to log unescaped; values are
    // numbers, booleans, colours and mode names. A line lost for want of memory does not make the
    // accepted change an error.
    if (replaced != next) {
        try {
            std::printf("wallpaperx-daemon: SetWallpaperProperties(monitor=%d, changed=%s)\n", monitorId,
                        changedPropertiesText(replaced, next).c_str());
            std::fflush(stdout);
        } catch (const std::bad_alloc&) {
        }
    }

    // The round this wakes times the picture waiting after it at the new speed, which the worker's
    // current sleep was computed without, and lays it out anew.
    if (redraw) m_worker.post(monitorId);
    m_worker.wake();
}

void DbusService::setImportModifiers(const std::string& client, uint32_t drmFormat,
                                     const std::vector<uint64_t>& modifiers) {
    std::printf("wallpaperx-daemon: SetImportModifiers(client=%s, drm_format=%u, count=%zu)\n",
                sanitizeForLog(client).c_str(), drmFormat, modifiers.size());
    std::fflush(stdout);

    ImportModifierUpdate update;
    try {
        update = m_manager.setImportModifiers(client, drmFormat, modifiers);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetImportModifiers rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    }

    // Every monitor holding a frame built against the old set. Each re-render announces its own
    // FrameReady, which is what tells the consumer to fetch the newly compatible frame.
    applyImportModifierUpdate(update);
}

void DbusService::setMonitorOutput(int32_t monitorId, const std::string& outputName) {
    std::printf("wallpaperx-daemon: SetMonitorOutput(monitor=%d, output=%s)\n", monitorId,
                sanitizeForLog(outputName).c_str());
    std::fflush(stdout);

    std::vector<int> redraw;
    bool rebound = false;
    try {
        rebound = m_manager.setMonitorOutput(monitorId, outputName, redraw);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetMonitorOutput rejected (monitor=%d): %s\n",
                     monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        // A write that failed leaves the binding standing, so the redraws it owes are still owed.
        // A save that could not be queued undid the binding and owes none.
        for (const int id : redraw) m_worker.post(id);
        m_worker.wake();
        // Which of the two it was is not known here, and a needless read costs a consumer little.
        announceConfigChanged();
        // As SetWallpaper does: the save behind this can throw on a machine out of threads
        // or memory, and letting that escape the callback tells the client nothing.
        std::fprintf(stderr, "wallpaperx-daemon: SetMonitorOutput failed (monitor=%d): %s\n",
                     monitorId, e.what());
        const bool pending = dynamic_cast<const SavePending*>(&e) != nullptr;
        throw sdbus::Error(sdbus::Error::Name{pending ? kErrorSavePending : kErrorRenderFailed}, e.what());
    }

    // A name carries its screen's size, so moving one can change what a monitor is drawn at.
    for (const int id : redraw) m_worker.post(id);
    // And its window report, whose loss can end a pause.
    m_worker.wake();
    if (rebound) announceConfigChanged();
}

void DbusService::setOutputSize(const std::string& outputName, uint32_t width, uint32_t height) {
    std::printf("wallpaperx-daemon: SetOutputSize(output=%s, width=%u, height=%u)\n",
                sanitizeForLog(outputName).c_str(), width, height);
    std::fflush(stdout);

    std::vector<int> redraw;
    try {
        m_manager.setOutputSize(outputName, width, height, redraw);
    } catch (const UnknownOutput& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputSize rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorUnknownOutput}, e.what());
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputSize rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        // No redraw: a size whose save could not be queued was undone.
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputSize failed: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }

    for (const int id : redraw) m_worker.post(id);
}

void DbusService::setOutputVisible(const std::string& client, const std::string& outputName, bool visible) {
    // Changes and refusals only: every wallpaper item reports when it starts and several can share
    // one screen, so most reports change nothing, and logging each would bury the ones that do.
    try {
        if (m_manager.setOutputVisible(outputName, visible, client)) {
            std::printf("wallpaperx-daemon: SetOutputVisible(output=%s, visible=%s)\n",
                        sanitizeForLog(outputName).c_str(), visible ? "true" : "false");
            std::fflush(stdout);
        }
    } catch (const UnknownOutput& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputVisible rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorUnknownOutput}, e.what());
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputVisible rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    }

    // What resumes a video stopped because nothing could see it. No render is posted: the monitor
    // still holds the picture it stopped on, and the clock round this wake runs is what decides
    // whether anything has to be drawn or reopened.
    m_worker.wake();
}

void DbusService::setOutputPointer(const std::string& outputName, const we::Pointer& pointer) {
    bool kept = false;
    try {
        kept = m_manager.setOutputPointer(outputName, pointer);
    } catch (const InvalidRequest& e) {
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    }
    if (kept) m_worker.wake();
}

void DbusService::setMonitorPause(int32_t monitorId, const std::string& mode) {
    // Changes only, as the two sound settings below: a client may re-send its state on every call.
    try {
        if (m_manager.setMonitorPause(monitorId, mode)) {
            std::printf("wallpaperx-daemon: SetMonitorPause(monitor=%d, mode=%s)\n", monitorId,
                        sanitizeForLog(mode).c_str());
            std::fflush(stdout);
            // /config carries the mode, which the app shows and an older plugin follows.
            announceConfigChanged();
        }
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetMonitorPause rejected (monitor=%d): %s\n", monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetMonitorPause failed (monitor=%d): %s\n", monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }

    // No render: a paused video keeps the picture it is showing, and one resumed goes on from it.
    m_worker.wake();
}

void DbusService::setOutputFullscreen(const std::string& client, const std::string& outputName, bool fullscreen) {
    try {
        if (!m_manager.setOutputFullscreen(outputName, fullscreen, client)) return;
        std::printf("wallpaperx-daemon: SetOutputFullscreen(output=%s, fullscreen=%s)\n",
                    sanitizeForLog(outputName).c_str(), fullscreen ? "true" : "false");
        std::fflush(stdout);
    } catch (const UnknownOutput& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputFullscreen rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorUnknownOutput}, e.what());
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputFullscreen rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    }
    m_worker.wake();
}

void DbusService::setOtherAppFullscreen(const std::string& action) {
    setEveryScreen("SetOtherAppFullscreen", "action", action,
                   [&](std::vector<int>&) { return m_manager.setOtherAppFullscreen(action); });
}

void DbusService::setOtherAppAudio(const std::string& action) {
    setEveryScreen("SetOtherAppAudio", "action", action,
                   [&](std::vector<int>&) { return m_manager.setOtherAppAudio(action); });
}

void DbusService::setOutputsAsleep(const std::string& client, const std::map<std::string, bool>& outputs) {
    try {
        if (!m_manager.setOutputsAsleep(outputs, client)) return;
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputsAsleep rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    }
    std::string told;
    for (const auto& [name, asleep] : outputs) {
        told += (told.empty() ? "" : ", ") + sanitizeForLog(name) + (asleep ? " asleep" : " awake");
    }
    std::printf("wallpaperx-daemon: SetOutputsAsleep(%s)\n", told.c_str());
    std::fflush(stdout);
    m_worker.wake();
}

void DbusService::setDisplayAsleep(const std::string& action) {
    setEveryScreen("SetDisplayAsleep", "action", action,
                   [&](std::vector<int>&) { return m_manager.setDisplayAsleep(action); });
}

void DbusService::setOnBattery(const std::string& action) {
    setEveryScreen("SetOnBattery", "action", action, [&](std::vector<int>&) { return m_manager.setOnBattery(action); });
}

void DbusService::setEveryScreen(const char* method, const char* argument, const std::string& value,
                                 const std::function<bool(std::vector<int>& redraw)>& set) {
    std::vector<int> redraw;
    bool changed = false;
    try {
        changed = set(redraw);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: %s rejected: %s\n", method, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        // No redraw: a change whose save could not be queued was undone.
        std::fprintf(stderr, "wallpaperx-daemon: %s failed: %s\n", method, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }
    if (!changed) return;
    std::printf("wallpaperx-daemon: %s(%s=%s)\n", method, argument, sanitizeForLog(value).c_str());
    std::fflush(stdout);
    announceConfigChanged();
    for (const int id : redraw) m_worker.post(id);
    // Every clock-driven setting, and a preset's frame rate, take effect from the clock's next round.
    m_worker.wake();
}

void DbusService::setPostProcessing(const std::string& action) {
    setEveryScreen("SetPostProcessing", "action", action,
                   [&](std::vector<int>& redraw) { return m_manager.setPostProcessing(action, redraw); });
}

void DbusService::setTextureResolution(SettingCall call, const std::string& action) {
    try {
        WallpaperManager::requireTextureResolution(action);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetTextureResolution rejected: %s\n", e.what());
        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what()));
        return;
    }
    postCall(RenderWorker::kEveryScreen, std::move(call), [this, action](SettingCall&& queued, const std::string&) {
        std::vector<int> redraw;
        bool changed = false;
        std::string failed;
        try {
            changed = m_manager.setTextureResolution(action, redraw, m_worker.otherWork());
        } catch (const std::exception& e) {
            failed = sanitizeForLog(e.what(), 1024, LogFraming::Bare);
            if (failed.empty()) failed = "for no reason given";
            std::fprintf(stderr, "wallpaperx-daemon: SetTextureResolution failed: %s\n", failed.c_str());
        }
        if (changed) {
            std::printf("wallpaperx-daemon: SetTextureResolution(action=%s)\n", sanitizeForLog(action).c_str());
            std::fflush(stdout);
            announceConfigChanged();
        }
        for (const int id : redraw) m_worker.post(id);
        if (failed.empty()) {
            queued.returnResults();
        } else {
            queued.returnError(sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, failed));
        }
    });
}

void DbusService::setPictureCompression(const std::string& action) {
    setEveryScreen("SetPictureCompression", "action", action,
                   [&](std::vector<int>&) { return m_manager.setPictureCompression(action); });
}

void DbusService::setMediaIntegration(const std::string& action) {
    setEveryScreen("SetMediaIntegration", "action", action,
                   [&](std::vector<int>& redraw) { return m_manager.setMediaIntegration(action, redraw); });
}

// Of its form only: whether an item is there is not asked.
void DbusService::requireSceneFolder(const char* method, const std::string& folder) {
    if (!folder.empty() && folder.front() == '/' && folder.size() <= kMaxSceneFolderBytes && folder.find('\0') == std::string::npos) return;
    const std::string why = "a scene folder must be an absolute path of at most " + std::to_string(kMaxSceneFolderBytes) +
                            " bytes: " + sanitizeForLog(folder);
    std::fprintf(stderr, "wallpaperx-daemon: %s rejected: %s\n", method, why.c_str());
    throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, why);
}

void DbusService::prepareScenes(const std::vector<std::string>& folders, bool whole) {
    if (folders.size() > kMaxPreparedScenes) {
        const std::string why = std::format("at most {} scene folders are taken, not {}", kMaxPreparedScenes, folders.size());
        std::fprintf(stderr, "wallpaperx-daemon: PrepareScenes rejected: %s\n", why.c_str());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, why);
    }
    for (const std::string& folder : folders) requireSceneFolder("PrepareScenes", folder);
    std::printf("wallpaperx-daemon: PrepareScenes(%zu folders%s)\n", folders.size(), whole ? ", the whole library" : "");
    std::fflush(stdout);
    m_manager.prepareScenes(folders, whole);
}

void DbusService::forgetSceneData(const std::string& folder, const std::string& outputName) {
    requireSceneFolder("ForgetSceneData", folder);
    std::printf("wallpaperx-daemon: ForgetSceneData(folder=%s, output=%s)\n", sanitizeForLog(folder).c_str(), sanitizeForLog(outputName).c_str());
    std::fflush(stdout);
    std::vector<int> redraw;
    try {
        m_manager.forgetSceneData(folder, outputName, redraw);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: ForgetSceneData rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    }
    for (const int id : redraw) m_worker.post(id);
}

void DbusService::setPreset(const std::string& preset) {
    setEveryScreen("SetPreset", "preset", preset,
                   [&](std::vector<int>& redraw) { return m_manager.setPreset(preset, redraw); });
}

void DbusService::setSound(bool on) {
    bool changed = false;
    try {
        changed = m_manager.setSound(on);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetSound failed: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }
    if (changed) {
        std::printf("wallpaperx-daemon: SetSound(on=%s)\n", on ? "true" : "false");
        std::fflush(stdout);
        announceConfigChanged();
        // The round this runs starts or stops the heard screen's sound.
        m_worker.wake();
    }
}

void DbusService::setMonitorSound(int32_t monitorId, bool on) {
    bool changed = false;
    try {
        changed = m_manager.setMonitorSound(monitorId, on);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetMonitorSound rejected (monitor=%d): %s\n", monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetMonitorSound failed (monitor=%d): %s\n", monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }
    if (changed) {
        std::printf("wallpaperx-daemon: SetMonitorSound(monitor=%d, on=%s)\n", monitorId, on ? "true" : "false");
        std::fflush(stdout);
        announceConfigChanged();
        m_worker.wake();
    }
}

void DbusService::setFrameRate(int32_t rate) {
    bool changed = false;
    try {
        changed = m_manager.setFrameRate(rate);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetFrameRate rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetFrameRate failed: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }
    if (changed) {
        std::printf("wallpaperx-daemon: SetFrameRate(rate=%d)\n", rate);
        std::fflush(stdout);
        announceConfigChanged();
        m_worker.wake();
    }
}

void DbusService::setMonitorFrameRate(int32_t monitorId, int32_t rate) {
    bool changed = false;
    try {
        changed = m_manager.setMonitorFrameRate(monitorId, rate);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetMonitorFrameRate rejected (monitor=%d): %s\n", monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetMonitorFrameRate failed (monitor=%d): %s\n", monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }
    if (changed) {
        std::printf("wallpaperx-daemon: SetMonitorFrameRate(monitor=%d, rate=%d)\n", monitorId, rate);
        std::fflush(stdout);
        announceConfigChanged();
        m_worker.wake();
    }
}

void DbusService::setOutputRefreshRate(const std::string& outputName, double rate) {
    bool changed = false;
    try {
        changed = m_manager.setOutputRefreshRate(outputName, rate);
        if (changed) {
            std::printf("wallpaperx-daemon: SetOutputRefreshRate(output=%s, refresh_rate=%.3f)\n",
                        sanitizeForLog(outputName).c_str(), rate);
            std::fflush(stdout);
        }
    } catch (const UnknownOutput& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputRefreshRate rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorUnknownOutput}, e.what());
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputRefreshRate rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        // The log line can fail after the rate was recorded, which still has to be applied.
        if (changed) m_worker.wake();
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputRefreshRate failed: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }
    if (changed) m_worker.wake();
}

void DbusService::setOutputFocus(const std::string& client, const std::string& outputName, ScreenFocus focus,
                                 bool windowMaximized) {
    // Refusals only: this follows every change of the focused window.
    try {
        m_manager.setOutputFocus(client, outputName, focus, windowMaximized);
    } catch (const UnknownOutput& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputFocus rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorUnknownOutput}, e.what());
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputFocus rejected: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wallpaperx-daemon: SetOutputFocus failed: %s\n", e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorRenderFailed}, e.what());
    }

    m_worker.wake();
}

void DbusService::releaseBuffer(const std::string& client, int32_t monitorId, uint64_t bufferId,
                                uint64_t handover) {
    std::vector<int> toRender;
    std::vector<FrameAvailable> toAnnounce;
    try {
        toRender = m_manager.releaseBuffer(client, monitorId, bufferId, handover, &toAnnounce);
    } catch (const InvalidRequest& e) {
        std::fprintf(stderr, "wallpaperx-daemon: ReleaseBuffer rejected (monitor=%d): %s\n", monitorId, e.what());
        throw sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what());
    }
    // A render that had nowhere to draw, now that this image is free.
    for (const int id : toRender) m_worker.post(id);
    announceAvailableFrames(toAnnounce);
}

// Re-announces a frame nothing is going to redraw. A consumer refused for want of a free image
// has no other trigger to ask again, and a consumer that already has this generation ignores it,
// so this is the whole recovery mechanism and it needs no record of who was refused.
void DbusService::announceAvailableFrames(const std::vector<FrameAvailable>& available) {
    for (const FrameAvailable& frame : available) emitFrameReady(frame.monitorId, frame.generation);
}

void DbusService::completeFrame(FrameCall call, int32_t monitorId, const std::string& client, bool onTimeline,
                                const std::vector<uint64_t>& knownBuffers) {
    // Runs on the render worker's thread. Every path below answers `call`; a frame that fails to
    // send is answered with an error where the bus still allows it, then rethrown for the worker
    // to log.
    constexpr const char* method = "GetFrame";
    FrameExport exported;
    // Filled only by an export that failed after taking an image out of the ring. Never throws, so
    // the call below is still answered.
    std::vector<int> toRender;
    std::vector<FrameAvailable> toAnnounce;
    const auto reportFreed = [&]() noexcept {
        try {
            for (const int id : toRender) m_worker.post(id);
            announceAvailableFrames(toAnnounce);
        } catch (...) {
        }
    };
    try {
        exported = m_manager.exportCurrentFrame(monitorId, client, onTimeline, knownBuffers, toRender, &toAnnounce);
    } catch (const InvalidRequest& e) {
        reportFreed();
        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorInvalidArgs}, e.what()));
        return;
    } catch (const std::exception& e) {
        reportFreed();
        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorExportFailed}, e.what()));
        return;
    }

    if (!exported.handle) {
        // Answered separately because a polling consumer must respond differently: NoFrame
        // means ask again, RenderFailed means stop asking and show the reason. The reply
        // carries the render's own error text, otherwise reachable only through GetStatus.
        if (exported.reason == NoFrameReason::RenderFailed) {
            call.returnError(sdbus::Error(sdbus::Error::Name{kErrorRenderFailed},
                                          "the last render for monitor " + std::to_string(monitorId) +
                                              " failed: " + exported.lastError));
            return;
        }
        if (exported.reason == NoFrameReason::NoFreeImage) {
            // Logged where the served hand-overs are logged: a wallpaper that stops changing for
            // one consumer while the daemon keeps rendering is otherwise invisible. Named,
            // because which of two consumers was refused is the whole diagnosis. Once per episode:
            // a consumer refused while a video plays is refused again for every picture.
            if (exported.firstRefusal) {
                std::printf("wallpaperx-daemon: %s(monitor=%d) refused for %s -- no image may be handed over "
                            "until one is released or more can be made\n",
                            method, monitorId, sanitizeForLog(client).c_str());
                std::fflush(stdout);
            }
            call.returnError(sdbus::Error(sdbus::Error::Name{kErrorNoFreeImage},
                                          "monitor " + std::to_string(monitorId) +
                                              " has no image to hand over -- one must stay free for the next "
                                              "render, nothing is taken back from a consumer that may still be "
                                              "reading, and for a second consumer more of them may have to be made "
                                              "first, which memory or the GPU (GetStatus) can put off; ask again when "
                                              "the daemon announces a frame"));
            return;
        }
        if (exported.reason == NoFrameReason::TooManyDescriptors) {
            if (exported.firstRefusal) {
                logDescriptorRefusal(std::string(method) + "(monitor=" + std::to_string(monitorId) + ")", client);
            }
            call.returnError(sdbus::Error(sdbus::Error::Name{kErrorTooManyDescriptors}, descriptorRefusal(client)));
            return;
        }
        if (exported.reason == NoFrameReason::Stopped) {
            call.returnError(sdbus::Error(sdbus::Error::Name{kErrorStopped},
                                          "no wallpaper is loaded while an application is fullscreen or every display "
                                          "asleep, nor by a daemon that has just started until it knows that "
                                          "neither is so"));
            return;
        }
        if (exported.reason == NoFrameReason::Unsupported) {
            // No lastError: this is not a failure and nothing wrote one. The type can only be one
            // of requestWallpaper()'s literals, and is escaped all the same.
            call.returnError(sdbus::Error(sdbus::Error::Name{kErrorUnsupported},
                                          "monitor " + std::to_string(monitorId) + " holds a " +
                                              sanitizeForLog(exported.type, 64) +
                                              " wallpaper, a type this build cannot render, so no "
                                              "frame will ever be produced for it"));
            return;
        }
        call.returnError(
            sdbus::Error(sdbus::Error::Name{kErrorNoFrame},
                         "no frame available for monitor " + std::to_string(monitorId) +
                             (exported.reason == NoFrameReason::NeverRequested
                                  ? " (call SetWallpaper first)"
                                  : " yet -- a request is recorded but no frame has been produced for it")));
        return;
    }

    const FrameHandle& handle = *exported.handle;
    try {
        sendFrame(call, handle);
    } catch (...) {
        // Whatever went wrong, nothing reached the bus: the caller cannot name this image to release
        // it, so the claim and the descriptors charged for it go now rather than at its departure.
        // Each step on its own, and the original failure is the one rethrown for the worker to log.
        try {
            std::vector<FrameAvailable> toAnnounce;
            for (const int id : m_manager.withdrawHandover(monitorId, client, handle, &toAnnounce)) {
                m_worker.post(id);
            }
            announceAvailableFrames(toAnnounce);
        } catch (...) {
        }
        try {
            call.returnError(sdbus::Error(sdbus::Error::Name{kErrorExportFailed},
                                          "the frame for monitor " + std::to_string(monitorId) + " could not be sent"));
        } catch (...) {
        }
        throw;
    }

    // The one line that shows a consumer actually took a frame. Without it the log records
    // wallpapers being set and nothing collecting them, so a plugin that never fetched and one
    // that fetched and drew read identically -- which cost a whole session of misreading a
    // silent log as a failure.
    // Whether an acquire went with it, for the same reason: a frame handed over unsynchronised is
    // read without the queue-family acquire, and nothing downstream of here says so.
    // Whether the memory went too, since a consumer drawing an import it no longer has is
    // otherwise indistinguishable here from one drawing the new picture.
    if (!m_manager.handoverDelivered(monitorId, client)) {
        std::printf("wallpaperx-daemon: %s(monitor=%d) served generation %llu as %s, %s, %s\n", method, monitorId,
                    static_cast<unsigned long long>(handle.generation),
                    handle.frame.type == ExportedFrame::HandleType::DmaBuf ? "dma_buf" : "opaque fd",
                    handle.frame.fd >= 0 ? "memory sent" : "memory already held",
                    handle.acquireValue != 0 ? "with a value on its acquire timeline"
                    : handle.acquireFd >= 0  ? "with an acquire semaphore"
                                             : "unsynchronised");
        std::fflush(stdout);
    }
}

void DbusService::sendFrame(const FrameCall& call, const FrameHandle& handle) {
    const ExportedFrame& frame = handle.frame;

    // adopt_fd, not the duplicating constructor: exportFrame() handed over ownership of a fresh
    // fd and nothing else closes it. Adopted on the first lines after the export, each before it
    // is pushed, so a throw below -- out of a vector included -- runs ~UnixFd: a polling consumer
    // calls this repeatedly, so a leak becomes EMFILE.
    std::vector<sdbus::UnixFd> memoryFd;
    std::vector<sdbus::UnixFd> syncFds;
    {
        sdbus::UnixFd memory(frame.fd, sdbus::adopt_fd);
        sdbus::UnixFd acquire(handle.acquireFd, sdbus::adopt_fd);
        if (memory.isValid()) memoryFd.push_back(std::move(memory));
        if (acquire.isValid()) syncFds.push_back(std::move(acquire));
    }

    std::vector<sdbus::Struct<uint64_t, uint64_t>> planes;
    planes.reserve(frame.planes.size());
    for (const ExportedFramePlane& plane : frame.planes) {
        planes.emplace_back(plane.offset, plane.rowPitch);
    }

    // sync_fds: an already-signalled binary semaphore the consumer waits on before sampling. It
    // carries the queue-family acquire and the layout transition reversing the render's release,
    // which the importing API has no other way to express. Empty only where the GPU cannot export
    // one, or where the picture carries a value instead; a consumer that cannot wait may close it
    // and read anyway, which is undefined.
    const int32_t handleType = frame.type == ExportedFrame::HandleType::DmaBuf ? 1 : 0;
    // Which GPU allocated the memory. An opaque fd is importable only on that device, and without
    // this the plugin can only report the driver's refusal.
    std::vector<uint8_t> deviceUuid(frame.deviceUuid.begin(), frame.deviceUuid.end());
    // buffer_id: which image, as against frame_generation's which render. A consumer keeping
    // several buffers imports each id once. acquire_value: the value to wait for, already reached,
    // standing in for sync_fds; 0 when sync_fds carries the acquire. handover: what ReleaseBuffer
    // names to give this reply back, 0 when no claim was recorded.
    call.returnResults(memoryFd, frame.width, frame.height, frame.memorySize, handleType, syncFds,
                       handle.generation, frame.drmFormat, frame.modifier, planes, deviceUuid, frame.bufferId,
                       handle.acquireValue, handle.handover ? handle.handover->number : 0);
}

void DbusService::completeGetAcquireTimeline(AcquireTimelineCall call, const std::string& client) {
    // The worker's thread, like completeFrame(), and under the same rule: nothing escapes.
    int fd = -1;
    try {
        fd = m_manager.acquireTimelineFd(client);
    } catch (const TimelineUnavailable& e) {
        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorUnsupported}, e.what()));
        return;
    } catch (const TimelineLimitReached& e) {
        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorBusy}, e.what()));
        return;
    } catch (const TimelineCopyLimitReached& e) {
        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorTooManyTimelineCopies}, e.what()));
        return;
    } catch (const DescriptorLimitReached& e) {
        if (e.firstRefusal) logDescriptorRefusal("GetAcquireTimeline", client);
        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorTooManyDescriptors}, descriptorRefusal(client)));
        return;
    } catch (const std::exception& e) {
        call.returnError(sdbus::Error(sdbus::Error::Name{kErrorExportFailed}, e.what()));
        return;
    }
    // Adopted at once, so a throw below still closes it.
    sdbus::UnixFd timeline(fd, sdbus::adopt_fd);
    call.returnResults(timeline);
    m_manager.timelineCopyDelivered(client);
}

std::string DbusService::getStatus() {
    nlohmann::json status;
    status["running"] = true;

    // One snapshot for both halves: reading the GPU block and the monitor map under
    // separate locks would let a render commit between them and produce a reply claiming
    // no GPU beside a monitor that already has a frame.
    const WallpaperManager::Snapshot snap = m_manager.snapshot();
    const GpuStatus& gpu = snap.gpu;
    nlohmann::json gpuJson{{"initialized", gpu.initialized}};
    if (gpu.initialized) {
        // Escaped like every other string that came from outside this process. The driver
        // is a likelier source of an odd byte than of an attack, but a client should not
        // have to know which published strings are safe and which are not.
        gpuJson["name"] = sanitizeForLog(gpu.name, 1024, LogFraming::Bare);
        // Which descriptor tier a machine resolved to is the first thing worth knowing
        // when a bug reproduces on one GPU and not another.
        gpuJson["descriptor_tier"] = gpu.descriptorTier;
        // Whether GetFrame's sync_fds carries anything. A consumer seeing an empty array
        // otherwise cannot tell "this daemon produces none" from "this frame had none".
        gpuJson["frame_sync"] = gpu.frameSync ? "semaphore" : "none";
        gpuJson["video_inline_parameters"] = gpu.videoInlineParameters;
    }
    status["gpu"] = std::move(gpuJson);

    // The one dependency /health cannot report on: if the bind failed, something else is
    // answering that port and will say whatever it likes.
    status["config_server"] = {{"status", toString(snap.health.configServer.status)},
                               {"detail", snap.health.configServer.detail}};

    status["persistence"] = {{"status", toString(snap.health.persistence.status)},
                             {"detail", snap.health.persistence.detail}};

    nlohmann::json wallpapers = nlohmann::json::object();
    for (const auto& [monitorId, monitor] : snap.monitors) {
        // Sanitized on the way out, not in storage: the recorded path is what gets opened and
        // must stay byte-exact. JSON escaping is no substitute -- nlohmann escapes below 0x20
        // but not U+202E, the isolates or DEL, so `busctl` could show an admin a path other
        // than the one on disk. `type` needs none; requestWallpaper allows four literals.
        //
        // path_literal is the field to act on: the bytes as stored, handed straight back to
        // SetWallpaper. Null rather than absent when they are not valid UTF-8, since an absent
        // key is indistinguishable from an older daemon.
        const std::optional<std::string> literal = literalPath(monitor.path);
        nlohmann::json entry{{"type", monitor.type},
                             {"path", sanitizeForLog(monitor.path, 4096, LogFraming::Bare)},
                             {"path_literal", literal ? nlohmann::json(*literal) : nlohmann::json(nullptr)},
                             {"generation", monitor.generation},
                             {"has_frame", monitor.hasFrame}};
        // Keys need no escaping, since propertiesError() admits only ASCII letters, digits and "_-.".
        entry["properties"] = toJson(monitor.properties);
        if (monitor.hasFrame) {
            entry["width"] = monitor.width;
            entry["height"] = monitor.height;
        }
        // What the next render draws at, and whether a screen reported it. Always emitted: a
        // monitor drawn at the default size looks healthy in every other field.
        entry["target_width"] = monitor.targetSize.width;
        entry["target_height"] = monitor.targetSize.height;
        entry["target_size_source"] = monitor.targetSizeReported ? "reported" : "default";
        // Present only when the last request failed. Since SetWallpaper now replies
        // before the render is attempted, this is the only place a render failure is
        // reported at all -- a client that gets a successful reply and then no
        // FrameReady looks here to find out why.
        if (!monitor.lastError.empty()) {
            entry["last_error"] = monitor.lastError;
        }
        // The other reason a successful SetWallpaper never yields a FrameReady, and not a
        // failure, so it gets its own key rather than last_error. Always emitted: a key
        // that appears only in the bad case is one a client learns about by hitting it.
        // Shares isRenderableType() with GetFrame so the two cannot disagree.
        entry["unsupported"] = !isRenderableType(monitor.type);
        // The third reason a successful SetWallpaper produces no FrameReady: every image on
        // this monitor is being read and the render is waiting for one back. Always emitted,
        // and zero for a monitor that is keeping up -- a producer quietly drawing less often
        // than it was asked to is otherwise indistinguishable from one that is not.
        entry["deferred_renders"] = monitor.deferredRenders;
        // Why a consumer sees no new frame while this monitor keeps committing them: its images
        // are not coming back. Always emitted, like the count above, which cannot report this.
        entry["refused_handovers"] = monitor.refusedHandovers;
        // Who is holding which image. The count above says a hand-over was refused; only this says
        // by whom it is being kept, which is the whole diagnosis of a screen that has stopped --
        // an image is given back by its holder or by that holder leaving the bus, and by nothing
        // else. Names are bus-assigned but escaped like every other string that came from outside
        // this process.
        // `descriptors` is what this monitor's hand-overs to that holder count against
        // kMaxDescriptorsPerClient: an image fetched again while held is one claim but another reply.
        nlohmann::json holders = nlohmann::json::array();
        for (const BufferHold& hold : monitor.holds) {
            std::vector<uint64_t> ids;
            for (const HeldBuffer& buffer : hold.buffers) ids.push_back(buffer.id);
            holders.push_back({{"client", sanitizeForLog(hold.client, 256, LogFraming::Bare)},
                               {"buffers", std::move(ids)},
                               {"descriptors", WallpaperManager::descriptorsOf(hold)}});
        }
        entry["holders"] = std::move(holders);
        // Why a video has stopped moving, in the two facts it is decided from: what the screen
        // last said about being drawn, and whether anything has taken a picture off this monitor
        // recently. A stopped wallpaper reads identically in every other field.
        entry["screen_visible"] = monitor.screenVisible;
        entry["watched"] = monitor.watched;
        // A video's only: whether parts of it are decoded by the processor, and why.
        if (monitor.processorDecoding) {
            entry["processor_decoding"] = {{"state", toString(monitor.processorDecoding->state)},
                                           {"reasons", monitor.processorDecoding->reasons}};
        }
        // A scene's only, once built: what of it is not drawn yet, a sentence of the daemon's own
        // words, and what in it moves. And settings_not_applied, present only while this
        // screen's setting values are not the ones its picture shows, or that is laid out for another
        // screen's size: why, escaped like last_error,
        // and beside a frame, which last_error never is. And pictures_not_compressed, the same kind
        // of note, while the screen's scene is drawn from the item's own pictures though compressed
        // copies are wanted.
        if (monitor.scene) entry["scene"] = toJson(*monitor.scene);
        wallpapers[std::to_string(monitorId)] = std::move(entry);
    }
    status["wallpapers"] = wallpapers;

    // Its own object, not a field on each wallpaper: a screen can be named before anything
    // is chosen for it, leaving no wallpaper entry to carry the name. The cap is the bound
    // the name was accepted under, so nothing truncates -- truncation is the only way
    // escaping could map two names onto one key and drop a screen from here.
    nlohmann::json outputs = nlohmann::json::object();
    nlohmann::json outputsLiteral = nlohmann::json::object();
    for (const auto& [name, monitorId] : snap.outputs) {
        outputs[sanitizeForLog(name, kMaxOutputNameBytes, LogFraming::Bare)] = monitorId;
        // Keyed by the bytes the client sent, because the escaped key above is a display
        // form and matches nothing the caller holds. Safe as a key: outputNameError()
        // refused invalid UTF-8 before the name was ever stored, so dump() cannot throw.
        outputsLiteral[name] = monitorId;
    }
    status["outputs"] = std::move(outputs);
    status["outputs_literal"] = std::move(outputsLiteral);

    // Its own object for the reason `outputs` is: a screen can be set to pause before anything is
    // chosen for it. `mode` is null for a setting a newer build wrote, which this one keeps and
    // does not apply; `paused` is what that setting, the screen's last report and its wallpaper's own
    // "paused" come to now.
    nlohmann::json pause = nlohmann::json::object();
    for (const auto& [monitorId, monitor] : snap.pause) {
        pause[std::to_string(monitorId)] = {
            {"mode", monitor.mode ? nlohmann::json(toString(*monitor.mode)) : nlohmann::json(nullptr)},
            {"paused", monitor.paused},
            {"focus", toString(monitor.focus)},
            {"window_focused", monitor.focus == ScreenFocus::Window},
            {"window_maximized", monitor.windowMaximized},
            {"fullscreen", monitor.fullscreen}};
    }
    status["pause"] = std::move(pause);

    // `action` is null for a setting a newer build wrote, which this one keeps and applies as the default.
    // `reported` false: nobody connected says what is fullscreen, so the setting does nothing. `stopped`:
    // no screen draws or loads anything now for that reason, and a request waits.
    const OtherAppFullscreenStatus& fullscreen = snap.otherAppFullscreen;
    status["other_app_fullscreen"] = {
        {"action", fullscreen.action ? nlohmann::json(namesOf(*fullscreen.action).name) : nlohmann::json(nullptr)},
        {"reported", fullscreen.reported},
        {"stopped", fullscreen.stopped}};

    // `action` as above. `reported` false: the sound server is not connected or has not yet told what
    // plays, or is not asked, `action` being keep_running. `playing`: `action` is in force now.
    const OtherAppAudioStatus& audio = snap.otherAppAudio;
    status["other_app_audio"] = {
        {"action", audio.action ? nlohmann::json(namesOf(*audio.action).name) : nlohmann::json(nullptr)},
        {"reported", audio.reported},
        {"playing", audio.playing}};

    // `action` as above. `reported` false: nothing is known of the displays, not from a client that has left either,
    // so the setting does nothing. `asleep` and `awake`: the displays known to be so, whatever `action` is. `stopped`
    // as other_app_fullscreen's, for all of them being asleep.
    const DisplayAsleepStatus& sleep = snap.displayAsleep;
    const auto namesOfDisplays = [](const std::vector<std::string>& displays) {
        nlohmann::json names = nlohmann::json::array();
        for (const std::string& name : displays) names.push_back(sanitizeForLog(name, kMaxOutputNameBytes, LogFraming::Bare));
        return names;
    };
    status["display_asleep"] = {
        {"action", sleep.action ? nlohmann::json(namesOf(*sleep.action).name) : nlohmann::json(nullptr)},
        {"reported", sleep.reported},
        {"asleep", namesOfDisplays(sleep.asleep)},
        {"awake", namesOfDisplays(sleep.awake)},
        {"stopped", sleep.stopped}};

    // `action` as above. `reported` false: nothing UPower said stands, as it has not said or the system bus is
    // lost, or it is not asked, `action` being keep_running. `on_battery`: `action` is in force now, which it is
    // from the start until the first look has ended.
    const OnBatteryStatus& battery = snap.onBattery;
    status["on_battery"] = {
        {"action", battery.action ? nlohmann::json(namesOf(*battery.action).name) : nlohmann::json(nullptr)},
        {"reported", battery.reported},
        {"on_battery", battery.onBattery}};

    // `action` as above. A preset is neither stored nor reported: these and `frame_rate` say which one is in force.
    const SceneQualityStatus& quality = snap.sceneQuality;
    const auto action = [](const auto& choice) {
        return nlohmann::json{{"action", choice ? nlohmann::json(namesOf(*choice).name) : nlohmann::json(nullptr)}};
    };
    status["post_processing"] = action(quality.postProcessing);
    status["texture_resolution"] = action(quality.textureResolution);
    status["picture_compression"] = action(quality.pictureCompression);
    status["media_integration"] = action(quality.mediaIntegration);
    // A scene's settings that take a picture or video of the user's own are given to it. A daemon without this refuses or ignores them.
    status["picture_settings"] = true;

    // `enabled` is null for a setting a newer build wrote, which this one keeps and treats as on.
    // `heard` is what the three levels, the screen's focus report and whether its wallpaper runs come to now; it
    // does not say whether the wallpaper has sound to play.
    nlohmann::json monitorSound = nlohmann::json::object();
    for (const auto& [monitorId, monitor] : snap.monitorSound) {
        monitorSound[std::to_string(monitorId)] = {
            {"enabled", monitor.enabled ? nlohmann::json(*monitor.enabled) : nlohmann::json(nullptr)},
            {"heard", monitor.heard}};
    }
    status["sound"] = {{"enabled", snap.sound ? nlohmann::json(*snap.sound) : nlohmann::json(nullptr)},
                       {"monitors", std::move(monitorSound)}};

    // `rate` is null for a value a newer build wrote, which this one keeps and does not apply; a monitor's
    // is null too while it follows the global one, which `follows_global` tells apart. "screen" is
    // kScreenFrameRate: a word, so a client that knows only rates does not take it for one. `target` is the
    // most pictures a second that monitor's wallpaper is drawn at now.
    const auto orNull = [](const auto& value) { return value ? nlohmann::json(*value) : nlohmann::json(nullptr); };
    const auto setting = [&orNull](const std::optional<int>& rate) {
        return rate == kScreenFrameRate ? nlohmann::json(kScreenFrameRateName) : orNull(rate);
    };
    nlohmann::json monitorFrameRate = nlohmann::json::object();
    for (const auto& [monitorId, monitor] : snap.monitorFrameRate) {
        monitorFrameRate[std::to_string(monitorId)] = {{"rate", setting(monitor.rate)},
                                                       {"follows_global", monitor.followsGlobal},
                                                       {"refresh_rate", orNull(monitor.refreshRate)},
                                                       {"target", monitor.target}};
    }
    status["frame_rate"] = {{"rate", setting(snap.frameRate)},
                            {"monitors", std::move(monitorFrameRate)}};

    return status.dump();
}

}
