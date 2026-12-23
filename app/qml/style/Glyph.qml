// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Shapes

// A small line drawing on a 16 px grid, in `color`: "plus", "search", "gear", "screen", "info", "heart", "sort",
// "check", a choice box's "chevron", or a window's "minimise", "maximise", "restore" and "close".
Item {
    id: root

    property string kind
    property color color: Theme.text
    // Its closed shapes filled in `color` too.
    property bool filled: false
    // In pixels. Set where a glyph is so large that lines grown with it would be too heavy.
    property real lineWidth: (root.kind === "gear" ? 1.6 : root.kind in root.windowKinds ? 1.2 : 1.8) * drawing.scale
    // How wide its lines come out, their own width included: less than the grid.
    readonly property real drawnWidth: drawing.boundingRect.width * drawing.scale

    // A ring with eight teeth and a hub.
    function gear(): string {
        let path = "M 12.5 8 A 4.5 4.5 0 1 0 3.5 8 A 4.5 4.5 0 1 0 12.5 8 M 10 8 A 2 2 0 1 0 6 8 A 2 2 0 1 0 10 8";
        for (let tooth = 0; tooth < 8; ++tooth) {
            const angle = tooth * Math.PI / 4;
            path += ` M ${8 + 4.5 * Math.cos(angle)} ${8 + 4.5 * Math.sin(angle)} L ${8 + 7 * Math.cos(angle)} ${8 + 7 * Math.sin(angle)}`;
        }
        return path;
    }

    readonly property var paths: ({
        plus: "M 8 2.5 L 8 13.5 M 2.5 8 L 13.5 8",
        search: "M 11.5 7 A 4.5 4.5 0 1 0 2.5 7 A 4.5 4.5 0 1 0 11.5 7 M 10.3 10.3 L 14 14",
        screen: "M 1.5 2.5 L 14.5 2.5 L 14.5 11 L 1.5 11 Z M 5 14 L 11 14",
        info: "M 14.5 8 A 6.5 6.5 0 1 0 1.5 8 A 6.5 6.5 0 1 0 14.5 8 M 8 7.2 L 8 11.5 M 8 4.6 L 8 4.8",
        heart: "M 8 13.5 C 5 11.5 1.5 9 1.5 5.75 A 3.25 3.25 0 0 1 8 5.75 A 3.25 3.25 0 0 1 14.5 5.75 C 14.5 9 11 11.5 8 13.5 Z",
        sort: "M 2.5 4.5 L 13.5 4.5 M 2.5 8 L 10.5 8 M 2.5 11.5 L 7.5 11.5",
        chevron: "M 4 6 L 8 10 L 12 6",
        check: "M 3 8.5 L 6.5 12 L 13 4.5",
        minimise: "M 3.5 8.5 L 12.5 8.5",
        maximise: "M 3.5 3.5 L 12.5 3.5 L 12.5 12.5 L 3.5 12.5 Z",
        restore: "M 3.5 5.5 L 10.5 5.5 L 10.5 12.5 L 3.5 12.5 Z M 5.5 5.5 L 5.5 3.5 L 12.5 3.5 L 12.5 10.5 L 10.5 10.5",
        close: "M 4 4 L 12 12 M 12 4 L 4 12"
    })

    // Drawn finer, as a window's own buttons are.
    readonly property var windowKinds: ({ minimise: true, maximise: true, restore: true, close: true })

    implicitWidth: 16
    implicitHeight: 16

    // Drawn on its grid and scaled as a whole: paths scaled to the item's size fed back into that size.
    Shape {
        id: drawing

        x: (root.width - width * scale) / 2
        y: (root.height - height * scale) / 2
        width: 16
        height: 16
        scale: Math.min(root.width, root.height) / 16
        transformOrigin: Item.TopLeft
        preferredRendererType: Shape.CurveRenderer

        ShapePath {
            strokeColor: root.color
            strokeWidth: root.lineWidth / drawing.scale
            fillColor: root.filled ? root.color : "transparent"
            capStyle: ShapePath.RoundCap
            joinStyle: ShapePath.RoundJoin

            PathSvg {
                path: root.kind === "gear" ? root.gear() : root.paths[root.kind] ?? ""
            }
        }
    }
}
