// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import WallpaperX

// A setting that is on or off, shown as the daemon has it, with its change on its way and why the last one failed.
PanelRow {
    id: row

    // False for a daemon that has no such setting, and while no daemon's settings are read: then no switch shows,
    // since a switch has no look for a value nobody knows.
    required property bool known
    required property bool shown
    required property int progress
    // Why the last change failed; "" where something else says so.
    required property string message

    signal chosen(bool on)

    working: row.progress === ApplyController.Working
    failure: row.progress === ApplyController.Failed ? row.message : ""

    // Its own opacity is the style's dimming while disabled.
    Item {
        implicitWidth: box.implicitWidth
        implicitHeight: box.implicitHeight
        opacity: row.known ? 1 : 0

        Switch {
            id: box

            Accessible.name: row.label
            enabled: row.known && row.progress !== ApplyController.Working
            checked: row.shown
            onToggled: {
                row.chosen(box.checked);
                // The value shows only once the daemon has it, through the binding.
                box.checked = Qt.binding(() => row.shown);
            }
        }
    }
}
