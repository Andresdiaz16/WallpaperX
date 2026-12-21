// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import WallpaperX
import WallpaperXStyle

// The screens as the desktop arranges them, as large as fit, over the window's tint. It scrolls with the library.
Item {
    id: root

    required property KScreenClient kscreen
    // As MonitorPicker takes them.
    required property var shown
    required property bool shownKnown

    MonitorPicker {
        x: 24
        y: 14
        width: root.width - 48
        height: root.height - 14 - 10
        kscreen: root.kscreen
        shown: root.shown
        shownKnown: root.shownKnown
    }
    Rectangle {
        anchors.bottom: parent.bottom
        width: parent.width
        height: 1
        color: Theme.glassEdge
    }
}
