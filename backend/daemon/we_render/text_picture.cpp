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
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <format>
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
// A font's name in the partly-supported note.
constexpr std::size_t kMaxShownName = 48;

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

// What spans are composed into.
struct Canvas {
    std::uint8_t* pixels;
    int width;
    int height;
};

void spans(int y, int count, const FT_Span* runs, void* user)
{
    const Canvas& canvas = *static_cast<const Canvas*>(user);
    if (y < 0 || y >= canvas.height) return;
    std::uint8_t* row = canvas.pixels + std::size_t(canvas.height - 1 - y) * std::size_t(canvas.width);
    for (int i = 0; i < count; ++i) {
        const int from = std::max<int>(runs[i].x, 0);
        const int to = std::min<int>(runs[i].x + runs[i].len, canvas.width);
        const unsigned add = runs[i].coverage;
        for (int x = from; x < to; ++x) row[x] = std::uint8_t(row[x] + add - (row[x] * add + 127) / 255);
    }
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
        double advance = 0;
    };

    // Runs of one face, script and level, in the order they lie on the row, shaped one after another from
    // left to right, each glyph whole canvas units after the one before at a font size of `em` (INFERRED:
    // the widths the editor stores), so a row's width does not depend on the size it is drawn at.
    std::vector<Placed> shape(const Row& row, std::size_t own, double em)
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
            hb_shape(faces[face]->shaper, buffer.get(), nullptr, 0);
            faces[face]->throwShortage();
            unsigned count = 0;
            const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buffer.get(), &count);
            const hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(buffer.get(), &count);
            const double unit = 1 / faces[face]->unitsPerEm();
            for (unsigned i = 0; i < count; ++i) {
                const double advance = std::floor(positions[i].x_advance * unit * em + 1e-6) / em;
                out.push_back({face, infos[i].codepoint, infos[i].cluster, pen + positions[i].x_offset * unit, positions[i].y_offset * unit,
                               advance});
                pen += advance;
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

    // Adds the line `whole` to `rows`, up to `most` of them, in rows no wider than `limit` em, broken between
    // words, or inside one wider than a row. The last of `most` takes as many characters as fit it, broken
    // word or not (INFERRED: 2902406982 animates a one-row limit so the dots after its words come one by
    // one). Answers how many of the line's characters found a row.
    std::size_t wrap(const Row& whole, std::size_t own, double em, double limit, std::size_t most, std::vector<Row>& rows)
    {
        const std::span<const char32_t> line = whole.text;
        std::vector<double> advances(line.size(), 0);
        for (const Placed& glyph : shape(whole, own, em)) advances[glyph.at] += glyph.advance;
        std::size_t begin = 0;
        std::optional<std::size_t> lastBreak;
        double width = 0;
        const auto push = [&](std::size_t end) {
            std::size_t last = end;
            double wide = std::accumulate(advances.begin() + std::ptrdiff_t(begin), advances.begin() + std::ptrdiff_t(end), 0.0);
            // A direction mark goes only with the spaces before it that pass the limit.
            while (last > begin && (space(line[last - 1]) || (directionMark(line[last - 1]) && wide > limit))) wide -= advances[--last];
            rows.push_back(whole.part(begin, last));
        };
        for (std::size_t i = 0; i < line.size() && rows.size() < most; ++i) {
            width += advances[i];
            // Again when what went to the next row of a broken word is itself wider than a row.
            while (width > limit && i > begin && !space(line[i]) && !directionMark(line[i]) && rows.size() < most) {
                const std::size_t next = rows.size() + 1 == most ? i : lastBreak.value_or(i);
                push(next);
                begin = next;
                lastBreak.reset();
                width = 0;
                for (std::size_t k = begin; k <= i; ++k) width += advances[k];
            }
            if (breaksAfter(line, i)) lastBreak = i + 1;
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
    const double limit = style.maxWidth ? std::max(*style.maxWidth, 1.0) / out.em : 0;
    // The first character not in a row yet; past the end once the last line is.
    std::size_t begin = 0;
    while (begin <= text.size() && rows.size() < most) {
        const auto end = std::size_t(std::find(text.begin() + std::ptrdiff_t(begin), text.end(), U'\n') - text.begin());
        Row line = lineOf(std::span(text.data() + begin, end - begin));
        if (style.maxWidth) {
            if (const std::size_t shown = m->wrap(line, own, out.em, limit, most, rows); shown < line.text.size()) {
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
    for (const Row& row : rows) placed.push_back(m->shape(row, own, out.em));
    if (cut && style.ellipsis) {
        // As many of its characters as leave the ellipsis room, halving in on how many: a font's ink may
        // run far past its advances, so the row may be much too wide.
        const auto marked = [&](std::size_t characters) {
            Row row = rows.back().part(0, characters);
            row.append(kEllipsis);
            return m->shape(row, own, out.em);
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
    const double height = std::max<double>(face->height, 1) * unit;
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
    const double x0 = -before(style.horizontal, widest);
    const double padX = std::clamp(style.padding[0], 0.0, kMaxPadding);
    const double padY = std::clamp(style.padding[1], 0.0, kMaxPadding);
    out.box = {x0 - padX, top - total - padY, x0 + widest + padX, top + padY};
    return out;
}

TextBox TextLayout::covered() const
{
    return {std::min(box.x0, ink.x0), std::min(box.y0, ink.y0), std::max(box.x1, ink.x1), std::max(box.y1, ink.y1)};
}

TextPicture TextFonts::measure(const TextLayout& layout, double pixelsPerUnit, std::uint32_t maxSide)
{
    const TextBox all = layout.covered();
    const double side = std::min(maxSide, kMaxTextPictureSide);
    // Each pass brings a picture past a bound under it, but for the edges' rounding.
    for (double scale = std::max(pixelsPerUnit, 1e-6);;) {
        const double x0 = std::floor(all.x0 * scale) - 1;
        const double y0 = std::floor(all.y0 * scale) - 1;
        const double width = std::ceil(all.x1 * scale) + 1 - x0;
        const double height = std::ceil(all.y1 * scale) + 1 - y0;
        const double over = std::max({width / side, height / side, std::sqrt(width * height / double(kMaxTextPictureBytes))});
        if (over > 1) {
            // Only a font whose glyphs lie kilometres apart.
            if (scale < 1e-5) return {1, 1, {0, 0, 1, 1}, {}};
            scale *= std::min(1 / over, 0.99);
            continue;
        }
        return {std::uint32_t(width), std::uint32_t(height), {x0 / scale, y0 / scale, (x0 + width) / scale, (y0 + height) / scale}, {}};
    }
}

TextPicture TextFonts::draw(const TextLayout& layout, double pixelsPerUnit, std::uint32_t maxSide) const
{
    TextPicture out = measure(layout, pixelsPerUnit, maxSide);
    out.coverage.assign(std::size_t(out.width) * out.height, 0);
    Canvas canvas{out.coverage.data(), int(out.width), int(out.height)};
    const double scale = out.width / (out.rect.x1 - out.rect.x0);
    for (const TextLayout::Glyph& glyph : layout.glyphs) {
        Face& from = *m->faces[glyph.face];
        FT_Outline* loaded = Impl::outlineOf(from, glyph.id);
        if (loaded == nullptr) continue;
        FT_Outline& outline = *loaded;
        // Font units to 26.6 pixels: straight from the outline, unhinted, so the picture is the layout's
        // at every size.
        const double pixels = layout.em * scale / from.unitsPerEm();
        const double x = (glyph.x - out.rect.x0) * scale;
        const double y = (glyph.y - out.rect.y0) * scale;
        for (int i = 0; i < outline.n_points; ++i) {
            outline.points[i].x = std::lround((outline.points[i].x * pixels + x) * 64);
            outline.points[i].y = std::lround((outline.points[i].y * pixels + y) * 64);
        }
        FT_Raster_Params params{};
        params.flags = FT_RASTER_FLAG_AA | FT_RASTER_FLAG_DIRECT | FT_RASTER_FLAG_CLIP;
        params.gray_spans = spans;
        params.user = &canvas;
        params.clip_box = {0, 0, canvas.width, canvas.height};
        from.throwShortage(FT_Outline_Render(m->library, &outline, &params));
    }
    return out;
}

} // namespace wallpaperx::we
