// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick

// Keyboard focus, two pixels out from the item it is put in.
Rectangle {
    property bool shown: false

    anchors.fill: parent
    anchors.margins: -3
    radius: (parent?.radius ?? 0) + 3
    visible: shown
    color: "transparent"
    border.width: 2
    border.color: Theme.text
}
