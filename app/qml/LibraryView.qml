// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Templates as T
import QtQml.Models
import WallpaperX
import WallpaperXStyle

// One page, scrolled as a whole: `stage` at its top, then a tab for each kind of wallpaper and one for the favourites,
// the order, a search by title, Import and Settings, then the wallpapers in that order. The tabs stay at the top of the view once the stage has scrolled away. The
// empty parts of both move the window, whose top the view reaches. A click on a wallpaper asks for it to be opened, and
// a double click for what that opened to be set.
Item {
    id: root

    required property LibraryManager library
    // Its wallpapers in order, and which are favourites.
    required property LibraryShelf shelf
    required property Importer importer
    // The names of the screens showing each wallpaper, by its folder.
    required property var showingOn
    // The wallpaper open beside the library, by folder; empty for none.
    required property string openPath
    // Drawn across the top of the page, `stageHeight` high.
    property Component stage: null
    property real stageHeight: 0
    // What the scroll bar keeps clear of: how far the window's own resize edges reach into the view at its top and its
    // bottom, and the panel's edge at its right.
    property real windowEdge: 0
    property real rightEdge: 0
    // As WindowHandle takes it. The page does not scroll by that press either.
    property bool edgeHeld: false

    signal opened(string filePath)
    // The second click of a double click, on whatever the first opened and the library now has selected.
    signal setRequested
    signal importRequested
    signal settingsRequested

    // How far the page is scrolled, and how much of the stage has gone out of the view by it, from none to all of it.
    readonly property real pageScrolled: grid.headerItem ? Math.max(0, grid.contentY - grid.headerItem.y) : 0
    readonly property real stageScrolled: Math.min(root.stageHeight, root.pageScrolled)
    // Room above the first row of wallpapers, under the tabs.
    readonly property real gridTop: 24
    // The narrowest that keeps the order as its icon, the search, Import and Settings whole, and some of the tabs, an import
    // running included.
    readonly property real leastWidth: 2 * bar.margin + bar.leastTabs + bar.sortGap + bar.sortIcon + bar.searchGap
        + bar.leastSearch + actions.implicitWidth
    // The lowest under the stage, that narrow, that keeps the tabs and one whole row of wallpapers.
    readonly property real leastHeight: tabs.height + root.gridTop + grid.tileHeightIn(root.leastWidth)

    // "all", "favourite", or the type the tab shows.
    property string kind: "all"
    property string search: ""

    readonly property bool listing: library.state === LibraryManager.Ready && library.wallpapers.length > 0
    readonly property var kinds: [
        { kind: "all", text: qsTr("All") },
        { kind: "scene", text: qsTr("Scenes") },
        { kind: "video", text: qsTr("Videos") },
        { kind: "static", text: qsTr("Pictures") },
        { kind: "favourite", text: qsTr("Favourites") }
    ]
    // The favourites' paths, each true.
    readonly property var favoured: {
        const favoured = {};
        for (const path of root.shelf.favourites)
            favoured[path] = true;
        return favoured;
    }
    // The library's wallpapers: how many of each kind, and their paths, each true.
    readonly property var listed: {
        const counts = { all: 0 };
        const paths = {};
        for (const wallpaper of root.library.wallpapers) {
            counts.all += 1;
            counts[wallpaper.type] = (counts[wallpaper.type] ?? 0) + 1;
            paths[wallpaper.filePath] = true;
        }
        return { counts: counts, paths: paths };
    }
    // The shelf keeps those gone from the library too.
    readonly property int favouriteCount: root.shelf.favourites.filter(path => root.listed.paths[path] === true).length

    function matches(wallpaper): bool {
        const needle = root.search.trim().toLowerCase();
        return (root.kind === "all" || wallpaper.type === root.kind
                || root.kind === "favourite" && root.favoured[wallpaper.filePath] === true)
            && (needle === "" || wallpaper.displayTitle.toLowerCase().includes(needle));
    }

    // Every row put in or out of the shown group. The model keeps its rows, so the grid keeps its place.
    function refilter() {
        const rows = shownModel.items;
        for (let i = 0; i < rows.count; ++i) {
            const row = rows.get(i);
            row.inMatching = root.matches(row.model.modelData);
        }
    }
    // Rows are only put in: one unmarked among the favourites stays until the next refilter(), or the next one would come
    // under the pointer, and a second click unmark that.
    function addFavoured() {
        const rows = shownModel.items;
        for (let i = 0; i < rows.count; ++i) {
            const row = rows.get(i);
            if (root.matches(row.model.modelData))
                row.inMatching = true;
        }
    }

    onKindChanged: refilter()
    onSearchChanged: refilter()
    onFavouredChanged: {
        if (root.kind === "favourite")
            root.addFavoured();
    }

    // Rows that came or changed are judged again. Not on the library's own wallpapersChanged: QML hears that before the
    // shelf does, whichever connected first, and the rows are still the old ones.
    Connections {
        target: root.shelf
        function onWallpapersTaken() { root.refilter(); }
    }

    DelegateModel {
        id: shownModel

        model: root.shelf.model
        groups: DelegateModelGroup {
            id: matching
            name: "matching"
            includeByDefault: true
        }
        filterOnGroup: "matching"
        delegate: tileComponent
    }

    // The page's height never changes while it scrolls: the stage and the room for the tabs are the header, and the
    // tabs themselves are drawn over the view, where they stop at its top.
    GridView {
        id: grid

        // Tiles at least this wide, as many to a row as fit between the margins, each cell a tile and the gap
        // after it. Whole pixels, so the view's own count of what fits comes out the same.
        readonly property real minimumTile: 190
        readonly property real gapX: 18
        readonly property real gapY: 28
        readonly property real room: width - leftMargin - rightMargin
        readonly property int columns: columnsIn(width)
        readonly property real tileWidth: tileWidthIn(width)
        readonly property real pictureHeight: pictureHeightIn(width)
        // Under each picture: its title, then what it is, each this far below what is above it.
        readonly property real titleGap: 10
        readonly property real captionGap: 4
        // A tile with its words, the cell without the gaps after it.
        readonly property real tileHeight: tileHeightIn(width)

        // The same in a view `across` wide.
        function columnsIn(across: real): int {
            return Math.max(1, Math.floor((across - leftMargin - rightMargin) / (minimumTile + gapX)));
        }
        function tileWidthIn(across: real): real {
            return Math.floor((across - leftMargin - rightMargin) / columnsIn(across)) - gapX;
        }
        function pictureHeightIn(across: real): real {
            return tileWidthIn(across) * 9 / 16;
        }
        function tileHeightIn(across: real): real {
            return pictureHeightIn(across) + titleGap + Math.ceil(titleMetrics.height) + captionGap
                + Math.ceil(captionMetrics.height);
        }

        // The tiles' words are drawn in these too.
        FontMetrics {
            id: titleMetrics

            font.family: Theme.bodyFamily
            font.pixelSize: Theme.smallSize
            font.weight: Font.Medium
        }
        FontMetrics {
            id: captionMetrics

            font.family: Theme.monoFamily
            font.pixelSize: Theme.tinySize
        }

        // Where the page is, as last scrolled: with the stage in view { stage }, how much of it is scrolled away; past it
        // { first, over }, the first wallpaper of the row at the top, under the tabs, and how far that row's top is above
        // the tabs' bottom, negative below it. The page is put back there after every change of the view's shape, so a
        // stage in view grows in view rather than out of it, the wallpapers in view stay in view in rows of another
        // length, and a view made smaller, then as large again, is where it was.
        property var place: ({ stage: 0 })
        // The shape the place was put back in last. In another one, the scrolling is the view's own, to fit it.
        property string placedIn: ""
        readonly property string shape: grid.shapeNow()

        // The bindings may not have followed yet when the view scrolls itself to fit a new size.
        function shapeNow(): string {
            return [grid.width, grid.height, grid.cellWidth, grid.cellHeight, grid.headerItem?.height ?? 0].join();
        }
        function notePlace() {
            if (grid.headerItem === null || grid.shapeNow() !== grid.placedIn)
                return;
            const into = grid.contentY - grid.originY;
            if (into < root.stageHeight) {
                grid.place = { stage: Math.max(0, into) };
                return;
            }
            const down = into + tabs.height - grid.headerItem.height;
            const row = Math.max(0, Math.round(down / grid.cellHeight));
            grid.place = { first: row * grid.columns, over: down - row * grid.cellHeight };
        }
        function putBack() {
            if (grid.headerItem === null)
                return;
            // Otherwise the view lays itself out anew only as it is next drawn. The header may still be moved later than
            // that, so the page's top is read as originY.
            grid.forceLayout();
            const into = grid.place.first === undefined
                ? Math.min(grid.place.stage, root.stageHeight)
                : grid.headerItem.height - tabs.height + Math.floor(grid.place.first / grid.columns) * grid.cellHeight
                  + Math.min(grid.place.over, grid.cellHeight / 2);
            const top = grid.originY - grid.topMargin;
            const bottom = Math.max(top, grid.originY + grid.contentHeight + grid.bottomMargin - grid.height);
            grid.contentY = Math.max(top, Math.min(bottom, grid.originY + into));
            grid.placedIn = grid.shapeNow();
        }
        // The same place is another wallpaper's once some have come or gone above it.
        function followRows() {
            grid.forceLayout();
            grid.notePlace();
        }

        onShapeChanged: Qt.callLater(grid.putBack)
        onContentYChanged: grid.notePlace()
        onCountChanged: Qt.callLater(grid.followRows)

        anchors.fill: parent
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        leftMargin: 24
        rightMargin: 24 - gapX
        bottomMargin: 32 - gapY
        cellWidth: tileWidth + gapX
        cellHeight: tileHeight + gapY
        model: shownModel

        component PageHead: Item {
            // Its empty part is pressed, to move the window by.
            property bool held
        }
        // The page would otherwise take that drag, or one of the window's edge, and scroll.
        interactive: !root.edgeHeld && !(grid.headerItem as PageHead)?.held
        header: PageHead {
            id: head

            held: stageHandle.pressed
            width: grid.room
            // With what is said instead of the wallpapers, so the page scrolls to all of it.
            height: root.stageHeight + tabs.height + (root.listing ? root.gridTop : empty.visible ? empty.implicitHeight : 0)

            // Across the whole view, its margins included.
            Item {
                x: grid.contentX - head.x
                width: grid.width
                height: root.stageHeight

                WindowHandle {
                    id: stageHandle

                    anchors.fill: parent
                    edgeHeld: root.edgeHeld
                }
                Loader {
                    anchors.fill: parent
                    sourceComponent: root.stage
                }
            }
        }

        ScrollBar.vertical: ScrollBar {
            parent: root
            z: 3
            anchors {
                top: parent.top
                topMargin: root.windowEdge
                right: parent.right
                rightMargin: root.rightEdge
                bottom: parent.bottom
                bottomMargin: root.windowEdge
            }
        }
    }

    // What is there instead of wallpapers, under the stage and the tabs.
    Item {
        id: instead

        y: root.stageHeight + tabs.height - root.stageScrolled
        width: root.width
        height: Math.max(0, root.height - y)
        clip: true

        // While the library is read: a still, faint tile in each place in view where one will be, so nothing moves when
        // they come. What is awaited is said in the row of the tabs.
        Repeater {
            model: root.library.state === LibraryManager.Loading
                ? grid.columns * Math.ceil(Math.max(0, instead.height - root.gridTop) / grid.cellHeight) : 0

            delegate: Item {
                id: place

                required property int index

                x: grid.leftMargin + (place.index % grid.columns) * grid.cellWidth
                y: root.gridTop + Math.floor(place.index / grid.columns) * grid.cellHeight
                width: grid.tileWidth
                height: grid.tileHeight

                Rectangle {
                    id: placePicture

                    width: parent.width
                    height: grid.pictureHeight
                    color: Theme.field
                }
                // Its title's line and its caption's, each in the middle of where the words will be.
                Rectangle {
                    y: placePicture.height + grid.titleGap + (Math.ceil(titleMetrics.height) - height) / 2
                    width: parent.width * 0.6
                    height: 10
                    radius: 2
                    color: Theme.field
                }
                Rectangle {
                    y: parent.height - (Math.ceil(captionMetrics.height) + height) / 2
                    width: parent.width * 0.35
                    height: 7
                    radius: 2
                    color: Theme.field
                }
            }
        }

        Label {
            anchors.centerIn: parent
            width: Math.min(implicitWidth, root.width - 48)
            visible: root.listing && matching.count === 0
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignHCenter
            font.family: Theme.headingFamily
            font.weight: Font.DemiBold
            font.pixelSize: Theme.subheadingSize
            color: Theme.mutedText
            text: root.kind === "favourite" && root.favouriteCount === 0
                  ? qsTr("No favourites yet. Mark one with its heart.") : qsTr("Nothing matches.")
        }

        ColumnLayout {
            id: empty

            // In the middle of the room there is. With too little, scrolled with the page, on past the stage.
            y: root.stageScrolled - root.pageScrolled
            width: parent.width
            height: Math.max(parent.height, implicitHeight)
            visible: !root.listing && root.library.state !== LibraryManager.Loading
            spacing: 12

            readonly property real widest: Math.min(520, root.width - 48)

            Item { Layout.fillHeight: true }
            Label {
                Layout.alignment: Qt.AlignHCenter
                Layout.maximumWidth: empty.widest
                visible: root.library.state === LibraryManager.Ready
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                font.family: Theme.headingFamily
                font.weight: Font.DemiBold
                font.pixelSize: Theme.titleSize
                text: qsTr("No wallpapers yet")
            }
            Label {
                Layout.alignment: Qt.AlignHCenter
                Layout.maximumWidth: empty.widest
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                lineHeight: 1.2
                color: Theme.mutedText
                text: root.library.state === LibraryManager.Unavailable
                    ? qsTr("Wallpapers could not be listed. %1").arg(root.library.unavailableReason)
                    : qsTr("Wallpapers you subscribe to in Wallpaper Engine on Steam show up here by themselves. You can also import a video, a picture, a Wallpaper Engine wallpaper or a .wpx file, or drop it on this window.")
            }
            // Side by side, or one over the other, as wide, where that is too wide.
            GridLayout {
                Layout.alignment: Qt.AlignHCenter
                Layout.fillWidth: false
                Layout.maximumWidth: empty.widest
                Layout.topMargin: 6
                visible: root.library.state === LibraryManager.Ready
                columns: importButton.implicitWidth + columnSpacing + openButton.implicitWidth <= empty.widest ? 2 : 1
                columnSpacing: 10
                rowSpacing: 10

                Button {
                    id: importButton

                    Layout.fillWidth: true
                    large: true
                    highlighted: true
                    palette.accent: Theme.logoRed
                    text: qsTr("Import a wallpaper")
                    onClicked: root.importRequested()
                }
                Button {
                    id: openButton

                    Layout.fillWidth: true
                    large: true
                    text: qsTr("Open the library folder")
                    onClicked: root.importer.openWallpapersFolder()
                }
            }
            Label {
                Layout.alignment: Qt.AlignHCenter
                Layout.maximumWidth: empty.widest
                Layout.topMargin: 6
                visible: root.library.state === LibraryManager.Ready
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                font.pixelSize: Theme.noteSize
                color: Theme.mutedText
                text: qsTr("A .wpx put in %1 is imported by itself.").arg(root.importer.dropDirectory)
            }
            Item { Layout.fillHeight: true }
        }
    }

    // Under the stage while it shows, then at the top of the view. The tabs and the search while there are wallpapers
    // to show, Import and Settings always.
    Rectangle {
        id: tabs

        z: 1
        y: root.stageHeight - root.stageScrolled
        width: root.width
        height: Theme.tabRowHeight + 1
        color: Theme.ground

        // Also over the wallpapers scrolled under it, so none of them takes a press, the pointer or its shape from here.
        WindowHandle {
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            edgeHeld: root.edgeHeld
        }

        // Where the tabs will be.
        Caption {
            x: 24
            height: Theme.tabRowHeight
            width: Math.min(implicitWidth, parent.width - 2 * x - actions.width)
            visible: root.library.state === LibraryManager.Loading
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
            text: qsTr("Looking for wallpapers…")
        }
        // As the view narrows the search gives way first, down to its least; then the room beside the tabs' words; then
        // the order shrinks to its icon; then the tabs scroll sideways in what is left. Import and Settings never give
        // way. While searched in, or for something, the search grows to its left: over the order, which shrinks to its icon,
        // then over the gap after the tabs. Nothing else moves, and no tab goes out of view.
        RowLayout {
            id: bar

            readonly property real margin: 18
            readonly property real roomiestTab: 16
            readonly property real tightestTab: 6
            readonly property real widestSearch: 200
            readonly property real widestGrown: 320
            // Its placeholder in full.
            readonly property real leastSearch: Math.ceil(searchWord.advanceWidth) + 1 + searchField.leftPadding + searchField.rightPadding
            readonly property real searchGap: 10
            readonly property real leastTabs: 48
            readonly property real sortGap: 10
            readonly property real sortIcon: 34

            // For the tabs, the order and the search together.
            readonly property real shared: bar.width - bar.sortGap - bar.searchGap - actions.implicitWidth
                - (busyMark.visible ? busyMark.room : 0)
            readonly property real restingSort: bar.shared - bar.leastSearch - bar.tabsWidth(bar.tightestTab)
                >= sortBox.wholeWidth ? sortBox.wholeWidth : bar.sortIcon
            // For the tabs and the search, that not grown.
            readonly property real room: bar.shared - bar.restingSort
            readonly property real tabWords: {
                let words = 0;
                for (let i = 0; i < tabItems.count; ++i)
                    words += (tabItems.itemAt(i) as T.Button)?.implicitContentWidth ?? 0;
                return words;
            }
            // Of all the tabs, with `beside` on either side of each one's words.
            function tabsWidth(beside: real): real {
                return bar.tabWords + 2 * beside * root.kinds.length;
            }
            // On either side of each tab's words.
            readonly property real tabRoom: Math.max(bar.tightestTab, Math.min(bar.roomiestTab,
                Math.floor((bar.room - bar.leastSearch - bar.tabsWidth(0)) / (2 * root.kinds.length))))
            readonly property real restingSearch: Math.max(bar.leastSearch, Math.min(bar.widestSearch,
                bar.room - bar.tabsWidth(bar.roomiestTab)))

            // How far the search has grown, from 0 to 1, and by how many pixels that is.
            property real growth: 0
            readonly property real fromSort: bar.restingSort - bar.sortIcon
            readonly property real fromGap: Math.max(0, Math.floor(bar.room - bar.restingSearch - bar.tabsWidth(bar.tabRoom)))
            readonly property real grownBy: Math.round(bar.growth * Math.max(0, Math.min(bar.widestGrown - bar.restingSearch,
                bar.fromSort + bar.fromGap)))

            NumberAnimation {
                id: growing

                target: bar
                property: "growth"
                duration: 150
                easing.type: Easing.OutCubic
                // The order moves with the search's edge, so it waits while that is pressed, or its list open.
                paused: growing.running && (sortBox.pressed || sortBox.popup.visible)
            }

            x: bar.margin
            width: parent.width - 2 * bar.margin
            height: Theme.tabRowHeight
            spacing: 0

            Flickable {
                id: tabStrip

                function reveal(tab: Item) {
                    if (tab === null)
                        return;
                    const toItsEnd = Math.max(tabStrip.contentX, tab.x + tab.width - tabStrip.width);
                    tabStrip.contentX = Math.max(0, Math.min(tab.x, toItsEnd, tabStrip.contentWidth - tabStrip.width));
                }

                Layout.fillWidth: true
                Layout.fillHeight: true
                contentWidth: tabRow.implicitWidth
                flickableDirection: Flickable.HorizontalFlick
                boundsBehavior: Flickable.StopAtBounds
                interactive: tabStrip.contentWidth > tabStrip.width
                clip: tabStrip.interactive
                onWidthChanged: tabStrip.reveal(tabItems.itemAt(root.kinds.findIndex(kind => kind.kind === root.kind)))

                Row {
                    id: tabRow

                    height: tabStrip.height

                    Repeater {
                        id: tabItems

                        model: root.kinds

                        delegate: T.Button {
                            id: tab

                            required property var modelData
                            readonly property bool active: root.kind === tab.modelData.kind
                            readonly property int count: tab.modelData.kind === "favourite" ? root.favouriteCount
                                : root.listed.counts[tab.modelData.kind] ?? 0

                            height: tabRow.height
                            visible: root.listing
                            implicitWidth: implicitContentWidth + leftPadding + rightPadding
                            leftPadding: bar.tabRoom
                            rightPadding: bar.tabRoom
                            hoverEnabled: true
                            checkable: true
                            autoExclusive: true
                            checked: tab.active
                            text: tab.modelData.text
                            onClicked: {
                                root.kind = tab.modelData.kind;
                                tabStrip.reveal(tab);
                            }
                            onVisualFocusChanged: {
                                if (tab.visualFocus)
                                    tabStrip.reveal(tab);
                            }
                            // At the window's top it reaches past that, as WindowButtons' do; under the stage it does not,
                            // where that would be the stage's empty part.
                            containmentMask: Item {
                                readonly property int past: tabs.y > 0 ? 0 : Qt.styleHints.startDragDistance

                                y: -past
                                width: tab.width
                                height: tab.height + past
                            }

                            Accessible.name: qsTr("%1, %2").arg(tab.text).arg(tab.count)

                            contentItem: RowLayout {
                                spacing: 8

                                Label {
                                    font.pixelSize: Theme.bodySize
                                    font.weight: Font.Medium
                                    color: tab.active || tab.hovered ? Theme.text : Theme.mutedText
                                    text: tab.text
                                }
                                Label {
                                    font.family: Theme.monoFamily
                                    font.pixelSize: Theme.captionSize
                                    color: Theme.mutedText
                                    text: tab.count
                                }
                            }
                            background: Item {
                                AccentMark {
                                    readonly property real beside: bar.tabRoom - 4

                                    visible: tab.active
                                    x: beside
                                    width: parent.width - 2 * beside
                                    y: parent.height - height
                                }
                                FocusRing {
                                    shown: tab.visualFocus
                                }
                            }
                        }
                    }
                }
            }
            ComboBox {
                id: sortBox

                readonly property real shownWidth: bar.restingSort - Math.min(bar.fromSort, bar.grownBy)

                glyph: "sort"
                glyphOnly: sortBox.shownWidth < sortBox.wholeWidth

                Layout.leftMargin: bar.sortGap
                Layout.preferredWidth: sortBox.shownWidth
                Layout.preferredHeight: Math.max(34, sortBox.implicitHeight)
                // Puts the icon in the middle once there is only that.
                leftPadding: (bar.sortIcon - sortBox.glyphSize) / 2
                visible: root.listing
                textRole: "text"
                valueRole: "order"
                readonly property var orders: [
                    { order: LibraryShelf.Name, text: qsTr("Name") },
                    { order: LibraryShelf.RecentlyAdded, text: qsTr("Recently added") },
                    { order: LibraryShelf.RecentlySet, text: qsTr("Recently set") },
                    { order: LibraryShelf.Kind, text: qsTr("Kind") }
                ]
                model: sortBox.orders
                currentIndex: sortBox.orders.findIndex(entry => entry.order === root.shelf.order)
                onActivated: index => root.shelf.order = sortBox.orders[index].order
                Accessible.name: qsTr("Sort by %1").arg(sortBox.displayText)
                T.ToolTip.visible: sortBox.glyphOnly && sortBox.hovered && !sortBox.popup.visible
                T.ToolTip.text: qsTr("Sort by %1").arg(sortBox.displayText)
                // Wider than the box where that is only its icon: every entry on one line, even as the chosen one is drawn.
                popup.width: Math.max(sortBox.width, sortBox.widestEntry(measureChosen) + 2 * sortBox.entryPadding
                    + sortBox.popup.leftPadding + sortBox.popup.rightPadding)

                // In the weight the style gives the chosen entry.
                FontMetrics {
                    id: measureChosen

                    font.family: sortBox.font.family
                    font.pixelSize: sortBox.font.pixelSize
                    font.weight: Font.DemiBold
                }
            }
            TextField {
                id: searchField

                readonly property bool inUse: searchField.activeFocus || searchField.length > 0

                onInUseChanged: {
                    growing.to = searchField.inUse ? 1 : 0;
                    growing.restart();
                }

                Layout.leftMargin: bar.searchGap
                Layout.preferredWidth: bar.restingSearch + bar.grownBy
                Layout.preferredHeight: Math.max(34, searchField.implicitHeight)
                visible: root.listing
                // Room for the magnifier, which takes no press: a click there still reaches the field.
                leftPadding: 32
                // Room for the button that clears it, kept while that is hidden, so nothing moves when it shows.
                rightPadding: clearButton.width
                placeholderText: qsTr("Search")
                Accessible.name: qsTr("Search wallpapers")
                onTextChanged: root.search = searchField.text
                Keys.onEscapePressed: {
                    if (searchField.length > 0)
                        searchField.clear();
                    else
                        searchField.focus = false;
                }

                IconButton {
                    id: clearButton

                    anchors.right: parent.right
                    width: 28
                    height: parent.height
                    visible: searchField.length > 0
                    // By the keyboard it is Escape's.
                    focusPolicy: Qt.NoFocus
                    glyph: "close"
                    glyphSize: 14
                    text: qsTr("Clear search")
                    onClicked: {
                        searchField.clear();
                        searchField.forceActiveFocus();
                    }

                    // Not the field's, which is for text.
                    HoverHandler {
                        cursorShape: Qt.ArrowCursor
                    }
                }
                TextMetrics {
                    id: searchWord

                    font: searchField.font
                    text: searchField.placeholderText
                }
                Glyph {
                    x: 10
                    anchors.verticalCenter: parent.verticalCenter
                    implicitWidth: 14
                    implicitHeight: 14
                    kind: "search"
                    color: Theme.mutedText
                }
            }
            BusyIndicator {
                id: busyMark

                readonly property real room: 32

                Layout.leftMargin: 10
                Layout.preferredWidth: busyMark.room - 10
                Layout.preferredHeight: 22
                visible: root.importer.busy
                running: visible
            }
            Row {
                id: actions

                leftPadding: 10
                spacing: 2

                IconButton {
                    glyph: "plus"
                    text: qsTr("Import wallpapers")
                    onClicked: root.importRequested()
                }
                IconButton {
                    glyph: "gear"
                    text: qsTr("Settings")
                    onClicked: root.settingsRequested()
                }
            }
        }
        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width
            height: 1
            color: Qt.rgba(1, 1, 1, 0.06)
        }
    }

    ViewWheel {
        anchors.fill: parent
        z: 2
        view: grid
    }

    Component {
        id: tileComponent

        Item {
            id: tile

            required property wallpaper modelData
            readonly property var onScreens: root.showingOn[tile.modelData.filePath] ?? []
            readonly property bool open: root.openPath === tile.modelData.filePath
            readonly property bool favourite: root.favoured[tile.modelData.filePath] === true

            // The tile as drawn: the gaps after it are no tile's, so a click there opens nothing.
            width: grid.tileWidth
            height: grid.tileHeight

            Accessible.role: Accessible.Button
            // In one pass: chained arg() would fill a "%2" inside the file name too.
            Accessible.name: tile.modelData.usable
                ? tile.modelData.displayTitle
                : qsTr("%1, cannot be used: %2").replace(/%[12]/g, p => p === "%1" ? tile.modelData.displayTitle
                                                                                    : tile.modelData.problem)
            Accessible.onPressAction: root.opened(tile.modelData.filePath)

            HoverHandler {
                id: hover
            }

            ColumnLayout {
                width: grid.tileWidth
                spacing: 0

                Item {
                    Layout.fillWidth: true
                    Layout.preferredHeight: grid.pictureHeight

                    // Picked: the accent around it, a little apart.
                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: -4
                        visible: tile.open
                        radius: 6
                        color: "transparent"
                        border.width: 1
                        border.color: tile.palette.accent
                    }
                    Rectangle {
                        anchors.fill: parent
                        clip: true
                        color: Theme.field

                        // Moving only under the pointer.
                        PreviewPicture {
                            id: preview

                            anchors.fill: parent
                            // One WallpaperX cannot show is faded, its picture too where it has one.
                            opacity: tile.modelData.usable ? 1 : 0.35
                            source: tile.modelData.previewSource
                            readSize: Theme.tilePictureSize
                            playing: hover.hovered
                        }
                        Label {
                            anchors.centerIn: parent
                            visible: tile.modelData.usable && (preview.status === Image.Error || preview.status === Image.Null)
                            font.pixelSize: Theme.noteSize
                            color: Theme.mutedText
                            text: qsTr("No preview")
                        }
                        // Which screens show it now.
                        Caption {
                            anchors.top: parent.top
                            anchors.right: parent.right
                            anchors.margins: 6
                            // Clear of the heart in the other corner.
                            width: Math.min(implicitWidth, parent.width - heart.x - heart.width - 12)
                            visible: tile.onScreens.length > 0
                            elide: Text.ElideRight
                            leftPadding: 20
                            rightPadding: 6
                            topPadding: 3
                            bottomPadding: 3
                            font.pixelSize: Theme.tinySize
                            color: tile.palette.accent
                            background: Rectangle {
                                color: Theme.tag

                                Glyph {
                                    x: 6
                                    anchors.verticalCenter: parent.verticalCenter
                                    implicitWidth: 10
                                    implicitHeight: 10
                                    kind: "screen"
                                    color: tile.palette.accent
                                }
                            }
                            text: qsTr("On %1").arg(tile.onScreens.join(" + "))
                        }
                    }
                }
                Label {
                    Layout.fillWidth: true
                    Layout.topMargin: grid.titleGap
                    elide: Text.ElideRight
                    font: titleMetrics.font
                    color: tile.open ? tile.palette.accent : tile.modelData.usable ? Theme.text : Theme.mutedText
                    text: tile.modelData.displayTitle
                }
                // What it is; for one WallpaperX cannot show, why, as written.
                Caption {
                    Layout.fillWidth: true
                    Layout.topMargin: grid.captionGap
                    elide: Text.ElideRight
                    font.family: captionMetrics.font.family
                    font.pixelSize: captionMetrics.font.pixelSize
                    font.capitalization: tile.modelData.usable ? Font.AllUppercase : Font.MixedCase
                    text: !tile.modelData.usable ? tile.modelData.problem
                        : tile.modelData.fromWallpaperEngine ? qsTr("%1 · Wallpaper Engine").arg(Theme.kindName(tile.modelData.type))
                        : Theme.kindName(tile.modelData.type)
                }
            }

            // The first click of a double click opens the tile, and the library selects it if it can be used: the
            // second sets that, whatever lies under the pointer by then.
            MouseArea {
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.opened(tile.modelData.filePath)
                onDoubleClicked: {
                    if (root.library.selectedPath !== "")
                        root.setRequested();
                }
            }
            // On the picture's corner, over the click that opens the tile.
            HeartButton {
                id: heart

                x: 6
                y: 6
                // Always among the favourites, where a tile just unmarked still shows.
                visible: tile.favourite || root.kind === "favourite" || hover.hovered || heart.visualFocus
                onPicture: true
                marked: tile.favourite
                onClicked: root.shelf.setFavourite(tile.modelData.filePath, !tile.favourite)
            }
        }
    }
}
