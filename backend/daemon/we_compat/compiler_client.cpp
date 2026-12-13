// SPDX-License-Identifier: GPL-2.0-or-later

#include "compiler_client.h"

#include "compiler_server.h"
#include "system_error.h"
#include "unique_fd.h"
#include "wallpaper_manifest.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <format>
#include <new>
#include <optional>
#include <utility>
#include <variant>

namespace wallpaperx::we {

namespace {

using Clock = std::chrono::steady_clock;

std::unexpected<std::string> broken(std::string_view what, int error)
{
    return std::unexpected(std::format("The shader compiler could not be run: {} ({}).", what, manifest::systemError(error)));
}

int remainingMs(Clock::time_point deadline)
{
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return int(std::max<long long>(left, 0));
}

// What a call answers once its token stopped it. Nobody reads it.
constexpr const char* kGivenUp = "The shader compiler was not waited for.";

// For poll() beside what is waited for: readable once `stop` asks. Where no descriptor is left, or `stop`
// can never ask, it is -1, which poll() passes over.
class StopEvent {
public:
    explicit StopEvent(const std::stop_token& stop)
        : m_event(stop.stop_possible() ? ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK) : -1), m_onStop(stop, Write{m_event.get()})
    {
    }
    int get() const { return m_event.get(); }

private:
    struct Write {
        int event;
        void operator()() const { (void)::eventfd_write(event, 1); }
    };
    UniqueFd m_event;
    std::stop_callback<Write> m_onStop;
};

// Both ends close on exec; false with errno set.
bool socketPair(int type, UniqueFd& ours, UniqueFd& theirs)
{
    int pair[2];
    if (::socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, pair) != 0) return false;
    ours = UniqueFd(pair[0]);
    theirs = UniqueFd(pair[1]);
    return true;
}

// What a server was given up for, as seen on its sockets.
enum class GaveUp {
    Silent,     // no answer within kCompilerServerLimit
    NotReading, // its queue is full
    Wrong,      // a message that is none of its own
    Closed,     // its socket closed, as when it ends
};

// 0, or the errno. Never waits: a full queue, EAGAIN, means a server that has stopped reading.
int handOver(int control, int work, int report)
{
    char byte = 0;
    iovec io{&byte, 1};
    const int sockets[2] = {work, report};
    alignas(cmsghdr) char space[CMSG_SPACE(sizeof sockets)]{};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = space;
    message.msg_controllen = sizeof space;
    cmsghdr* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof sockets);
    std::memcpy(CMSG_DATA(header), sockets, sizeof sockets);
    ssize_t n;
    while ((n = ::sendmsg(control, &message, MSG_NOSIGNAL | MSG_DONTWAIT)) < 0 && errno == EINTR) {
    }
    return n == 1 ? 0 : errno;
}

// How a server or a child with this wait status ended, in words that follow its name.
std::string endedHow(int status)
{
    if (WIFSIGNALED(status)) {
        // Never this process's own SIGKILL: whoever sends one knows why, and says so instead.
        if (WTERMSIG(status) == SIGKILL) return "was killed (signal 9) from outside, or by the system for its processor time or for want of memory";
        const char* name = sigabbrev_np(WTERMSIG(status));
        return std::format("stopped on signal {} ({}): it crashed, passed its memory limit or was stopped from outside", WTERMSIG(status),
                           name ? name : "?");
    }
    const char* why = "";
    switch (CompilerExit(WEXITSTATUS(status))) {
    // Probably: shaderc does not say why it failed (shader_translate.cpp).
    case CompilerExit::OutOfMemory: return std::format("probably ran out of its {} MiB of memory", kCompilerMemoryBytes >> 20);
    case CompilerExit::NotConfined: why = ": it could not limit itself"; break;
    case CompilerExit::SocketFailed: why = ": its socket failed"; break;
    case CompilerExit::NoIdentity: why = ": a library it loaded cannot be read"; break;
    case CompilerExit::NotPrepared: why = ": it could not compile a program of its own"; break;
    case CompilerExit::NotLoaded: why = ": a library it needs is missing or does not fit it"; break;
    case CompilerExit::Done: break;
    }
    return std::format("ended with exit status {}{}", WEXITSTATUS(status), why);
}

// One request through the server at `control`. GaveUp when it is the server that failed, which says
// nothing of the request.
std::variant<std::expected<std::string, std::string>, GaveUp> ask(int control, std::string_view request, const std::stop_token& stopped)
{
    const StopEvent given(stopped);
    UniqueFd work, theirWork, report, theirReport;
    if (!socketPair(SOCK_STREAM, work, theirWork) || !socketPair(SOCK_SEQPACKET, report, theirReport)) return broken("no socket pair", errno);
    if (const int error = handOver(control, theirWork.get(), theirReport.get())) {
        if (error == EAGAIN) return GaveUp::NotReading;
        if (error == EPIPE || error == ECONNRESET) return GaveUp::Closed;
        return broken("its sockets could not be handed over", error);
    }
    theirWork.reset();
    theirReport.reset();

    // Whose turn it is to act before the deadline: the server's to start a child, the child's to
    // answer and end, or the server's to report the child it was told to kill.
    enum class Phase { Starting, Running, Stopping } phase = Phase::Starting;
    Clock::time_point deadline = Clock::now() + kCompilerServerLimit;
    std::string why; // once Stopping
    const auto stop = [&](std::string reason) {
        ::shutdown(report.get(), SHUT_WR);
        why = std::move(reason);
        phase = Phase::Stopping;
        deadline = Clock::now() + kCompilerServerLimit;
    };

    std::string reply;
    // What the child may still do with its socket.
    enum class Talk { Reading, Writing, Over } talk = Talk::Reading;
    const auto tooLong = std::format("The shader compiler answered more than {} bytes.", kMaxCompilerReplyBytes);
    // Takes what has arrived of the reply; false when it passes its bound.
    const auto receive = [&] {
        char buffer[65536];
        for (;;) {
            const ssize_t n = ::recv(work.get(), buffer, sizeof buffer, MSG_DONTWAIT);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) return true;
            if (n <= 0) {
                talk = Talk::Over;
                return true;
            }
            if (reply.size() + std::size_t(n) > kMaxCompilerReplyBytes) return false;
            reply.append(buffer, std::size_t(n));
        }
    };

    for (;;) {
        const bool talking = talk != Talk::Over && phase != Phase::Stopping;
        pollfd events[] = {{report.get(), POLLIN, 0}, {talking ? work.get() : -1, short(talk == Talk::Reading ? POLLOUT : POLLIN), 0},
                           {given.get(), POLLIN, 0}};
        const int ready = ::poll(events, 3, remainingMs(deadline));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return broken("poll failed", errno);
        // The server kills the child as `report` closes.
        if (events[2].revents != 0) return std::unexpected(std::string(kGivenUp));
        if (ready == 0) {
            if (phase != Phase::Running) return GaveUp::Silent;
            stop(std::format("The shader compiler took longer than {} seconds.",
                             std::chrono::duration_cast<std::chrono::seconds>(kCompileTimeLimit).count()));
            continue;
        }
        if (events[0].revents != 0) {
            ProgramReport message{};
            const ssize_t n = ::recv(report.get(), &message, sizeof message, MSG_DONTWAIT);
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (n != ssize_t(sizeof message)) return n > 0 ? GaveUp::Wrong : GaveUp::Closed;
            switch (message.kind) {
            case ProgramReport::Kind::Started:
                if (phase != Phase::Starting) continue;
                phase = Phase::Running;
                deadline = Clock::now() + kCompileTimeLimit;
                continue;
            case ProgramReport::Kind::NotStarted:
                return broken("no process for the shader", message.value);
            case ProgramReport::Kind::Ended:
                if (phase == Phase::Stopping) return std::unexpected(std::move(why));
                // It is gone, so all it wrote is here.
                if (talk != Talk::Over && !receive()) return std::unexpected(tooLong);
                if (message.value == 0) return reply;
                return std::unexpected(std::format("The shader compiler {}.", endedHow(message.value)));
            }
            return GaveUp::Wrong;
        }
        if (events[1].revents == 0) continue;
        if (talk == Talk::Writing) {
            if (!receive()) stop(tooLong);
            continue;
        }
        const ssize_t n = ::send(work.get(), request.data(), request.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n >= 0) request.remove_prefix(std::size_t(n));
        // A child that stopped reading has died or refused the request; its end says which.
        if (n < 0 || request.empty()) {
            ::shutdown(work.get(), SHUT_WR);
            talk = Talk::Writing;
        }
    }
}

} // namespace

struct CompilerClient::Server {
    Server() = default;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    // Its children die with it.
    ~Server()
    {
        if (pid <= 0) return;
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
    }
    // Ends it, if it still runs, and gives why it ended in words that follow "it ". Any thread holding it
    // may ask: it stays this process's child, so its pid names no other, until the destructor reaps it.
    // The first to ask settles it for all, as the others see only what its SIGKILL did. `stop` ends the
    // wait for a server on its way out, which is then killed as one that is not.
    std::string end(GaveUp why, const std::stop_token& stop)
    {
        const std::lock_guard<std::mutex> lock(m_endMutex);
        if (m_end.empty()) m_end = endNow(why, stop);
        return m_end;
    }

    // Nothing while it starts; then, for good, whether it did, or why not in words that follow "it ".
    // Written under m_mutex; what is below is constant by then.
    std::optional<std::expected<void, std::string>> started;
    pid_t pid = -1;
    UniqueFd control;
    Sha256Digest identity{};

private:
    std::string endNow(GaveUp why, const std::stop_token& stop) const
    {
        // One whose socket closed is mostly still on its way out, and how it ends is the reason.
        if (why == GaveUp::Closed) {
            const UniqueFd process(int(::syscall(SYS_pidfd_open, pid, 0)));
            const Clock::time_point deadline = Clock::now() + kCompilerServerLimit;
            const StopEvent given(stop);
            pollfd events[] = {{process.get(), POLLIN, 0}, {given.get(), POLLIN, 0}};
            while (process && ::poll(events, 2, remainingMs(deadline)) < 0 && errno == EINTR) {
            }
        }
        // Read before our own SIGKILL, so that a signal seen here is another's.
        siginfo_t info{};
        while (::waitid(P_PID, id_t(pid), &info, WEXITED | WNOWAIT | WNOHANG) < 0 && errno == EINTR) {
        }
        const bool ended = info.si_pid == pid;
        ::kill(pid, SIGKILL);
        if (ended && why != GaveUp::Wrong) return endedHow(info.si_code == CLD_EXITED ? W_EXITCODE(info.si_status, 0) : info.si_status);
        switch (why) {
        case GaveUp::Silent:
            return std::format("does not answer within {} seconds", std::chrono::duration_cast<std::chrono::seconds>(kCompilerServerLimit).count());
        case GaveUp::NotReading: return "has stopped reading its socket";
        case GaveUp::Wrong: return "answers with a message of the wrong form";
        case GaveUp::Closed: break;
        }
        return "closes its socket without answering";
    }

    std::mutex m_endMutex;
    std::string m_end;
};

// One call of start() or run(): the server is not idle while any lasts.
class CompilerClient::Use {
public:
    explicit Use(CompilerClient& client) : m_client(client)
    {
        const std::lock_guard<std::mutex> lock(m_client.m_mutex);
        ++m_client.m_uses;
    }
    ~Use()
    {
        {
            const std::lock_guard<std::mutex> lock(m_client.m_mutex);
            --m_client.m_uses;
            m_client.m_lastUse = Clock::now();
        }
        m_client.m_changed.notify_all();
    }
    Use(const Use&) = delete;
    Use& operator=(const Use&) = delete;

private:
    CompilerClient& m_client;
};

CompilerClient::CompilerClient(std::filesystem::path compiler)
    : m_compiler(std::move(compiler)), m_keeper([this](std::stop_token stop) { keep(std::move(stop)); })
{
}

CompilerClient::~CompilerClient() = default;

Sha256Digest CompilerClient::identity() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_identity;
}

std::expected<void, std::string> CompilerClient::start(std::stop_token stop)
{
    // Here and in run(): outlives every reference to a server, so that an idle one is held by m_server alone.
    const Use use(*this);
    int failedStarts = 0;
    if (const auto server = started(failedStarts, stop); !server) return std::unexpected(server.error());
    return {};
}

std::expected<CompilerClient::Answer, std::string> CompilerClient::run(std::string_view request, std::stop_token stop)
{
    const Use use(*this);
    std::string how;
    // Counted apart from the answers, so that a server found dead leaves its replacement both its starts.
    int failedStarts = 0;
    for (int failedAnswers = 0; failedAnswers < 2; ++failedAnswers) {
        const auto server = started(failedStarts, stop);
        if (!server) return std::unexpected(server.error());
        auto reply = ask((*server)->control.get(), request, stop);
        if (const auto* failed = std::get_if<GaveUp>(&reply)) {
            // Which frees every other program waiting on it to do the same.
            how = (*server)->end(*failed, stop);
            drop(*server);
            continue;
        }
        auto& answer = std::get<0>(reply);
        if (!answer) return std::unexpected(std::move(answer.error()));
        return Answer{std::move(*answer), (*server)->identity};
    }
    return std::unexpected(std::format("The shader compiler {} failed twice, whatever the shader: it {}.", m_compiler.string(), how));
}

std::expected<std::shared_ptr<CompilerClient::Server>, std::string> CompilerClient::started(int& failedStarts,
                                                                                            const std::stop_token& stop)
{
    for (;;) {
        std::shared_ptr<Server> server = current(stop);
        if (!server) return std::unexpected(std::string(kGivenUp));
        if (*server->started) return server;
        drop(server);
        if (++failedStarts == 2) {
            return std::unexpected(std::format("The shader compiler {} failed to start twice: it {}.", m_compiler.string(), server->started->error()));
        }
    }
}

void CompilerClient::drop(const std::shared_ptr<Server>& server)
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (m_server == server) m_server.reset();
}

std::shared_ptr<CompilerClient::Server> CompilerClient::current(const std::stop_token& stop)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (!m_server) {
        m_server = std::make_shared<Server>();
        m_changed.notify_all();
    }
    const std::shared_ptr<Server> server = m_server;
    return m_changed.wait(lock, stop, [&] { return server->started.has_value(); }) ? server : nullptr;
}

std::expected<void, std::string> CompilerClient::launch(Server& server, const std::stop_token& stop) const
{
    const auto broken = [](std::string_view what, int error) {
        return std::unexpected(std::format("could not be started: {} ({})", what, manifest::systemError(error)));
    };
    UniqueFd theirs;
    if (!socketPair(SOCK_SEQPACKET, server.control, theirs)) return broken("no socket pair", errno);
    // dup2 onto itself would keep close-on-exec, and the server would start with no control socket.
    if (theirs.get() <= STDERR_FILENO) {
        theirs = UniqueFd(::fcntl(theirs.get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1));
        if (!theirs) return broken("no descriptor", errno);
    }

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    if (posix_spawn_file_actions_init(&actions) != 0) return broken("no spawn actions", ENOMEM);
    if (posix_spawnattr_init(&attributes) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return broken("no spawn attributes", ENOMEM);
    }
    sigset_t none;
    sigset_t all;
    sigemptyset(&none);
    sigfillset(&all);
    int setup = posix_spawn_file_actions_adddup2(&actions, theirs.get(), STDIN_FILENO);
    setup = setup ? setup : posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    setup = setup ? setup : posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    setup = setup ? setup : posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
    setup = setup ? setup : posix_spawn_file_actions_addchdir_np(&actions, "/");
    // The daemon blocks its stop signals for a sigwait thread; the server must not inherit that.
    setup = setup ? setup : posix_spawnattr_setsigmask(&attributes, &none);
    setup = setup ? setup : posix_spawnattr_setsigdefault(&attributes, &all);
    setup = setup ? setup : posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    if (setup == 0) {
        char name[] = "wallpaperx-shader-compiler";
        char* argv[] = {name, nullptr};
        char* envp[] = {nullptr};
        pid_t pid = -1;
        setup = posix_spawn(&pid, m_compiler.c_str(), &actions, &attributes, argv, envp);
        if (setup == 0) server.pid = pid;
    }
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    if (setup != 0) return broken("no process", setup);
    theirs.reset();

    const Clock::time_point deadline = Clock::now() + kCompilerServerLimit;
    const StopEvent given(stop);
    pollfd events[] = {{server.control.get(), POLLIN, 0}, {given.get(), POLLIN, 0}};
    int ready;
    while ((ready = ::poll(events, 2, remainingMs(deadline))) < 0 && errno == EINTR) {
    }
    if (ready < 0) return broken("poll failed", errno);
    if (events[1].revents != 0) return std::unexpected(std::string(kGivenUp));
    // One byte more than an identity, so that a longer message is not taken for one.
    char identity[sizeof(Sha256Digest) + 1];
    const ssize_t n = ready > 0 ? ::recv(server.control.get(), identity, sizeof identity, MSG_DONTWAIT) : -1;
    if (n != ssize_t(sizeof(Sha256Digest))) {
        return std::unexpected("gives no identity: it " + server.end(ready == 0 ? GaveUp::Silent : n > 0 ? GaveUp::Wrong : GaveUp::Closed, stop));
    }
    std::memcpy(server.identity.data(), identity, sizeof(Sha256Digest));
    return {};
}

void CompilerClient::keep(std::stop_token stop)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const auto unstarted = [this] { return m_server != nullptr && !m_server->started; };
    const auto idle = [this] { return m_server != nullptr && m_uses == 0; };
    while (m_changed.wait(lock, stop, [&] { return unstarted() || idle(); }) && !stop.stop_requested()) {
        if (unstarted()) {
            // Not replaced meanwhile: whoever asked for it waits for this.
            Server& server = *m_server;
            lock.unlock();
            std::expected<void, std::string> started;
            try {
                started = launch(server, stop);
            } catch (const std::bad_alloc&) {
                // Short enough to need no memory of its own.
                started = std::unexpected("had no memory");
            }
            lock.lock();
            if (started) m_identity = server.identity;
            server.started = std::move(started);
            m_changed.notify_all();
            continue;
        }
        const Clock::time_point end = m_lastUse + kCompilerIdleLimit;
        if (Clock::now() < end) {
            m_changed.wait_until(lock, stop, end, [&] { return !idle(); });
            continue;
        }
        std::shared_ptr<Server> ended = std::exchange(m_server, nullptr);
        lock.unlock();
        ended.reset();
        lock.lock();
    }
}

} // namespace wallpaperx::we
