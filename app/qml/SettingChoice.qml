// SPDX-License-Identifier: GPL-2.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperX

// A setting of every screen that is one of a few choices.
SettingRow {
    id: root

    // The choices by name, and the words for each. One with no words yet is offered under its own name.
    required property var actions
    required property var labels
    // The one in force, or being set; `known` is false for a daemon that has no such setting, and while no
    // daemon's settings are read.
    required property string shown
    required property bool known
    // Shown while none of the choices is in force.
    property string noneText: qsTr("Set by a newer WallpaperX")

    signal chosen(string action)

    // Not indexOfValue(), which finds nothing until the box is complete and is then not asked again.
    function shownIndex(): int {
        return box.model.findIndex(choice => choice.action === root.shown);
    }

    ComboBox {
        id: box

        Layout.fillWidth: true
        textRole: "text"
        valueRole: "action"
        model: root.actions.map(action => ({ action: action, text: root.labels[action] ?? action }))
        enabled: root.known && root.progress !== ApplyController.Working
        currentIndex: root.shownIndex()
        displayText: box.currentIndex >= 0 ? box.currentText : root.known ? root.noneText : ""
        onActivated: {
            root.chosen(box.currentValue);
            // The choice shows only once the daemon has it, through the binding.
            box.currentIndex = Qt.binding(() => root.shownIndex());
        }
    }
}
