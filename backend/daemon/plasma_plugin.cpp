// SPDX-License-Identifier: GPL-2.0-or-later

#include "plasma_plugin.h"

#include "../../shared/plasma_activation.h"
#include "../../shared/unique_fd.h"

#include <array>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <expected>
#include <filesystem>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <linux/fs.h>
#include <linux/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef PROCMAP_QUERY
// As Linux 6.11 added them, for building against older headers.
struct procmap_query {
    __u64 size;
    __u64 query_flags;
    __u64 query_addr;
    __u64 vma_start;
    __u64 vma_end;
    __u64 vma_flags;
    __u64 vma_page_size;
    __u64 vma_offset;
    __u64 inode;
    __u32 dev_major;
    __u32 dev_minor;
    __u32 vma_name_size;
    __u32 build_id_size;
    __u64 vma_name_addr;
    __u64 build_id_addr;
};
#define PROCMAP_QUERY _IOWR(0x66, 17, struct procmap_query)
inline constexpr __u64 PROCMAP_QUERY_VMA_EXECUTABLE = 0x04;
inline constexpr __u64 PROCMAP_QUERY_COVERING_OR_NEXT_VMA = 0x10;
inline constexpr __u64 PROCMAP_QUERY_FILE_BACKED_VMA = 0x20;
#endif

namespace wallpaperx {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kModule = "contents/ui/WallpaperXPlugin/libwallpaperxplugin.so";
// What the kernel adds to the path of a mapped file that has been deleted or replaced.
constexpr std::string_view kDeleted = " (deleted)";

std::string environment(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? value : "";
}

// Where Plasma looks for a wallpaper package, first match first. The daemon and plasmashell get the
// same environment, the user's systemd's.
std::vector<fs::path> dataDirectories() {
    std::vector<fs::path> directories;
    const std::string home = environment("XDG_DATA_HOME");
    directories.push_back(home.starts_with('/') ? fs::path(home) : fs::path(environment("HOME")) / ".local/share");
    const std::string given = environment("XDG_DATA_DIRS");
    const std::string shared = given.empty() ? "/usr/local/share:/usr/share" : given;
    for (const auto directory : std::views::split(std::string_view(shared), ':')) {
        const std::string_view path(directory);
        if (path.starts_with('/')) directories.emplace_back(path);
    }
    return directories;
}

std::optional<fs::path> installedModule() {
    std::error_code ec;
    for (const fs::path& directory : dataDirectories()) {
        const fs::path package = directory / "plasma/wallpapers" / kWallpaperPluginId;
        if (!fs::is_regular_file(package / "metadata.json", ec)) continue;
        // A package without the module still hides every later one from Plasma.
        const fs::path module = package / kModule;
        return fs::is_regular_file(module, ec) ? std::optional(module) : std::nullopt;
    }
    return std::nullopt;
}

struct MappedFile {
    uint64_t end;      // of the mapping
    std::string path;  // empty when too long for the kernel to give
};

// The first executable mapping of a file at or after `address`, or the errno: ENOENT when there is none.
// `maps` is a process's /proc/<pid>/maps, as below.
std::expected<MappedFile, int> executableFrom(int maps, uint64_t address) {
    std::array<char, PATH_MAX> path;
    procmap_query query{};
    query.size = sizeof query;
    query.query_flags = PROCMAP_QUERY_COVERING_OR_NEXT_VMA | PROCMAP_QUERY_FILE_BACKED_VMA | PROCMAP_QUERY_VMA_EXECUTABLE;
    query.query_addr = address;
    query.vma_name_size = path.size();
    query.vma_name_addr = reinterpret_cast<uintptr_t>(path.data());
    bool answered = ::ioctl(maps, PROCMAP_QUERY, &query) == 0;
    if (!answered && errno == ENAMETOOLONG) {
        query.vma_name_size = 0;
        query.vma_name_addr = 0;
        answered = ::ioctl(maps, PROCMAP_QUERY, &query) == 0;
    }
    if (!answered) return std::unexpected(errno);
    // The name's size counts its closing zero.
    return MappedFile{query.vma_end, std::string(path.data(), query.vma_name_size > 0 ? query.vma_name_size - 1 : 0)};
}

// The linker's build id of the file mapped at `address`, empty when it has none; nothing when no file is
// mapped there or the process is gone. The kernel reads it from the file, also when that has been deleted.
std::optional<std::string> buildIdAt(int maps, uint64_t address) {
    std::array<char, 64> buildId;
    procmap_query query{};
    query.size = sizeof query;
    query.query_flags = PROCMAP_QUERY_FILE_BACKED_VMA;
    query.query_addr = address;
    query.build_id_size = buildId.size();
    query.build_id_addr = reinterpret_cast<uintptr_t>(buildId.data());
    if (::ioctl(maps, PROCMAP_QUERY, &query) != 0) return std::nullopt;
    return std::string(buildId.data(), query.build_id_size);
}

// The file's build id, read as a running process's is: through a mapping, here one of our own. Empty
// when it has none or cannot be read.
std::string buildIdOf(const fs::path& path) {
    const UniqueFd file(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    const UniqueFd maps(::open("/proc/self/maps", O_RDONLY | O_CLOEXEC));
    // Read once, as the oldest kernels with the query only look at what is in memory already.
    char first;
    if (!file || !maps || ::read(file.get(), &first, 1) != 1) return {};
    void* const at = ::mmap(nullptr, 1, PROT_READ, MAP_PRIVATE, file.get(), 0);
    if (at == MAP_FAILED) return {};
    const std::optional<std::string> buildId = buildIdAt(maps.get(), reinterpret_cast<uintptr_t>(at));
    ::munmap(at, 1);
    return buildId.value_or(std::string());
}

}  // namespace

const char* plasmaPluginName(PlasmaPlugin plugin) {
    switch (plugin) {
        case PlasmaPlugin::None: return "none";
        case PlasmaPlugin::Current: return "current";
        case PlasmaPlugin::Outdated: return "outdated";
        case PlasmaPlugin::Unknown: break;
    }
    return "unknown";
}

PlasmaPlugin plasmaPluginIn(pid_t pid) {
    const UniqueFd maps(::open(("/proc/" + std::to_string(pid) + "/maps").c_str(), O_RDONLY | O_CLOEXEC));
    if (!maps) return PlasmaPlugin::Unknown;
    const std::string tail = "/" + std::string(kModule);
    PlasmaPlugin found = PlasmaPlugin::None;
    for (uint64_t address = 0;;) {
        const auto mapped = executableFrom(maps.get(), address);
        if (!mapped) return mapped.error() == ENOENT ? found : PlasmaPlugin::Unknown;
        address = mapped->end;
        std::string_view path = mapped->path;
        // It may be the plugin, so "none" can no longer be said.
        if (path.empty() && found == PlasmaPlugin::None) found = PlasmaPlugin::Unknown;
        if (path.ends_with(kDeleted)) path.remove_suffix(kDeleted.size());
        if (!path.ends_with(tail)) continue;
        // Before the loaded one's, which may be the same file: reading it puts it in memory (buildIdOf).
        const std::optional<fs::path> module = installedModule();
        const std::string installed = module ? buildIdOf(*module) : std::string();
        const std::optional<std::string> loaded = buildIdAt(maps.get(), mapped->end - 1);
        if (installed.empty() || !loaded) return PlasmaPlugin::Unknown;
        // A loaded one without an id is another build too: the installed one has one.
        if (*loaded != installed) return PlasmaPlugin::Outdated;
        found = PlasmaPlugin::Current;
    }
}

void PlasmaPluginReader::read(pid_t pid, std::function<void(PlasmaPlugin)> done) {
    if (!m_thread.joinable()) m_thread = std::jthread([this](std::stop_token stop) { run(std::move(stop)); });
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_waiting.push_back({pid, std::move(done)});
    }
    m_changed.notify_one();
}

void PlasmaPluginReader::run(std::stop_token stop) {
    for (;;) {
        // Destroyed unlocked: `done` may own a D-Bus message, whose end takes the bus connection's lock, and
        // the event loop holds that one while it waits for m_mutex in read().
        Request request;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (!m_changed.wait(lock, stop, [this] { return !m_waiting.empty(); })) return;
            request = std::move(m_waiting.front());
            m_waiting.pop_front();
        }
        try {
            request.done(plasmaPluginIn(request.pid));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "wallpaperx-daemon: could not answer which plugin Plasma has loaded: %s\n", e.what());
        }
    }
}

}  // namespace wallpaperx
