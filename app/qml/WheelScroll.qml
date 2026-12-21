// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperXStyle

// A column of controls, scrolled where it does not fit, by the wheel as ViewWheel moves it.
ScrollView {
    id: root

    default property alias entries: column.data
    // How far the window's own resize edge reaches into it at its right, which the scroll bar keeps clear of.
    property real windowEdgeRight: 0

    barInset: root.windowEdgeRight
    contentWidth: root.availableWidth

    Item {
        width: root.availableWidth
        implicitHeight: column.implicitHeight

        ColumnLayout {
            id: column

            width: parent.width
            spacing: 8
        }
        ViewWheel {
            anchors.fill: parent
            view: root.contentItem as Flickable
        }
    }
}
