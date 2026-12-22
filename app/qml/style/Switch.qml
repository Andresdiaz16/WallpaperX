// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// A track that takes the accent when on, its knob sliding to the far end. No text of its own: every switch is named
// by the row it sits in, its `text` only as what it is read out as.
T.Switch {
    id: control

    readonly property int trackWidth: 38
    readonly property int trackHeight: 22
    readonly property int inset: 3
    // Where the knob is drawn, 0 for off to 1 for on: under the pointer while held, for a drag moves the position
    // before `checked` follows on release; else sliding to its end.
    property real knobPlace: control.visualPosition

    Behavior on knobPlace {
        enabled: !control.pressed

        NumberAnimation {
            duration: 120
            easing.type: Easing.OutCubic
        }
    }

    hoverEnabled: true
    opacity: control.enabled ? 1 : 0.45

    indicator: Rectangle {
        id: track

        width: control.trackWidth
        height: control.trackHeight
        radius: control.trackHeight / 2
        color: control.checked ? control.palette.accent : Theme.edge

        Rectangle {
            readonly property int size: control.trackHeight - 2 * control.inset

            width: size
            height: size
            y: control.inset
            x: control.inset + control.knobPlace * (track.width - size - 2 * control.inset)
            radius: size / 2
            color: Theme.text

            Rectangle {
                anchors.fill: parent
                anchors.margins: -1
                z: -1
                radius: width / 2
                color: Theme.knobEdge
            }
        }
        FocusRing {
            shown: control.visualFocus
        }
    }
    contentItem: Item {}

    padding: 0
    implicitWidth: control.trackWidth
    implicitHeight: control.trackHeight
}
