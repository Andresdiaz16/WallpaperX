// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// SHA-256 (FIPS 180-4), for naming and checking compiled-shader cache entries.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace wallpaperx::we {

using Sha256Digest = std::array<std::uint8_t, 32>;

class Sha256 {
public:
    Sha256();
    void update(std::string_view bytes);
    // The digest of everything updated so far; the object is spent afterwards.
    Sha256Digest finish();

private:
    void block(const std::uint8_t* data);

    std::array<std::uint32_t, 8> m_state;
    std::array<std::uint8_t, 64> m_pending{};
    std::size_t m_pendingBytes = 0;
    std::uint64_t m_totalBytes = 0;
};

Sha256Digest sha256(std::string_view bytes);
// Lower-case hexadecimal, 64 characters.
std::string hex(const Sha256Digest& digest);
// Its bytes, valid as long as `digest`.
inline std::string_view view(const Sha256Digest& digest) { return {reinterpret_cast<const char*>(digest.data()), digest.size()}; }

} // namespace wallpaperx::we
