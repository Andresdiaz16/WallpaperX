// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Effects

// A short line in the accent, glowing: what marks the chosen tab and the chosen screen. Its glow is drawn once, and
// again only with the accent or the size.
Item {
    id: root

    implicitHeight: 2

    // Drawn itself too, so it shows where effects cannot be drawn.
    Rectangle {
        id: line

        anchors.fill: parent
        radius: height / 2
        color: root.palette.accent
    }
    MultiEffect {
        anchors.fill: line
        source: line
        shadowEnabled: true
        shadowColor: root.palette.accent
        shadowBlur: 1
        shadowOpacity: 0.9
        blurMax: Theme.markGlow
    }
}
