// SPDX-License-Identifier: GPL-2.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperX

ApplicationWindow {
    id: window

    required property KScreenClient kscreen
    required property LibraryManager library
    required property Importer importer
    required property DaemonClient daemon
    required property ApplyController applier
    required property PlasmaUpdate plasmaUpdate

    width: 1280
    height: 800
    visible: true
    title: qsTr("WallpaperX")

    // Sound on every screen, as being set or else as the daemon has it.
    readonly property bool shownSound: window.applier.pendingSound !== undefined ? window.applier.pendingSound
                                                                                  : window.daemon.sound
    readonly property int shownFrameRate: window.applier.pendingFrameRate !== undefined ? window.applier.pendingFrameRate
                                                                                        : window.daemon.frameRate

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 8

        RowLayout {
            Layout.fillWidth: true
            visible: window.plasmaUpdate.state !== PlasmaUpdate.UpToDate

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                text: window.plasmaUpdate.state === PlasmaUpdate.Restarting ? qsTr("Restarting Plasma...")
                    : window.plasmaUpdate.state === PlasmaUpdate.Failed ? window.plasmaUpdate.message
                    : qsTr("Restart Plasma to finish the update. The panels and the desktop disappear for a few seconds, then come back.")
            }
            BusyIndicator {
                Layout.preferredHeight: restartPlasma.implicitHeight
                Layout.preferredWidth: restartPlasma.implicitHeight
                visible: window.plasmaUpdate.state === PlasmaUpdate.Restarting
                running: visible
            }
            Button {
                id: restartPlasma

                text: window.plasmaUpdate.state === PlasmaUpdate.Failed ? qsTr("Try again") : qsTr("Restart Plasma")
                enabled: window.plasmaUpdate.state !== PlasmaUpdate.Restarting
                onClicked: window.plasmaUpdate.restart()
            }
        }
        RowLayout {
            Layout.fillWidth: true
            visible: window.plasmaUpdate.state === PlasmaUpdate.Failed

            Label {
                textFormat: Text.PlainText
                text: qsTr("To restart it by hand, run this in a terminal:")
            }
            TextField {
                Layout.fillWidth: true
                readOnly: true
                selectByMouse: true
                text: window.plasmaUpdate.command
            }
        }

        RowLayout {
            Layout.fillWidth: true

            Label {
                textFormat: Text.PlainText
                font.bold: true
                text: qsTr("General")
            }
            Switch {
                id: sound

                text: qsTr("Sound on every screen")
                enabled: window.daemon.state === DaemonClient.Ready && window.applier.soundState !== ApplyController.Working
                checked: window.shownSound
                onToggled: {
                    window.applier.setSound(sound.checked);
                    sound.checked = Qt.binding(() => window.shownSound);
                }
            }
            BusyIndicator {
                Layout.preferredHeight: sound.implicitHeight
                Layout.preferredWidth: sound.implicitHeight
                visible: window.applier.soundState === ApplyController.Working
                running: visible
            }
            Label {
                textFormat: Text.PlainText
                text: qsTr("Frame rate on every screen:")
            }
            FrameRateChoice {
                id: frameRate

                daemon: window.daemon
                enabled: window.daemon.state === DaemonClient.Ready && window.applier.frameRateState !== ApplyController.Working
                everyScreen: window.shownFrameRate
                onChosen: rate => window.applier.setFrameRate(rate)
            }
            BusyIndicator {
                Layout.preferredHeight: frameRate.implicitHeight
                Layout.preferredWidth: frameRate.implicitHeight
                visible: window.applier.frameRateState === ApplyController.Working
                running: visible
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                text: frameRate.videosNote
            }
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
            visible: text !== ""
            text: window.applier.soundState === ApplyController.Failed ? window.applier.soundMessage : ""
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
            visible: text !== ""
            text: window.applier.frameRateState === ApplyController.Failed ? window.applier.frameRateMessage : ""
        }

        OtherAppChoice {
            Layout.fillWidth: true
            title: qsTr("Other application fullscreen:")
            actions: window.daemon.otherAppActions
            labels: ({
                keep_running: qsTr("Keep running"),
                mute: qsTr("Mute"),
                pause_per_monitor: qsTr("Pause per monitor"),
                pause_all: qsTr("Pause all"),
                stop: qsTr("Stop (free memory)")
            })
            shown: window.applier.pendingOtherAppFullscreen ?? window.daemon.otherAppFullscreen
            known: window.daemon.knowsOtherAppFullscreen
            progress: window.applier.otherAppFullscreenState
            message: window.applier.otherAppFullscreenMessage
            onChosen: action => window.applier.setOtherAppFullscreen(action)
        }
        OtherAppChoice {
            Layout.fillWidth: true
            title: qsTr("Other application playing audio:")
            actions: window.daemon.otherAudioActions
            labels: ({
                keep_running: qsTr("Keep running"),
                mute: qsTr("Mute"),
                pause: qsTr("Pause")
            })
            shown: window.applier.pendingOtherAppAudio ?? window.daemon.otherAppAudio
            known: window.daemon.knowsOtherAppAudio
            progress: window.applier.otherAppAudioState
            message: window.applier.otherAppAudioMessage
            onChosen: action => window.applier.setOtherAppAudio(action)
        }

        Label {
            text: qsTr("Choose a monitor")
            font.pointSize: 16
        }
        MonitorPicker {
            id: picker
            Layout.fillWidth: true
            // What the desktop's shape asks for, capped so the library below keeps its room.
            Layout.preferredHeight: Math.max(220, Math.min(picker.implicitHeight, window.height * 0.45))
            kscreen: window.kscreen
        }
        Label {
            textFormat: Text.PlainText
            text: window.kscreen.selectedOutput === ""
                ? qsTr("No monitor selected")
                : picker.fill(qsTr("Selected: %1 (%2)"),
                              [window.kscreen.selectedMonitor.displayName, window.kscreen.selectedOutput])
        }
        ScreenSettings {
            Layout.fillWidth: true
            visible: window.kscreen.selectedOutput !== ""
            kscreen: window.kscreen
            daemon: window.daemon
            applier: window.applier
            everyScreenFrameRate: window.shownFrameRate
        }

        StackLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            currentIndex: window.library.selectedPath === "" ? 0 : 1

            LibraryView {
                library: window.library
                importer: window.importer
            }
            WallpaperDetail {
                library: window.library
                applier: window.applier
            }
        }
    }
}
