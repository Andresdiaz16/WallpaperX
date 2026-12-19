// SPDX-License-Identifier: GPL-3.0-or-later

#include "shader_cache.h"

#include "byte_cursor.h"
#include "unique_fd.h"
#include "wallpaper_manifest.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <vector>

namespace wallpaperx::we {

namespace {

constexpr std::string_view kMagic = "WPXSPVC1";
constexpr std::string_view kSuffix = ".wpxprog";
constexpr std::string_view kTemporaryPrefix = ".tmp.";
// The magic, the key, the payload's digest and its size.
constexpr std::size_t kHeaderBytes = kMagic.size() + 2 * sizeof(Sha256Digest) + 8;
// A writer that died mid-entry leaves its temporary file; one this old is no longer being written.
constexpr auto kStaleTemporary = std::chrono::hours(1);

// Whether a store of `bytes` into `folder` should list the folder: the first store this process makes
// there, then once a sixteenth of the cap has been stored since the last listing.
bool listingDue(const std::filesystem::path& folder, std::uint64_t bytes, std::uint64_t capBytes)
{
    static std::mutex mutex;
    static std::map<std::filesystem::path, std::uint64_t> storedSince;
    const std::lock_guard<std::mutex> lock(mutex);
    const auto [held, first] = storedSince.try_emplace(folder, 0);
    held->second += bytes;
    if (!first && held->second < capBytes / 16) return false;
    held->second = 0;
    return true;
}

std::string entryName(const Sha256Digest& key) { return hex(key) + std::string(kSuffix); }

bool writeAll(int fd, std::string_view bytes)
{
    while (!bytes.empty()) {
        const ssize_t n = ::write(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes.remove_prefix(std::size_t(n));
    }
    return true;
}

} // namespace

std::optional<std::string> ShaderCache::load(const Sha256Digest& key) const
{
    if (m_folder.empty()) return std::nullopt;
    const std::filesystem::path path = m_folder / entryName(key);
    const UniqueFd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY));
    if (!fd) return std::nullopt;
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
    auto bytes = manifest::readToEnd(fd.get(), kMaxShaderCacheEntryBytes);
    if (!bytes) return std::nullopt;
    const std::string_view entry(*bytes);
    ByteCursor header(entry);
    const auto magic = header.take(kMagic.size());
    const auto storedKey = header.take(sizeof(Sha256Digest));
    const auto storedDigest = header.take(sizeof(Sha256Digest));
    const auto low = header.u32();
    const auto high = header.u32();
    if (!magic || *magic != kMagic || !storedKey || std::memcmp(storedKey->data(), key.data(), key.size()) != 0 ||
        !storedDigest || !low || !high) {
        return std::nullopt;
    }
    const std::string_view payload = entry.substr(kHeaderBytes);
    if (payload.size() != (std::uint64_t(*low) | std::uint64_t(*high) << 32)) return std::nullopt;
    const Sha256Digest digest = sha256(payload);
    if (std::memcmp(storedDigest->data(), digest.data(), digest.size()) != 0) return std::nullopt;
    // Its use, for eviction; a failure only makes it look older.
    ::futimens(fd.get(), nullptr);
    return std::string(payload);
}

bool ShaderCache::store(const Sha256Digest& key, std::string_view payload) const
{
    if (m_folder.empty() || payload.size() + kHeaderBytes > kMaxShaderCacheEntryBytes) return false;
    std::error_code ec;
    std::filesystem::create_directories(m_folder, ec);
    if (ec) return false;

    std::string entry(kMagic);
    entry += view(key);
    const Sha256Digest digest = sha256(payload);
    entry += view(digest);
    for (int i = 0; i < 8; ++i) entry += char((std::uint64_t(payload.size()) >> (8 * i)) & 0xff);
    entry += payload;

    static std::atomic<std::uint64_t> written{0};
    const std::filesystem::path temporary =
        m_folder / std::format("{}{}.{}.{}", kTemporaryPrefix, hex(key), ::getpid(), written.fetch_add(1));
    {
        const UniqueFd fd(::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!fd) return false;
        if (!writeAll(fd.get(), entry)) {
            ::unlink(temporary.c_str());
            return false;
        }
    }
    if (::rename(temporary.c_str(), (m_folder / entryName(key)).c_str()) != 0) {
        ::unlink(temporary.c_str());
        return false;
    }
    if (listingDue(m_folder, entry.size(), m_capBytes)) evict();
    return true;
}

void ShaderCache::evict() const
{
    struct Entry {
        std::filesystem::path path;
        std::uint64_t bytes;
        std::filesystem::file_time_type used;
    };
    std::vector<Entry> entries;
    std::uint64_t total = 0;
    const auto now = std::filesystem::file_time_type::clock::now();
    std::error_code ec;
    for (std::filesystem::directory_iterator it(m_folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryError;
        const std::string name = it->path().filename().string();
        if (!it->is_regular_file(entryError) || entryError) continue;
        const auto used = it->last_write_time(entryError);
        if (entryError) continue;
        if (name.starts_with(kTemporaryPrefix)) {
            if (now - used > kStaleTemporary) std::filesystem::remove(it->path(), entryError);
            continue;
        }
        if (!name.ends_with(kSuffix)) continue;
        const std::uint64_t bytes = it->file_size(entryError);
        if (entryError) continue;
        entries.push_back({it->path(), bytes, used});
        total += bytes;
    }
    if (total <= m_capBytes) return;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.used < b.used; });
    for (const Entry& e : entries) {
        if (total <= m_capBytes) break;
        std::error_code removeError;
        if (std::filesystem::remove(e.path, removeError)) total -= e.bytes;
    }
}

std::filesystem::path wallpaperxCacheFolder(std::string_view leaf)
{
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg != nullptr && *xdg != '\0') {
        const std::filesystem::path base(xdg);
        if (base.is_absolute()) return base / "wallpaperx" / leaf;
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        const std::filesystem::path base(home);
        if (base.is_absolute()) return base / ".cache" / "wallpaperx" / leaf;
    }
    return {};
}

std::filesystem::path defaultShaderCacheFolder() { return wallpaperxCacheFolder("shaders"); }

} // namespace wallpaperx::we
