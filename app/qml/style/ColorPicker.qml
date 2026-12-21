// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Templates as T

// A colour chosen in place, under the item it is opened from: a square of saturation and brightness for one hue, a
// strip of hues, the colour as hex, and the last few colours chosen with it. Every change is `picked` at once.
// Escape puts back the colour it opened with; a press anywhere else keeps the one shown, and the one it opened with
// joins the recent ones, a click away. The item it opened from opens and closes it.
Popup {
    id: root

    signal picked(color value)

    // While open, so dragging through grey or black keeps the hue and saturation it had.
    property real hue: 0
    property real saturation: 0
    property real brightness: 0
    readonly property color current: Qt.hsva(root.hue, root.saturation, root.brightness, 1)
    property color openedWith
    // Newest first, for as long as the app runs; as many as fit one row.
    property list<color> recent: []
    readonly property int recentKept: 8
    readonly property int swatch: 22

    function hexOf(c: color): string {
        const byte = v => Math.round(v * 255).toString(16).padStart(2, "0");
        return "#" + byte(c.r) + byte(c.g) + byte(c.b);
    }

    function show(under: Item, value: color) {
        if (root.visible && root.parent === under) {
            root.close();
            return;
        }
        root.parent = under;
        root.openedWith = value;
        root.take(value);
        hexField.text = root.hexOf(value);
        root.open();
    }

    // Grey keeps the hue shown; black keeps the saturation too.
    function take(value: color) {
        if (value.hsvValue > 0) {
            if (value.hsvSaturation > 0)
                root.hue = value.hsvHue;
            root.saturation = value.hsvSaturation;
        }
        root.brightness = value.hsvValue;
    }

    function choose(h: real, s: real, v: real) {
        const before = root.hexOf(root.current);
        root.hue = Math.min(1, Math.max(0, h));
        root.saturation = Math.min(1, Math.max(0, s));
        root.brightness = Math.min(1, Math.max(0, v));
        hexField.text = root.hexOf(root.current);
        if (root.hexOf(root.current) !== before)
            root.picked(root.current);
    }

    // `typed`: from the hex field, which keeps what is being typed in it.
    function chooseColor(value: color, typed: bool) {
        const before = root.hexOf(root.current);
        root.take(value);
        if (!typed)
            hexField.text = root.hexOf(value);
        if (root.hexOf(value) !== before)
            root.picked(value);
    }

    x: parent ? parent.width - width : 0
    y: parent ? parent.height + 6 : 0
    margins: 8
    popupType: T.Popup.Item
    focus: true
    // Not on a press on the item it opened from, whose click closes it.
    closePolicy: T.Popup.CloseOnPressOutsideParent
    width: root.recentKept * root.swatch + (root.recentKept - 1) * recentRow.spacing + root.leftPadding + root.rightPadding

    // The colour used, then the one it opened with where that changed, then the older ones.
    onClosed: {
        const used = root.hexOf(root.current);
        const before = root.hexOf(root.openedWith);
        if (used === before)
            return;
        const kept = [root.current, root.openedWith];
        for (const c of root.recent) {
            if (root.hexOf(c) !== used && root.hexOf(c) !== before && kept.length < root.recentKept)
                kept.push(c);
        }
        root.recent = kept;
    }

    contentItem: ColumnLayout {
        spacing: 10

        // Not the popup's own Escape, which would close it keeping the colour shown.
        Shortcut {
            sequence: "Escape"
            enabled: root.visible
            onActivated: {
                root.chooseColor(root.openedWith, false);
                root.close();
            }
        }

        // The arrow keys move its mark a hundredth across or up at a time.
        Item {
            id: square

            readonly property int radius: 3

            Layout.fillWidth: true
            Layout.preferredHeight: 140
            activeFocusOnTab: true

            Accessible.role: Accessible.ColorChooser
            Accessible.name: qsTr("Saturation and brightness")
            Accessible.description: root.hexOf(root.current)
            Accessible.focusable: true

            Keys.onPressed: event => {
                const step = 0.01;
                if (event.key === Qt.Key_Left || event.key === Qt.Key_Right)
                    root.choose(root.hue, root.saturation + (event.key === Qt.Key_Right ? step : -step), root.brightness);
                else if (event.key === Qt.Key_Up || event.key === Qt.Key_Down)
                    root.choose(root.hue, root.saturation, root.brightness + (event.key === Qt.Key_Up ? step : -step));
                else
                    return;
                event.accepted = true;
            }

            Rectangle {
                anchors.fill: parent
                radius: 3
                color: Qt.hsva(root.hue, 1, 1, 1)
            }
            Rectangle {
                anchors.fill: parent
                radius: 3
                gradient: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0; color: "white" }
                    GradientStop { position: 1; color: "transparent" }
                }
            }
            Rectangle {
                anchors.fill: parent
                radius: 3
                gradient: Gradient {
                    GradientStop { position: 0; color: "transparent" }
                    GradientStop { position: 1; color: "black" }
                }
            }
            Rectangle {
                x: root.saturation * square.width - width / 2
                y: (1 - root.brightness) * square.height - height / 2
                width: 12
                height: 12
                radius: 6
                color: "transparent"
                border.width: 2
                border.color: "white"

                Rectangle {
                    anchors.fill: parent
                    anchors.margins: -1
                    radius: width / 2
                    color: "transparent"
                    border.color: Qt.rgba(0, 0, 0, 0.5)
                }
            }
            MouseArea {
                anchors.fill: parent
                preventStealing: true
                cursorShape: Qt.CrossCursor
                function at(mouse) {
                    root.choose(root.hue, mouse.x / square.width, 1 - mouse.y / square.height);
                }
                onPressed: mouse => at(mouse)
                onPositionChanged: mouse => at(mouse)
            }
            FocusRing {
                shown: square.activeFocus
            }
        }

        // A slider of its own look: the hues under a mark in the hue chosen.
        T.Slider {
            id: hues

            Layout.fillWidth: true
            implicitHeight: 14
            from: 0
            to: 1
            stepSize: 1 / 360
            value: root.hue
            onMoved: root.choose(hues.value, root.saturation, root.brightness)
            Accessible.name: qsTr("Hue")

            // As long as the mark's centre travels, so the hue under it is the one chosen.
            background: Rectangle {
                x: (hues.handle?.width ?? 0) / 2
                y: (hues.height - height) / 2
                width: hues.width - 2 * x
                height: 12
                radius: height / 2
                gradient: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0 / 6; color: "#ff0000" }
                    GradientStop { position: 1 / 6; color: "#ffff00" }
                    GradientStop { position: 2 / 6; color: "#00ff00" }
                    GradientStop { position: 3 / 6; color: "#00ffff" }
                    GradientStop { position: 4 / 6; color: "#0000ff" }
                    GradientStop { position: 5 / 6; color: "#ff00ff" }
                    GradientStop { position: 6 / 6; color: "#ff0000" }
                }
            }
            handle: Rectangle {
                x: hues.visualPosition * (hues.availableWidth - width)
                y: (hues.height - height) / 2
                implicitWidth: 14
                implicitHeight: 14
                radius: width / 2
                color: Qt.hsva(root.hue, 1, 1, 1)
                border.width: 2
                border.color: "white"

                FocusRing {
                    shown: hues.visualFocus
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 10

            Rectangle {
                implicitWidth: 32
                implicitHeight: 32
                radius: Theme.radius
                color: root.current
                border.color: Theme.outline
            }
            TextField {
                id: hexField

                Layout.fillWidth: true
                font.family: Theme.monoFamily
                Accessible.name: qsTr("Colour as hex")
                validator: RegularExpressionValidator {
                    regularExpression: /#?[0-9A-Fa-f]{0,6}/
                }
                // Taken as soon as it is a whole colour.
                onTextEdited: {
                    const digits = hexField.text.replace("#", "");
                    if (digits.length === 6)
                        root.chooseColor(Qt.color("#" + digits), true);
                }
                onEditingFinished: hexField.text = root.hexOf(root.current)
            }
        }

        Flow {
            id: recentRow

            Layout.fillWidth: true
            visible: root.recent.length > 0
            spacing: 6

            Repeater {
                model: root.recent

                delegate: T.AbstractButton {
                    id: used

                    required property color modelData

                    implicitWidth: root.swatch
                    implicitHeight: root.swatch
                    hoverEnabled: true
                    Accessible.name: root.hexOf(used.modelData)
                    onClicked: root.chooseColor(used.modelData, false)
                    background: Rectangle {
                        radius: 3
                        color: used.modelData
                        border.color: used.hovered ? Theme.text : Theme.outline

                        FocusRing {
                            shown: used.visualFocus
                        }
                    }
                }
            }
        }
    }
}
