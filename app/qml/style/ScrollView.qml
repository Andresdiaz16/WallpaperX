// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// A view scrolled up and down only, as large as it is made: nothing in the app is wider than its view. The bar belongs
// here rather than to the view's user: one given beside the content is never told how far that is scrolled.
T.ScrollView {
    id: view

    // How far in from the view's right edge the bar keeps.
    property real barInset: 0

    // Anchored to `parent`, which is the view only once set.
    T.ScrollBar.vertical: ScrollBar {
        parent: view
        anchors {
            right: parent?.right
            rightMargin: view.barInset
            top: parent?.top
            topMargin: view.topPadding
            bottom: parent?.bottom
            bottomMargin: view.bottomPadding
        }
    }
}
