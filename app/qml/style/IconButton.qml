// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// A Glyph and nothing around it, brighter under the pointer; `text` is its tooltip and its accessible name.
T.Button {
    id: control

    property string glyph
    // Of the glyph's whole grid, which its lines do not fill.
    property real glyphSize: 16
    property alias lineWidth: drawing.lineWidth
    readonly property alias drawnWidth: drawing.drawnWidth

    implicitWidth: 34
    implicitHeight: 34
    padding: 0
    hoverEnabled: true
    opacity: control.enabled ? 1 : 0.45

    T.ToolTip.visible: control.hovered && control.text !== ""
    T.ToolTip.text: control.text

    contentItem: Item {
        Glyph {
            id: drawing

            anchors.centerIn: parent
            implicitWidth: control.glyphSize
            implicitHeight: control.glyphSize
            kind: control.glyph
            color: control.down || control.hovered || control.checked ? Theme.text : Theme.mutedText
        }
    }
    background: Item {
        FocusRing {
            shown: control.visualFocus
        }
    }
}
