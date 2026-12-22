// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick

// An empty part of the window's top, the window having no title bar of the system's: dragged, it moves the window, and
// a double click maximises or restores it. Laid under the controls there, which take their own presses, so none of
// theirs reaches it. A page it lies in must not scroll while it is pressed; preventStealing would do that, but keeps the
// press from WindowEdges too, and the window could not be resized by its top here.
MouseArea {
    id: root

    // The press is on the window's own edge, WindowEdges.held: it resizes the window, however far its first movement goes.
    property bool edgeHeld: false

    property point pressedAt
    // This press has already handed the move to the compositor.
    property bool moving: false

    cursorShape: Qt.ArrowCursor
    onPressed: mouse => {
        root.pressedAt = Qt.point(mouse.x, mouse.y);
        root.moving = false;
    }
    onPositionChanged: mouse => {
        const moved = Math.max(Math.abs(mouse.x - root.pressedAt.x), Math.abs(mouse.y - root.pressedAt.y));
        if ((mouse.buttons & Qt.LeftButton) && !root.edgeHeld && !root.moving && moved > Qt.styleHints.startDragDistance) {
            root.moving = true;
            root.Window.window.startSystemMove();
        }
    }

    // Not onDoubleClicked, which comes at the second press, with the button still held as the window changes size, and
    // counts a first click on a control that has gone from here since.
    TapHandler {
        onDoubleTapped: windowState.toggleMaximised()
    }
    WindowState {
        id: windowState

        item: root
    }
}
