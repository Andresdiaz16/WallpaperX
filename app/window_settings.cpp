// SPDX-License-Identifier: GPL-3.0-or-later

#include "window_settings.h"

#include "state_file.h"

namespace wallpaperx {

namespace {

constexpr QLatin1StringView kPanelWidth("panel_width");

} // namespace

WindowSettings::WindowSettings(QObject* parent)
    : QObject(parent),
      m_file(stateFilePath(QLatin1StringView("window.json"))),
      m_panelWidth(readStateFile(m_file).value(kPanelWidth).toDouble())
{
}

void WindowSettings::setPanelWidth(double width)
{
    if (m_panelWidth == width) {
        return;
    }
    m_panelWidth = width;
    save();
    emit panelWidthChanged();
}

void WindowSettings::save() const
{
    QJsonObject kept;
    if (m_panelWidth > 0) {
        kept.insert(kPanelWidth, m_panelWidth);
    }
    writeStateFile(m_file, kept);
}

} // namespace wallpaperx
