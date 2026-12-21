// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// Plain text unless a label asks for more: much of what is shown comes from wallpapers' authors.
T.Label {
    color: Theme.text
    linkColor: palette.accent
    textFormat: Text.PlainText
}
