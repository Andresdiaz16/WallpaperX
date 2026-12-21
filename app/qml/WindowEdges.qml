// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick

// The window's edges and corners, the window having no frame of the system's: a press there hands the resize to the
// compositor. Laid over the whole window; only the strips along its border take the pointer.
Item {
    id: root

    // How far in from the border a press resizes; corners take twice that along each side.
    readonly property int reach: 5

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

        delegate: Item {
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

            HoverHandler {
                cursorShape: grip.modelData.cursor
            }
            // At the first movement, not past a threshold, so the edge stays under the pointer.
            DragHandler {
                target: null
                dragThreshold: 0
                onActiveChanged: {
                    if (active)
                        grip.Window.window.startSystemResize(grip.modelData.edges);
                }
            }
        }
    }
}
