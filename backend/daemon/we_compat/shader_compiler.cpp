// SPDX-License-Identifier: GPL-3.0-or-later

#include "shader_compiler.h"

#include "compiler_server.h"
#include "daemon/log_escape.h"
#include "scene.h"

#include <algorithm>
#include <deque>
#include <format>
#include <set>
#include <system_error>
#include <utility>
#include <vector>

namespace wallpaperx::we {

static_assert(shader_layout::kTextureSlots == kMaxPassTextures, "a material can name a texture for every slot a program has");

namespace {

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

// `input` is the digest of an inputIdentity().
Sha256Digest keyUnder(const Sha256Digest& compiler, const Sha256Digest& input)
{
    Sha256 hash;
    hash.update(view(compiler));
    hash.update(view(input));
    return hash.finish();
}

} // namespace

std::expected<ProgramInput, CompileFailure> gatherProgramInput(const SceneFiles& files, const ProgramRequest& request)
{
    using Kind = CompileFailure::Kind;
    if (request.shader.empty() || request.shader.size() > kMaxPackageNameBytes) {
        return failure(Kind::Source, "A material pass names no shader, or one too long to be a file name.");
    }
    ProgramInput input;
    input.request = request;
    for (auto [stage, file] : {std::pair{ShaderStage::Vertex, &input.vertex}, std::pair{ShaderStage::Fragment, &input.fragment}}) {
        file->name = shaderFile(request.shader, stage);
        auto read = files.read(file->name, kMaxShaderFileBytes);
        if (!read) return failure(Kind::Source, std::move(read.error().reason));
        file->bytes = std::move(read->bytes);
    }
    return gatherIncludes(files, std::move(input));
}

std::expected<ProgramInput, CompileFailure> gatherIncludes(const SceneFiles& files, ProgramInput input)
{
    using Kind = CompileFailure::Kind;
    const std::string& shader = input.request.shader;
    std::size_t total = input.vertex.bytes.size() + input.fragment.bytes.size();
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
                                                     sanitizeForLog(shader, 256), kMaxIncludeFiles));
        }
        if (name.size() > kMaxPackageNameBytes) {
            return failure(Kind::Source, std::format("The shader {} includes a file whose name is too long to be one.",
                                                     sanitizeForLog(shader, 256)));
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
                                                     sanitizeForLog(shader, 256), kMaxProgramSourceBytes));
        }
        for (auto& inner : includeNames(read->bytes)) queue.emplace_back(std::move(inner), depth + 1);
        input.includes.push_back({std::move(name), std::move(read->bytes)});
    }
    std::sort(input.includes.begin(), input.includes.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    return input;
}

std::expected<ShaderCompiler, std::string> ShaderCompiler::create(std::filesystem::path compiler, std::optional<ShaderCache> cache)
{
    try {
        return ShaderCompiler(std::make_unique<CompilerClient>(std::move(compiler)), std::move(cache));
    } catch (const std::system_error& e) {
        return std::unexpected(std::format("The shader compiler cannot be watched: {}.", e.what()));
    }
}

bool ShaderCompiler::started() const
{
    return m_client->identity() != Sha256Digest{};
}

std::expected<void, std::string> ShaderCompiler::start(std::stop_token stop)
{
    return m_client->start(std::move(stop));
}

std::expected<Program, CompileFailure> ShaderCompiler::compile(const SceneFiles& files, const ProgramRequest& request) const
{
    auto input = gatherProgramInput(files, request);
    if (!input) return std::unexpected(std::move(input.error()));
    return compile(*input);
}

std::expected<Program, CompileFailure> ShaderCompiler::compile(const ProgramInput& input, std::stop_token stop) const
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
    // Only an answer the request alone decides is cached: a program, or the shader refused. A crash,
    // a time-out or memory running out may be the machine's, and comes with no answer.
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
    // Only the cache's keys are made from it.
    const Sha256Digest identity = m_cache ? sha256(inputIdentity(input)) : Sha256Digest{};
    if (m_cache) {
        if (const auto cached = m_cache->load(keyUnder(m_client->identity(), identity))) {
            auto result = answer(*cached);
            if (cacheable(result)) return result;
        }
    }
    auto reply = m_client->run(request, std::move(stop));
    if (!reply) return failure(Kind::Compiler, std::move(reply.error()));
    auto result = answer(reply->bytes);
    if (m_cache && cacheable(result)) m_cache->store(keyUnder(reply->identity, identity), reply->bytes);
    return result;
}

} // namespace wallpaperx::we
