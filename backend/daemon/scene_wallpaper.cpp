// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_wallpaper.h"

#include "ascii_case.h"
#include "daemon/we_compat/package.h"
#include "steam_libraries.h"
#include "unique_fd.h"
#include "vulkan/gpu_fault.h"
#include "wallpaper_file.h"
#include "wallpaper_manifest.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace wallpaperx {

namespace {

constexpr const char* kComponent = "SceneWallpaper";
constexpr const char* kCompilerName = "wallpaperx-shader-compiler";
constexpr const char* kScriptsName = "wallpaperx-scene-scripts";
constexpr const char* kAlbumPictureName = "wallpaperx-album-picture";

[[noreturn]] void refuse(const std::string& reason, const std::string& file) {
    throw WallpaperContentError(describeRejection(kComponent, reason, file));
}

// `file` through openWallpaper(), with every answer but a descriptor thrown.
UniqueFd openItemFile(const std::string& file) {
    const WallpaperOpen opened = openWallpaper(file, kComponent);
    if (const auto* refused = std::get_if<WallpaperOpen::Refused>(&opened.result)) refuse(refused->reason, file);
    if (const auto* failed = std::get_if<WallpaperOpen::Failed>(&opened.result)) {
        refuse(std::string("the file cannot be opened (") + std::strerror(failed->error) + ")", file);
    }
    return UniqueFd(std::get<WallpaperOpen::Opened>(opened.result).fd);
}

[[noreturn]] void throwShortage(int error, const std::string& file) {
    throw ResourceExhausted(describeRejection(kComponent, resourceShortageReason(error), file));
}

FileIdentity identityOf(int fd, const std::string& file) {
    struct stat st {};
    if (::fstat(fd, &st) == 0) return fileIdentityFrom(st);
    const int failed = errno;
    if (isResourceShortage(failed)) throwShortage(failed, file);
    refuse(std::string("the file cannot be examined (") + std::strerror(failed) + ")", file);
}

std::string readProject(int fd, const std::string& file) {
    auto text = manifest::readToEnd(fd, we::kMaxProjectBytes);
    if (text) return std::move(*text);
    if (text.error() == EFBIG) refuse("the file is larger than any real project.json", file);
    if (isResourceShortage(text.error())) throwShortage(text.error(), file);
    refuse(std::string("the file cannot be read (") + std::strerror(text.error()) + ")", file);
}

// Where the kernel says the open `fd` is, every link resolved. `file` is what it was opened as.
std::filesystem::path realPathOf(int fd, const std::string& file) {
    std::error_code ec;
    std::filesystem::path real = std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(fd), ec);
    if (ec && isResourceShortage(ec.value())) throwShortage(ec.value(), file);
    if (ec) refuse("where the file really is cannot be read (" + ec.message() + ")", file);
    if (!real.is_absolute()) refuse("where the file really is cannot be read", file);
    return real;
}

// The steamapps folder of the Steam library that a package really at `package` is a Workshop item in, or
// empty when it is in none's folder for Wallpaper Engine. The names as Steam for Linux writes them,
// but `steamapps` in any letter case: this is the real path, and libraries exist whose folder is
// "SteamApps" behind a link of the usual name.
std::filesystem::path steamappsHolding(const std::filesystem::path& package) {
    const std::filesystem::path item = package.parent_path();
    const std::filesystem::path app = item.parent_path();
    const std::filesystem::path content = app.parent_path();
    const std::filesystem::path workshop = content.parent_path();
    const std::filesystem::path steamapps = workshop.parent_path();
    if (app.filename() != we::kAppId || content.filename() != "content" || workshop.filename() != "workshop" ||
        !equalsIgnoringAsciiCase(steamapps.filename().native(), "steamapps")) {
        return {};
    }
    return steamapps;
}

// A place that could not be looked in for the install, and why, as the end of a sentence.
struct Unsearched {
    std::string file;
    std::string why;
};

// The libraries of the Steam in `root`: `root` alone when it has no list, and also when its list cannot be read, which
// goes to `unsearched` unless that already names a place.
std::vector<std::string> librariesOf(const std::string& root, std::optional<Unsearched>& unsearched) {
    const std::string list = steam::libraryListOf(root);
    const auto unread = [&](std::string why) {
        if (why.ends_with('.')) why.pop_back();
        if (!unsearched) unsearched = Unsearched{list, "Steam's list of its libraries cannot be read: " + std::move(why)};
        return std::vector<std::string>{root};
    };
    // O_NONBLOCK: a pipe under the name is refused below instead of blocking the open.
    const UniqueFd fd(::open(list.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    struct stat st {};
    if (!fd || ::fstat(fd.get(), &st) != 0) {
        const int failed = errno;
        if (isResourceShortage(failed)) throwShortage(failed, list);
        if (failed == ENOENT || failed == ENOTDIR) return {root};
        return unread(std::strerror(failed));
    }
    if (!S_ISREG(st.st_mode)) return unread("not a regular file");
    const auto text = manifest::readToEnd(fd.get(), steam::kMaxLibraryListBytes);
    if (!text && isResourceShortage(text.error())) throwShortage(text.error(), list);
    if (!text) return unread(text.error() == EFBIG ? "larger than any real one" : std::strerror(text.error()));
    auto libraries = steam::librariesOf(root, *text);
    return libraries ? std::move(*libraries) : unread(libraries.error());
}

// The Steam folders this user may have; none without a home folder to look in.
std::vector<std::string> steamRootsOfUser() {
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home != '/') return {};
    const char* data = std::getenv("XDG_DATA_HOME");
    return steam::rootCandidates(home, data != nullptr && *data == '/' ? data : std::string(home) + "/.local/share");
}

// The assets folder for the item in `folder`, whose package is really at `package`: of the item's own library and then
// each of this user's, the first steam::wallpaperEngineAssetsIn() that Steam records too, or else the first at all.
UniqueFd openAssets(const std::filesystem::path& package, const std::string& folder) {
    std::optional<Unsearched> unsearched;
    UniqueFd unrecorded;
    // Before anything inside it is touched: a library may be on a server that no longer answers.
    const auto local = [&unsearched](const std::string& path) {
        const std::string type = refusedFilesystemOf(path, kComponent);
        if (!type.empty() && !unsearched) {
            unsearched = Unsearched{path, "this Steam library is on a " + type + " filesystem, which is not read from"};
        }
        return type.empty();
    };
    // Those Steam records in `steamapps`; any others found go to `unrecorded`.
    const auto recordedIn = [&](const std::string& steamapps) -> UniqueFd {
        const std::string assets = steam::wallpaperEngineAssetsIn(steamapps);
        if (!local(assets)) return {};
        UniqueFd fd(::open(assets.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!fd) {
            const int failed = errno;
            if (isResourceShortage(failed)) throwShortage(failed, assets);
            if (failed != ENOENT && failed != ENOTDIR && !unsearched) {
                unsearched = Unsearched{assets, std::string("this folder of them cannot be opened (") + std::strerror(failed) + ")"};
            }
            return {};
        }
        const std::string record = steam::wallpaperEngineRecordIn(steamapps);
        std::error_code ec;
        if (local(record) && std::filesystem::is_regular_file(record, ec)) return fd;
        if (!unrecorded) unrecorded = std::move(fd);
        return {};
    };

    const std::filesystem::path beside = steamappsHolding(package);
    if (!beside.empty()) {
        if (UniqueFd fd = recordedIn(beside.string())) return fd;
    }
    for (const std::string& root : steamRootsOfUser()) {
        if (!local(root)) continue;
        for (const std::string& library : librariesOf(root, unsearched)) {
            if (UniqueFd fd = recordedIn(library + "/steamapps")) return fd;
        }
    }
    if (unrecorded) return unrecorded;
    if (unsearched) {
        refuse("Wallpaper Engine's own files, which a scene needs, were not found on this computer, and " + unsearched->why,
               unsearched->file);
    }
    const std::string missing = "Wallpaper Engine's own files, which a scene needs, are in none of this user's Steam libraries";
    refuse(beside.empty() ? "the item is not in a Steam library's Workshop folder (steamapps/workshop/content/" +
                                std::string(we::kAppId) + "), and " + missing
                          : missing + "; it must be installed",
           folder);
}

// we::settingValue() of `given`. A colour is passed as its "#rrggbb" text; a position mode is no
// setting's value.
std::optional<we::Setting::Value> valueFor(const we::Setting& setting, const PropertyValue& given) {
    if (const auto* colour = std::get_if<Colour>(&given)) return we::settingValue(setting, toString(*colour));
    if (const auto* number = std::get_if<double>(&given)) return we::settingValue(setting, *number);
    if (const auto* flag = std::get_if<bool>(&given)) return we::settingValue(setting, *flag);
    if (const auto* text = std::get_if<std::string>(&given)) return we::settingValue(setting, *text);
    return std::nullopt;
}

std::filesystem::path besideThisProgram(const char* name) {
    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path() : exe.parent_path() / name;
}

std::string inFolder(const std::string& folder, std::string_view name) {
    std::string file = folder;
    if (!file.ends_with('/')) file += '/';
    file += name;
    return file;
}

struct SceneProject {
    FileIdentity identity;
    we::Project project;
};

// `folder`'s project.json, refused unless it describes a scene.
SceneProject readSceneProject(const std::string& folder) {
    const std::string projectFile = inFolder(folder, we::kProjectName);
    const UniqueFd projectFd = openItemFile(projectFile);
    const FileIdentity identity = identityOf(projectFd.get(), projectFile);
    auto project = we::parseProject(readProject(projectFd.get(), projectFile));
    if (!project) refuse(project.error(), projectFile);
    if (project->kind != we::Project::Kind::Scene) refuse("the item is not a scene", projectFile);
    return {identity, std::move(*project)};
}

std::vector<we::Setting> holdingValues(std::vector<we::Setting> settings) {
    std::vector<we::Setting> held;
    for (we::Setting& setting : settings) {
        if (we::holdsValue(setting.type)) held.push_back(std::move(setting));
    }
    return held;
}

}  // namespace

std::string sceneProjectFile(const std::string& folder) { return inFolder(folder, we::kProjectName); }

std::vector<we::Setting> sceneDeclaredSettings(const std::string& folder) {
    return holdingValues(readSceneProject(folder).project.settings);
}

SceneItem openSceneItem(const std::string& folder) {
    const std::string projectFile = sceneProjectFile(folder);
    SceneProject read = readSceneProject(folder);
    // "scene.json" in scene.pkg, "gifscene.json" in gifscene.pkg: the package is named after the file.
    const std::string& sceneFile = read.project.file;
    const std::optional<std::string> packageName = we::scenePackageName(sceneFile);
    if (!packageName) refuse("project.json does not name the scene's file as a .json file in its package", projectFile);
    const std::string packageFile = inFolder(folder, *packageName);
    UniqueFd packageFd = openItemFile(packageFile);
    const FileIdentity packageIdentity = identityOf(packageFd.get(), packageFile);
    const std::filesystem::path realPackage = realPathOf(packageFd.get(), packageFile);
    auto package = we::Package::open(std::move(packageFd));
    if (!package) refuse(package.error(), packageFile);
    UniqueFd assets = openAssets(realPackage, folder);

    return SceneItem{{read.identity, packageIdentity}, holdingValues(std::move(read.project.settings)), sceneFile,
                     we::SceneFiles(std::move(*package), std::move(assets)), std::move(read.project.unmet)};
}

we::Scene readSceneOf(const SceneItem& item, const std::string& folder) {
    auto scene = we::readScene(item.files, item.sceneFile);
    if (!scene) refuse(scene.error(), folder);
    return std::move(*scene);
}

std::vector<we::Setting> sceneSettings(std::span<const we::Setting> declared, const WallpaperProperties& properties,
                                       int& ignored) {
    std::vector<we::Setting> settings(declared.begin(), declared.end());
    std::string key;
    for (we::Setting& setting : settings) {
        key.assign(kSceneSettingPrefix);
        key += setting.name;
        const auto given = properties.find(key);
        if (given == properties.end()) continue;
        if (auto value = valueFor(setting, given->second)) {
            setting.value = std::move(*value);
        } else {
            ++ignored;
        }
    }
    return settings;
}

bool sceneSettingsDiffer(const WallpaperProperties& a, const WallpaperProperties& b) {
    const auto differs = [](const WallpaperProperties& from, const WallpaperProperties& in) {
        return std::ranges::any_of(from, [&in](const auto& entry) {
            if (!isSceneSettingKey(entry.first)) return false;
            const auto other = in.find(entry.first);
            return other == in.end() || other->second != entry.second;
        });
    };
    return differs(a, b) || differs(b, a);
}

std::filesystem::path defaultShaderCompilerPath() { return besideThisProgram(kCompilerName); }

std::filesystem::path defaultSceneScriptsPath() { return besideThisProgram(kScriptsName); }

std::filesystem::path defaultAlbumPicturePath() { return besideThisProgram(kAlbumPictureName); }

}  // namespace wallpaperx
