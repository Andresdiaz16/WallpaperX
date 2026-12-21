// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Layouts
import QtQuick.Templates as T
import WallpaperX
import WallpaperXStyle

// The monitors laid out as KScreen places them, as large as fit, each showing what it shows now under its name and
// that wallpaper's title; clicking one selects it on the client.
Item {
    id: root

    required property KScreenClient kscreen
    // Each screen's name in plain words, by connector.
    readonly property var screenNames: root.kscreen.screenNames
    // What each screen shows, by connector: { title, preview }; and whether that is the daemon's answer, so a
    // screen missing from it shows nothing set.
    required property var shown
    required property bool shownKnown

    // `template` with %1, %2... filled from `values` in one pass: chained arg() would also fill a
    // "%2" that a monitor's name brought in.
    function fill(template: string, values: list<string>): string {
        return template.replace(/%([1-9])/g, (marker, n) => n <= values.length ? values[n - 1] : marker);
    }
    function nameOf(output: string): string {
        return root.screenNames[output] ?? output;
    }

    readonly property var placed: kscreen.monitors.filter(m => m.selectable)
    // Replicas drawn with the monitor they copy. One whose source has no tile is listed with the rest.
    readonly property var mirrors: kscreen.monitors.filter(m => m.mirrorOf !== "" && m.enabled && m.connected
                                                           && placed.some(p => p.outputName === m.mirrorOf))
    // Attached monitors with no tile of their own; an empty connector is not a monitor.
    readonly property var unplaced: kscreen.monitors.filter(m => m.connected && !m.selectable
                                                            && !mirrors.some(r => r.outputName === m.outputName))

    // Where each tile goes, in logical coordinates, by connector name: { area, sharedWith }.
    // Placed monitors whose areas overlap split their combined box into strips, one each, so none
    // hides another; the rest keep their own. A replica takes a band along the bottom of its
    // source's area, so it sits with the picture it shows and covers nothing clickable.
    readonly property var tiles: {
        // More than a pixel each way, so fractional scaling's rounding between neighbours is not
        // taken for overlap.
        const overlaps = (a, b) => Math.min(a.x + a.width, b.x + b.width) - Math.max(a.x, b.x) > 1
            && Math.min(a.y + a.height, b.y + b.height) - Math.max(a.y, b.y) > 1;
        const union = (a, b) => {
            const left = Math.min(a.x, b.x), top = Math.min(a.y, b.y);
            return Qt.rect(left, top, Math.max(a.x + a.width, b.x + b.width) - left,
                           Math.max(a.y + a.height, b.y + b.height) - top);
        };
        // Merged until no two boxes overlap, since a merged box can reach a third monitor.
        let groups = placed.map(m => ({ members: [m], box: m.geometry }));
        for (let merged = true; merged; ) {
            merged = false;
            for (let i = 0; i < groups.length && !merged; ++i) {
                for (let j = i + 1; j < groups.length && !merged; ++j) {
                    if (overlaps(groups[i].box, groups[j].box)) {
                        groups[i] = { members: groups[i].members.concat(groups[j].members),
                                      box: union(groups[i].box, groups[j].box) };
                        groups.splice(j, 1);
                        merged = true;
                    }
                }
            }
        }
        const result = {};
        for (const g of groups) {
            const n = g.members.length;
            const across = g.box.width >= g.box.height;
            const names = g.members.map(m => m.outputName).sort();
            names.forEach((name, k) => {
                result[name] = {
                    area: across ? Qt.rect(g.box.x + k * g.box.width / n, g.box.y, g.box.width / n, g.box.height)
                                 : Qt.rect(g.box.x, g.box.y + k * g.box.height / n, g.box.width, g.box.height / n),
                    sharedWith: names.filter(other => other !== name)
                };
            });
        }
        for (const source of placed) {
            const copies = mirrors.filter(r => r.mirrorOf === source.outputName).map(r => r.outputName).sort();
            if (copies.length === 0)
                continue;
            const a = result[source.outputName].area;
            const band = a.height / 3;
            result[source.outputName].area = Qt.rect(a.x, a.y, a.width, a.height - band);
            copies.forEach((name, k) => {
                result[name] = {
                    area: Qt.rect(a.x + k * a.width / copies.length, a.y + a.height - band, a.width / copies.length, band),
                    sharedWith: []
                };
            });
        }
        return result;
    }

    // The desktop's bounding box in logical coordinates.
    readonly property rect bounds: {
        if (placed.length === 0)
            return Qt.rect(0, 0, 0, 0);
        let left = Infinity, top = Infinity, right = -Infinity, bottom = -Infinity;
        for (const m of placed) {
            left = Math.min(left, m.geometry.x);
            top = Math.min(top, m.geometry.y);
            right = Math.max(right, m.geometry.x + m.geometry.width);
            bottom = Math.max(bottom, m.geometry.y + m.geometry.height);
        }
        return Qt.rect(left, top, right - left, bottom - top);
    }

    readonly property real margin: 12
    // Each screen keeps this much clear on every side, so neighbours are twice it apart.
    readonly property real gap: 6
    // How far below its screen the chosen one's mark reaches: within the gap, short of a screen below or a mirror's
    // band.
    readonly property real markDrop: 2 * gap - 1
    readonly property real layoutScale: bounds.width > 0 && bounds.height > 0
        ? Math.min((width - 2 * margin) / bounds.width, (height - 2 * margin - markDrop - footer.height) / bounds.height)
        : 0
    readonly property real originX: (width - bounds.width * layoutScale) / 2
    readonly property real originY: (height - markDrop - footer.height - bounds.height * layoutScale) / 2

    Item {
        id: desk
        anchors.fill: parent
        visible: root.kscreen.state === KScreenClient.Ready && root.placed.length > 0

        Repeater {
            model: root.placed

            delegate: T.AbstractButton {
                id: tile

                required property monitor modelData
                readonly property string output: tile.modelData.outputName
                readonly property bool selected: tile.output === root.kscreen.selectedOutput
                // The fallback covers a delegate evaluated before `tiles` has caught up with `placed`.
                readonly property var placement: root.tiles[tile.output] ?? { area: tile.modelData.geometry, sharedWith: [] }
                readonly property var showing: root.shown[tile.output] ?? null
                readonly property url picture: tile.showing?.preview ?? ""
                readonly property string name: root.nameOf(tile.output)
                // Drawn beside others it overlaps, so it says so on itself.
                readonly property string sharedText: tile.placement.sharedWith.length > 0
                    ? qsTr("same area as %1").arg(tile.placement.sharedWith.map(output => root.nameOf(output)).join(", "))
                    : ""

                x: root.originX + (tile.placement.area.x - root.bounds.x) * root.layoutScale + root.gap
                y: root.originY + (tile.placement.area.y - root.bounds.y) * root.layoutScale + root.gap
                width: Math.max(tile.placement.area.width * root.layoutScale - 2 * root.gap, 1)
                height: Math.max(tile.placement.area.height * root.layoutScale - 2 * root.gap, 1)
                // The chosen screen bright, the others dimmed, less so under the pointer or the keyboard's focus.
                opacity: tile.selected ? 1 : tile.hovered || tile.visualFocus ? 0.9 : 0.5
                hoverEnabled: true
                onClicked: root.kscreen.select(tile.output)

                Behavior on opacity {
                    NumberAnimation {
                        duration: 180
                        easing.type: Easing.OutCubic
                    }
                }

                Accessible.role: Accessible.RadioButton
                Accessible.name: tile.name
                Accessible.description: [tile.showing?.title ?? "", tile.sharedText].filter(part => part !== "").join(" · ")
                Accessible.checked: tile.selected
                // The role offers Toggle as well as the button's Press, which already clicks.
                Accessible.onToggleAction: tile.click()

                // The connector too, for whoever needs to match it with the system's settings.
                ToolTip.visible: tile.hovered || tile.visualFocus
                ToolTip.text: {
                    const m = tile.modelData;
                    let parts = [tile.name];
                    if (tile.name !== m.outputName)
                        parts.push(m.outputName);
                    parts.push(m.pixelSize.width + "×" + m.pixelSize.height);
                    if (m.rotation !== 0)
                        parts.push(qsTr("rotated %1°").arg(m.rotation));
                    if (m.primary)
                        parts.push(qsTr("primary"));
                    if (tile.sharedText !== "")
                        parts.push(tile.sharedText);
                    return parts.join(" · ");
                }

                HoverHandler {
                    cursorShape: Qt.PointingHandCursor
                }

                RectangularShadow {
                    anchors.fill: parent
                    offset.y: 18
                    blur: 40
                    radius: Theme.screenRadius
                    color: Theme.screenShadow
                }
                // Under the picture, and in its place while there is none.
                Rectangle {
                    anchors.fill: parent
                    radius: Theme.screenRadius
                    color: Theme.field

                    FocusRing {
                        shown: tile.visualFocus
                    }
                }
                // A fixed size, so resizing the window does not decode it again, large enough for the stage of a
                // window 2400 high. Drawn through the rounded mask below; itself, square-cornered, where effects
                // cannot be drawn (Qt's software renderer).
                Image {
                    id: picture

                    anchors.fill: parent
                    visible: tile.GraphicsInfo.api === GraphicsInfo.Software
                    asynchronous: true
                    fillMode: Image.PreserveAspectCrop
                    sourceSize: Qt.size(960, 540)
                    source: tile.picture
                }
                MultiEffect {
                    anchors.fill: parent
                    visible: !picture.visible
                    source: picture
                    maskEnabled: true
                    maskSource: corners
                    // An edge as smooth as the mask's own.
                    maskThresholdMin: 0.5
                    maskSpreadAtMin: 1
                }
                Rectangle {
                    id: corners

                    anchors.fill: parent
                    visible: false
                    layer.enabled: true
                    radius: Theme.screenRadius
                }
                // The words' ground: a fade over the lower part of the picture. Rounded as the screen; its top
                // corners are clear.
                Rectangle {
                    anchors.bottom: parent.bottom
                    width: parent.width
                    height: parent.height * 0.56
                    radius: Theme.screenRadius
                    gradient: Gradient {
                        GradientStop {
                            position: 0
                            color: "transparent"
                        }
                        GradientStop {
                            position: 1
                            color: Theme.screenFade
                        }
                    }
                }
                Rectangle {
                    anchors.fill: parent
                    radius: Theme.screenRadius
                    color: "transparent"
                    border.color: Theme.screenEdge
                }
                // The name always, cut by the screen where it is too small for it; the lines under it only where they
                // fit, the title dropped before the overlap, which corrects the drawing. The screen itself does not
                // clip, or its shadow and mark would go too.
                ColumnLayout {
                    id: words

                    readonly property real inset: Math.min(12, tile.width * 0.1)
                    // The height the name takes with the inset above and below it, and the overlap's line if any.
                    readonly property real nameRoom: nameLabel.implicitHeight + 2 * words.inset
                    readonly property real sharedRoom: sharedLabel.text !== "" ? sharedLabel.implicitHeight : 0

                    x: words.inset
                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: Math.max(2, Math.min(10, (tile.height - nameLabel.implicitHeight) / 2))
                    width: tile.width - 2 * words.inset
                    height: Math.min(implicitHeight, tile.height - 2)
                    clip: true
                    spacing: 1

                    Label {
                        id: nameLabel

                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        font.pixelSize: Theme.smallSize
                        font.weight: Font.DemiBold
                        color: Theme.onPicture
                        text: tile.name
                    }
                    Label {
                        id: titleLabel

                        Layout.fillWidth: true
                        visible: text !== "" && tile.height >= words.nameRoom + words.sharedRoom + titleLabel.implicitHeight
                        elide: Text.ElideRight
                        font.pixelSize: Theme.noteSize
                        color: Theme.onPictureSecondary
                        text: tile.showing?.title ?? (root.shownKnown ? qsTr("Not set by WallpaperX") : "")
                    }
                    Label {
                        id: sharedLabel

                        Layout.fillWidth: true
                        visible: text !== "" && tile.height >= words.nameRoom + implicitHeight
                        elide: Text.ElideRight
                        font.pixelSize: Theme.noteSize
                        color: Theme.onPictureSecondary
                        text: tile.sharedText
                    }
                }
                AccentMark {
                    visible: tile.selected
                    x: tile.width * 0.3
                    y: tile.height + root.markDrop - height
                    width: tile.width * 0.4
                    height: 3
                }
            }
        }

        // No MouseArea: a replica cannot be selected, and nothing selectable lies beneath it.
        Repeater {
            model: root.mirrors

            delegate: Rectangle {
                id: copy

                required property monitor modelData
                readonly property var placement: root.tiles[copy.modelData.outputName]
                    ?? { area: Qt.rect(0, 0, 0, 0), sharedWith: [] }

                x: root.originX + (copy.placement.area.x - root.bounds.x) * root.layoutScale + root.gap
                y: root.originY + (copy.placement.area.y - root.bounds.y) * root.layoutScale + root.gap
                width: Math.max(copy.placement.area.width * root.layoutScale - 2 * root.gap, 1)
                height: Math.max(copy.placement.area.height * root.layoutScale - 2 * root.gap, 1)
                radius: Theme.screenRadius
                clip: true
                color: Theme.ground
                border.width: 1
                border.color: Theme.screenEdge

                Accessible.role: Accessible.StaticText
                Accessible.name: root.fill(qsTr("%1, mirrors %2"),
                                           [root.nameOf(copy.modelData.outputName), root.nameOf(copy.modelData.mirrorOf)])

                // Each line only where it fits inside the band's edge with those above it, so none in the lowest.
                ColumnLayout {
                    id: copyWords

                    readonly property real room: copy.height - 2 * copy.border.width

                    anchors.centerIn: parent
                    width: parent.width - 8
                    spacing: 0

                    Label {
                        id: copyName

                        Layout.fillWidth: true
                        visible: copyWords.room >= copyName.implicitHeight
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        font.pixelSize: Theme.noteSize
                        color: Theme.secondaryText
                        text: root.nameOf(copy.modelData.outputName)
                    }
                    Label {
                        Layout.fillWidth: true
                        visible: copyWords.room >= copyName.implicitHeight + implicitHeight
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        font.pixelSize: Theme.captionSize
                        color: Theme.mutedText
                        text: qsTr("mirrors %1").arg(root.nameOf(copy.modelData.mirrorOf))
                    }
                }
            }
        }
    }

    Caption {
        id: footer
        anchors.bottom: parent.bottom
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(implicitWidth, parent.width)
        elide: Text.ElideRight
        visible: root.kscreen.state === KScreenClient.Ready && root.unplaced.length > 0
        height: visible ? implicitHeight : 0
        text: qsTr("Not showing a desktop: %1").arg(root.unplaced.map(
            m => m.mirrorOf === "" ? root.nameOf(m.outputName)
                                   : root.fill(qsTr("%1 (mirrors %2)"), [root.nameOf(m.outputName), root.nameOf(m.mirrorOf)])).join(", "))
    }

    ColumnLayout {
        anchors.centerIn: parent
        visible: !desk.visible
        spacing: 10

        BusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            visible: root.kscreen.state === KScreenClient.Loading
            running: visible
        }
        Label {
            Layout.alignment: Qt.AlignHCenter
            Layout.maximumWidth: root.width - 2 * root.margin
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignHCenter
            color: Theme.secondaryText
            text: {
                switch (root.kscreen.state) {
                case KScreenClient.Loading:
                    return qsTr("Looking for monitors…");
                case KScreenClient.Unavailable:
                    return qsTr("Monitors could not be listed. %1").arg(root.kscreen.unavailableReason);
                default:
                    return qsTr("KScreen reports no monitor showing a desktop.");
                }
            }
        }
        Button {
            Layout.alignment: Qt.AlignHCenter
            visible: root.kscreen.state !== KScreenClient.Loading
            text: qsTr("Try again")
            onClicked: root.kscreen.refresh()
        }
    }
}
