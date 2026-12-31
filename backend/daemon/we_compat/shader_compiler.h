// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Compiles a material pass's shader into a Program. shaderc is not run in this process: it reads
// untrusted text, and a 40 KB source crashes it by stack overflow (measured, PLAN.md), so each
// compile runs in a short-lived child of the wallpaperx-shader-compiler process (compiler_server.h)
// under memory, processor-time and wall-clock limits, which is killed past them. Results are cached by
// everything that decides them.

#include "compiler_client.h"
#include "scene_files.h"
#include "shader_cache.h"
#include "shader_program.h"

#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

namespace wallpaperx::we {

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
// The same of stages that are in no file: `input` has them and the request.
std::expected<ProgramInput, CompileFailure> gatherIncludes(const SceneFiles& files, ProgramInput input);

class ShaderCompiler {
public:
    // `compiler` is the wallpaperx-shader-compiler executable, not started yet. No cache: every compile
    // runs a process. An error, a sentence, means that the machine has no thread to spare.
    static std::expected<ShaderCompiler, std::string> create(std::filesystem::path compiler, std::optional<ShaderCache> cache);

    // Whether a start has succeeded, one that start() gave up waiting for included. Stays so when the compiler
    // ends for want of work: the program that needs it starts it again. Never waits for a start.
    bool started() const;

    // While not started(), and before any compile(). Starts the compiler, though not yet made ready to
    // compile, for its identity: part of every cache key, so a change to the translation or a system
    // update to a library it uses retires the old answers. A program the cache does not hold may start it
    // again later, and an answer is stored under the identity of the process that gave it. An error, a
    // sentence, when it cannot be started, or soon after `stop` asks; the compiler then goes on starting,
    // and the next call waits for that same start.
    std::expected<void, std::string> start(std::stop_token stop = {});
    // Of the compiler last started, which every answer is cached under: CompilerClient::identity().
    Sha256Digest identity() const { return m_client->identity(); }

    // Safe to call from several threads at once. On a cache miss, blocks for up to kCompileTimeLimit,
    // or a few times that when the compiler process itself hangs, or until `stop` asks: what is answered
    // then says nothing of the shader.
    std::expected<Program, CompileFailure> compile(const SceneFiles& files, const ProgramRequest& request) const;
    std::expected<Program, CompileFailure> compile(const ProgramInput& input, std::stop_token stop = {}) const;

private:
    ShaderCompiler(std::unique_ptr<CompilerClient> client, std::optional<ShaderCache> cache)
        : m_client(std::move(client)), m_cache(std::move(cache))
    {
    }

    std::unique_ptr<CompilerClient> m_client;
    std::optional<ShaderCache> m_cache;
};

} // namespace wallpaperx::we
