// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

#include <unistd.h>

namespace wallpaperx {

// One line to the log from a thread that may outlive main(), as one stuck in a write to a dead mount does: write(2), not stdio,
// whose FILE* the exit tears down. `text` as sanitizeForLog() left it.
inline void writeLogLine(const std::string& text) {
    const std::string line = "wallpaperx-daemon: " + text + "\n";
    const ssize_t ignored = ::write(STDERR_FILENO, line.data(), line.size());
    (void)ignored;
}

}  // namespace wallpaperx
