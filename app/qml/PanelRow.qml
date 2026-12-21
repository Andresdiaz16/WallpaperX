// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperXStyle

// A setting under a faint rule: its name, the controls it is given beside it or, `wide`, under it, a note under both,
// and why its last change failed.
ColumnLayout {
    id: root

    property string label
    property bool wide: false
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
        Layout.fillWidth: true
        Layout.topMargin: 10
        Layout.bottomMargin: 10
        columns: root.wide ? 1 : 2
        columnSpacing: 14
        rowSpacing: 8

        RowLayout {
            Layout.fillWidth: true
            spacing: 6

            Label {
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

            Layout.fillWidth: root.wide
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
