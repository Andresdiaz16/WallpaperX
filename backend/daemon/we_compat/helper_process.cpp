// SPDX-License-Identifier: GPL-3.0-or-later

#include "helper_process.h"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <format>
#include <utility>
#include <vector>

namespace wallpaperx::we {

bool socketPair(int type, UniqueFd& ours, UniqueFd& theirs)
{
    int pair[2];
    if (::socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, pair) != 0) return false;
    ours = UniqueFd(pair[0]);
    theirs = UniqueFd(pair[1]);
    return true;
}

std::expected<pid_t, HelperFailure> startHelper(const std::filesystem::path& program, UniqueFd input, UniqueFd output,
                                                std::span<std::string> environment)
{
    const auto broken = [](std::string_view what, int error) { return std::unexpected(HelperFailure{what, error}); };
    // dup2 onto itself would keep close-on-exec, and the helper would start without it.
    for (UniqueFd* fd : {&input, &output}) {
        if (!*fd || fd->get() > STDERR_FILENO) continue;
        *fd = UniqueFd(::fcntl(fd->get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1));
        if (!*fd) return broken("no descriptor", errno);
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
    int setup = posix_spawn_file_actions_adddup2(&actions, input.get(), STDIN_FILENO);
    if (setup == 0) {
        setup = output ? posix_spawn_file_actions_adddup2(&actions, output.get(), STDOUT_FILENO)
                       : posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    }
    setup = setup ? setup : posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    setup = setup ? setup : posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
    setup = setup ? setup : posix_spawn_file_actions_addchdir_np(&actions, "/");
    // The daemon blocks its stop signals for a sigwait thread; the helper must not inherit that.
    setup = setup ? setup : posix_spawnattr_setsigmask(&attributes, &none);
    setup = setup ? setup : posix_spawnattr_setsigdefault(&attributes, &all);
    setup = setup ? setup : posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    pid_t pid = -1;
    if (setup == 0) {
        std::string name = program.filename().string();
        char* argv[] = {name.data(), nullptr};
        std::vector<char*> envp;
        for (std::string& variable : environment) envp.push_back(variable.data());
        envp.push_back(nullptr);
        setup = posix_spawn(&pid, program.c_str(), &actions, &attributes, argv, envp.data());
    }
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    if (setup != 0) return broken("no process", setup);
    return pid;
}

int endHelper(pid_t pid) noexcept
{
    int status = 0;
    ::kill(pid, SIGKILL);
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return status;
}

std::string stoppedOnSignal(int signal)
{
    const char* name = sigabbrev_np(signal);
    return std::format("stopped on signal {} ({})", signal, name ? name : "?");
}

} // namespace wallpaperx::we
