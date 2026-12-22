// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_wallpaper.h"

#include "ascii_case.h"
#include "daemon/we_compat/package.h"
#include "unique_fd.h"
#include "vulkan/gpu_fault.h"
#include "wallpaper_file.h"
#include "wallpaper_manifest.h"

#include <algorithm>
#include <cerrno>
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

// The install's assets folder for a package really at `package`, or empty when that is not inside a
// Steam library's Workshop folder for Wallpaper Engine. The names as Steam for Linux writes them,
// but `steamapps` in any letter case: this is the real path, and libraries exist whose folder is
// "SteamApps" behind a link of the usual name.
std::filesystem::path assetsFolderFor(const std::filesystem::path& package) {
    const std::filesystem::path item = package.parent_path();
    const std::filesystem::path app = item.parent_path();
    const std::filesystem::path content = app.parent_path();
    const std::filesystem::path workshop = content.parent_path();
    const std::filesystem::path steamapps = workshop.parent_path();
    if (app.filename() != we::kAppId || content.filename() != "content" || workshop.filename() != "workshop" ||
        !equalsIgnoringAsciiCase(steamapps.filename().native(), "steamapps")) {
        return {};
    }
    return steamapps / "common" / "wallpaper_engine" / "assets";
}

UniqueFd openAssets(const std::filesystem::path& package, const std::string& folder) {
    const std::filesystem::path assets = assetsFolderFor(package);
    if (assets.empty()) {
        refuse("the item is not in a Steam library's Workshop folder (steamapps/workshop/content/" + std::string(we::kAppId) +
                   "), so Wallpaper Engine's own files, which a scene needs, cannot be found from it",
               folder);
    }
    if (const std::string type = refusedFilesystemOf(assets.string(), kComponent); !type.empty()) {
        refuse(refusedFilesystemReason(type), assets.string());
    }
    const int fd = ::open(assets.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) return UniqueFd(fd);
    const int failed = errno;
    if (isResourceShortage(failed)) throwShortage(failed, assets.string());
    refuse(std::string("Wallpaper Engine's own files, which a scene needs, cannot be opened (") + std::strerror(failed) +
               "); it must be installed in the Steam library that holds the item",
           assets.string());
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
                     we::SceneFiles(std::move(*package), std::move(assets))};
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
