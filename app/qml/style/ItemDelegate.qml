// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// An entry of a list, as a choice box's: highlighted with the line colour. Long text wraps rather than being cut
// short, since an author's option may be all of a sentence.
T.ItemDelegate {
    id: entry

    hoverEnabled: true
    font.pixelSize: Theme.smallSize

    background: Rectangle {
        color: entry.highlighted || entry.down ? Theme.edge : entry.hovered ? Theme.hover : "transparent"
    }
    contentItem: Text {
        color: entry.enabled ? Theme.text : Theme.mutedText
        font: entry.font
        text: entry.text
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        verticalAlignment: Text.AlignVCenter
    }

    verticalPadding: 7
    horizontalPadding: 10
    implicitWidth: entry.implicitContentWidth + entry.leftPadding + entry.rightPadding
    implicitHeight: Math.max(32, entry.implicitContentHeight + entry.topPadding + entry.bottomPadding)
}
