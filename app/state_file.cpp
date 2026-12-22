// SPDX-License-Identifier: GPL-3.0-or-later

#include "state_file.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QStandardPaths>

namespace wallpaperx {

namespace {

void setAside(const QString& file, const QString& why)
{
    // QFile::rename replaces nothing, so an earlier one's name is taken.
    QString aside = file + QStringLiteral(".unreadable");
    for (int n = 2; QFileInfo::exists(aside); ++n) {
        aside = file + QStringLiteral(".unreadable-%1").arg(n);
    }
    const bool moved = QFile::rename(file, aside);
    qWarning("wallpaperx: %s is not a file the app can use (%s); starting without it. It is %s %s", qUtf8Printable(file), qUtf8Printable(why),
             moved ? "kept as" : "left where it is, as it could not be moved to", qUtf8Printable(aside));
}

} // namespace

QString stateFilePath(QLatin1StringView name)
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) + QStringLiteral("/wallpaperx/") + name;
}

QJsonObject readStateFile(const QString& file)
{
    QFile in(file);
    if (!in.open(QIODevice::ReadOnly)) {
        if (in.exists()) {
            setAside(file, in.errorString());
        }
        return {};
    }
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(in.readAll(), &error);
    if (!doc.isObject()) {
        in.close();
        setAside(file, error.error == QJsonParseError::NoError ? QStringLiteral("it holds no JSON object") : error.errorString());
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
