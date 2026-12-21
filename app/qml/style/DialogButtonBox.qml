// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// A dialog's buttons side by side at its right, under its text.
T.DialogButtonBox {
    id: box

    // Without one the buttons are stretched across the dialog.
    alignment: Qt.AlignRight
    // The box counts it in what it aligns, so the row under it takes it from here.
    spacing: 8

    contentItem: Row {
        spacing: box.spacing

        Repeater {
            model: box.contentModel
        }
    }

    // For Qt's own file window, which Import opens where the desktop has none: it names its buttons rather than giving
    // them, on a bar of palette.light, places the box by its width, and takes away the padding, which one set here for
    // a single side would keep.
    delegate: Button {
        filled: true
    }
    implicitWidth: box.leftPadding + box.implicitContentWidth + box.rightPadding

    padding: 22
    implicitHeight: box.topPadding + box.implicitContentHeight + box.bottomPadding
}
