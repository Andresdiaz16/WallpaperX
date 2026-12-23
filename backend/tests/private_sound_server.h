// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A private PipeWire server in the runtime directory isolated_run.sh made for the entry, and a stand-in for the
// session manager it has not got, shared by the tests that need a sound server. The binary is built with
// WALLPAPERX_PIPEWIRE_BINARY and WALLPAPERX_PRIVATE_PIPEWIRE_CONF (backend/CMakeLists.txt), and stops every
// server it started before it ends.

#include "support/forked_child.h"
#include "tests/test_report.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/param.h>
#include <spa/param/port-config.h>
#include <spa/pod/builder.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace wallpaperx::testing {

using namespace std::chrono_literals;

// Everything that could point a sound client at a server other than one in XDG_RUNTIME_DIR: the list
// isolated_run.sh unsets, which test_isolation_wrapper checks this array against. Checked again here,
// so this binary never starts a server, or lets the daemon look for one, while any of them is set.
inline constexpr const char* kSoundServerVariables[] = {
    "PIPEWIRE_RUNTIME_DIR", "PIPEWIRE_REMOTE", "PIPEWIRE_CORE", "PIPEWIRE_CONFIG_DIR", "PIPEWIRE_CONFIG_NAME",
    "PIPEWIRE_CONFIG_PREFIX", "PIPEWIRE_MODULE_DIR", "PIPEWIRE_PROPS", "PIPEWIRE_NODE", "SPA_PLUGIN_DIR",
    "SPA_DATA_DIR", "PULSE_SERVER", "PULSE_RUNTIME_PATH", "PULSE_STATE_PATH", "PULSE_COOKIE", "PULSE_CLIENTCONFIG",
    "PULSE_CONFIG_PATH", "PULSE_SINK", "PULSE_SOURCE", "JACK_DEFAULT_SERVER", "JACK_PROMISCUOUS_SERVER",
    "ALSA_CONFIG_PATH", "USERPROFILE",
};

// Why XDG_RUNTIME_DIR is not one this binary may make a sound client in, or nothing. Only the
// directory isolated_run.sh made for this entry will do: <its scratch>/wallpaperx-test.*/runtime,
// beside the scratch's owner lock file, private to this user, with the wrapper's record of the
// caller present. Refusing only known-bad directories (a login session's, the caller's) would accept
// a live session whose runtime directory lies elsewhere, where a server start removes its socket.
inline std::string runtimeDirFault() {
    // Present even when empty: the wrapper exports it whatever the caller had.
    const char* caller = std::getenv("WALLPAPERX_CALLER_XDG_RUNTIME_DIR");
    if (caller == nullptr) return "not run through isolated_run.sh (WALLPAPERX_CALLER_XDG_RUNTIME_DIR is absent)";
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime == nullptr || runtime[0] != '/') return "XDG_RUNTIME_DIR is unset or not absolute";
    const std::filesystem::path dir = std::filesystem::path(runtime).lexically_normal();
    const std::string text = dir.string();
    if (text.rfind("/run/user/", 0) == 0) return "XDG_RUNTIME_DIR=" + text + " is a login session's runtime directory";
    const std::string callerDir = std::filesystem::path(caller).lexically_normal().string();
    if (!callerDir.empty() && (text == callerDir || text.rfind(callerDir + "/", 0) == 0)) {
        return "XDG_RUNTIME_DIR=" + text + " is the caller's own runtime directory or inside it";
    }
    const std::filesystem::path scratch = dir.parent_path();
    struct stat st {};
    if (dir.filename() != "runtime" || scratch.filename().string().rfind("wallpaperx-test.", 0) != 0 ||
        ::stat((scratch / "owner").c_str(), &st) != 0) {
        return "XDG_RUNTIME_DIR=" + text + " is not a runtime directory isolated_run.sh made (<scratch>/wallpaperx-test.*/" +
               "runtime beside its owner file)";
    }
    if (::stat(text.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid() || (st.st_mode & 077) != 0) {
        return "XDG_RUNTIME_DIR=" + text + " is not a directory private to this user";
    }
    return {};
}

inline std::string soundIsolationFault() {
    if (std::string why = runtimeDirFault(); !why.empty()) return why;
    for (const char* name : kSoundServerVariables) {
        if (const char* value = std::getenv(name)) return std::string(name) + " is set (" + value + ")";
    }
    return {};
}

// A sound client may be made here only once soundIsolationFault() -- or, for the decoy phase that sets
// sound-server variables on purpose, runtimeDirFault() -- has nothing to say. A refusal is the
// harness's fault, never a skip.
inline bool soundClientAllowed(const char* goals, bool decoy = false) {
    const std::string why = decoy ? runtimeDirFault() : soundIsolationFault();
    if (why.empty()) return true;
    harnessFailure(std::string("no sound client was made for ") + goals + ": " + why +
                   " -- it could reach a sound server outside this entry");
    return false;
}

inline std::string runtimeSocket() { return std::string(std::getenv("XDG_RUNTIME_DIR")) + "/pipewire-0"; }

class PrivatePipeWire {
public:
    enum class Start { Running, Unavailable, Refused };

    ~PrivatePipeWire() { stop(); }

    // The running server's process, or -1.
    pid_t pid() const { return m_pid; }

    Start start(std::string& why) {
        why = soundIsolationFault();
        if (!why.empty()) return Start::Refused;
        const std::string binary = WALLPAPERX_PIPEWIRE_BINARY;
        if (binary.empty() || ::access(binary.c_str(), X_OK) != 0) {
            why = "no pipewire binary was found when this build was configured";
            return Start::Unavailable;
        }
        const std::string socket = runtimeSocket();
        // GOAL: S15.540 -- no server is started, and no socket removed, anywhere but the runtime directory
        //       isolated_run.sh made for the entry, and never a pipewire-0 no server of this process made.
        //       False if a bare run with some other runtime directory deletes a live server's socket.
        // WHY-THIS-SHAPE: soundIsolationFault() above confirms the wrapper's directory rather than refusing
        //       known-bad ones, and the socket is removed only once this process has run a server here.
        // CONTROL: control_run.sh 2026-10-11 inside .claude/tools/sandbox.sh, reverted, each a change to
        //       renderer/tests/support/isolated_run.sh, phase engineRamp: WALLPAPERX_CALLER_XDG_RUNTIME_DIR not
        //       exported -> "FAIL (harness): no private sound server was started for S15.505 ...: not run
        //       through isolated_run.sh"; its runtime directory named `elsewhere` -> "... is not a runtime
        //       directory isolated_run.sh made"; a file planted as `pipewire-0` in it -> "... or its lock is
        //       already there and no server of this process made it; it is left alone".
        // Removed only once a server of this process's has run here, which is what could have left
        // them. Before that, one is someone else's: a server in a runtime directory not this entry's.
        struct stat existing {};
        if (s_started == 0 && (::lstat(socket.c_str(), &existing) == 0 || ::lstat((socket + ".lock").c_str(), &existing) == 0)) {
            why = socket + " or its lock is already there and no server of this process made it; it is left alone";
            return Start::Refused;
        }
        ::unlink(socket.c_str());
        ::unlink((socket + ".lock").c_str());
        const char* tmp = std::getenv("TMPDIR");
        m_log = std::string(tmp != nullptr && *tmp != '\0' ? tmp : "/tmp") + "/private-pipewire-" +
                std::to_string(++s_started) + ".log";
        std::vector<std::string> args{binary, "-c", WALLPAPERX_PRIVATE_PIPEWIRE_CONF};
        std::vector<char*> argv;
        for (std::string& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        const pid_t parent = ::getpid();
        const pid_t pid = ::fork();
        if (pid < 0) {
            why = "fork failed";
            return Start::Unavailable;
        }
        if (pid == 0) {
            const int log = ::open(m_log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (log >= 0) {
                ::dup2(log, STDOUT_FILENO);
                ::dup2(log, STDERR_FILENO);
            }
            execChildOrDie(parent, argv[0], argv.data(), nullptr);
        }
        m_pid = pid;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        for (;;) {
            struct stat st {};
            if (::stat(socket.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) return Start::Running;
            int status = 0;
            if (::waitpid(m_pid, &status, WNOHANG) == m_pid) {
                m_pid = -1;
                why = "the private pipewire exited before opening its socket; its log: " + logTail();
                return Start::Unavailable;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                stop();
                why = "the private pipewire did not open " + socket + " within 5 s; its log: " + logTail();
                return Start::Unavailable;
            }
            std::this_thread::sleep_for(10ms);
        }
    }

    void stop() {
        if (m_pid <= 0) return;
        ::kill(m_pid, SIGTERM);
        int status = 0;
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (::waitpid(m_pid, &status, WNOHANG) == 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                ::kill(m_pid, SIGKILL);
                ::waitpid(m_pid, &status, 0);
                break;
            }
            std::this_thread::sleep_for(10ms);
        }
        m_pid = -1;
    }

    std::string logTail() const {
        std::ifstream in(m_log);
        std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return all.size() > 600 ? all.substr(all.size() - 600) : all;
    }

private:
    static inline int s_started = 0;
    pid_t m_pid = -1;
    std::string m_log;
};

// What a session manager would do for an audio stream, whoever made it: give it DSP ports and link a playback
// stream to the null sink, and a recording one to what that sink plays, `delay` after the stream appears.
// Event-driven, on a loop of its own.
class StandInLinker {
public:
    ~StandInLinker() { stop(); }

    bool start(std::chrono::milliseconds delay, std::string& why) {
        m_delay = delay;
        pw_init(nullptr, nullptr);
        m_loop = pw_thread_loop_new("stand-in-linker", nullptr);
        if (m_loop == nullptr) {
            why = "pw_thread_loop_new failed";
            return false;
        }
        pw_properties* props = pw_properties_new("module.rt", "false", "support.dbus", "false", nullptr);
        m_context = props != nullptr ? pw_context_new(pw_thread_loop_get_loop(m_loop), props, 0) : nullptr;
        if (m_context == nullptr || pw_thread_loop_start(m_loop) != 0) {
            why = "the stand-in's PipeWire context could not be made";
            return false;
        }
        pw_thread_loop_lock(m_loop);
        m_core = pw_context_connect(m_context, nullptr, 0);
        if (m_core != nullptr) {
            m_registry = pw_core_get_registry(m_core, PW_VERSION_REGISTRY, 0);
            static const pw_registry_events events = [] {
                pw_registry_events e{};
                e.version = PW_VERSION_REGISTRY_EVENTS;
                e.global = &StandInLinker::onGlobal;
                e.global_remove = &StandInLinker::onGlobalRemove;
                return e;
            }();
            pw_registry_add_listener(m_registry, &m_registryListener, &events, this);
            m_timer = pw_loop_add_timer(pw_thread_loop_get_loop(m_loop), &StandInLinker::onTimer, this);
        }
        pw_thread_loop_unlock(m_loop);
        if (m_core == nullptr) {
            why = std::string("the stand-in could not connect to the private pipewire (") + std::strerror(errno) + ")";
            return false;
        }
        return true;
    }

    void stop() {
        if (m_loop == nullptr) return;
        pw_thread_loop_lock(m_loop);
        for (pw_proxy* link : m_links) pw_proxy_destroy(link);
        m_links.clear();
        for (auto& [id, node] : m_nodes) {
            if (node.proxy != nullptr) pw_proxy_destroy(node.proxy);
        }
        m_nodes.clear();
        if (m_timer != nullptr) pw_loop_destroy_source(pw_thread_loop_get_loop(m_loop), m_timer);
        m_timer = nullptr;
        if (m_registry != nullptr) {
            spa_hook_remove(&m_registryListener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(m_registry));
            m_registry = nullptr;
        }
        if (m_core != nullptr) pw_core_disconnect(m_core);
        m_core = nullptr;
        pw_thread_loop_unlock(m_loop);
        pw_thread_loop_stop(m_loop);
        if (m_context != nullptr) pw_context_destroy(m_context);
        m_context = nullptr;
        pw_thread_loop_destroy(m_loop);
        m_loop = nullptr;
    }

private:
    static int64_t nowNs() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    struct Node {
        pw_proxy* proxy = nullptr;
        bool records = false;
        int64_t configureAt = 0;
        bool configured = false;
        bool linked = false;
    };
    struct Port {
        uint32_t node = 0;
        std::string name;
        bool output = false;
    };

    static void onGlobal(void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
        auto& self = *static_cast<StandInLinker*>(data);
        if (props == nullptr) return;
        if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
            const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            if (name == nullptr) return;
            if (std::strcmp(name, "test-sink") == 0) self.m_sink = id;
            const char* kind = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
            if (kind == nullptr) return;
            Node node;
            // With what follows it too: the daemon's own hearing is a "Stream/Input/Audio/Internal".
            node.records = std::string_view(kind).starts_with("Stream/Input/Audio");
            if (!node.records && std::strcmp(kind, "Stream/Output/Audio") != 0) return;
            node.proxy = static_cast<pw_proxy*>(pw_registry_bind(self.m_registry, id, PW_TYPE_INTERFACE_Node,
                                                                 PW_VERSION_NODE, 0));
            node.configureAt = nowNs() + self.m_delay.count() * 1'000'000;
            self.m_nodes[id] = node;
            self.service();
        } else if (std::strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
            const char* node = spa_dict_lookup(props, PW_KEY_NODE_ID);
            const char* name = spa_dict_lookup(props, PW_KEY_PORT_NAME);
            const char* direction = spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
            if (node == nullptr || name == nullptr || direction == nullptr) return;
            self.m_ports[id] = Port{static_cast<uint32_t>(std::strtoul(node, nullptr, 10)), name,
                                    std::strcmp(direction, "out") == 0};
            self.service();
        }
    }

    static void onGlobalRemove(void* data, uint32_t id) {
        auto& self = *static_cast<StandInLinker*>(data);
        // PipeWire hands a removed port's id to a later port, which must be linked afresh.
        self.m_ports.erase(id);
        self.m_linkedPorts.erase(id);
        if (const auto it = self.m_nodes.find(id); it != self.m_nodes.end()) {
            if (it->second.proxy != nullptr) pw_proxy_destroy(it->second.proxy);
            self.m_nodes.erase(it);
        }
    }

    static void onTimer(void* data, uint64_t) { static_cast<StandInLinker*>(data)->service(); }

    // On the loop's thread: configures the streams that are due and links those whose ports exist.
    void service() {
        const int64_t now = nowNs();
        int64_t nextDue = 0;
        for (auto& [id, node] : m_nodes) {
            if (!node.configured && node.configureAt <= now) {
                configure(node);
                node.configured = true;
            } else if (!node.configured && (nextDue == 0 || node.configureAt < nextDue)) {
                nextDue = node.configureAt;
            }
            if (node.configured && !node.linked && m_sink != SPA_ID_INVALID) node.linked = link(id, node.records);
        }
        if (nextDue != 0 && m_timer != nullptr) {
            const int64_t wait = std::max<int64_t>(nextDue - now, 1'000'000);
            timespec value{static_cast<time_t>(wait / 1'000'000'000), static_cast<long>(wait % 1'000'000'000)};
            pw_loop_update_timer(pw_thread_loop_get_loop(m_loop), m_timer, &value, nullptr, false);
        }
    }

    void configure(Node& node) {
        uint8_t buffer[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32P;
        info.rate = 48000;
        info.channels = 2;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        spa_pod_frame frame{};
        spa_pod_builder_push_object(&b, &frame, SPA_TYPE_OBJECT_ParamPortConfig, SPA_PARAM_PortConfig);
        spa_pod_builder_add(&b, SPA_PARAM_PORT_CONFIG_direction, SPA_POD_Id(node.records ? SPA_DIRECTION_INPUT : SPA_DIRECTION_OUTPUT),
                            SPA_PARAM_PORT_CONFIG_mode, SPA_POD_Id(SPA_PARAM_PORT_CONFIG_MODE_dsp), 0);
        spa_pod_builder_prop(&b, SPA_PARAM_PORT_CONFIG_format, 0);
        spa_format_audio_raw_build(&b, SPA_PARAM_Format, &info);
        const auto* param = static_cast<const spa_pod*>(spa_pod_builder_pop(&b, &frame));
        pw_node_set_param(reinterpret_cast<pw_node*>(node.proxy), SPA_PARAM_PortConfig, 0, param);
    }

    bool link(uint32_t streamNode, bool records) {
        int done = 0;
        for (const char* channel : {"FL", "FR"}) {
            std::optional<uint32_t> out, in;
            for (const auto& [id, port] : m_ports) {
                if (port.node == (records ? m_sink : streamNode) && port.output &&
                    port.name == std::string(records ? "monitor_" : "output_") + channel) {
                    out = id;
                }
                if (port.node == (records ? streamNode : m_sink) && !port.output &&
                    port.name == std::string(records ? "input_" : "playback_") + channel) {
                    in = id;
                }
            }
            if (!out || !in) return false;
            const uint32_t streamPort = records ? *in : *out;
            if (m_linkedPorts.count(streamPort) != 0) {
                ++done;
                continue;
            }
            const std::string o = std::to_string(*out), i = std::to_string(*in),
                              on = std::to_string(records ? m_sink : streamNode),
                              inNode = std::to_string(records ? streamNode : m_sink);
            pw_properties* props =
                pw_properties_new(PW_KEY_LINK_OUTPUT_NODE, on.c_str(), PW_KEY_LINK_OUTPUT_PORT, o.c_str(),
                                  PW_KEY_LINK_INPUT_NODE, inNode.c_str(), PW_KEY_LINK_INPUT_PORT, i.c_str(), nullptr);
            if (props == nullptr) return false;
            auto* proxy = static_cast<pw_proxy*>(pw_core_create_object(m_core, "link-factory", PW_TYPE_INTERFACE_Link,
                                                                       PW_VERSION_LINK, &props->dict, 0));
            pw_properties_free(props);
            if (proxy == nullptr) return false;
            m_links.push_back(proxy);
            m_linkedPorts.insert(streamPort);
            ++done;
        }
        return done == 2;
    }

    std::chrono::milliseconds m_delay{0};
    pw_thread_loop* m_loop = nullptr;
    pw_context* m_context = nullptr;
    pw_core* m_core = nullptr;
    pw_registry* m_registry = nullptr;
    spa_hook m_registryListener{};
    spa_source* m_timer = nullptr;
    uint32_t m_sink = SPA_ID_INVALID;
    std::map<uint32_t, Node> m_nodes;
    std::map<uint32_t, Port> m_ports;
    std::set<uint32_t> m_linkedPorts;
    std::vector<pw_proxy*> m_links;
};

// A private server and, unless `link` is false, the stand-in linking its streams. `ready` is false
// after it has said why: a refusal is the harness's fault, a missing server a skip.
struct SoundServer {
    SoundServer(const char* goals, bool link = true, std::chrono::milliseconds linkDelay = 0ms) {
        std::string why;
        switch (server.start(why)) {
            case PrivatePipeWire::Start::Refused:
                harnessFailure(std::string("no private sound server was started for ") + goals + ": " + why +
                               " -- the entry's environment could lead a sound client outside it");
                return;
            case PrivatePipeWire::Start::Unavailable: notVerified(goals, why); return;
            case PrivatePipeWire::Start::Running: break;
        }
        if (link && !linker.start(linkDelay, why)) {
            notVerified(goals, "the stand-in session manager could not start: " + why);
            return;
        }
        ready = true;
    }
    ~SoundServer() {
        linker.stop();
        server.stop();
    }
    PrivatePipeWire server;
    StandInLinker linker;
    bool ready = false;
};

}  // namespace wallpaperx::testing
