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
// One picture's sides, and its size, a byte a pixel: past either it is drawn smaller.
inline constexpr std::uint32_t kMaxTextPictureSide = 8192;
inline constexpr std::size_t kMaxTextPictureBytes = 8u << 20;

// A rectangle in the layer's units.
struct TextBox {
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool operator==(const TextBox&) const = default;
};

struct TextStyle {
    double pointSize = 0;
    TextObject::Edge horizontal = TextObject::Edge::Center;
    TextObject::Edge vertical = TextObject::Edge::Center;
    Vec2 padding{};
    // Nothing: not limited.
    std::optional<double> maxWidth;
    std::optional<double> maxRows;
    bool ellipsis = false;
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
    // The box and the ink together.
    TextBox covered() const;
    bool operator==(const TextLayout&) const = default;
};

struct TextPicture {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // Where it lies, its edges whole pixels apart: at least the layout's box and ink, and a clear pixel
    // around them.
    TextBox rect;
    // Of each pixel, top row first, 0 to 255.
    std::vector<std::uint8_t> coverage;
};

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

    // The size a picture of `layout` would be, as draw() makes it.
    static TextPicture measure(const TextLayout& layout, double pixelsPerUnit, std::uint32_t maxSide);
    // At `pixelsPerUnit`, or as near below it as the bounds and `maxSide` allow.
    TextPicture draw(const TextLayout& layout, double pixelsPerUnit, std::uint32_t maxSide) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

} // namespace wallpaperx::we
