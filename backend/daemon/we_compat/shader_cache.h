// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Compiled Wallpaper Engine programs on disk, one file per key. Several threads and processes may use
// one folder at once: an entry is written whole under a temporary name and renamed into place, so a
// reader sees all of one or nothing. An entry that fails its checks is a miss, and the next store
// replaces it. Least recently used entries go first once the folder passes its cap.

#include "sha256.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace wallpaperx::we {

// The bases are in PLAN.md.
inline constexpr std::uint64_t kDefaultShaderCacheBytes = 64ull << 20;
inline constexpr std::uint64_t kMaxShaderCacheEntryBytes = 20ull << 20;

class ShaderCache {
public:
    // `folder` is made, with its parents, at the first store.
    explicit ShaderCache(std::filesystem::path folder, std::uint64_t capBytes = kDefaultShaderCacheBytes)
        : m_folder(std::move(folder)), m_capBytes(capBytes)
    {
    }

    const std::filesystem::path& folder() const { return m_folder; }

    // The payload stored under `key`, when an entry holds it whole and unchanged.
    std::optional<std::string> load(const Sha256Digest& key) const;
    // False when it could not be written; the cache is an optimisation, so callers go on.
    bool store(const Sha256Digest& key, std::string_view payload) const;

private:
    void evict() const;

    std::filesystem::path m_folder;
    std::uint64_t m_capBytes;
};

// $XDG_CACHE_HOME/wallpaperx/`leaf`, else $HOME/.cache/wallpaperx/`leaf`; empty when neither is an absolute path.
std::filesystem::path wallpaperxCacheFolder(std::string_view leaf);
// wallpaperxCacheFolder("shaders").
std::filesystem::path defaultShaderCacheFolder();

} // namespace wallpaperx::we
