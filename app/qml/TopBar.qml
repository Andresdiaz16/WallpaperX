// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Layouts
import WallpaperXStyle

// The window's title bar, the window having none of the system's: the logo, then minimise, maximise or restore, and
// close, each with its name as a tooltip. Dragged where nothing else takes the press, it moves the window; a double click there maximises or restores
// it.
Item {
    id: root

    // False where the desktop has no minimised state to put the window in.
    property bool canMinimise: true

    readonly property bool maximised: root.Window.window?.visibility === Window.Maximized

    function toggleMaximised() {
        if (root.maximised)
            root.Window.window.showNormal();
        else
            root.Window.window.showMaximized();
    }

    implicitHeight: Theme.topBarHeight

    // Under the controls, so a press on one is the control's.
    Item {
        anchors.fill: parent

        DragHandler {
            target: null
            onActiveChanged: {
                if (active)
                    root.Window.window.startSystemMove();
            }
        }
        TapHandler {
            onDoubleTapped: root.toggleMaximised()
        }
    }

    // A window's own button: filled under the pointer, Close in the failure colours.
    component WindowButton: IconButton {
        id: windowButton

        property bool danger: false

        implicitWidth: 40
        implicitHeight: 32
        background: Rectangle {
            radius: Theme.radius
            color: windowButton.down ? (windowButton.danger ? Theme.alertEdge : Theme.edge)
                 : windowButton.hovered ? (windowButton.danger ? Theme.alertBar : Theme.hover)
                 : "transparent"

            FocusRing {
                shown: windowButton.visualFocus
            }
        }
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 24
        anchors.rightMargin: 12
        spacing: 22

        Image {
            sourceSize.height: 22
            source: Theme.appLogo

            Accessible.role: Accessible.Graphic
            Accessible.name: qsTr("WallpaperX")
        }
        Item {
            Layout.fillWidth: true
        }
        RowLayout {
            spacing: 2

            WindowButton {
                visible: root.canMinimise
                text: qsTr("Minimise")
                glyph: "minimise"
                onClicked: root.Window.window.showMinimized()
            }
            WindowButton {
                text: root.maximised ? qsTr("Restore") : qsTr("Maximise")
                glyph: root.maximised ? "restore" : "maximise"
                onClicked: root.toggleMaximised()
            }
            WindowButton {
                text: qsTr("Close")
                glyph: "close"
                danger: true
                onClicked: root.Window.window.close()
            }
        }
    }
}
