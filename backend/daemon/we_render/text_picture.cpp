// SPDX-License-Identifier: GPL-3.0-or-later

#include "text_picture.h"

#include "daemon/log_escape.h"
#include "display_text.h"
#include "resource_shortage.h"
#include "system_error.h"

#include <fontconfig/fontconfig.h>
#include <fribidi.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_TABLES_H
#include <hb-ft.h>
#include <hb.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <span>
#include <unordered_map>
#include <utility>

namespace wallpaperx::we {

namespace {

constexpr std::string_view kSystemFont = "systemfont_";
constexpr double kPixelsPerPoint = 300.0 / 72.0;
constexpr char32_t kEllipsis = 0x2026;
// Far past any canvas.
constexpr double kMaxPadding = 10000;
constexpr double kMostInk = 8e8;
// A font's name in the partly-supported note.
constexpr std::size_t kMaxShownName = 48;
// Letters smaller than this many pixels have their edges found in a picture up to so many times larger, an odd number so that
// one of its pixels lies in the middle of each of theirs; a band of about so many of its pixels at a time.
constexpr double kFineEm = 54;
constexpr std::uint32_t kMostFiner = 5;
static_assert(kMostFiner % 2 == 1);
constexpr std::size_t kBandPixels = 4u << 20;
// As far across as glyphs are drawn at once: a span's place is a short.
constexpr std::size_t kMostAcross = 16384;
// How much farther than a look reaches, in layer units, a picture goes on around its words: how near they are is told there, and
// guessed past it.
constexpr double kBeside = 8;
// The least room a look that moves is given, in layer units, and how much more than it reaches by then.
constexpr double kLeastRoom = 16;
constexpr double kLeastSpare = 1.25;

// Cut out of the note where it could be read as markup.
std::string shownName(std::string_view name)
{
    std::string out = sanitizeForLog(name, kMaxShownName, LogFraming::Bare);
    std::erase_if(out, [](char c) { return c == '<' || c == '>' || c == '&'; });
    return out.empty() ? "an unnamed font" : out;
}

// The marks that only choose a writing direction, which FriBidi follows.
bool directionMark(char32_t c)
{
    return c == 0x061C || c == 0x200E || c == 0x200F || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
}

// The characters to lay out, their rows ended by U+000A: no other control is left, as a font draws one
// as a missing character. INFERRED: every character Unicode ends a line at starts a row. Malformed bytes
// read as U+FFFD each.
std::vector<char32_t> charactersOf(std::string_view text)
{
    std::vector<char32_t> out;
    for (std::size_t i = 0; i < text.size() && out.size() < kMaxTextCharacters;) {
        const utf8::Utf8Scalar scalar = utf8::decodeUtf8(text, i);
        i += scalar.length;
        const char32_t c = scalar.valid ? char32_t(scalar.code) : U'�';
        if (c == '\n' || c == 0x0B || c == 0x0C || c == 0x85 || c == 0x2028 || c == 0x2029) {
            out.push_back(U'\n');
        } else if (c == '\t') {
            out.push_back(U' ');
        } else if (directionMark(c) || !utf8::isControl(c)) {
            out.push_back(c);
        }
    }
    return out;
}

bool space(char32_t c) { return c == ' ' || c == 0x3000 || (c >= 0x2000 && c <= 0x200A && c != 0x2007); }

// Scripts written without spaces, whose rows may break between any two characters.
bool ideograph(char32_t c)
{
    return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) ||
           (c >= 0xFF00 && c <= 0xFFEF) || (c >= 0x20000 && c <= 0x3FFFF);
}

// Characters that shape others and that HarfBuzz leaves undrawn whatever the font holds, so none is looked
// for to hold them: Unicode's default-ignorable ones, but for the Hangul fillers, which it draws, and the
// controls charactersOf() has taken out.
bool invisible(char32_t c)
{
    return directionMark(c) || c == 0xAD || c == 0x34F || (c >= 0x180B && c <= 0x180F) || (c >= 0x200B && c <= 0x200D) || (c >= 0x2060 && c <= 0x206F) ||
           (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF || (c >= 0xE0000 && c <= 0xE0FFF);
}

// Scripts whose letters are joined, which space between them would tear apart.
bool joined(hb_script_t script)
{
    static constexpr hb_script_t kJoined[] = {
        HB_SCRIPT_ARABIC, HB_SCRIPT_SYRIAC, HB_SCRIPT_MONGOLIAN, HB_SCRIPT_NKO, HB_SCRIPT_PHAGS_PA, HB_SCRIPT_MANDAIC, HB_SCRIPT_MANICHAEAN,
        HB_SCRIPT_PSALTER_PAHLAVI, HB_SCRIPT_ADLAM, HB_SCRIPT_HANIFI_ROHINGYA, HB_SCRIPT_SOGDIAN, HB_SCRIPT_CHORASMIAN, HB_SCRIPT_OLD_UYGHUR};
    return std::ranges::contains(kJoined, script);
}

// Whether any of it shows.
bool shows(std::span<const char32_t> text)
{
    return std::ranges::any_of(text, [](char32_t c) { return c != '\n' && !space(c) && !invisible(c); });
}

// Closing marks no row starts with.
bool closes(char32_t c)
{
    static constexpr std::u32string_view kMarks = U"、。，．・：；！？）］｝」』】〕〉》’”…,.:;!?)]}";
    return kMarks.contains(c);
}

bool breaksAfter(std::span<const char32_t> text, std::size_t i)
{
    if (i + 1 >= text.size() || space(text[i + 1])) return false;
    if (space(text[i])) return true;
    // A hyphen before a digit is a minus sign, or part of a date or number.
    const bool hyphen = text[i] == '-' && !(text[i + 1] >= '0' && text[i + 1] <= '9');
    return !closes(text[i + 1]) && (hyphen || ideograph(text[i]) || ideograph(text[i + 1]));
}

[[noreturn]] void throwOrderShortage() { throw ResourceExhausted("FriBidi ran out of memory ordering text."); }

// Characters in the order they are read, a line or a row of one. What the bidirectional algorithm finds
// of each belongs to its whole line, so a row keeps its part of that.
struct Row {
    std::vector<char32_t> text;
    std::vector<FriBidiCharType> types;
    // Even: written left to right; odd: right to left.
    std::vector<FriBidiLevel> levels;
    FriBidiParType direction = FRIBIDI_PAR_LTR;

    Row part(std::size_t begin, std::size_t end) const
    {
        const auto of = [&](const auto& all) {
            return std::decay_t<decltype(all)>(all.begin() + std::ptrdiff_t(begin), all.begin() + std::ptrdiff_t(end));
        };
        return {of(text), of(types), of(levels), direction};
    }
    // Past its end, and so on the side its line reads towards.
    void append(char32_t c)
    {
        text.push_back(c);
        types.push_back(FRIBIDI_TYPE_ON);
        levels.push_back(FRIBIDI_DIR_TO_LEVEL(direction));
    }
};

static_assert(sizeof(FriBidiChar) == sizeof(char32_t));

Row lineOf(std::span<const char32_t> text)
{
    Row out;
    out.text.assign(text.begin(), text.end());
    if (text.empty()) return out;
    const auto* characters = reinterpret_cast<const FriBidiChar*>(text.data());
    const auto count = FriBidiStrIndex(text.size());
    out.types.resize(text.size());
    out.levels.resize(text.size());
    std::vector<FriBidiBracketType> brackets(text.size());
    fribidi_get_bidi_types(characters, count, out.types.data());
    fribidi_get_bracket_types(characters, count, out.types.data(), brackets.data());
    // ON: the first letter's, left to right with none.
    out.direction = FRIBIDI_PAR_ON;
    if (fribidi_get_par_embedding_levels_ex(out.types.data(), brackets.data(), count, &out.direction, out.levels.data()) == 0) {
        throwOrderShortage();
    }
    return out;
}

// A mark drawn over the character before it.
bool combining(char32_t c)
{
    switch (hb_unicode_general_category(hb_unicode_funcs_get_default(), c)) {
    case HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK:
    case HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK:
    case HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK:
        return true;
    default:
        return false;
    }
}

// Where the letter begins that text[i] is part of, no sooner than `least`: its marks go with it, and what joins it to them. Not
// all that is invisible(), as a row may break at a space of no width.
std::size_t letterStart(std::span<const char32_t> text, std::size_t i, std::size_t least)
{
    while (i > least && (combining(text[i]) || text[i] == 0x200C || text[i] == 0x200D)) --i;
    return i;
}

// How far from a row's or text's `edge` its start lies, of `length`.
double before(TextObject::Edge edge, double length)
{
    switch (edge) {
    case TextObject::Edge::Start:
        return 0;
    case TextObject::Edge::Center:
        return length / 2;
    case TextObject::Edge::End:
        return length;
    }
    std::unreachable();
}

// The part of a file FreeType reads a font from.
struct FontFile {
    UniqueFd fd;
    std::uint64_t offset = 0;
    FT_StreamRec stream{};
    // The errno of a read that ran out of descriptors or memory, until Face::throwShortage() takes it:
    // FreeType's C frames lie between that read and whoever can throw.
    int shortage = 0;
};

unsigned long readFont(FT_Stream stream, unsigned long offset, unsigned char* buffer, unsigned long count)
{
    auto& file = *static_cast<FontFile*>(stream->descriptor.pointer);
    // Asked for nothing, it is a seek, whose answer is whether it failed.
    if (count == 0) return offset > stream->size ? 1 : 0;
    unsigned long done = 0;
    while (done < count) {
        const ssize_t got = ::pread(file.fd.get(), buffer + done, count - done, off_t(file.offset + offset + done));
        if (got < 0 && errno == EINTR) continue;
        if (got < 0 && isResourceShortage(errno)) file.shortage = errno;
        if (got <= 0) break;
        done += static_cast<unsigned long>(got);
    }
    return done;
}

// Whether the file starts as a TrueType or OpenType font, a collection of them, or one packed as WOFF.
// Asked before FreeType opens it, so FreeType's readers of other kinds of font never see the bytes.
bool startsAsSfnt(FontFile& file)
{
    static constexpr std::string_view kStarts[] = {std::string_view("\0\1\0\0", 4), "OTTO", "true", "ttcf", "wOFF", "wOF2"};
    char start[4];
    // readFont() does not hold a read to the stream's size.
    if (file.stream.size < sizeof start) return false;
    if (readFont(&file.stream, 0, reinterpret_cast<unsigned char*>(start), sizeof start) != sizeof start) return false;
    return std::ranges::contains(kStarts, std::string_view(start, sizeof start));
}

struct Face {
    // Before the face, which reads through it until closed.
    std::unique_ptr<FontFile> file;
    FT_Face face = nullptr;
    hb_font_t* shaper = nullptr;
    std::string family;
    // For a system font: the file and font it is, to open each once.
    std::string path;
    int index = 0;
    // What each glyph asked for covers, in em from its origin; nothing for a space.
    std::unordered_map<std::uint32_t, std::optional<TextBox>> ink;

    Face() = default;
    Face(const Face&) = delete;
    Face& operator=(const Face&) = delete;
    ~Face()
    {
        if (shaper) hb_font_destroy(shaper);
        if (face) FT_Done_Face(face);
    }

    // Asked of the shaper, which picks the glyph: it alone finds a symbol font's letters.
    bool holds(char32_t c)
    {
        hb_codepoint_t glyph = 0;
        const bool held = hb_font_get_nominal_glyph(shaper, c, &glyph);
        throwShortage();
        return held;
    }
    double unitsPerEm() const { return face->units_per_EM; }

    void makeShaper()
    {
        if (shaper) hb_font_destroy(shaper);
        hb_face_t* shape = hb_ft_face_create_referenced(face);
        shaper = hb_font_create(shape);
        hb_face_destroy(shape);
        hb_font_set_scale(shaper, face->units_per_EM, face->units_per_EM);
    }

    // Throws when `error`, or a read since this was last called, came of running out of descriptors or
    // memory. The shaper is made again then: it keeps a table that did not read as one the font lacks.
    void throwShortage(FT_Error error = 0)
    {
        if (const int failed = std::exchange(file->shortage, 0); failed != 0) {
            if (shaper) makeShaper();
            throw ResourceExhausted(std::format("A font cannot be read: {}.", resourceShortageReason(failed)));
        }
        if (FT_ERROR_BASE(error) == FT_Err_Out_Of_Memory) throw ResourceExhausted("FreeType ran out of memory reading a font.");
    }
};

using Pattern = std::unique_ptr<FcPattern, decltype([](FcPattern* p) { FcPatternDestroy(p); })>;
using FontSet = std::unique_ptr<FcFontSet, decltype([](FcFontSet* s) { FcFontSetDestroy(s); })>;

[[noreturn]] void throwFontconfigShortage() { throw ResourceExhausted("fontconfig ran out of memory looking for a font."); }

struct SystemFont {
    std::string path;
    int index = 0;
    std::string family;

    explicit SystemFont(const FcPattern* from)
    {
        FcChar8* text = nullptr;
        if (FcPatternGetString(from, FC_FILE, 0, &text) == FcResultMatch) path = reinterpret_cast<const char*>(text);
        if (FcPatternGetString(from, FC_FAMILY, 0, &text) == FcResultMatch) family = reinterpret_cast<const char*>(text);
        FcPatternGetInteger(from, FC_INDEX, 0, &index);
        // The upper half names a variable font's instance; its plain design is used.
        index &= 0xFFFF;
    }
};

// Whether one of the names the font goes by is `family`.
bool named(const FcPattern* font, const std::string& family)
{
    FcChar8* name = nullptr;
    for (int i = 0; FcPatternGetString(font, FC_FAMILY, i, &name) == FcResultMatch; ++i) {
        if (FcStrCmpIgnoreCase(name, reinterpret_cast<const FcChar8*>(family.c_str())) == 0) return true;
    }
    return false;
}

// The system's fonts of a kind FreeType gives outlines of through TrueType or OpenType tables: asked of
// fontconfig as a wish, it would weigh it against the name, so the others are never offered.
FontSet usableFonts()
{
    FontSet out(FcFontSetCreate());
    if (!out) throwFontconfigShortage();
    for (const FcSetName set : {FcSetSystem, FcSetApplication}) {
        const FcFontSet* all = FcConfigGetFonts(nullptr, set);
        for (int i = 0; all != nullptr && i < all->nfont; ++i) {
            FcPattern* font = all->fonts[i];
            FcChar8* format = nullptr;
            FcBool scalable = FcFalse;
            if (FcPatternGetString(font, FC_FONTFORMAT, 0, &format) != FcResultMatch) continue;
            const std::string_view kind = reinterpret_cast<const char*>(format);
            if (kind != "TrueType" && kind != "CFF") continue;
            if (FcPatternGetBool(font, FC_SCALABLE, 0, &scalable) != FcResultMatch || !scalable) continue;
            FcPatternReference(font);
            if (!FcFontSetAdd(out.get(), font)) {
                FcPatternDestroy(font);
                throwFontconfigShortage();
            }
        }
    }
    return out;
}

// What to ask fontconfig for among `fonts`: `family`, or with none its default.
Pattern wantedFont(const FcFontSet& fonts, const std::string& family, bool bold)
{
    Pattern out(FcPatternCreate());
    if (!out) throwFontconfigShortage();
    const bool written = (family.empty() || FcPatternAddString(out.get(), FC_FAMILY, reinterpret_cast<const FcChar8*>(family.c_str()))) &&
                         FcPatternAddBool(out.get(), FC_COLOR, FcFalse) &&
                         (!bold || FcPatternAddInteger(out.get(), FC_WEIGHT, FC_WEIGHT_BOLD));
    // With no configuration, and so no fonts, there are no rules to apply either.
    if (!written || (!FcConfigSubstitute(nullptr, out.get(), FcMatchPattern) && fonts.nfont > 0)) throwFontconfigShortage();
    FcDefaultSubstitute(out.get());
    return out;
}

// Whether fontconfig answering null for a search of `fonts` means it ran out of memory: it finds
// something among any fonts, unless a value in them is of the wrong kind.
bool ranShort(const FcFontSet& fonts, FcResult result) { return fonts.nfont > 0 && result != FcResultTypeMismatch; }

// What spans are composed into, its rows `stride` apart.
struct Canvas {
    std::uint8_t* pixels;
    int width;
    int height;
    std::size_t stride;
};

void spans(int y, int count, const FT_Span* runs, void* user)
{
    const Canvas& canvas = *static_cast<const Canvas*>(user);
    if (y < 0 || y >= canvas.height) return;
    std::uint8_t* row = canvas.pixels + std::size_t(canvas.height - 1 - y) * canvas.stride;
    for (int i = 0; i < count; ++i) {
        const int from = std::max<int>(runs[i].x, 0);
        const int to = std::min<int>(runs[i].x + runs[i].len, canvas.width);
        const unsigned add = runs[i].coverage;
        for (int x = from; x < to; ++x) row[x] = std::uint8_t(row[x] + add - (row[x] * add + 127) / 255);
    }
}

// The letters' edges in a picture of them, as points: where the coverage passes a half between two pixels one above the other
// or side by side, so at least one a pixel along them. Few beside the pixels, however large the picture.
struct Edges {
    struct Down {
        std::uint32_t column;
        float at;
    };
    struct Across {
        // The first pixel past it.
        std::uint32_t column;
        float at;
    };
    std::size_t width = 0;
    std::size_t height = 0;
    // From the top row on, each row's from the left: those above its pixels, and those between them. A row's end where the
    // next one's begin.
    std::vector<Down> down;
    std::vector<Across> across;
    std::vector<std::size_t> downEnd, acrossEnd;

    // The next row, `above` being the one before it.
    void add(const std::uint8_t* above, const std::uint8_t* row)
    {
        // Whether a pixel is inside is its coverage's highest bit.
        constexpr std::uint64_t kInside = 0x8080808080808080;
        const auto word = [](const std::uint8_t* from) {
            std::uint64_t out;
            std::memcpy(&out, from, sizeof out);
            return out & kInside;
        };
        const float y = float(height);
        bool in = false;
        for (std::size_t x = 0; x < width;) {
            if (x + 8 <= width && word(row + x) == word(above + x) && word(row + x) == (in ? kInside : 0)) {
                x += 8;
                continue;
            }
            const bool here = row[x] >= 128;
            if (here != (above[x] >= 128)) down.push_back({std::uint32_t(x), y - 1 + between(above[x], row[x])});
            if (here != in) across.push_back({std::uint32_t(x), float(x) - 1 + between(x > 0 ? row[x - 1] : std::uint8_t(0), row[x])});
            in = here;
            ++x;
        }
        downEnd.push_back(down.size());
        acrossEnd.push_back(across.size());
        ++height;
    }

private:
    // How far from the first of two neighbours, one in and one out, the edge between them lies: exact where it runs square to
    // the way between them.
    static float between(std::uint8_t a, std::uint8_t b)
    {
        const float t = std::clamp((float(a) + float(b)) / 255 - 0.5f, 0.0f, 1.0f);
        return a >= 128 ? t : 1 - t;
    }
};

// Pixels a distance is wanted for, each `size` across, an odd number, in those of the picture the edges were found in. Some lie
// outside that picture.
struct Samples {
    std::ptrdiff_t left = 0;
    std::ptrdiff_t top = 0;
    std::ptrdiff_t size = 1;
    std::size_t width = 0;
    std::size_t height = 0;
};

// Calls row(y, inside) for every row of `at` from the top: of each pixel in it how far that lies inside `edges`, in their pixels,
// negative outside, and no farther than `reach` either way. That is the mean of four places in the pixel, or a stroke thinner
// than one would come and go along its way; its middle's in a row away from every edge, which is the same there. The nearest point of an edge is found column by column,
// then along the row as the lowest of the parabolas over them.
template <class Row> void eachInside(const Edges& edges, const Samples& at, float reach, Row&& row)
{
    constexpr float kNone = std::numeric_limits<float>::infinity();
    const std::size_t width = edges.width;
    // Of each column its edges from the top, and which is the next one down.
    std::vector<std::size_t> next(width + 1, 0);
    for (const Edges::Down& each : edges.down) ++next[each.column + 1];
    std::partial_sum(next.begin(), next.end(), next.begin());
    std::vector<float> byColumn(edges.down.size());
    {
        std::vector<std::size_t> fill = next;
        for (const Edges::Down& each : edges.down) byColumn[fill[each.column]++] = each.at;
    }
    const std::vector<std::size_t> columnEnd(next.begin() + 1, next.end());
    std::vector<float> above(width, -kNone), below(width, kNone);
    for (std::size_t x = 0; x < width; ++x) {
        if (next[x] < columnEnd[x]) below[x] = byColumn[next[x]];
    }

    // Where it stands, the square of how far below or above the row its point is, and from where on it is the lowest.
    struct Parabola {
        float at, height, from;
    };
    std::vector<Parabola> lowest;
    lowest.reserve(2 * width);
    const auto add = [&lowest](float x, float height) {
        float from = -kNone;
        while (!lowest.empty()) {
            const Parabola& last = lowest.back();
            if (x == last.at) {
                if (height >= last.height) return;
            } else {
                from = (x + last.at + (height - last.height) / (x - last.at)) / 2;
                if (from > last.from) break;
            }
            lowest.pop_back();
            from = -kNone;
        }
        lowest.push_back({x, height, from});
    };
    std::vector<float> heights(width), out(at.width), one(at.width);
    const auto begins = [](const std::vector<std::size_t>& ends, std::size_t y) { return y > 0 ? ends[y - 1] : 0; };
    const auto holds = [&](std::size_t y) {
        return edges.downEnd[y] > begins(edges.downEnd, y) || edges.acrossEnd[y] > begins(edges.acrossEnd, y);
    };
    // The rows passed, the nearest of them with any point, and the nearest not passed with one.
    std::size_t passed = 0, ahead = 0, downAt = 0;
    std::optional<std::size_t> last;
    // Adds to `out` what row `y` of the edges' picture has at `offs` in each pixel; called from the top down.
    const auto addRow = [&](std::ptrdiff_t y, std::span<const std::ptrdiff_t> offs) {
        for (; passed < edges.height && std::ptrdiff_t(passed) <= y; ++passed) {
            if (holds(passed)) last = passed;
            for (; downAt < edges.downEnd[passed]; ++downAt) {
                const Edges::Down& each = edges.down[downAt];
                const std::size_t further = ++next[each.column];
                above[each.column] = each.at;
                below[each.column] = further < columnEnd[each.column] ? byColumn[further] : kNone;
            }
        }
        for (ahead = std::max(ahead, passed); ahead < edges.height && !holds(ahead); ++ahead) {}
        const auto here = float(y);
        const bool near = (last && here - float(*last) <= reach + 1) || (ahead < edges.height && float(ahead) - here <= reach + 1);
        if (!near) {
            // No edge lies in the row either, and a picture's sides are outside.
            for (float& sum : out) sum -= reach * float(offs.size());
            return;
        }
        const bool within = y >= 0 && std::size_t(y) < edges.height;
        const std::size_t first = within ? begins(edges.acrossEnd, std::size_t(y)) : 0, end = within ? edges.acrossEnd[std::size_t(y)] : 0;
        lowest.clear();
        for (std::size_t x = 0; x < width; ++x) {
            const float away = std::min(here - above[x], below[x] - here);
            heights[x] = away * away;
        }
        // Nowhere lower than both those so far to its sides: few are left far from the words, where a row would else cost most.
        const auto under = [&](std::size_t x, std::size_t by) {
            return x >= by && x + by < width && heights[x] >= float(by * by) + (heights[x - by] + heights[x + by]) / 2;
        };
        std::size_t between = first;
        for (std::size_t x = 0; x < width; ++x) {
            for (; between < end && edges.across[between].column == x; ++between) add(edges.across[between].at, 0);
            if (const float height = heights[x]; height <= reach * reach && !under(x, 1) && !under(x, 8)) add(float(x), height);
        }
        if (lowest.empty()) lowest.push_back({0, kNone, -kNone});
        const bool crossed = first < end;
        for (const std::ptrdiff_t off : offs) {
            const std::ptrdiff_t left = at.left + off;
            // The first pixel whose place in the row is `x` or past it.
            const auto placeAt = [&](float x) { return std::size_t(std::clamp(std::ceil((x - float(left)) / float(at.size)), 0.0f, float(at.width))); };
            std::vector<float>& to = crossed ? one : out;
            if (crossed) std::ranges::fill(one, 0.0f);
            std::size_t c = 0;
            for (std::size_t i = 0; i < lowest.size(); ++i) {
                const Parabola& nearest = lowest[i];
                const std::size_t until = i + 1 < lowest.size() ? placeAt(lowest[i + 1].from) : at.width;
                for (; c < until; ++c) {
                    const float across = float(left + std::ptrdiff_t(c) * at.size) - nearest.at;
                    to[c] -= std::min(std::sqrt(across * across + nearest.height), reach);
                }
            }
            if (!crossed) continue;
            for (std::size_t edge = first; edge < end; edge += 2) {
                const std::size_t until = edge + 1 < end ? placeAt(float(edges.across[edge + 1].column)) : at.width;
                for (std::size_t in = placeAt(float(edges.across[edge].column)); in < until; ++in) one[in] = -one[in];
            }
            for (std::size_t in = 0; in < at.width; ++in) out[in] += one[in];
        }
    };
    const std::ptrdiff_t middle = at.size / 2, away = (at.size + 1) / 4;
    const std::array places{middle - away, middle + away};
    for (std::size_t s = 0; s < at.height; ++s) {
        const std::ptrdiff_t top = at.top + std::ptrdiff_t(s) * at.size;
        // The rows of the pixel and of two each way.
        const auto from = std::size_t(std::clamp<std::ptrdiff_t>(top - 2 * at.size, 0, std::ptrdiff_t(edges.height)));
        const auto to = std::size_t(std::clamp<std::ptrdiff_t>(top + 3 * at.size, 0, std::ptrdiff_t(edges.height)));
        const auto pointsTo = [&](std::size_t y) { return begins(edges.downEnd, y) + begins(edges.acrossEnd, y); };
        const bool beside = away > 0 && pointsTo(to) > pointsTo(from);
        std::ranges::fill(out, 0.0f);
        if (beside) {
            for (const std::ptrdiff_t off : places) addRow(top + off, places);
            for (float& sum : out) sum /= float(places.size() * places.size());
        } else {
            addRow(top + middle, {&middle, 1});
        }
        row(s, out);
    }
}

// How much of a pixel lies inside an edge its middle is `inside` pixels within, that softens over `half` pixels to each
// side; one of half a pixel or less is sharp.
float covered(float inside, float half)
{
    if (half <= 0.5f) return std::clamp(inside + 0.5f, 0.0f, 1.0f);
    const float t = std::clamp((inside / half + 1) / 2, 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

} // namespace

struct TextFonts::Impl {
    struct Font {
        std::size_t face = 0;
        std::string standIn;
    };
    FT_Library library = nullptr;
    std::vector<std::unique_ptr<Face>> faces;
    std::vector<Font> fonts;
    std::map<std::string, std::expected<std::size_t, std::string>> byName;
    bool fullLogged = false;
    // What every name past kMaxFontNames gets, once one has been asked.
    std::optional<std::expected<std::size_t, std::string>> pastNames;
    // The system's usable fonts, made at the first need, less those that turned out not to open; and the
    // same in fontconfig's order of preference for characters a font lacks, for a plain one and a bold one.
    FontSet usable;
    std::array<FontSet, 2> ranked;
    // Faces opened for such characters, and where each character was found, by whether for a bold font;
    // nothing for one found nowhere.
    std::vector<std::size_t> fallbacks;
    std::map<std::pair<char32_t, bool>, std::optional<std::size_t>> missing;

    ~Impl()
    {
        faces.clear();
        if (library) FT_Done_FreeType(library);
    }

    // The font numbered `index` in `size` bytes of the file from `offset`, described by `opened`.
    std::expected<std::size_t, std::string> open(std::unique_ptr<Face> opened, UniqueFd fd, std::uint64_t offset, std::uint64_t size)
    {
        opened->file = std::make_unique<FontFile>();
        opened->file->fd = std::move(fd);
        opened->file->offset = offset;
        FT_StreamRec& stream = opened->file->stream;
        stream.size = size;
        stream.descriptor.pointer = opened->file.get();
        stream.read = readFont;
        FT_Open_Args args{};
        args.flags = FT_OPEN_STREAM;
        args.stream = &stream;
        const bool sfnt = startsAsSfnt(*opened->file);
        opened->throwShortage();
        if (!sfnt) return std::unexpected(std::string("it is not a scalable TrueType or OpenType font"));
        const FT_Error error = FT_Open_Face(library, &args, opened->index, &opened->face);
        opened->throwShortage(error);
        if (error != 0) return std::unexpected(std::format("FreeType cannot read it (error {})", error));
        const FT_Face face = opened->face;
        if (face->num_faces > kMaxFontFaces) return std::unexpected(std::format("it holds {} fonts, more than {}", face->num_faces, kMaxFontFaces));
        if (!FT_IS_SFNT(face) || !FT_IS_SCALABLE(face) || face->units_per_EM == 0) {
            return std::unexpected(std::string("it is not a scalable TrueType or OpenType font"));
        }
        opened->makeShaper();
        if (opened->family.empty() && face->family_name != nullptr) opened->family = face->family_name;
        faces.push_back(std::move(opened));
        return faces.size() - 1;
    }

    std::optional<std::size_t> alreadyOpen(const SystemFont& font) const
    {
        for (std::size_t i = 0; i < faces.size(); ++i) {
            if (faces[i]->path == font.path && faces[i]->index == font.index) return i;
        }
        return std::nullopt;
    }

    std::expected<std::size_t, std::string> openSystem(const SystemFont& font)
    {
        if (const auto known = alreadyOpen(font)) return *known;
        auto opened = std::make_unique<Face>();
        opened->path = font.path;
        opened->index = font.index;
        opened->family = font.family;
        UniqueFd fd(::open(font.path.c_str(), O_RDONLY | O_CLOEXEC));
        struct stat st{};
        if (!fd || ::fstat(fd.get(), &st) != 0) {
            const int error = errno;
            if (isResourceShortage(error)) throw ResourceExhausted(std::format("A font cannot be opened: {}.", resourceShortageReason(error)));
            return std::unexpected(std::format("it cannot be opened ({})", manifest::systemError(error)));
        }
        return open(std::move(opened), std::move(fd), 0, std::uint64_t(st.st_size));
    }

    // Distinct faces the scene's names have opened.
    std::size_t facesNamed() const
    {
        std::set<std::size_t> out;
        for (const Font& font : fonts) out.insert(font.face);
        return out.size();
    }

    struct Named {
        std::size_t face = 0;
        // It goes by the name asked for.
        bool asked = false;
    };
    // The system's closest font to `family` that opens; past the limit on open fonts, the first the scene
    // named where that one is not open already.
    std::expected<Named, std::string> systemNamed(const std::string& family, bool full)
    {
        if (!usable) usable = usableFonts();
        std::string failed = "the system has no font to stand in for it";
        for (;;) {
            const Pattern wanted = wantedFont(*usable, family, false);
            FcFontSet* from = usable.get();
            FcResult result = FcResultNoMatch;
            const Pattern found(FcFontSetMatch(nullptr, &from, 1, wanted.get(), &result));
            if (!found && ranShort(*from, result)) throwFontconfigShortage();
            if (full && (!found || !alreadyOpen(SystemFont(found.get())))) return Named{fonts.front().face, false};
            if (!found) return std::unexpected(std::move(failed));
            const SystemFont font(found.get());
            const auto face = openSystem(font);
            if (face) return Named{*face, named(found.get(), family)};
            failed = std::format("the system's {} does not read: {}", shownName(font.family), face.error());
            if (!forget(font)) return std::unexpected(std::move(failed));
        }
    }

    // Takes a font that does not open out of every list. Whether `usable` had it.
    bool forget(const SystemFont& font)
    {
        bool had = false;
        for (FcFontSet* from : {usable.get(), ranked[0].get(), ranked[1].get()}) {
            if (from == nullptr) continue;
            for (int i = 0; i < from->nfont;) {
                const SystemFont held(from->fonts[i]);
                if (held.path != font.path || held.index != font.index) {
                    ++i;
                    continue;
                }
                FcPatternDestroy(from->fonts[i]);
                std::copy(from->fonts + i + 1, from->fonts + from->nfont, from->fonts + i);
                --from->nfont;
                had = had || from == usable.get();
            }
        }
        return had;
    }

    // The face holding `c`: `own` when it does, or when no system font does either.
    std::size_t faceFor(char32_t c, std::size_t own)
    {
        if (invisible(c) || faces[own]->holds(c)) return own;
        const bool bold = (faces[own]->face->style_flags & FT_STYLE_FLAG_BOLD) != 0;
        if (const auto known = missing.find({c, bold}); known != missing.end()) return known->second.value_or(own);
        const std::optional<std::size_t> found = systemFaceFor(c, bold);
        missing.emplace(std::pair{c, bold}, found);
        return found.value_or(own);
    }

    // The first system font in order of preference that holds `c`.
    std::optional<std::size_t> systemFaceFor(char32_t c, bool bold)
    {
        FontSet& order = ranked[bold];
        if (!order) {
            if (!usable) usable = usableFonts();
            const Pattern wanted = wantedFont(*usable, "", bold);
            FcFontSet* from = usable.get();
            FcResult result = FcResultNoMatch;
            order.reset(FcFontSetSort(nullptr, &from, 1, wanted.get(), FcFalse, nullptr, &result));
            if (!order && ranShort(*from, result)) throwFontconfigShortage();
            if (!order) return std::nullopt;
        }
        for (int i = 0; i < order->nfont;) {
            FcCharSet* held = nullptr;
            if (FcPatternGetCharSet(order->fonts[i], FC_CHARSET, 0, &held) != FcResultMatch || !FcCharSetHasChar(held, c)) {
                ++i;
                continue;
            }
            const SystemFont font(order->fonts[i]);
            const bool wasOpen = alreadyOpen(font).has_value();
            if (!wasOpen && fallbacks.size() >= kMaxFallbackFonts) break;
            const auto face = openSystem(font);
            if (!face) {
                forget(font);
                i = 0;
                continue;
            }
            const bool added = !std::ranges::contains(fallbacks, *face);
            if (added) fallbacks.push_back(*face);
            if (faces[*face]->holds(c)) return *face;
            // Its list of characters was wrong: closed again, so it takes no place from one that serves.
            if (added) fallbacks.pop_back();
            if (!wasOpen) faces.pop_back();
            ++i;
        }
        // Past the limit, one open already, plain or bold.
        const auto open = std::ranges::find_if(fallbacks, [&](std::size_t face) { return faces[face]->holds(c); });
        return open != fallbacks.end() ? std::optional(*open) : std::nullopt;
    }

    // A glyph where shaping put it, in em, the pen starting at 0; `at` is the character it came from.
    struct Placed {
        std::size_t face = 0;
        std::uint32_t id = 0;
        std::size_t at = 0;
        double x = 0;
        double y = 0;
        // To the next, `gap` of it the space between letters after it.
        double advance = 0;
        double gap = 0;
    };

    // Runs of one face, script and level, in the order they lie on the row, shaped one after another from
    // left to right, each glyph whole canvas units after the one before at a font size of `em` (INFERRED:
    // the widths the editor stores), so a row's width does not depend on the size it is drawn at. `letter` canvas units lie
    // between two letters, a letter being what its marks and joiners go with, whichever font each comes from, but none in a
    // joined script and none after the last of a row.
    std::vector<Placed> shape(const Row& row, std::size_t own, double em, double letter)
    {
        std::vector<Placed> out;
        const std::span<const char32_t> text = row.text;
        if (text.empty()) return out;
        // The spaces ending the row go to its line's level; `order` then gives the character at each place.
        std::vector<FriBidiLevel> levels = row.levels;
        std::vector<FriBidiStrIndex> order(text.size());
        std::iota(order.begin(), order.end(), 0);
        if (fribidi_reorder_line(0, row.types.data(), FriBidiStrIndex(text.size()), 0, row.direction, levels.data(), nullptr, order.data()) == 0) {
            throwOrderShortage();
        }
        hb_unicode_funcs_t* unicode = hb_unicode_funcs_get_default();
        const auto strong = [&](char32_t c) -> std::optional<hb_script_t> {
            const hb_script_t script = hb_unicode_script(unicode, c);
            if (script == HB_SCRIPT_COMMON || script == HB_SCRIPT_INHERITED || script == HB_SCRIPT_UNKNOWN) return std::nullopt;
            return script;
        };
        const std::unique_ptr<hb_buffer_t, decltype(&hb_buffer_destroy)> buffer(hb_buffer_create(), hb_buffer_destroy);
        double pen = 0;
        struct Run {
            std::size_t begin = 0;
            std::size_t end = 0;
            std::size_t face = 0;
            std::optional<hb_script_t> script;
        };
        // How far the letter goes back at most, over the runs its marks may be in.
        double wide = 0;
        const auto emit = [&](const Run& run) {
            const auto& [begin, end, face, script] = run;
            hb_buffer_clear_contents(buffer.get());
            static_assert(sizeof(char32_t) == sizeof(std::uint32_t));
            // The whole text as context, which letters either side of a cut are shaped by.
            hb_buffer_add_utf32(buffer.get(), reinterpret_cast<const std::uint32_t*>(text.data()), int(text.size()), unsigned(begin),
                                int(end - begin));
            hb_buffer_set_direction(buffer.get(), FRIBIDI_LEVEL_IS_RTL(levels[begin]) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
            if (script) hb_buffer_set_script(buffer.get(), *script);
            hb_buffer_guess_segment_properties(buffer.get());
            const bool spaced = letter != 0 && !joined(hb_buffer_get_script(buffer.get()));
            // INFERRED: as in web pages, letters that are set apart are not drawn as one.
            static constexpr hb_feature_t kApart[] = {{HB_TAG('l', 'i', 'g', 'a'), 0, HB_FEATURE_GLOBAL_START, HB_FEATURE_GLOBAL_END},
                                                      {HB_TAG('c', 'l', 'i', 'g'), 0, HB_FEATURE_GLOBAL_START, HB_FEATURE_GLOBAL_END}};
            hb_shape(faces[face]->shaper, buffer.get(), spaced ? kApart : nullptr, spaced ? unsigned(std::size(kApart)) : 0);
            faces[face]->throwShortage();
            unsigned count = 0;
            const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buffer.get(), &count);
            const hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(buffer.get(), &count);
            const double unit = 1 / faces[face]->unitsPerEm();
            const bool rightToLeft = FRIBIDI_LEVEL_IS_RTL(levels[begin]);
            if (!spaced) wide = 0;
            for (unsigned i = 0; i < count; ++i) {
                const double advance = std::floor(positions[i].x_advance * unit * em + 1e-6) / em;
                out.push_back({face, infos[i].codepoint, infos[i].cluster, pen + positions[i].x_offset * unit, positions[i].y_offset * unit,
                               advance});
                pen += advance;
                if (!spaced || (i + 1 < count && infos[i + 1].cluster == infos[i].cluster)) {
                    wide += spaced ? advance : 0;
                    continue;
                }
                wide += advance;
                // The mark after it, or read from the right the letter it is on, may be the next run's.
                const std::size_t right = rightToLeft ? infos[i].cluster : i + 1 < count ? infos[i + 1].cluster : end;
                if (right > 0 && right < text.size() && combining(text[right])) continue;
                if (!invisible(text[infos[i].cluster])) {
                    out.back().gap = std::max(letter / em, -wide);
                    out.back().advance += out.back().gap;
                    pen += out.back().gap;
                }
                wide = 0;
            }
        };
        // The stand-in font of the last letter that needed one, and where the next such letter is.
        std::optional<std::size_t> words;
        std::size_t ahead = 0;
        // Asked in the order of the text. A character of no one script that `own` lacks comes from the font
        // of the words before it, else of those after it, where that holds it, rather than from whichever
        // font is found for it alone.
        const auto faceAt = [&](std::size_t i) {
            const char32_t c = text[i];
            if (strong(c)) {
                const std::size_t face = faceFor(c, own);
                if (face != own) words = face;
                return face;
            }
            if (!invisible(c) && !combining(c) && !faces[own]->holds(c)) {
                if (words && faces[*words]->holds(c)) return *words;
                ahead = std::max(ahead, i);
                while (ahead < text.size() && !(strong(text[ahead]) && faceFor(text[ahead], own) != own)) ++ahead;
                if (ahead < text.size()) {
                    if (const std::size_t next = faceFor(text[ahead], own); faces[next]->holds(c)) return next;
                }
            }
            return faceFor(c, own);
        };
        std::vector<Run> runs;
        // Of each character, its place in `runs`.
        std::vector<std::size_t> runOf(text.size());
        for (std::size_t begin = 0; begin < text.size();) {
            const std::size_t face = faceAt(begin);
            std::optional<hb_script_t> script = strong(text[begin]);
            std::size_t end = begin + 1;
            for (; end < text.size() && levels[end] == levels[begin]; ++end) {
                const char32_t c = text[end];
                const auto next = strong(c);
                // A mark or space goes with what it follows, where that font has it. Digits and punctuation
                // the scene's font has do not: it draws its own.
                const bool follows = !next && (invisible(c) || ((space(c) || combining(c)) && faces[face]->holds(c)));
                if (!follows && faceAt(end) != face) break;
                if (next && script && *next != *script) break;
                if (next) script = next;
            }
            // A mark alone is of its letter's script, which says whether space may part the letters.
            if (!script && letter != 0) {
                if (const std::size_t of = letterStart(text, begin, 0); of < begin) script = strong(text[of]);
            }
            // A number or mark cut off from right-to-left words is still written in their script.
            if (!script && levels[begin] > 0 && !runs.empty()) script = runs.back().script;
            std::fill(runOf.begin() + std::ptrdiff_t(begin), runOf.begin() + std::ptrdiff_t(end), runs.size());
            runs.push_back({begin, end, face, script});
            begin = end;
        }
        // A run is of one level, so its characters lie together wherever the row's order puts them.
        for (std::size_t place = 0; place < order.size();) {
            const Run& run = runs[runOf[std::size_t(order[place])]];
            emit(run);
            place += run.end - run.begin;
        }
        if (!out.empty()) out.back().advance -= std::exchange(out.back().gap, 0);
        return out;
    }

    // The glyph's outline in font units, until the face's next one is loaded; null for a space, or for one
    // that does not read.
    static FT_Outline* outlineOf(Face& from, std::uint32_t id)
    {
        const FT_Error error = FT_Load_Glyph(from.face, id, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP);
        from.throwShortage(error);
        if (error != 0 || from.face->glyph->format != FT_GLYPH_FORMAT_OUTLINE || from.face->glyph->outline.n_points == 0) return nullptr;
        return &from.face->glyph->outline;
    }

    // Face::ink's.
    const std::optional<TextBox>& inkOf(std::size_t face, std::uint32_t id) const
    {
        Face& from = *faces[face];
        if (const auto known = from.ink.find(id); known != from.ink.end()) return known->second;
        std::optional<TextBox> ink;
        if (FT_Outline* outline = outlineOf(from, id)) {
            FT_BBox box{};
            FT_Outline_Get_CBox(outline, &box);
            const double unit = 1 / from.unitsPerEm();
            ink = TextBox{box.xMin * unit, box.yMin * unit, box.xMax * unit, box.yMax * unit};
        }
        return from.ink.emplace(id, ink).first->second;
    }

    // Where the last glyph's ink ends, as the editor measures a row; the pen's end for a row of spaces.
    double widthOf(std::span<const Placed> row) const
    {
        double pen = 0;
        std::optional<double> ink;
        for (const Placed& glyph : row) {
            if (const auto box = inkOf(glyph.face, glyph.id)) ink = std::max(ink.value_or(0), glyph.x + box->x1);
            pen += glyph.advance;
        }
        return ink.value_or(pen);
    }

    // `size.width` times `finer` pixels a row, `rows` of them from `top` on, of how much of each the glyphs cover, in a picture
    // `finer` times the size of `size`.
    void letters(const TextLayout& layout, const TextPictureShape& size, std::uint32_t finer, std::size_t top, std::size_t rows,
                 std::vector<std::uint8_t>& out) const
    {
        const std::size_t width = std::size_t(size.width) * finer;
        const std::size_t bottom = std::size_t(size.height) * finer - top - rows;
        const double scale = size.pixelsPerUnit() * finer;
        out.assign(width * rows, 0);
        for (std::size_t left = 0; left < width; left += kMostAcross) {
            Canvas canvas{out.data() + left, int(std::min(kMostAcross, width - left)), int(rows), width};
            for (const TextLayout::Glyph& glyph : layout.glyphs) {
                const double x = (glyph.x - size.rect.x0) * scale;
                const double y = (glyph.y - size.rect.y0) * scale;
                const std::optional<TextBox>& ink = inkOf(glyph.face, glyph.id);
                const double em = layout.em * scale;
                if (!ink || x + ink->x1 * em < double(left) - 1 || x + ink->x0 * em > double(left + kMostAcross) + 1 ||
                    y + ink->y1 * em < double(bottom) - 1 || y + ink->y0 * em > double(bottom + rows) + 1) {
                    continue;
                }
                Face& from = *faces[glyph.face];
                FT_Outline* loaded = outlineOf(from, glyph.id);
                if (loaded == nullptr) continue;
                FT_Outline& outline = *loaded;
                // Font units to 26.6 pixels: straight from the outline, unhinted, so the picture is the layout's
                // at every size.
                const double pixels = em / from.unitsPerEm();
                for (int i = 0; i < outline.n_points; ++i) {
                    outline.points[i].x = std::lround((outline.points[i].x * pixels + x) * 64) - FT_Pos(left * 64);
                    outline.points[i].y = std::lround((outline.points[i].y * pixels + y) * 64) - FT_Pos(bottom * 64);
                }
                FT_Raster_Params params{};
                params.flags = FT_RASTER_FLAG_AA | FT_RASTER_FLAG_DIRECT | FT_RASTER_FLAG_CLIP;
                params.gray_spans = spans;
                params.user = &canvas;
                params.clip_box = {0, 0, canvas.width, canvas.height};
                from.throwShortage(FT_Outline_Render(library, &outline, &params));
            }
        }
    }

    // `out`'s letters, the mean over the pixels of a picture `finer` times its size, and to `reach` pixels of `out` how far
    // each of its own lies from their edges, found in that picture: only where the words lie is there one, and of it no
    // more is held at a time than a band of rows and the edges. So its cost goes by the words, whatever the room around them.
    void distances(TextPicture& out, const TextLayout& layout, float reach, std::uint32_t finer) const
    {
        const double scale = out.pixelsPerUnit();
        // From the picture's left and top, a pixel around the words.
        const auto from = [](double at, std::uint32_t most) { return std::uint32_t(std::clamp(std::floor(at) - 1, 0.0, double(most - 1))); };
        const auto to = [](double at, std::uint32_t least, std::uint32_t most) {
            return std::uint32_t(std::clamp(std::ceil(at) + 1, double(least) + 1, double(most)));
        };
        const std::uint32_t left = from((layout.ink.x0 - out.rect.x0) * scale, out.width), top = from((out.rect.y1 - layout.ink.y1) * scale, out.height);
        const std::uint32_t right = to((layout.ink.x1 - out.rect.x0) * scale, left, out.width);
        const std::uint32_t bottom = to((out.rect.y1 - layout.ink.y0) * scale, top, out.height);
        const TextPictureShape words{right - left, bottom - top,
                                     {out.rect.x0 + left / scale, out.rect.y1 - bottom / scale, out.rect.x0 + right / scale, out.rect.y1 - top / scale}, {}};

        const std::size_t width = std::size_t(words.width) * finer;
        const std::size_t most = std::max<std::size_t>(kBandPixels / width / finer, 1);
        const float share = 1.0f / float(finer * finer);
        Edges edges{.width = width};
        std::vector<std::uint8_t> band, above(width, 0);
        std::vector<std::uint32_t> covers(words.width);
        out.coverage.assign(std::size_t(out.width) * out.height, 0);
        for (std::size_t first = 0; first < words.height; first += most) {
            const std::size_t rows = std::min<std::size_t>(most, words.height - first);
            letters(layout, words, finer, first * finer, rows * finer, band);
            for (std::size_t y = 0; y < rows * finer; ++y) edges.add(y > 0 ? &band[(y - 1) * width] : above.data(), &band[y * width]);
            std::copy(band.end() - std::ptrdiff_t(width), band.end(), above.begin());
            for (std::size_t row = 0; row < rows; ++row) {
                std::ranges::fill(covers, 0u);
                for (std::size_t y = row * finer; y < (row + 1) * finer; ++y) {
                    const std::uint8_t* each = &band[y * width];
                    for (std::uint32_t& sum : covers) {
                        for (std::uint32_t k = 0; k < finer; ++k) sum += *each++;
                    }
                }
                std::uint8_t* to = &out.coverage[(top + first + row) * out.width + left];
                for (const std::uint32_t sum : covers) *to++ = std::uint8_t(float(sum) * share + 0.5f);
            }
        }
        out.inside.resize(out.coverage.size());
        const Samples at{-std::ptrdiff_t(left) * finer, -std::ptrdiff_t(top) * finer, finer, out.width, out.height};
        eachInside(edges, at, reach * float(finer), [&](std::size_t y, const std::vector<float>& inside) {
            std::ranges::transform(inside, &out.inside[y * out.width], [&](float pixels) { return halfFloat(pixels / float(finer)); });
        });
    }

    // Adds the line `whole` to `rows`, up to `most` of them, in rows no wider than `limit` em, broken between
    // words, or inside one wider than a row. The last of `most` takes as many characters as fit it, broken
    // word or not (INFERRED: 2902406982 animates a one-row limit so the dots after its words come one by
    // one). Answers how many of the line's characters found a row.
    std::size_t wrap(const Row& whole, std::size_t own, double em, double letter, double limit, std::size_t most, std::vector<Row>& rows)
    {
        const std::span<const char32_t> line = whole.text;
        // Of each character, and what of it is only there while another follows on its row.
        std::vector<double> advances(line.size(), 0), gaps(line.size(), 0);
        for (const Placed& glyph : shape(whole, own, em, letter)) {
            advances[glyph.at] += glyph.advance;
            gaps[glyph.at] += glyph.gap;
        }
        std::size_t begin = 0;
        // The one on a row's right end: the last read, or the first of a line read from there; what has no width is passed over
        // for the letter it goes with.
        const auto rightmost = [&](std::size_t last) {
            const auto nothing = [&](std::size_t i) { return advances[i] == 0 && gaps[i] == 0; };
            if (FRIBIDI_IS_RTL(whole.direction)) {
                std::size_t first = begin;
                while (first < last && nothing(first)) ++first;
                return first;
            }
            while (last > begin && nothing(last)) --last;
            return last;
        };
        // Letters that are set apart keep their marks where a row breaks.
        const auto letterOf = [&](std::size_t i) { return letter != 0 ? letterStart(line, i, begin) : i; };
        std::optional<std::size_t> lastBreak;
        double width = 0;
        const auto push = [&](std::size_t end) {
            std::size_t last = end;
            double wide = std::accumulate(advances.begin() + std::ptrdiff_t(begin), advances.begin() + std::ptrdiff_t(end), 0.0);
            // A direction mark goes only with the spaces before it that pass the limit.
            while (last > begin && (space(line[last - 1]) || (directionMark(line[last - 1]) && wide - gaps[rightmost(last - 1)] > limit))) wide -= advances[--last];
            rows.push_back(whole.part(begin, last));
        };
        for (std::size_t i = 0; i < line.size() && rows.size() < most; ++i) {
            width += advances[i];
            // Again when what went to the next row of a broken word is itself wider than a row.
            while (width - gaps[rightmost(i)] > limit && letterOf(i) > begin && !space(line[i]) && !directionMark(line[i]) && rows.size() < most) {
                const std::size_t next = rows.size() + 1 == most ? letterOf(i) : lastBreak.value_or(letterOf(i));
                push(next);
                begin = next;
                lastBreak.reset();
                width = 0;
                for (std::size_t k = begin; k <= i; ++k) width += advances[k];
            }
            if (breaksAfter(line, i) && letterOf(i + 1) == i + 1) lastBreak = i + 1;
        }
        if (rows.size() == most) return begin;
        push(line.size());
        return line.size();
    }
};

TextFonts::TextFonts() : m(std::make_unique<Impl>())
{
    if (FT_Init_FreeType(&m->library) != 0) throw ResourceExhausted("FreeType could not start.");
}

TextFonts::~TextFonts() = default;

std::expected<std::size_t, std::string> TextFonts::font(const SceneFiles& files, const std::string& name)
{
    if (const auto known = m->byName.find(name); known != m->byName.end()) return known->second;
    const auto add = [&](std::size_t face, std::string standIn) {
        m->fonts.push_back({face, std::move(standIn)});
        return m->fonts.size() - 1;
    };
    // Names past these share one system font, so that neither the names kept nor the fonts grow with them.
    if (m->byName.size() >= kMaxFontNames) {
        if (!m->pastNames) {
            std::fprintf(stderr, "SceneRenderer: the scene's text names more than %zu fonts; the rest are drawn in a system font\n",
                         kMaxFontNames);
            const auto system = m->systemNamed({}, m->facesNamed() >= kMaxSceneFonts);
            if (system) {
                m->pastNames = add(system->face, std::format("fonts past the scene's first {} in {}", kMaxFontNames,
                                                             shownName(m->faces[system->face]->family)));
            } else {
                m->pastNames = std::unexpected(std::format("the scene names more than {} fonts, and {}", kMaxFontNames, system.error()));
            }
        }
        return *m->pastNames;
    }
    const auto found = [&]() -> std::expected<std::size_t, std::string> {
        const bool full = m->facesNamed() >= kMaxSceneFonts;
        std::string family;
        // Why the scene's own file is not used, when there is one.
        std::string refused;
        if (name.starts_with(kSystemFont)) {
            family = name.substr(kSystemFont.size());
        } else {
            if (full) {
                refused = std::format("the scene's text names more than {} fonts", kMaxSceneFonts);
            } else if (auto file = files.open(name, kMaxFontFileBytes)) {
                const auto face = m->open(std::make_unique<Face>(), std::move(file->fd), file->offset, file->size);
                if (face) return add(*face, {});
                refused = face.error();
            } else if (file.error().kind == SceneFiles::Failure::Kind::Refused) {
                refused = file.error().reason;
            }
            // The file's own name is what is known of it.
            family = name.substr(name.rfind('/') + 1);
            if (const std::size_t dot = family.rfind('.'); dot != std::string::npos && dot > 0) family.resize(dot);
        }
        // Past the limit once, as a scene may name thousands.
        if (!refused.empty() && !(full && std::exchange(m->fullLogged, true))) {
            std::fprintf(stderr, "SceneRenderer: the scene's font %s is not used: %s\n", sanitizeForLog(name, 256).c_str(),
                         sanitizeForLog(refused, 512, LogFraming::Bare).c_str());
        }
        const auto system = m->systemNamed(family, full);
        if (!system) {
            return std::unexpected(std::format("{} {}, and {}", shownName(family), refused.empty() ? "is not found" : "cannot be used",
                                               system.error()));
        }
        if (system->asked && refused.empty()) return add(system->face, {});
        return add(system->face, std::format("{} in {}{}", shownName(family), shownName(m->faces[system->face]->family),
                                             refused.empty() ? "" : " as its own file cannot be used"));
    }();
    return m->byName.emplace(name, found).first->second;
}

const std::string& TextFonts::standIn(std::size_t font) const { return m->fonts.at(font).standIn; }

std::vector<std::string> TextFonts::substitutes(std::size_t font, const TextLayout& layout) const
{
    std::set<std::size_t> others;
    for (const TextLayout::Glyph& glyph : layout.glyphs) others.insert(glyph.face);
    others.erase(m->fonts.at(font).face);
    std::vector<std::string> out;
    for (const std::size_t face : others) {
        std::string family = shownName(m->faces[face]->family);
        if (!std::ranges::contains(out, family)) out.push_back(std::move(family));
    }
    return out;
}

TextLayout TextFonts::lay(std::size_t font, const TextStyle& style, std::string_view words)
{
    TextLayout out;
    out.em = std::clamp(std::isfinite(style.pointSize) ? style.pointSize : 0.0, 0.0, kMaxPointSize) * kPixelsPerPoint;
    if (!(out.em > 0)) return out;
    const std::size_t own = m->fonts.at(font).face;
    const std::size_t most =
        style.maxRows ? std::size_t(std::clamp(std::floor(*style.maxRows), 1.0, double(kMaxTextRows - 1))) : kMaxTextRows - 1;

    const std::vector<char32_t> text = charactersOf(words);
    std::vector<Row> rows;
    // Wider by more than a row's summed widths can be off by rounding (some 1e-12 of it), so that one exactly as wide fits.
    const double limit = style.maxWidth ? std::max(*style.maxWidth, 1.0) / out.em * (1 + 1e-9) : 0;
    const auto apart = [&style](std::size_t way) {
        return std::isfinite(style.spacing[way]) ? std::clamp(style.spacing[way], -kMaxPadding, kMaxPadding) : 0.0;
    };
    const double letter = apart(0);
    // The first character not in a row yet; past the end once the last line is.
    std::size_t begin = 0;
    while (begin <= text.size() && rows.size() < most) {
        const auto end = std::size_t(std::find(text.begin() + std::ptrdiff_t(begin), text.end(), U'\n') - text.begin());
        Row line = lineOf(std::span(text.data() + begin, end - begin));
        if (style.maxWidth) {
            if (const std::size_t shown = m->wrap(line, own, out.em, letter, limit, most, rows); shown < line.text.size()) {
                begin += shown;
                break;
            }
        } else {
            rows.push_back(std::move(line));
        }
        begin = end + 1;
    }
    // Only words left out are marked, not blank rows.
    const bool cut = shows(std::span(text).subspan(std::min(begin, text.size())));

    std::vector<std::vector<Impl::Placed>> placed;
    for (const Row& row : rows) placed.push_back(m->shape(row, own, out.em, letter));
    if (cut && style.ellipsis) {
        // As many of its characters as leave the ellipsis room, halving in on how many: a font's ink may
        // run far past its advances, so the row may be much too wide.
        const auto marked = [&](std::size_t characters) {
            const std::vector<char32_t>& from = rows.back().text;
            if (letter != 0 && characters < from.size()) characters = letterStart(from, characters, 0);
            Row row = rows.back().part(0, characters);
            row.append(kEllipsis);
            return m->shape(row, own, out.em, letter);
        };
        const auto fits = [&](const std::vector<Impl::Placed>& row) { return !style.maxWidth || m->widthOf(row) <= limit; };
        std::size_t tooMany = rows.back().text.size();
        placed.back() = marked(tooMany);
        if (!fits(placed.back())) {
            std::size_t enough = 0;
            placed.back() = marked(enough);
            while (tooMany - enough > 1) {
                const std::size_t middle = enough + (tooMany - enough) / 2;
                if (auto row = marked(middle); fits(row)) {
                    enough = middle;
                    placed.back() = std::move(row);
                } else {
                    tooMany = middle;
                }
            }
        }
    }

    const FT_Face face = m->faces[own]->face;
    const double unit = out.em / m->faces[own]->unitsPerEm();
    // FreeType's height is from baseline to baseline: what it has over the ascent and descent is the
    // font's line gap, which lies only between rows. INFERRED: the box's padding starts at the first
    // row's ascent and the last one's descent too.
    const double ascent = face->ascender * unit;
    const double height = std::max(std::max<double>(face->height, 1) * unit + apart(1), 0.0);
    const double total = height * double(rows.size() - 1) + std::max<double>(face->ascender - face->descender, 1) * unit;
    const double top = before(style.vertical, total);
    double widest = 0;
    bool any = false;
    for (std::size_t r = 0; r < placed.size(); ++r) {
        const double width = m->widthOf(placed[r]) * out.em;
        widest = std::max(widest, width);
        const double x0 = -before(style.horizontal, width);
        const double baseline = top - height * double(r) - ascent;
        for (const Impl::Placed& glyph : placed[r]) {
            const std::optional<TextBox>& ink = m->inkOf(glyph.face, glyph.id);
            if (!ink) continue;
            const double x = x0 + glyph.x * out.em;
            const double y = baseline + glyph.y * out.em;
            out.glyphs.push_back({glyph.face, glyph.id, x, y});
            const TextBox at{x + ink->x0 * out.em, y + ink->y0 * out.em, x + ink->x1 * out.em, y + ink->y1 * out.em};
            out.ink = any ? TextBox{std::min(out.ink.x0, at.x0), std::min(out.ink.y0, at.y0), std::max(out.ink.x1, at.x1),
                                    std::max(out.ink.y1, at.y1)}
                          : at;
            any = true;
        }
    }
    // Of a font that sets them kilometres apart none could be made out, and one's picture would lie over all else.
    if (std::max(out.ink.x1 - out.ink.x0, out.ink.y1 - out.ink.y0) > kMostInk) {
        out.glyphs.clear();
        out.ink = {};
    }
    const double x0 = -before(style.horizontal, widest);
    const double padX = std::clamp(style.padding[0], 0.0, kMaxPadding);
    const double padY = std::clamp(style.padding[1], 0.0, kMaxPadding);
    out.box = {x0 - padX, top - total - padY, x0 + widest + padX, top + padY};
    return out;
}

TextLook TextLook::bounded() const
{
    const auto within = [](double length, double least) { return std::isfinite(length) ? std::clamp(length, least, kMaxTextReach) : 0.0; };
    TextLook out{within(outline, 0), within(blur, 0), std::nullopt, moves};
    if (shadow) out.shadow = {within(shadow->blur, 0), {within(shadow->offset[0], -kMaxTextReach), within(shadow->offset[1], -kMaxTextReach)}};
    return out;
}

double roomFor(double length) { return double(std::bit_ceil(std::uint32_t(std::ceil(std::max(length, kLeastRoom))))); }

TextBox TextLayout::covered(const TextLook& look) const
{
    TextBox all{std::min(box.x0, ink.x0), std::min(box.y0, ink.y0), std::max(box.x1, ink.x1), std::max(box.y1, ink.y1)};
    if (empty()) return all;
    // The ink, by as much on every side, moved right and down.
    const auto add = [&](double more, const Vec2& by) {
        all = {std::min(all.x0, ink.x0 - more + by[0]), std::min(all.y0, ink.y0 - more - by[1]), std::max(all.x1, ink.x1 + more + by[0]),
               std::max(all.y1, ink.y1 + more - by[1])};
    };
    add(look.outline + look.blur, {});
    if (look.shadow) add(look.outline + look.shadow->blur, look.shadow->offset);
    return all;
}

TextPictureShape::Painted TextPictureShape::painted(const TextLayout& layout, const TextLook& look) const
{
    if (!reach) return {0, 0, double(width), double(height), rect};
    const TextBox all = layout.covered(look);
    const double scale = pixelsPerUnit();
    const double x0 = std::floor((all.x0 - rect.x0) * scale) - 1, x1 = std::ceil((all.x1 - rect.x0) * scale) + 1;
    const double y0 = std::floor((rect.y1 - all.y1) * scale) - 1, y1 = std::ceil((rect.y1 - all.y0) * scale) + 1;
    return {x0, y0, x1 - x0, y1 - y0,
            {rect.x0 + x0 / scale, rect.y1 - y1 / scale, rect.x0 + x1 / scale, rect.y1 - y0 / scale}};
}

TextPictureShape TextFonts::measure(const TextLayout& layout, double pixelsPerUnit, std::uint32_t maxSide, const TextLook& look)
{
    const bool plain = look.plain() && !look.moves;
    // Room for more than a look reaches now is taken only as far as it costs the words no sharpness.
    const double least = look.moves ? std::max(look.reach() * kLeastSpare, kLeastRoom) : look.reach() + kBeside;
    const double most = look.moves ? std::max(roomFor(look.reach()), least) : least;
    const double side = std::min(maxSide, kMaxTextPictureSide);
    double reach = most;
    // Each pass brings a picture past a bound under it, but for the edges' rounding.
    for (double scale = std::max(pixelsPerUnit, 1e-6);;) {
        const TextBox& ink = layout.ink;
        const TextBox all = plain ? layout.covered({}) : TextBox{ink.x0 - reach, ink.y0 - reach, ink.x1 + reach, ink.y1 + reach};
        const double x0 = std::floor(all.x0 * scale) - 1;
        const double y0 = std::floor(all.y0 * scale) - 1;
        const double width = std::ceil(all.x1 * scale) + 1 - x0;
        const double height = std::ceil(all.y1 * scale) + 1 - y0;
        const double over = std::max({width / side, height / side, std::sqrt(width * height / double(kMaxTextPicturePixels))});
        if (!(over > 1)) {
            return {std::uint32_t(width), std::uint32_t(height), {x0 / scale, y0 / scale, (x0 + width) / scale, (y0 + height) / scale},
                    plain ? std::nullopt : std::optional(reach)};
        }
        if (reach > least) {
            reach = reach - least > 1 ? (reach + least) / 2 : least;
        } else {
            scale *= std::min(1 / over, 0.99);
            reach = most;
        }
    }
}

TextPicture TextFonts::draw(const TextLayout& layout, double pixelsPerUnit, std::uint32_t maxSide, const TextLook& look) const
{
    TextPicture out{measure(layout, pixelsPerUnit, maxSide, look), {}, {}};
    if (!out.reach) {
        m->letters(layout, out, 1, 0, out.height, out.coverage);
        return out;
    }
    // Of small letters the edges are found in a larger picture: strokes thinner than a pixel have none in this one. By their
    // size alone, or the picture's would decide whether a stroke is there.
    const double scale = out.pixelsPerUnit();
    std::uint32_t finer = 1;
    while (finer < kMostFiner && layout.em * scale * finer < kFineEm) finer += 2;
    // Told all over the picture, not only as far as a look reaches: what is clear takes the colour of what it is nearest to.
    m->distances(out, layout, std::hypot(float(out.width), float(out.height)), finer);
    return out;
}

void markOutside(TextPicture& picture, const TextLayout& layout)
{
    const TextBox &box = layout.box, &ink = layout.ink, &rect = picture.rect;
    if (layout.empty() || !(box.x1 > box.x0) || !(box.y1 > box.y0)) return;
    // The box in the picture's pixels, and how many of them lie past each side of it.
    const double scale = picture.pixelsPerUnit();
    const double left = (box.x0 - rect.x0) * scale, right = (box.x1 - rect.x0) * scale;
    const double top = (rect.y1 - box.y1) * scale, bottom = (rect.y1 - box.y0) * scale;
    const std::size_t width = picture.width, height = picture.height;
    const auto past = [](double length, std::size_t most) { return std::size_t(std::clamp(std::ceil(length), 0.0, double(most))); };
    const std::size_t toLeft = past(left, width), toRight = past(double(width) - right, width);
    const std::size_t above = past(top, height), below = past(double(height) - bottom, height);
    const auto reach = float(std::hypot(std::max(toLeft, toRight), std::max(above, below)) + 1);
    // Marks the pixels of `side` by the letters in `from`.
    struct Part {
        std::size_t x, y, width, height;
    };
    std::vector<std::uint8_t> before, row;
    const auto mark = [&](const Part& side, const Part& from) {
        Edges edges{.width = from.width};
        before.assign(from.width, 0);
        row.resize(from.width);
        for (std::size_t y = from.y; y < from.y + from.height; ++y) {
            const std::uint8_t* covers = &picture.coverage[y * width + from.x];
            std::transform(covers, covers + from.width, row.begin(), [](std::uint8_t cover) { return std::uint8_t(cover > kClearNearWords ? 255 : 0); });
            edges.add(before.data(), row.data());
            std::swap(before, row);
        }
        const Samples at{std::ptrdiff_t(side.x) - std::ptrdiff_t(from.x), std::ptrdiff_t(side.y) - std::ptrdiff_t(from.y), 1, side.width, side.height};
        eachInside(edges, at, reach, [&](std::size_t y, const std::vector<float>& inside) {
            const double down = double(side.y + y) + 0.5, high = std::max({top - down, down - bottom, 0.0});
            std::uint8_t* covers = &picture.coverage[(side.y + y) * width + side.x];
            for (std::size_t x = 0; x < side.width; ++x) {
                const double across = double(side.x + x) + 0.5, wide = std::max({left - across, across - right, 0.0});
                if (covers[x] == 0 && inside[x] > -std::sqrt(wide * wide + high * high)) covers[x] = kClearNearWords;
            }
        });
    };
    // What lies past one side and nearer to letters than to the box has them within twice that side's width of the picture's
    // edge; in a corner, that holds for one of its two sides.
    const std::size_t across = std::min(2 * toLeft, width), back = std::min(2 * toRight, width);
    const std::size_t down = std::min(2 * above, height), up = std::min(2 * below, height);
    if (ink.x0 < box.x0 && toLeft > 0) mark({0, 0, toLeft, height}, {0, 0, across, height});
    if (ink.x1 > box.x1 && toRight > 0) mark({width - toRight, 0, toRight, height}, {width - back, 0, back, height});
    if (ink.y1 > box.y1 && above > 0) mark({0, 0, width, above}, {0, 0, width, down});
    if (ink.y0 < box.y0 && below > 0) mark({0, height - below, width, below}, {0, height - up, width, up});
}

std::uint16_t halfFloat(float value)
{
    const auto bits = std::bit_cast<std::uint32_t>(value);
    const std::uint32_t size = bits & 0x7fffffff, least = 113u << 23, bias = 112u << 23;
    return std::uint16_t((bits >> 16 & 0x8000) | (size < least ? 0 : (size - bias + 0x1000) >> 13));
}

static float fromHalf(std::uint16_t half)
{
    const std::uint32_t size = half & 0x7fffu;
    const float out = size == 0 ? 0 : std::bit_cast<float>((size << 13) + (112u << 23));
    return (half & 0x8000) != 0 ? -out : out;
}

TextPainter::TextPainter(const TextPicture& picture, const TextLook& look, const TextColors& colors) : m_picture(picture), m_colors(colors)
{
    const double scale = picture.pixelsPerUnit();
    m_outline = float(look.outline * scale);
    m_blur = float(look.blur * scale);
    if (!look.shadow) return;
    m_shadowBlur = float(look.shadow->blur * scale);
    m_shadowOff = {std::lround(look.shadow->offset[0] * scale), std::lround(look.shadow->offset[1] * scale)};
}

std::optional<std::size_t> TextPainter::pixel(std::ptrdiff_t x, std::ptrdiff_t y) const
{
    if (x < 0 || y < 0 || x >= std::ptrdiff_t(m_picture.width) || y >= std::ptrdiff_t(m_picture.height)) return std::nullopt;
    return std::size_t(y) * m_picture.width + std::size_t(x);
}

// Of the letters with their outline, their edge softened by `blur`.
double TextPainter::within(std::optional<std::size_t> pixel, float outline, float blur) const
{
    return pixel ? double(covered(fromHalf(m_picture.inside[*pixel]) + outline, blur)) : 0.0;
}

std::array<double, 4> TextPainter::at(std::ptrdiff_t x, std::ptrdiff_t y) const
{
    const auto here = pixel(x, y);
    const double fill = m_blur > 0 ? within(here, 0, m_blur) : here ? m_picture.coverage[*here] / 255.0 : 0;
    const double letters = m_outline > 0 ? std::max(within(here, m_outline, m_blur), fill) : fill;
    double shadow = 0;
    if (m_shadowBlur && letters < 1) {
        shadow = std::clamp(within(pixel(x - m_shadowOff[0], y - m_shadowOff[1]), m_outline, *m_shadowBlur) * m_colors.shadow[3], 0.0, 1.0) * (1 - letters);
    }
    const double alpha = letters + shadow;
    std::array<double, 4> out{0, 0, 0, alpha};
    if (!(alpha > 0)) return out;
    const double share = letters / alpha;
    for (std::size_t c = 0; c < 3; ++c) {
        const double own = m_outline > 0 ? m_colors.outline[c] + (m_colors.letters[c] - m_colors.outline[c]) * fill : m_colors.letters[c];
        out[c] = m_colors.shadow[c] + (own - m_colors.shadow[c]) * share;
    }
    return out;
}

} // namespace wallpaperx::we
