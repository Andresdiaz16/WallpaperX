// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Templates as T

// One of a few choices side by side, the chosen one filled: a speed, where the picture sits, a preset.
Rectangle {
    id: root

    // Each { value, text }.
    required property var options
    // The value chosen; none of them is shown chosen for any other.
    required property var current

    signal chosen(var value)

    // On either side of each choice's words.
    readonly property real beside: 8

    // The least width that would show `texts` whole as its choices.
    function widthFor(texts: var): real {
        return texts.reduce((across, text) => across + Math.ceil(measure.advanceWidth(text)) + 2 * root.beside, 2 * row.anchors.margins);
    }

    // The choices' words are drawn in it too.
    FontMetrics {
        id: measure

        font.family: Theme.bodyFamily
        font.pixelSize: Theme.noteSize
    }

    implicitWidth: row.implicitWidth + 2 * row.anchors.margins
    implicitHeight: Math.max(32, row.implicitHeight + 2 * row.anchors.margins)
    radius: Theme.radius
    color: "transparent"
    border.color: Theme.edge
    opacity: root.enabled ? 1 : 0.45

    Accessible.role: Accessible.Grouping

    RowLayout {
        id: row

        anchors.fill: parent
        anchors.margins: 1
        spacing: 0

        Repeater {
            model: root.options

            delegate: T.Button {
                id: segment

                required property var modelData
                required property int index
                readonly property bool first: segment.index === 0
                readonly property bool last: segment.index === root.options.length - 1

                Layout.fillWidth: true
                Layout.fillHeight: true
                implicitWidth: implicitContentWidth + leftPadding + rightPadding
                implicitHeight: implicitContentHeight + topPadding + bottomPadding
                padding: 6
                leftPadding: root.beside
                rightPadding: root.beside
                hoverEnabled: true
                font: measure.font
                text: segment.modelData.text
                checkable: true
                checked: segment.modelData.value === root.current
                // The click toggled `checked`; `current` decides it again, so a choice refused, or not taken yet,
                // is not shown chosen.
                onClicked: {
                    root.chosen(segment.modelData.value);
                    segment.checked = Qt.binding(() => segment.modelData.value === root.current);
                }

                contentItem: Text {
                    text: segment.text
                    font: segment.font
                    textFormat: Text.PlainText
                    elide: Text.ElideRight
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    color: segment.checked ? Theme.text : Theme.mutedText
                }

                background: Rectangle {
                    topLeftRadius: segment.first ? Theme.radius - 1 : 0
                    bottomLeftRadius: segment.first ? Theme.radius - 1 : 0
                    topRightRadius: segment.last ? Theme.radius - 1 : 0
                    bottomRightRadius: segment.last ? Theme.radius - 1 : 0
                    color: segment.checked ? Theme.edge : segment.down || segment.hovered ? Theme.hover : "transparent"

                    Rectangle {
                        visible: !segment.first
                        width: 1
                        height: parent.height
                        color: Theme.edge
                    }
                    FocusRing {
                        shown: segment.visualFocus
                    }
                }
            }
        }
    }
}
