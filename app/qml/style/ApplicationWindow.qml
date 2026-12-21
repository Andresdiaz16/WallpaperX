// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Templates as T

// The dark ground and the theme's palette, for what the style draws without its own file.
T.ApplicationWindow {
    id: window

    // The accent, which a window sets from its wallpaper: this style's controls read it as the palette's accent,
    // Basic's as its highlight.
    property color accent: Theme.unknownAccent

    color: Theme.ground
    font.family: Theme.bodyFamily
    font.pixelSize: Theme.bodySize

    palette.window: Theme.ground
    palette.windowText: Theme.text
    palette.base: Theme.field
    palette.alternateBase: Theme.panel
    palette.text: Theme.text
    palette.button: Theme.field
    palette.buttonText: Theme.text
    palette.brightText: Theme.text
    palette.placeholderText: Theme.mutedText
    palette.light: Theme.outline
    palette.midlight: Theme.edge
    palette.mid: Theme.edge
    palette.dark: Theme.mutedText
    palette.shadow: "#000000"
    palette.accent: window.accent
    palette.highlight: window.accent
    // Not Theme.onAccent: Basic's rows, those of Qt's own file window among them, are palette.light with only a little
    // of the highlight in it, so they are dark whatever the accent.
    palette.highlightedText: Theme.text
}
