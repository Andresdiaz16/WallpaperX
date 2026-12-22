// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import WallpaperX
import WallpaperXStyle

// The logo in the window's corner and the screens as the desktop arranges them, as large as fit clear of it, over the
// window's tint. It scrolls with the library.
Item {
    id: root

    required property KScreenClient kscreen
    // As MonitorPicker takes them.
    required property var shown
    required property bool shownKnown

    // As MonitorPicker's.
    signal selectedAgain

    MonitorPicker {
        id: picker

        x: 24
        y: 20
        width: root.width - 2 * x
        height: root.height - y
        // As far from the logo as from the window's edges.
        corner: Qt.size(logo.x + logo.width, logo.y + logo.height)
        kscreen: root.kscreen
        shown: root.shown
        shownKnown: root.shownKnown
        onSelectedAgain: root.selectedAgain()
    }
    Image {
        id: logo

        x: picker.x
        y: (Theme.logoRowHeight - height) / 2
        sourceSize.height: 22
        source: Theme.appLogo

        Accessible.role: Accessible.Graphic
        Accessible.name: qsTr("WallpaperX")
    }
    Rectangle {
        anchors.bottom: parent.bottom
        width: parent.width
        height: 1
        color: Theme.glassEdge
    }
}
