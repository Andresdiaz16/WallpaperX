// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

namespace wallpaperx {

// A host or device resource that ran out. Its own type because a caller may be able to free
// something and ask again -- the daemon frees an idle session and retries -- and because matching
// that on message text is what the fault types in vulkan/gpu_fault.h exist to avoid. Deliberately
// not a GpuFailure: a shortage is not evidence about the driver. Here, with no Vulkan in sight, so
// code that only reads files can raise it.
struct ResourceExhausted : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// An `errno` that says the process or the system is out of descriptors or kernel memory, rather
// than anything about the file asked for.
inline bool isResourceShortage(int error) { return error == EMFILE || error == ENFILE || error == ENOMEM; }

// What a ResourceExhausted raised for such an `errno` says ran out, after whatever names the file:
// "the daemon has run out of file descriptors (Too many open files)".
inline std::string resourceShortageReason(int error) {
    return std::string("the daemon has run out of ") + (error == ENOMEM ? "kernel memory" : "file descriptors") + " (" +
           std::strerror(error) + ")";
}

}  // namespace wallpaperx
