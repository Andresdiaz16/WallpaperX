// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperX
import WallpaperXStyle

// The first run's progress, and any run's refusal or failure. No frame of the system's, as Main.qml: its empty parts move
// it, and its buttons are in the corner.
ApplicationWindow {
    id: window

    required property FirstRunSetup setup
    // The first run: nothing else is open, so leaving here quits.
    required property bool blocking
    // False where the desktop has no minimised state to put the window in.
    property bool canMinimise: true

    width: 600
    height: 540
    minimumWidth: 480
    minimumHeight: 400
    visible: true
    flags: Qt.Window | Qt.FramelessWindowHint
    title: qsTr("WallpaperX setup")
    accent: Theme.logoRed

    // A close is never refused: Qt's quit, as on SIGTERM at logout, asks every window first, and a
    // compositor's close looks the same as the user's. A run under way carries on behind the closed
    // window (FirstRunSetup).

    readonly property bool running: window.setup.state === FirstRunSetup.Running
    readonly property bool failed: window.setup.state === FirstRunSetup.Failed
    readonly property bool refused: window.setup.state === FirstRunSetup.Refused
    readonly property bool done: window.setup.state === FirstRunSetup.Done
    readonly property bool windowed: window.visibility === Window.Windowed

    // In the order they run. A first run has no previous copy to speak of.
    readonly property var steps: [
        { step: FirstRunSetup.Library, text: qsTr("Create the wallpaper library") },
        { step: FirstRunSetup.Daemon, text: qsTr("Copy the WallpaperX service") },
        { step: FirstRunSetup.Service, text: qsTr("Install and start the service") },
        ...(window.blocking ? [] : [{ step: FirstRunSetup.OldCopy, text: qsTr("Remove the previous copy") }]),
        { step: FirstRunSetup.Plugin, text: qsTr("Install the Plasma wallpaper plugin") },
        { step: FirstRunSetup.Stamp, text: qsTr("Finish") }
    ]
    // The step it is at, by index, past the last once done. While it is at one not listed, the next.
    readonly property int at: window.done ? window.steps.length : window.steps.findIndex(step => step.step >= window.setup.step)

    WindowHandle {
        anchors.fill: parent
        edgeHeld: windowEdges.held
    }
    ColumnLayout {
        // No wider than it reads well, in a window made larger.
        width: Math.min(parent.width, 720)
        height: parent.height
        anchors.horizontalCenter: parent.horizontalCenter
        spacing: 0

        Image {
            Layout.topMargin: 36
            Layout.leftMargin: 36
            sourceSize.height: 34
            source: Theme.logo

            Accessible.role: Accessible.Graphic
            Accessible.name: qsTr("WallpaperX")
        }
        Label {
            Layout.fillWidth: true
            Layout.topMargin: 20
            Layout.leftMargin: 36
            Layout.rightMargin: 36
            wrapMode: Text.Wrap
            font.family: Theme.headingFamily
            font.weight: Font.DemiBold
            font.pixelSize: Theme.titleSize
            text: window.refused ? qsTr("WallpaperX cannot run here")
                : window.failed ? qsTr("Setup did not finish")
                : window.done ? qsTr("WallpaperX is set up")
                : qsTr("Setting up WallpaperX")
        }
        Rectangle {
            Layout.fillWidth: true
            Layout.topMargin: 16
            Layout.leftMargin: 36
            Layout.rightMargin: 36
            implicitHeight: 3
            visible: !window.refused
            radius: 1.5
            color: Theme.rule

            Accessible.role: Accessible.ProgressBar
            Accessible.name: qsTr("%1 of %2 steps done").arg(window.at).arg(window.steps.length)

            // Half a step for the one under way, so the first already shows.
            Rectangle {
                width: parent.width * Math.min(1, (window.at + (window.running ? 0.5 : 0)) / window.steps.length)
                height: parent.height
                radius: parent.radius
                color: window.failed ? Theme.alertMark : window.accent
            }
        }

        // Scrolled where a long reason or large type leaves it too little room.
        WheelScroll {
            Layout.fillWidth: true
            Layout.fillHeight: true
            leftPadding: 36
            rightPadding: 36
            topPadding: 22
            windowEdgeRight: window.windowed ? windowEdges.reach : 0

            ColumnLayout {
                Layout.fillWidth: true
                visible: !window.refused
                spacing: 12

                Repeater {
                    model: window.steps

                    delegate: RowLayout {
                        id: row

                        required property var modelData
                        required property int index
                        readonly property bool current: row.index === window.at
                        readonly property bool past: row.index < window.at
                        readonly property bool broken: row.current && window.failed

                        Layout.fillWidth: true
                        spacing: 12

                        Accessible.role: Accessible.ListItem
                        Accessible.name: (row.past ? qsTr("%1, done") : row.broken ? qsTr("%1, failed")
                                          : row.current ? qsTr("%1, under way") : qsTr("%1, to do")).arg(row.modelData.text)

                        Item {
                            Layout.preferredWidth: 20
                            Layout.preferredHeight: 20

                            BusyIndicator {
                                anchors.fill: parent
                                visible: row.current && window.running
                                running: visible
                            }
                            Glyph {
                                anchors.centerIn: parent
                                visible: row.past || row.broken
                                lineWidth: 1.8
                                kind: row.broken ? "close" : "check"
                                color: row.broken ? Theme.alertMark : Theme.text
                            }
                            Rectangle {
                                anchors.centerIn: parent
                                visible: !row.past && !row.current
                                width: 6
                                height: 6
                                radius: 3
                                color: Theme.outline
                            }
                        }
                        Label {
                            Layout.fillWidth: true
                            wrapMode: Text.Wrap
                            font.weight: row.current ? Font.DemiBold : Font.Normal
                            color: row.current ? Theme.text : row.past ? Theme.secondaryText : Theme.mutedText
                            text: row.modelData.text
                        }
                    }
                }
            }
            Rectangle {
                Layout.fillWidth: true
                Layout.topMargin: window.refused ? 0 : 12
                implicitHeight: why.implicitHeight + 28
                visible: window.setup.message !== ""
                radius: Theme.radius
                color: window.failed ? Theme.alertBar : Theme.panel
                border.color: window.failed ? Theme.alertEdge : Theme.outline

                Label {
                    id: why

                    anchors {
                        left: parent.left
                        right: parent.right
                        verticalCenter: parent.verticalCenter
                        margins: 16
                    }
                    wrapMode: Text.Wrap
                    font.pixelSize: Theme.smallSize
                    lineHeight: 1.2
                    text: window.setup.message
                }
            }
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 16
            Layout.leftMargin: 36
            Layout.rightMargin: 36
            Layout.bottomMargin: 26
            // The buttons' height, so nothing moves as they come and go.
            Layout.minimumHeight: leave.implicitHeight
            spacing: 10

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: Theme.noteSize
                color: Theme.mutedText
                text: window.running ? qsTr("This usually takes a few seconds. Closing the window does not stop it.") : ""
            }
            Button {
                large: true
                visible: window.failed
                highlighted: true
                text: qsTr("Try again")
                onClicked: window.setup.start()
            }
            Button {
                id: leave

                large: true
                visible: !window.running
                text: window.blocking ? qsTr("Quit") : qsTr("Close")
                onClicked: window.close()
            }
        }
    }
    WindowButtons {
        anchors.top: parent.top
        anchors.right: parent.right
        z: 1
        canMinimise: window.canMinimise
    }

    WindowEdges {
        id: windowEdges

        anchors.fill: parent
        z: 2
        visible: window.windowed
        divider: null
    }
}
