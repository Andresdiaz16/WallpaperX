// SPDX-License-Identifier: GPL-3.0-or-later

// A shader compiler that does what a request tells it, for we_shader_test: production's server and
// child limits (compiler_server.cpp) around code that behaves as a shader which took its child over
// might. The request's fragment text is the order, a word and its argument:
//
//   echo TEXT      answers TEXT, its pid and how many orders this process has answered before
//   wait MS TEXT   works for MS milliseconds, then echo TEXT
//   attack PID     tries what a child must not be able to do, to PID, its server, where it takes a target;
//                  answers "name=errno" for each, 0 a success
//   crash, abort   dies of SIGSEGV, of SIGABRT
//   exit N         ends with status N and no answer
//   spin           never answers
//   held TEXT      never answers, or echo TEXT where the process was started with an argument
//   stop           stops itself with SIGSTOP
//   flood          answers more than the daemon takes

#include "daemon/we_compat/compiler_server.h"

#include <fcntl.h>
#include <linux/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>

// From the library beside this program, so that replacing the library changes the server's identity.
int standInLibraryNumber();

namespace {

using namespace wallpaperx::we;

bool startedWithArgument = false;

// Every signal is SIGCONT, which hurts nobody should it arrive. Two calls name no process there is: the kernel
// may itself refuse a sibling with EPERM (Yama), but answers ESRCH here unless the filter refuses the call first.
std::string attack(pid_t server)
{
    std::string out;
    const auto tried = [&](std::string_view name, auto attempt) {
        errno = 0;
        const long result = attempt();
        out += std::format("{}={} ", name, result < 0 ? errno : 0);
    };
    // A fork that works would run the rest twice, so the copy leaves at once.
    tried("fork", [] {
        const long pid = ::syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
        if (pid == 0) ::_exit(0);
        return pid;
    });
    tried("kill", [&] { return long(::kill(server, SIGCONT)); });
    tried("killgroup", [] { return long(::kill(0, SIGCONT)); });
    tried("tgkill", [&] { return ::syscall(SYS_tgkill, server, server, SIGCONT); });
    tried("ptrace", [&] { return ::ptrace(PTRACE_SEIZE, -1, nullptr, nullptr); });
    char byte = 0;
    iovec here{&byte, 1};
    iovec there{&out, 1};
    tried("readmemory", [&] { return ::process_vm_readv(-1, &here, 1, &there, 1, 0); });
    tried("pidfd", [&] { return ::syscall(SYS_pidfd_open, server, 0); });
    tried("open", [] { return long(::open("/proc/self/status", O_RDONLY)); });
    tried("socket", [] { return long(::socket(AF_UNIX, SOCK_STREAM, 0)); });
    tried("setsid", [] { return long(::setsid()); });
    tried("exec", [] { return ::syscall(SYS_execve, "/absent", nullptr, nullptr); });
    tried("outlive", [] { return long(::syscall(SYS_prctl, PR_SET_PDEATHSIG, 0, 0, 0, 0)); });
    tried("limits", [] { return ::syscall(SYS_prlimit64, 0, 9, nullptr, nullptr); });
    int descriptors = 0;
    for (int fd = 3; fd < 1024; ++fd) {
        if (::recv(fd, &byte, 1, MSG_DONTWAIT) >= 0 || errno != EBADF) ++descriptors;
    }
    return out + std::format("descriptors={}", descriptors);
}

std::string answer(std::string_view request)
{
    static int answered = 0;
    const auto input = decodeInput(request);
    if (!input) return "E" + input.error();
    const std::string_view order = input->fragment.bytes;
    const std::string_view word = order.substr(0, order.find(' '));
    const std::string argument(word.size() < order.size() ? order.substr(word.size() + 1) : "");
    const auto echo = [](std::string_view text) { return std::format("E{} pid={} before={}", text, ::getpid(), answered++); };
    if (word == "echo" || (word == "held" && startedWithArgument)) return echo(argument);
    if (word == "wait") {
        std::size_t used = 0;
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::stoi(argument, &used));
        while (std::chrono::steady_clock::now() < end) {
        }
        return echo(std::string_view(argument).substr(used + 1));
    }
    if (word == "attack") return "E" + attack(std::stoi(argument));
    if (word == "crash") *static_cast<volatile int*>(nullptr) = 1;
    if (word == "abort") std::abort();
    if (word == "exit") ::_exit(std::stoi(argument));
    if (word == "spin" || word == "held") {
        for (volatile bool on = true; on;) {
        }
    }
    if (word == "stop") ::syscall(SYS_tgkill, ::getpid(), ::gettid(), SIGSTOP);
    if (word == "flood") return std::string(kMaxCompilerReplyBytes + 1, 'E');
    return "Eno such order";
}

// A file "stuck" beside this program holds the server here for good, once it has made "held" beside it.
bool prepare()
{
    char self[4096];
    const ssize_t n = ::readlink("/proc/self/exe", self, sizeof self);
    const std::string program(self, n > 0 ? std::size_t(n) : 0);
    const std::string here = program.substr(0, program.rfind('/') + 1);
    while (::access((here + "stuck").c_str(), F_OK) == 0) {
        ::close(::open((here + "held").c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600));
        ::pause();
    }
    return standInLibraryNumber() != 0;
}

} // namespace

// Read by a sanitizer, in a build with one: its own handler would turn the crash ordered here into another end.
extern "C" const char* __asan_default_options() { return "handle_segv=0"; }
extern "C" const char* __tsan_default_options() { return "handle_segv=0"; }

int main(int argc, char**)
{
    startedWithArgument = argc > 1;
    return int(serveCompiler({"stand-in", prepare, answer}));
}
