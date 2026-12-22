// SPDX-License-Identifier: GPL-3.0-or-later

pragma Singleton

import QtQuick

// The app's look in one place: its colours, type and sizes, the same whatever the desktop's theme. The accent is
// not here: it is a wallpaper's colour, or logoRed for one with no picture to take it from, and reaches every control as
// palette.accent. The window sets it from what the chosen screen shows, the side panel from the wallpaper it shows, and
// Settings sets logoRed.
QtObject {
    // The red of the app's logo.
    readonly property color logoRed: "#ff4d6d"
    readonly property color ground: "#0a0b0d"
    readonly property color panel: "#101215"
    readonly property color field: "#14161a"
    readonly property color hover: "#16181c"
    readonly property color bar: "#15181d"
    // Lines, faintest first: between rows, around fields, around buttons.
    readonly property color rule: "#1c1f24"
    readonly property color edge: "#262a30"
    readonly property color outline: "#30353c"
    readonly property color text: "#eef0f3"
    readonly property color secondaryText: "#cfd3d9"
    readonly property color mutedText: "#9aa0a8"
    // Around a switch's knob, so it shows on a light accent.
    readonly property color knobEdge: Qt.rgba(10 / 255, 11 / 255, 13 / 255, 0.55)
    // Text on an accent fill. preview_color.cpp lets no accent be so dark that white would read better there.
    readonly property color onAccent: "#0a0b0d"
    // The accent while the chosen screen's picture is not known.
    readonly property color unknownAccent: "#cfd3d9"
    // A failure: its text, and the bar that carries one.
    readonly property color alertText: "#ff9b9b"
    readonly property color alertBar: "#2a1316"
    readonly property color alertEdge: "#4a2026"
    readonly property color alertMark: "#ff6b6b"
    // Over a picture: the stage's shade, lighter at its middle than at its edges; a tag's.
    readonly property color stageShadeMiddle: Qt.rgba(10 / 255, 11 / 255, 13 / 255, 0.58)
    readonly property color stageShadeEdge: Qt.rgba(10 / 255, 11 / 255, 13 / 255, 0.82)
    readonly property color tag: Qt.rgba(10 / 255, 11 / 255, 13 / 255, 0.8)
    // A hairline over the frosted stage.
    readonly property color glassEdge: Qt.rgba(1, 1, 1, 0.07)
    // A screen in the screens drawing: its inner edge, its shadow, the fade under its words, and the words.
    readonly property color screenEdge: Qt.rgba(1, 1, 1, 0.12)
    readonly property color screenShadow: Qt.rgba(0, 0, 0, 0.55)
    readonly property color screenFade: Qt.rgba(6 / 255, 7 / 255, 9 / 255, 0.78)
    readonly property color onPicture: "#ffffff"
    readonly property color onPictureSecondary: Qt.rgba(1, 1, 1, 0.78)
    // A scroll bar's handle under the pointer.
    readonly property color handleHover: "#4a4f57"

    // Headings, body, and the small uppercase labels. The app bundles them (main.cpp); each falls back to what is
    // installed where they are not registered.
    readonly property string headingFamily: firstInstalled(["Bricolage Grotesque", "Inter"], "")
    readonly property string bodyFamily: firstInstalled(["Inter"], "")
    readonly property string monoFamily: firstInstalled(["JetBrains Mono"], "monospace")

    // Text follows the desktop's font size, each size in the same proportion to the others: the sizes below are
    // those of Plasma's default, 10 pt, and a smaller desktop font keeps them.
    readonly property real textScale: Qt.application.font.pointSize > 0 ? Math.max(1, Qt.application.font.pointSize / 10) : 1
    readonly property int pageTitleSize: Math.round(42 * textScale)
    readonly property int titleSize: Math.round(28 * textScale)
    readonly property int headingSize: Math.round(22 * textScale)
    readonly property int subheadingSize: Math.round(20 * textScale)
    readonly property int bodySize: Math.round(14 * textScale)
    readonly property int smallSize: Math.round(13 * textScale)
    readonly property int noteSize: Math.round(12 * textScale)
    readonly property int captionSize: Math.round(11 * textScale)
    readonly property int tinySize: Math.round(10 * textScale)
    // A caption's letters spread by 0.14 of its size.
    readonly property real captionSpacing: 1.5 * textScale
    readonly property int radius: 4
    readonly property int screenRadius: 7
    // How far the glow around an accent mark reaches.
    readonly property int markGlow: 16

    // The side panel's usual width, and the widest it can be made. Its picture is read at the widest.
    readonly property int panelWidth: 360
    readonly property int widestPanel: 640
    readonly property int windowButtonHeight: 32
    // Where what is under the window's buttons begins, with room between the two for a tooltip of either.
    readonly property int underWindowButtons: windowButtonHeight + Math.round(34 * textScale)
    // The screens take this share of the window's height, and never less than the least, besides the logo's row.
    readonly property int logoRowHeight: 64
    readonly property real stageShare: 1 / 3
    readonly property int leastStageHeight: logoRowHeight + 190
    readonly property int tabRowHeight: 56
    // The size a wallpaper's picture is read at for its tile in the library, and for a screen that shows it. Fixed, so
    // resizing the window does not read them again; the screen's is large enough for a 16:9 one in a window 2090 high.
    readonly property size tilePictureSize: Qt.size(480, 270)
    readonly property size screenPictureSize: Qt.size(1280, 720)

    // The logo, white and grey for the app's own window; in colour for the first run's.
    readonly property url appLogo: Qt.resolvedUrl("logo-app.svg")
    readonly property url logo: Qt.resolvedUrl("logo.svg")

    // What a kind of wallpaper is called, one of it; the kind itself for one this app has no word for.
    function kindName(type: string): string {
        switch (type) {
        case "scene": return qsTr("Scene");
        case "video": return qsTr("Video");
        case "static": return qsTr("Picture");
        case "shader": return qsTr("Shader");
        default: return type;
        }
    }

    // The first of `families` installed, else `fallback`, else the application's own font.
    function firstInstalled(families: list<string>, fallback: string): string {
        const installed = Qt.fontFamilies();
        for (const family of families) {
            if (installed.includes(family))
                return family;
        }
        return fallback !== "" ? fallback : Qt.application.font.family;
    }
}
