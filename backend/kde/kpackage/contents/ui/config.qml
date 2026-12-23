// SPDX-License-Identifier: GPL-3.0-or-later

// The pane Plasma shows under Wallpaper settings for a WallpaperX screen. It deliberately
// offers no wallpaper controls: the daemon is the single source of truth and main.qml reads it,
// so a picker here would be a second writer with nothing arbitrating between them -- a screen
// could show one thing while Plasma believed another. What it does instead is say what the daemon
// has for this screen, and open the app on it.
import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.plasma.plasma5support as Plasma5Support
import org.kde.plasma.plasmoid

ColumnLayout {
    id: root

    // Plasma's settings dialog assigns this to align a pane's labels with its neighbours. It is
    // read by the dialog, not here, and every shipped wallpaper declares it.
    property var parentLayout

    // Set on the root as INITIAL PROPERTIES when the pane is created, so they must exist whether or
    // not they are read here: undeclared, System Settings logs "ColumnLayout does not
    // have a property called configDialog" and the pane never receives its configuration.
    property var configDialog
    property var wallpaperConfiguration

    // The QScreen chosen in System Settings, which writes it here each time the user picks another. Nothing else sets
    // it, and System Settings only where it is declared.
    property var screen

    // The desktop this dialog belongs to; null in any other. Typed var: the attached type does not list what is read of it.
    readonly property var desktop: root.Plasmoid
    // The wallpaper on it, whichever plugin draws it.
    readonly property Item desktopItem: root.desktop?.wallpaperGraphicsObject ?? null

    // System Settings with "Set for all screens" on, which it offers only with more than one.
    readonly property bool everyScreen: root.configDialog?.allScreens === true && (root.configDialog.screens?.length ?? 0) > 1

    // The screen this pane is for, by connector name; empty where that is not one screen, or cannot be known, as in the
    // lock screen's settings. Never this window's own screen: the dialog can be on another.
    readonly property string connector: root.everyScreen ? ""
        : root.screen ? root.screen.name
        : root.desktopItem ? root.desktopItem.Screen.name : ""

    // What the daemon answered about `connector`, or why nothing did: { problem } or { set, title, picture, pictureOf, failed }.
    // Null until then.
    property var answer: null

    // Clamped: these come from whatever holds the port.
    readonly property string title:
        root.answer?.set === true && typeof root.answer.title === "string" ? root.answer.title.substring(0, 256) : ""

    // The preview: bare pixels, in base64, given their header here and taken only at their exact length (kStillTextBytes in
    // daemon/wallpaper_label.h). So whatever holds the port names no file, no address and no size, and Plasma spends the
    // same on every picture.
    readonly property int stillWidth: 448
    readonly property int stillHeight: 252
    // Of a BMP file of that size, 24 bits a pixel.
    readonly property string stillHeader: "Qk02KwUAAAAAADYAAAAoAAAAwAEAAPwAAAABABgAAAAAAAArBQATCwAAEwsAAAAAAAAAAAAA"
    readonly property url previewSource: {
        const pixels = root.title !== "" ? root.answer.picture : "";
        return typeof pixels === "string" && pixels.length === root.stillWidth * root.stillHeight * 4
            ? "data:image/bmp;base64," + root.stillHeader + pixels : "";
    }

    // The line above the title, or all there is to say with no title; empty with nothing known to say.
    readonly property string screenSays: {
        if (root.connector !== "" && watch.status === Loader.Error)
            return qsTr("What this screen shows is not known: a part of WallpaperX could not be loaded.");
        if (root.answer === null)
            return "";
        if (root.answer.problem !== undefined)
            return root.answer.problem;
        if (root.title === "")
            return qsTr("No wallpaper is chosen for this screen yet.");
        // Of WallpaperX, not of the screen: neither dialog says for certain whether Plasma draws WallpaperX there yet.
        if (root.answer.failed === true)
            return qsTr("WallpaperX's wallpaper for this screen could not be drawn:");
        return qsTr("WallpaperX's wallpaper for this screen:");
    }

    // Typed var: its type is the renderer module's, which nothing can check here.
    readonly property var watchItem: watch.item
    // The read awaited, or null. One at a time for a screen: a change told of meanwhile is asked about once it ends.
    property var pending: null
    property bool askAgain: false
    // Since the last ask(): the times asked again, which the wait before the next grows with; the reads in a row without an
    // answer; and the answers whose preview could not be made.
    property int repeats: 0
    property int failedReads: 0
    property int failedPictures: 0

    readonly property string unreadable: qsTr("The WallpaperX service did not say what this screen shows.")

    // Asks because something may have changed the answer, so nothing before it counts any more.
    function ask() {
        retry.stop();
        root.repeats = 0;
        root.failedReads = 0;
        root.failedPictures = 0;
        root.read();
    }

    function read() {
        // Without the watch, nothing would say when the answer is out of date.
        if (root.connector === "" || root.watchItem === null)
            return;
        // The plugin Plasma has loaded may be from before an update.
        if (typeof root.watchItem.fetchLabel !== "function") {
            root.answer = { problem: qsTr("WallpaperX was updated. Log out and in again to see here what this screen shows.") };
            return;
        }
        if (root.pending !== null) {
            root.askAgain = true;
            return;
        }
        const request = root.watchItem.fetchLabel(root.connector);
        root.pending = request;
        request.finished.connect(function () {
            // About a screen no longer shown.
            if (root.pending !== request)
                return;
            root.pending = null;
            root.take(request.outcome, request.status, request.responseText);
            if (root.askAgain) {
                root.askAgain = false;
                root.ask();
            }
        });
    }

    function take(outcome: string, status: int, body: string) {
        if (outcome === "answered" && status < 500 && status !== 408 && status !== 429) {
            root.failedReads = 0;
            const answer = root.answerFrom(status, body);
            const noPicture = answer.set === true && answer.picture === null;
            // The one shown stays, if it is of the same preview.
            if (noPicture && typeof answer.pictureOf === "string" && root.answer?.pictureOf === answer.pictureOf)
                answer.picture = root.answer.picture;
            root.answer = answer;
            // Not without end: one that never works costs the service as much each time.
            if (noPicture && root.failedPictures < 3) {
                root.failedPictures += 1;
                root.askLater();
            }
            return;
        }
        // Its arrival is announced, so asking again before then would only poll a stopped service.
        if (root.watchItem.daemonAbsent()) {
            root.answer = { problem: qsTr("The WallpaperX service is not running, so what this screen shows is not known.") };
            return;
        }
        // It is there, so asked again; one read without an answer does not take away the one before, a second does.
        root.failedReads += 1;
        if (root.failedReads > 1 || root.answer === null || root.answer.problem !== undefined) {
            // The service's own word for busy.
            const busy = outcome === "answered" && status === 503;
            root.answer = { problem: busy ? qsTr("The WallpaperX service is busy. What this screen shows will be here soon.") : root.unreadable };
        }
        root.askLater();
    }

    // Less and less often.
    function askLater() {
        retry.interval = Math.min(2000 * Math.pow(2, root.repeats), 30000);
        root.repeats += 1;
        retry.start();
    }

    function answerFrom(status: int, body: string): var {
        // What a daemon from before this page says to an address it does not have.
        if (status === 404)
            return { problem: qsTr("The WallpaperX service that is running is an older one, and cannot say what this screen shows.") };
        let parsed = null;
        try {
            parsed = JSON.parse(body);
        } catch (error) {
            parsed = null;
        }
        if (status !== 200 || typeof parsed !== "object" || parsed === null || typeof parsed.set !== "boolean")
            return { problem: root.unreadable };
        return { set: parsed.set, title: parsed.title, picture: parsed.picture, pictureOf: parsed.picture_of, failed: parsed.failed };
    }

    onConnectorChanged: {
        // Another screen's.
        root.answer = null;
        root.pending?.cancel();
        root.pending = null;
        root.askAgain = false;
        root.ask();
    }

    Timer {
        id: retry

        onTriggered: root.read()
    }

    // Says when the answer may have changed, the daemon's coming and going included.
    Loader {
        id: watch

        source: "ConfigWatch.qml"
        onLoaded: root.ask()
    }

    Connections {
        target: watch.item
        ignoreUnknownSignals: true
        function onConfigChanged() {
            root.ask();
        }
    }

    // Set when a launch has been attempted and failed. A button that silently does nothing
    // leaves the user believing the app is not installed, which is the one thing the pane
    // exists to rule out.
    property string launchError: ""

    // How long a launch may take before it is called failed. kstart waits for the application's
    // window to appear, and on an id it cannot resolve it waits forever -- measured, not
    // assumed: `kstart --application` on an unknown entry was still running at 60 s. Unbounded,
    // the most likely failure of all (the app is not installed) would leave the button doing
    // nothing with no exit code ever arriving, which is the one outcome this pane exists to
    // prevent. Generous, because a cold start on a slow disk is not a failure.
    readonly property int launchTimeoutSeconds: 20

    // What a given exit code means, as a function rather than inline in the handler: the
    // handler can only be reached by running a real process, and this is the part worth
    // grading.
    function launchFailureMessage(code: int): string {
        if (code === 0) {
            return "";
        }
        // 127 is the shell's own "not found", and the command is the timeout/kstart pair, so
        // that code says the launcher is missing rather than the app.
        if (code === 127) {
            return qsTr("The desktop launcher (kstart) is missing, so the app could not be opened.");
        }
        // 124 is timeout(1) reporting it ended a command that had not finished -- here, kstart
        // still waiting for a window that never appeared.
        if (code === 124) {
            return qsTr("The WallpaperX app did not start. It may not be installed.");
        }
        return qsTr("The WallpaperX app could not be started.");
    }

    spacing: Kirigami.Units.largeSpacing

    // kstart, not the binary directly: run as a plain command the app becomes a child of
    // plasmashell, and Plasma restarts its shell routinely -- the app would go with it. kstart
    // launches the desktop entry into its own systemd scope, detached, with startup
    // notification. The runner is still used rather than an openUrlExternally because it
    // reports an exit code, which is the only reason this pane can say a launch failed.
    Plasma5Support.DataSource {
        id: launcher

        engine: "executable"
        connectedSources: []

        onNewData: function (source, data) {
            disconnectSource(source);
            root.launchError = root.launchFailureMessage(data["exit code"]);
        }

        // The id, without the .desktop suffix, is what kstart resolves through the desktop
        // environment's own lookup -- so this finds the app wherever it was installed rather
        // than assuming a prefix.
        readonly property string desktopId: "com.wallpaperx.app"

        function launch() {
            root.launchError = "";
            // Bounded by timeout(1): see launchTimeoutSeconds. Without it a kstart that never
            // returns leaves this source connected and the pane silent forever.
            // The screen goes in the environment (app/main.cpp): kstart cannot add to the desktop entry's command. A
            // shell reads this line, so only a name of these characters, as every connector's is, goes into it; for any
            // other the app opens on the screen it would.
            const screen = /^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$/.test(root.connector)
                ? " env WALLPAPERX_SCREEN=" + root.connector : "";
            connectSource("timeout " + root.launchTimeoutSeconds + screen
                          + " kstart --application " + launcher.desktopId);
        }
    }

    Kirigami.InlineMessage {
        Layout.fillWidth: true
        visible: root.launchError !== ""
        type: Kirigami.MessageType.Error
        // Plain, not the default: this carries a string composed around an exit code, and
        // nothing downstream should be free to render markup in a settings dialog.
        text: root.launchError
    }

    GridLayout {
        Layout.fillWidth: true
        Layout.margins: Kirigami.Units.largeSpacing
        columns: root.width < Kirigami.Units.gridUnit * 32 ? 1 : 2
        columnSpacing: Kirigami.Units.gridUnit
        rowSpacing: Kirigami.Units.largeSpacing

        ColumnLayout {
            objectName: "wallpaperxScreenShows"
            Layout.alignment: Qt.AlignTop
            Layout.minimumWidth: Kirigami.Units.gridUnit * 14
            Layout.maximumWidth: Kirigami.Units.gridUnit * 14
            visible: root.screenSays !== ""
            spacing: Kirigami.Units.smallSpacing

            // Taken away when there is none.
            Image {
                Layout.fillWidth: true
                Layout.preferredHeight: Math.round(width * root.stillHeight / root.stillWidth)
                Layout.bottomMargin: Kirigami.Units.smallSpacing
                visible: status === Image.Ready
                source: root.previewSource
                asynchronous: true
                cache: false
            }

            // Plain, not the default, here and below: a title is its author's text.
            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                text: root.screenSays
            }

            QQC2.Label {
                Layout.fillWidth: true
                visible: text !== ""
                wrapMode: Text.Wrap
                maximumLineCount: 3
                elide: Text.ElideRight
                font.bold: true
                textFormat: Text.PlainText
                text: root.title
            }
        }

        ColumnLayout {
            Layout.alignment: Qt.AlignTop
            Layout.fillWidth: true
            spacing: Kirigami.Units.largeSpacing

            // No color set: a fixed one is unreadable on some themes.
            Kirigami.Heading {
                // Named so a check can find it by identity rather than by position.
                objectName: "wallpaperxConfigHeading"
                Layout.fillWidth: true
                level: 3
                wrapMode: Text.Wrap
                text: root.connector !== "" ? qsTr("This screen's wallpaper is chosen in WallpaperX")
                                            : qsTr("Each screen's wallpaper is chosen in WallpaperX")
            }

            Kirigami.SelectableLabel {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: qsTr("Pick a wallpaper there and it appears here. Nothing is set in this dialog, so Plasma and "
                            + "WallpaperX never disagree about what a screen shows.")
            }

            // The only action, and it writes nothing: it opens the app that does the writing.
            QQC2.Button {
                Layout.alignment: Qt.AlignLeft
                icon.name: "preferences-desktop-wallpaper"
                text: root.connector !== "" ? qsTr("Open WallpaperX for this screen") : qsTr("Open WallpaperX")
                onClicked: launcher.launch()
            }
        }
    }

    Item { Layout.fillHeight: true }
}
