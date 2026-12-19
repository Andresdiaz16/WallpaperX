// SPDX-License-Identifier: GPL-3.0-or-later

#include "sound_connection.h"

#include <pipewire/pipewire.h>

#include <cerrno>
#include <cstring>
#include <system_error>
#include <utility>

namespace wallpaperx {

SoundServerConnection::SoundServerConnection(const Words& words, User& user, std::function<void(const std::string&)> say)
    : m_words(words), m_user(user), m_say(std::move(say)) {}

SoundServerConnection::~SoundServerConnection() { stop(); }

void SoundServerConnection::say(const std::string& line) noexcept {
    try {
        m_say(line);
    } catch (...) {
    }
}

void SoundServerConnection::start() {
    initPipeWire();
    m_thread = pw_thread_loop_new(m_words.thread, nullptr);
    if (m_thread == nullptr) throw std::system_error(errno, std::generic_category(), "cannot make its loop");
    m_loop = pw_thread_loop_get_loop(m_thread);
    m_lost = pw_loop_add_event(m_loop, &onLost, this);
    m_retry = pw_loop_add_timer(m_loop, &onRetry, this);
    if (m_socket.fd() >= 0) m_socketEvents = pw_loop_add_io(m_loop, m_socket.fd(), SPA_IO_IN, false, &onSocketEvents, this);
    if (m_lost == nullptr || m_retry == nullptr || (m_socket.fd() >= 0 && m_socketEvents == nullptr)) {
        throw std::system_error(errno, std::generic_category(), "cannot make its events");
    }
    pw_loop_signal_event(m_loop, m_lost);
    if (pw_thread_loop_start(m_thread) != 0) throw std::system_error(errno, std::generic_category(), "cannot start its thread");
}

void SoundServerConnection::stop() noexcept {
    if (m_thread == nullptr) return;
    pw_thread_loop_stop(m_thread);
    disconnect();
    if (m_context != nullptr) pw_context_destroy(std::exchange(m_context, nullptr));
    for (spa_source** source : {&m_socketEvents, &m_lost, &m_retry}) {
        if (*source != nullptr) pw_loop_destroy_source(m_loop, std::exchange(*source, nullptr));
    }
    m_loop = nullptr;
    pw_thread_loop_destroy(std::exchange(m_thread, nullptr));
}

void SoundServerConnection::connect() noexcept {
    if (m_core != nullptr) return;
    if (m_context == nullptr) m_context = newSoundContext(m_loop);
    if (m_context != nullptr) m_core = pw_context_connect(m_context, nullptr, 0);
    if (m_core == nullptr || !m_user.connected(m_core)) {
        const std::string why = std::strerror(errno);
        if (m_core != nullptr) {
            m_user.disconnecting();
            pw_core_disconnect(std::exchange(m_core, nullptr));
        }
        if (!std::exchange(m_failureLogged, true)) {
            say(std::string("no sound server to ") + m_words.wantedTo + " (" + why + "); " + m_words.without +
                " until one can be reached");
        }
        askAgainLater();
        return;
    }
    static const pw_core_events events = [] {
        pw_core_events e{};
        e.version = PW_VERSION_CORE_EVENTS;
        e.error = &onCoreError;
        return e;
    }();
    m_coreListener = spa_hook{};
    pw_core_add_listener(m_core, &m_coreListener, &events, this);
    if (std::exchange(m_failureLogged, false)) say("the sound server can be reached again");
}

void SoundServerConnection::disconnect() noexcept {
    if (m_core == nullptr) return;
    m_user.disconnecting();
    spa_hook_remove(&m_coreListener);
    pw_core_disconnect(std::exchange(m_core, nullptr));
}

void SoundServerConnection::askAgainLater() noexcept {
    if (m_socket.awaited()) return;
    timespec once{kSoundRetryAfter.count(), 0};
    pw_loop_update_timer(m_loop, m_retry, &once, nullptr, false);
}

void SoundServerConnection::startOver() noexcept {
    if (m_loss == Loss::None) m_loss = Loss::StartOver;
    pw_loop_signal_event(m_loop, m_lost);
}

void SoundServerConnection::onLost(void* data, uint64_t) {
    auto& self = *static_cast<SoundServerConnection*>(data);
    const Loss loss = std::exchange(self.m_loss, Loss::None);
    // A start over asked for inside a connect() that then failed, which already asks again later.
    if (self.m_core == nullptr) return loss == Loss::StartOver ? void() : self.connect();
    self.disconnect();
    if (loss == Loss::StartOver) return self.askAgainLater();
    self.m_user.wentAway();
    self.m_failureLogged = true;
    self.say(std::string("the sound server went away; ") + self.m_words.since + " until it can be reached again");
    self.askAgainLater();
}

void SoundServerConnection::onRetry(void* data, uint64_t) { static_cast<SoundServerConnection*>(data)->connect(); }

void SoundServerConnection::onSocketEvents(void* data, int, uint32_t) {
    auto& self = *static_cast<SoundServerConnection*>(data);
    const bool may = self.m_socket.takeEvents();
    if (self.m_socket.fd() < 0) pw_loop_destroy_source(self.m_loop, std::exchange(self.m_socketEvents, nullptr));
    if (may) self.connect();
}

// An error on the core itself is the connection. Handled on the loop's next turn, since the core cannot be
// taken down inside its own event.
void SoundServerConnection::onCoreError(void* data, uint32_t id, int, int, const char*) {
    auto& self = *static_cast<SoundServerConnection*>(data);
    if (id != PW_ID_CORE) return;
    self.m_loss = Loss::Server;
    pw_loop_signal_event(self.m_loop, self.m_lost);
}

}  // namespace wallpaperx
