// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A text layer's words laid out and drawn into a picture of their coverage, on the processor:
// FreeType reads the fonts and turns outlines into pixels, HarfBuzz places the glyphs, FriBidi orders
// them where directions of writing meet, fontconfig finds the system's fonts. Distances are in the
// layer's own units, x right and y up from its origin.
//
// The scene's fonts are untrusted. They are read in parts from their file, never loaded whole; the
// bounds below hold the file, the words and the picture, whatever the font asks for.

#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/scene_files.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wallpaperx::we {

// The bases are in PLAN.md, "Stage 3c-1 bounds".
inline constexpr std::size_t kMaxFontFileBytes = 64u << 20;
// Fonts in one file; only the first is used.
inline constexpr long kMaxFontFaces = 64;
// Of one text: characters and rows past these are left out.
inline constexpr std::size_t kMaxTextCharacters = 2048;
inline constexpr std::size_t kMaxTextRows = 128;
// Fonts open for one scene, each holding a descriptor: for the names its text gives, past which a name
// takes one already open, and of the system's, for characters those lack.
inline constexpr std::size_t kMaxSceneFonts = 64;
// Different names kept, past which every new one takes the same system font.
inline constexpr std::size_t kMaxFontNames = 256;
inline constexpr std::size_t kMaxFallbackFonts = 16;
inline constexpr double kMaxPointSize = 2000;
// One picture's sides, and all of it, in pixels: past either it is drawn smaller.
inline constexpr std::uint32_t kMaxTextPictureSide = 8192;
inline constexpr std::size_t kMaxTextPicturePixels = 8u << 20;
// How wide an outline is at most, how far a blur reaches and a shadow lies off, in layer units.
inline constexpr double kMaxTextReach = 1024;

// A rectangle in the layer's units.
struct TextBox {
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool operator==(const TextBox&) const = default;
};

// What is drawn of the words besides their plain shapes, as the install's font shader has it: lengths in layer units
// (INFERRED: that shader counts them in texels of its picture of the letters, whose size is not known; the spacing beside
// them is in layer units).
struct TextLook {
    struct Shadow {
        // How far its edge softens to each side.
        double blur = 0;
        // Right and down (INFERRED: as the shader has it).
        Vec2 offset{};
        bool operator==(const Shadow&) const = default;
    };
    // How far the outline reaches past the letters' edge; 0 for none.
    double outline = 0;
    // How far the letters' and the outline's edges soften to each side.
    double blur = 0;
    // Of the letters with their outline, under them.
    std::optional<Shadow> shadow;
    // How far it reaches changes of itself: its picture is given room by steps, so as not to be made again with each change.
    bool moves = false;

    // Its lengths made numbers within kMaxTextReach.
    TextLook bounded() const;
    // The letters alone.
    bool plain() const { return outline == 0 && blur == 0 && !shadow; }
    // How far from the letters' edge what is drawn at a place depends on how far that is.
    double reach() const { return outline + std::max(blur, shadow ? shadow->blur : 0.0); }
    // Whether a picture whose TextPictureShape::reach is `made` serves it.
    bool drawnFrom(const std::optional<double>& made) const { return plain() || (made && *made >= reach()); }
    bool operator==(const TextLook&) const = default;
};

// The room a length that changes of itself is given, in layer units: a power of two, so that few changes need more.
double roomFor(double length);

struct TextStyle {
    double pointSize = 0;
    TextObject::Edge horizontal = TextObject::Edge::Center;
    TextObject::Edge vertical = TextObject::Edge::Center;
    Vec2 padding{};
    // Nothing: not limited.
    std::optional<double> maxWidth;
    std::optional<double> maxRows;
    bool ellipsis = false;
    // Between letters and between rows, in layer units, on top of what the font has. INFERRED: a letter goes back to where
    // the one before it began at most, and a row to that one's.
    Vec2 spacing{};
    bool operator==(const TextStyle&) const = default;
};

// The words placed, whatever size they are then drawn at.
struct TextLayout {
    struct Glyph {
        std::size_t face = 0;
        std::uint32_t id = 0;
        // Of its origin.
        double x = 0;
        double y = 0;
        bool operator==(const Glyph&) const = default;
    };
    // Font size, in layer units.
    double em = 0;
    // Those that show something.
    std::vector<Glyph> glyphs;
    // The rows with their padding, and what the glyphs cover, which may reach outside it.
    TextBox box;
    TextBox ink;

    // No words to draw; its box may still have an area.
    bool empty() const { return glyphs.empty(); }
    // The box and all that is drawn of the words together.
    TextBox covered(const TextLook& look) const;
    bool operator==(const TextLayout&) const = default;
};

// What a styled text is painted with; of the shadow's, the last is its opacity.
struct TextColors {
    std::array<double, 3> letters{1, 1, 1};
    std::array<double, 3> outline{};
    std::array<double, 4> shadow{};
    bool operator==(const TextColors&) const = default;
};

// A picture of a text, but for its pixels.
struct TextPictureShape {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // Where it lies, its edges whole pixels apart: the layout's box and ink, or with `reach` the ink alone, so much farther each
    // way; and a clear pixel around.
    TextBox rect;
    // With it goes, of each pixel, how far it lies from the letters' edge, up to so many layer units; nothing: without.
    std::optional<double> reach;

    // As the renderer holds it.
    std::uint64_t bytes() const { return std::uint64_t(width) * height * (reach ? 4 : 1); }
    double pixelsPerUnit() const { return width / (rect.x1 - rect.x0); }

    // The whole pixels `look` paints and the box covers, of which some lie outside the picture. Numbers without a bound: a font
    // may set the words, and so the box, kilometres apart.
    struct Painted {
        // Of the first one, from the picture's.
        double left = 0;
        double top = 0;
        double width = 0;
        double height = 0;
        TextBox rect;
    };
    Painted painted(const TextLayout& layout, const TextLook& look) const;
};

// Holds nothing a look is painted with but what it goes by, so one picture serves every look that reaches no farther
// (TextLook::drawnFrom()). Of each pixel, top row first:
struct TextPicture : TextPictureShape {
    // How much of it the letters cover, 0 to 255; after markOutside() kClearNearWords says something else.
    std::vector<std::uint8_t> coverage;
    // With `reach`: how many pixels it lies inside the letters' edge, negative outside, as half floats.
    std::vector<std::uint16_t> inside;
};

// Stands for a clear pixel outside the box behind the words that lies nearer to them than to it.
inline constexpr std::uint8_t kClearNearWords = 1;
// Marks those in a picture of `layout` without `reach`.
void markOutside(TextPicture& picture, const TextLayout& layout);

// Paints a picture, which it keeps no copy of, as the renderer's shader for styled text does.
class TextPainter {
public:
    TextPainter(const TextPicture& picture, const TextLook& look, const TextColors& colors);

    // Colour and opacity of a pixel of painted(), counted from the picture's first.
    std::array<double, 4> at(std::ptrdiff_t x, std::ptrdiff_t y) const;

private:
    double within(std::optional<std::size_t> pixel, float outline, float blur) const;
    std::optional<std::size_t> pixel(std::ptrdiff_t x, std::ptrdiff_t y) const;

    const TextPicture& m_picture;
    TextColors m_colors;
    // In its pixels.
    float m_outline;
    float m_blur;
    std::optional<float> m_shadowBlur;
    std::array<std::ptrdiff_t, 2> m_shadowOff{};
};

// 0 for one nearer to it than a half float has whole.
std::uint16_t halfFloat(float value);

// One scene's fonts. Single-threaded. font(), lay() and draw() read the fonts, and throw ResourceExhausted
// when that fails for want of descriptors or memory: never remembered as the font's doing, so asking
// again may succeed.
class TextFonts {
public:
    TextFonts();
    ~TextFonts();
    TextFonts(const TextFonts&) = delete;
    TextFonts& operator=(const TextFonts&) = delete;

    // The font `name` names (TextObject::font), opened once: the scene's own file, the assets', else
    // the system's closest. Fails only when the system has none that reads either. Throws as SceneFiles does.
    std::expected<std::size_t, std::string> font(const SceneFiles& files, const std::string& name);
    // "Cambria in Caladea" for one another font stands in for; empty for any other. One whose own file was
    // found but cannot be used says so, and the log why.
    const std::string& standIn(std::size_t font) const;
    // The families of the system fonts `layout`, laid out in `font`, takes glyphs from. Opens none.
    std::vector<std::string> substitutes(std::size_t font, const TextLayout& layout) const;

    // Each line's direction is its first letter's, left to right when it has none (INFERRED: Unicode's
    // default), and the line is ordered by Unicode's bidirectional algorithm, row by row.
    TextLayout lay(std::size_t font, const TextStyle& style, std::string_view words);

    // The size a picture of `layout` for `look` would be, as draw() makes it.
    static TextPictureShape measure(const TextLayout& layout, double pixelsPerUnit, std::uint32_t maxSide, const TextLook& look = {});
    // At `pixelsPerUnit`, or as near below it as the bounds and `maxSide` allow.
    TextPicture draw(const TextLayout& layout, double pixelsPerUnit, std::uint32_t maxSide, const TextLook& look = {}) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

} // namespace wallpaperx::we
