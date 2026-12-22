// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Wallpaper Engine's Workshop items, found through Steam's own list of its library folders and read
// where Steam keeps them, and the reading of one brought into the library. Nothing here writes to a Steam folder.

#include "wpx_package.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

#include <expected>
#include <optional>

namespace wallpaperx {

// This user's steam::rootCandidates(), each once, links resolved.
QStringList defaultSteamRoots();

// <root>/steamapps, which holds libraryfolders.vdf.
QString steamAppsFolder(const QString& root);
// <root>/steamapps/libraryfolders.vdf.
QString libraryListOf(const QString& root);
bool isLibraryListName(QByteArrayView name);

// The library folders `root`'s libraryfolders.vdf lists, `root` first and as given; only `root` when
// it has no list. Each once, links resolved before they are compared, those listed given resolved
// when they exist. Reads the disk, so never on the GUI thread. The error is a sentence naming the
// list: it is there and cannot be read.
std::expected<QStringList, QString> steamLibrariesOf(const QString& root);

// <library>/steamapps/workshop/content/431960, where Steam keeps Wallpaper Engine's Workshop items.
QString workshopItemsOf(const QString& library);
// The Wallpaper Engine in one library. The daemon draws scenes with the first of the best kind there is, as shared/ states
// it.
struct EngineInstall {
    // Worst first. Refused: its files are there, on a filesystem the daemon does not read from. Recorded: Steam's own
    // record says it is installed too.
    enum class Kind { None, Refused, Unrecorded, Recorded };
    Kind kind = Kind::None;
    // Its own folder; empty for None.
    QString folder;
    // Refused only: a sentence saying why.
    QString refusal;
    bool usable() const { return kind >= Kind::Unrecorded; }
    friend bool operator==(const EngineInstall&, const EngineInstall&) = default;
};
// Of `library`, as the list of the Steam folder `root` names it. Reads the disk, so never on the GUI thread.
EngineInstall engineInstallIn(const QString& root, const QString& library);

// The Workshop item folder `name` in `parent` (a descriptor, or AT_FDCWD), shown as `path`. A video
// is usable as a WallpaperX video, its sound probed unless `known` has the answer; a scene as type
// "scene", set by its folder, with its settings as we::sceneProperties() offers them. A malformed or
// left-out setting is only logged, and not logged again when `lastRead` is the stamp of the
// project.json it was logged for. An item that cannot be used, any other kind included, is listed with
// why; once its project.json is read, with its title, tags and preview too, and a scene with its type.
Wallpaper readWorkshopItem(int parent, const QByteArray& name, const QString& path, const KnownAudio& known = {},
                           std::optional<FileStamp> lastRead = std::nullopt);
// Whether the folder `name` in `parent` holds a project.json and no wallpaper.json: a Wallpaper Engine wallpaper
// brought into the library's own folder. False for a link.
bool isWallpaperEngineFolder(int parent, const QByteArray& name);
// The stamp of the project.json each usable row of `previous` was read from, by path: readWorkshopItem()'s `lastRead`.
QHash<QString, FileStamp> projectStamps(const QList<Wallpaper>& previous);

struct WorkshopScan {
    struct Unread {
        QString folder;
        QString problem;
    };
    // Not sorted.
    QList<Wallpaper> items;
    // Each folder that could not be listed, which adds no item, with a sentence saying why.
    QList<Unread> unread;
};
// Every item in each of `itemFolders`; a setting problem `previous` already listed it usable with is
// not logged again.
WorkshopScan scanWorkshop(const QStringList& itemFolders, const QList<Wallpaper>& previous = {});

} // namespace wallpaperx
