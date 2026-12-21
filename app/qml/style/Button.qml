// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// Outlined; `highlighted` fills it with the accent, for the one thing a place is for; `flat` has no outline; `filled`
// gives it a field's colour, for a ground as light as the outline, which does not show there.
T.Button {
    id: control

    property bool filled: false

    readonly property color accent: control.palette.accent
    readonly property color fill: {
        if (control.highlighted)
            return control.down ? Qt.darker(control.accent, 1.15) : control.hovered ? Qt.lighter(control.accent, 1.08) : control.accent;
        return control.down || control.checked ? Theme.edge : control.hovered ? Theme.hover : control.filled ? Theme.field : "transparent";
    }

    hoverEnabled: true
    opacity: control.enabled ? 1 : 0.45
    font {
        pixelSize: Theme.smallSize
        weight: control.highlighted ? Font.DemiBold : Font.Normal
    }

    background: Rectangle {
        color: control.fill
        radius: Theme.radius
        border {
            color: Theme.outline
            width: control.highlighted || control.flat ? 0 : 1
        }

        FocusRing {
            shown: control.visualFocus
        }
    }
    contentItem: Text {
        color: control.highlighted ? Theme.onAccent : Theme.text
        font: control.font
        text: control.text
        textFormat: Text.PlainText
        elide: Text.ElideRight
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
    }

    // Never so small as to be hard to press.
    verticalPadding: 6
    horizontalPadding: 12
    implicitWidth: Math.max(64, control.implicitContentWidth + control.leftPadding + control.rightPadding)
    implicitHeight: Math.max(30, control.implicitContentHeight + control.topPadding + control.bottomPadding)
}
