// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// Down the right of a view, thin, and shown for as long as there is something to scroll, as a desktop list's is. Only
// ever upright: nothing in the app scrolls sideways.
T.ScrollBar {
    id: bar

    readonly property int thickness: 6
    // The shortest its handle gets, so that of a long page can still be caught.
    readonly property int shortest: 32

    visible: bar.size < 1
    hoverEnabled: true
    minimumSize: Math.min(1, bar.shortest / Math.max(1, bar.availableHeight))
    // Room to catch it beside the handle too.
    padding: 2
    implicitWidth: bar.thickness + bar.leftPadding + bar.rightPadding

    contentItem: Rectangle {
        radius: bar.thickness / 2
        color: bar.pressed || bar.hovered ? Theme.handleHover : Theme.outline
    }
}
