// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Layouts

// A line of what the controls above it led to, under them in small type; a failure in the failure colour. Shown only
// while it says something.
Label {
    property bool failure: false

    Layout.fillWidth: true
    Layout.topMargin: 10
    visible: text !== ""
    wrapMode: Text.Wrap
    font.pixelSize: Theme.noteSize
    lineHeight: 1.15
    color: failure ? Theme.alertText : Theme.mutedText
}
