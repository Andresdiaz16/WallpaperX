// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// A question over the dimmed window: its title as a heading, its text, then the buttons each dialog gives as its
// footer. As high as those come to at the width it is given.
T.Dialog {
    id: question

    readonly property int inset: 22

    T.Overlay.modal: Rectangle {
        color: Qt.rgba(0, 0, 0, 0.55)
    }

    background: Rectangle {
        radius: 6
        border.color: Theme.edge
        color: Theme.panel
    }
    header: Label {
        font {
            family: Theme.headingFamily
            pixelSize: Theme.headingSize
            weight: Font.DemiBold
        }
        padding: question.inset
        bottomPadding: 6
        wrapMode: Text.Wrap
        text: question.title
    }

    topPadding: 8
    leftPadding: question.inset
    rightPadding: question.inset
    bottomPadding: question.inset
    implicitHeight: question.implicitHeaderHeight + question.topPadding + question.implicitContentHeight
        + question.bottomPadding + question.implicitFooterHeight
}
