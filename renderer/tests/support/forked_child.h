// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Fork-side scaffolding shared by the two test binaries in this repo that fork children:
//
//   renderer/tests/device_affinity_probe.cpp   -- one child per guarded call site
//   backend/tests/daemon_system_test.cpp       -- the daemon binary, and a nested bus
//
// It lives in the renderer tree because PLAN.md's dependency direction is one-way
// (wallpaperx-renderer is linked into wallpaperx-backend, never the reverse): a renderer
// probe may not include a backend header, while backend/tests already has renderer/tests
// on its include path. Same reasoning as support/validation_grade.h next door.
//
// Nothing here knows what a daemon, a Device or a bus is. A helper that needed any of
// them could not be shared, and would drag the dependency the wrong way.

#include <fstream>
#include <optional>
#include <string>

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

namespace wallpaperx::testing {

// Called in the child immediately after fork(): asks the kernel to SIGKILL this process
// when the thread that forked it dies. Both calls are async-signal-safe, which is all
// that may run between fork() and exec().
//
// The backstop destructors cannot be: a parent killed by SIGABRT -- an assertion inside a
// library, a sanitizer report, std::terminate -- unwinds nothing, so no destructor reaps
// anything and the child is inherited by init still holding whatever it holds (a bus name,
// a port, a GPU device).
//
// PR_SET_PDEATHSIG is per *thread*: the signal arrives when the forking thread exits, not
// when its process does. Every fork in this repo happens on the main thread, whose death
// ends the process, so the two coincide. A fork moved onto a worker thread would silently
// weaken this to "when that worker finishes".
//
// `parentBeforeFork` closes the race the prctl alone leaves: the parent may already have
// died between fork() and here, in which case the signal is never sent because the death
// preceded the request. A changed parent id is that case, and the child must not survive
// it either.
//
// Both halves are verified out of suite, because a check that runs inside a process cannot
// report on what outlived it, and the in-suite apparatus that tried was retired for grading
// the property green with nothing ever orphaned.
// CONTROL (the prctl): a scratch parent forks a child that arms itself, signals through a
//       pipe that it is armed, and sleeps; the parent then aborts. With the prctl deleted
//       the child was still running a second later with ppid 1197; with it in place there
//       was no such process. The pipe handshake is load-bearing -- without it the parent's
//       abort wins the race and the getppid line below exits the child, which looks exactly
//       like the prctl working. Reverted.
// CONTROL (the getppid recheck; the window is microseconds wide, so no check of any kind
//       reaches it unaided): a 200 ms sleep injected above the prctl and no handshake, so
//       the parent is always dead first. With the recheck deleted the child survived with
//       ppid 1197; with it in place there was no survivor. Reverted.
inline bool armAgainstParentDeath(pid_t parentBeforeFork) {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) return false;
    return getppid() == parentBeforeFork;
}

// Stops a crash in this child from reaching the host's core collector, which on a desktop
// starts a crash reporter in the user's session.
//
// A core limit of exactly 1 byte, never 0: with a piped /proc/sys/kernel/core_pattern the
// kernel runs the collector at every limit except 1, 0 included, and gives up the dump only
// at 1 ("RLIMIT_CORE is set to 1, aborting core"). With a file pattern 1 byte stores nothing
// either. Hard as well as soft, so nothing started from here can raise it.
//
// Both mechanisms, because each covers a child the other cannot. execve RESETS
// PR_SET_DUMPABLE and does NOT reset RLIMIT_CORE, so a child that goes on to exec is
// covered by the limit alone; a child that crashes where it stands is covered by either.
//
// False when the limit could not be made 1, which is the case of an inherited hard limit
// of 0: it cannot be raised. The process is non-dumpable all the same, so a caller that
// crashes where it stands may ignore the answer; one that execs may not (execChildOrDie).
//
// It suppresses the dump only: the child still raises its signal, waitpid still reports
// WIFSIGNALED with it, and a stderr redirected before this call still reaches the parent.
//
// Every test process that crashes on purpose calls this first, not only forked children: the
// daemon the wedge shim faults (backend/tests/wedge_shim.cpp) and the app's namespace children
// (app/tests/wpx_fixtures.h) were exec'd, so only a call made after their exec makes them
// non-dumpable. Async-signal-safe: two system calls.
inline bool suppressCoreDump() {
    const rlimit oneByte{1, 1};
    const bool limited = setrlimit(RLIMIT_CORE, &oneByte) == 0;
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    return limited;
}

// coreGoesToAProgram() for the window between fork() and exec(): system calls only. True when
// the pattern cannot be read, so that not knowing counts as a collector being there.
inline bool coreMayGoToAProgram() {
    const int fd = open("/proc/sys/kernel/core_pattern", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return true;
    char first = '|';
    const ssize_t got = read(fd, &first, 1);
    close(fd);
    return got != 1 || first == '|';
}

// Whether this host's kernel hands a core to a program (core_pattern starts with '|') rather than
// writing a file; nullopt when /proc/sys/kernel/core_pattern cannot be read. Only on a pipe does
// WCOREDUMP say whether a crash was handed over: with a file pattern, the inherited RLIMIT_CORE
// of 1 byte alone already stops the dump, so the bit is clear either way.
inline std::optional<bool> coreGoesToAProgram() {
    std::ifstream pattern("/proc/sys/kernel/core_pattern");
    std::string text;
    if (!std::getline(pattern, text)) return std::nullopt;
    return !text.empty() && text.front() == '|';
}

// The codes a child exits with when it dies before the program it was meant to run has
// started. 126 and 127 are the shell's own meanings ("found but could not be executed",
// "not found"); 125 sits below them and no program this harness execs uses any of the
// three.
//
// 126 is not produced here: the dup2 that earns it has to happen at the fork site, before
// this call. It is named here anyway so both halves of the preamble are one list -- a
// grading site that handles one code and not the others reads the unhandled one as a
// verdict on a program that never ran.
//
// Only for children that exec. A fork site whose child runs in-process is free to choose
// its own codes, and 125 already means something else in one of them.
// 123, not 124: renderer/tests/device_affinity_probe.cpp already spends 124 on a meaning of
// its own, and one number with two meanings across the two harnesses is how a grading site
// comes to name the wrong cause. 122 sits below it for the same reason.
constexpr int kChildCoreLimitFailedExit = 121;
constexpr int kChildRlimitFailedExit = 122;
constexpr int kChildChdirFailedExit = 123;
constexpr int kChildArmFailedExit = 125;
constexpr int kChildDup2FailedExit = 126;
constexpr int kChildExecFailedExit = 127;

// Which of the three `exitCode` is, or nullptr when the exec'd program chose it itself.
//
// Says nothing about what the child was going to run: this header is shared with probes
// that know nothing of a daemon or a bus, and a sentence naming either could not live here.
inline const char* forkPreambleFault(int exitCode) {
    switch (exitCode) {
        case kChildCoreLimitFailedExit:
            return "the forked child could not set its core limit to 1 byte (the inherited hard limit is 0) on a host "
                   "whose core_pattern runs a program, so it ran nothing: a crash in it would reach the host's crash "
                   "collector";
        case kChildRlimitFailedExit:
            return "the forked child could not apply the resource limit it was given (setrlimit failed)";
        case kChildChdirFailedExit:
            return "the forked child could not enter the working directory it was given (chdir failed)";
        case kChildArmFailedExit:
            return "the forked child could not arm itself against its parent's death (PR_SET_PDEATHSIG refused, or "
                   "the parent was already gone)";
        case kChildDup2FailedExit:
            return "the forked child could not redirect its output onto this harness's capture pipe (dup2 failed)";
        case kChildExecFailedExit:
            return "the forked child could not execute the binary it was given (execve failed, or its loader did)";
        default:
            return nullptr;
    }
}

// Arms the child and execs `binary`, or exits with a code no real outcome uses.
//
// The suppression is here rather than at each fork site, so no site can forget it: every
// process this harness execs is one it kills, or breaks on purpose in a control run, and a
// crash handed to the host's collector reaches the user's desktop. Only the limit survives
// into the exec'd program, so where it could not be set to 1 and a collector program may be
// there, nothing is exec'd: the run reports a harness fault instead of starting a process
// whose crash it cannot contain. With a file pattern the inherited 0 stores nothing and
// runs nothing, so the exec goes ahead.
[[noreturn]] inline void execChildOrDie(pid_t parentBeforeFork, const char* binary, char* const argv[],
                                        char* const envp[]) {
    if (!armAgainstParentDeath(parentBeforeFork)) _exit(kChildArmFailedExit);
    if (!suppressCoreDump() && coreMayGoToAProgram()) _exit(kChildCoreLimitFailedExit);
    if (envp != nullptr) {
        execve(binary, argv, envp);
    } else {
        execv(binary, argv);
    }
    _exit(kChildExecFailedExit);  // only reached if the exec failed
}

}  // namespace wallpaperx::testing
