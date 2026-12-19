// SPDX-License-Identifier: GPL-3.0-or-later

#include "heard_sound.h"

#include "sound_connection.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/latency-utils.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace wallpaperx {

namespace {

// A power of two: more than a second at the rates outputs run at.
constexpr std::uint64_t kHeld = 1u << 16;

// Past its last sample by more than this the output is taken to play no more, rather than the next to be late.
constexpr std::chrono::milliseconds kLate{60};

// "Internal" is the session manager's own word for a stream that is no program's: it links one as any other, while the PulseAudio side of the server, which desktops
// list recording programs from, knows only "Stream/Input/Audio".
constexpr const char* kMediaClass = "Stream/Input/Audio/Internal";

uint32_t idOf(const spa_dict* props, const char* key) {
    const std::string_view value = soundProperty(props, key);
    return value.empty() ? SPA_ID_INVALID : static_cast<uint32_t>(std::strtoul(value.data(), nullptr, 10));
}

}  // namespace

struct HeardSound::State final : SoundServerConnection::User {
    std::function<void(const std::string&)> log;
    std::function<void()> sounds;
    // The library in use writes pw_buffer::time; an older one leaves whatever was there.
    const bool stamped = pw_check_library_version(1, 0, 5);

    // What the connection's thread and take() share, under the mutex: neither holds it for more than a copy.
    struct Samples {
        std::mutex mutex;
        std::vector<float> left = std::vector<float>(kHeld);
        std::vector<float> right = std::vector<float>(kHeld);
        // How many there have been, the last held at (end - 1) % kHeld; and how many had been as the last sounding one came.
        std::uint64_t end = 0;
        std::uint64_t sounding = 0;
        std::uint32_t rate = 0;
        // When the last of them is heard, and when the next cycle was to start.
        Clock::time_point heardAt;
        Clock::time_point nextCycle;
        // How long after the start of a cycle its first sample is heard, as the output says.
        spa_latency_info delay{};
        // It is linked to an output, and to nothing that records.
        bool ofOutput = false;
        // `sounds` is to be called.
        bool tell = true;
    } samples;

    // The rest is the connection's thread's, and the owner's once that has stopped.
    pw_stream* stream = nullptr;
    spa_hook streamListener{};
    pw_registry* registry = nullptr;
    spa_hook registryListener{};
    struct Link {
        uint32_t from;
        uint32_t to;
    };
    struct Port {
        uint32_t node;
        bool takesIn;
    };
    // By global id.
    std::map<uint32_t, Link> links;
    std::map<uint32_t, Port> ports;
    std::set<uint32_t> outputs;
    // The output it is linked to, and the port asked for how late it is heard.
    std::optional<uint32_t> output;
    std::optional<uint32_t> portId;
    pw_proxy* port = nullptr;
    spa_hook portListener{};
    // The stream failed, and that was logged; until it streams again.
    bool failed = false;

    // Last, so that its thread has ended before anything above goes.
    SoundServerConnection server;

    State(std::function<void(const std::string&)> log, std::function<void()> sounds);
    ~State() { server.stop(); }

    bool connected(pw_core* core) noexcept override;
    void disconnecting() noexcept override;
    void followOutput() noexcept;
    void letGoOfPort() noexcept;
    void say(const std::string& line) noexcept;
    void hear(const float* left, const float* right, std::uint32_t count, std::uint64_t queuedAt) noexcept;

    static void onProcess(void* data);
    static void onStreamState(void* data, pw_stream_state old, pw_stream_state state, const char* error);
    static void onFormat(void* data, uint32_t id, const spa_pod* param);
    static void onGlobal(void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props);
    static void onGlobalRemove(void* data, uint32_t id);
    static void onPortParam(void* data, int, uint32_t id, uint32_t, uint32_t, const spa_pod* param);
};

HeardSound::State::State(std::function<void(const std::string&)> log, std::function<void()> sounds)
    : log(std::move(log)),
      sounds(std::move(sounds)),
      server({.thread = "wallpaperx-hears",
              .wantedTo = "hear what plays from",
              .without = "scenes stand still that move with the sound,",
              .since = "scenes that move with the sound stand still"},
             *this, [this](const std::string& line) { say(line); }) {}

void HeardSound::State::say(const std::string& line) noexcept {
    try {
        log("HeardSound: " + line);
    } catch (...) {
    }
}

bool HeardSound::State::connected(pw_core* core) noexcept {
    registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (registry == nullptr) return false;
    static const pw_registry_events registryEvents = [] {
        pw_registry_events e{};
        e.version = PW_VERSION_REGISTRY_EVENTS;
        e.global = &onGlobal;
        e.global_remove = &onGlobalRemove;
        return e;
    }();
    registryListener = spa_hook{};
    pw_registry_add_listener(registry, &registryListener, &registryEvents, this);

    pw_properties* properties = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Monitor", PW_KEY_MEDIA_CLASS, kMediaClass, PW_KEY_NODE_NAME,
        "wallpaperx-hears", PW_KEY_NODE_DESCRIPTION, "WallpaperX scenes that move with the sound", PW_KEY_STREAM_CAPTURE_SINK, "true",
        PW_KEY_STREAM_MONITOR, "true", PW_KEY_NODE_PASSIVE, "true",
        // Waits for an output where there is none, rather than fail.
        "node.linger", "true", "state.restore-props", "false", "state.restore-target", "false", nullptr);
    // Takes the properties, even when it fails.
    stream = properties != nullptr ? pw_stream_new(core, "wallpaperx-hears", properties) : nullptr;
    if (stream == nullptr) return false;
    static const pw_stream_events streamEvents = [] {
        pw_stream_events e{};
        e.version = PW_VERSION_STREAM_EVENTS;
        e.state_changed = &onStreamState;
        e.param_changed = &onFormat;
        e.process = &onProcess;
        return e;
    }();
    streamListener = spa_hook{};
    pw_stream_add_listener(stream, &streamListener, &streamEvents, this);
    uint8_t buffer[1024];
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, buffer, sizeof buffer);
    // No rate: whatever the server runs at. Not on the server's realtime thread: hear() shares a lock with take(), and calls `sounds`.
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32P;
    info.channels = 2;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod* params[1] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
    const int made = pw_stream_connect(
        stream, PW_DIRECTION_INPUT, PW_ID_ANY,
        static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params, 1);
    if (made < 0) errno = -made;
    return made >= 0;
}

void HeardSound::State::disconnecting() noexcept {
    if (stream != nullptr) {
        // The hook first: destroy frees the list it is on.
        spa_hook_remove(&streamListener);
        pw_stream_destroy(stream);
        stream = nullptr;
    }
    letGoOfPort();
    if (registry != nullptr) {
        spa_hook_remove(&registryListener);
        pw_proxy_destroy(reinterpret_cast<pw_proxy*>(std::exchange(registry, nullptr)));
    }
    links.clear();
    ports.clear();
    outputs.clear();
    followOutput();
}

void HeardSound::State::letGoOfPort() noexcept {
    portId.reset();
    if (port == nullptr) return;
    spa_hook_remove(&portListener);
    pw_proxy_destroy(std::exchange(port, nullptr));
}

// The output it is linked to, if it is one, and how late that is heard, which only the port it takes its sound in by says.
void HeardSound::State::followOutput() noexcept {
    const uint32_t self = stream != nullptr ? pw_stream_get_node_id(stream) : SPA_ID_INVALID;
    std::optional<uint32_t> now;
    for (const auto& [id, link] : links) {
        if (self != SPA_ID_INVALID && link.to == self && outputs.contains(link.from)) now = link.from;
    }
    if (now != output) {
        output = now;
        letGoOfPort();
        std::lock_guard lock(samples.mutex);
        samples.ofOutput = now.has_value();
        samples.delay = spa_latency_info{};
    }
    if (!output || port != nullptr) return;
    const auto own = std::find_if(ports.begin(), ports.end(), [this](const auto& entry) { return entry.second.node == *output && entry.second.takesIn; });
    if (own == ports.end()) return;
    port = static_cast<pw_proxy*>(pw_registry_bind(registry, own->first, PW_TYPE_INTERFACE_Port, PW_VERSION_PORT, 0));
    if (port == nullptr) return;
    portId = own->first;
    static const pw_port_events events = [] {
        pw_port_events e{};
        e.version = PW_VERSION_PORT_EVENTS;
        e.param = &onPortParam;
        return e;
    }();
    portListener = spa_hook{};
    pw_port_add_listener(reinterpret_cast<pw_port*>(port), &portListener, &events, this);
    uint32_t wanted[] = {SPA_PARAM_Latency};
    pw_port_subscribe_params(reinterpret_cast<pw_port*>(port), wanted, 1);
}

void HeardSound::State::onPortParam(void* data, int, uint32_t id, uint32_t, uint32_t, const spa_pod* param) {
    spa_latency_info latency{};
    if (id != SPA_PARAM_Latency || param == nullptr || spa_latency_parse(param, &latency) < 0) return;
    if (latency.direction != SPA_DIRECTION_INPUT) return;
    auto& state = *static_cast<State*>(data);
    std::lock_guard lock(state.samples.mutex);
    state.samples.delay = latency;
}

void HeardSound::State::onGlobal(void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
    auto& state = *static_cast<State*>(data);
    const std::string_view kind(type);
    try {
        if (kind == PW_TYPE_INTERFACE_Link) {
            state.links[id] = {idOf(props, PW_KEY_LINK_OUTPUT_NODE), idOf(props, PW_KEY_LINK_INPUT_NODE)};
        } else if (kind == PW_TYPE_INTERFACE_Port) {
            state.ports[id] = {idOf(props, PW_KEY_NODE_ID), soundProperty(props, PW_KEY_PORT_DIRECTION) == "in"};
        } else if (kind == PW_TYPE_INTERFACE_Node && soundProperty(props, PW_KEY_MEDIA_CLASS).starts_with("Audio/Sink")) {
            state.outputs.insert(id);
        } else {
            return;
        }
    } catch (...) {
        // Out of memory: nothing is heard from an output not known.
    }
    state.followOutput();
}

void HeardSound::State::onGlobalRemove(void* data, uint32_t id) {
    auto& state = *static_cast<State*>(data);
    if (state.portId == id) state.letGoOfPort();
    if (state.links.erase(id) + state.ports.erase(id) + state.outputs.erase(id) > 0) state.followOutput();
}

void HeardSound::State::onStreamState(void* data, pw_stream_state old, pw_stream_state state, const char* error) {
    auto& self = *static_cast<State*>(data);
    // Unconnected after anything else is the server's doing: the stream is taken down before it is disconnected here.
    if (state == PW_STREAM_STATE_ERROR || (state == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_UNCONNECTED)) {
        if (!std::exchange(self.failed, true)) {
            self.say(std::string("the sound server ended the hearing (") + (error != nullptr ? error : "no reason given") +
                     "); scenes that move with the sound stand still until it is heard again");
        }
        self.server.startOver();
        return;
    }
    if (state == PW_STREAM_STATE_STREAMING && std::exchange(self.failed, false)) self.say("what plays is heard again");
    // Its own id is known from here on.
    self.followOutput();
}

void HeardSound::State::onFormat(void* data, uint32_t id, const spa_pod* param) {
    spa_audio_info_raw info{};
    if (id != SPA_PARAM_Format || param == nullptr || spa_format_audio_raw_parse(param, &info) < 0) return;
    auto& samples = static_cast<State*>(data)->samples;
    std::lock_guard lock(samples.mutex);
    if (samples.rate == info.rate) return;
    samples.rate = info.rate;
    samples.end = samples.sounding = 0;
}

void HeardSound::State::hear(const float* left, const float* right, std::uint32_t count, std::uint64_t queuedAt) noexcept {
    bool call = false;
    {
        std::lock_guard lock(samples.mutex);
        if (!samples.ofOutput || samples.rate == 0) return;
        const auto span = [](double seconds) { return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds)); };
        // The cycle's own, though several cycles' buffers may wait off the realtime thread. 0: the buffer was not stamped.
        const Clock::time_point cycle = queuedAt != 0 ? Clock::time_point(std::chrono::nanoseconds(queuedAt)) : Clock::now();
        // The output stood still in between: what it played before is not to be read as just before this.
        if (cycle > samples.nextCycle + kLate) {
            const std::uint64_t gap = std::min<std::uint64_t>(kHeld, std::uint64_t(std::chrono::duration<double>(cycle - samples.nextCycle).count() * samples.rate));
            const std::uint64_t from = samples.end % kHeld;
            const std::uint64_t first = std::min(gap, kHeld - from);
            for (std::vector<float>* channel : {&samples.left, &samples.right}) {
                std::fill_n(channel->begin() + std::ptrdiff_t(from), first, 0.0f);
                std::fill_n(channel->begin(), gap - first, 0.0f);
            }
            samples.end += gap;
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint64_t at = samples.end++ % kHeld;
            samples.left[at] = left[i];
            samples.right[at] = right[i];
            if (std::abs(left[i]) > kSilence || std::abs(right[i]) > kSilence) samples.sounding = samples.end;
        }
        const double length = double(count) / samples.rate;
        samples.nextCycle = cycle + span(length);
        // A cycle hands its samples to the output too, which plays them after what it holds.
        const double delay = samples.delay.min_quantum * length + double(samples.delay.min_rate) / samples.rate + double(samples.delay.min_ns) / SPA_NSEC_PER_SEC;
        samples.heardAt = cycle + span(std::clamp(delay, 0.0, 1.0) + length);
        call = samples.sounding + count > samples.end && std::exchange(samples.tell, false);
    }
    if (!call) return;
    try {
        sounds();
    } catch (...) {
    }
}

void HeardSound::State::onProcess(void* data) {
    auto& state = *static_cast<State*>(data);
    while (pw_buffer* buffer = pw_stream_dequeue_buffer(state.stream)) {
        const spa_buffer& held = *buffer->buffer;
        if (held.n_datas >= 2 && held.datas[0].data != nullptr && held.datas[1].data != nullptr) {
            const auto samplesOf = [&held](uint32_t channel) {
                const spa_data& plane = held.datas[channel];
                return reinterpret_cast<const float*>(static_cast<const uint8_t*>(plane.data) + std::min(plane.chunk->offset, plane.maxsize));
            };
            const auto countOf = [&held](uint32_t channel) {
                const spa_data& plane = held.datas[channel];
                return std::min(plane.chunk->size, plane.maxsize - std::min(plane.chunk->offset, plane.maxsize)) / uint32_t(sizeof(float));
            };
            state.hear(samplesOf(0), samplesOf(1), std::min(countOf(0), countOf(1)), state.stamped ? buffer->time : 0);
        }
        pw_stream_queue_buffer(state.stream, buffer);
    }
}

HeardSound::HeardSound(std::function<void(const std::string&)> log, std::function<void()> sounds)
    : m_state(std::make_unique<State>(std::move(log), std::move(sounds))) {
    m_state->server.start();
}

HeardSound::~HeardSound() = default;

HeardSound::Taken HeardSound::take(Clock::time_point by, std::span<float> left, std::span<float> right) noexcept {
    std::ranges::fill(left, 0.0f);
    std::ranges::fill(right, 0.0f);
    State::Samples& samples = m_state->samples;
    std::lock_guard lock(samples.mutex);
    Taken taken{samples.rate, false};
    const auto inSamples = [&samples](Clock::duration span) {
        return std::uint64_t(std::max(std::chrono::duration<double>(span).count(), 0.0) * samples.rate);
    };
    // Where what is given ends: before what is heard only after `by`.
    const std::uint64_t newer = inSamples(samples.heardAt - by);
    const std::uint64_t until = samples.end - std::min({newer, samples.end, kHeld});
    // Where nothing has come for longer than a late cycle would take, the output plays no more: silence at the end, for that long.
    const std::uint64_t since = std::min<std::uint64_t>(inSamples(Clock::now() - samples.heardAt - kLate), left.size());
    const std::uint64_t wanted = std::min(left.size() - since, until);
    const std::uint64_t oldest = samples.end > kHeld ? samples.end - kHeld : 0;
    for (std::uint64_t i = 0; i < wanted; ++i) {
        const std::uint64_t place = until - wanted + i;
        if (place < oldest) continue;
        const std::uint64_t to = left.size() - since - wanted + i;
        left[to] = samples.left[place % kHeld];
        right[to] = samples.right[place % kHeld];
    }
    taken.sounding = samples.sounding > 0 && samples.sounding > until - wanted && since < left.size();
    samples.tell = !taken.sounding;
    return taken;
}

}  // namespace wallpaperx
