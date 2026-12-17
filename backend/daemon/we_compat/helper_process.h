// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Starting and ending the daemon's helper programs: the shader compiler (compiler_client.h), the scene scripts' host
// (we_scripts/scene_scripts.h) and the reader of album pictures (album_picture.h).

#include "unique_fd.h"

#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

#include <sys/types.h>

namespace wallpaperx::we {

// Both ends close on exec; false with errno set.
bool socketPair(int type, UniqueFd& ours, UniqueFd& theirs);

struct HelperFailure {
    std::string_view what;
    int error = 0;
};

// `program` as a child of this process, with `input` as its standard input, `output`, or /dev/null when
// that is empty, as its standard output, and nothing else open; `environment` its whole environment, each
// "NAME=value"; no signal blocked or handled. Its argv[0] is the file's name.
std::expected<pid_t, HelperFailure> startHelper(const std::filesystem::path& program, UniqueFd input, UniqueFd output = {},
                                                std::span<std::string> environment = {});

// Kills the helper `pid`, above 0 and not reaped yet, and gives its wait status: one already on its way out keeps the end
// it had.
int endHelper(pid_t pid) noexcept;
// "stopped on signal 11 (SEGV)".
std::string stoppedOnSignal(int signal);

} // namespace wallpaperx::we
