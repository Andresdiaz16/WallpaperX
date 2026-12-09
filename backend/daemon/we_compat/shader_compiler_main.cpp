// SPDX-License-Identifier: GPL-2.0-or-later

// wallpaperx-shader-compiler: reads one encoded ProgramInput from standard input, a socket, until the
// writer shuts its side, and answers on the same socket with 'P' and the encoded Program, or 'E' and
// a sentence; or, given kIdentifyArgument, answers with its identity. Started by ShaderCompiler,
// never by hand; it limits itself before reading anything.

#include "shader_compiler.h"
#include "shader_translate.h"
#include "unique_fd.h"

#include <fcntl.h>
#include <link.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <new>
#include <string>
#include <vector>

namespace {

using namespace wallpaperx::we;

// Holds `resource` to `value` at most. A hard limit already below it stays: it cannot be raised, and
// asking would fail under a daemon started with, say, core dumps forbidden.
bool limit(int resource, rlim_t value)
{
    rlimit held{};
    if (::getrlimit(resource, &held) != 0) return false;
    const rlim_t most = std::min(held.rlim_max, value);
    const rlimit both{most, most};
    return ::setrlimit(resource, &both) == 0;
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

// Every file whose code can decide an answer: this executable and each library the loader mapped,
// SPIRV-Tools, which validates and rewrites what glslang emits, and libm, which glslang folds
// constants with, among them. Each is hashed with its name and size.
std::optional<Sha256Digest> identity()
{
    std::vector<std::string> files{"/proc/self/exe"};
    ::dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* data) {
            // The executable is listed unnamed, and the kernel's vDSO by a name that is not a path.
            if (info->dlpi_name != nullptr && info->dlpi_name[0] == '/') {
                static_cast<std::vector<std::string>*>(data)->emplace_back(info->dlpi_name);
            }
            return 0;
        },
        &files);
    Sha256 hash;
    char buffer[65536];
    for (const std::string& file : files) {
        const wallpaperx::UniqueFd fd(::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY));
        struct stat st{};
        if (!fd || ::fstat(fd.get(), &st) != 0) return std::nullopt;
        hash.update(file);
        const std::uint64_t size = std::uint64_t(st.st_size);
        hash.update(std::string_view(reinterpret_cast<const char*>(&size), sizeof size));
        std::uint64_t read = 0;
        for (;;) {
            const ssize_t n = ::read(fd.get(), buffer, sizeof buffer);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return std::nullopt;
            if (n == 0) break;
            hash.update(std::string_view(buffer, std::size_t(n)));
            read += std::uint64_t(n);
        }
        if (read != size) return std::nullopt;
    }
    return hash.finish();
}

int compile()
{
    std::string request;
    char buffer[65536];
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return 4;
        if (n == 0) break;
        if (request.size() + std::size_t(n) > kMaxCompilerRequestBytes) return 4;
        request.append(buffer, std::size_t(n));
    }
    const auto input = decodeInput(request);
    if (!input) return sendAll("E" + input.error()) ? 0 : 5;
    const auto program = translateProgram(*input);
    if (!program) return sendAll("E" + program.error()) ? 0 : 5;
    return sendAll("P" + encodeProgram(*program)) ? 0 : 5;
}

} // namespace

int main(int argc, char** argv)
{
    // Dies with its parent rather than outliving a daemon killed mid-compile. One orphaned before
    // this line reads the end of its request at once and exits.
    if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) return 3;
    ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(kCompileTimeLimit).count() + 1;
    // A core limit of exactly 1 byte, not 0: 0 still hands a crash to a core_pattern pipe.
    if (!limit(RLIMIT_AS, kCompilerMemoryBytes) || !limit(RLIMIT_CPU, rlim_t(seconds)) || !limit(RLIMIT_CORE, 1) ||
        !limit(RLIMIT_FSIZE, 0) || !limit(RLIMIT_NOFILE, 16)) {
        return 3;
    }
    if (argc == 2 && argv[1] == kIdentifyArgument) {
        const auto digest = identity();
        if (!digest) return 4;
        return sendAll(std::string_view(reinterpret_cast<const char*>(digest->data()), digest->size())) ? 0 : 5;
    }
    if (argc != 1) return 2;
    // Only this program's own allocations throw here: glslang running out comes back as a shaderc
    // status, which is answered as the shader's.
    try {
        return compile();
    } catch (const std::bad_alloc&) {
        return kCompilerOutOfMemoryStatus;
    }
}
