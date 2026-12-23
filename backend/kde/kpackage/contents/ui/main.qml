// SPDX-License-Identifier: GPL-3.0-or-later

// The file Plasma loads for this wallpaper. It asks the daemon over loopback HTTP what this
// screen should show, identifying itself by connector name -- the one fact both sides derive
// from the hardware, so nothing has to stay in sync.
//
// This file must never import the renderer module, WallpaperXPlugin: naming a QML type that fails
// to resolve takes the whole entry file down, which is a black desktop with nothing logged. The
// renderer is reached through the Loader below -- see WallpaperSurface.qml.
import QtQuick
import org.kde.plasma.plasmoid

WallpaperItem {
    id: root

    anchors.fill: parent

    // What the last answer established; everything shown derives from these in bindings. The
    // linter checks a property read and a declarative binding but not an assignment target
    // inside a function body, so the logic lives where it can be seen.
    property var reply: null
    property bool answered: false
    property string refusalReason: ""

    // The request still awaiting a reply, and whether something said the answer may have changed
    // since it was sent: that change may postdate its answer, so one more read follows it. However
    // many arrive meanwhile, that is one read, so the notices' sender cannot pile requests up. Never
    // abandoned here: a replacement would wait on the same server. The read ends on its own within a
    // few seconds, however the bytes come.
    property var pending: null
    property bool askAgain: false

    // Failed reads since something last prompted one; the wait before a retry grows with it. A good
    // answer needs no reset: only a prompted read follows it.
    property int failedReads: 0

    // The screen the answer shown was read for, while it may outlast one timed-out read; empty once
    // one has, and while nothing answered. A slow /config says nothing about the frame path, but
    // only that once, and never for another screen's answer or a daemon whose name has no owner.
    property string keepableFor: ""

    // No headless Qt platform reports a screen name, and an empty one pins every state below to
    // "unnamed", so a test needs a way in. It gets this rather than a writable `connector`: an
    // assignment there would destroy the binding, leaving the plugin asking about a screen that
    // a re-plug has since renamed. Empty in production.
    property string connectorOverride: ""

    // The screen this instance sits on, by connector name -- the one fact the daemon also
    // derives from the hardware.
    readonly property string connector:
        root.connectorOverride !== "" ? root.connectorOverride : root.Screen.name

    // Clamped for the same reason refusalReason is: this comes from whatever holds the port,
    // and it lands on the desktop. The count is UTF-16 units and the daemon's limit is 256
    // bytes, which is the safe direction -- no string is fewer bytes than units, so nothing the
    // daemon can send is truncated here.
    readonly property string screenName:
        (root.reply && typeof root.reply.output === "string")
            ? root.reply.output.substring(0, 256)
            : ""

    // Never path_literal: that is the raw bytes to act on, and putting them on the desktop
    // would render control characters and bidirectional overrides out of a filename.
    // Clamped like the two strings above, against the 4096 bytes the daemon caps this field to:
    // it lands in a text layout on plasmashell's GUI thread.
    readonly property string wallpaperPath:
        (root.reply && typeof root.reply.path === "string")
            ? root.reply.path.substring(0, 4096)
            : ""

    // The id the renderer asks the daemon for frames by. Null in the reply until the daemon
    // knows the screen, and null is deliberate on its side rather than 0 -- an id handed back
    // as 0 would put monitor 0's wallpaper on a screen that is not monitor 0. -1 here means the
    // same thing and is what the renderer refuses to draw for.
    readonly property int monitorId:
        (root.reply && typeof root.reply.monitor_id === "number") ? root.reply.monitor_id : -1

    // Whether the daemon has every wallpaper stopped, for a fullscreen application or the displays' sleep.
    readonly property bool stopped: root.reply !== null && root.reply.stopped === true

    // This screen's pause mode, by which a fullscreen window hides it from a daemon older than the report
    // of one. Empty from a daemon that does not say.
    readonly property string pauseMode:
        (root.reply && typeof root.reply.pause === "string") ? root.reply.pause : ""

    // How many times a second the daemon wants the pointer over this screen, while the scene there follows it; 0 for not at
    // all, as from a daemon that does not say.
    readonly property real pointerRate:
        (root.reply && typeof root.reply.pointer_rate === "number" && root.reply.pointer_rate > 0) ? root.reply.pointer_rate : 0

    // Each state needs a different action from whoever reads it, so they are told apart
    // rather than merged. Order matters: a refusal only means anything once something answered.
    readonly property string screenState:
        root.connector === "" ? "unnamed"
        : !root.answered ? "unreachable"
        : root.refusalReason !== "" ? "refused"
        : !root.reply ? "unreadable"
        : root.reply.known !== true ? "unknown"
        : root.wallpaperPath === "" ? "unset"
        : "set"

    // The two loaded items, typed var: their types come from the renderer module, which this file must
    // never name, so nothing read through them can be checked here.
    readonly property var watchItem: notice.item
    readonly property var rendererItem: surface.item
    // The same for config.qml, by a type: it is in another QML engine, and what a var holds is this one's.
    readonly property QtObject shownBy: surface.item

    // Why the renderer is not drawing, when it has loaded and still is not. Kept on root rather
    // than read through surface.item, which qmllint can only see as a QtObject.
    property string rendererReason: ""

    // Whether the renderer has actually put a frame on screen. An empty rendererReason is not the
    // same claim: it is also empty between the module loading and the first frame arriving, and
    // hiding the backdrop then leaves the desktop showing neither a wallpaper nor a message.
    property bool rendererDrawing: false

    // Whether the wallpaper is what this screen shows, and not the message below. config.qml takes its picture by it.
    readonly property bool wallpaperShown:
        surface.status === Loader.Ready && root.screenState === "set" && root.rendererReason === "" && root.rendererDrawing

    // Plasma keeps its login splash up while this is true. Derived from a timer nothing starts twice, so
    // once let go it stays so for this item.
    loading: splashHold.running

    // The first picture is up, or none will come until something changes. Not running yet is neither: at
    // login the daemon may start after this. A refused read is asked again only once the hold is over.
    readonly property bool splashDone:
        root.rendererDrawing || notice.status === Loader.Error || surface.status === Loader.Error
        || (root.screenState !== "set" && root.screenState !== "unreachable" && root.screenState !== "unnamed")
    onSplashDoneChanged: {
        if (root.splashDone) splashHold.stop();
    }
    Component.onCompleted: {
        if (!root.splashDone) splashHold.start();
    }

    Timer {
        id: splashHold

        interval: 2000
    }

    function describe(): string {
        if (root.screenState === "unnamed") {
            return qsTr("This screen has not reported a connector name.\nWallpaperX identifies screens by that name.");
        }
        // Nothing would say when the answer changes, so any cause below could be long out of date.
        if (notice.status === Loader.Error) {
            return qsTr("WallpaperX cannot follow changes on this screen:\nits module could not be loaded.");
        }
        if (root.screenState === "unreachable") {
            return qsTr("WallpaperX did not answer; it may not be running.\nStart the wallpaperx-daemon service if it is not.");
        }
        if (root.screenState === "refused") {
            return qsTr("WallpaperX is running, but refused this screen's request:\n%1")
                .arg(root.refusalReason);
        }
        if (root.screenState === "unreadable") {
            return qsTr("WallpaperX answered with something this plugin cannot read.\nCheck the wallpaperx-daemon version.");
        }
        if (root.screenState === "unknown") {
            return qsTr("WallpaperX does not know this screen yet (%1).\nRun the WallpaperX app once.")
                .arg(root.screenName);
        }
        if (root.screenState === "unset") {
            return qsTr("No wallpaper chosen for this screen (%1).\nPick one in the WallpaperX app.")
                .arg(root.screenName);
        }
        // Clamped like the strings above: it can carry a D-Bus error message from off-process.
        if (root.rendererReason !== "") {
            return qsTr("WallpaperX cannot draw on this screen:\n%1").arg(root.rendererReason.substring(0, 256));
        }
        // A module that never loaded leaves no item and so no reason of its own, and claiming the
        // wallpaper is about to be drawn sends the user to look at their image file.
        if (surface.status === Loader.Error) {
            return qsTr("WallpaperX cannot draw on this screen:\nthe renderer module could not be loaded.");
        }
        return qsTr("WallpaperX will draw:\n%1").arg(root.wallpaperPath);
    }

    // Asks because something may have changed the answer, so a failure before it no longer counts
    // towards the wait.
    function refresh() {
        retry.stop();
        root.failedReads = 0;
        root.read();
    }

    function read() {
        // An empty output= is a request the daemon rightly refuses, so asking anyway would
        // report a refusal this plugin caused as though the daemon had rejected the screen.
        if (root.connector === "") {
            return;
        }
        // Read through the module, not XMLHttpRequest, which the lock screen's engine refuses. With
        // the module unloadable, describe() names that before anything an answer could say.
        if (notice.item === null) {
            return;
        }

        if (root.pending !== null) {
            root.askAgain = true;
            return;
        }
        const asked = root.connector;
        const request = root.watchItem.fetch(asked);
        root.pending = request;
        request.finished.connect(function () {
            // Only the request this waits on answers it.
            if (root.pending !== request) {
                return;
            }
            root.pending = null;
            // Applied even with another read to follow, or a stream of notices would leave the
            // screen unanswered; it is no older than anything applied before. Another screen's
            // answer is not.
            if (asked === root.connector) {
                const outcome = request.outcome;
                const keep = outcome === "timedOut" && root.keepableFor === asked &&
                             !(root.watchItem !== null && root.watchItem.daemonAbsent());
                if (!keep) {
                    // Unreadable whatever its status: what came of a refusal may not be all of it.
                    // An oversized 200 arrives answered but empty, and so reads as unreadable too.
                    root.apply(outcome === "unreadable" ? 200 : request.status, request.responseText);
                }
                root.keepableFor = (outcome === "answered" || outcome === "unreadable") ? asked : "";
                root.retryIfFailed(outcome, request.status);
            }
            if (root.askAgain) {
                root.askAgain = false;
                root.refresh();
            }
        });
    }

    // A read the next one may fix: nothing whole answered, or the server failed or asked for
    // patience. A 200, or a refusal of the request itself, stands until something changes. Nothing
    // is retried while the daemon's name has no owner: its arrival is announced, so retrying then
    // only polls a stopped service.
    function retryIfFailed(outcome: string, status: int) {
        if (outcome === "answered" && status < 500 && status !== 408 && status !== 429) {
            return;
        }
        root.failedReads += 1;
        if (root.watchItem !== null && root.watchItem.daemonAbsent()) {
            return;
        }
        retry.interval = Math.min(2000 * Math.pow(2, root.failedReads - 1), 8000);
        retry.start();
    }

    function apply(status: int, body: string) {
        // status 0 is nothing answering, the ordinary state before the daemon is started.
        if (status === 0) {
            root.answered = false;
            root.refusalReason = "";
            root.reply = null;
            return;
        }

        let parsed = null;
        try {
            parsed = JSON.parse(body);
        } catch (error) {
            parsed = null;
        }
        // Valid JSON need not be an object: a bare null or number would throw on the first
        // member access, inside a handler with nothing to catch it.
        const object = (typeof parsed === "object" && parsed !== null) ? parsed : null;

        // Any other non-200 is the daemon answering and refusing, and its body says why.
        // Reporting that as "not running" sends the user to restart a service that is up.
        if (status !== 200) {
            const why = (object && typeof object.error === "string")
                ? object.error
                : qsTr("HTTP status %1").arg(status);
            // Clamped: this comes from whatever holds the port, and it lands on the desktop.
            root.refusalReason = why.substring(0, 256);
            root.reply = null;
            root.answered = true;
            return;
        }
        root.refusalReason = "";
        root.reply = object;
        // Last, here and above: set before the reply, a first answer passes through "unreadable", which
        // lets go of the splash.
        root.answered = true;
    }

    // The wallpaper itself, loaded rather than imported. A module that fails to load leaves this
    // Loader in Error and the message below still describes the screen, instead of taking the
    // whole plugin down with it.
    Loader {
        id: surface

        // Named so a check can find it without depending on declaration order.
        objectName: "wallpaperxSurface"
        anchors.fill: parent
        // As soon as the daemon knows the screen, wallpaper or not: the renderer is what reports
        // the screen's size, and one loaded only once a wallpaper is set lets the first one be
        // drawn at the default size and then again. Until a frame is shown the backdrop stays
        // over it. Without the id test the renderer would ask for frames belonging to no monitor.
        //
        // Not while this wallpaper is hidden: Plasma keeps the desktop of every activity shown this
        // session alive and hidden on its screen, and a renderer there would report under the same
        // screen name as the one shown, with nothing ordering its reports after the shown one's.
        // Hiding the containment is what Plasma does to stop showing it, so visibility, not the
        // activity, is the fact. A hidden copy goes on hearing of changes, so the renderer returns
        // without waiting for an answer.
        active: root.visible && (root.screenState === "set" || root.screenState === "unset") && root.monitorId >= 0
        source: "WallpaperSurface.qml"
        onLoaded: {
            root.rendererItem.monitorId = root.monitorId;
            root.rendererReason = root.rendererItem.unavailableReason;
            root.rendererDrawing = root.rendererItem.frameShown;
            // The name monitorId was resolved from, so the size the renderer reports is filed
            // under the same screen.
            root.rendererItem.output = root.connector;
            root.rendererItem.pauseMode = root.pauseMode;
            root.rendererItem.stopped = root.stopped;
            root.rendererItem.pointerRate = root.pointerRate;
        }
        // State from an item that is going away would otherwise outlive it.
        onStatusChanged: {
            if (surface.status !== Loader.Ready) {
                root.rendererReason = "";
                root.rendererDrawing = false;
            }
        }

        // A later reply can move the screen to a different id -- a re-plug, or the daemon
        // learning the name after the fact -- and the loaded item would otherwise keep drawing
        // the frames of the id it was created with.
        Connections {
            target: root
            function onMonitorIdChanged() {
                if (root.rendererItem !== null) root.rendererItem.monitorId = root.monitorId;
            }
            function onConnectorChanged() {
                if (root.rendererItem !== null) root.rendererItem.output = root.connector;
            }
            function onPauseModeChanged() {
                if (root.rendererItem !== null) root.rendererItem.pauseMode = root.pauseMode;
            }
            function onStoppedChanged() {
                if (root.rendererItem !== null) root.rendererItem.stopped = root.stopped;
            }
            function onPointerRateChanged() {
                if (root.rendererItem !== null) root.rendererItem.pointerRate = root.pointerRate;
            }
        }

        Connections {
            target: surface.item
            ignoreUnknownSignals: true
            function onUnavailableReasonChanged() {
                root.rendererReason = root.rendererItem.unavailableReason;
            }
            function onFrameShownChanged() {
                root.rendererDrawing = root.rendererItem.frameShown;
            }
            function onPictureFailed() {
                splashHold.stop();
            }
        }
    }

    Rectangle {
        id: backdrop

        objectName: "wallpaperxBackdrop"
        anchors.fill: parent
        // Opaque, because a message drawn over an unknown desktop may be unreadable, and a
        // transparent plugin that failed is indistinguishable from no plugin at all. So it is
        // hidden rather than drawn under the wallpaper, and shown again the moment anything goes
        // wrong -- keyed on the renderer drawing, not merely on its module having loaded.
        visible: !root.wallpaperShown
        color: "#1b1b1b"

        Text {
            id: message

            anchors.centerIn: parent
            width: Math.min(backdrop.width * 0.8, 900)
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            color: "#f0f0f0"
            font.pointSize: 16

            // Plain, not the default AutoText: the refusal message carries a string copied
            // verbatim from whatever holds port 18462, and auto-detection would render markup
            // in it -- including images Qt would fetch. Same reason the path above is shown
            // escaped rather than raw.
            textFormat: Text.PlainText
            text: root.describe()
        }
    }

    // When to ask again, and the asking, loaded for the reason the renderer is. Never tied to
    // visibility: a hidden copy keeps its answer current.
    Loader {
        id: notice

        objectName: "wallpaperxConfigWatch"
        source: "ConfigWatch.qml"
        // The first ask, once there is a watch to read through and to report later changes.
        onLoaded: root.refresh()
    }

    // The fallback for a failed read, since nothing announces that the daemon can answer again. It
    // runs only after such a failure.
    Timer {
        id: retry

        onTriggered: root.read()
    }

    Connections {
        target: notice.item
        ignoreUnknownSignals: true
        function onConfigChanged() {
            root.refresh();
        }
    }

    // A screen renamed asks about the new name. Also the first ask when the name arrives after
    // the start.
    onConnectorChanged: root.refresh()
}
