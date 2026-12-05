// SPDX-License-Identifier: GPL-2.0-or-later

#include "sha256.h"

#include <bit>
#include <cstring>

namespace wallpaperx::we {

namespace {

using u128 = unsigned __int128;

constexpr std::array<std::uint32_t, 64> firstPrimes()
{
    std::array<std::uint32_t, 64> out{};
    std::size_t found = 0;
    for (std::uint32_t n = 2; found < out.size(); ++n) {
        bool prime = true;
        for (std::uint32_t d = 2; d * d <= n; ++d) prime = prime && n % d != 0;
        if (prime) out[found++] = n;
    }
    return out;
}

// The first 32 bits of the fractional part of p^(1/root), as the standard defines its constants:
// the largest x with x^root <= p * 2^(32*root) is floor(p^(1/root) * 2^32), whose low 32 bits are those.
constexpr std::uint32_t rootFraction(std::uint32_t p, int root)
{
    const u128 target = u128(p) << (32 * root);
    std::uint64_t low = 0;
    std::uint64_t high = std::uint64_t(1) << 40;
    while (low + 1 < high) {
        const std::uint64_t mid = low + (high - low) / 2;
        u128 power = 1;
        for (int i = 0; i < root; ++i) power *= mid;
        (power <= target ? low : high) = mid;
    }
    return std::uint32_t(low);
}

constexpr auto kPrimes = firstPrimes();

constexpr std::array<std::uint32_t, 64> kRound = [] {
    std::array<std::uint32_t, 64> out{};
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = rootFraction(kPrimes[i], 3);
    return out;
}();

constexpr std::array<std::uint32_t, 8> kInitial = [] {
    std::array<std::uint32_t, 8> out{};
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = rootFraction(kPrimes[i], 2);
    return out;
}();

static_assert(kInitial[0] == 0x6a09e667 && kRound[0] == 0x428a2f98 && kRound[63] == 0xc67178f2);

std::uint32_t loadBig(const std::uint8_t* p)
{
    return std::uint32_t(p[0]) << 24 | std::uint32_t(p[1]) << 16 | std::uint32_t(p[2]) << 8 | std::uint32_t(p[3]);
}

} // namespace

Sha256::Sha256() : m_state(kInitial) {}

void Sha256::block(const std::uint8_t* data)
{
    std::array<std::uint32_t, 64> w{};
    for (int i = 0; i < 16; ++i) w[i] = loadBig(data + 4 * i);
    for (int i = 16; i < 64; ++i) {
        const std::uint32_t s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = m_state;
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t t1 =
            h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) + ((e & f) ^ (~e & g)) + kRound[i] + w[i];
        const std::uint32_t t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    const std::array<std::uint32_t, 8> add{a, b, c, d, e, f, g, h};
    for (std::size_t i = 0; i < 8; ++i) m_state[i] += add[i];
}

void Sha256::update(std::string_view bytes)
{
    // An empty view's data() may be null, which memcpy may not be given even for 0 bytes.
    if (bytes.empty()) return;
    m_totalBytes += bytes.size();
    const auto* in = reinterpret_cast<const std::uint8_t*>(bytes.data());
    std::size_t left = bytes.size();
    if (m_pendingBytes > 0) {
        const std::size_t take = std::min(left, m_pending.size() - m_pendingBytes);
        std::memcpy(m_pending.data() + m_pendingBytes, in, take);
        m_pendingBytes += take;
        in += take;
        left -= take;
        if (m_pendingBytes < m_pending.size()) return;
        block(m_pending.data());
        m_pendingBytes = 0;
    }
    for (; left >= 64; in += 64, left -= 64) block(in);
    std::memcpy(m_pending.data(), in, left);
    m_pendingBytes = left;
}

Sha256Digest Sha256::finish()
{
    const std::uint64_t bits = m_totalBytes * 8;
    std::array<char, 72> tail{};
    tail[0] = char(0x80);
    const std::size_t pad = (m_pendingBytes < 56 ? 56 : 120) - m_pendingBytes;
    for (int i = 0; i < 8; ++i) tail[pad + i] = char(bits >> (56 - 8 * i));
    update(std::string_view(tail.data(), pad + 8));
    Sha256Digest out{};
    for (std::size_t i = 0; i < 8; ++i) {
        for (int j = 0; j < 4; ++j) out[4 * i + j] = std::uint8_t(m_state[i] >> (24 - 8 * j));
    }
    return out;
}

Sha256Digest sha256(std::string_view bytes)
{
    Sha256 hash;
    hash.update(bytes);
    return hash.finish();
}

std::string hex(const Sha256Digest& digest)
{
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (std::uint8_t b : digest) {
        out += kDigits[b >> 4];
        out += kDigits[b & 15];
    }
    return out;
}

} // namespace wallpaperx::we
