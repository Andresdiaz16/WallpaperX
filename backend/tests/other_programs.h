// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Other applications' streams on the private sound server (private_sound_server.h), a look at that server, and a
// recording of what its output plays, for other_app_audio_test and scene_sound_test.

#include "tests/other_app_rig.h"
#include "tests/private_sound_server.h"
#include "tests/test_report.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace wallpaperx::testing::other_app {

// The other applications, and a look at the server they play on. One context for the whole phase, made before
// the daemon's: two made at once race in libpipewire's user name lookup.
class OtherPrograms {
public:
    enum class Kind { Plays, Records, PassesOn, Noise };
    // Of a stream, as the server keeps it for the desktop's volume list; what is left out is left as it is.
    struct Volume {
        std::optional<bool> mute = std::nullopt;
        std::optional<float> whole = std::nullopt;
        std::vector<float> channels = {};
    };

    OtherPrograms() {
        pw_init(nullptr, nullptr);
        m_loop = pw_thread_loop_new("other-programs", nullptr);
        pw_properties* props = pw_properties_new("module.rt", "false", "support.dbus", "false", nullptr);
        if (m_loop != nullptr && props != nullptr) m_context = pw_context_new(pw_thread_loop_get_loop(m_loop), props, 0);
        if (m_context == nullptr || pw_thread_loop_start(m_loop) != 0) harnessFailure("no PipeWire context for the other programs");
    }
    ~OtherPrograms() {
        disconnect();
        if (m_loop != nullptr) pw_thread_loop_stop(m_loop);
        if (m_context != nullptr) pw_context_destroy(m_context);
        if (m_loop != nullptr) pw_thread_loop_destroy(m_loop);
    }
    OtherPrograms(const OtherPrograms&) = delete;
    OtherPrograms& operator=(const OtherPrograms&) = delete;

    // To the server running now.
    bool connect() {
        const Locked locked(m_loop);
        m_core = m_context != nullptr ? pw_context_connect(m_context, nullptr, 0) : nullptr;
        m_registry = m_core != nullptr ? pw_core_get_registry(m_core, PW_VERSION_REGISTRY, 0) : nullptr;
        if (m_registry == nullptr) {
            harnessFailure("the other programs could not connect to the private sound server");
            return false;
        }
        static const pw_registry_events events = [] {
            pw_registry_events e{};
            e.version = PW_VERSION_REGISTRY_EVENTS;
            e.global = &OtherPrograms::onGlobal;
            e.global_remove = &OtherPrograms::onGlobalRemove;
            return e;
        }();
        m_registryListener = spa_hook{};
        pw_registry_add_listener(m_registry, &m_registryListener, &events, this);
        return true;
    }
    void disconnect() {
        if (m_loop == nullptr) return;
        const Locked locked(m_loop);
        for (auto& stream : m_streams) pw_stream_destroy(stream->stream);
        m_streams.clear();
        for (auto& [id, node] : m_nodes) {
            spa_hook_remove(&node.listener);
            pw_proxy_destroy(node.proxy);
        }
        m_nodes.clear();
        m_clients.clear();
        if (m_registry != nullptr) {
            spa_hook_remove(&m_registryListener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(std::exchange(m_registry, nullptr)));
        }
        if (m_core != nullptr) pw_core_disconnect(std::exchange(m_core, nullptr));
        if (m_volumeList != nullptr) pw_core_disconnect(std::exchange(m_volumeList, nullptr));
    }

    // A program's stream, once the server runs it; false, as a harness fault, when it does not. With `already`, its
    // volume is that before it begins to play.
    bool start(const std::string& name, Kind kind = Kind::Plays, const std::optional<Volume>& already = std::nullopt) {
        const int before = running(name);
        bool made = false;
        {
            const Locked locked(m_loop);
            auto stream = std::make_unique<Stream>();
            pw_properties* props =
                pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_NODE_NAME, name.c_str(), PW_KEY_MEDIA_CATEGORY,
                                  kind == Kind::Records ? "Capture" : "Playback", nullptr);
            if (kind == Kind::PassesOn) pw_properties_set(props, PW_KEY_NODE_LINK_GROUP, "loopback-1");
            stream->stream = pw_stream_new(m_core, name.c_str(), props);
            stream->name = name;
            stream->owner = this;
            stream->plays = kind != Kind::Records;
            stream->noise = kind == Kind::Noise;
            static const pw_stream_events events = [] {
                pw_stream_events e{};
                e.version = PW_VERSION_STREAM_EVENTS;
                e.process = &OtherPrograms::onProcess;
                return e;
            }();
            if (stream->stream != nullptr) {
                pw_stream_add_listener(stream->stream, &stream->listener, &events, stream.get());
                uint8_t buffer[1024];
                spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
                spa_audio_info_raw info{};
                info.format = SPA_AUDIO_FORMAT_F32;
                info.rate = 48000;
                info.channels = 2;
                info.position[0] = SPA_AUDIO_CHANNEL_FL;
                info.position[1] = SPA_AUDIO_CHANNEL_FR;
                const spa_pod* params[1] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
                made = pw_stream_connect(stream->stream, kind == Kind::Records ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT,
                                         PW_ID_ANY,
                                         static_cast<pw_stream_flags>(PW_STREAM_FLAG_MAP_BUFFERS | (already ? PW_STREAM_FLAG_INACTIVE : 0)),
                                         params, 1) == 0;
                m_streams.push_back(std::move(stream));
            }
        }
        if (made && already) {
            if (!volume(name, *already)) return false;
            if (running(name) != before) {
                harnessFailure("the stream named " + name + " played before its volume was set");
                return false;
            }
            activate(name, true);
        }
        if (made && waitFor(5s, [&] { return running(name) > before; })) return true;
        harnessFailure("the server did not run the stream named " + name);
        return false;
    }
    // What the output played while a Records stream ran, left and right in turn, and how long that is so far in frames.
    std::vector<float> recorded(std::size_t fromFrame = 0) const {
        std::lock_guard<std::mutex> lock(m_recordedMutex);
        return {m_recorded.begin() + static_cast<std::ptrdiff_t>(std::min(fromFrame * 2, m_recorded.size())), m_recorded.end()};
    }
    std::size_t recordedFrames() const {
        std::lock_guard<std::mutex> lock(m_recordedMutex);
        return m_recorded.size() / 2;
    }
    void pause(const std::string& name) { activate(name, false); }
    // Sets it at the server from outside the program, as a volume list does, and waits until the server says so;
    // false, as a harness fault, when it does not.
    bool volume(const std::string& name, const Volume& to) {
        const auto node = [&]() -> Node* {
            for (auto& [id, one] : m_nodes) {
                if (one.name == name) return &one;
            }
            return nullptr;
        };
        const auto set = [&] {
            const Locked locked(m_loop);
            Node* const at = node();
            if (at == nullptr) return false;
            uint32_t wanted[] = {SPA_PARAM_Props};
            pw_node_subscribe_params(reinterpret_cast<pw_node*>(at->proxy), wanted, 1);
            // Over a connection of its own: set over the stream's, the server tells nobody. Made only here, since the
            // phase connection counts the server's clients.
            if (m_volumeList == nullptr) m_volumeList = pw_context_connect(m_context, nullptr, 0);
            pw_registry* const registry = m_volumeList != nullptr ? pw_core_get_registry(m_volumeList, PW_VERSION_REGISTRY, 0) : nullptr;
            if (registry == nullptr) return false;
            auto* const proxy = static_cast<pw_node*>(pw_registry_bind(registry, pw_proxy_get_bound_id(at->proxy), PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
            if (proxy == nullptr) return false;
            uint8_t buffer[1024];
            spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
            spa_pod_frame frame{};
            spa_pod_builder_push_object(&b, &frame, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
            if (to.mute) spa_pod_builder_add(&b, SPA_PROP_mute, SPA_POD_Bool(*to.mute), 0);
            if (to.whole) spa_pod_builder_add(&b, SPA_PROP_volume, SPA_POD_Float(*to.whole), 0);
            if (!to.channels.empty()) {
                spa_pod_builder_prop(&b, SPA_PROP_channelVolumes, 0);
                spa_pod_builder_array(&b, sizeof(float), SPA_TYPE_Float, static_cast<uint32_t>(to.channels.size()), to.channels.data());
            }
            const bool sent = pw_node_set_param(proxy, SPA_PARAM_Props, 0, static_cast<const spa_pod*>(spa_pod_builder_pop(&b, &frame))) >= 0;
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(proxy));
            return sent;
        };
        const auto told = [&] {
            const Locked locked(m_loop);
            const Node* const at = node();
            return at != nullptr && (!to.mute || at->volume.mute == to.mute) && (!to.whole || at->volume.whole == to.whole) &&
                   (to.channels.empty() || at->volume.channels == to.channels);
        };
        if (waitFor(5s, [&] { return present(name) == 1; }) && set() && waitFor(5s, told)) return true;
        harnessFailure("the server did not take the volume set for the stream named " + name);
        return false;
    }
    void end(const std::string& name) {
        const Locked locked(m_loop);
        std::erase_if(m_streams, [&](const std::unique_ptr<Stream>& stream) {
            if (stream->name != name) return false;
            pw_stream_destroy(stream->stream);
            return true;
        });
    }

    // What the server says: how many streams of that name it runs and has at all, its clients, its nodes, and the
    // state of its output.
    int running(const std::string& name) const { return count(name, true); }
    int present(const std::string& name) const { return count(name, false); }
    int clients() const {
        const Locked locked(m_loop);
        return static_cast<int>(m_clients.size());
    }
    int nodes() const {
        const Locked locked(m_loop);
        return static_cast<int>(m_nodes.size());
    }
    std::optional<pw_node_state> output() const {
        const Locked locked(m_loop);
        for (const auto& [id, node] : m_nodes) {
            if (node.name == "test-sink") return node.state;
        }
        return std::nullopt;
    }

private:
    struct Locked {
        explicit Locked(pw_thread_loop* l) : loop(l) { pw_thread_loop_lock(loop); }
        ~Locked() { pw_thread_loop_unlock(loop); }
        pw_thread_loop* loop;
    };
    struct Stream {
        pw_stream* stream = nullptr;
        spa_hook listener{};
        std::string name;
        OtherPrograms* owner = nullptr;
        bool plays = true;
        // Of every pitch alike, half as loud as can be; silence without it.
        bool noise = false;
        uint32_t last = 1;
    };
    struct Node {
        std::string name;
        pw_proxy* proxy = nullptr;
        spa_hook listener{};
        std::optional<pw_node_state> state;
        Volume volume;  // told once volume() has asked for it
    };

    void activate(const std::string& name, bool yes) {
        const Locked locked(m_loop);
        for (auto& stream : m_streams) {
            if (stream->name == name) pw_stream_set_active(stream->stream, yes);
        }
    }

    int count(const std::string& name, bool running) const {
        const Locked locked(m_loop);
        int n = 0;
        for (const auto& [id, node] : m_nodes) n += node.name == name && (!running || node.state == PW_NODE_STATE_RUNNING) ? 1 : 0;
        return n;
    }

    static void onProcess(void* data) {
        auto& stream = *static_cast<Stream*>(data);
        pw_buffer* buffer = pw_stream_dequeue_buffer(stream.stream);
        if (buffer == nullptr) return;
        spa_data& d = buffer->buffer->datas[0];
        if (stream.plays && d.data != nullptr) {
            constexpr uint32_t kStride = 2 * sizeof(float);
            const uint32_t frames = std::min<uint32_t>(d.maxsize / kStride, buffer->requested != 0 ? buffer->requested : 1024);
            std::memset(d.data, 0, std::size_t(frames) * kStride);
            for (uint32_t i = 0; stream.noise && i < frames; ++i) {
                stream.last = stream.last * 1664525u + 1013904223u;
                const float level = float(int32_t(stream.last)) / 2147483648.0f / 2;
                float* to = static_cast<float*>(d.data) + std::size_t(i) * 2;
                to[0] = to[1] = level;
            }
            d.chunk->offset = 0;
            d.chunk->stride = kStride;
            d.chunk->size = frames * kStride;
        } else if (!stream.plays && d.data != nullptr && d.chunk->size != 0) {
            const float* from = reinterpret_cast<const float*>(static_cast<const char*>(d.data) + d.chunk->offset);
            std::lock_guard<std::mutex> lock(stream.owner->m_recordedMutex);
            stream.owner->m_recorded.insert(stream.owner->m_recorded.end(), from, from + d.chunk->size / sizeof(float));
        }
        pw_stream_queue_buffer(stream.stream, buffer);
    }
    static void onGlobal(void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
        auto& self = *static_cast<OtherPrograms*>(data);
        if (std::strcmp(type, PW_TYPE_INTERFACE_Client) == 0) self.m_clients.insert(id);
        if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) return;
        Node& node = self.m_nodes[id];
        const char* name = props != nullptr ? spa_dict_lookup(props, PW_KEY_NODE_NAME) : nullptr;
        node.name = name != nullptr ? name : "";
        node.proxy = static_cast<pw_proxy*>(pw_registry_bind(self.m_registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
        static const pw_node_events events = [] {
            pw_node_events e{};
            e.version = PW_VERSION_NODE_EVENTS;
            e.info = [](void* at, const pw_node_info* info) { static_cast<Node*>(at)->state = info->state; };
            e.param = &OtherPrograms::onNodeParam;
            return e;
        }();
        pw_node_add_listener(reinterpret_cast<pw_node*>(node.proxy), &node.listener, &events, &node);
    }
    static void onNodeParam(void* data, int, uint32_t id, uint32_t, uint32_t, const spa_pod* param) {
        if (id != SPA_PARAM_Props || param == nullptr) return;
        Volume& volume = static_cast<Node*>(data)->volume;
        bool mute = false;
        float whole = 0;
        const spa_pod_prop* prop = spa_pod_find_prop(param, nullptr, SPA_PROP_mute);
        if (prop != nullptr && spa_pod_get_bool(&prop->value, &mute) == 0) volume.mute = mute;
        prop = spa_pod_find_prop(param, nullptr, SPA_PROP_volume);
        if (prop != nullptr && spa_pod_get_float(&prop->value, &whole) == 0) volume.whole = whole;
        prop = spa_pod_find_prop(param, nullptr, SPA_PROP_channelVolumes);
        if (prop != nullptr) {
            float each[SPA_AUDIO_MAX_CHANNELS];
            const uint32_t count = spa_pod_copy_array(&prop->value, SPA_TYPE_Float, each, SPA_AUDIO_MAX_CHANNELS);
            volume.channels.assign(each, each + count);
        }
    }
    static void onGlobalRemove(void* data, uint32_t id) {
        auto& self = *static_cast<OtherPrograms*>(data);
        self.m_clients.erase(id);
        const auto it = self.m_nodes.find(id);
        if (it == self.m_nodes.end()) return;
        spa_hook_remove(&it->second.listener);
        pw_proxy_destroy(it->second.proxy);
        self.m_nodes.erase(it);
    }

    pw_thread_loop* m_loop = nullptr;
    pw_context* m_context = nullptr;
    pw_core* m_core = nullptr;
    pw_core* m_volumeList = nullptr;
    pw_registry* m_registry = nullptr;
    spa_hook m_registryListener{};
    // A map: a listener points into its entry.
    std::map<uint32_t, Node> m_nodes;
    std::set<uint32_t> m_clients;
    std::vector<std::unique_ptr<Stream>> m_streams;
    mutable std::mutex m_recordedMutex;
    std::vector<float> m_recorded;
};

}  // namespace wallpaperx::testing::other_app
