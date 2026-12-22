// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T
import WallpaperXStyle

// A heart, filled in the logo's red once `marked`: a wallpaper kept among the favourites. Clicked, it asks for the
// opposite; `marked` follows only once that is so.
T.Button {
    id: control

    property bool marked
    // Over a picture, on a dark disc; else in a box as a button is.
    property bool onPicture: false
    property real glyphSize: 14

    implicitWidth: 28
    implicitHeight: 28
    padding: 0
    hoverEnabled: true
    text: control.marked ? qsTr("Remove from favourites") : qsTr("Add to favourites")

    T.ToolTip.visible: control.hovered
    T.ToolTip.text: control.text

    contentItem: Item {
        Glyph {
            anchors.centerIn: parent
            implicitWidth: control.glyphSize
            implicitHeight: control.glyphSize
            kind: "heart"
            filled: control.marked
            color: control.marked ? Theme.logoRed
                : control.hovered || control.down ? Theme.text
                : control.onPicture ? Theme.onPicture : Theme.mutedText
        }
    }
    background: Rectangle {
        radius: control.onPicture ? width / 2 : Theme.radius
        color: control.onPicture ? Theme.tag : control.down || control.hovered ? Theme.hover : Theme.field
        border.width: control.onPicture ? 0 : 1
        border.color: Theme.edge

        FocusRing {
            shown: control.visualFocus
        }
    }
}
