// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import WallpaperX

// Settings of the selected screen, kept by the daemon whatever wallpaper it shows. Their failures are in `messages`,
// for whatever holds them to show.
ColumnLayout {
    id: root

    required property KScreenClient kscreen
    required property DaemonClient daemon
    required property ApplyController applier
    // The frame rate of every screen that has none of its own, as being set or else as the daemon has it.
    required property int everyScreenFrameRate

    readonly property string output: kscreen.selectedOutput
    readonly property bool known: root.daemon.state === DaemonClient.Ready
    // As being set, else as the daemon has it, a screen it has no setting for playing; "" while not known.
    readonly property string shownMode: {
        if (!root.known)
            return "";
        if (root.applier.pendingPauseMode !== "")
            return root.applier.pendingPauseMode;
        return root.daemon.pauseModes[root.output] ?? "play";
    }
    // A screen the daemon has no setting for has sound.
    readonly property bool shownSound: {
        const pending = root.applier.pendingScreenSound;
        if (pending !== undefined)
            return pending;
        return root.daemon.screenSound[root.output] !== false;
    }
    // 0 follows the frame rate on every screen, as does a screen the daemon has no name for.
    readonly property int shownFrameRate: {
        const pending = root.applier.pendingScreenFrameRate;
        if (pending !== undefined)
            return pending;
        const rate = root.daemon.screenFrameRates[root.output];
        return rate === undefined ? 0 : rate;
    }
    // While a screen is selected, a sentence each: why the last change of each of these failed; and, about the
    // daemon's settings as a whole, why they cannot be shown and why they may not be on disk. Kept apart, since the
    // settings of every screen say the second themselves.
    readonly property var failures: {
        if (root.output === "")
            return [];
        return [
            root.daemon.state !== DaemonClient.Unavailable && root.applier.pauseState === ApplyController.Failed
                ? root.applier.pauseMessage : "",
            root.applier.screenSoundState === ApplyController.Failed ? root.applier.screenSoundMessage : "",
            root.applier.screenFrameRateState === ApplyController.Failed ? root.applier.screenFrameRateMessage : ""
        ].filter(message => message !== "");
    }
    readonly property var daemonMessages: {
        if (root.output === "")
            return [];
        return [
            root.daemon.state === DaemonClient.Unavailable
                ? qsTr("The pause setting cannot be shown. %1").arg(root.daemon.unavailableReason) : "",
            root.daemon.persistenceProblem
        ].filter(message => message !== "");
    }
    readonly property var messages: root.failures.concat(root.daemonMessages)

    spacing: 0

    SettingChoice {
        label: qsTr("Pause")
        wide: true
        actions: ["play", "always_paused", "paused_while_focused", "paused_while_maximized"]
        labels: ({
            play: qsTr("Never"),
            always_paused: qsTr("Always"),
            paused_while_focused: qsTr("While a window has the focus"),
            paused_while_maximized: qsTr("While a window is maximized")
        })
        shown: root.shownMode
        known: root.known
        progress: root.applier.pauseState
        message: ""
        onChosen: mode => root.applier.setPauseMode(mode)
    }
    PanelRow {
        label: qsTr("Frame rate")
        wide: true
        working: root.applier.screenFrameRateState === ApplyController.Working
        note: frameRate.videosNote

        FrameRateChoice {
            id: frameRate

            Layout.fillWidth: true
            Accessible.name: qsTr("Frame rate on this screen")
            enabled: root.known && root.applier.screenFrameRateState !== ApplyController.Working
            daemon: root.daemon
            output: root.output
            ownSetting: root.shownFrameRate
            everyScreen: root.everyScreenFrameRate
            onChosen: rate => root.applier.setScreenFrameRate(rate)
        }
    }
    SwitchRow {
        label: qsTr("Sound on this screen")
        known: root.known
        shown: root.shownSound
        progress: root.applier.screenSoundState
        message: ""
        onChosen: on => root.applier.setScreenSound(on)
    }
}
