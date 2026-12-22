// SPDX-License-Identifier: GPL-3.0-or-later

#include "remembered_settings.h"

#include "../state_file.h"

#include <utility>

namespace wallpaperx {

namespace {

constexpr int kSaveDelayMs = 1000;

} // namespace

RememberedSettings::RememberedSettings(QString file)
    : m_file(std::move(file))
{
    m_saveDue.setSingleShot(true);
    m_saveDue.setInterval(kSaveDelayMs);
    QObject::connect(&m_saveDue, &QTimer::timeout, &m_saveDue, [this] { save(); });

    const QJsonObject screens = readStateFile(m_file);
    for (auto screen = screens.begin(); screen != screens.end(); ++screen) {
        const QJsonObject wallpapers = screen->toObject();
        for (auto wallpaper = wallpapers.begin(); wallpaper != wallpapers.end(); ++wallpaper) {
            if (QVariantMap values = wallpaper->toObject().toVariantMap(); !values.isEmpty()) {
                m_values[screen.key()].insert(wallpaper.key(), std::move(values));
            }
        }
    }
}

RememberedSettings::~RememberedSettings()
{
    if (m_saveDue.isActive()) {
        save();
    }
}

QVariantMap RememberedSettings::values(const QString& connector, const QString& wallpaperPath) const
{
    return m_values.value(connector).value(wallpaperPath);
}

void RememberedSettings::remember(const QString& connector, const QString& wallpaperPath, const QVariantMap& changed)
{
    if (values(connector, wallpaperPath) == changed) {
        return;
    }
    if (changed.isEmpty()) {
        auto screen = m_values.find(connector);
        screen->remove(wallpaperPath);
        if (screen->isEmpty()) {
            m_values.erase(screen);
        }
    } else {
        m_values[connector].insert(wallpaperPath, changed);
    }
    m_saveDue.start();
}

void RememberedSettings::save()
{
    m_saveDue.stop();
    QJsonObject screens;
    for (auto screen = m_values.cbegin(); screen != m_values.cend(); ++screen) {
        QJsonObject wallpapers;
        for (auto wallpaper = screen->cbegin(); wallpaper != screen->cend(); ++wallpaper) {
            wallpapers.insert(wallpaper.key(), QJsonObject::fromVariantMap(*wallpaper));
        }
        screens.insert(screen.key(), wallpapers);
    }
    writeStateFile(m_file, screens);
}

QString defaultRememberedSettingsFile()
{
    return stateFilePath(QLatin1StringView("screen-settings.json"));
}

} // namespace wallpaperx
