// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperX
import WallpaperXStyle

// The settings of every screen, in place of the library while open: its heading and close kept at the top, then
// sections in two columns, each setting shown as the daemon has it, with its change on its way and why the last one
// failed. The scene sections show only while the library holds scenes. Escape closes it.
Item {
    id: root

    required property LibraryManager library
    required property Importer importer
    required property DaemonClient daemon
    required property ApplyController applier
    // The frame rate of every screen that has none of its own, as being set or else as the daemon has it.
    required property int everyScreenFrameRate
    // As WheelScroll takes it.
    property real windowEdgeRight: 0
    // As WindowHandle takes it.
    property bool edgeHeld: false

    signal closeRequested

    // The app's own red, not the wallpaper's colour: these settings are for every screen.
    palette.accent: Theme.logoRed
    palette.highlight: Theme.logoRed

    readonly property bool scenes: root.library.holdsScenes
    readonly property string preset: root.applier.pendingPreset ?? root.daemon.preset

    // An open list or dialog takes Escape first, and closes.
    Shortcut {
        sequence: "Escape"
        enabled: root.visible
        onActivated: root.closeRequested()
    }

    // Placed and numbered by `holder`, the columns it is shown in.
    component Section: ColumnLayout {
        id: section

        required property string title
        required property var holder
        readonly property var place: section.holder.place(section)
        readonly property int number: section.place.number

        default property alias rows: body.data

        x: section.place.x
        y: section.place.y
        width: section.holder.columnWidth
        spacing: 0

        RowLayout {
            Layout.fillWidth: true
            Layout.bottomMargin: 10
            spacing: 14

            Label {
                Layout.alignment: Qt.AlignBaseline
                font.family: Theme.monoFamily
                font.pixelSize: Theme.captionSize
                font.letterSpacing: 1.1
                color: Theme.mutedText
                text: String(section.number).padStart(2, "0")
            }
            Label {
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignBaseline
                elide: Text.ElideRight
                font.family: Theme.headingFamily
                font.weight: Font.DemiBold
                font.pixelSize: Theme.headingSize
                font.letterSpacing: -0.2
                Accessible.role: Accessible.Heading
                text: section.title
            }
        }
        ColumnLayout {
            id: body

            Layout.fillWidth: true
            spacing: 0
        }
    }

    // A fact about the library, in small type, cut short in its middle where it is long; `full` on hover, where it
    // says more.
    component Fact: Label {
        id: fact

        property string full: fact.text

        Layout.fillWidth: true
        Layout.preferredWidth: Math.min(260, Math.ceil(fact.implicitWidth))
        elide: Text.ElideMiddle
        font.family: Theme.monoFamily
        font.pixelSize: Theme.captionSize
        color: Theme.mutedText

        HoverHandler {
            id: factHover
        }
        ToolTip.visible: factHover.hovered && fact.full !== "" && (fact.truncated || fact.full !== fact.text)
        ToolTip.text: fact.full
    }

    // The empty top of the page, the window's buttons in its corner.
    WindowHandle {
        width: root.width
        height: header.y + header.height
        edgeHeld: root.edgeHeld
    }

    // Above the scroll, so the close stays in reach; as wide as the columns under it.
    RowLayout {
        id: header

        x: (root.width - width) / 2
        y: Theme.underWindowButtons
        width: Math.min(1100, root.width - 48)
        spacing: 0

        RowLayout {
            spacing: 18

            Label {
                Layout.alignment: Qt.AlignBottom
                font.family: Theme.headingFamily
                font.weight: Font.DemiBold
                font.pixelSize: Theme.pageTitleSize
                font.letterSpacing: -0.8
                Accessible.role: Accessible.Heading
                text: qsTr("Settings")
            }
            Caption {
                Layout.alignment: Qt.AlignBottom
                Layout.bottomMargin: 8
                text: qsTr("For every screen")
            }
        }
        Item {
            Layout.fillWidth: true
        }
        // As high as the title's capitals, on their line. Its × ends where the columns under it do, the room around that
        // reaching past them.
        IconButton {
            Layout.rightMargin: (drawnWidth - width) / 2
            glyph: "close"
            glyphSize: Math.round(Theme.pageTitleSize * 1.2)
            lineWidth: Theme.pageTitleSize * 0.06
            implicitWidth: Math.round(Theme.pageTitleSize * 4 / 3)
            implicitHeight: implicitWidth
            text: qsTr("Close settings")
            onClicked: root.closeRequested()
        }
    }

    WheelScroll {
        anchors.fill: parent
        anchors.topMargin: header.y + header.height
        windowEdgeRight: root.windowEdgeRight
        topPadding: 14
        leftPadding: 24
        rightPadding: 24
        bottomPadding: 32

        ColumnLayout {
            Layout.fillWidth: true
            Layout.maximumWidth: 1100
            Layout.alignment: Qt.AlignHCenter
            spacing: 0

            Label {
                Layout.fillWidth: true
                Layout.maximumWidth: 640
                wrapMode: Text.Wrap
                font.pixelSize: Theme.smallSize
                lineHeight: 1.2
                color: Theme.mutedText
                text: qsTr("These apply to every screen. A screen's own pause, frame rate and sound are in the panel "
                           + "beside the library, under the screen's name, once these are closed.")
            }
            Label {
                Layout.fillWidth: true
                Layout.topMargin: 12
                visible: text !== ""
                wrapMode: Text.Wrap
                font.pixelSize: Theme.smallSize
                color: Theme.alertText
                text: root.daemon.state === DaemonClient.Unavailable
                    ? qsTr("These settings cannot be shown. %1").arg(root.daemon.unavailableReason) : root.daemon.persistenceProblem
            }

            // Two columns, each section whole in one, split where they come out nearest in height; one column where
            // two would be cramped. The split depends only on which sections show, so none moves as its rows change.
            Item {
                id: columns

                readonly property bool two: columns.width >= 760
                readonly property real gap: 64
                readonly property real columnWidth: columns.two ? (columns.width - columns.gap) / 2 : columns.width
                readonly property var shown: [performance, others, sound,
                                              ...(root.scenes ? [sceneQuality, sceneSection] : []), librarySection]
                // How many open the first column.
                readonly property int split: !columns.two ? columns.shown.length : root.scenes ? 3 : 2
                readonly property real between: 34
                // Each shown section's place and number, in the order of `shown`.
                readonly property var places: {
                    const places = [];
                    let left = 0, right = 0;
                    columns.shown.forEach((section, i) => {
                        if (i < columns.split) {
                            places.push({ x: 0, y: left, number: i + 1 });
                            left += section.implicitHeight + columns.between;
                        } else {
                            places.push({ x: columns.columnWidth + columns.gap, y: right, number: i + 1 });
                            right += section.implicitHeight + columns.between;
                        }
                    });
                    return { list: places, height: Math.max(left, right) };
                }

                function place(section): var {
                    return columns.places.list[columns.shown.indexOf(section)] ?? { x: 0, y: 0, number: 0 };
                }

                Layout.fillWidth: true
                Layout.topMargin: 30
                implicitHeight: columns.places.height

                Section {
                    id: performance

                    holder: columns
                    title: qsTr("Performance")

                    PanelRow {
                        label: qsTr("Preset")
                        working: root.applier.presetState === ApplyController.Working
                        failure: root.applier.presetState === ApplyController.Failed ? root.applier.presetMessage : ""
                        note: root.daemon.knowsPostProcessing && root.preset === ""
                            ? qsTr("None of these is in force. Each sets the frame rate and the quality of scenes together.")
                            : qsTr("Sets the frame rate and the quality of scenes together.")

                        SegmentedChoice {
                            readonly property var names: ({
                                low: qsTr("Low"),
                                medium: qsTr("Medium"),
                                high: qsTr("High"),
                                ultra: qsTr("Ultra")
                            })

                            Layout.fillWidth: true
                            Layout.preferredWidth: 270
                            Accessible.name: qsTr("Preset")
                            enabled: root.daemon.knowsPostProcessing && root.applier.presetState !== ApplyController.Working
                            options: root.daemon.presets.map(name => ({ value: name, text: names[name] ?? name }))
                            current: root.preset
                            onChosen: name => root.applier.setPreset(name)
                        }
                    }
                    PanelRow {
                        label: qsTr("Frame rate")
                        working: root.applier.frameRateState === ApplyController.Working
                        failure: root.applier.frameRateState === ApplyController.Failed ? root.applier.frameRateMessage : ""
                        note: frameRate.videosNote

                        FrameRateChoice {
                            id: frameRate

                            Layout.fillWidth: true
                            Layout.preferredWidth: 300
                            Accessible.name: qsTr("Frame rate on every screen")
                            daemon: root.daemon
                            enabled: root.daemon.state === DaemonClient.Ready && root.applier.frameRateState !== ApplyController.Working
                            everyScreen: root.everyScreenFrameRate
                            onChosen: rate => root.applier.setFrameRate(rate)
                        }
                    }
                }

                Section {
                    id: others

                    holder: columns
                    title: qsTr("When something else runs")

                    SettingChoice {
                        label: qsTr("Other application fullscreen")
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
                        label: qsTr("Other application playing audio")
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
                        label: qsTr("While on battery")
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
                        label: qsTr("Display asleep")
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
                }

                Section {
                    id: sound

                    holder: columns
                    title: qsTr("Sound")

                    SwitchRow {
                        label: qsTr("Sound on every screen")
                        known: root.daemon.state === DaemonClient.Ready
                        shown: root.applier.pendingSound ?? root.daemon.sound
                        progress: root.applier.soundState
                        message: root.applier.soundMessage
                        onChosen: on => root.applier.setSound(on)
                    }
                }

                Section {
                    id: sceneQuality

                    visible: root.scenes
                    holder: columns
                    title: qsTr("Scene quality")

                    SettingChoice {
                        label: qsTr("Post-processing")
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
                        label: qsTr("Texture resolution")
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
                }

                Section {
                    id: sceneSection

                    visible: root.scenes
                    holder: columns
                    title: qsTr("Scenes")

                    SwitchRow {
                        label: qsTr("Compress pictures")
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
                        label: qsTr("Show the music playing")
                        known: root.daemon.knowsMediaIntegration
                        shown: (root.applier.pendingMediaIntegration ?? root.daemon.mediaIntegration) === "on"
                        progress: root.applier.mediaIntegrationState
                        message: root.applier.mediaIntegrationMessage
                        note: qsTr("Scenes made for it show the song that plays on this computer, with its album picture where "
                                   + "the player names a file on this computer. Nothing is fetched from the network.")
                        onChosen: on => root.applier.setMediaIntegration(on ? "on" : "off")
                    }
                }

                Section {
                    id: librarySection

                    holder: columns
                    title: qsTr("Library")

                    PanelRow {
                        label: qsTr("Library folder")

                        Fact {
                            text: root.library.directory
                        }
                        Button {
                            implicitHeight: 30
                            text: qsTr("Open")
                            Accessible.name: qsTr("Open the library folder")
                            onClicked: Qt.openUrlExternally("file://" + root.library.directory.split("/").map(encodeURIComponent).join("/"))
                        }
                    }
                    PanelRow {
                        label: qsTr("Wallpaper Engine")
                        failure: root.library.wallpaperEngineRefusal

                        Fact {
                            full: root.library.wallpaperEngineInstall
                            text: root.library.state === LibraryManager.Loading ? qsTr("Looking…")
                                : root.library.wallpaperEngineInstall !== "" ? qsTr("Found in your Steam library")
                                : root.library.wallpaperEngineRefusal !== "" ? qsTr("Cannot be used where it is")
                                : qsTr("Not found in a Steam library")
                        }
                    }
                    PanelRow {
                        label: qsTr("Look for new wallpapers")

                        Button {
                            implicitHeight: 30
                            text: qsTr("Rescan")
                            onClicked: {
                                root.library.rescan();
                                root.importer.rescan();
                            }
                        }
                    }
                }
            }
        }
    }
}
