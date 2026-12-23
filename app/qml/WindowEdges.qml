// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Templates as T
import WallpaperXStyle

// The window's outline, edges and corners, the window having no frame of the system's: dragged, they hand the resize to
// the compositor; a control that reaches into them still lights up and takes a click there. Laid over the whole window.
Item {
    id: root

    // How far in from the border a drag resizes; corners take twice that along each side.
    readonly property int reach: 5
    // The line between the library and the panel, which is dragged, not clicked.
    required property Item divider

    // An edge or a corner is pressed. What lies over it has the press too, and sees each movement first: a page must not
    // scroll by it, nor an empty part move the window, or a pull that starts fast would do that instead.
    property bool held: false

    // Whether the press at `at`, a point in `item`, is held by something in it that a click is for, rather than by an
    // empty part of the window or the divider. All that takes a press has `pressed`, a text field's being its signal.
    function heldByControl(item: Item, at: point): bool {
        if (!item.visible || (item.clip && !item.contains(at)))
            return false;
        if ((item["pressed"] === true && !(item instanceof WindowHandle) && item !== root.divider)
            || (item instanceof T.TextField && item.contains(at)))
            return true;
        const children = item.children;
        for (let i = 0; i < children.length; ++i) {
            if (root.heldByControl(children[i], item.mapToItem(children[i], at)))
                return true;
        }
        return false;
    }

    Rectangle {
        anchors.fill: parent
        color: "transparent"
        border.color: Theme.edge
    }
    Repeater {
        model: [
            { edges: Qt.TopEdge | Qt.LeftEdge, cursor: Qt.SizeFDiagCursor },
            { edges: Qt.TopEdge, cursor: Qt.SizeVerCursor },
            { edges: Qt.TopEdge | Qt.RightEdge, cursor: Qt.SizeBDiagCursor },
            { edges: Qt.RightEdge, cursor: Qt.SizeHorCursor },
            { edges: Qt.BottomEdge | Qt.RightEdge, cursor: Qt.SizeFDiagCursor },
            { edges: Qt.BottomEdge, cursor: Qt.SizeVerCursor },
            { edges: Qt.BottomEdge | Qt.LeftEdge, cursor: Qt.SizeBDiagCursor },
            { edges: Qt.LeftEdge, cursor: Qt.SizeHorCursor }
        ]

        // Only the pointer's shape, over everything.
        delegate: MouseArea {
            id: grip

            required property var modelData
            readonly property bool atLeft: (grip.modelData.edges & Qt.LeftEdge) !== 0
            readonly property bool atRight: (grip.modelData.edges & Qt.RightEdge) !== 0
            readonly property bool atTop: (grip.modelData.edges & Qt.TopEdge) !== 0
            readonly property bool atBottom: (grip.modelData.edges & Qt.BottomEdge) !== 0
            readonly property bool corner: (grip.atLeft || grip.atRight) && (grip.atTop || grip.atBottom)
            readonly property int across: grip.corner ? 2 * root.reach : root.reach

            x: grip.atRight ? root.width - grip.across : grip.atLeft ? 0 : 2 * root.reach
            y: grip.atBottom ? root.height - grip.across : grip.atTop ? 0 : 2 * root.reach
            width: grip.atLeft || grip.atRight ? grip.across : root.width - 4 * root.reach
            height: grip.atTop || grip.atBottom ? grip.across : root.height - 4 * root.reach
            // Above the edges' strips, so a corner wins where the two meet.
            z: grip.corner ? 1 : 0
            acceptedButtons: Qt.NoButton
            cursorShape: grip.modelData.cursor

            // Under everything: a handler laid over a control keeps the hover and the click from it, while one under it
            // still sees the drag, and takes the press back from the control.
            Item {
                parent: root.parent
                x: grip.x
                y: grip.y
                z: -1
                width: grip.width
                height: grip.height
                visible: root.visible

                DragHandler {
                    id: drag

                    // Of the press being held, which what lies over this has taken by the time it comes here.
                    property bool fromControl: false

                    target: null
                    // At the first movement, so the edge stays under the pointer; from a control, past the little the
                    // hand moves in a click.
                    dragThreshold: drag.fromControl ? Math.ceil(Qt.styleHints.startDragDistance / 2) : 0
                    onGrabChanged: (transition, point) => {
                        if (transition === PointerDevice.GrabPassive)
                            drag.fromControl = root.heldByControl(root.parent, point.scenePosition);
                        // No two strips overlap, so a press is in one of them. Not a PointHandler's: under a control it is
                        // given no press.
                        root.held = transition === PointerDevice.GrabPassive || transition === PointerDevice.GrabExclusive;
                    }
                    onActiveChanged: {
                        if (drag.active)
                            grip.Window.window.startSystemResize(grip.modelData.edges);
                    }
                }
            }
        }
    }
}
