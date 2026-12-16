// SPDX-License-Identifier: GPL-3.0-or-later

#include "confinement.h"

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <vector>

namespace wallpaperx::we {

namespace {

#if defined(__x86_64__)
constexpr std::uint32_t kArchitecture = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr std::uint32_t kArchitecture = AUDIT_ARCH_AARCH64;
#else
#error "name this processor's AUDIT_ARCH_ value, and check that the calls allowed below suffice on it"
#endif

// AddressSanitizer and ThreadSanitizer reserve terabytes of address space before main(), so no limit on it
// can hold. Asked of the C++ compiler, so that no build option can take the limit from another build.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif

} // namespace

bool limitResource(int resource, rlim_t value)
{
    rlimit held{};
    if (::getrlimit(resource, &held) != 0) return false;
    const rlim_t most = std::min(held.rlim_max, value);
    const rlimit both{most, most};
    return ::setrlimit(resource, &both) == 0;
}

bool limitProcess(rlim_t addressBytes)
{
    // A core limit of exactly 1 byte, not 0: 0 still hands a crash to a core_pattern pipe.
    return ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && limitResource(RLIMIT_CORE, 1) && limitResource(RLIMIT_FSIZE, 0) &&
           (kSanitized || limitResource(RLIMIT_AS, addressBytes));
}

bool allowOnlyComputing(std::span<const std::uint32_t> also)
{
    constexpr std::uint32_t allowed[] = {
        __NR_read,   __NR_write, __NR_writev, __NR_recvfrom,  __NR_sendto,        __NR_brk,           __NR_mmap,
        __NR_munmap, __NR_mremap, __NR_madvise, __NR_futex,   __NR_getrandom,     __NR_clock_gettime, __NR_getpid,
        __NR_gettid, __NR_exit,  __NR_exit_group, __NR_rt_sigprocmask, __NR_rt_sigreturn, __NR_restart_syscall,
    };
    constexpr auto load = [](std::size_t at) { return sock_filter(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, std::uint32_t(at))); };
    // Runs the next instruction when the loaded value is `value`, else skips `over`.
    constexpr auto when = [](std::uint32_t value, std::uint8_t over) { return sock_filter(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, value, 0, over)); };
    constexpr auto give = [](std::uint32_t action) { return sock_filter(BPF_STMT(BPF_RET | BPF_K, action)); };
    std::vector<sock_filter> filter{
        load(offsetof(seccomp_data, arch)),
        sock_filter(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kArchitecture, 1, 0)),
        give(SECCOMP_RET_KILL_PROCESS),
        load(offsetof(seccomp_data, nr)),
    };
    const auto allow = [&](std::uint32_t call) {
        filter.push_back(when(call, 1));
        filter.push_back(give(SECCOMP_RET_ALLOW));
    };
    for (const std::uint32_t call : allowed) allow(call);
    for (const std::uint32_t call : also) allow(call);
    // AddressSanitizer asks for the signal stack at every throw and at _exit(), and ends the process if it cannot.
    if (kSanitized) allow(__NR_sigaltstack);
    // abort() signals its own process, so that a crash is reported as the signal it is.
    filter.push_back(when(__NR_tgkill, 3));
    filter.push_back(load(offsetof(seccomp_data, args[0])));
    filter.push_back(when(std::uint32_t(::getpid()), 1));
    filter.push_back(give(SECCOMP_RET_ALLOW));
    filter.push_back(give(SECCOMP_RET_ERRNO | EPERM));
    const sock_fprog program{static_cast<unsigned short>(filter.size()), filter.data()};
    return ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}

bool sendAll(std::string_view bytes)
{
    while (!bytes.empty()) {
        const ssize_t n = ::send(STDIN_FILENO, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes.remove_prefix(std::size_t(n));
    }
    return true;
}

} // namespace wallpaperx::we
