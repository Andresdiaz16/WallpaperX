// SPDX-License-Identifier: GPL-3.0-or-later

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

    // Every screen's, as being set or else as the daemon has it.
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
                Layout.fillWidth: true
                elide: Text.ElideRight
                text: qsTr("Choose a monitor")
                font.pointSize: 16
            }
            Button {
                text: qsTr("Settings")
                onClicked: everyScreenSettings.open()
            }
        }
        // Why a change made in those settings failed, where they were closed before the daemon answered.
        Label {
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
            visible: text !== "" && !everyScreenSettings.visible
            text: [window.applier.soundMessage, window.applier.frameRateMessage, window.applier.otherAppFullscreenMessage,
                   window.applier.otherAppAudioMessage, window.applier.displayAsleepMessage, window.applier.onBatteryMessage, window.applier.presetMessage,
                   window.applier.postProcessingMessage,
                   window.applier.textureResolutionMessage, window.applier.pictureCompressionMessage,
                   window.applier.mediaIntegrationMessage].filter(message => message !== "").join("\n")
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

    EveryScreenSettings {
        id: everyScreenSettings

        library: window.library
        daemon: window.daemon
        applier: window.applier
        everyScreenFrameRate: window.shownFrameRate
    }
}
