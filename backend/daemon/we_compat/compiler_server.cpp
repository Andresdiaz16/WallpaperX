// SPDX-License-Identifier: GPL-2.0-or-later

#include "compiler_server.h"

#include "confinement.h"
#include "sha256.h"
#include "unique_fd.h"

#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <new>
#include <optional>
#include <utility>
#include <vector>

namespace wallpaperx::we {

namespace {

// ---- which code answers ----------------------------------------------------------------------------

struct Library {
    // Without its folder.
    std::string name;
    std::string path;
    // The linker's hash of what it linked; empty when the library carries none.
    std::string buildId;
};

std::string buildIdIn(const char* at, std::size_t left, std::size_t alignment)
{
    const auto rounded = [alignment](std::size_t n) { return (n + alignment - 1) / alignment * alignment; };
    ElfW(Nhdr) note;
    while (left >= sizeof note) {
        std::memcpy(&note, at, sizeof note);
        const std::size_t value = rounded(sizeof note + note.n_namesz);
        const std::size_t end = value + note.n_descsz;
        if (end > left) break;
        if (note.n_type == NT_GNU_BUILD_ID && std::string_view(at + sizeof note, note.n_namesz) == std::string_view(ELF_NOTE_GNU, sizeof ELF_NOTE_GNU)) {
            return std::string(at + value, note.n_descsz);
        }
        const std::size_t next = std::min(rounded(end), left);
        at += next;
        left -= next;
    }
    return {};
}

// Every library in this process, by name.
std::vector<Library> libraries()
{
    std::vector<Library> found;
    ::dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* data) {
            // The executable is listed unnamed, and the kernel's vDSO by a name that is not a path.
            const std::string_view path = info->dlpi_name != nullptr ? info->dlpi_name : "";
            if (!path.starts_with('/')) return 0;
            Library library{std::string(path.substr(path.rfind('/') + 1)), std::string(path), {}};
            for (int i = 0; i < info->dlpi_phnum && library.buildId.empty(); ++i) {
                const auto& segment = info->dlpi_phdr[i];
                if (segment.p_type != PT_NOTE) continue;
                library.buildId = buildIdIn(reinterpret_cast<const char*>(info->dlpi_addr + segment.p_vaddr), segment.p_memsz,
                                            segment.p_align == 8 ? 8 : 4);
            }
            static_cast<std::vector<Library>*>(data)->push_back(std::move(library));
            return 0;
        },
        &found);
    std::ranges::sort(found, {}, &Library::name);
    return found;
}

std::optional<Sha256Digest> fileDigest(const std::string& path)
{
    const UniqueFd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY));
    if (!fd) return std::nullopt;
    Sha256 hash;
    char buffer[65536];
    for (;;) {
        const ssize_t n = ::read(fd.get(), buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return std::nullopt;
        if (n == 0) return hash.finish();
        hash.update(std::string_view(buffer, std::size_t(n)));
    }
}

// Our own code (translation_digest.cmake) and every library in this process. Not where any of them is,
// nor this executable's bytes, which differ between two builds of one source.
std::optional<Sha256Digest> identity(std::string_view codeDigest)
{
    Sha256 hash;
    hash.update(codeDigest);
    for (const Library& library : libraries()) {
        hash.update(library.name);
        hash.update(std::string_view("\0", 1));
        if (!library.buildId.empty()) {
            hash.update(view(sha256(library.buildId)));
            continue;
        }
        const auto digest = fileDigest(library.path);
        if (!digest) return std::nullopt;
        hash.update(view(*digest));
    }
    return hash.finish();
}

// ---- the child -------------------------------------------------------------------------------------

CompilerExit answerWork(const CompilerWork& work)
{
    std::string request;
    char buffer[65536];
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return CompilerExit::SocketFailed;
        if (n == 0) break;
        if (request.size() + std::size_t(n) > kMaxCompilerRequestBytes) return CompilerExit::SocketFailed;
        request.append(buffer, std::size_t(n));
    }
    return sendAll(work.answer(request)) ? CompilerExit::Done : CompilerExit::SocketFailed;
}

// The child's whole life: gives up everything the server holds, and is limited, before it reads a byte.
// The server's own limits are its too, its processor time counting from nothing.
CompilerExit runChild(const CompilerWork& work, int socket, pid_t server) noexcept
{
    // Never outlives the server. One orphaned before this line has another parent already.
    if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != server) return CompilerExit::NotConfined;
    // Its socket takes the control socket's place; the rest is every other program's.
    if (::dup2(socket, STDIN_FILENO) != STDIN_FILENO || ::close_range(STDERR_FILENO + 1, ~0u, 0) != 0) return CompilerExit::NotConfined;
    if (!limitResource(RLIMIT_NOFILE, 16)) return CompilerExit::NotConfined;
    try {
        return allowOnlyComputing() ? answerWork(work) : CompilerExit::NotConfined;
    } catch (const std::bad_alloc&) {
        return CompilerExit::OutOfMemory;
    }
}

// ---- the server -----------------------------------------------------------------------------------

struct Sockets {
    UniqueFd work;
    UniqueFd report;
};

struct Child {
    pid_t pid;
    // Readable once it has exited.
    UniqueFd exited;
    UniqueFd report;
    // Its report's closing by the daemon has been acted on; its exit is still to come.
    bool killed = false;
};

void tell(const UniqueFd& report, ProgramReport::Kind kind, int value)
{
    const ProgramReport message{kind, value};
    // Nobody left to hear it is no error.
    (void)::send(report.get(), &message, sizeof message, MSG_NOSIGNAL | MSG_DONTWAIT);
}

int reap(pid_t pid)
{
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return status;
}

// Nothing once the daemon's side is closed. Sockets missing from a message are -1.
std::optional<Sockets> receive()
{
    char byte = 0;
    iovec io{&byte, 1};
    int held[2] = {-1, -1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof held)]{};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof control;
    ssize_t n;
    while ((n = ::recvmsg(STDIN_FILENO, &message, MSG_CMSG_CLOEXEC)) < 0 && errno == EINTR) {
    }
    if (n <= 0) return std::nullopt;
    for (const cmsghdr* header = CMSG_FIRSTHDR(&message); header != nullptr; header = CMSG_NXTHDR(&message, const_cast<cmsghdr*>(header))) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) continue;
        std::memcpy(held, CMSG_DATA(header), std::min(sizeof held, std::size_t(header->cmsg_len - CMSG_LEN(0))));
    }
    return Sockets{UniqueFd(held[0]), UniqueFd(held[1])};
}

// A child for `sockets`, or a report of why there is none.
std::optional<Child> start(const CompilerWork& work, Sockets sockets)
{
    using Kind = ProgramReport::Kind;
    const pid_t server = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) ::_exit(int(runChild(work, sockets.work.get(), server)));
    if (pid < 0) {
        tell(sockets.report, Kind::NotStarted, errno);
        return std::nullopt;
    }
    UniqueFd exited(int(::syscall(SYS_pidfd_open, pid, 0)));
    if (!exited) {
        const int error = errno;
        ::kill(pid, SIGKILL);
        reap(pid);
        tell(sockets.report, Kind::NotStarted, error);
        return std::nullopt;
    }
    tell(sockets.report, Kind::Started, 0);
    return Child{pid, std::move(exited), std::move(sockets.report)};
}

CompilerExit serve(const CompilerWork& work)
{
    // Dies with the daemon even while stuck. One orphaned before this line finds its socket closed.
    if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) return CompilerExit::NotConfined;
    // Its children inherit these. Not a limit on descriptors, of which it holds two for every child.
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(kCompileTimeLimit).count() + 1;
    if (!limitProcess(kCompilerMemoryBytes) || !limitResource(RLIMIT_CPU, rlim_t(seconds))) return CompilerExit::NotConfined;
    const auto digest = identity(work.codeDigest);
    if (!digest) return CompilerExit::NoIdentity;
    if (!sendAll(view(*digest))) return CompilerExit::SocketFailed;

    bool prepared = false;
    std::vector<Child> children;
    std::vector<pollfd> events;
    for (;;) {
        events.assign(1, {STDIN_FILENO, POLLIN, 0});
        for (const Child& child : children) {
            events.push_back({child.exited.get(), POLLIN, 0});
            events.push_back({child.killed ? -1 : child.report.get(), POLLIN, 0});
        }
        if (::poll(events.data(), events.size(), -1) < 0) {
            if (errno == EINTR) continue;
            return CompilerExit::SocketFailed;
        }
        // From the last, so that erasing one leaves the others' events in place.
        for (std::size_t i = children.size(); i-- > 0;) {
            Child& child = children[i];
            if (events[2 * i + 1].revents != 0) {
                tell(child.report, ProgramReport::Kind::Ended, reap(child.pid));
                children.erase(children.begin() + std::ptrdiff_t(i));
            } else if (events[2 * i + 2].revents != 0) {
                ::kill(child.pid, SIGKILL);
                child.killed = true;
            }
        }
        if (events[0].revents == 0) continue;
        auto sockets = receive();
        // The children go with this process.
        if (!sockets) return CompilerExit::Done;
        if (!prepared && !work.prepare()) return CompilerExit::NotPrepared;
        prepared = true;
        if (!sockets->work || !sockets->report) continue;
        if (auto child = start(work, std::move(*sockets))) children.push_back(std::move(*child));
    }
}

} // namespace

CompilerExit serveCompiler(const CompilerWork& work)
{
    try {
        return serve(work);
    } catch (const std::bad_alloc&) {
        return CompilerExit::OutOfMemory;
    }
}

} // namespace wallpaperx::we
