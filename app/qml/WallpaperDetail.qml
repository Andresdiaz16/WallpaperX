// SPDX-License-Identifier: GPL-2.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import WallpaperX

// The selected wallpaper: its preview, a control per property writing to the library, and Apply.
Item {
    id: root

    required property LibraryManager library
    required property ApplyController applier

    readonly property wallpaper chosen: library.selectedWallpaper
    // The values being edited, read once per change for every row to share.
    readonly property var values: library.propertyValues
    readonly property string positionMode: values[Positioning.modeKey] ?? ""
    readonly property real zoom: Number(values[Positioning.zoomKey] ?? 1)
    readonly property var modeNames: ({
        cover: qsTr("Cover"),
        fit: qsTr("Fit"),
        center: qsTr("Center"),
        tile: qsTr("Tile"),
        stretch: qsTr("Stretch"),
        free: qsTr("Free")
    })
    // The settings page, built once per chosen wallpaper.
    readonly property var page: chosen.settingsPage
    // Whether each entry of the settings page is shown, as the values being edited stand.
    readonly property var shownEntries: chosen.shownEntries(values)
    // The groups the user closed, by index into the page.
    property var closedGroups: ({})
    // The chosen wallpaper and where each of its groups stands. The closed groups last while it does, so
    // a rescan of the same item keeps them and a changed page never leaves an index naming another group.
    readonly property string groupsKey: {
        const groups = [library.selectedPath];
        for (let i = 0; i < page.length; ++i) {
            if (page[i].kind === "group")
                groups.push(i, page[i].lines.length > 0 ? page[i].lines[0].text : "");
        }
        return JSON.stringify(groups);
    }

    onGroupsKeyChanged: closedGroups = ({})

    function toggleGroup(index) {
        const closed = Object.assign({}, root.closedGroups);
        closed[index] = closed[index] !== true;
        root.closedGroups = closed;
    }

    // How far the picture's centre may move from the screen's, in screens: the picture is at least
    // `zoom` screens wide and high, so a tenth of a screen of it stays in view at the limit.
    function offsetReach(zoom) {
        return Math.min(Positioning.maximumOffset, zoom / 2 + 0.4);
    }

    // Brings the offsets inside the new zoom's reach, so a smaller picture is not left off screen.
    function setZoom(zoom) {
        const z = Math.min(Positioning.maximumZoom, Math.max(Positioning.minimumZoom, zoom));
        const values = { [Positioning.zoomKey]: z };
        const reach = root.offsetReach(z);
        for (const key of [Positioning.xKey, Positioning.yKey]) {
            const offset = Number(root.values[key]);
            if (Math.abs(offset) > reach)
                values[key] = Math.sign(offset) * reach;
        }
        root.library.setPropertyValues(values);
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 12

        RowLayout {
            Layout.fillWidth: true

            Button {
                text: qsTr("Back")
                onClicked: root.library.clearSelection()
            }
            Label {
                Layout.fillWidth: true
                elide: Text.ElideRight
                textFormat: Text.PlainText
                font.pointSize: 16
                text: root.chosen.displayTitle
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 16

            Rectangle {
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.preferredWidth: 3
                color: palette.base
                border.width: 1
                border.color: palette.mid

                Image {
                    id: preview
                    anchors.fill: parent
                    anchors.margins: 1
                    // Hidden under a moving GIF, which would show it through its clear areas.
                    visible: !(player.item && player.item.shown)
                    asynchronous: true
                    fillMode: Image.PreserveAspectFit
                    sourceSize: Qt.size(1920, 1080)
                    source: root.chosen.previewSource
                }
                // A GIF preview moves while this page is shown, and stops with it or a minimised window.
                Loader {
                    id: player
                    anchors.fill: preview
                    active: root.visible && preview.status === Image.Ready && Window.visibility !== Window.Minimized
                            && Window.visibility !== Window.Hidden
                    sourceComponent: AnimatedPreview {
                        source: root.chosen.previewSource
                    }
                }
                Label {
                    anchors.centerIn: parent
                    visible: preview.status === Image.Error || (root.chosen.usable && preview.status === Image.Null)
                    textFormat: Text.PlainText
                    color: palette.placeholderText
                    text: qsTr("No preview")
                }
            }

            ColumnLayout {
                Layout.fillHeight: true
                Layout.fillWidth: true
                Layout.preferredWidth: 2
                spacing: 8

                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    text: {
                        let parts = [root.chosen.fromWallpaperEngine ? qsTr("%1 from Wallpaper Engine").arg(root.chosen.type)
                                                                     : root.chosen.type];
                        if (root.chosen.author !== "")
                            parts.push(qsTr("by %1").arg(root.chosen.author));
                        if (root.chosen.tags.length > 0)
                            parts.push(root.chosen.tags.join(", "));
                        return parts.join(" · ");
                    }
                }

                ScrollView {
                    id: settingsView

                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    contentWidth: availableWidth

                    ColumnLayout {
                        width: parent.width
                        spacing: 8

                        // The wheel moves the settings at once, as a desktop list does. Left to the view,
                        // each notch sets them gliding, and a press while they glide only stops them: the
                        // first click on a control just scrolled to (Frame as Cover, at the bottom) was lost.
                        WheelHandler {
                            onWheel: event => {
                                const view = settingsView.contentItem;
                                const step = event.pixelDelta.y !== 0
                                    ? event.pixelDelta.y
                                    : event.angleDelta.y / 120 * Qt.styleHints.wheelScrollLines * 20;
                                view.contentY = Math.max(0, Math.min(view.contentHeight - view.height, view.contentY - step));
                                event.accepted = true;
                            }
                        }

                        Label {
                            // Beside an author's labels or headings too: they are not settings.
                            visible: !Array.prototype.some.call(root.page, entry => entry.kind === "setting")
                            textFormat: Text.PlainText
                            color: palette.placeholderText
                            text: root.chosen.declaresSettings ? qsTr("WallpaperX cannot offer this wallpaper's settings.")
                                                               : qsTr("This wallpaper has no settings of its own.")
                        }

                        // The page as its author laid it out: each entry a group's heading, a label, or a
                        // setting's row, shown while its condition holds and its group is open.
                        Repeater {
                            model: root.page

                            delegate: ColumnLayout {
                                id: entry

                                required property settingsEntry modelData
                                required property int index

                                Layout.fillWidth: true
                                spacing: 4
                                visible: root.shownEntries[entry.index] !== false
                                         && !(entry.modelData.group >= 0 && root.closedGroups[entry.modelData.group] === true)

                                // A click opens or closes the entries after it, up to the next heading.
                                Button {
                                    id: heading

                                    readonly property bool open: root.closedGroups[entry.index] !== true

                                    Layout.fillWidth: true
                                    visible: entry.modelData.kind === "group"
                                    flat: true
                                    onClicked: root.toggleGroup(entry.index)
                                    // A Label of its own, so the author's text is shown plain. A heading
                                    // with no text of its own still says what it opens and closes.
                                    contentItem: Label {
                                        elide: Text.ElideRight
                                        textFormat: Text.PlainText
                                        font.bold: true
                                        text: (heading.open ? "▾ " : "▸ ")
                                              + (entry.modelData.lines.length > 0 ? entry.modelData.lines[0].text : qsTr("Settings"))
                                    }
                                }

                                // An author's label, plain text: nothing in it is fetched or followed.
                                Repeater {
                                    model: entry.modelData.kind === "label" ? entry.modelData.lines : []

                                    delegate: Item {
                                        id: line

                                        required property var modelData

                                        Layout.fillWidth: true
                                        implicitHeight: line.modelData.rule ? 9 : lineText.implicitHeight

                                        Rectangle {
                                            visible: line.modelData.rule
                                            anchors.verticalCenter: parent.verticalCenter
                                            width: parent.width
                                            height: 1
                                            color: palette.mid
                                        }
                                        Label {
                                            id: lineText

                                            visible: !line.modelData.rule
                                            width: parent.width
                                            wrapMode: Text.Wrap
                                            textFormat: Text.PlainText
                                            font.bold: line.modelData.bold
                                            // A blank line keeps its height.
                                            text: line.modelData.text === "" ? " " : line.modelData.text
                                        }
                                    }
                                }

                                Repeater {
                                    model: entry.modelData.kind === "setting" ? [entry.modelData.setting] : []

                                    delegate: RowLayout {
                                        id: row

                                        required property wallpaperProperty modelData
                                        readonly property var current: root.values[row.modelData.key]
                                        // A video's own sound, shown as sound on and a percentage whatever
                                        // wallpaper.json calls them.
                                        readonly property bool isMute: row.modelData.key === "mute"
                                        readonly property bool isVolume: row.modelData.key === "volume"
                                        // A float that takes only a few values, the speed: one button for each.
                                        readonly property bool isChoice: row.modelData.choices.length > 0
                                        readonly property bool isSlider: row.modelData.type === "float" && !row.isChoice
                                        // As many as the author asks for, trailing zeros kept.
                                        readonly property bool authorDecimals: entry.modelData.decimals >= 0
                                        // Otherwise from the value held, not the step: a default or a value set
                                        // elsewhere need not lie on the step's grid.
                                        readonly property int decimals: row.authorDecimals ? entry.modelData.decimals
                                                                                           : row.decimalsOf(Number(row.current))

                                        // Up to six; a binary rounding error such as 0.30000000000000004's is not a decimal.
                                        function decimalsOf(x) {
                                            for (let d = 0; d < 6; ++d) {
                                                const scaled = Math.abs(x) * Math.pow(10, d)
                                                if (Math.abs(scaled - Math.round(scaled)) < 1e-9 * Math.max(1, scaled))
                                                    return d
                                            }
                                            return 6
                                        }

                                        Layout.fillWidth: true

                                        Label {
                                            Layout.preferredWidth: 120
                                            elide: Text.ElideRight
                                            textFormat: Text.PlainText
                                            text: row.isMute ? qsTr("Sound") : row.isVolume ? qsTr("Volume") : row.modelData.label
                                        }
                                        Slider {
                                            Layout.fillWidth: true
                                            visible: row.isSlider
                                            from: row.modelData.minimum
                                            to: row.modelData.maximum
                                            stepSize: row.modelData.step
                                            snapMode: row.modelData.step > 0 ? Slider.SnapAlways : Slider.NoSnap
                                            value: row.isSlider ? row.current : 0
                                            onMoved: root.library.setPropertyValue(row.modelData.key, value)
                                        }
                                        Label {
                                            visible: row.isSlider
                                            textFormat: Text.PlainText
                                            // The value held with its decimals, up to six, and every digit before
                                            // the point.
                                            text: !row.isSlider ? ""
                                                : row.isVolume ? qsTr("%1 %").arg(Math.round(Number(row.current) * 100))
                                                : row.authorDecimals ? Number(row.current).toFixed(row.decimals)
                                                : String(Number(Number(row.current).toFixed(row.decimals)))
                                        }
                                        // A scene's choice: one of its options, by value.
                                        ComboBox {
                                            id: choice

                                            Layout.fillWidth: true
                                            visible: row.modelData.type === "choice"
                                            model: row.modelData.options
                                            textRole: "label"
                                            valueRole: "value"
                                            currentIndex: row.modelData.options.findIndex(option => option.value === row.current)
                                            onActivated: root.library.setPropertyValue(row.modelData.key, currentValue)

                                            // A style's own entry may read its text as markup (KDE's desktop
                                            // style's does), so the author's is drawn plain here; wrapped, so
                                            // never cut short into a tooltip. The closed box's text is plain
                                            // in every style: a TextField, or drawn natively.
                                            delegate: ItemDelegate {
                                                id: option

                                                required property var modelData
                                                required property int index

                                                width: ListView.view.width
                                                highlighted: choice.highlightedIndex === option.index
                                                Accessible.name: option.modelData.label
                                                contentItem: Label {
                                                    wrapMode: Text.Wrap
                                                    textFormat: Text.PlainText
                                                    // The chosen option, which a style's own entry marks.
                                                    font.bold: choice.currentIndex === option.index
                                                    color: option.highlighted ? option.palette.highlightedText : option.palette.text
                                                    text: option.modelData.label
                                                }
                                            }
                                        }
                                        // A scene's text, sent once editing ends. Text it cannot take stays in the
                                        // field, unsent, with why under it.
                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            visible: row.modelData.type === "text"
                                            spacing: 2

                                            TextField {
                                                id: textValue

                                                readonly property string held: row.modelData.type === "text" ? row.current : ""
                                                readonly property string refusal: row.modelData.type === "text"
                                                    ? row.modelData.textRefusal(text) : ""

                                                Layout.fillWidth: true
                                                text: held
                                                onHeldChanged: text = held
                                                onEditingFinished: {
                                                    if (refusal === "")
                                                        root.library.setPropertyValue(row.modelData.key, text);
                                                }

                                                // Reset puts back unsent text too, which `held` changing alone would not.
                                                Connections {
                                                    target: root.library
                                                    function onPropertyValuesReset() { textValue.text = textValue.held; }
                                                }
                                            }
                                            Label {
                                                Layout.fillWidth: true
                                                visible: text !== ""
                                                wrapMode: Text.Wrap
                                                textFormat: Text.PlainText
                                                color: palette.placeholderText
                                                text: textValue.refusal
                                            }
                                        }
                                        RowLayout {
                                            Layout.fillWidth: true
                                            visible: row.isChoice

                                            Repeater {
                                                model: row.modelData.choices

                                                delegate: Button {
                                                    required property real modelData

                                                    text: qsTr("%1×").arg(modelData)
                                                    checkable: true
                                                    // Exclusive, so a click on the speed already chosen leaves it chosen.
                                                    autoExclusive: true
                                                    checked: row.isChoice && Number(row.current) === modelData
                                                    onClicked: root.library.setPropertyValue(row.modelData.key, modelData)
                                                }
                                            }
                                        }
                                        Switch {
                                            visible: row.modelData.type === "bool"
                                            checked: row.modelData.type === "bool" && (row.current === true) !== row.isMute
                                            onToggled: root.library.setPropertyValue(row.modelData.key, checked !== row.isMute)
                                        }
                                        Rectangle {
                                            visible: row.modelData.type === "color"
                                            implicitWidth: 32
                                            implicitHeight: 20
                                            color: row.modelData.type === "color" ? row.current : "transparent"
                                            border.width: 1
                                            border.color: palette.mid
                                        }
                                        Button {
                                            visible: row.modelData.type === "color"
                                            text: qsTr("Change…")
                                            onClicked: {
                                                colorDialog.key = row.modelData.key;
                                                colorDialog.selectedColor = row.current;
                                                colorDialog.open();
                                            }
                                        }
                                        Item {
                                            Layout.fillWidth: !row.isSlider && !row.isChoice && row.modelData.type !== "choice"
                                                              && row.modelData.type !== "text"
                                        }
                                    }
                                }
                            }
                        }

                        // Holds the video or scene on its picture on the selected screen, whatever that screen's pause mode.
                        RowLayout {
                            Layout.fillWidth: true
                            visible: root.chosen.type === "video" || root.chosen.type === "scene"

                            Label {
                                Layout.preferredWidth: 120
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                                text: qsTr("Paused")
                            }
                            Switch {
                                checked: root.values["paused"] === true
                                onToggled: root.library.setPropertyValue("paused", checked)
                            }
                            Item {
                                Layout.fillWidth: true
                            }
                        }

                        // Where the picture sits on the chosen screen, one button per mode, as the speed.
                        RowLayout {
                            Layout.fillWidth: true

                            Label {
                                Layout.preferredWidth: 120
                                Layout.alignment: Qt.AlignTop
                                elide: Text.ElideRight
                                textFormat: Text.PlainText
                                text: qsTr("Position")
                            }
                            Flow {
                                Layout.fillWidth: true
                                spacing: 4

                                Repeater {
                                    model: root.chosen.positionModes

                                    delegate: Button {
                                        required property string modelData

                                        text: root.modeNames[modelData] ?? modelData
                                        checkable: true
                                        autoExclusive: true
                                        checked: root.positionMode === modelData
                                        onClicked: root.library.setPropertyValue(Positioning.modeKey, modelData)
                                    }
                                }
                            }
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            visible: root.positionMode === "free"

                            Label {
                                Layout.preferredWidth: 120
                                textFormat: Text.PlainText
                                text: qsTr("Zoom")
                            }
                            // On a log scale, so 1, Cover's size, sits halfway between 0.1 and 10.
                            Slider {
                                Layout.fillWidth: true
                                from: Math.log10(Positioning.minimumZoom)
                                to: Math.log10(Positioning.maximumZoom)
                                value: Math.log10(root.zoom)
                                onMoved: root.setZoom(Math.pow(10, value))
                            }
                            Label {
                                textFormat: Text.PlainText
                                text: qsTr("%1×").arg(root.zoom.toFixed(2))
                            }
                        }
                        Repeater {
                            model: [
                                { key: Positioning.xKey, label: qsTr("Horizontal") },
                                { key: Positioning.yKey, label: qsTr("Vertical") }
                            ]

                            // Fractions of the screen's width or height, shown as percentages.
                            delegate: RowLayout {
                                id: offsetRow

                                required property var modelData
                                readonly property real offset: Number(root.values[offsetRow.modelData.key] ?? 0)

                                Layout.fillWidth: true
                                visible: root.positionMode === "free"

                                Label {
                                    Layout.preferredWidth: 120
                                    textFormat: Text.PlainText
                                    text: offsetRow.modelData.label
                                }
                                Slider {
                                    Layout.fillWidth: true
                                    from: -root.offsetReach(root.zoom)
                                    to: root.offsetReach(root.zoom)
                                    value: offsetRow.offset
                                    onMoved: root.library.setPropertyValue(offsetRow.modelData.key, value)
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    text: qsTr("%1 %").arg(Math.round(offsetRow.offset * 100))
                                }
                            }
                        }
                        Button {
                            Layout.leftMargin: 120
                            visible: root.positionMode === "free"
                            text: qsTr("Frame as Cover")
                            onClicked: root.library.setPropertyValues({
                                [Positioning.zoomKey]: 1.0,
                                [Positioning.xKey]: 0.0,
                                [Positioning.yKey]: 0.0
                            })
                        }
                    }
                }

                Label {
                    Layout.fillWidth: true
                    visible: root.applier.liveOutput !== ""
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: palette.placeholderText
                    text: qsTr("Changes to these settings reach %1 as you make them.").arg(root.applier.liveOutput)
                }
                Label {
                    Layout.fillWidth: true
                    visible: root.applier.liveError !== ""
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    text: root.applier.liveError
                }

                RowLayout {
                    Layout.fillWidth: true

                    Button {
                        text: qsTr("Reset to defaults")
                        onClicked: root.library.resetPropertyValues()
                    }
                    Item {
                        Layout.fillWidth: true
                    }
                    BusyIndicator {
                        Layout.preferredHeight: applyButton.implicitHeight
                        Layout.preferredWidth: applyButton.implicitHeight
                        visible: root.applier.applyState === ApplyController.Working
                        running: visible
                    }
                    Button {
                        id: applyButton
                        text: qsTr("Apply")
                        enabled: root.applier.blockedReason === "" && root.applier.applyState !== ApplyController.Working
                        onClicked: root.applier.apply()
                    }
                }
                // Why Apply is unavailable, else how the last one went.
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    visible: text !== ""
                    text: root.applier.blockedReason !== "" && root.applier.applyState !== ApplyController.Working
                        ? root.applier.blockedReason
                        : root.applier.applyMessage
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    visible: text !== ""
                    text: root.applier.processorNotice
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    visible: text !== ""
                    text: root.applier.partlySupportedNotice
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    visible: text !== ""
                    text: root.applier.settingsNotAppliedNotice
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    visible: text !== ""
                    text: root.applier.failedNotice
                }
            }
        }
    }

    ColorDialog {
        id: colorDialog

        property string key

        onAccepted: root.library.setPropertyValue(colorDialog.key, colorDialog.selectedColor)
    }
}
