// SPDX-License-Identifier: GPL-3.0-or-later

// The pane Plasma shows under Wallpaper settings for a WallpaperX screen. It deliberately
// offers no wallpaper controls: the daemon is the single source of truth and main.qml reads it,
// so a picker here would be a second writer with nothing arbitrating between them -- a screen
// could show one thing while Plasma believed another. What it does instead is say what the daemon
// has for this screen, with its picture, and open the app on it.
import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.plasma.plasma5support as Plasma5Support
import org.kde.plasma.plasmoid

ColumnLayout {
    id: root

    // Declared as every wallpaper Plasma ships does; not read here.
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

    // What the daemon answered about `connector`, or why nothing did: { problem: { text, type } } or
    // what answerFrom() makes of the answer. Null until then, and only then.
    property var answer: null

    // Clamped: these come from whatever holds the port.
    readonly property string title:
        root.answer?.set === true && typeof root.answer.title === "string" ? root.answer.title.substring(0, 256) : ""

    // The service's preview, for where the desktop's own picture cannot be had: two squares of bare pixels, in base64, given
    // their header here and taken only at their exact length (squareTextBytes() in daemon/wallpaper_label.h). So whatever
    // holds the port names no file, no address and no size, and Plasma spends the same on every picture. The preview is in
    // the top left corner of the first, `previewSize` of it; the second is a blur of it, to spread behind.
    readonly property int stillSide: 512
    readonly property int backdropSide: 48
    // Each of a BMP file of that size, 24 bits a pixel.
    readonly property string stillHeader: "Qk02AAwAAAAAADYAAAAoAAAAAAIAAAACAAABABgAAAAAAAAADAATCwAAEwsAAAAAAAAAAAAA"
    readonly property string backdropHeader: "Qk02GwAAAAAAADYAAAAoAAAAMAAAADAAAAABABgAAAAAAAAbAAATCwAAEwsAAAAAAAAAAAAA"
    // The last preview sent, as stillFrom() takes it, or null. The service leaves its pixels out of a later answer about the
    // same one, so it is shown only while the answer is of that very preview.
    property var still: null
    readonly property bool previewShown: root.title !== "" && root.still !== null && root.still.of === root.answer.pictureOf
    readonly property size previewSize: root.previewShown ? Qt.size(root.still.width, root.still.height) : Qt.size(0, 0)
    readonly property url previewSource: root.previewShown ? root.pixels(root.still.picture, root.stillSide, root.stillHeader) : ""
    readonly property url backdropSource: root.previewShown ? root.pixels(root.still.backdrop, root.backdropSide, root.backdropHeader) : ""

    function pixels(text: var, side: int, header: string): string {
        return typeof text === "string" && text.length === side * side * 4 ? "data:image/bmp;base64," + header + text : "";
    }

    // The preview in an answer; null where it holds none that can be shown.
    function stillFrom(parsed: var): var {
        const within = length => Number.isInteger(length) && length >= 1 && length <= root.stillSide;
        return typeof parsed.picture_of === "string" && within(parsed.picture_width) && within(parsed.picture_height)
            && typeof parsed.picture === "string" && parsed.picture.length === root.stillSide * root.stillSide * 4
            ? { of: parsed.picture_of, width: parsed.picture_width, height: parsed.picture_height,
                picture: parsed.picture, backdrop: parsed.backdrop }
            : null;
    }

    // The wallpaper as it is on the desktop: a picture taken of the desktop's own item. One is due whenever the page holds none
    // of this wallpaper, holds one too small for the size it has now, or the user is back from another window, where the
    // wallpaper's look may have been changed. It is taken after a wait, except as the page opens, and the one held stays
    // until the new one is there, or the service answers with anything but its wallpaper. One grab at a time, and only the
    // latest one's picture is used.

    // Which wallpaper `answer` is about; empty without one.
    readonly property string wallpaperKey: root.title === "" || root.answer.failed === true ? ""
        : [root.connector, root.answer.wallpaper, root.answer.pictureOf, root.title].join("\n")
    // The desktop shows a picture of that very one, in a window that can be drawn from: not its message, another plugin's
    // wallpaper, or still the one before. Never so with a plugin or a service from before this page.
    readonly property bool desktopShowsIt: {
        const item = root.desktop?.wallpaperGraphicsObject;
        return root.wallpaperKey !== "" && item?.pluginName === "com.wallpaperx.wallpaper" && item.wallpaperShown === true
            && item.shownBy?.shownGeneration >= root.answer.drawnFrom
            && root.desktopItem.Window.window !== null && root.desktopItem.Window.visibility !== Window.Hidden;
    }
    // How large to take it, of the desktop's own size: with as many pixels as the page shows it with, never more than the
    // desktop has. By the windows' own ratios: grabToImage() multiplies by the desktop's, and a screen's is a whole number on
    // Wayland. 0 where it is not known.
    readonly property real scaleShown: {
        const item = root.desktopItem;
        const ratio = hero.Window.window?.devicePixelRatio / item?.Window.window?.devicePixelRatio;
        if (!(ratio > 0 && item.width > 0 && item.height > 0))
            return 0;
        return Math.min(Math.max(hero.width / item.width, hero.height / item.height) * ratio, 1);
    }
    // What takes them, each an object of this page, which alone owns its picture: it goes when the page does, also half taken.
    // The desktop may be in another QML engine, where none of this page's functions can be called.
    readonly property Component camera: Qt.createComponent("DesktopPicture.qml")
    // The last picture taken: { key, picture, scale }, `key` the wallpaper it is of. Null without one.
    property var taken: null
    // It, while the answer is about that wallpaper: a service that does not answer for a moment does not cost the picture.
    readonly property var held: root.taken !== null && root.taken.key === root.wallpaperKey ? root.taken : null
    readonly property url takenSource: root.held?.picture.url ?? ""
    // The grab awaited: { window, picture }, or null. The desktop's window answers it with the next frame it draws, however late.
    property var grab: null
    // In a row without a picture, of this wallpaper.
    property int failedTakes: 0
    // The user has been in another window since the one held was begun.
    property bool leftSince: false
    readonly property bool due: root.camera.status === Component.Ready && root.desktopShowsIt && root.scaleShown > 0 && root.failedTakes < 3
        // A window that is no longer the desktop's may never answer.
        && (root.grab === null || root.grab.window !== root.desktopItem.Window.window)
        && (root.held === null || root.scaleShown > root.held.scale * 1.2 || (root.leftSince && root.Window.active))
    // The page's first picture is on its way, so the preview is not shown for that moment.
    property bool opening: false

    onDueChanged: {
        if (root.due)
            settle.restart();
        else
            settle.stop();
    }
    onScaleShownChanged: {
        if (root.due)
            settle.restart();
    }
    onWallpaperKeyChanged: {
        root.failedTakes = 0;
        // Due for the one before, it may be so for this one without a change.
        if (root.due)
            settle.restart();
    }
    Window.onActiveChanged: {
        // One more try for coming back.
        if (root.Window.active)
            root.failedTakes = Math.min(root.failedTakes, 2);
        else
            root.leftSince = true;
    }

    // Until the page has its size; and a wallpaper that has just come may still be fading in from black.
    Timer {
        id: settle

        interval: root.held !== null ? 400 : 2000
        onTriggered: root.takePicture()
    }

    // The desktop may be drawing nothing just now.
    Timer {
        interval: 400
        running: root.opening
        onTriggered: root.opening = false
    }

    function takePicture() {
        const item = root.desktopItem;
        const key = root.wallpaperKey;
        const scale = root.scaleShown;
        const picture = root.camera.createObject(root);
        const ended = function () {
            // Another was begun after it.
            if (root.grab?.picture !== picture)
                return;
            root.opening = false;
            // Whether it is of that wallpaper is only certain while that is still what is there.
            const certain = root.wallpaperKey === key && root.desktopShowsIt;
            if (certain && picture.url.toString() !== "") {
                root.hold({ key: key, picture: picture, scale: scale });
                root.failedTakes = 0;
            } else {
                picture.destroy();
                root.leftSince = true;
                // Called off by the desktop's move to another window, it says nothing against the next.
                if (certain && root.grab.window === root.desktopItem.Window.window)
                    root.failedTakes += 1;
            }
            root.grab = null;
        };
        root.grab?.picture.destroy();
        root.grab = { window: item.Window.window, picture: picture };
        root.leftSince = !root.Window.active;
        picture.ended.connect(ended);
        if (!picture.take(item, Qt.size(Math.ceil(item.width * scale), Math.ceil(item.height * scale))))
            ended();
    }

    function hold(picture: var) {
        const before = root.taken;
        root.taken = picture;
        before?.picture.destroy();
    }

    // Why the wallpaper cannot be shown, as { text, type } of the message that says it; null with nothing wrong.
    readonly property var problem: {
        if (root.connector !== "" && watch.status === Loader.Error)
            return { text: qsTr("What this screen shows is not known: a part of WallpaperX could not be loaded."),
                     type: Kirigami.MessageType.Error };
        if (root.answer?.problem !== undefined)
            return root.answer.problem;
        // Of WallpaperX, not of the screen: neither dialog says for certain whether Plasma draws WallpaperX there yet.
        if (root.title !== "" && root.answer.failed === true)
            return { text: qsTr("WallpaperX's wallpaper for this screen could not be drawn."), type: Kirigami.MessageType.Error };
        return null;
    }

    readonly property bool noneChosen: root.problem === null && root.answer !== null && root.title === ""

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

    readonly property var unreadable: ({ text: qsTr("The WallpaperX service did not say what this screen shows."),
                                         type: Kirigami.MessageType.Warning })

    readonly property var updated: ({ text: qsTr("WallpaperX was updated. Log out and in again to see here what this screen shows."),
                                      type: Kirigami.MessageType.Warning })

    readonly property var olderService: ({ text: qsTr("The WallpaperX service that is running is an older one, and cannot say what this screen shows."),
                                            type: Kirigami.MessageType.Warning })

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
        if (typeof root.watchItem.fetchPicture !== "function") {
            root.answer = { problem: root.updated };
            return;
        }
        if (root.pending !== null) {
            root.askAgain = true;
            return;
        }
        const request = root.watchItem.fetchPicture(root.connector, root.still?.of ?? "");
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
            const opened = root.answer === null;
            const parsed = root.parsedFrom(body);
            const answer = root.answerFrom(status, parsed);
            if (answer.set === true)
                root.still = root.stillFrom(parsed) ?? root.still;
            root.answer = answer;
            // Another wallpaper, none, or one that failed. A problem says nothing about the wallpaper, so it keeps the picture.
            if (answer.problem === undefined && root.held === null)
                root.hold(null);
            // The desktop has had this wallpaper since before the page.
            if (opened && root.due) {
                root.takePicture();
                root.opening = root.grab !== null;
            }
            const noPicture = answer.set === true && parsed.picture === null && !root.previewShown;
            // Not without end: one that never works costs the service as much each time.
            if (noPicture && root.failedPictures < 3) {
                root.failedPictures += 1;
                root.askLater();
            }
            return;
        }
        // Its arrival is announced, so asking again before then would only poll a stopped service.
        if (root.watchItem.daemonAbsent()) {
            root.answer = { problem: { text: qsTr("The WallpaperX service is not running, so what this screen shows is not known."),
                                       type: Kirigami.MessageType.Error } };
            return;
        }
        // It is there, so asked again; one read without an answer does not take away the one before, a second does.
        root.failedReads += 1;
        if (root.failedReads > 1 || root.answer === null || root.answer.problem !== undefined) {
            // The service's own word for busy.
            const busy = outcome === "answered" && status === 503;
            root.answer = { problem: !busy ? root.unreadable
                : { text: qsTr("The WallpaperX service is busy. What this screen shows will be here soon."),
                    type: Kirigami.MessageType.Information } };
        }
        root.askLater();
    }

    // Less and less often.
    function askLater() {
        retry.interval = Math.min(2000 * Math.pow(2, root.repeats), 30000);
        root.repeats += 1;
        retry.start();
    }

    function parsedFrom(body: string): var {
        try {
            return JSON.parse(body);
        } catch (error) {
            return null;
        }
    }

    function answerFrom(status: int, parsed: var): var {
        // What a daemon from before this page says to an address it does not have.
        if (status === 404)
            return { problem: root.olderService };
        if (status !== 200 || typeof parsed !== "object" || parsed === null || typeof parsed.set !== "boolean")
            return { problem: root.unreadable };
        // Every one since says how large its picture is, also of none.
        if (parsed.set && typeof parsed.picture_width !== "number")
            return { problem: root.olderService };
        return { set: parsed.set, title: parsed.title, pictureOf: parsed.picture_of, wallpaper: parsed.wallpaper,
                 drawnFrom: parsed.drawn_from, failed: parsed.failed };
    }

    onConnectorChanged: {
        // Another screen's. A problem is the service's, and stays until the next answer, so its message does not blink.
        if (root.connector === "" || root.answer?.problem === undefined)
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

    spacing: 0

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
        objectName: "wallpaperxProblem"
        Layout.fillWidth: true
        Layout.margins: Kirigami.Units.smallSpacing
        Layout.bottomMargin: Kirigami.Units.smallSpacing * 2
        visible: root.problem !== null
        type: root.problem?.type ?? Kirigami.MessageType.Information
        text: root.problem?.text ?? ""
    }

    Kirigami.InlineMessage {
        Layout.fillWidth: true
        Layout.margins: Kirigami.Units.smallSpacing
        Layout.bottomMargin: Kirigami.Units.smallSpacing * 2
        visible: root.launchError !== ""
        type: Kirigami.MessageType.Error
        text: root.launchError
    }

    // As the app names screens (KScreenClient::screenNames() in app/kde/kscreen_client.cpp, a rule to be kept the same in both):
    // by model, those of one model numbered as they stand; the connector where the model is not known.
    readonly property string screenName: {
        const place = screen => [screen.virtualX, screen.virtualY, screen.name];
        const before = (a, b) => {
            const differs = place(a).findIndex((part, i) => part !== place(b)[i]);
            return differs === -1 ? 0 : place(a)[differs] < place(b)[differs] ? -1 : 1;
        };
        const screens = Array.from(Application.screens);
        const model = screens.find(screen => screen.name === root.connector)?.model ?? "";
        if (model === "")
            return root.connector;
        const twins = screens.filter(screen => screen.model === model).sort(before);
        return twins.length < 2 ? model : model + " (" + (twins.findIndex(screen => screen.name === root.connector) + 1) + ")";
    }

    Item {
        id: hero

        objectName: "wallpaperxScreenShows"
        Layout.fillWidth: true
        Layout.fillHeight: true
        // What the page asks for; it is given all there is.
        Layout.preferredHeight: Kirigami.Units.gridUnit * 14
        clip: true

        readonly property bool showsTaken: desktopPicture.status === Image.Ready
        readonly property bool showsPreview: !hero.showsTaken && !root.opening && preview.status === Image.Ready
        readonly property bool pictured: hero.showsTaken || hero.showsPreview
        // There is none to come, so the words go to the middle.
        readonly property bool plain: root.takenSource.toString() === "" && root.previewSource.toString() === "" && !root.opening
            && (root.answer !== null || root.problem !== null || root.connector === "")
        readonly property bool wide: hero.width > Kirigami.Units.gridUnit * 30

        Rectangle {
            anchors.fill: parent
            Kirigami.Theme.colorSet: Kirigami.Theme.View
            Kirigami.Theme.inherit: false
            color: Kirigami.Theme.backgroundColor
        }

        Item {
            anchors.fill: parent
            visible: hero.showsPreview || desktopPicture.opacity < 1 && preview.status === Image.Ready && !root.opening

            Image {
                objectName: "wallpaperxBackdrop"
                anchors.fill: parent
                source: root.backdropSource
                asynchronous: true
                cache: false
            }

            Rectangle {
                anchors.fill: parent
                color: "black"
                opacity: 0.45
            }

            // Whole, sharp, and clear of the words below it.
            Image {
                id: preview

                objectName: "wallpaperxPreview"

                readonly property real margin: Kirigami.Units.gridUnit
                readonly property real enlarged: Math.max(0, Math.min(1.5,
                    (parent.width - 2 * margin) / Math.max(1, root.previewSize.width),
                    (words.y - 2 * margin) / Math.max(1, root.previewSize.height)))

                width: Math.round(root.previewSize.width * enlarged)
                height: Math.round(root.previewSize.height * enlarged)
                x: Math.round((parent.width - width) / 2)
                y: Math.round((words.y - height) / 2)
                source: root.previewSource
                sourceClipRect: Qt.rect(0, 0, root.previewSize.width, root.previewSize.height)
                asynchronous: true
                cache: false
            }
        }

        // Cropped only by what the page's shape leaves out.
        Image {
            id: desktopPicture

            objectName: "wallpaperxDesktopPicture"
            anchors.fill: parent
            source: root.takenSource
            fillMode: Image.PreserveAspectCrop
            opacity: status === Image.Ready ? 1 : 0

            Behavior on opacity {
                NumberAnimation {
                    duration: Kirigami.Units.longDuration
                }
            }
        }

        // Dark enough behind the words for white on any picture.
        Rectangle {
            anchors {
                left: parent.left
                right: parent.right
                bottom: parent.bottom
            }
            height: Math.min(parent.height, (parent.height - words.y) * 1.8)
            visible: hero.pictured
            gradient: Gradient {
                GradientStop { position: 0; color: "#00000000" }
                GradientStop { position: 0.45; color: "#99000000" }
                GradientStop { position: 1; color: "#d9000000" }
            }
        }

        GridLayout {
            id: words

            readonly property real margin: Kirigami.Units.gridUnit * (hero.wide ? 1.5 : 1)

            // The button's colours, for a dark background over a picture.
            Kirigami.Theme.colorSet: hero.pictured ? Kirigami.Theme.Complementary : Kirigami.Theme.View
            Kirigami.Theme.inherit: false

            x: margin
            y: Math.round(hero.plain ? Math.max(margin, (hero.height - height) / 2) : hero.height - height - margin)
            width: hero.width - 2 * margin
            columns: hero.wide && !hero.plain ? 2 : 1
            columnSpacing: Kirigami.Units.gridUnit
            rowSpacing: Kirigami.Units.largeSpacing

            ColumnLayout {
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                Kirigami.Icon {
                    Layout.alignment: Qt.AlignHCenter
                    Layout.preferredWidth: Kirigami.Units.iconSizes.huge
                    Layout.preferredHeight: Kirigami.Units.iconSizes.huge
                    visible: hero.plain && hero.height > Kirigami.Units.gridUnit * 13
                    source: "preferences-desktop-wallpaper"
                    opacity: 0.6
                }

                // Plain, not the default: a title is its author's text.
                QQC2.Label {
                    objectName: "wallpaperxConfigHeading"
                    Layout.fillWidth: true
                    visible: text !== ""
                    horizontalAlignment: hero.plain ? Text.AlignHCenter : Text.AlignLeft
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    font.pointSize: Kirigami.Theme.defaultFont.pointSize * (root.title === "" ? 1.5 : hero.wide ? 2 : 1.6)
                    font.bold: true
                    color: hero.pictured ? "white" : Kirigami.Theme.textColor
                    text: root.title !== "" ? root.title
                        : root.noneChosen ? qsTr("No WallpaperX wallpaper for this screen yet")
                        : root.connector === "" ? qsTr("Each screen's wallpaper is chosen in WallpaperX")
                        : root.problem !== null ? qsTr("This screen's wallpaper is chosen in WallpaperX") : ""
                }

                QQC2.Label {
                    objectName: "wallpaperxOnScreen"
                    Layout.fillWidth: true
                    visible: root.title !== ""
                    horizontalAlignment: hero.plain ? Text.AlignHCenter : Text.AlignLeft
                    // Never cut: the screen's name is at its end.
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: hero.pictured ? "white" : Kirigami.Theme.textColor
                    opacity: 0.85
                    // True whichever plugin draws the screen now.
                    text: qsTr("WallpaperX's wallpaper for %1").arg(root.screenName)
                }
            }

            // The only action, and it writes nothing: it opens the app that does the writing.
            QQC2.Button {
                objectName: "wallpaperxOpenApp"
                Layout.alignment: hero.plain ? Qt.AlignHCenter : words.columns === 2 ? Qt.AlignRight | Qt.AlignBottom : Qt.AlignLeft
                Layout.topMargin: hero.plain ? Kirigami.Units.largeSpacing : 0
                Layout.maximumWidth: words.width
                highlighted: true
                icon.name: "preferences-desktop-wallpaper"
                text: root.title !== "" ? qsTr("Change it in WallpaperX")
                    : root.noneChosen ? qsTr("Choose one in WallpaperX") : qsTr("Open WallpaperX")
                onClicked: launcher.launch()
            }
        }
    }
}
