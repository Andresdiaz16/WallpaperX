// SPDX-License-Identifier: GPL-2.0-or-later

#include "plasma_plugin.h"

#include "../../shared/plasma_activation.h"
#include "../../shared/plugin_compatibility.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace wallpaperx {

namespace {

namespace fs = std::filesystem;

// Where a package holds its plugin, and how the name of every plugin's file starts.
constexpr std::string_view kModuleFolder = "/contents/ui/WallpaperXPlugin/";
constexpr std::string_view kModulePrefix = "libwallpaperxplugin";
// What the kernel adds to the path of a mapped file that has been deleted or replaced.
constexpr std::string_view kDeleted = " (deleted)";

// The file name backend/CMakeLists.txt gives a plugin that works with this daemon.
const std::string& workingModule() {
    static const std::string name = std::string(kModulePrefix) + '-' + std::to_string(kPluginCompatibility) + ".so";
    return name;
}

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

// What to say of a loaded plugin that does not work. Mismatched takes the app's message away, so only a whole
// package that names another plugin gives it: one half there, gone or unreadable may be an install under way.
PlasmaPlugin judgeByInstalled() {
    std::error_code ec;
    bool passedOver = false;
    for (const fs::path& directory : dataDirectories()) {
        const fs::path package = directory / "plasma/wallpapers" / kWallpaperPluginId;
        if (!fs::is_regular_file(package / "metadata.json", ec)) {
            // Plasma looks on in the next directory, but what is here may yet become the one it loads.
            passedOver |= fs::status(package, ec).type() != fs::file_type::not_found;
            continue;
        }
        // Whatever it holds, it hides every later one from Plasma. Its qmldir names the plugin Plasma loads:
        // a file of another number may lie beside it, as `cmake --install` removes none.
        const fs::path folder = package.string() + std::string(kModuleFolder);
        std::ifstream qmldir(folder / "qmldir");
        std::string plugin;
        for (std::string word; plugin.empty() && qmldir >> word;) {
            if (word == "plugin") qmldir >> plugin;
        }
        const std::string module = "lib" + plugin + ".so";
        if (qmldir.bad() || plugin.empty() || !fs::is_regular_file(folder / module, ec)) return PlasmaPlugin::Unknown;
        if (module == workingModule()) return PlasmaPlugin::Outdated;
        return passedOver ? PlasmaPlugin::Unknown : PlasmaPlugin::Mismatched;
    }
    return PlasmaPlugin::Unknown;
}

}  // namespace

const char* plasmaPluginName(PlasmaPlugin plugin) {
    switch (plugin) {
        case PlasmaPlugin::None: return "none";
        case PlasmaPlugin::Current: return "current";
        case PlasmaPlugin::Outdated: return "outdated";
        case PlasmaPlugin::Mismatched: return "mismatched";
        case PlasmaPlugin::Unknown: break;
    }
    return "unknown";
}

PlasmaPlugin plasmaPluginIn(pid_t pid) {
    std::ifstream maps("/proc/" + std::to_string(pid) + "/maps");
    bool read = false;
    bool works = false;
    bool fails = false;
    for (std::string line; std::getline(maps, line); read = true) {
        // <addresses> <permissions> <offset> <device> <inode> <path>
        const std::size_t permissions = line.find(' ') + 1;
        const std::size_t path = line.find('/');
        if (path == std::string::npos || line.size() < permissions + 3 || line[permissions + 2] != 'x') continue;
        std::string_view file = std::string_view(line).substr(path);
        if (file.ends_with(kDeleted)) file.remove_suffix(kDeleted.size());
        const std::size_t name = file.rfind('/') + 1;
        if (!file.substr(0, name).ends_with(kModuleFolder) || !file.substr(name).starts_with(kModulePrefix)) continue;
        (file.substr(name) == workingModule() ? works : fails) = true;
    }
    if (!read || maps.bad()) return PlasmaPlugin::Unknown;
    if (fails) return judgeByInstalled();
    return works ? PlasmaPlugin::Current : PlasmaPlugin::None;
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
