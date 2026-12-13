// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The wallpaperx-shader-compiler process and what it says to the daemon, whose side is
// compiler_client.h. The server stays up between programs so that what the compiler library builds at
// its start is built once, and forks a child for each program, which starts from it.
//
// The shaders are untrusted, so only a child reads one. The server handles descriptors, process exits
// and its own constants, and nothing a child can write to reaches it.
//
//   standard input   the control socket (SOCK_SEQPACKET). The server first sends its identity, a
//                    Sha256Digest. Each message after that, from the daemon, carries one program's two
//                    sockets. The server ends when the daemon's side closes, and is killed with the
//                    thread that started it.
//   work             a stream socket the child alone holds: the request until the daemon shuts its side,
//                    then the answer.
//   report           a SOCK_SEQPACKET socket the server alone holds: ProgramReports to the daemon. The
//                    server kills the child when the daemon shuts or closes its side.

#include "shader_program.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace wallpaperx::we {

// The bases of these limits are in PLAN.md.
inline constexpr std::chrono::milliseconds kCompileTimeLimit{10'000};
inline constexpr std::uint64_t kMaxCompilerRequestBytes = 2 * kMaxProgramSourceBytes + (1u << 20);
inline constexpr std::uint64_t kMaxCompilerReplyBytes = 2 * kMaxSpirvBytes + (1u << 20);
// The address space of the server and of each child, but for AddressSanitizer's and ThreadSanitizer's
// builds (compiler_server.cpp), where nothing bounds it.
inline constexpr std::uint64_t kCompilerMemoryBytes = 384ull << 20;

// The exit status of the server or of a child, which the daemon puts into words (compiler_client.cpp).
// Only a child that ends with Done has answered.
enum class CompilerExit : int {
    Done = 0,
    NotConfined = 3, // before it read anything
    SocketFailed = 4,
    NoIdentity = 5, // the server: a library it loaded cannot be read
    OutOfMemory = 6, // or probably so
    NotPrepared = 7,
    NotLoaded = 127, // the system loader's own, for a program whose libraries do not fit it
};

struct ProgramReport {
    enum class Kind : std::int32_t {
        // The child runs; its time counts from here.
        Started,
        // None could be started; `value` is the errno. The last report.
        NotStarted,
        // The child is gone; `value` is its wait status. The last report.
        Ended,
    };
    Kind kind;
    std::int32_t value;
};

struct CompilerWork {
    // Of the code behind `answer`: part of the server's identity.
    std::string_view codeDigest;
    // Run once, before the first program. Reads nothing from outside.
    bool (*prepare)();
    // Run in a child, limited, on one request's bytes. Throws std::bad_alloc when memory runs out, or
    // probably did, and the child then gives no answer.
    std::string (*answer)(std::string_view request);
};

// The compiler process's whole life. Call from a process with one thread.
CompilerExit serveCompiler(const CompilerWork& work);

} // namespace wallpaperx::we
