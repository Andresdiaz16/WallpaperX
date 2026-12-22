// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonObject>
#include <QString>

namespace wallpaperx {

// The JSON files the app keeps what the user left in, in $XDG_STATE_HOME/wallpaperx.
QString stateFilePath(QLatin1StringView name);

// Empty where there is no such file, and, with a warning that names it, where it cannot be read or holds no JSON object:
// the next write replaces it.
QJsonObject readStateFile(const QString& file);

// Whole or not at all, its folder made where it is missing. A failure is only warned of.
void writeStateFile(const QString& file, const QJsonObject& kept);

} // namespace wallpaperx
