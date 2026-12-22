// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import WallpaperX
import WallpaperXStyle

// The frame rates to choose from for everything that moves but videos, for every screen or for one. Going up
// to one that is heavier on the PC is asked about first; refused, nothing is chosen.
ComboBox {
    id: root

    required property DaemonClient daemon
    // The setting of every screen that has none of its own, as DaemonClient.frameRate gives it.
    required property int everyScreen
    // The screen it is for, and that screen's own setting as DaemonClient.screenFrameRates gives it; no name
    // for every screen.
    property string output: ""
    property int ownSetting: 0

    // Shown beside it.
    readonly property string videosNote: qsTr("Videos are not affected: they play at their own speed.")

    signal chosen(int rate)

    // Not `output` itself: going from one screen to another leaves the list as it is.
    readonly property bool forOneScreen: root.output !== ""
    readonly property int shown: root.forOneScreen ? root.ownSetting : root.everyScreen
    // `brief` leaves out the warning, which is for whoever is choosing.
    readonly property var rates: root.daemon.frameRateChoices.map(choice => {
        const brief = choice.rate < 0 ? qsTr("As fast as your screen") : qsTr("%1 frames a second").arg(choice.rate);
        const text = choice.heavier ? qsTr("%1 (heavier on your PC)").arg(brief) : brief;
        return { rate: choice.rate, heavier: choice.heavier, text: text, brief: brief };
    })

    // Not indexOfValue(), which finds nothing until the box is complete and is then not asked again.
    function shownIndex(): int {
        return root.model.findIndex(choice => choice.rate === root.shown);
    }

    // Where in `rates`, lightest first, the setting `setting` comes to is: every screen's for 0 and for one
    // this app does not know, as the daemon has it. -1 when every screen's is not known either; the daemon
    // then draws at its default, which is below every heavier one.
    function place(setting: int): int {
        const at = root.rates.findIndex(choice => choice.rate === setting);
        return at >= 0 ? at : root.rates.findIndex(choice => choice.rate === root.everyScreen);
    }

    Layout.preferredWidth: 340
    textRole: "text"
    valueRole: "rate"
    model: root.forOneScreen ? [{ rate: 0, text: qsTr("Same as all screens") }].concat(root.rates) : root.rates
    currentIndex: root.shownIndex()
    // Nothing while no daemon's settings are read, as the other settings show.
    displayText: root.daemon.state !== DaemonClient.Ready ? ""
        : root.currentIndex < 0 ? qsTr("Set by a newer WallpaperX") : root.currentText
    briefText: root.model[root.currentIndex]?.brief ?? ""
    onActivated: index => {
        const rate = root.model[index].rate;
        // The choice shows only once the daemon has it, through the binding.
        root.currentIndex = Qt.binding(() => root.shownIndex());
        const to = root.place(rate);
        if (to > root.place(root.shown) && root.rates[to].heavier) {
            question.rate = rate;
            question.applied = root.rates[to].rate;
            question.open();
        } else {
            root.chosen(rate);
        }
    }
    // The question was about the screen then selected, every screen's setting then in force, and the daemon
    // then there.
    onOutputChanged: question.close()
    onEveryScreenChanged: question.close()
    onEnabledChanged: {
        if (!root.enabled)
            question.close();
    }

    Dialog {
        id: question

        property int rate: 0
        // What `rate` comes to: every screen's setting for "Same as all screens".
        property int applied: 0

        parent: Overlay.overlay
        anchors.centerIn: parent
        // The overlay's palette is the window's; the question takes the accent of where it was asked.
        palette.accent: root.palette.accent
        palette.highlight: root.palette.highlight
        width: Math.min(480, (parent?.width ?? 480) - 32)
        modal: true
        title: qsTr("Use more of your PC?")
        onAccepted: root.chosen(question.rate)

        contentItem: Label {
            wrapMode: Text.Wrap
            text: qsTr("%1 makes your graphics card work harder. It uses more power, can make the fans louder, "
                       + "and can slow down games and other programs. Most wallpapers look good at 25 or 30. %2")
                .arg(question.applied < 0 ? qsTr("Drawing moving wallpapers as fast as your screen refreshes")
                                          : qsTr("Drawing moving wallpapers at %1 frames a second").arg(question.applied))
                .arg(root.videosNote)
        }
        footer: DialogButtonBox {
            topPadding: 12

            Button {
                text: qsTr("Use it anyway")
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
            Button {
                text: qsTr("Cancel")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
        }
    }
}
