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

    width: 1280
    height: 800
    visible: true
    title: qsTr("WallpaperX")

    // Sound on every screen, as being set or else as the daemon has it.
    readonly property bool shownSound: window.applier.pendingSound !== undefined ? window.applier.pendingSound
                                                                                  : window.daemon.sound
    readonly property int shownFrameRate: window.applier.pendingFrameRate !== undefined ? window.applier.pendingFrameRate
                                                                                        : window.daemon.frameRate
    readonly property string shownOtherAppFullscreen: window.applier.pendingOtherAppFullscreen !== undefined
                                                      ? window.applier.pendingOtherAppFullscreen : window.daemon.otherAppFullscreen

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 8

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

        RowLayout {
            Layout.fillWidth: true

            Label {
                textFormat: Text.PlainText
                text: qsTr("Other application fullscreen:")
            }
            ComboBox {
                id: fullscreen

                // One the app has no words for yet is offered under its own name.
                readonly property var labels: ({
                    keep_running: qsTr("Keep running"),
                    mute: qsTr("Mute"),
                    pause_per_monitor: qsTr("Pause per monitor"),
                    pause_all: qsTr("Pause all"),
                    stop: qsTr("Stop (free memory)")
                })

                Layout.preferredWidth: 340
                textRole: "text"
                valueRole: "action"
                model: window.daemon.otherAppActions.map(action => ({ action: action, text: fullscreen.labels[action] ?? action }))
                enabled: window.daemon.state === DaemonClient.Ready && window.daemon.knowsOtherAppFullscreen
                         && window.applier.otherAppFullscreenState !== ApplyController.Working
                // Not indexOfValue(), which finds nothing until the box is complete and is then not asked again.
                function shownIndex(): int {
                    return fullscreen.model.findIndex(choice => choice.action === window.shownOtherAppFullscreen);
                }
                currentIndex: fullscreen.shownIndex()
                displayText: fullscreen.currentIndex >= 0 ? fullscreen.currentText
                             : window.daemon.knowsOtherAppFullscreen ? qsTr("Set by a newer WallpaperX") : ""
                onActivated: {
                    window.applier.setOtherAppFullscreen(fullscreen.currentValue);
                    // The choice shows only once the daemon has it, through the binding.
                    fullscreen.currentIndex = Qt.binding(() => fullscreen.shownIndex());
                }
            }
            BusyIndicator {
                Layout.preferredHeight: fullscreen.implicitHeight
                Layout.preferredWidth: fullscreen.implicitHeight
                visible: window.applier.otherAppFullscreenState === ApplyController.Working
                running: visible
            }
            Item {
                Layout.fillWidth: true
            }
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
            visible: text !== ""
            text: window.applier.otherAppFullscreenState === ApplyController.Failed ? window.applier.otherAppFullscreenMessage : ""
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
