// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperXStyle

// A line across the bottom of the window, shown while it has text: something to act on, or a failure, marked as one.
// The controls it is given sit at its right, then Dismiss when `dismissible`.
Rectangle {
    id: root

    property string text
    property bool failure: false
    property bool dismissible: false

    default property alias controls: slot.data

    signal dismissed

    Layout.fillWidth: true
    visible: root.text !== ""
    implicitHeight: row.implicitHeight + 20
    color: root.failure ? Theme.alertBar : Theme.bar

    Rectangle {
        width: parent.width
        height: 1
        color: root.failure ? Theme.alertEdge : Theme.edge
    }

    RowLayout {
        id: row

        anchors.fill: parent
        anchors.leftMargin: 24
        anchors.rightMargin: 24
        anchors.topMargin: 10
        anchors.bottomMargin: 10
        spacing: 14

        Label {
            id: words

            Layout.fillWidth: true
            leftPadding: root.failure ? 22 : 0
            wrapMode: Text.Wrap
            font.pixelSize: Theme.smallSize
            text: root.text

            // On the first line, however many there are and however high the controls beside them.
            Rectangle {
                y: (words.contentHeight / words.lineCount - height) / 2
                visible: root.failure
                width: 8
                height: 8
                radius: 4
                color: Theme.alertMark
            }
        }
        RowLayout {
            id: slot

            spacing: 10
        }
        Button {
            visible: root.dismissible
            text: qsTr("Dismiss")
            onClicked: root.dismissed()
        }
    }
}
