// SPDX-License-Identifier: GPL-3.0-or-later

#include "other_sound.h"

#include "sound_server.h"

#include <pipewire/pipewire.h>
#include <spa/utils/hook.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace wallpaperx {

namespace {

std::string_view valueOf(const spa_dict* props, const char* key) {
    const char* value = props != nullptr ? spa_dict_lookup(props, key) : nullptr;
    return value != nullptr ? value : "";
}

}  // namespace

// Everything but the two atomics belongs to the loop's thread, and to the owner once that has stopped.
struct OtherSound::State {
    struct Stream {
        State* owner = nullptr;
        pw_proxy* proxy = nullptr;
        spa_hook listener{};
        bool running = false;
        bool passesOn = false;
    };

    std::function<void(const std::string&)> log;
    std::function<void()> changed;
    std::atomic<bool> playing{false};
    std::atomic<bool> connected{false};

    SoundServerSocket socket;
    pw_thread_loop* thread = nullptr;
    pw_loop* loop = nullptr;
    spa_source* socketEvents = nullptr;
    spa_source* lost = nullptr;
    spa_source* retry = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    spa_hook coreListener{};
    pw_registry* registry = nullptr;
    spa_hook registryListener{};
    // By global id. A map: a listener points into its entry.
    std::map<uint32_t, Stream> streams;
    bool failureLogged = false;

    ~State();
    void start();
    void connect() noexcept;
    void disconnect() noexcept;
    void askAgainLater() noexcept;
    void add(uint32_t id);
    void remove(uint32_t id) noexcept;
    void settle() noexcept;
    void say(const std::string& line) noexcept;

    static void onLost(void* data, uint64_t);
    static void onRetry(void* data, uint64_t);
    static void onSocketEvents(void* data, int, uint32_t);
    static void onCoreError(void* data, uint32_t id, int, int, const char*);
    static void onGlobal(void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props);
    static void onGlobalRemove(void* data, uint32_t id);
    static void onNodeInfo(void* data, const pw_node_info* info);
};

void OtherSound::State::say(const std::string& line) noexcept {
    try {
        log("OtherSound: " + line);
    } catch (...) {
    }
}

void OtherSound::State::start() {
    initPipeWire();
    thread = pw_thread_loop_new("wallpaperx-other", nullptr);
    if (thread == nullptr) throw std::system_error(errno, std::generic_category(), "cannot make its loop");
    loop = pw_thread_loop_get_loop(thread);
    lost = pw_loop_add_event(loop, &onLost, this);
    retry = pw_loop_add_timer(loop, &onRetry, this);
    if (socket.fd() >= 0) socketEvents = pw_loop_add_io(loop, socket.fd(), SPA_IO_IN, false, &onSocketEvents, this);
    if (lost == nullptr || retry == nullptr || (socket.fd() >= 0 && socketEvents == nullptr)) {
        throw std::system_error(errno, std::generic_category(), "cannot make its events");
    }
    // The first connection is the thread's own work too, so the owner waits for none.
    pw_loop_signal_event(loop, lost);
    if (pw_thread_loop_start(thread) != 0) throw std::system_error(errno, std::generic_category(), "cannot start its thread");
}

OtherSound::State::~State() {
    if (thread != nullptr) pw_thread_loop_stop(thread);
    disconnect();
    if (context != nullptr) pw_context_destroy(context);
    for (spa_source* source : {socketEvents, lost, retry}) {
        if (source != nullptr) pw_loop_destroy_source(loop, source);
    }
    if (thread != nullptr) pw_thread_loop_destroy(thread);
}

void OtherSound::State::connect() noexcept {
    if (core != nullptr) return;
    if (context == nullptr) context = newSoundContext(loop);
    if (context != nullptr) core = pw_context_connect(context, nullptr, 0);
    if (core != nullptr) registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (registry == nullptr) {
        const std::string why = std::strerror(errno);
        if (core != nullptr) pw_core_disconnect(std::exchange(core, nullptr));
        if (!std::exchange(failureLogged, true)) {
            say("no sound server to ask whether other applications play sound (" + why +
                "); none is taken to until one can be reached");
        }
        askAgainLater();
        return;
    }

    static const pw_core_events coreEvents = [] {
        pw_core_events e{};
        e.version = PW_VERSION_CORE_EVENTS;
        e.error = &onCoreError;
        return e;
    }();
    static const pw_registry_events registryEvents = [] {
        pw_registry_events e{};
        e.version = PW_VERSION_REGISTRY_EVENTS;
        e.global = &onGlobal;
        e.global_remove = &onGlobalRemove;
        return e;
    }();
    coreListener = spa_hook{};
    registryListener = spa_hook{};
    pw_core_add_listener(core, &coreListener, &coreEvents, this);
    pw_registry_add_listener(registry, &registryListener, &registryEvents, this);
    connected.store(true, std::memory_order_release);
    if (std::exchange(failureLogged, false)) say("the sound server can be reached again");
}

void OtherSound::State::disconnect() noexcept {
    while (!streams.empty()) remove(streams.begin()->first);
    connected.store(false, std::memory_order_release);
    if (core == nullptr) return;
    spa_hook_remove(&registryListener);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(std::exchange(registry, nullptr)));
    spa_hook_remove(&coreListener);
    pw_core_disconnect(std::exchange(core, nullptr));
}

void OtherSound::State::askAgainLater() noexcept {
    if (socket.awaited()) return;
    timespec once{kSoundRetryAfter.count(), 0};
    pw_loop_update_timer(loop, retry, &once, nullptr, false);
}

void OtherSound::State::add(uint32_t id) {
    const auto [at, added] = streams.try_emplace(id);
    if (!added) return;
    Stream& stream = at->second;
    stream.owner = this;
    stream.proxy = static_cast<pw_proxy*>(pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
    if (stream.proxy == nullptr) {
        streams.erase(at);
        return;
    }
    static const pw_node_events events = [] {
        pw_node_events e{};
        e.version = PW_VERSION_NODE_EVENTS;
        e.info = &onNodeInfo;
        return e;
    }();
    pw_node_add_listener(reinterpret_cast<pw_node*>(stream.proxy), &stream.listener, &events, &stream);
}

void OtherSound::State::remove(uint32_t id) noexcept {
    const auto at = streams.find(id);
    if (at == streams.end()) return;
    spa_hook_remove(&at->second.listener);
    pw_proxy_destroy(at->second.proxy);
    streams.erase(at);
}

void OtherSound::State::settle() noexcept {
    const bool now = std::any_of(streams.begin(), streams.end(),
                                 [](const auto& entry) { return entry.second.running && !entry.second.passesOn; });
    if (playing.exchange(now, std::memory_order_acq_rel) == now) return;
    try {
        changed();
    } catch (...) {
    }
}

void OtherSound::State::onLost(void* data, uint64_t) {
    auto& state = *static_cast<State*>(data);
    if (state.core == nullptr) return state.connect();
    state.disconnect();
    state.settle();
    state.failureLogged = true;
    state.say("the sound server went away; no other application is taken to play sound until it can be reached again");
    state.askAgainLater();
}

void OtherSound::State::onRetry(void* data, uint64_t) { static_cast<State*>(data)->connect(); }

void OtherSound::State::onSocketEvents(void* data, int, uint32_t) {
    auto& state = *static_cast<State*>(data);
    const bool may = state.socket.takeEvents();
    if (state.socket.fd() < 0) pw_loop_destroy_source(state.loop, std::exchange(state.socketEvents, nullptr));
    if (may) state.connect();
}

// An error on the core itself is the connection. Handled on the loop's next turn, since the core cannot be
// taken down inside its own event.
void OtherSound::State::onCoreError(void* data, uint32_t id, int, int, const char*) {
    auto& state = *static_cast<State*>(data);
    if (id == PW_ID_CORE) pw_loop_signal_event(state.loop, state.lost);
}

void OtherSound::State::onGlobal(void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
    if (std::string_view(type) != PW_TYPE_INTERFACE_Node) return;
    if (valueOf(props, PW_KEY_MEDIA_CLASS) != "Stream/Output/Audio" || valueOf(props, PW_KEY_NODE_NAME) == kSoundNodeName) return;
    try {
        static_cast<State*>(data)->add(id);
    } catch (...) {
        // Out of memory: this stream goes uncounted.
    }
}

void OtherSound::State::onGlobalRemove(void* data, uint32_t id) {
    auto& state = *static_cast<State*>(data);
    state.remove(id);
    state.settle();
}

void OtherSound::State::onNodeInfo(void* data, const pw_node_info* info) {
    auto& stream = *static_cast<Stream*>(data);
    if ((info->change_mask & PW_NODE_CHANGE_MASK_PROPS) != 0) {
        // Shared with the stream that takes in what this one passes on. A stream of an application's own has none.
        stream.passesOn = !valueOf(info->props, PW_KEY_NODE_LINK_GROUP).empty();
    }
    if ((info->change_mask & PW_NODE_CHANGE_MASK_STATE) != 0) stream.running = info->state == PW_NODE_STATE_RUNNING;
    stream.owner->settle();
}

OtherSound::OtherSound(std::function<void(const std::string&)> log, std::function<void()> changed)
    : m_state(std::make_unique<State>()) {
    m_state->log = std::move(log);
    m_state->changed = std::move(changed);
    m_state->start();
}

OtherSound::~OtherSound() = default;

bool OtherSound::playing() const noexcept { return m_state->playing.load(std::memory_order_acquire); }

bool OtherSound::connected() const noexcept { return m_state->connected.load(std::memory_order_acquire); }

}  // namespace wallpaperx
