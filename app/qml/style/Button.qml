// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// Outlined; `highlighted` fills it with the accent, for the one thing a place is for; `flat` has no outline; `filled`
// gives it a field's colour, for a ground as light as the outline, which does not show there; `large` is for the few
// that are all a page or a window has to press.
T.Button {
    id: control

    property bool filled: false
    property bool large: false

    readonly property color accent: control.palette.accent
    // Already so light that lighter would not show.
    readonly property bool pale: 0.3 * control.accent.r + 0.59 * control.accent.g + 0.11 * control.accent.b > 0.8
    readonly property color fill: {
        // Lighter under the pointer and while pressed, not darker, or the text on it would no longer be read as well.
        if (control.highlighted) {
            const by = control.down ? 1.16 : control.hovered ? 1.08 : 1;
            return control.pale ? Qt.darker(control.accent, by) : Qt.lighter(control.accent, by);
        }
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
    verticalPadding: control.large ? 11 : 6
    horizontalPadding: control.large ? 16 : 12
    implicitWidth: Math.max(64, control.implicitContentWidth + control.leftPadding + control.rightPadding)
    implicitHeight: Math.max(30, control.implicitContentHeight + control.topPadding + control.bottomPadding)
}
