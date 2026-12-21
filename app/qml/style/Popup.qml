// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// The box a list of choices or the colour picker opens in, over the page, which stays as bright as it was. As large
// as what it holds, unless whoever opens it says otherwise.
T.Popup {
    id: box

    background: Rectangle {
        color: Theme.field
        radius: Theme.radius
        border.color: Theme.edge
    }

    padding: 12
    implicitWidth: box.implicitContentWidth + box.leftPadding + box.rightPadding
    implicitHeight: box.implicitContentHeight + box.topPadding + box.bottomPadding
}
