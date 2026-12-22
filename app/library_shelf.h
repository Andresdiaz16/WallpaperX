// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "library_manager.h"

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QtQml/qqmlregistration.h>

namespace wallpaperx {

class DaemonClient;

// What the user keeps about the library's wallpapers besides the wallpapers: which are favourites, when each was last
// set, and the order the library is shown in. Kept by path in `file`, for a wallpaper gone from the library too, and
// written at each change. A file that cannot be read is set aside, and nothing is kept from it.
class LibraryShelf : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Created by the application with the library it arranges.")
    Q_PROPERTY(Order order READ order WRITE setOrder NOTIFY orderChanged)
    // Sorted, so a binding sees a change only when the set changes.
    Q_PROPERTY(QStringList favourites READ favourites NOTIFY favouritesChanged)
    // The library's wallpapers in `order`; a view keeps its place when one row changes.
    Q_PROPERTY(QAbstractItemModel* model READ model CONSTANT)

public:
    // Name: as the library lists them. RecentlyAdded: the folder created last first. RecentlySet: those on a screen now,
    // then the rest, each the latest first, then those never set by name. Kind: scenes, videos, then pictures, then any other kind, each by name.
    enum class Order { Name, RecentlyAdded, RecentlySet, Kind };
    Q_ENUM(Order)

    // `library` and `daemon` must outlive this.
    LibraryShelf(LibraryManager& library, const DaemonClient& daemon, QString file, QObject* parent = nullptr);

    Order order() const { return m_order; }
    void setOrder(Order order);
    QStringList favourites() const;
    QAbstractItemModel* model() { return &m_model; }

    Q_INVOKABLE void setFavourite(const QString& filePath, bool favourite);
    // The daemon took `filePath` for the screen `connector` now. Dates only one set again where it already shows, which
    // the daemon's status does not tell; any other is dated once that shows it there.
    void noteSet(const QString& filePath, const QString& connector);

signals:
    void orderChanged();
    void favouritesChanged();
    // `model` holds the library's new list. Not told of a change of order alone.
    void wallpapersTaken();

private:
    // What the screens show, as the daemon says: now as the date of each wallpaper come to one since the last time, whatever
    // set it there. Whether that can change the order. While the daemon is away, all stays as it last was.
    bool follow();
    void arrange();
    void save() const;

    LibraryManager& m_library;
    const DaemonClient& m_daemon;
    QString m_file;
    Order m_order = Order::Name;
    QSet<QString> m_favourites;
    // Milliseconds since the epoch, by path.
    QHash<QString, qint64> m_set;
    // By connector, the wallpaper last seen there, by path; kept in the file, for what was set while the app was closed. A
    // screen the daemon no longer names keeps its own, so its return is no new setting; one showing what the library does
    // not list has none, so that is dated once listed.
    QHash<QString, QString> m_seen;
    // Those of `m_seen` on the screens named at the latest follow().
    QSet<QString> m_onScreens;
    WallpaperListModel m_model;
};

// $XDG_STATE_HOME/wallpaperx/library.json.
QString defaultLibraryShelfFile();

} // namespace wallpaperx
