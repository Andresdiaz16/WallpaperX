// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperXStyle

// A line across the top of the window, shown while it has text: something to act on, or a failure, marked as one.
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
        anchors.bottom: parent.bottom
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

        Rectangle {
            Layout.alignment: Qt.AlignTop
            Layout.topMargin: 5
            visible: root.failure
            implicitWidth: 8
            implicitHeight: 8
            radius: 4
            color: Theme.alertMark
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            font.pixelSize: Theme.smallSize
            text: root.text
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
