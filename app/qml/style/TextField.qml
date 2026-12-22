// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls.Basic as Basic
import QtQuick.Templates as T

// A field-coloured box, outlined brighter while typed in; its placeholder muted until anything is typed or being
// composed. Its own width does not follow what is typed. A right click or the menu key offers the usual edits. A press
// anywhere outside it takes the focus from it, and still does what it would.
T.TextField {
    id: control

    implicitWidth: Math.max(implicitBackgroundWidth, placeholder.implicitWidth + leftPadding + rightPadding)
    implicitHeight: Math.max(implicitBackgroundHeight, contentHeight + topPadding + bottomPadding)

    padding: 7
    leftPadding: 8
    rightPadding: 8
    font.pixelSize: Theme.smallSize
    color: Theme.text
    placeholderTextColor: Theme.mutedText
    selectionColor: control.palette.accent
    selectedTextColor: Theme.onAccent
    verticalAlignment: TextInput.AlignVCenter
    opacity: control.enabled ? 1 : 0.45

    T.ContextMenu.menu: Basic.Menu {
        Basic.MenuItem {
            text: qsTr("Cut")
            enabled: !control.readOnly && control.selectedText !== ""
            onTriggered: control.cut()
        }
        Basic.MenuItem {
            text: qsTr("Copy")
            enabled: control.selectedText !== ""
            onTriggered: control.copy()
        }
        Basic.MenuItem {
            text: qsTr("Paste")
            enabled: !control.readOnly && control.canPaste
            onTriggered: control.paste()
        }
        Basic.MenuSeparator {}
        Basic.MenuItem {
            text: qsTr("Select all")
            enabled: control.length > 0
            onTriggered: control.selectAll()
        }
    }

    // Over the whole window, popups included, so it is told of a press before what is under it takes that.
    Item {
        parent: control.Window.contentItem
        anchors.fill: parent
        z: 2000000
        visible: control.activeFocus

        PointHandler {
            id: pressAnywhere

            acceptedButtons: Qt.AllButtons
            onActiveChanged: {
                if (pressAnywhere.active && !control.contains(control.mapFromItem(null, pressAnywhere.point.scenePosition)))
                    control.focus = false;
            }
        }
    }

    // displayText holds what an input method is still composing too.
    Text {
        id: placeholder

        anchors.fill: parent
        anchors.leftMargin: control.leftPadding
        anchors.rightMargin: control.rightPadding
        anchors.topMargin: control.topPadding
        anchors.bottomMargin: control.bottomPadding
        visible: control.displayText === ""
        text: control.placeholderText
        font: control.font
        textFormat: Text.PlainText
        elide: Text.ElideRight
        verticalAlignment: Text.AlignVCenter
        color: control.placeholderTextColor
    }

    background: Rectangle {
        implicitWidth: 150
        implicitHeight: 32
        radius: Theme.radius
        color: Theme.field
        border.width: 1
        border.color: control.activeFocus ? Theme.outline : Theme.edge

        FocusRing {
            shown: control.activeFocus
        }
    }
}
