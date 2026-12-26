// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Effects
import QtQuick.Layouts
import QtQuick.Shapes
import WallpaperX
import WallpaperXStyle

// One window, with no frame of the system's: the screens over the library as one page, or the settings in their place,
// and beside them the panel: the wallpaper opened from the library, else what the chosen screen shows. All reach the
// window's top, with its own buttons in the corner over the panel or the settings. Bars across its bottom say what needs
// doing.
ApplicationWindow {
    id: window

    required property KScreenClient kscreen
    required property LibraryManager library
    required property LibraryShelf shelf
    required property Importer importer
    required property DaemonClient daemon
    required property ApplyController applier
    required property PlasmaUpdate plasmaUpdate
    // False where the desktop has no minimised state to put the window in.
    property bool canMinimise: true

    width: 1280
    height: 800
    // Any narrower and Import and Settings would lie behind the panel at its narrowest.
    minimumWidth: libraryView.leastWidth + panel.leastWidth
    // Any lower and the screens would leave no whole row of wallpapers in view.
    minimumHeight: Theme.leastStageHeight + libraryView.leastHeight
    visible: true
    flags: Qt.Window | Qt.FramelessWindowHint
    title: qsTr("WallpaperX")
    accent: chosenColor.color ?? Theme.unknownAccent
    // The panel's: the colour of the wallpaper it shows; with none, the window's.
    readonly property color panelAccent: panelColor.color ?? window.accent

    // Every screen's, as being set or else as the daemon has it.
    readonly property int shownFrameRate: window.applier.pendingFrameRate !== undefined ? window.applier.pendingFrameRate
                                                                                        : window.daemon.frameRate

    // What each screen shows, by connector: { listed, folder, title, preview }. `listed` is the library's wallpaper it
    // is, usable or not; undefined where the library has none, or is not read yet, and then the title is its file's
    // name. The folder is that wallpaper's while it can be set as it is shown; else empty.
    readonly property var shown: {
        // For wallpaperHolding, which says nothing when its answer changes.
        void window.library.wallpapers;
        const screens = {};
        const daemonShows = window.daemon.screenWallpapers;
        for (const connector in daemonShows) {
            const path = daemonShows[connector].path;
            const holding = window.library.wallpaperHolding(path);
            const listed = holding.filePath !== "" ? holding : undefined;
            const settable = listed?.usable && listed.type === daemonShows[connector].type && listed.assetPath === path;
            screens[connector] = {
                listed: listed,
                folder: settable ? listed.filePath : "",
                title: listed?.displayTitle ?? path.split("/").pop(),
                preview: listed?.previewSource ?? ""
            };
        }
        return screens;
    }
    // The names of the screens showing each library wallpaper, by its folder.
    readonly property var showingOn: {
        const on = {};
        for (const connector in window.shown) {
            const folder = window.shown[connector].folder;
            if (folder !== "")
                on[folder] = (on[folder] ?? []).concat([window.kscreen.screenNames[connector] ?? connector]);
        }
        return on;
    }

    // The wallpaper opened from the library, by folder, usable or not; empty while the panel shows what the chosen
    // screen has. Forgotten once the library no longer lists it.
    property string openedPath: ""
    readonly property var openedWallpaper: window.openedPath === ""
        ? undefined : window.library.wallpapers.find(wallpaper => wallpaper.filePath === window.openedPath)
    onOpenedWallpaperChanged: {
        if (window.openedPath !== "" && window.openedWallpaper === undefined)
            window.openedPath = "";
    }
    // The library's wallpaper the chosen screen shows, by folder, while it can be set as it is shown; else empty.
    readonly property string chosenFolder: window.shown[window.kscreen.selectedOutput]?.folder ?? ""

    // What the user clicks in the library. The one the chosen screen shows is not opened: it is the way back to that
    // screen. Asked of the library even where the selection stays as it was: what the user opens replaces an import still
    // waiting to be opened.
    function open(filePath: string) {
        window.openedPath = filePath === window.chosenFolder ? "" : filePath;
        if (!window.library.select(filePath))
            window.library.clearSelection();
    }

    // The screen chosen when Set was last pressed, for it alone or for every screen. Taken as the Set starts:
    // applyChanged comes during it too.
    property string setFor: ""
    readonly property bool setting: window.applier.applyState === ApplyController.Working
    onSettingChanged: {
        if (window.setting)
            window.setFor = window.kscreen.selectedOutput;
    }
    // That screen and the wallpaper, once the daemon has taken a Set of the opened one there; how Plasma answers is said in
    // the panel still. It is no longer opened once the daemon says the screen shows it, and not before, or the panel would
    // turn to what was there until then. Choosing another screen or opening another wallpaper ends the wait for that, for
    // good: what is open then is wanted elsewhere.
    property string justSet: ""
    Connections {
        target: window.applier
        function onWallpaperSet(filePath, connector) {
            if (filePath === window.openedPath && connector === window.setFor)
                window.justSet = connector + "\n" + filePath;
        }
    }
    function forgetSet() {
        window.setFor = "";
        window.justSet = "";
    }
    onOpenedPathChanged: window.forgetSet()
    // A property of its own: selectionChanged() also comes when the same screen is only renamed.
    readonly property string chosenScreen: window.kscreen.selectedOutput
    onChosenScreenChanged: window.forgetSet()
    readonly property bool setShown: window.openedPath !== "" && window.openedPath === window.chosenFolder
        && window.justSet === window.kscreen.selectedOutput + "\n" + window.openedPath
    onSetShownChanged: Qt.callLater(window.followSet)
    function followSet() {
        if (window.setShown)
            window.openedPath = "";
    }

    // What the library is to have selected, which the panel's controls edit and the applier sets: the opened
    // wallpaper, none for one that cannot be used; with nothing opened, the one the chosen screen shows, when the
    // library has it. The selection follows it, so the screen's own wallpaper is edited live there.
    readonly property string wantedSelection: window.openedPath === ""
        ? window.chosenFolder
        : window.openedWallpaper?.usable ? window.openedPath : ""
    // What the panel shows: the opened wallpaper, else the chosen screen's; blank for neither.
    readonly property wallpaper panelWallpaper: window.openedWallpaper !== undefined && !window.openedWallpaper.usable
        ? window.openedWallpaper : window.library.selectedWallpaper

    // An import still waiting to be opened stays wanted: only a click of the user's replaces it (open).
    function followWanted() {
        window.library.follow(window.wantedSelection);
    }
    onWantedSelectionChanged: window.followWanted()
    Component.onCompleted: window.followWanted()

    Connections {
        target: window.library
        function onSelectionChanged() {
            const path = window.library.selectedPath;
            if (path === window.wantedSelection)
                return;
            // Selected from elsewhere, as an imported wallpaper is: opened, as in open().
            if (path !== "")
                window.openedPath = path === window.chosenFolder ? "" : path;
            // Dropped by a scan: what is wanted once the new list is read, if it is still there.
            else
                Qt.callLater(window.followWanted);
        }
    }

    // The settings of every screen, in place of the screens and the library. The panel keeps its place beside the
    // library, hidden while they show.
    property bool settingsOpen: false
    readonly property bool panelShown: !window.settingsOpen

    function toggleSettings() {
        if (!window.settingsOpen) {
            window.settingsOpen = true;
            return;
        }
        window.settingsOpen = false;
        // Read while they were open; one that comes later is the bar's to show.
        window.applier.forgetEveryScreenFailures();
    }

    // Another program asked for a screen: what it has is to be seen, as after a click on the chosen screen.
    Connections {
        target: window.kscreen
        function onAskedFor() {
            if (window.settingsOpen)
                window.toggleSettings();
            window.open(window.chosenFolder);
        }
    }

    // What the chosen screen shows: its colour is the window's accent, and the window's tint is made from it. Never the
    // wallpaper open beside the library, whose colour is only the panel's.
    readonly property url chosenPicture: window.shown[window.kscreen.selectedOutput]?.preview ?? ""

    readonly property real stageHeight: Math.max(Theme.leastStageHeight,
                                                 Theme.logoRowHeight + Math.round(window.height * Theme.stageShare))
    readonly property bool windowed: window.visibility === Window.Windowed
    // Whether WallpaperX is the program in use, any window of it. A window for choosing files counts as its own, though
    // another program draws it.
    readonly property bool inUse: Application.state === Qt.ApplicationActive || filePicker.isOpen || importDialog.visible || panel.choosing

    // Asks for files to import in the desktop's own window; where that fails, in Qt's.
    function chooseImports() {
        if (!importDialog.visible)
            filePicker.open(window, importDialog.title, importDialog.nameFilters);
    }
    function importAll(files) {
        for (const file of files)
            window.importer.importFile(file);
    }

    // How wide the user wants the panel, whether or not it can be: as being dragged, else as kept, else the usual.
    readonly property real wantedPanel: panelEdge.dragged
        ?? (windowSettings.panelWidth > 0 ? windowSettings.panelWidth : Theme.panelWidth)

    WindowSettings {
        id: windowSettings
    }

    PreviewColor {
        id: chosenColor

        source: window.shown[window.kscreen.selectedOutput]?.listed?.previewSource
        plain: Theme.logoRed
    }
    PreviewColor {
        id: panelColor

        source: window.panelWallpaper.filePath !== "" ? window.panelWallpaper.previewSource : undefined
        plain: Theme.logoRed
    }

    WindowButtons {
        anchors.top: parent.top
        anchors.right: parent.right
        z: 1
        canMinimise: window.canMinimise
    }
    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Placed by hand: a layout would give the library the hidden panel's room.
        Item {
            id: body

            Layout.fillWidth: true
            Layout.fillHeight: true

            // Behind the screens and the logo, on the part of the page they still take: gone once they have scrolled
            // away.
            Item {
                id: tint

                width: parent.width
                height: window.stageHeight - libraryView.stageScrolled
                clip: true
                visible: !window.settingsOpen && tintPicture.status === Image.Ready

                // Under the panel too, and blurred from a small still: the blur runs again only when the picture or the
                // window's size changes, never as the page scrolls or the panel's edge is dragged.
                Item {
                    id: glow

                    y: -libraryView.stageScrolled
                    width: tint.width
                    height: window.stageHeight

                    Item {
                        x: -140
                        y: -140
                        width: glow.width + 280
                        height: glow.height + 280

                        Image {
                            id: tintPicture

                            anchors.fill: parent
                            visible: false
                            asynchronous: true
                            fillMode: Image.PreserveAspectCrop
                            sourceSize: Qt.size(96, 54)
                            source: window.chosenPicture
                        }
                        MultiEffect {
                            anchors.fill: parent
                            source: tintPicture
                            autoPaddingEnabled: false
                            blurEnabled: true
                            blur: 1
                            blurMax: 64
                            blurMultiplier: 0.5
                            saturation: 0.1
                        }
                    }
                    // Darker towards the edges: a circle's gradient on a square, stretched over the glow, is an ellipse's.
                    Shape {
                        width: 100
                        height: 100
                        transform: Scale {
                            xScale: glow.width / 100
                            yScale: glow.height / 100
                        }

                        ShapePath {
                            strokeWidth: -1
                            fillGradient: RadialGradient {
                                centerX: 50
                                centerY: 45
                                centerRadius: 85
                                focalX: 50
                                focalY: 45

                                GradientStop {
                                    position: 0
                                    color: Theme.stageShadeMiddle
                                }
                                GradientStop {
                                    position: 1
                                    color: Theme.stageShadeEdge
                                }
                            }

                            PathRectangle {
                                width: 100
                                height: 100
                            }
                        }
                    }
                }
            }
            LibraryView {
                id: libraryView

                width: panel.x
                height: parent.height
                visible: !window.settingsOpen
                library: window.library
                shelf: window.shelf
                importer: window.importer
                showingOn: window.showingOn
                openPath: window.panelWallpaper.filePath
                stageHeight: window.stageHeight
                windowEdge: window.windowed ? 2 * windowEdges.reach : 0
                rightEdge: panelEdge.intoLibrary
                edgeHeld: windowEdges.held
                stage: ScreenStage {
                    kscreen: window.kscreen
                    shown: window.shown
                    shownKnown: window.daemon.state === DaemonClient.Ready
                    // Back to what it shows, also where the library has not that.
                    onSelectedAgain: window.open(window.chosenFolder)
                }
                onImportRequested: window.chooseImports()
                onSettingsRequested: window.toggleSettings()
                onOpened: filePath => window.open(filePath)
                // Nothing to set where the screen shows it already; the panel's "Set on ... again" is for that.
                onSetRequested: {
                    if (window.applier.liveOutput === "")
                        window.applier.apply();
                }
            }
            SettingsView {
                anchors.fill: parent
                visible: window.settingsOpen
                library: window.library
                importer: window.importer
                daemon: window.daemon
                applier: window.applier
                everyScreenFrameRate: window.shownFrameRate
                serviceSaid: serviceBar.lasted
                windowEdgeRight: window.windowed ? windowEdges.reach : 0
                edgeHeld: windowEdges.held
                onCloseRequested: window.toggleSettings()
            }
            WallpaperPanel {
                id: panel

                x: parent.width - width
                // In a window too narrow for that beside the library at its least, it gives way, down to its own least.
                width: Math.max(leastWidth, Math.min(window.wantedPanel, Theme.widestPanel, body.width - libraryView.leastWidth))
                height: parent.height
                palette.accent: window.panelAccent
                palette.highlight: window.panelAccent
                // Always beside the library, so the library never changes width under the pointer.
                visible: window.panelShown
                library: window.library
                shelf: window.shelf
                applier: window.applier
                kscreen: window.kscreen
                daemon: window.daemon
                everyScreenFrameRate: window.shownFrameRate
                serviceSaid: serviceBar.lasted
                inUse: window.inUse
                windowEdgeRight: window.windowed ? windowEdges.reach : 0
                edgeHeld: windowEdges.held
                shown: window.shown
                shownKnown: window.daemon.state === DaemonClient.Ready
                chosen: window.panelWallpaper
                opened: window.openedPath !== "" && window.openedPath !== window.chosenFolder
            }
            // The line between the library and the panel: dragged, it makes the panel wider or narrower, and a double click
            // brings back its usual width. It lies on both sides of the line, clear of the library's scroll bar and within
            // the panel's margin.
            MouseArea {
                id: panelEdge

                readonly property int intoLibrary: 4
                // The width asked of the panel while it is dragged; what it came to is kept when the drag ends.
                property var dragged
                // How far right of the line it is held.
                property real held

                x: panel.x - intoLibrary
                width: 12
                height: parent.height
                visible: window.panelShown
                cursorShape: Qt.SplitHCursor
                onPressed: mouse => panelEdge.held = panelEdge.x + mouse.x - panel.x
                onPositionChanged: mouse => panelEdge.dragged = Math.round(body.width - (panelEdge.x + mouse.x - panelEdge.held))
                onReleased: {
                    if (panelEdge.dragged === undefined)
                        return;
                    windowSettings.panelWidth = panel.width;
                    panelEdge.dragged = undefined;
                }
                // Taken over by the window's own edge at its top or bottom, or gone: no drag of the panel.
                onCanceled: panelEdge.dragged = undefined

                // As WindowHandle's: both clicks on it, and the button let go. onReleased, which may come after, then has
                // nothing to keep.
                TapHandler {
                    onDoubleTapped: {
                        panelEdge.dragged = undefined;
                        windowSettings.panelWidth = 0;
                    }
                }

                // The pointer's shape all through a drag, which the line follows a little behind.
                MouseArea {
                    parent: body
                    anchors.fill: parent
                    visible: panelEdge.dragged !== undefined
                    acceptedButtons: Qt.NoButton
                    cursorShape: panelEdge.cursorShape
                }
            }
        }

        // Says what is wrong with the service once its status has not been read for a while, so its restarts do not flash the
        // bar; until then the panel or the settings do. One that is not running is noticed as it comes back, so there is only
        // something to press where it runs and could not be read.
        MessageBar {
            id: serviceBar

            readonly property bool asking: window.daemon.state === DaemonClient.Loading
            // Not read for that long, whether it was away, did not answer or is being waited for. Only its status, read,
            // ends it.
            property bool lasted: false

            function follow() {
                if (window.daemon.state === DaemonClient.Ready) {
                    patience.stop();
                    serviceBar.lasted = false;
                } else if (!serviceBar.lasted) {
                    // Nothing to one already running.
                    patience.start();
                }
            }

            Component.onCompleted: serviceBar.follow()
            // The button's height, and MessageBar's margins, also without it, so the page stays still while the service
            // comes and goes.
            Layout.minimumHeight: askAgain.implicitHeight + 20
            failure: true
            text: !serviceBar.lasted ? ""
                : serviceBar.asking ? qsTr("Waiting for the WallpaperX service to answer…")
                : window.daemon.away ? qsTr("%1 You can look around, but nothing can be set until it is back.").arg(window.daemon.unavailableReason)
                : window.daemon.unavailableReason

            Connections {
                target: window.daemon
                function onStatusChanged() { serviceBar.follow(); }
            }
            Timer {
                id: patience

                interval: 5000
                onTriggered: serviceBar.lasted = true
            }
            BusyIndicator {
                Layout.preferredHeight: 26
                Layout.preferredWidth: 26
                visible: serviceBar.asking
                running: visible
            }
            Button {
                id: askAgain

                visible: !window.daemon.away
                enabled: !serviceBar.asking
                text: qsTr("Try again")
                onClicked: window.daemon.refresh()
            }
        }
        MessageBar {
            visible: window.plasmaUpdate.state !== PlasmaUpdate.UpToDate
            failure: window.plasmaUpdate.state === PlasmaUpdate.Failed
            text: window.plasmaUpdate.state === PlasmaUpdate.Restarting ? qsTr("Restarting Plasma...")
                : window.plasmaUpdate.state === PlasmaUpdate.Failed ? window.plasmaUpdate.message
                : qsTr("Restart Plasma to finish the update. The panels and the desktop disappear for a few seconds, then come back.")

            BusyIndicator {
                Layout.preferredHeight: 26
                Layout.preferredWidth: 26
                visible: window.plasmaUpdate.state === PlasmaUpdate.Restarting
                running: visible
            }
            Button {
                highlighted: true
                text: window.plasmaUpdate.state === PlasmaUpdate.Failed ? qsTr("Try again") : qsTr("Restart Plasma")
                enabled: window.plasmaUpdate.state !== PlasmaUpdate.Restarting
                onClicked: window.plasmaUpdate.restart()
            }
        }
        MessageBar {
            visible: window.plasmaUpdate.state === PlasmaUpdate.Failed
            text: qsTr("To restart it by hand, run this in a terminal:")

            TextField {
                Layout.preferredWidth: 380
                readOnly: true
                selectByMouse: true
                text: window.plasmaUpdate.command
            }
        }
        MessageBar {
            failure: true
            dismissible: true
            text: window.importer.problems.join("\n")
            onDismissed: window.importer.dismissProblems()
        }
        MessageBar {
            dismissible: true
            text: window.importer.notices.join("\n")
            onDismissed: window.importer.dismissNotices()
        }
        // When Unavailable the library says the same. Lasts until the sources read again.
        MessageBar {
            text: window.library.state === LibraryManager.Ready && window.library.problems.length > 0
                  ? qsTr("Some wallpapers could not be listed.") + "\n" + window.library.problems.join("\n")
                  : ""
        }
        // Why a change made in the settings for every screen failed, where they were closed before the daemon answered.
        MessageBar {
            failure: true
            dismissible: true
            text: window.settingsOpen ? ""
                : [window.applier.soundMessage, window.applier.frameRateMessage, window.applier.otherAppFullscreenMessage,
                   window.applier.otherAppAudioMessage, window.applier.displayAsleepMessage, window.applier.onBatteryMessage,
                   window.applier.presetMessage, window.applier.postProcessingMessage, window.applier.textureResolutionMessage,
                   window.applier.pictureCompressionMessage, window.applier.mediaIntegrationMessage]
                  .filter(message => message !== "").join("\n")
            onDismissed: window.applier.forgetEveryScreenFailures()
        }
        // Why a change of the chosen screen's own settings failed, while the panel, which says so, is hidden behind the
        // settings; those say what is wrong with the daemon's settings as a whole themselves.
        MessageBar {
            failure: true
            text: window.panelShown ? "" : panel.screenFailures.join("\n")
        }
    }

    // Not while maximised or full screen, with nothing to drag or to set apart.
    WindowEdges {
        id: windowEdges

        anchors.fill: parent
        z: 3
        visible: window.windowed
        divider: panelEdge
    }

    // Not StandardKey.Quit, which has no keys under a platform theme with Windows' key scheme, the default where none
    // is set.
    Shortcut {
        sequence: "Ctrl+Q"
        context: Qt.ApplicationShortcut
        onActivated: Qt.quit()
    }

    FileDialog {
        id: importDialog

        title: qsTr("Import wallpapers")
        fileMode: FileDialog.OpenFiles
        nameFilters: window.importer.nameFilters
        onAccepted: window.importAll(importDialog.selectedFiles)
    }
    FilePicker {
        id: filePicker

        onChosen: files => window.importAll(files)
        onUnavailable: importDialog.open()
    }

    // Files and folders let go anywhere on the window.
    DropArea {
        id: dropArea

        anchors.fill: parent
        z: 4
        onEntered: drag => {
            // Only ever a copy, so where it came from keeps it.
            if (drag.hasUrls && (drag.supportedActions & Qt.CopyAction))
                drag.accept(Qt.CopyAction);
            else
                drag.accepted = false;
        }
        onPositionChanged: drag => drag.accept(Qt.CopyAction)
        onDropped: drop => {
            drop.accept(Qt.CopyAction);
            window.importAll(drop.urls);
        }

        Rectangle {
            anchors.fill: parent
            visible: dropArea.containsDrag
            color: Theme.stageShadeEdge
            border.color: Theme.logoRed
            border.width: 2

            Label {
                anchors.centerIn: parent
                width: Math.min(implicitWidth, parent.width - 48)
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                font.family: Theme.headingFamily
                font.weight: Font.DemiBold
                font.pixelSize: Theme.headingSize
                text: qsTr("Drop to import")
            }
        }
    }
}
