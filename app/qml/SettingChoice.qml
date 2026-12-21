// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperX
import WallpaperXStyle

// A daemon's setting that is one of a few choices, shown as the daemon has it; `wide`, the box fills the row.
PanelRow {
    id: root

    // The choices by name, and the words for each. One with no words yet is offered under its own name.
    required property var actions
    required property var labels
    // The one in force, or being set; `known` is false for a daemon that has no such setting, and while no
    // daemon's settings are read.
    required property string shown
    required property bool known
    required property int progress
    // Why the last change failed; "" where something else says so.
    required property string message
    // Shown while none of the choices is in force.
    property string noneText: qsTr("Set by a newer WallpaperX")

    signal chosen(string action)

    // Not indexOfValue(), which finds nothing until the box is complete and is then not asked again.
    function shownIndex(): int {
        return box.model.findIndex(choice => choice.action === root.shown);
    }

    working: root.progress === ApplyController.Working
    failure: root.progress === ApplyController.Failed ? root.message : ""

    ComboBox {
        id: box

        Layout.preferredWidth: root.wide ? -1 : 220
        Layout.fillWidth: root.wide
        textRole: "text"
        valueRole: "action"
        model: root.actions.map(action => ({ action: action, text: root.labels[action] ?? action }))
        enabled: root.known && root.progress !== ApplyController.Working
        currentIndex: root.shownIndex()
        displayText: box.currentIndex >= 0 ? box.currentText : root.known ? root.noneText : ""
        Accessible.name: root.label
        onActivated: {
            root.chosen(box.currentValue);
            // The choice shows only once the daemon has it, through the binding.
            box.currentIndex = Qt.binding(() => root.shownIndex());
        }
    }
}
