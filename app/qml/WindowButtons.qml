// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import WallpaperXStyle

// The window's own buttons, the window having no frame of the system's: minimise, maximise or restore, and close, each
// with its name as a tooltip. For the window's top-right corner, which Close fills, so the pointer thrown there lands on
// it.
Row {
    id: root

    // False where the desktop has no minimised state to put the window in.
    property bool canMinimise: true

    // Filled under the pointer, Close in the failure colours.
    component WindowButton: IconButton {
        id: windowButton

        property bool danger: false
        // Its right edge is the window's, as its top is.
        property bool atCorner: false

        implicitWidth: 56
        implicitHeight: Theme.windowButtonHeight
        // Past the window's edges too, which the hand may cross between the press and the release of a click.
        containmentMask: Item {
            readonly property int past: Qt.styleHints.startDragDistance

            y: -past
            width: windowButton.width + (windowButton.atCorner ? past : 0)
            height: windowButton.height + past
        }
        background: Rectangle {
            color: windowButton.down ? (windowButton.danger ? Theme.alertEdge : Theme.edge)
                 : windowButton.hovered ? (windowButton.danger ? Theme.alertBar : Theme.hover)
                 : "transparent"

            // Inside: outside it would be under the next button, and past the window's edge.
            FocusRing {
                anchors.margins: 4
                shown: windowButton.visualFocus
            }
        }
    }

    WindowState {
        id: windowState

        item: root
    }

    WindowButton {
        visible: root.canMinimise
        text: qsTr("Minimise")
        glyph: "minimise"
        onClicked: root.Window.window.showMinimized()
    }
    WindowButton {
        text: windowState.maximised ? qsTr("Restore") : qsTr("Maximise")
        glyph: windowState.maximised ? "restore" : "maximise"
        onClicked: windowState.toggleMaximised()
    }
    WindowButton {
        text: qsTr("Close")
        glyph: "close"
        danger: true
        atCorner: true
        onClicked: root.Window.window.close()
    }
}
