// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sound_server.h"

#include <spa/utils/hook.h>

#include <functional>
#include <string>

struct pw_core;
struct pw_thread_loop;
struct spa_source;

namespace wallpaperx {

// A connection to the sound server on a thread of its own, made again by itself once it is lost: told when the
// server's socket appears, and asking again, every kSoundRetryAfter, only a server that is there and refuses.
class SoundServerConnection {
public:
    // Called on the connection's thread, and by its destructor once that has ended.
    class User {
    public:
        // Sets up what it wants of the server; false, with errno set, when it cannot.
        virtual bool connected(pw_core* core) noexcept = 0;
        // Takes it all down. Also after a connected() that failed.
        virtual void disconnecting() noexcept = 0;
        // After disconnecting(), where the server went away.
        virtual void wentAway() noexcept {}

    protected:
        ~User() = default;
    };
    // What the log says, once for each time the server cannot be reached: "no sound server to <wantedTo> (<why>);
    // <without> until one can be reached", "the sound server went away; <since> until it can be reached again".
    struct Words {
        const char* thread;
        const char* wantedTo;
        const char* without;
        const char* since;
    };

    // `user` outlives this, and is called from start() on.
    SoundServerConnection(const Words& words, User& user, std::function<void(const std::string&)> say);
    ~SoundServerConnection();
    SoundServerConnection(const SoundServerConnection&) = delete;
    SoundServerConnection& operator=(const SoundServerConnection&) = delete;

    // Waits for nothing: the first connection is the thread's own work too. Throws when the thread cannot be started.
    void start();
    // Ends the thread, and then the connection. Nothing more is called.
    void stop() noexcept;
    // On the connection's thread, where what the user set up failed with the server still there, which the user logs: all is
    // taken down on the loop's next turn, and made again after kSoundRetryAfter.
    void startOver() noexcept;

private:
    void connect() noexcept;
    void disconnect() noexcept;
    void askAgainLater() noexcept;
    void say(const std::string& line) noexcept;

    static void onLost(void* data, uint64_t);
    static void onRetry(void* data, uint64_t);
    static void onSocketEvents(void* data, int, uint32_t);
    static void onCoreError(void* data, uint32_t id, int, int, const char*);

    // All of it belongs to the loop's thread, and to the owner before that starts and after it has stopped.
    Words m_words;
    User& m_user;
    std::function<void(const std::string&)> m_say;
    SoundServerSocket m_socket;
    pw_thread_loop* m_thread = nullptr;
    pw_loop* m_loop = nullptr;
    spa_source* m_socketEvents = nullptr;
    spa_source* m_lost = nullptr;
    spa_source* m_retry = nullptr;
    pw_context* m_context = nullptr;
    pw_core* m_core = nullptr;
    spa_hook m_coreListener{};
    bool m_failureLogged = false;
    // What m_lost was signalled for, until it is handled: a lost server outranks a start over, in whichever order they came.
    enum class Loss { None, StartOver, Server };
    Loss m_loss = Loss::None;
};

}  // namespace wallpaperx
