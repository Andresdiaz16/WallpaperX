// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Layouts

// A Note marked as worth knowing. Takes no room while there is nothing to say.
RowLayout {
    id: root

    property alias text: words.text

    Layout.fillWidth: true
    Layout.topMargin: 10
    visible: text !== ""
    spacing: 8

    Glyph {
        Layout.alignment: Qt.AlignTop
        Layout.topMargin: 1
        implicitWidth: 14
        implicitHeight: 14
        kind: "info"
        color: Theme.secondaryText
    }
    Label {
        id: words

        Layout.fillWidth: true
        wrapMode: Text.Wrap
        font.pixelSize: Theme.noteSize
        color: Theme.secondaryText
    }
}
