// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What a process that reads a stranger's shader or script gives up before it reads one, and how it answers.

#include <cstdint>
#include <span>
#include <string_view>

#include <sys/resource.h>

namespace wallpaperx::we {

// Holds `resource` to `value` at most. A hard limit already below it stays: it cannot be raised, and
// asking would fail under a daemon started with, say, core dumps forbidden.
bool limitResource(int resource, rlim_t value);

// What every such process gives up, whatever else each limits: gaining privileges, a core of more than 1 byte, writing
// files, and address space past `addressBytes` in all.
bool limitProcess(rlim_t addressBytes);

// Leaves this process only what computing an answer takes: memory, its own descriptors, its own signals
// and its exit, and the calls in `also`. Code that took it over can start no process, signal or trace none,
// open no file and lift no limit. Anything else fails with EPERM. Needs limitProcess() first, and a
// process with one thread. False, with nothing given up, when the system refuses.
bool allowOnlyComputing(std::span<const std::uint32_t> also = {});

// All of it, to the socket on standard input; false when that fails.
bool sendAll(std::string_view bytes);

} // namespace wallpaperx::we
