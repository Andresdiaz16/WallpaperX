// SPDX-License-Identifier: GPL-2.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperX

// What every screen does while another application does something: a title, the choices, and why the last
// change failed.
ColumnLayout {
    id: root

    required property string title
    // The choices by name, and the words for each. One with no words yet is offered under its own name.
    required property var actions
    required property var labels
    // The one in force, or being set; `known` is false for a daemon that has no such setting, and while no
    // daemon's settings are read.
    required property string shown
    required property bool known
    required property int progress
    required property string message

    signal chosen(string action)

    // Not indexOfValue(), which finds nothing until the box is complete and is then not asked again.
    function shownIndex(): int {
        return box.model.findIndex(choice => choice.action === root.shown);
    }

    RowLayout {
        Layout.fillWidth: true

        Label {
            textFormat: Text.PlainText
            text: root.title
        }
        ComboBox {
            id: box

            Layout.preferredWidth: 340
            textRole: "text"
            valueRole: "action"
            model: root.actions.map(action => ({ action: action, text: root.labels[action] ?? action }))
            enabled: root.known && root.progress !== ApplyController.Working
            currentIndex: root.shownIndex()
            displayText: box.currentIndex >= 0 ? box.currentText : root.known ? qsTr("Set by a newer WallpaperX") : ""
            onActivated: {
                root.chosen(box.currentValue);
                // The choice shows only once the daemon has it, through the binding.
                box.currentIndex = Qt.binding(() => root.shownIndex());
            }
        }
        BusyIndicator {
            Layout.preferredHeight: box.implicitHeight
            Layout.preferredWidth: box.implicitHeight
            visible: root.progress === ApplyController.Working
            running: visible
        }
        Item {
            Layout.fillWidth: true
        }
    }
    Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
        visible: text !== ""
        text: root.progress === ApplyController.Failed ? root.message : ""
    }
}
