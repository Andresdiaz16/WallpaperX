// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// What a control says of itself under the pointer, in small type over its middle. It waits as long as the desktop's
// do: where it is attached sets that, never here.
T.ToolTip {
    id: tip

    // Wide enough for a sentence, which wraps from there rather than running across the window.
    readonly property int widest: 320

    font.pixelSize: Theme.noteSize
    // A press elsewhere puts it away. Not Escape, which is for the settings or the list open under it.
    closePolicy: T.Popup.CloseOnPressOutsideParent

    background: Rectangle {
        color: Theme.field
        radius: Theme.radius
        border.color: Theme.outline
    }
    contentItem: Text {
        id: sentence

        color: Theme.secondaryText
        font: tip.font
        text: tip.text
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
    }

    padding: 6
    // Implicit sizes, which the one tooltip every control shares is put back to each time it is shown.
    implicitWidth: Math.min(tip.widest, sentence.implicitWidth + tip.leftPadding + tip.rightPadding)
    implicitHeight: sentence.implicitHeight + tip.topPadding + tip.bottomPadding
    // Clear of the control, and of the window's edges.
    y: -tip.height - 4
    x: tip.parent ? (tip.parent.width - tip.width) / 2 : 0
    margins: 8
}
