// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "daemon/we_compat/shader_compiler.h"

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

namespace wallpaperx::testing {

// A compiler made and started, or why it could not be.
inline std::expected<we::ShaderCompiler, std::string> startedCompiler(std::filesystem::path program, std::optional<we::ShaderCache> cache)
{
    auto compiler = we::ShaderCompiler::create(std::move(program), std::move(cache));
    if (!compiler) return compiler;
    if (auto started = compiler->start(); !started) return std::unexpected(std::move(started.error()));
    return compiler;
}

} // namespace wallpaperx::testing
