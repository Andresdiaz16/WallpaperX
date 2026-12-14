// SPDX-License-Identifier: GPL-2.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperX

// A setting of every screen: its title, empty for a control that names itself, under that the one control it is given,
// and why the last change failed.
ColumnLayout {
    id: root

    required property string title
    required property int progress
    required property string message
    // Said of the setting whatever it is set to.
    property string note: ""

    default property alias control: slot.data

    // A sentence, or nothing.
    component Line: Label {
        Layout.fillWidth: true
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
        visible: text !== ""
    }

    Line {
        text: root.title
    }
    RowLayout {
        Layout.fillWidth: true

        RowLayout {
            id: slot

            Layout.fillWidth: true
            Layout.maximumWidth: 340
        }
        BusyIndicator {
            Layout.preferredHeight: slot.implicitHeight
            Layout.preferredWidth: slot.implicitHeight
            visible: root.progress === ApplyController.Working
            running: visible
        }
    }
    Line {
        text: root.note
    }
    Line {
        text: root.progress === ApplyController.Failed ? root.message : ""
    }
}
