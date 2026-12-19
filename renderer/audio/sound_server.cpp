// SPDX-License-Identifier: GPL-3.0-or-later

#include "sound_server.h"

#include <pipewire/pipewire.h>

#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <utility>

namespace wallpaperx {

namespace {

// The socket libpipewire connects to: PIPEWIRE_REMOTE, a name or an absolute path, else pipewire-0,
// in PIPEWIRE_RUNTIME_DIR, else XDG_RUNTIME_DIR, else USERPROFILE. Nothing when no directory is set.
std::optional<std::pair<std::string, std::string>> serverSocket() {
    const auto variable = [](const char* name) -> std::string {
        const char* value = std::getenv(name);
        return value != nullptr ? value : "";
    };
    std::string remote = variable("PIPEWIRE_REMOTE");
    if (remote.empty()) remote = "pipewire-0";
    if (remote.front() == '/') {
        const size_t slash = remote.rfind('/');
        return std::pair{slash == 0 ? std::string("/") : remote.substr(0, slash), remote.substr(slash + 1)};
    }
    for (const char* name : {"PIPEWIRE_RUNTIME_DIR", "XDG_RUNTIME_DIR", "USERPROFILE"}) {
        if (std::string directory = variable(name); !directory.empty()) return std::pair{directory, remote};
    }
    return std::nullopt;
}

}  // namespace

std::string_view soundProperty(const spa_dict* props, const char* key) {
    const char* value = props != nullptr ? spa_dict_lookup(props, key) : nullptr;
    return value != nullptr ? value : "";
}

void initPipeWire() {
    static std::once_flag once;
    std::call_once(once, [] { pw_init(nullptr, nullptr); });
}

pw_context* newSoundContext(pw_loop* loop) {
    pw_properties* properties =
        pw_properties_new("module.rt", "false", "support.dbus", "false", PW_KEY_APP_NAME, "WallpaperX", nullptr);
    if (properties == nullptr) return nullptr;
    // pw_context_new fills in the user name through getpwuid and the host name through a static buffer,
    // neither safe on two threads at once. Nothing else this library calls into reaches them.
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    return pw_context_new(loop, properties, 0);
}

SoundServerSocket::SoundServerSocket() {
    const auto socket = serverSocket();
    if (!socket) return;
    m_path = socket->first + "/" + socket->second;
    m_name = socket->second;
    m_fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    m_watching = m_fd >= 0 && ::inotify_add_watch(m_fd, socket->first.c_str(), IN_CREATE | IN_MOVED_TO) >= 0;
}

SoundServerSocket::~SoundServerSocket() {
    if (m_fd >= 0) ::close(m_fd);
}

bool SoundServerSocket::takeEvents() noexcept {
    bool may = false;
    alignas(inotify_event) char buffer[4096];
    while (m_watching) {
        const ssize_t got = ::read(m_fd, buffer, sizeof buffer);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0 && errno == EAGAIN) return may;
        if (got <= 0) {
            // A watch that cannot be read is given up, rather than polled in a spin.
            m_watching = false;
            return true;
        }
        for (const char* at = buffer; at < buffer + got;) {
            const auto* event = reinterpret_cast<const inotify_event*>(at);
            // An overflow may have hidden the socket; a directory gone ends the watch.
            if ((event->mask & (IN_Q_OVERFLOW | IN_IGNORED)) != 0 || (event->len > 0 && m_name == event->name)) may = true;
            if ((event->mask & IN_IGNORED) != 0) m_watching = false;
            at += sizeof(inotify_event) + event->len;
        }
    }
    return may;
}

bool SoundServerSocket::awaited() const noexcept {
    struct stat info {};
    return m_watching && ::stat(m_path.c_str(), &info) != 0 && errno == ENOENT;
}

}  // namespace wallpaperx
