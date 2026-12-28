// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import QtQuick.Templates as T
import WallpaperX
import WallpaperXStyle

// Beside the library, always: the wallpaper opened from it, or else what the chosen screen shows, with its settings
// live there. Its preview and what it is, the button that sets it on the chosen screen and how that went, then how it
// shows on that screen and the screen's own settings, then a control per property writing to the library. For one
// that cannot be used, why, in place of what is its own. What a change led to stays in view under the scroll. It
// reaches the window's top, where it is empty for the window's buttons and to move the window by.
Rectangle {
    id: root

    required property LibraryManager library
    required property LibraryShelf shelf
    required property ApplyController applier
    required property KScreenClient kscreen
    required property DaemonClient daemon
    // The frame rate of every screen that has none of its own, as being set or else as the daemon has it.
    required property int everyScreenFrameRate
    // What each screen shows, by connector: { listed, title }, `listed` the library's wallpaper it is, usable or not, or
    // undefined; and whether that is the daemon's answer, so a screen missing from it shows nothing set.
    required property var shown
    required property bool shownKnown
    // The wallpaper opened from the library, whether it can be used or not, else the chosen screen's; blank for
    // neither.
    required property wallpaper chosen
    // Whether `chosen` was opened from the library and is not what the chosen screen shows.
    required property bool opened
    // The window says itself that the service does not answer, so the panel does not; nor where one of its own failures
    // ends with that.
    property bool serviceSaid: false
    readonly property string serviceProblem: root.daemon.state === DaemonClient.Unavailable && !root.serviceSaid
        && ![root.applier.applyMessage, root.applier.liveError, ...root.screenFailures]
            .some(failure => failure.endsWith(root.daemon.unavailableReason))
        ? root.daemon.unavailableReason : ""
    // Whether WallpaperX is the program in use, rather than another. The preview plays only then, or under the pointer.
    property bool inUse: true
    // As WheelScroll takes it.
    property real windowEdgeRight: 0
    // As WindowHandle takes it.
    property bool edgeHeld: false

    // A window for choosing a picture or video is open.
    readonly property bool choosing: picturePicker.isOpen || pictureDialog.visible

    // The chosen screen's own failures, for the window to show while this is hidden.
    readonly property alias screenFailures: screenSettings.failures

    readonly property real margin: 22
    // The narrowest that shows every control whole: the widest of them is the row of ways to position a picture, with
    // every one there is.
    readonly property real leastWidth: positions.widthFor(Object.values(root.modeNames)) + 2 * root.margin + side.width

    readonly property string output: root.kscreen.selectedOutput
    readonly property string screenName: root.kscreen.screenNames[root.output] ?? root.output
    readonly property bool showsWallpaper: root.chosen.filePath !== ""
    // The chosen screen shows the open wallpaper, kept in step with these controls.
    readonly property bool here: root.applier.liveOutput !== ""
    readonly property bool applying: root.applier.applyState === ApplyController.Working
    // More than one that a wallpaper can be set on, which one mirroring another is not.
    readonly property bool severalScreens: root.kscreen.monitors.filter(monitor => monitor.selectable).length > 1
    readonly property bool favoured: root.shelf.favourites.includes(root.chosen.filePath)
    readonly property bool pausable: root.chosen.type === "video" || root.chosen.type === "scene"
    // With no wallpaper to show, why not.
    readonly property string nothingShown: {
        if (root.showsWallpaper)
            return "";
        if (root.output === "")
            return qsTr("Choose a screen at the top to see what it shows, or open a wallpaper from the library.");
        const onScreen = root.shown[root.output];
        if (onScreen !== undefined) {
            // What the library is not read for yet, or has another version of by now, is only named.
            const sentence = onScreen.listed && !onScreen.listed.usable
                    ? qsTr("%1 still shows %2, which WallpaperX can no longer set.")
                : !onScreen.listed && root.library.state === LibraryManager.Ready
                    ? qsTr("%1 shows %2, which is not in the library.")
                : qsTr("%1 shows %2.");
            // In one pass: chained arg() would fill a "%2" inside the screen's name too.
            return sentence.replace(/%[12]/g, p => p === "%1" ? root.screenName : onScreen.title);
        }
        return root.shownKnown ? qsTr("%1 shows nothing set by WallpaperX.").arg(root.screenName)
                               : qsTr("What %1 shows is not known yet.").arg(root.screenName);
    }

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
    readonly property bool offersSettings: Array.prototype.some.call(root.page, entry => entry.kind === "setting")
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
    // A popup stays open when what it opened from is hidden: it would float over the settings shown instead.
    onVisibleChanged: {
        if (!root.visible)
            colorPicker.close();
    }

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

    // The picture setting a window for choosing a file is open for, of the wallpaper at `path` on the screen `output`; and the last file
    // that could not be used, by its setting's key, and why.
    property var pictureFor: ({ path: "", output: "", setting: null })
    property var refusedPicture: ({ key: "", why: "" })
    // The running service is older than the app, and takes none.
    readonly property bool picturesUnknown: root.daemon.state === DaemonClient.Ready && !root.daemon.knowsPictureSettings

    function choosePicture(setting: wallpaperProperty) {
        if (pictureDialog.visible)
            return;
        // Asked again while open, the desktop's window stays what it was opened for, unless it never came: then it is given up here, and
        // the app's own opens for this setting.
        const wasOpen = picturePicker.isOpen;
        picturePicker.open(root.Window.window, pictureDialog.title, pictureDialog.nameFilters);
        if (wasOpen && picturePicker.isOpen)
            return;
        root.pictureFor = { path: root.library.selectedPath, output: root.output, setting: setting };
        root.forgetRefusal();
    }
    // Another wallpaper or screen may have been chosen meanwhile: the picture was not chosen for that.
    function takePicture(file: url) {
        const setting = root.pictureFor.setting;
        if (setting === null || String(file) === "" || root.pictureFor.path !== root.library.selectedPath)
            return;
        const elsewhere = root.pictureFor.output !== root.output;
        const why = elsewhere ? qsTr("The file was not used, as another screen was chosen meanwhile. Choose it again for the screen it is for.")
                              : setting.pictureRefusal(file);
        root.refusedPicture = { key: setting.key, why: why };
        if (why !== "")
            return;
        const value = setting.pictureValue(file);
        if (root.values[setting.key] === value)
            root.applier.sendAgain();
        else
            root.library.setPropertyValue(setting.key, value);
    }
    function forgetRefusal() {
        root.refusedPicture = { key: "", why: "" };
    }

    // Both are about the screen they were opened or said for.
    onOutputChanged: {
        colorPicker.close();
        root.forgetRefusal();
    }

    color: Theme.panel

    Rectangle {
        id: side

        width: 1
        height: parent.height
        color: Theme.glassEdge
    }

    // Notes that may come and go by themselves: scrolled past, they do not move what is in view.
    component PassingNotes: ColumnLayout {
        id: notes

        required property Flickable view
        property real tall: 0

        Layout.fillWidth: true
        spacing: 0
        onHeightChanged: {
            const end = notes.mapToItem(notes.view.contentItem, 0, 0).y + notes.tall;
            const by = notes.height - notes.tall;
            notes.tall = notes.height;
            if (end <= notes.view.contentY)
                notes.view.contentY += by;
        }
    }

    // A slider's value beside it, in the room for the widest the slider can bring it to, so dragging never moves the row.
    component SliderValue: Label {
        id: sliderValue

        required property string widest
        readonly property real room: Math.max(36, Math.ceil(widestText.advanceWidth), Math.ceil(sliderValue.implicitWidth),
                                              sliderValue.roomKept)
        // A value set elsewhere may have more decimals than the slider's own. Its room is kept, set here, by the moves of
        // the slider that replace it, and given up at any other change of the value.
        property real roomKept: 0

        Layout.preferredWidth: sliderValue.room
        onTextChanged: sliderValue.roomKept = 0
        horizontalAlignment: Text.AlignRight
        font.family: Theme.monoFamily
        font.pixelSize: Theme.captionSize
        color: Theme.mutedText

        TextMetrics {
            id: widestText

            font: sliderValue.font
            text: sliderValue.widest
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.leftMargin: side.width
        spacing: 0

        // Outside the scroll, so nothing passes under the window's buttons.
        WindowHandle {
            Layout.fillWidth: true
            Layout.preferredHeight: Theme.underWindowButtons
            edgeHeld: root.edgeHeld
        }
        WheelScroll {
            id: scroll

            Layout.fillWidth: true
            Layout.fillHeight: true
            padding: root.margin
            topPadding: 0
            windowEdgeRight: root.windowEdgeRight

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 0

                // The wallpaper: what it is, and for one that cannot be used, why.
                ColumnLayout {
                    Layout.fillWidth: true
                    visible: root.showsWallpaper
                    spacing: 0

                    // Empty over one opened from the library, and as high, so the preview stays in its place.
                    Caption {
                        Layout.fillWidth: true
                        Layout.minimumHeight: 34
                        Layout.bottomMargin: 12
                        verticalAlignment: Text.AlignVCenter
                        text: root.opened ? "" : qsTr("Showing now")
                    }

                    Rectangle {
                        id: picture

                        // Whether the scroll shows any of it.
                        readonly property bool inView: {
                            const view = scroll.contentItem as Flickable;
                            // What mapToItem() depends on, which it does not tell a binding.
                            void picture.y;
                            const top = picture.mapToItem(view.contentItem, 0, 0).y - view.contentY;
                            return top + picture.height > 0 && top < view.height;
                        }

                        Layout.fillWidth: true
                        Layout.preferredHeight: width * 9 / 16
                        clip: true
                        color: Theme.field

                        // Hidden once scrolled away, as it is with the panel, so its moving picture is let go of.
                        PreviewPicture {
                            id: preview

                            anchors.fill: parent
                            visible: picture.inView
                            source: root.chosen.previewSource
                            // As large as the panel can be made, so it is never drawn larger than it is read.
                            readSize: Qt.size(Theme.widestPanel, Theme.widestPanel * 9 / 16)
                            playing: true
                            paused: !root.inUse && !previewHover.hovered
                        }
                        HoverHandler {
                            id: previewHover
                        }
                        // In its place for as long as it takes to read. At the size of the library's tile, or of the
                        // screen's picture, which has most often been read already, so it is there at once.
                        Image {
                            anchors.fill: parent
                            asynchronous: true
                            fillMode: Image.PreserveAspectCrop
                            sourceSize: root.opened ? Theme.tilePictureSize : Theme.screenPictureSize
                            source: preview.status === Image.Loading ? root.chosen.previewSource : ""
                        }
                        Label {
                            anchors.centerIn: parent
                            visible: preview.status === Image.Error || preview.status === Image.Null
                            font.pixelSize: Theme.noteSize
                            color: Theme.mutedText
                            text: qsTr("No preview")
                        }
                    }

                    Label {
                        Layout.fillWidth: true
                        Layout.topMargin: 18
                        wrapMode: Text.Wrap
                        font.family: Theme.headingFamily
                        font.weight: Font.DemiBold
                        font.pixelSize: Theme.titleSize
                        lineHeight: 1.05
                        text: root.chosen.displayTitle
                    }
                    Caption {
                        Layout.fillWidth: true
                        Layout.topMargin: 6
                        wrapMode: Text.Wrap
                        lineHeight: 1.3
                        text: {
                            let parts = [Theme.kindName(root.chosen.type) || qsTr("Wallpaper"),
                                         root.chosen.fromWallpaperEngine ? qsTr("Wallpaper Engine") : qsTr("WallpaperX")];
                            if (root.chosen.author !== "")
                                parts.push(qsTr("by %1").arg(root.chosen.author));
                            return parts.join(" · ");
                        }
                    }
                    Caption {
                        Layout.fillWidth: true
                        Layout.topMargin: 2
                        visible: root.chosen.tags.length > 0
                        wrapMode: Text.Wrap
                        lineHeight: 1.3
                        font.capitalization: Font.MixedCase
                        text: root.chosen.tags.join(", ")
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.topMargin: 18
                        implicitHeight: whyNot.implicitHeight + 2 * whyNot.anchors.margins
                        visible: !root.chosen.usable
                        radius: Theme.radius
                        color: "transparent"
                        border.color: Theme.outline

                        ColumnLayout {
                            id: whyNot

                            anchors.fill: parent
                            anchors.margins: 14
                            spacing: 6

                            Label {
                                Layout.fillWidth: true
                                wrapMode: Text.Wrap
                                font.weight: Font.DemiBold
                                text: qsTr("WallpaperX cannot show this one")
                            }
                            Label {
                                Layout.fillWidth: true
                                wrapMode: Text.Wrap
                                font.pixelSize: Theme.smallSize
                                color: Theme.mutedText
                                text: root.chosen.problem
                            }
                        }
                    }
                }

                // Setting it, and how that went.
                ColumnLayout {
                    Layout.fillWidth: true
                    visible: root.chosen.usable
                    spacing: 0

                    RowLayout {
                        Layout.fillWidth: true
                        Layout.topMargin: 18
                        spacing: 8

                        Button {
                            id: setButton

                            Layout.fillWidth: true
                            verticalPadding: 13
                            highlighted: !root.here
                            enabled: root.applier.blockedReason === "" && !root.applying
                            font.pixelSize: Theme.bodySize
                            font.weight: Font.DemiBold
                            // Shown there already, setting it again also switches that desktop to WallpaperX, should it
                            // not be.
                            text: root.output === "" ? qsTr("Set on a screen")
                                : root.here ? qsTr("Set on %1 again").arg(root.screenName)
                                : qsTr("Set on %1").arg(root.screenName)
                            onClicked: root.applier.apply()
                            contentItem: RowLayout {
                                spacing: 10

                                // The spinner's height also without it, so the button keeps its own.
                                Item {
                                    Layout.fillWidth: true
                                    implicitHeight: 20
                                }
                                BusyIndicator {
                                    Layout.preferredWidth: 20
                                    Layout.preferredHeight: 20
                                    visible: root.applying
                                    running: visible
                                }
                                Text {
                                    Layout.maximumWidth: setButton.availableWidth - 30
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText
                                    font: setButton.font
                                    color: setButton.highlighted ? Theme.onAccent : Theme.mutedText
                                    text: setButton.text
                                }
                                Item {
                                    Layout.fillWidth: true
                                }
                            }
                        }
                        HeartButton {
                            Layout.preferredWidth: setButton.implicitHeight
                            Layout.preferredHeight: setButton.implicitHeight
                            glyphSize: 18
                            marked: root.favoured
                            onClicked: root.shelf.setFavourite(root.chosen.filePath, !root.favoured)
                        }
                    }
                    Button {
                        Layout.fillWidth: true
                        Layout.topMargin: 8
                        verticalPadding: 9
                        visible: root.severalScreens
                        enabled: root.applier.canApplyToEveryScreen
                        text: qsTr("Set on every screen")
                        onClicked: root.applier.applyToEveryScreen()
                    }
                    // Why it cannot be set on the chosen screen, and how the last time went, which may have been for others.
                    // The service's own reason is said once, here or by the window, and the wallpaper's beside it. That it was
                    // not applied stays true; that it is on a screen is only known while the service can be read.
                    Note {
                        text: root.applying || root.applier.blockedReason === root.daemon.unavailableReason ? ""
                            : root.applier.blockedReason
                    }
                    Note {
                        text: root.applying ? "" : root.serviceProblem
                    }
                    Note {
                        failure: root.applier.applyState === ApplyController.Failed
                        text: root.applier.applyState !== ApplyController.Done || root.daemon.state === DaemonClient.Ready
                            ? root.applier.applyMessage : ""
                    }
                    Note {
                        text: root.here ? qsTr("Changes to these settings reach %1 as you make them.").arg(root.screenName)
                            : root.output !== "" && root.applier.blockedReason === ""
                              ? qsTr("%1 keeps its wallpaper until you set this one.").arg(root.screenName)
                            : ""
                    }
                    Note {
                        text: root.applier.processorNotice
                    }
                    PassingNotes {
                        view: scroll.contentItem as Flickable

                        InfoNote {
                            text: root.applier.partlySupportedNotice
                        }
                        InfoNote {
                            text: root.applier.choicesForgottenNotice
                        }
                    }
                    Note {
                        text: root.applier.settingsNotAppliedNotice
                    }
                    Note {
                        // A path has nowhere else to be broken.
                        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                        text: root.applier.picturesNotShownNotice
                    }
                    Note {
                        text: root.applier.picturesNotCompressedNotice
                    }
                }

                // How it shows on the chosen screen, then that screen's own settings, kept by the daemon whatever
                // wallpaper it shows.
                Caption {
                    Layout.fillWidth: true
                    Layout.topMargin: root.showsWallpaper ? 22 : 0
                    Layout.bottomMargin: 4
                    visible: root.output !== "" || root.chosen.usable
                    elide: Text.ElideRight
                    text: root.output === "" ? qsTr("On the screen") : qsTr("On %1").arg(root.screenName)
                }
                Note {
                    Layout.topMargin: 0
                    Layout.bottomMargin: 10
                    text: root.nothingShown
                }
                // With no Set button to say it under.
                Note {
                    Layout.topMargin: 0
                    Layout.bottomMargin: 10
                    text: root.chosen.usable ? "" : root.serviceProblem
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    visible: root.chosen.usable
                    spacing: 0

                    // Holds the video or scene on its picture on the selected screen, whatever that screen's pause
                    // mode.
                    PanelRow {
                        visible: root.pausable
                        label: qsTr("Paused")

                        Switch {
                            Accessible.name: qsTr("Paused")
                            checked: root.values["paused"] === true
                            onToggled: root.library.setPropertyValue("paused", checked)
                        }
                    }
                    // Where the picture sits on the chosen screen.
                    PanelRow {
                        label: qsTr("Position")
                        wide: true

                        SegmentedChoice {
                            id: positions

                            Layout.fillWidth: true
                            Accessible.name: qsTr("Position")
                            options: root.chosen.positionModes.map(mode => ({ value: mode, text: root.modeNames[mode] ?? mode }))
                            current: root.positionMode
                            onChosen: mode => root.library.setPropertyValue(Positioning.modeKey, mode)
                        }
                    }
                    // On a log scale, so 1, Cover's size, sits halfway between 0.1 and 10.
                    PanelRow {
                        id: zoomRow

                        function shown(zoom: real): string {
                            return qsTr("%1×").arg(zoom.toFixed(2));
                        }

                        visible: root.positionMode === "free"
                        label: qsTr("Zoom")

                        Slider {
                            Layout.fillWidth: true
                            Layout.preferredWidth: 130
                            from: Math.log10(Positioning.minimumZoom)
                            to: Math.log10(Positioning.maximumZoom)
                            value: Math.log10(root.zoom)
                            onMoved: root.setZoom(Math.pow(10, value))
                            Accessible.name: qsTr("Zoom")
                        }
                        SliderValue {
                            text: zoomRow.shown(root.zoom)
                            widest: zoomRow.shown(Positioning.maximumZoom)
                        }
                    }
                    Repeater {
                        model: [
                            { key: Positioning.xKey, label: qsTr("Horizontal") },
                            { key: Positioning.yKey, label: qsTr("Vertical") }
                        ]

                        // Fractions of the screen's width or height, shown as percentages.
                        delegate: PanelRow {
                            id: offsetRow

                            required property var modelData
                            readonly property real offset: Number(root.values[offsetRow.modelData.key] ?? 0)

                            function shown(offset: real): string {
                                return qsTr("%1 %").arg(Math.round(offset * 100));
                            }

                            visible: root.positionMode === "free"
                            label: offsetRow.modelData.label

                            Slider {
                                Layout.fillWidth: true
                                Layout.preferredWidth: 130
                                from: -root.offsetReach(root.zoom)
                                to: root.offsetReach(root.zoom)
                                value: offsetRow.offset
                                // A stored offset can lie past the slider's reach, and be written wider than any it
                                // brings.
                                onMoved: {
                                    const room = offsetShown.room;
                                    root.library.setPropertyValue(offsetRow.modelData.key, value);
                                    offsetShown.roomKept = room;
                                }
                                Accessible.name: offsetRow.modelData.label
                            }
                            SliderValue {
                                id: offsetShown

                                text: offsetRow.shown(offsetRow.offset)
                                // At any zoom, so dragging that does not move this either.
                                widest: offsetRow.shown(-root.offsetReach(Positioning.maximumZoom))
                            }
                        }
                    }
                    PanelRow {
                        visible: root.positionMode === "free"
                        label: qsTr("Framing")

                        Button {
                            text: qsTr("Frame as Cover")
                            onClicked: root.library.setPropertyValues({
                                [Positioning.zoomKey]: 1.0,
                                [Positioning.xKey]: 0.0,
                                [Positioning.yKey]: 0.0
                            })
                        }
                    }
                }
                ScreenSettings {
                    id: screenSettings

                    Layout.fillWidth: true
                    visible: root.output !== ""
                    kscreen: root.kscreen
                    daemon: root.daemon
                    applier: root.applier
                    everyScreenFrameRate: root.everyScreenFrameRate
                }
                Repeater {
                    model: screenSettings.messages

                    delegate: Note {
                        required property string modelData

                        failure: true
                        text: modelData
                    }
                }

                // The wallpaper's own settings.
                ColumnLayout {
                    Layout.fillWidth: true
                    visible: root.chosen.usable
                    spacing: 0

                    // Reset at the top, so it is reached however long the settings under it run.
                    RowLayout {
                        Layout.fillWidth: true
                        Layout.topMargin: 22
                        Layout.bottomMargin: 4
                        spacing: 8

                        Caption {
                            Layout.fillWidth: true
                            text: qsTr("This wallpaper")
                        }
                        Button {
                            id: resetButton

                            flat: true
                            leftPadding: 8
                            rightPadding: 8
                            font.pixelSize: Theme.noteSize
                            text: qsTr("Reset to defaults")
                            onClicked: root.library.resetPropertyValues()
                            ToolTip.visible: resetButton.hovered
                            ToolTip.text: root.chosen.type === "scene"
                                ? qsTr("Puts every setting of this wallpaper back to its default, Position and Paused included, and forgets what you moved or chose inside it.")
                                : root.pausable
                                ? qsTr("Puts every setting of this wallpaper back to its default, Position and Paused included.")
                                : qsTr("Puts every setting of this wallpaper back to its default, Position included.")
                        }
                    }
                    Label {
                        Layout.fillWidth: true
                        Layout.topMargin: 4
                        Layout.bottomMargin: 8
                        // Beside an author's labels or headings too: they are not settings.
                        visible: !root.offersSettings
                        wrapMode: Text.Wrap
                        font.pixelSize: Theme.smallSize
                        color: Theme.mutedText
                        text: root.chosen.declaresSettings || root.applier.settingsLeftOutNotice !== ""
                              ? qsTr("WallpaperX cannot offer this wallpaper's settings.")
                              : qsTr("This wallpaper has no settings of its own.")
                    }
                    PassingNotes {
                        view: scroll.contentItem as Flickable

                        InfoNote {
                            Layout.topMargin: 4
                            Layout.bottomMargin: 8
                            text: root.offersSettings ? root.applier.settingsLeftOutNotice : ""
                        }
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
                            spacing: 0
                            visible: root.shownEntries[entry.index] !== false
                                     && !(entry.modelData.group >= 0 && root.closedGroups[entry.modelData.group] === true)

                            // A click opens or closes the entries after it, up to the next heading. A heading with no
                            // text of its own still says what it opens and closes.
                            T.Button {
                                id: heading

                                readonly property bool open: root.closedGroups[entry.index] !== true

                                Layout.fillWidth: true
                                visible: entry.modelData.kind === "group"
                                implicitWidth: implicitContentWidth + leftPadding + rightPadding
                                implicitHeight: implicitContentHeight + topPadding + bottomPadding
                                topPadding: 12
                                bottomPadding: 8
                                hoverEnabled: true
                                text: entry.modelData.lines.length > 0 ? entry.modelData.lines[0].text : qsTr("Settings")
                                onClicked: root.toggleGroup(entry.index)

                                Accessible.role: Accessible.Button
                                Accessible.name: heading.text

                                contentItem: RowLayout {
                                    Label {
                                        Layout.fillWidth: true
                                        elide: Text.ElideRight
                                        font.family: Theme.headingFamily
                                        font.weight: Font.DemiBold
                                        font.pixelSize: Theme.bodySize
                                        text: heading.text
                                    }
                                    Label {
                                        color: heading.hovered ? Theme.text : Theme.mutedText
                                        text: heading.open ? "−" : "+"
                                    }
                                }
                                background: Item {
                                    Rectangle {
                                        width: parent.width
                                        height: 1
                                        color: Theme.rule
                                    }
                                    FocusRing {
                                        shown: heading.visualFocus
                                    }
                                }
                            }

                            // An author's label, plain text: nothing in it is fetched or followed.
                            Repeater {
                                model: entry.modelData.kind === "label" ? entry.modelData.lines : []

                                delegate: Item {
                                    id: line

                                    required property var modelData

                                    Layout.fillWidth: true
                                    Layout.bottomMargin: 2
                                    implicitHeight: line.modelData.rule ? 9 : lineText.implicitHeight

                                    Rectangle {
                                        visible: line.modelData.rule
                                        anchors.verticalCenter: parent.verticalCenter
                                        width: parent.width
                                        height: 1
                                        color: Theme.edge
                                    }
                                    Label {
                                        id: lineText

                                        visible: !line.modelData.rule
                                        width: parent.width
                                        wrapMode: Text.Wrap
                                        font.pixelSize: Theme.noteSize
                                        font.bold: line.modelData.bold
                                        lineHeight: 1.3
                                        color: line.modelData.bold ? Theme.secondaryText : Theme.mutedText
                                        // A blank line keeps its height.
                                        text: line.modelData.text === "" ? " " : line.modelData.text
                                    }
                                }
                            }

                            Repeater {
                                model: entry.modelData.kind === "setting" ? [entry.modelData.setting] : []

                                delegate: PanelRow {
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
                                    readonly property bool isPicture: row.modelData.type === "picture"
                                    // The path of the user's own; empty for the wallpaper's.
                                    readonly property string picture: row.isPicture ? row.current ?? "" : ""

                                    // Up to six; a binary rounding error such as 0.30000000000000004's is not a decimal.
                                    function decimalsOf(x) {
                                        for (let d = 0; d < 6; ++d) {
                                            const scaled = Math.abs(x) * Math.pow(10, d)
                                            if (Math.abs(scaled - Math.round(scaled)) < 1e-9 * Math.max(1, scaled))
                                                return d
                                        }
                                        return 6
                                    }
                                    // A slider's value with `decimals` decimals, and every digit before the point.
                                    function shown(x: real, decimals: int): string {
                                        return row.isVolume ? qsTr("%1 %").arg(Math.round(x * 100)) : x.toFixed(decimals);
                                    }
                                    // The longest a slider's value is written: at its ends or its default, with the most
                                    // decimals dragging it, or a reset, can bring.
                                    readonly property string widest: {
                                        if (!row.isSlider)
                                            return "";
                                        const setting = row.modelData;
                                        const ends = [setting.minimum, setting.maximum, Number(setting.defaultValue)];
                                        const decimals = row.authorDecimals ? entry.modelData.decimals
                                            : setting.step > 0 ? Math.max(...ends.concat(setting.step).map(row.decimalsOf)) : 6;
                                        return ends.map(end => row.shown(end, decimals)).reduce((a, b) => b.length > a.length ? b : a);
                                    }

                                    label: row.isMute ? qsTr("Sound") : row.isVolume ? qsTr("Volume") : row.modelData.label
                                    wide: row.isPicture || (row.isChoice && row.modelData.choices.length > 4)
                                    note: !row.isPicture ? textValue.refusal
                                        : root.picturesUnknown ? qsTr("The WallpaperX service that is running is older than the app, and cannot show a picture or video of yours yet.")
                                        : root.refusedPicture.key === row.modelData.key ? root.refusedPicture.why : ""

                                    Slider {
                                        Layout.fillWidth: true
                                        Layout.preferredWidth: 130
                                        visible: row.isSlider
                                        from: row.modelData.minimum
                                        to: row.modelData.maximum
                                        stepSize: row.modelData.step
                                        snapMode: row.modelData.step > 0 ? Slider.SnapAlways : Slider.NoSnap
                                        // Undefined for the moment a newly chosen page is shown with the last values.
                                        value: row.isSlider ? row.current ?? 0 : 0
                                        onMoved: {
                                            const room = valueShown.room;
                                            root.library.setPropertyValue(row.modelData.key, value);
                                            // Last: the new text has just given it up.
                                            valueShown.roomKept = room;
                                        }
                                        Accessible.name: row.label
                                    }
                                    SliderValue {
                                        id: valueShown

                                        readonly property real held: Number(row.current)

                                        visible: row.isSlider
                                        // Without the author's word for them, the decimals of the value held, not the
                                        // step's: a default or a value set elsewhere need not lie on the step's grid.
                                        text: !row.isSlider ? ""
                                            : row.isVolume || row.authorDecimals ? row.shown(held, entry.modelData.decimals)
                                            : String(Number(row.shown(held, row.decimalsOf(held))))
                                        widest: row.widest
                                    }
                                    // A scene's choice: one of its options, by value.
                                    ComboBox {
                                        Layout.fillWidth: true
                                        Layout.preferredWidth: Math.min(190, implicitWidth)
                                        visible: row.modelData.type === "choice"
                                        model: row.modelData.options
                                        textRole: "label"
                                        valueRole: "value"
                                        currentIndex: row.modelData.options.findIndex(option => option.value === row.current)
                                        onActivated: root.library.setPropertyValue(row.modelData.key, currentValue)
                                        Accessible.name: row.label
                                    }
                                    // A scene's text, sent as it is typed, so none is left unsent when the panel moves
                                    // on to another wallpaper or screen. Text it cannot take stays in the field, unsent,
                                    // with why under it.
                                    TextField {
                                        id: textValue

                                        // Undefined, as the slider's, while a newly chosen page shows the last values.
                                        readonly property string held: row.modelData.type === "text" ? row.current ?? "" : ""
                                        readonly property string refusal: row.modelData.type === "text"
                                            ? row.modelData.textRefusal(text) : ""

                                        Layout.fillWidth: true
                                        Layout.preferredWidth: 150
                                        visible: row.modelData.type === "text"
                                        text: held
                                        Accessible.name: row.label
                                        onHeldChanged: text = held
                                        onTextEdited: {
                                            if (refusal === "")
                                                root.library.setPropertyValue(row.modelData.key, text);
                                        }

                                        // Reset puts back unsent text too, which `held` changing alone would not.
                                        Connections {
                                            target: root.library
                                            function onPropertyValuesReset() { textValue.text = textValue.held; }
                                        }
                                    }
                                    // A scene's picture or video: the name of the one chosen, a button to choose one, and one back to the
                                    // wallpaper's own.
                                    Label {
                                        id: pictureName

                                        Layout.fillWidth: true
                                        Layout.preferredWidth: 100
                                        visible: row.isPicture
                                        elide: Text.ElideMiddle
                                        font.pixelSize: Theme.smallSize
                                        color: row.picture === "" ? Theme.mutedText : Theme.text
                                        text: row.picture === "" ? qsTr("The wallpaper's own") : row.picture.slice(row.picture.lastIndexOf("/") + 1)
                                        ToolTip.visible: pathHover.hovered && row.picture !== ""
                                        ToolTip.text: row.picture

                                        HoverHandler {
                                            id: pathHover
                                        }
                                    }
                                    Button {
                                        id: chooseButton

                                        visible: row.isPicture
                                        enabled: !root.picturesUnknown
                                        text: qsTr("Choose…")
                                        Accessible.name: qsTr("Choose a picture or video for %1").arg(row.label)
                                        onClicked: root.choosePicture(row.modelData)
                                    }
                                    IconButton {
                                        id: ownPicture

                                        Layout.preferredWidth: 26
                                        Layout.preferredHeight: 30
                                        visible: row.picture !== ""
                                        glyph: "close"
                                        text: qsTr("Back to the wallpaper's own")
                                        Accessible.name: qsTr("Back to the wallpaper's own for %1").arg(row.label)
                                        onClicked: {
                                            // It goes with the picture, and would take the focus with it.
                                            chooseButton.forceActiveFocus(ownPicture.focusReason);
                                            root.forgetRefusal();
                                            root.library.setPropertyValue(row.modelData.key, "");
                                        }
                                    }
                                    SegmentedChoice {
                                        Layout.fillWidth: true
                                        visible: row.isChoice
                                        Accessible.name: row.label
                                        options: row.modelData.choices.map(speed => ({ value: speed, text: qsTr("%1×").arg(speed) }))
                                        current: row.isChoice ? Number(row.current) : NaN
                                        onChosen: speed => root.library.setPropertyValue(row.modelData.key, speed)
                                    }
                                    Switch {
                                        visible: row.modelData.type === "bool"
                                        checked: row.modelData.type === "bool" && (row.current === true) !== row.isMute
                                        Accessible.name: row.label
                                        onToggled: root.library.setPropertyValue(row.modelData.key, checked !== row.isMute)
                                    }
                                    // The swatch is the button.
                                    Button {
                                        id: swatch

                                        implicitWidth: 40
                                        implicitHeight: 22
                                        visible: row.modelData.type === "color"
                                        text: qsTr("Change…")
                                        Accessible.name: qsTr("Change %1").arg(row.label)
                                        onClicked: {
                                            colorPicker.key = row.modelData.key;
                                            colorPicker.show(swatch, Qt.color(row.current));
                                        }
                                        contentItem: Item {}
                                        background: Rectangle {
                                            radius: 3
                                            color: row.modelData.type === "color" ? row.current : "transparent"
                                            border.color: Theme.outline

                                            FocusRing {
                                                shown: swatch.visualFocus
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // What a change made here led to, in view however far the settings are scrolled.
        ColumnLayout {
            Layout.fillWidth: true
            Layout.leftMargin: root.margin
            Layout.rightMargin: root.margin
            Layout.bottomMargin: 16
            visible: root.chosen.usable && (root.applier.liveError !== "" || root.applier.failedNotice !== "")
            spacing: 0

            Note {
                failure: true
                text: root.applier.liveError
            }
            Note {
                failure: true
                text: root.applier.failedNotice
            }
        }
    }

    // One for every colour setting, so the colours used last are offered for each.
    ColorPicker {
        id: colorPicker

        property string key

        // The overlay's palette is the window's.
        palette.accent: root.palette.accent
        palette.highlight: root.palette.highlight
        onPicked: value => root.library.setPropertyValue(colorPicker.key, value)
    }
    // Its key would name a setting of the wallpaper chosen before.
    Connections {
        target: root.library
        function onSelectionChanged() {
            colorPicker.close();
            root.forgetRefusal();
        }
        function onPropertyValuesReset() { root.forgetRefusal(); }
    }

    // The desktop's own window for choosing a picture or video; where that fails, Qt's.
    FilePicker {
        id: picturePicker

        multiple: false
        onChosen: files => root.takePicture(files[0])
        onUnavailable: pictureDialog.open()
    }
    FileDialog {
        id: pictureDialog

        title: qsTr("Choose a picture or video")
        nameFilters: [qsTr("Pictures and videos (*.png *.jpg *.jpeg *.gif *.mp4 *.m4v *.webm)")]
        onAccepted: root.takePicture(pictureDialog.selectedFile)
    }
}
