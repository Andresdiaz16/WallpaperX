// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The daemon's side of the compiler process (compiler_server.h): starts it when a program is first
// needed, ends it once it has had none for kCompilerIdleLimit, and starts another when it dies or
// stops answering.

#include "sha256.h"

#include <chrono>
#include <condition_variable>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

namespace wallpaperx::we {

// The bases of these limits are in PLAN.md.
// How long the server is kept with nothing to do: the memory it holds against starting it again.
inline constexpr std::chrono::seconds kCompilerIdleLimit{10};
// How long the server itself may take to say who it is, to start a child or to report one killed. It
// reads no shader, so one past this is hung, or the machine slow, whatever the shader.
inline constexpr std::chrono::milliseconds kCompilerServerLimit{5'000};

class CompilerClient {
public:
    // Starts nothing yet. Throws std::system_error when its thread cannot be made.
    explicit CompilerClient(std::filesystem::path compiler);
    // Ends the server, one still starting too, and whatever it was compiling.
    ~CompilerClient();
    CompilerClient(const CompilerClient&) = delete;
    CompilerClient& operator=(const CompilerClient&) = delete;

    // Starts the server, unless one runs, and learns its identity. An error, a sentence, means that
    // two in a row failed, each within kCompilerServerLimit, or that `stop` ended the wait; the server
    // then goes on starting.
    std::expected<void, std::string> start(std::stop_token stop = {});
    // Of the server last started: the code and the libraries whose answers these are. All zero before
    // start(). Never waits for a server to start.
    Sha256Digest identity() const;

    struct Answer {
        std::string bytes;
        // Of the server that gave them.
        Sha256Digest identity;
    };
    // One request through a child of its own. A failure, a sentence, is never a word about the shader
    // itself: the child crashed, ran past a limit or could not be started, or two servers failed at
    // their start, or two later; or `stop` ended it, and the child with it. Safe to call from several
    // threads at once, each with its own child.
    std::expected<Answer, std::string> run(std::string_view request, std::stop_token stop = {});

private:
    struct Server;
    class Use;

    // current(), or another if it failed to start. `failedStarts` counts those over one call's servers; an
    // error, a sentence, at the second.
    std::expected<std::shared_ptr<Server>, std::string> started(int& failedStarts, const std::stop_token& stop);
    // No new program goes to `server`.
    void drop(const std::shared_ptr<Server>& server);
    // The server new programs go to, a new one if there is none, once it has started or failed to:
    // everyone who asks meanwhile shares the one start. Null once `stop` ended the wait for that.
    std::shared_ptr<Server> current(const std::stop_token& stop);
    // Makes the process of a new server. An error follows "it ", unless `stop` ended the wait.
    std::expected<void, std::string> launch(Server& server, const std::stop_token& stop) const;
    // Starts and ends every server, on the one thread that lasts as long as this object: the kernel kills
    // a server with the thread that started it (PR_SET_PDEATHSIG).
    void keep(std::stop_token stop);

    const std::filesystem::path m_compiler;
    // Never held while a server starts or ends.
    mutable std::mutex m_mutex;
    std::condition_variable_any m_changed;
    std::shared_ptr<Server> m_server;
    Sha256Digest m_identity{};
    // Calls inside start() and run(), and when the last one left.
    int m_uses = 0;
    std::chrono::steady_clock::time_point m_lastUse;
    // Last: it uses everything above, and is stopped and joined first.
    std::jthread m_keeper;
};

} // namespace wallpaperx::we
