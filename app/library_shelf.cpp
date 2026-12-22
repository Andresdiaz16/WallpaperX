// SPDX-License-Identifier: GPL-3.0-or-later

#include "library_shelf.h"

#include "daemon_client.h"
#include "state_file.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <array>
#include <functional>
#include <utility>

namespace wallpaperx {

namespace {

constexpr QLatin1StringView kOrder("order");
constexpr QLatin1StringView kFavourites("favourites");
constexpr QLatin1StringView kSet("set");
constexpr QLatin1StringView kSeen("seen");

// In the file, by Order's value.
constexpr std::array<QLatin1StringView, 4> kOrderNames{QLatin1StringView("name"), QLatin1StringView("added"),
                                                       QLatin1StringView("set"), QLatin1StringView("kind")};

QHash<QString, qint64> readDates(const QJsonObject& kept)
{
    QHash<QString, qint64> dates;
    for (auto it = kept.begin(); it != kept.end(); ++it) {
        if (it.value().isDouble()) {
            dates.insert(it.key(), it.value().toInteger());
        }
    }
    return dates;
}

QJsonObject writeDates(const QHash<QString, qint64>& dates)
{
    QJsonObject kept;
    for (auto it = dates.begin(); it != dates.end(); ++it) {
        kept.insert(it.key(), it.value());
    }
    return kept;
}

int kindRank(const QString& type)
{
    if (type == u"scene") return 0;
    if (type == u"video") return 1;
    if (type == u"static") return 2;
    return 3;
}

} // namespace

QString defaultLibraryShelfFile()
{
    return stateFilePath(QLatin1StringView("library.json"));
}

LibraryShelf::LibraryShelf(LibraryManager& library, const DaemonClient& daemon, QString file, QObject* parent)
    : QObject(parent),
      m_library(library),
      m_daemon(daemon),
      m_file(std::move(file))
{
    const QJsonObject kept = readStateFile(m_file);
    if (const auto order = std::ranges::find(kOrderNames, kept.value(kOrder).toString()); order != kOrderNames.end()) {
        m_order = Order(order - kOrderNames.begin());
    }
    for (const QJsonValue& path : kept.value(kFavourites).toArray()) {
        if (path.isString()) {
            m_favourites.insert(path.toString());
        }
    }
    m_set = readDates(kept.value(kSet).toObject());
    const QJsonObject seen = kept.value(kSeen).toObject();
    for (auto it = seen.begin(); it != seen.end(); ++it) {
        if (it.value().isString()) {
            m_seen.insert(it.key(), it.value().toString());
        }
    }
    connect(&m_library, &LibraryManager::wallpapersChanged, this, [this] {
        follow();
        arrange();
        emit wallpapersTaken();
    });
    // For every setting of the daemon's too, which none of the rows depend on.
    connect(&m_daemon, &DaemonClient::statusChanged, this, [this] {
        if (follow() && m_order == Order::RecentlySet) {
            arrange();
        }
    });
    follow();
    arrange();
}

QStringList LibraryShelf::favourites() const
{
    QStringList sorted(m_favourites.begin(), m_favourites.end());
    sorted.sort();
    return sorted;
}

void LibraryShelf::setOrder(Order order)
{
    if (m_order == order) {
        return;
    }
    m_order = order;
    save();
    arrange();
    emit orderChanged();
}

void LibraryShelf::setFavourite(const QString& filePath, bool favourite)
{
    if (filePath.isEmpty() || m_favourites.contains(filePath) == favourite) {
        return;
    }
    if (favourite) {
        m_favourites.insert(filePath);
    } else {
        m_favourites.remove(filePath);
    }
    save();
    emit favouritesChanged();
}

void LibraryShelf::noteSet(const QString& filePath, const QString& connector)
{
    if (m_seen.value(connector) != filePath) {
        return;
    }
    m_set.insert(filePath, QDateTime::currentMSecsSinceEpoch());
    save();
    if (m_order == Order::RecentlySet) {
        arrange();
    }
}

bool LibraryShelf::follow()
{
    if (m_daemon.state() != DaemonClient::State::Ready) {
        return false;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const QVariantMap screens = m_daemon.screenWallpapers();
    QSet<QString> onScreens;
    bool changed = false;
    for (auto it = screens.begin(); it != screens.end(); ++it) {
        const QString path = it.value().toMap().value(QStringLiteral("path")).toString();
        QString filePath = m_seen.value(it.key());
        if (filePath.isEmpty() || !isPathOf(path, filePath)) {
            filePath = m_library.wallpaperHolding(path).filePath;
            if (filePath.isEmpty()) {
                changed |= m_seen.remove(it.key());
                continue;
            }
            m_seen.insert(it.key(), filePath);
            m_set.insert(filePath, now);
            changed = true;
        }
        onScreens.insert(filePath);
    }
    if (changed) {
        save();
    }
    if (m_onScreens != onScreens) {
        m_onScreens = std::move(onScreens);
        changed = true;
    }
    return changed;
}

void LibraryShelf::arrange()
{
    QList<Wallpaper> rows = m_library.wallpapers();
    // The library lists them by name, and those alike in what is sorted by keep that order.
    switch (m_order) {
    case Order::Name:
        break;
    case Order::RecentlyAdded:
        std::ranges::stable_sort(rows, std::ranges::greater{}, &Wallpaper::folderCreatedNs);
        break;
    case Order::RecentlySet:
        // On a screen or not, then when it was set, never being earliest.
        std::ranges::stable_sort(rows, std::ranges::greater{}, [this](const Wallpaper& wallpaper) {
            return std::pair(m_onScreens.contains(wallpaper.filePath), m_set.value(wallpaper.filePath, -1));
        });
        break;
    case Order::Kind:
        std::ranges::stable_sort(rows, {}, [](const Wallpaper& wallpaper) { return kindRank(wallpaper.type); });
        break;
    }
    m_model.assign(std::move(rows));
}

void LibraryShelf::save() const
{
    QJsonObject kept;
    kept.insert(kOrder, kOrderNames[std::size_t(m_order)]);
    kept.insert(kFavourites, QJsonArray::fromStringList(favourites()));
    kept.insert(kSet, writeDates(m_set));
    QJsonObject seen;
    for (auto it = m_seen.begin(); it != m_seen.end(); ++it) {
        seen.insert(it.key(), it.value());
    }
    kept.insert(kSeen, seen);
    writeStateFile(m_file, kept);
}

} // namespace wallpaperx
