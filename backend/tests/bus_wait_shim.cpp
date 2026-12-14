// SPDX-License-Identifier: GPL-2.0-or-later

// Preloaded into wpxctl by wpxctl_test: a call on the bus given exactly two minutes to be answered in gets 300 ms, so
// the end of that wait can be seen without it. Every other limit is left as it is. Not linked into anything shipped.

#include <dlfcn.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>

extern "C" int sd_bus_call(void* bus, void* message, std::uint64_t usec, void* error, void** reply) {
    using Call = int (*)(void*, void*, std::uint64_t, void*, void**);
    static const auto real = reinterpret_cast<Call>(::dlsym(RTLD_NEXT, "sd_bus_call"));
    if (real == nullptr) {
        std::fputs("bus_wait_shim: sd_bus_call was not found\n", stderr);
        std::abort();
    }
    constexpr std::uint64_t kTwoMinutes = 120'000'000, kInstead = 300'000;
    return real(bus, message, usec == kTwoMinutes ? kInstead : usec, error, reply);
}
