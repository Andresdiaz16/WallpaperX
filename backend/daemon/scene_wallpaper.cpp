// SPDX-License-Identifier: GPL-2.0-or-later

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
constexpr std::string_view kSceneSuffix = ".json";
constexpr const char* kCompilerName = "wallpaperx-shader-compiler";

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

// The setting types that carry a value. valueFor() has a case for each type too, and a type
// missing from either switch does not compile (-Werror=switch on this file).
bool holdsValue(we::Setting::Type type) {
    using enum we::Setting::Type;
    switch (type) {
    case Color:
    case Bool:
    case Slider:
    case Combo:
    case TextInput:
        return true;
    case Text:
    case Group:
    case SceneTexture:
    case Label:
    case Unknown:
        return false;
    }
    return false;
}

// The value `given` is for `setting`, or nothing when it is not one of its kind.
std::optional<we::Setting::Value> valueFor(const we::Setting& setting, const PropertyValue& given) {
    using enum we::Setting::Type;
    const std::string* text = std::get_if<std::string>(&given);
    switch (setting.type) {
    case Slider:
        if (const double* number = std::get_if<double>(&given)) {
            return setting.minimum <= setting.maximum ? std::clamp(*number, setting.minimum, setting.maximum) : *number;
        }
        return std::nullopt;
    case Bool:
        if (const bool* flag = std::get_if<bool>(&given)) return *flag;
        return std::nullopt;
    case Color: {
        // Text under a scene's key is kept as written, so this is where "#rrggbb" becomes a colour.
        std::optional<Colour> colour = text != nullptr ? parseColour(*text) : std::nullopt;
        if (const auto* held = std::get_if<Colour>(&given)) colour = *held;
        if (!colour) return std::nullopt;
        return we::Setting::Rgb{colour->red / 255.0, colour->green / 255.0, colour->blue / 255.0};
    }
    case Combo:
        if (text != nullptr && std::ranges::contains(setting.options, *text, &we::Setting::Option::value)) return *text;
        return std::nullopt;
    case TextInput:
        if (text != nullptr) return *text;
        return std::nullopt;
    case Text:
    case Group:
    case SceneTexture:
    case Label:
    case Unknown:
        return std::nullopt;
    }
    return std::nullopt;
}

std::string inFolder(const std::string& folder, std::string_view name) {
    std::string file = folder;
    if (!file.ends_with('/')) file += '/';
    file += name;
    return file;
}

}  // namespace

std::string sceneProjectFile(const std::string& folder) { return inFolder(folder, we::kProjectName); }

SceneItem openSceneItem(const std::string& folder) {
    const std::string projectFile = sceneProjectFile(folder);
    const UniqueFd projectFd = openItemFile(projectFile);
    const FileIdentity projectIdentity = identityOf(projectFd.get(), projectFile);
    auto project = we::parseProject(readProject(projectFd.get(), projectFile));
    if (!project) refuse(project.error(), projectFile);
    if (project->kind != we::Project::Kind::Scene) refuse("the item is not a scene", projectFile);
    // "scene.json" in scene.pkg, "gifscene.json" in gifscene.pkg: the package is named after the file.
    const std::string& sceneFile = project->file;
    if (sceneFile.size() <= kSceneSuffix.size() || !sceneFile.ends_with(kSceneSuffix) ||
        sceneFile.find('/') != std::string::npos) {
        refuse("project.json does not name the scene's file as a .json file in its package", projectFile);
    }
    const std::string packageFile = inFolder(folder, sceneFile.substr(0, sceneFile.size() - kSceneSuffix.size()) + ".pkg");
    UniqueFd packageFd = openItemFile(packageFile);
    const FileIdentity packageIdentity = identityOf(packageFd.get(), packageFile);
    const std::filesystem::path realPackage = realPathOf(packageFd.get(), packageFile);
    auto package = we::Package::open(std::move(packageFd));
    if (!package) refuse(package.error(), packageFile);
    UniqueFd assets = openAssets(realPackage, folder);

    SceneItem item{{projectIdentity, packageIdentity}, {}, sceneFile, we::SceneFiles(std::move(*package), std::move(assets))};
    for (we::Setting& setting : project->settings) {
        if (holdsValue(setting.type)) item.declared.push_back(std::move(setting));
    }
    return item;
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

std::filesystem::path defaultShaderCompilerPath() {
    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path() : exe.parent_path() / kCompilerName;
}

}  // namespace wallpaperx
