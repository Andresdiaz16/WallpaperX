// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Compiles a material pass's shader into a Program. shaderc is not run in this process: it reads
// untrusted text, and a 40 KB source crashes it by stack overflow (measured, PLAN.md), so each
// compile runs in a short-lived wallpaperx-shader-compiler process under memory, processor-time and
// wall-clock limits, which is killed past them. Results are cached by everything that decides them.

#include "scene_files.h"
#include "shader_cache.h"
#include "shader_program.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace wallpaperx::we {

// The compiler process's limits; the bases are in PLAN.md.
inline constexpr std::chrono::milliseconds kCompileTimeLimit{10'000};
inline constexpr std::uint64_t kCompilerMemoryBytes = 384ull << 20;
inline constexpr std::uint64_t kMaxCompilerRequestBytes = 2 * kMaxProgramSourceBytes + (1u << 20);
inline constexpr std::uint64_t kMaxCompilerReplyBytes = 2 * kMaxSpirvBytes + (1u << 20);
// Started with this argument, the compiler answers with the SHA-256 of its own executable and every
// library loaded into it, rather than compiling.
inline constexpr std::string_view kIdentifyArgument = "--identify";
// The compiler's exit status when an allocation of its own fails; it sends no answer then.
inline constexpr int kCompilerOutOfMemoryStatus = 6;

struct CompileFailure {
    enum class Kind {
        // A stage's file is missing or refused, or the sources pass a bound.
        Source,
        // The shader is outside what the dialect translation reads, or does not compile.
        Shader,
        // The compiler process did not start, crashed, ran past its limits or answered nonsense.
        Compiler,
    };
    Kind kind = Kind::Source;
    // A sentence.
    std::string reason;
};

// Every file the request's program may read: its two stages, and the include files named in them,
// transitively. An include that cannot be read is listed as unavailable rather than refused, as the
// line naming it may be in a part the preprocessor skips.
std::expected<ProgramInput, CompileFailure> gatherProgramInput(const SceneFiles& files, const ProgramRequest& request);

class ShaderCompiler {
public:
    // `compiler` is the wallpaperx-shader-compiler executable. It is run once here, under the same
    // limits as a compile, to identify the code that will answer: part of every cache key, so a
    // rebuild or a system update to a library it loads retires the old answers. It is measured only
    // here: a library updated while the daemon runs takes effect at the next daemon start (every
    // login), and until then answers cached under the old identity are served. No cache: every
    // compile runs the process.
    static std::expected<ShaderCompiler, std::string> create(std::filesystem::path compiler, std::optional<ShaderCache> cache);

    // Safe to call from several threads at once. Blocks for up to kCompileTimeLimit on a cache miss.
    std::expected<Program, CompileFailure> compile(const SceneFiles& files, const ProgramRequest& request) const;
    std::expected<Program, CompileFailure> compile(const ProgramInput& input) const;

private:
    ShaderCompiler(std::filesystem::path compiler, Sha256Digest identity, std::optional<ShaderCache> cache)
        : m_compiler(std::move(compiler)), m_identity(identity), m_cache(std::move(cache))
    {
    }

    enum class Mode { Compile, Identify };
    std::expected<std::string, CompileFailure> run(std::string_view request, Mode mode) const;

    std::filesystem::path m_compiler;
    Sha256Digest m_identity;
    std::optional<ShaderCache> m_cache;
};

} // namespace wallpaperx::we
