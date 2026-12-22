// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Steam's own list of its library folders, steamapps/libraryfolders.vdf, in Steam's text key-value
// format. Standard library only.

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace wallpaperx::steam {

// Where Wallpaper Engine is installed, in a library's steamapps folder.
inline constexpr const char* kWallpaperEngineInSteamapps = "common/wallpaper_engine";

inline constexpr const char* kLibraryListName = "libraryfolders.vdf";
inline constexpr std::size_t kMaxLibraryListBytes = 1 << 20;

// One key and either a text value or a block of further keys, in the file's order. Keys repeat.
struct KeyValue {
    std::string key;
    std::variant<std::string, std::vector<KeyValue>> value;
};

// Keys and values are double-quoted strings (\\, \", \n and \t escaped) or bare words; a block is
// braces; // starts a comment running to the end of the line. The error is a sentence.
std::expected<std::vector<KeyValue>, std::string> parseKeyValues(std::string_view text);

// The "path" of each block inside the top-level "libraryfolders" block, and each path a numbered key
// there names directly (Steam's older layout), in the file's order, keys compared without case.
// Paths that are not absolute are left out.
std::expected<std::vector<std::string>, std::string> libraryFolders(std::string_view vdf);

// The libraries of the Steam in `root`, whose list reads `vdf`: `root`, which is one itself, then
// libraryFolders(), each path once as written.
std::expected<std::vector<std::string>, std::string> librariesOf(const std::string& root, std::string_view vdf);

// <root>/steamapps/libraryfolders.vdf.
std::string libraryListOf(const std::string& root);
// <library>/steamapps/common/wallpaper_engine.
std::string wallpaperEngineInstallOf(const std::string& library);

// Which library's Wallpaper Engine is used, by the daemon and the app alike: the first with both of these, else the first
// with the assets alone. An uninstall or a move to another library can leave the folder behind, while a copy made by
// hand has no record. Neither counts where refusedTypeAtPath() (refused_filesystem.h) refuses its filesystem, nor does
// any library known only from a Steam folder it refuses.
// Of a library's steamapps folder, not of the library, which may spell it another way.
// <steamapps>/common/wallpaper_engine/assets, the files a scene needs; it counts when it can be opened as a folder.
std::string wallpaperEngineAssetsIn(const std::string& steamapps);
// <steamapps>/appmanifest_431960.acf, Steam's record of the install: there, as a file, exactly while it is installed.
std::string wallpaperEngineRecordIn(const std::string& steamapps);

// The folders a user's Steam may live in, existing or not, for the home folder `home` and the data folder
// `dataHome` ($XDG_DATA_HOME, or its default). Links not resolved, so two may be one folder. Flatpak's Steam is not
// among them.
std::vector<std::string> rootCandidates(const std::string& home, const std::string& dataHome);

} // namespace wallpaperx::steam
