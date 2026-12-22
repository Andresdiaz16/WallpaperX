// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

namespace wallpaperx {

// How the user left the app's window, kept in $XDG_STATE_HOME/wallpaperx/window.json: {"panel_width": 420}. Read once
// when built, and written at each change.
class WindowSettings : public QObject {
    Q_OBJECT
    QML_ELEMENT
    // How wide the side panel is, in the window's pixels; 0 while none is kept, as where the file has no number for it.
    // As read: the window limits it to what the panel can have.
    Q_PROPERTY(double panelWidth READ panelWidth WRITE setPanelWidth NOTIFY panelWidthChanged)

public:
    explicit WindowSettings(QObject* parent = nullptr);

    double panelWidth() const { return m_panelWidth; }
    void setPanelWidth(double width);

signals:
    void panelWidthChanged();

private:
    void save() const;

    QString m_file;
    double m_panelWidth;
};

} // namespace wallpaperx
