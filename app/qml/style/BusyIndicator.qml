// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// A dot in the accent going round a faint ring; it turns only while running and shown. Whoever shows it hides it.
T.BusyIndicator {
    id: control

    padding: 2
    implicitWidth: 20 + control.leftPadding + control.rightPadding
    implicitHeight: 20 + control.topPadding + control.bottomPadding

    contentItem: Item {
        id: dial

        readonly property real across: Math.min(dial.width, dial.height)
        readonly property real stroke: Math.max(1.5, dial.across / 10)

        Rectangle {
            anchors.centerIn: parent
            width: dial.across
            height: dial.across
            radius: dial.across / 2
            color: "transparent"
            border {
                width: dial.stroke
                color: Theme.outline
            }
        }
        // As large as the ring, so turning it about its middle takes the dot at its top along the ring.
        Item {
            id: arm

            anchors.centerIn: parent
            width: dial.across
            height: dial.across

            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: dial.stroke * 1.8
                height: width
                radius: width / 2
                color: control.palette.accent
            }
        }
        RotationAnimator {
            target: arm
            loops: Animation.Infinite
            duration: 1000
            from: 0
            to: 360
            running: control.running && control.visible
        }
    }
}
