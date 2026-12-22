// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick

// Whether the window `item` is in is maximised, and the change between that and its own size.
QtObject {
    id: root

    required property Item item

    readonly property bool maximised: root.item.Window.window?.visibility === Window.Maximized

    function toggleMaximised() {
        if (root.maximised)
            root.item.Window.window.showNormal();
        else
            root.item.Window.window.showMaximized();
    }
}
