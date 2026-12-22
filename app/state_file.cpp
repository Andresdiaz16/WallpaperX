// SPDX-License-Identifier: GPL-3.0-or-later

#include "state_file.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QStandardPaths>

namespace wallpaperx {

QString stateFilePath(QLatin1StringView name)
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) + QStringLiteral("/wallpaperx/") + name;
}

QJsonObject readStateFile(const QString& file)
{
    QFile in(file);
    if (!in.open(QIODevice::ReadOnly)) {
        if (in.exists()) {
            qWarning("wallpaperx: %s could not be read: %s", qUtf8Printable(file), qUtf8Printable(in.errorString()));
        }
        return {};
    }
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(in.readAll(), &error);
    if (!doc.isObject()) {
        qWarning("wallpaperx: %s is not a settings file (%s); starting without it", qUtf8Printable(file),
                 qUtf8Printable(error.errorString()));
        return {};
    }
    return doc.object();
}

void writeStateFile(const QString& file, const QJsonObject& kept)
{
    QDir().mkpath(QFileInfo(file).path());
    QSaveFile out(file);
    if (!out.open(QIODevice::WriteOnly) || out.write(QJsonDocument(kept).toJson(QJsonDocument::Compact)) < 0 || !out.commit()) {
        qWarning("wallpaperx: %s could not be written: %s", qUtf8Printable(file), qUtf8Printable(out.errorString()));
    }
}

} // namespace wallpaperx
