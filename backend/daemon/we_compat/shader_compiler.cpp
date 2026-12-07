// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_compiler.h"

#include "daemon/log_escape.h"
#include "system_error.h"
#include "unique_fd.h"
#include "wallpaper_manifest.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <deque>
#include <format>
#include <set>
#include <utility>

namespace wallpaperx::we {

namespace {

using Clock = std::chrono::steady_clock;

std::unexpected<CompileFailure> failure(CompileFailure::Kind kind, std::string reason)
{
    return std::unexpected(CompileFailure{kind, std::move(reason)});
}

// The names of the `#include "name"` lines in `text`.
std::vector<std::string> includeNames(std::string_view text)
{
    std::vector<std::string> out;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
        const auto skip = [&] {
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        };
        skip();
        if (!line.starts_with('#')) continue;
        line.remove_prefix(1);
        skip();
        if (!line.starts_with("include")) continue;
        line.remove_prefix(7);
        skip();
        if (!line.starts_with('"')) continue;
        const std::size_t close = line.find('"', 1);
        if (close == std::string_view::npos || close == 1) continue;
        out.emplace_back(line.substr(1, close - 1));
    }
    return out;
}

int pidfdOpen(pid_t pid) { return int(::syscall(SYS_pidfd_open, pid, 0)); }

int remainingMs(Clock::time_point deadline)
{
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return int(std::max<long long>(left, 0));
}

class Child {
public:
    ~Child()
    {
        if (m_pid <= 0) return;
        ::kill(m_pid, SIGKILL);
        int status = 0;
        while (::waitpid(m_pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    pid_t m_pid = -1;
};

} // namespace

std::expected<ProgramInput, CompileFailure> gatherProgramInput(const SceneFiles& files, const ProgramRequest& request)
{
    using Kind = CompileFailure::Kind;
    if (request.shader.empty() || request.shader.size() > kMaxPackageNameBytes) {
        return failure(Kind::Source, "A material pass names no shader, or one too long to be a file name.");
    }
    ProgramInput input;
    input.request = request;
    std::size_t total = 0;
    for (auto [stage, file] : {std::pair{ShaderStage::Vertex, &input.vertex}, std::pair{ShaderStage::Fragment, &input.fragment}}) {
        file->name = shaderFile(request.shader, stage);
        auto read = files.read(file->name, kMaxShaderFileBytes);
        if (!read) return failure(Kind::Source, std::move(read.error().reason));
        file->bytes = std::move(read->bytes);
        total += file->bytes.size();
    }
    std::deque<std::pair<std::string, std::size_t>> queue;
    std::set<std::string> seen;
    for (const ProgramInput::File* file : {&input.vertex, &input.fragment}) {
        for (auto& name : includeNames(file->bytes)) queue.emplace_back(std::move(name), 1);
    }
    while (!queue.empty()) {
        auto [name, depth] = std::move(queue.front());
        queue.pop_front();
        if (!seen.insert(name).second) continue;
        if (seen.size() > kMaxIncludeFiles) {
            return failure(Kind::Source, std::format("The shader {} names more than {} include files.",
                                                     sanitizeForLog(request.shader, 256), kMaxIncludeFiles));
        }
        if (name.size() > kMaxPackageNameBytes) {
            return failure(Kind::Source, std::format("The shader {} includes a file whose name is too long to be one.",
                                                     sanitizeForLog(request.shader, 256)));
        }
        if (depth > kMaxIncludeDepth) {
            input.unavailable[name] = std::format("includes nest deeper than {}", kMaxIncludeDepth);
            continue;
        }
        auto read = files.read(includeFile(name), kMaxShaderFileBytes);
        if (!read) {
            input.unavailable[name] = read.error().reason;
            continue;
        }
        total += read->bytes.size();
        if (total > kMaxProgramSourceBytes) {
            return failure(Kind::Source, std::format("The shader {} and its include files hold more than {} bytes.",
                                                     sanitizeForLog(request.shader, 256), kMaxProgramSourceBytes));
        }
        for (auto& inner : includeNames(read->bytes)) queue.emplace_back(std::move(inner), depth + 1);
        input.includes.push_back({std::move(name), std::move(read->bytes)});
    }
    std::sort(input.includes.begin(), input.includes.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    return input;
}

std::expected<ShaderCompiler, std::string> ShaderCompiler::create(std::filesystem::path compiler, std::optional<ShaderCache> cache)
{
    ShaderCompiler made(std::move(compiler), {}, std::move(cache));
    const auto identity = made.run({}, Mode::Identify);
    if (!identity) {
        return std::unexpected(std::format("The shader compiler {} cannot be identified: {}", made.m_compiler.string(),
                                           identity.error().reason));
    }
    if (identity->size() != made.m_identity.size()) {
        return std::unexpected(std::format("The shader compiler {} gives no identity.", made.m_compiler.string()));
    }
    std::memcpy(made.m_identity.data(), identity->data(), identity->size());
    return made;
}

std::expected<Program, CompileFailure> ShaderCompiler::compile(const SceneFiles& files, const ProgramRequest& request) const
{
    auto input = gatherProgramInput(files, request);
    if (!input) return std::unexpected(std::move(input.error()));
    return compile(*input);
}

std::expected<Program, CompileFailure> ShaderCompiler::compile(const ProgramInput& input) const
{
    using Kind = CompileFailure::Kind;
    const std::string shown = sanitizeForLog(input.request.shader, 256);
    const std::string request = encodeInput(input);
    // What the compiler process would refuse, refused here by the same measure before one is started.
    if (request.size() > kMaxCompilerRequestBytes) {
        return failure(Kind::Source, std::format("The shader {} needs a compiler request of more than {} bytes.", shown,
                                                 kMaxCompilerRequestBytes));
    }
    if (const auto decoded = decodeInput(request); !decoded) {
        return failure(Kind::Source, std::format("The shader {} cannot be given to the compiler: {}", shown, decoded.error()));
    }
    Sha256 hash;
    hash.update(std::string_view(reinterpret_cast<const char*>(m_identity.data()), m_identity.size()));
    hash.update(inputIdentity(input));
    const Sha256Digest key = hash.finish();
    // Only an answer the request alone decides is cached: a program, or the shader refused. A crash,
    // a time-out or the process's own allocation failing may be the machine's, and comes with no answer.
    const auto cacheable = [](const std::expected<Program, CompileFailure>& result) {
        return result || result.error().kind == Kind::Shader;
    };
    const auto answer = [&](std::string_view reply) -> std::expected<Program, CompileFailure> {
        if (reply.starts_with('E')) return failure(Kind::Shader, sanitizeForLog(reply.substr(1), 4096, LogFraming::Bare));
        auto program = reply.starts_with('P') ? decodeProgram(reply.substr(1)) : std::unexpected(std::string("It is not an answer."));
        if (!program) {
            return failure(Kind::Compiler, std::format("The shader compiler's answer for {} is unreadable: {}", shown, program.error()));
        }
        return std::move(*program);
    };
    if (m_cache) {
        if (const auto cached = m_cache->load(key)) {
            auto result = answer(*cached);
            if (cacheable(result)) return result;
        }
    }
    auto reply = run(request, Mode::Compile);
    if (!reply) return std::unexpected(std::move(reply.error()));
    auto result = answer(*reply);
    if (m_cache && cacheable(result)) m_cache->store(key, *reply);
    return result;
}

std::expected<std::string, CompileFailure> ShaderCompiler::run(std::string_view request, Mode mode) const
{
    using Kind = CompileFailure::Kind;
    const auto broken = [](std::string_view what, int error) {
        return failure(Kind::Compiler, std::format("The shader compiler could not be run: {} ({}).", what, manifest::systemError(error)));
    };
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) return broken("no socket pair", errno);
    const UniqueFd ours(pair[0]);
    UniqueFd theirs(pair[1]);
    // dup2 onto itself would keep close-on-exec, and the child would start with no request.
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
    // The daemon blocks its stop signals for a sigwait thread; the child must not inherit that.
    setup = setup ? setup : posix_spawnattr_setsigmask(&attributes, &none);
    setup = setup ? setup : posix_spawnattr_setsigdefault(&attributes, &all);
    setup = setup ? setup : posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    Child child;
    if (setup == 0) {
        char name[] = "wallpaperx-shader-compiler";
        std::string identify(kIdentifyArgument);
        char* argv[] = {name, mode == Mode::Identify ? identify.data() : nullptr, nullptr};
        char* envp[] = {nullptr};
        setup = posix_spawn(&child.m_pid, m_compiler.c_str(), &actions, &attributes, argv, envp);
        if (setup != 0) child.m_pid = -1;
    }
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    if (setup != 0) return broken(m_compiler.string(), setup);
    theirs.reset();
    const UniqueFd exited(pidfdOpen(child.m_pid));
    if (!exited) return broken("no process descriptor", errno);

    const Clock::time_point deadline = Clock::now() + kCompileTimeLimit;
    const auto timedOut = [&] {
        return failure(Kind::Compiler, std::format("The shader compiler took longer than {} seconds.",
                                                   std::chrono::duration_cast<std::chrono::seconds>(kCompileTimeLimit).count()));
    };
    std::string_view unsent = request;
    std::string reply;
    bool sending = true;
    bool replying = true;
    while (replying) {
        pollfd fd{ours.get(), short(sending ? POLLOUT : POLLIN), 0};
        const int ready = ::poll(&fd, 1, remainingMs(deadline));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return broken("poll failed", errno);
        if (ready == 0) return timedOut();
        if (sending) {
            const ssize_t n = ::send(ours.get(), unsent.data(), unsent.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            // A child that stopped reading has died or refused the request; its exit says which.
            if (n < 0) {
                sending = false;
                replying = false;
                break;
            }
            unsent.remove_prefix(std::size_t(n));
            if (unsent.empty()) {
                ::shutdown(ours.get(), SHUT_WR);
                sending = false;
            }
            continue;
        }
        char buffer[65536];
        const ssize_t n = ::recv(ours.get(), buffer, sizeof buffer, MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) break;
        if (reply.size() + std::size_t(n) > kMaxCompilerReplyBytes) {
            return failure(Kind::Compiler, std::format("The shader compiler answered more than {} bytes.", kMaxCompilerReplyBytes));
        }
        reply.append(buffer, std::size_t(n));
    }
    for (;;) {
        pollfd fd{exited.get(), POLLIN, 0};
        const int ready = ::poll(&fd, 1, remainingMs(deadline));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return broken("poll failed", errno);
        if (ready == 0) return timedOut();
        break;
    }
    int status = 0;
    pid_t waited;
    while ((waited = ::waitpid(child.m_pid, &status, 0)) < 0 && errno == EINTR) {
    }
    child.m_pid = -1;
    if (waited < 0) return broken("its exit was lost", errno);
    if (WIFSIGNALED(status)) {
        return failure(Kind::Compiler, std::format("The shader compiler stopped on signal {} ({}): it crashed, or passed its "
                                                   "memory or processor-time limit.",
                                                   WTERMSIG(status), sigabbrev_np(WTERMSIG(status)) ? sigabbrev_np(WTERMSIG(status)) : "?"));
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == kCompilerOutOfMemoryStatus) {
        return failure(Kind::Compiler, std::format("The shader compiler ran out of its {} MiB of memory.", kCompilerMemoryBytes >> 20));
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return failure(Kind::Compiler, std::format("The shader compiler failed with exit status {}.", WEXITSTATUS(status)));
    }
    return reply;
}

} // namespace wallpaperx::we
