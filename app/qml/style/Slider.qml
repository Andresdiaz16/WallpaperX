// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// Lying flat: a thin track, the part up to the handle in the accent. Only ever horizontal.
T.Slider {
    id: control

    readonly property int handleSize: 14
    // Where the handle's left edge is, across the control.
    readonly property real handlePlace: control.leftPadding + control.visualPosition * (control.availableWidth - control.handleSize)

    hoverEnabled: true
    opacity: control.enabled ? 1 : 0.45

    handle: Rectangle {
        width: control.handleSize
        height: control.handleSize
        x: control.handlePlace
        anchors.verticalCenter: parent.verticalCenter
        radius: control.handleSize / 2
        color: control.palette.accent
        border {
            color: control.pressed || control.hovered ? Theme.text : Theme.ground
            width: 2
        }

        FocusRing {
            shown: control.visualFocus
        }
    }
    background: Item {
        // The whole track, then the accent over it as far as the handle's middle.
        Rectangle {
            id: track

            anchors.verticalCenter: parent.verticalCenter
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: control.leftPadding
            anchors.rightMargin: control.rightPadding
            height: 4
            radius: 2
            color: Theme.outline
        }
        Rectangle {
            anchors.left: track.left
            anchors.verticalCenter: track.verticalCenter
            width: control.handlePlace - control.leftPadding + control.handleSize / 2
            height: track.height
            radius: track.radius
            color: control.palette.accent
        }
    }

    padding: 4
    implicitWidth: 130 + control.leftPadding + control.rightPadding
    implicitHeight: control.handleSize + control.topPadding + control.bottomPadding
}
