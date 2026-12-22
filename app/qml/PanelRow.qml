// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperXStyle

// A setting under a faint rule: its name, the controls it is given beside it, a note under both, and why its last change
// failed. The controls are under the name where they are `wide`, and where beside them it would have too little room.
// There one with Layout.fillWidth fills the row; beside the name each has its preferred width.
ColumnLayout {
    id: root

    property string label
    property bool wide: false
    // The least room for the name, for one that would fill it: about 16 letters.
    readonly property real leastName: Math.round(110 * Theme.textScale)
    readonly property bool beside: !root.wide
        && root.width - slot.implicitWidth - row.columnSpacing >= Math.min(root.leastName, name.implicitWidth)
    property string note: ""
    // A change of it is on its way.
    property bool working: false
    property string failure: ""

    default property alias controls: slot.data

    Layout.fillWidth: true
    spacing: 0

    Rectangle {
        Layout.fillWidth: true
        implicitHeight: 1
        color: Theme.rule
    }
    GridLayout {
        id: row

        Layout.fillWidth: true
        Layout.topMargin: 10
        Layout.bottomMargin: 10
        columns: root.beside ? 2 : 1
        columnSpacing: 14
        rowSpacing: 8

        RowLayout {
            Layout.fillWidth: true
            spacing: 6

            Label {
                id: name

                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: Theme.smallSize
                color: Theme.secondaryText
                text: root.label
            }
            BusyIndicator {
                Layout.preferredWidth: 18
                Layout.preferredHeight: 18
                visible: root.working
                running: visible
            }
        }
        RowLayout {
            id: slot

            // No wider than what is in it can be: controls that cannot fill the row stay together at its right edge.
            Layout.fillWidth: !root.beside
            Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
            spacing: 10
        }
    }
    Note {
        Layout.topMargin: 0
        Layout.bottomMargin: 8
        text: root.note
    }
    Note {
        Layout.topMargin: 0
        Layout.bottomMargin: 8
        failure: true
        text: root.failure
    }
}
