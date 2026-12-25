// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A Wallpaper Engine scene item as the daemon applies it: the folder's project.json and package, the
// install's built-in assets, and the item's settings at the values a wallpaper's properties give.

#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/scene_files.h"
#include "record_file.h"
#include "wallpaper_properties.h"
#include "we_project.h"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace wallpaperx {

// What the item's two files were when opened: a screen shares a scene only while its path still
// names these.
struct SceneItemFiles {
    FileIdentity project;
    FileIdentity package;
    bool operator==(const SceneItemFiles&) const = default;
};

struct SceneItem {
    SceneItemFiles opened;
    // project.json's settings that hold a value, each at the item's own.
    std::vector<we::Setting> declared;
    // project.json's "file", inside the package.
    std::string sceneFile;
    we::SceneFiles files;
    // What project.json asks for and is not done.
    we::UnmetList unmet;
};

// `folder`/project.json, the file a scene wallpaper's request is checked against.
std::string sceneProjectFile(const std::string& folder);

// Opens the item in `folder`: project.json and the package named after its scene file, each through
// openWallpaper(), and a Wallpaper Engine's assets folder, chosen as shared/steam_libraries.h states
// it. The Steam library the package is really in comes first -- for a package at
// <library>/steamapps/workshop/content/431960/<item>/ -- as Steam keeps an app's Workshop items in the
// library the app is installed in; then those this user's Steam lists, which is all there is for a
// package anywhere else, as one the app imported is. A library on a filesystem wallpapers are not
// read from is passed over.
// Throws WallpaperContentError, a sentence ending in the file at fault, for an item that is not a
// readable scene, whose real location cannot be read or for which no install is found, and
// ResourceExhausted when the daemon is out of descriptors or memory.
SceneItem openSceneItem(const std::string& folder);

// What openSceneItem() would give as SceneItem::declared, from project.json alone. Throws as it does.
std::vector<we::Setting> sceneDeclaredSettings(const std::string& folder);

// The item's scene description, read from its package: left out of openSceneItem() so a screen that
// joins a scene already built does not read it. Throws WallpaperContentError as openSceneItem() does.
we::Scene readSceneOf(const SceneItem& item, const std::string& folder);

// `declared` with each value replaced by what `properties` holds under kSceneSettingPrefix and the
// setting's name, when that is a value of the setting's kind: a number for a slider, held within its
// range; a boolean for a checkbox; a colour, or text reading "#rrggbb", for a colour; one of its
// options' values, exactly as the item writes it, for a choice; text for a text input. Any other
// value leaves the item's own, and adds one to `ignored`.
std::vector<we::Setting> sceneSettings(std::span<const we::Setting> declared, const WallpaperProperties& properties,
                                       int& ignored);

// Whether the two hold different values for any scene setting.
bool sceneSettingsDiffer(const WallpaperProperties& a, const WallpaperProperties& b);

// wallpaperx-shader-compiler beside this executable, which is where both the build and the install
// put it; empty when the executable cannot be named.
std::filesystem::path defaultShaderCompilerPath();
// wallpaperx-scene-scripts, the same way.
std::filesystem::path defaultSceneScriptsPath();
// wallpaperx-album-picture, the same way.
std::filesystem::path defaultAlbumPicturePath();

}  // namespace wallpaperx
