// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonObject>
#include <QString>

namespace wallpaperx {

// The JSON files the app keeps what the user left in, in $XDG_STATE_HOME/wallpaperx.
QString stateFilePath(QLatin1StringView name);

// Empty where there is no such file. One that cannot be read, or holds no JSON object, is moved aside, to its name with
// ".unreadable" after it, so the next write does not replace it; then empty too, with a warning that names both.
QJsonObject readStateFile(const QString& file);

// Whole or not at all, its folder made where it is missing. A failure is only warned of.
void writeStateFile(const QString& file, const QJsonObject& kept);

} // namespace wallpaperx
