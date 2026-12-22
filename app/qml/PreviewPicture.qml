// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import WallpaperX

// A wallpaper's preview, filling this and cut to it: its still, and in the place of that, while `playing`, the moving
// picture of one that has it, once the still is there. Hidden, or in a window that is not on the screen, that lets go of
// its file by itself, and begins anew when it is seen again.
Item {
    id: root

    // A Wallpaper's previewSource.
    required property url source
    // The size the still is read at; the moving picture is drawn at its own.
    required property size readSize
    property bool playing: false
    // The moving picture stands still where it is, and goes on from there after.
    property bool paused: false

    // The still's, an Image.Status.
    readonly property int status: still.status

    Image {
        id: still

        anchors.fill: parent
        // Hidden under a moving GIF, which would show it through its clear areas.
        visible: !(player.item as AnimatedPreview)?.shown
        asynchronous: true
        fillMode: Image.PreserveAspectCrop
        sourceSize: root.readSize
        source: root.source
    }
    Loader {
        id: player

        anchors.fill: parent
        active: root.playing && still.status === Image.Ready
        sourceComponent: AnimatedPreview {
            crop: true
            source: root.source
            paused: root.paused
        }
    }
}
