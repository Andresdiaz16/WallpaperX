// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Templates as T

// A field-coloured box with a chevron, showing the chosen entry, as wide as its widest so choosing one never resizes
// it. Its list opens under it, the chosen entry in bold. Nothing is typed into it.
T.ComboBox {
    id: control

    // Drawn in place of `displayText` where the box has not the room for that; with none, that is cut short.
    property string briefText: ""

    readonly property int chevronSize: 12
    readonly property int gap: 6
    // The widest of the entries and the text shown, which may be none of them.
    readonly property real textWidth: {
        void control.model;
        void control.textRole;
        let widest = measure.advanceWidth(control.displayText);
        for (let i = 0; i < control.count; ++i)
            widest = Math.max(widest, measure.advanceWidth(control.textAt(i)));
        return Math.ceil(widest);
    }

    FontMetrics {
        id: measure

        font: control.font
    }

    hoverEnabled: true
    opacity: control.enabled ? 1 : 0.45
    font.pixelSize: Theme.smallSize

    background: Rectangle {
        color: control.down || control.hovered ? Theme.hover : Theme.field
        radius: Theme.radius
        border {
            color: control.popup.visible ? Theme.outline : Theme.edge
            width: 1
        }

        FocusRing {
            shown: control.visualFocus
        }
    }
    // The chevron is in it rather than an indicator, which the box would have to leave room for on either side.
    contentItem: RowLayout {
        layoutDirection: control.mirrored ? Qt.RightToLeft : Qt.LeftToRight
        spacing: control.gap

        Text {
            Layout.fillWidth: true
            color: Theme.text
            font: control.font
            text: control.briefText !== "" && measure.advanceWidth(control.displayText) > width ? control.briefText : control.displayText
            textFormat: Text.PlainText
            elide: Text.ElideRight
        }
        Glyph {
            implicitWidth: control.chevronSize
            implicitHeight: control.chevronSize
            kind: "chevron"
            color: Theme.mutedText
        }
    }

    verticalPadding: 7
    horizontalPadding: 8
    implicitWidth: Math.max(140, control.textWidth + control.gap + control.chevronSize + control.leftPadding + control.rightPadding)
    implicitHeight: Math.max(32, control.implicitContentHeight + control.topPadding + control.bottomPadding)

    // Under the box and as wide; never taller than the window holds, the rest scrolled to.
    popup: Popup {
        margins: 8
        padding: 1
        y: control.height + 4
        width: control.width
        height: Math.min(implicitHeight, control.Window.height - 16)

        contentItem: ListView {
            clip: true
            currentIndex: control.highlightedIndex
            model: control.delegateModel
            implicitHeight: contentHeight

            T.ScrollBar.vertical: ScrollBar {}
        }
    }
    delegate: ItemDelegate {
        id: entry

        required property int index

        width: control.popup.availableWidth
        highlighted: entry.index === control.highlightedIndex
        font.weight: entry.index === control.currentIndex ? Font.DemiBold : Font.Normal
        text: control.textAt(entry.index)
    }
}
