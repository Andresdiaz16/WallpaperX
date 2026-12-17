// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperX

// The settings for every screen, over the window that opens it: no larger than that, scrolled where they do not fit.
Dialog {
    id: root

    required property LibraryManager library
    required property DaemonClient daemon
    required property ApplyController applier
    // The frame rate of every screen that has none of its own, as being set or else as the daemon has it.
    required property int everyScreenFrameRate

    parent: Overlay.overlay
    anchors.centerIn: parent
    width: Math.min(560, (parent?.width ?? 560) - 32)
    height: Math.min(root.implicitHeight, (parent?.height ?? root.implicitHeight) - 32)
    modal: true
    title: qsTr("Settings for every screen")
    standardButtons: Dialog.Close
    // Read here; one that comes while this closes or later is the window's to show.
    onAboutToHide: root.applier.forgetEveryScreenFailures()

    component Heading: Label {
        Layout.fillWidth: true
        Layout.topMargin: 8
        elide: Text.ElideRight
        textFormat: Text.PlainText
        font.bold: true
    }

    // A setting that is on or off, shown as the daemon has it.
    component SwitchRow: SettingRow {
        id: row

        required property string text
        required property bool known
        required property bool shown

        signal chosen(bool on)

        Layout.fillWidth: true
        title: ""

        Switch {
            id: box

            text: row.text
            enabled: row.known && row.progress !== ApplyController.Working
            checked: row.shown
            onToggled: {
                row.chosen(box.checked);
                // The value shows only once the daemon has it, through the binding.
                box.checked = Qt.binding(() => row.shown);
            }
        }
    }

    contentItem: WheelScroll {
        SettingRow.Line {
            text: root.daemon.state === DaemonClient.Unavailable
                ? qsTr("These settings cannot be shown. %1").arg(root.daemon.unavailableReason) : root.daemon.persistenceProblem
        }

        SwitchRow {
            text: qsTr("Sound on every screen")
            known: root.daemon.state === DaemonClient.Ready
            shown: root.applier.pendingSound ?? root.daemon.sound
            progress: root.applier.soundState
            message: root.applier.soundMessage
            onChosen: on => root.applier.setSound(on)
        }

        SettingRow {
            Layout.fillWidth: true
            title: qsTr("Frame rate on every screen:")
            progress: root.applier.frameRateState
            message: root.applier.frameRateMessage
            note: frameRate.videosNote

            FrameRateChoice {
                id: frameRate

                Layout.fillWidth: true
                daemon: root.daemon
                enabled: root.daemon.state === DaemonClient.Ready && root.applier.frameRateState !== ApplyController.Working
                everyScreen: root.everyScreenFrameRate
                onChosen: rate => root.applier.setFrameRate(rate)
            }
        }

        SettingChoice {
            Layout.fillWidth: true
            title: qsTr("Other application fullscreen:")
            actions: root.daemon.otherAppActions
            labels: ({
                keep_running: qsTr("Keep running"),
                mute: qsTr("Mute"),
                pause_per_monitor: qsTr("Pause per monitor"),
                pause_all: qsTr("Pause all"),
                stop: qsTr("Stop (free memory)")
            })
            shown: root.applier.pendingOtherAppFullscreen ?? root.daemon.otherAppFullscreen
            known: root.daemon.knowsOtherAppFullscreen
            progress: root.applier.otherAppFullscreenState
            message: root.applier.otherAppFullscreenMessage
            onChosen: action => root.applier.setOtherAppFullscreen(action)
        }
        SettingChoice {
            Layout.fillWidth: true
            title: qsTr("Other application playing audio:")
            actions: root.daemon.otherAudioActions
            labels: ({
                keep_running: qsTr("Keep running"),
                mute: qsTr("Mute"),
                pause: qsTr("Pause")
            })
            shown: root.applier.pendingOtherAppAudio ?? root.daemon.otherAppAudio
            known: root.daemon.knowsOtherAppAudio
            progress: root.applier.otherAppAudioState
            message: root.applier.otherAppAudioMessage
            onChosen: action => root.applier.setOtherAppAudio(action)
        }
        SettingChoice {
            Layout.fillWidth: true
            title: qsTr("While on battery:")
            actions: root.daemon.batteryActions
            labels: ({
                keep_running: qsTr("Keep running"),
                pause: qsTr("Pause")
            })
            shown: root.applier.pendingOnBattery ?? root.daemon.onBattery
            known: root.daemon.knowsOnBattery
            progress: root.applier.onBatteryState
            message: root.applier.onBatteryMessage
            onChosen: action => root.applier.setOnBattery(action)
        }
        SettingChoice {
            Layout.fillWidth: true
            title: qsTr("Display asleep:")
            actions: root.daemon.displayAsleepActions
            labels: ({
                pause: qsTr("Pause"),
                stop: qsTr("Stop (free memory)")
            })
            shown: root.applier.pendingDisplayAsleep ?? root.daemon.displayAsleep
            known: root.daemon.knowsDisplayAsleep
            progress: root.applier.displayAsleepState
            message: root.applier.displayAsleepMessage
            onChosen: action => root.applier.setDisplayAsleep(action)
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 8
            visible: root.library.holdsScenes

            Heading {
                text: qsTr("Wallpaper Engine scenes")
            }
            SettingChoice {
                Layout.fillWidth: true
                title: qsTr("Preset:")
                actions: root.daemon.presets
                labels: ({
                    low: qsTr("Low"),
                    medium: qsTr("Medium"),
                    high: qsTr("High"),
                    ultra: qsTr("Ultra")
                })
                shown: root.applier.pendingPreset ?? root.daemon.preset
                known: root.daemon.knowsPostProcessing
                noneText: qsTr("None of these")
                progress: root.applier.presetState
                message: root.applier.presetMessage
                onChosen: preset => root.applier.setPreset(preset)
            }
            SettingChoice {
                Layout.fillWidth: true
                title: qsTr("Post-processing:")
                actions: root.daemon.postProcessingChoices
                labels: ({
                    disabled: qsTr("Disabled"),
                    enabled: qsTr("Enabled"),
                    ultra: qsTr("Ultra")
                })
                shown: root.applier.pendingPostProcessing ?? root.daemon.postProcessing
                known: root.daemon.knowsPostProcessing
                progress: root.applier.postProcessingState
                message: root.applier.postProcessingMessage
                onChosen: action => root.applier.setPostProcessing(action)
            }
            SettingChoice {
                Layout.fillWidth: true
                title: qsTr("Texture resolution:")
                actions: root.daemon.textureResolutionChoices
                labels: ({
                    high_quality: qsTr("High Quality"),
                    high_performance: qsTr("High Performance"),
                    automatic: qsTr("Automatic")
                })
                shown: root.applier.pendingTextureResolution ?? root.daemon.textureResolution
                known: root.daemon.knowsTextureResolution
                progress: root.applier.textureResolutionState
                message: root.applier.textureResolutionMessage
                onChosen: action => root.applier.setTextureResolution(action)
            }
            SwitchRow {
                text: qsTr("Compress pictures")
                known: root.daemon.knowsPictureCompression
                shown: (root.applier.pendingPictureCompression ?? root.daemon.pictureCompression) === "on"
                progress: root.applier.pictureCompressionState
                message: root.applier.pictureCompressionMessage
                note: qsTr("Pictures take a quarter of the graphics memory once compressed, which is done once, in the "
                           + "background. Off, they are drawn as the scene holds them. Pictures the scene's author "
                           + "compressed are drawn as they are either way.")
                onChosen: on => root.applier.setPictureCompression(on ? "on" : "off")
            }
            SwitchRow {
                text: qsTr("Show the music playing")
                known: root.daemon.knowsMediaIntegration
                shown: (root.applier.pendingMediaIntegration ?? root.daemon.mediaIntegration) === "on"
                progress: root.applier.mediaIntegrationState
                message: root.applier.mediaIntegrationMessage
                note: qsTr("Scenes made for it show the song that plays on this computer, with its album picture where the player "
                           + "names a file on this computer. Nothing is fetched from the network.")
                onChosen: on => root.applier.setMediaIntegration(on ? "on" : "off")
            }
        }
    }
}
