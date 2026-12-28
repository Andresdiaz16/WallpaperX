// SPDX-License-Identifier: GPL-3.0-or-later

#include "other_sound.h"

#include "sound_connection.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/raw.h>
#include <spa/param/props.h>
#include <spa/pod/iter.h>
#include <spa/utils/hook.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

namespace wallpaperx {

// Everything but the two atomics belongs to the connection's thread, and to the owner once that has stopped.
struct OtherSound::State final : SoundServerConnection::User {
    struct Stream {
        State* owner = nullptr;
        pw_proxy* proxy = nullptr;
        spa_hook listener{};
        bool running = false;
        std::optional<bool> passesOn;
        // Until its volume is told, right after the rest, it is taken to be heard.
        bool silenced = false;

        bool counts() const { return running && !passesOn.value_or(false) && !silenced; }
    };

    std::function<void()> changed;
    std::atomic<bool> playing{false};
    std::atomic<bool> connectedNow{false};

    pw_core* core = nullptr;
    spa_hook coreListener{};
    pw_registry* registry = nullptr;
    spa_hook registryListener{};
    // The first picture is complete once a sync is answered with nothing asked since it was sent: what a stream
    // is, is asked when it is listed, and its volume when it has said that.
    int sync = 0;
    bool asked = false;
    // By global id. A map: a listener points into its entry.
    std::map<uint32_t, Stream> streams;
    // Last, so that its thread has ended before anything above goes.
    SoundServerConnection server;

    State(std::function<void(const std::string&)> log, std::function<void()> changed);
    ~State() { server.stop(); }
    bool connected(pw_core* core) noexcept override;
    void disconnecting() noexcept override;
    void wentAway() noexcept override { settle(); }
    void add(uint32_t id);
    void remove(uint32_t id) noexcept;
    bool sounds() const noexcept;
    void settle() noexcept;
    void tell() noexcept;

    static void onDone(void* data, uint32_t id, int seq);
    static void onGlobal(void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props);
    static void onGlobalRemove(void* data, uint32_t id);
    static void onNodeInfo(void* data, const pw_node_info* info);
    static void onNodeParam(void* data, int, uint32_t id, uint32_t, uint32_t, const spa_pod* param);
};

OtherSound::State::State(std::function<void(const std::string&)> log, std::function<void()> changed)
    : changed(std::move(changed)),
      server({.thread = "wallpaperx-other",
              .wantedTo = "ask whether other applications play sound",
              .without = "none is taken to",
              .since = "no other application is taken to play sound"},
             *this, [log = std::move(log)](const std::string& line) { log("OtherSound: " + line); }) {}

bool OtherSound::State::connected(pw_core* made) noexcept {
    core = made;
    registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (registry == nullptr) return false;
    static const pw_registry_events events = [] {
        pw_registry_events e{};
        e.version = PW_VERSION_REGISTRY_EVENTS;
        e.global = &onGlobal;
        e.global_remove = &onGlobalRemove;
        return e;
    }();
    registryListener = spa_hook{};
    pw_registry_add_listener(registry, &registryListener, &events, this);
    static const pw_core_events coreEvents = [] {
        pw_core_events e{};
        e.version = PW_VERSION_CORE_EVENTS;
        e.done = &onDone;
        return e;
    }();
    coreListener = spa_hook{};
    pw_core_add_listener(core, &coreListener, &coreEvents, this);
    asked = false;
    sync = pw_core_sync(core, PW_ID_CORE, 0);
    return true;
}

void OtherSound::State::disconnecting() noexcept {
    while (!streams.empty()) remove(streams.begin()->first);
    connectedNow.store(false, std::memory_order_release);
    if (registry == nullptr) return;
    spa_hook_remove(&coreListener);
    spa_hook_remove(&registryListener);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(std::exchange(registry, nullptr)));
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
    asked = true;
    static const pw_node_events events = [] {
        pw_node_events e{};
        e.version = PW_VERSION_NODE_EVENTS;
        e.info = &onNodeInfo;
        e.param = &onNodeParam;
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

bool OtherSound::State::sounds() const noexcept {
    return std::any_of(streams.begin(), streams.end(), [](const auto& entry) { return entry.second.counts(); });
}

void OtherSound::State::settle() noexcept {
    const bool now = connectedNow.load(std::memory_order_relaxed) && sounds();
    if (playing.exchange(now, std::memory_order_acq_rel) != now) tell();
}

void OtherSound::State::tell() noexcept {
    try {
        changed();
    } catch (...) {
    }
}

void OtherSound::State::onDone(void* data, uint32_t id, int seq) {
    auto& state = *static_cast<State*>(data);
    if (id != PW_ID_CORE || seq != state.sync || state.connectedNow.load(std::memory_order_relaxed)) return;
    if (std::exchange(state.asked, false)) {
        state.sync = pw_core_sync(state.core, PW_ID_CORE, 0);
        return;
    }
    state.playing.store(state.sounds(), std::memory_order_release);
    state.connectedNow.store(true, std::memory_order_release);
    state.tell();
}

void OtherSound::State::onGlobal(void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
    if (std::string_view(type) != PW_TYPE_INTERFACE_Node) return;
    if (soundProperty(props, PW_KEY_MEDIA_CLASS) != "Stream/Output/Audio" || soundProperty(props, PW_KEY_NODE_NAME) == kSoundNodeName) return;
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
        const bool passesOn = !soundProperty(info->props, PW_KEY_NODE_LINK_GROUP).empty();
        if (std::exchange(stream.passesOn, passesOn) != passesOn && !passesOn) {
            uint32_t wanted[] = {SPA_PARAM_Props};
            pw_node_subscribe_params(reinterpret_cast<pw_node*>(stream.proxy), wanted, 1);
            stream.owner->asked = true;
        }
    }
    if ((info->change_mask & PW_NODE_CHANGE_MASK_STATE) != 0) stream.running = info->state == PW_NODE_STATE_RUNNING;
    stream.owner->settle();
}

void OtherSound::State::onNodeParam(void* data, int, uint32_t id, uint32_t, uint32_t, const spa_pod* param) {
    if (id != SPA_PARAM_Props || param == nullptr) return;
    // softMute and softVolumes are left out: what they say can be out of date, zero while the stream is heard.
    const spa_pod_prop* const mute = spa_pod_find_prop(param, nullptr, SPA_PROP_mute);
    const spa_pod_prop* const volume = spa_pod_find_prop(param, nullptr, SPA_PROP_volume);
    const spa_pod_prop* const channels = spa_pod_find_prop(param, nullptr, SPA_PROP_channelVolumes);
    if (mute == nullptr && volume == nullptr && channels == nullptr) return;
    bool muted = false;
    float whole = 1;
    float each[SPA_AUDIO_MAX_CHANNELS];
    uint32_t count = 0;
    if (mute != nullptr) spa_pod_get_bool(&mute->value, &muted);
    if (volume != nullptr) spa_pod_get_float(&volume->value, &whole);
    if (channels != nullptr) count = spa_pod_copy_array(&channels->value, SPA_TYPE_Float, each, SPA_AUDIO_MAX_CHANNELS);
    // Without any channel's volume, as before one is first set, all are full.
    const bool allOff = count != 0 && std::all_of(each, each + count, [](float one) { return one <= 0; });
    auto& stream = *static_cast<Stream*>(data);
    stream.silenced = muted || whole <= 0 || allOff;
    stream.owner->settle();
}

OtherSound::OtherSound(std::function<void(const std::string&)> log, std::function<void()> changed)
    : m_state(std::make_unique<State>(std::move(log), std::move(changed))) {
    m_state->server.start();
}

OtherSound::~OtherSound() = default;

bool OtherSound::playing() const noexcept { return m_state->playing.load(std::memory_order_acquire); }

bool OtherSound::connected() const noexcept { return m_state->connectedNow.load(std::memory_order_acquire); }

}  // namespace wallpaperx
