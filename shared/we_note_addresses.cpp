// SPDX-License-Identifier: GPL-3.0-or-later

#include "we_note_addresses.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <ranges>
#include <utility>

namespace wallpaperx::we {

namespace {

using CharacterRange = std::pair<char32_t, char32_t>;

// Outside ASCII, what is not a letter or digit: spaces, punctuation, symbols, arrows, shapes, emoji, and the
// circled numbers and private icons used as bullets. The circled and squared letters some titles are written
// in are letters. A judgement by block, as the standard library knows no classes of characters.
constexpr CharacterRange kSymbols[] = {
    {0x80, 0xA9}, {0xAB, 0xB4}, {0xB6, 0xB9}, {0xBB, 0xBF}, {0xD7, 0xD7}, {0xF7, 0xF7},
    {0x2000, 0x249B}, {0x24EA, 0x2BFF}, {0x2E00, 0x2E7F}, {0x2FF0, 0x3004}, {0x3008, 0x3030}, {0x3036, 0x3037},
    {0x303D, 0x303F}, {0x30FB, 0x30FB}, {0x3200, 0x32FF}, {0xE000, 0xF8FF}, {0xFE00, 0xFE6F}, {0xFEFF, 0xFEFF},
    {0xFF01, 0xFF0F}, {0xFF1A, 0xFF20}, {0xFF3B, 0xFF40}, {0xFF5B, 0xFF65}, {0xFFE0, 0xFFFF},
    {0x1F000, 0x1F10F}, {0x1F18A, 0x1FBFF}, {0xE0000, 0xE007F},
};
// Dashes, arrows, lines, shapes, and the invisible mark after an arrow drawn as an emoji.
constexpr CharacterRange kJoinerRanges[] = {
    {0x2010, 0x2015}, {0x2190, 0x21FF}, {0x2500, 0x25FF}, {0x2794, 0x27BE},
    {0x27F0, 0x27FF}, {0x2900, 0x297F}, {0x2B00, 0x2B11}, {0xFE0E, 0xFE0F},
};
constexpr std::u32string_view kJoiners = U"-|/\\~=+*>_&·•‣․‧⁃−∙⋅〜・＋－／｜～･";
constexpr std::u32string_view kSentenceMarks = U".,;:!?…‼⁇⁈⁉،؛؟۔।、。！，．：；？｡､";
// Those that end nothing, but wait for more.
constexpr std::u32string_view kCommas = U",;،؛、，；､";
// Each opening one before its closing one.
constexpr std::u32string_view kPairs = U"()[]{}<>''\"\"“”‘’«»„“‹›（）［］｛｝＜＞「」『』【】《》〈〉〔〕";
constexpr std::u32string_view kPathStarts = U"/?#";

bool within(const auto& ranges, char32_t code) {
    return std::ranges::any_of(ranges, [code](const CharacterRange& range) { return code >= range.first && code <= range.second; });
}

bool isAsciiLetter(char32_t c) {
    return (c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z');
}
bool isAsciiAlnum(char32_t c) {
    return isAsciiLetter(c) || (c >= U'0' && c <= U'9');
}
bool isDigit(char32_t c) {
    return (c >= U'0' && c <= U'9') || (c >= 0xFF10 && c <= 0xFF19);
}
bool isOfWord(char32_t c) {
    return isLetter(c) || isDigit(c);
}
bool isBlank(char32_t c) {
    return c == U' ' || c == 0xA0 || c == 0x3000 || (c >= 0x2000 && c <= 0x200B);
}
bool isSentenceMark(char32_t c) {
    return kSentenceMarks.contains(c);
}
// Stands between two things to part or join them.
bool isJoiner(char32_t c) {
    return kJoiners.contains(c) || within(kJoinerRanges, c);
}

// What closes the bracket or quote `open`; nothing for any other character.
std::optional<char32_t> closerOf(char32_t open) {
    for (std::size_t at = 0; at < kPairs.size(); at += 2) {
        if (kPairs[at] == open) return kPairs[at + 1];
    }
    return std::nullopt;
}
bool isStraightQuote(char32_t c) {
    return closerOf(c) == c;
}
bool isOpener(char32_t c) {
    return closerOf(c) && !isStraightQuote(c);
}
bool isCloser(char32_t c) {
    return !closerOf(c) && kPairs.contains(c);
}

// What an address goes on through once its path starts: printable ASCII but for quotes and what no address holds.
bool isAddressCharacter(char32_t c) {
    return c > U' ' && c < 0x7F && !std::u32string_view(U"\"'<>\\^`{|}").contains(c);
}
bool isHostCharacter(char32_t c) {
    return isAsciiAlnum(c) || std::u32string_view(U"-._:@%").contains(c);
}

// Whether `text` has `word`, in lower-case ASCII, at `at`, in either case.
bool readsAt(const LabelText& text, std::size_t at, std::u32string_view word) {
    if (at + word.size() > text.size()) return false;
    for (std::size_t k = 0; k < word.size(); ++k) {
        const char32_t c = text[at + k].code;
        if ((c >= U'A' && c <= U'Z' ? c + (U'a' - U'A') : c) != word[k]) return false;
    }
    return true;
}

std::size_t pastBlanks(const LabelText& text, std::size_t at) {
    while (at < text.size() && isBlank(text[at].code)) ++at;
    return at;
}

// Where the host of an address starts, when its "://", or the "www." of one with no scheme, is at `at`.
std::optional<std::size_t> hostStart(const LabelText& text, std::size_t at) {
    if (readsAt(text, at, U"://")) return at + 3;
    const bool startsWord = at == 0 || text[at].afterTag || !isAsciiAlnum(text[at - 1].code);
    if (startsWord && readsAt(text, at, U"www.") && at + 4 < text.size() && isAsciiAlnum(text[at + 4].code)) return at + 4;
    return std::nullopt;
}

// Past the markup written out at `at` to be read, its '<' an entity; `at` when there is none. An address stands in a
// tag only as an attribute's value, so one in angle brackets, alone or among words, is not markup.
std::size_t writtenOutTagEnd(const LabelText& text, std::size_t at) {
    if (text[at].code != U'<' || text[at].written) return at;
    std::size_t close = at + 1;
    while (close < text.size() && text[close].code != U'<' && text[close].code != U'>') ++close;
    if (close == text.size() || text[close].code == U'<') return at;
    std::size_t k = at + 1;
    // A comment or a declaration.
    if (text[k].code == U'!' || text[k].code == U'?') return close + 1;
    if (text[k].code == U'/') ++k;
    if (!isAsciiLetter(text[k].code)) return at;
    while (isAsciiAlnum(text[k].code) || text[k].code == U'-' || (text[k].code == U':' && isAsciiLetter(text[k + 1].code))) ++k;
    if (k != close && text[k].code != U' ' && text[k].code != U'/') return at;
    while (k < close) {
        if (text[k].code != U'=') {
            if (hostStart(text, k)) return at;
            ++k;
            continue;
        }
        k = pastBlanks(text, k + 1);
        const char32_t quote = k < close && isStraightQuote(text[k].code) ? text[k++].code : U' ';
        while (k < close && text[k].code != quote) ++k;
    }
    return close + 1;
}

// How many of the letters `kept` ends in are the scheme of the "://" after it: a web scheme where they end in one,
// wherever tags fall in it, so a word run into it stays, else those since the last tag.
std::size_t schemeLength(const LabelText& kept) {
    for (const std::u32string_view web : {U"https", U"http"}) {
        if (kept.size() >= web.size() && readsAt(kept, kept.size() - web.size(), web)) return web.size();
    }
    std::size_t start = kept.size();
    while (start > 0 && isAsciiLetter(kept[start - 1].code)) {
        --start;
        if (kept[start].afterTag) break;
    }
    return kept.size() - start;
}

// From where on the address with its host at `from` can be over: past the first letter or digit after its host's dot,
// or `from` when that has none up to `full`.
std::size_t hostCanEnd(const LabelText& text, std::size_t from, std::size_t full) {
    const std::size_t host = readsAt(text, from, U"www.") ? from + 4 : from;
    for (std::size_t at = host; at + 1 < full && !kPathStarts.contains(text[at].code) && text[at].code != U':'; ++at) {
        if (at > host && text[at].code == U'.' && isAsciiAlnum(text[at + 1].code)) return at + 2;
    }
    return from;
}

// Whether the element opened by the tags before `at` closes no later than those before the word after `full`.
bool closesWithin(const LabelText& text, std::size_t at, std::size_t full) {
    const std::size_t past = pastBlanks(text, full);
    if (past == text.size()) return true;
    return std::ranges::any_of(text.begin() + std::ptrdiff_t(at) + 1, text.begin() + std::ptrdiff_t(past) + 1,
                               [&](const LabelCharacter& c) { return c.lowest < text[at].depth; });
}

// Whether the address with its host at `from`, which may be over, goes on over the tags before `at`. `full` is where it
// ends were there no tags, `around` how many elements hold all of it so far.
bool goesOnPastTags(const LabelText& text, std::size_t from, std::size_t at, std::size_t full, int around) {
    const LabelCharacter& next = text[at];
    if (next.afterLink) return false;
    // An element that held its start closed inside it: its letters are coloured one by one, or in parts.
    if (around < text[from].depth) return true;
    const auto alnumAt = [&](std::size_t k) { return k < full && isAsciiAlnum(text[k].code); };
    const bool inPath = std::any_of(text.begin() + std::ptrdiff_t(from), text.begin() + std::ptrdiff_t(at),
                                    [](const LabelCharacter& c) { return kPathStarts.contains(c.code); });
    // In no sentence is one of these run into a word.
    if (std::u32string_view(inPath ? U"./?#&=%_~" : U"./?").contains(next.code) && alnumAt(at + 1)) return true;
    const char32_t before = text[at - 1].code;
    if (next.lowest < around || (isSentenceMark(before) && before != U'?')) return false;
    if (next.depth > next.lowest && !closesWithin(text, at, full)) return false;
    if (inPath) return alnumAt(at) || (std::u32string_view(U"-@+").contains(next.code) && alnumAt(at + 1));
    // A host goes on only to another dot or its path.
    std::size_t k = at;
    while (k < full && (isAsciiAlnum(text[k].code) || text[k].code == U'-')) ++k;
    return k < full && (text[k].code == U'.' || text[k].code == U'/') && alnumAt(k + 1);
}

// Past the last character of the address with its host at `from`, the punctuation behind it included.
std::size_t addressRun(const LabelText& text, std::size_t from) {
    std::size_t full = from;
    for (bool inPath = false; full < text.size(); ++full) {
        const char32_t c = text[full].code;
        inPath = inPath || kPathStarts.contains(c);
        if (!(inPath ? isAddressCharacter(c) : isHostCharacter(c))) break;
        // A dot in a host has a name after it; else it is the sentence's.
        if (!inPath && c == U'.' && !(full + 1 < text.size() && isAsciiAlnum(text[full + 1].code))) break;
    }
    if (full == from) return from;
    const std::size_t canEnd = hostCanEnd(text, from, full);
    int around = text[from].depth;
    for (std::size_t at = from; at < full; ++at) {
        if (!text[at].afterTag) continue;
        if (at >= canEnd && !goesOnPastTags(text, from, at, full, around)) return at;
        if (at > from) around = std::min(around, text[at].lowest);
    }
    return full;
}

// Where the address over [from, end) ends: before a closing bracket it did not open, and before the marks of the
// sentence it is in.
std::size_t addressEnd(const LabelText& text, std::size_t from, std::size_t end) {
    std::size_t round = 0;
    std::size_t square = 0;
    for (std::size_t at = from; at < end; ++at) {
        const char32_t c = text[at].code;
        round += c == U'(';
        square += c == U'[';
        if ((c == U')' && round-- == 0) || (c == U']' && square-- == 0)) end = at;
    }
    while (end > from && isSentenceMark(text[end - 1].code)) --end;
    return end;
}

// Whether `kept` ends in a bracket or quote that opens something to come.
bool endsOpen(const LabelText& kept) {
    if (kept.empty()) return false;
    const char32_t last = kept.back().code;
    if (!isStraightQuote(last)) return isOpener(last);
    const char32_t before = kept.size() > 1 ? kept[kept.size() - 2].code : U' ';
    return isBlank(before) || isOpener(before);
}

std::size_t lastTokenStart(const LabelText& kept) {
    std::size_t start = kept.size();
    while (start > 0 && !isBlank(kept[start - 1].code)) --start;
    return start;
}

// Whether punctuation after `kept` has a word there to belong to, not ended by a mark of its own.
bool endsInWord(const LabelText& kept) {
    return !kept.empty() && !isSentenceMark(kept.back().code) && !endsOpen(kept) &&
           std::ranges::any_of(kept | std::views::drop(lastTokenStart(kept)), isOfWord, &LabelCharacter::code);
}

// Where a joiner standing by itself at the end of `kept` starts; its size when there is none, or when it is the line's
// bullet, or closes the frame a line such as "=== Links ===" starts with.
std::size_t looseJoinerStart(const LabelText& kept) {
    const std::size_t start = lastTokenStart(kept);
    const auto codes = kept | std::views::transform(&LabelCharacter::code);
    const auto last = codes | std::views::drop(start);
    const bool frame = last.size() > 1 && std::ranges::equal(last, codes | std::views::take(last.size()));
    return start > 0 && !frame && std::ranges::all_of(last, isJoiner) ? start : kept.size();
}

bool standsAlone(const LabelText& text, std::size_t end) {
    return end == text.size() || isBlank(text[end].code) || isCloser(text[end].code);
}

std::size_t joinersEnd(const LabelText& text, std::size_t at) {
    while (at < text.size() && isJoiner(text[at].code)) ++at;
    return at;
}

// Past the marks at `at` of the sentence `kept` starts; `at` when a ')' that closes nothing makes them a smiley.
std::size_t marksEnd(const LabelText& kept, const LabelText& text, std::size_t at) {
    std::size_t end = at;
    while (end < text.size() && isSentenceMark(text[end].code)) ++end;
    const bool smiley = end < text.size() && text[end].code == U')' &&
                        std::ranges::count(kept, U'(', &LabelCharacter::code) <= std::ranges::count(kept, U')', &LabelCharacter::code);
    return smiley ? at : end;
}

// Past the marks or joiners right behind the address that ended at `end`, or by themselves after a space; `end` when
// there are none.
std::size_t pastLoosePunctuation(const LabelText& kept, const LabelText& text, std::size_t end) {
    const std::size_t at = pastBlanks(text, end);
    const std::size_t marks = marksEnd(kept, text, at);
    if (marks > at) return at == end || standsAlone(text, marks) ? marks : end;
    const std::size_t joiners = joinersEnd(text, at);
    // Run into the word after them, these may be that word's.
    const bool ownWord = joiners > at && std::u32string_view(U"*_~+").contains(text[at].code);
    return joiners > at && (standsAlone(text, joiners) || (at == end && !ownWord)) ? joiners : end;
}

// Where the pair of brackets or quotes `kept` ends inside closes, when `text` has nothing but punctuation from `end` to
// there; nothing else. A space may stand inside brackets only: a quote beside one may be another pair's.
std::optional<std::size_t> pairClose(const LabelText& kept, bool blankBefore, const LabelText& text, std::size_t end) {
    if (kept.empty()) return std::nullopt;
    const std::optional<char32_t> closer = closerOf(kept.back().code);
    const bool quotes = isStraightQuote(kept.back().code);
    if (!closer || (quotes && blankBefore)) return std::nullopt;
    for (; end < text.size() && text[end].code != *closer; ++end) {
        const char32_t c = text[end].code;
        if (!isSentenceMark(c) && (quotes || !(isBlank(c) || isJoiner(c)))) return std::nullopt;
    }
    return end < text.size() ? std::optional(end) : std::nullopt;
}

// Joins `kept` to what follows the address cut out of `text` up to `end`, dropping from both sides what is left with
// nothing to belong to (cutAddresses()), and returns where `text` goes on. `atLeast` is past the end of a tag broken
// around the address. `seam` is where in `kept` the last address was cut out, and set to where this one was.
std::size_t closeUp(LabelText& kept, std::optional<std::size_t>& seam, const LabelText& text, std::size_t end, std::size_t atLeast) {
    // Whether a space stood on either side; one is left.
    bool spaced = false;
    for (;;) {
        if (seam) {
            seam = std::min(*seam, kept.size());
            const auto between = kept | std::views::drop(*seam) | std::views::transform(&LabelCharacter::code);
            if (std::ranges::all_of(between, [](char32_t c) { return isBlank(c) || isSentenceMark(c) || isJoiner(c); })) {
                spaced |= std::ranges::any_of(between, isBlank);
                kept.resize(*seam);
            }
        }
        const std::size_t whole = kept.size();
        while (!kept.empty() && isBlank(kept.back().code)) kept.pop_back();
        const bool blankBefore = kept.size() < whole;
        const std::size_t next = pastBlanks(text, end);
        spaced |= blankBefore || next > end;

        const bool last = next == text.size();
        const bool attached = next == end && !last;
        const bool marks = marksEnd(kept, text, next) > next;
        // A quote or '>' after a space may open or join instead.
        const bool closing = !last && ((isCloser(text[next].code) && (attached || text[next].code != U'>')) ||
                                       (attached && isStraightQuote(text[next].code)));
        const std::size_t joiners = joinersEnd(text, next);
        const bool nothingToJoin = last || closing || marks || (joiners > next && standsAlone(text, joiners));

        if (const std::optional<std::size_t> close = pairClose(kept, blankBefore, text, end)) {
            kept.pop_back();
            end = *close + 1;
        } else if (end < atLeast) {
            end = atLeast;
        } else if (last && endsOpen(kept)) {
            kept.pop_back();
        } else if (const std::size_t joiner = looseJoinerStart(kept); nothingToJoin && joiner < kept.size()) {
            kept.resize(joiner);
        } else if (nothingToJoin && !kept.empty() && kCommas.contains(kept.back().code)) {
            kept.pop_back();
        } else if (const std::size_t past = endsInWord(kept) ? end : pastLoosePunctuation(kept, text, end); past > end) {
            end = past;
        } else {
            seam = kept.size();
            if (kept.empty() || last || closing || (marks && attached) || endsOpen(kept)) return next;
            // Two words the address stood between are not run together, in a script that parts its words.
            constexpr char32_t kFirstUnspaced = 0x2E80;
            const auto spacedScript = [](char32_t c) { return isOfWord(c) && c < kFirstUnspaced; };
            if (spaced || (spacedScript(kept.back().code) && spacedScript(text[next].code))) kept.push_back({.code = U' '});
            return next;
        }
    }
}

// Whether a line an address was cut out of still says something: a number of two digits only counts it in a list.
bool holdsWord(const LabelText& line) {
    return std::ranges::any_of(line, isLetter, &LabelCharacter::code) || std::ranges::count_if(line, isDigit, &LabelCharacter::code) > 2;
}

} // namespace

bool isLetter(char32_t code) {
    if (code < 0x80) return isAsciiLetter(code);
    return !isDigit(code) && !isSentenceMark(code) && !within(kSymbols, code);
}

bool isAddress(std::string_view text) {
    LabelText line;
    for (const char c : text) line.push_back({.code = static_cast<unsigned char>(c)});
    std::size_t at = 0;
    while (at < line.size() && isAsciiLetter(line[at].code) && !hostStart(line, at)) ++at;
    const std::optional<std::size_t> from = at < line.size() ? hostStart(line, at) : std::nullopt;
    return from && *from < line.size() && std::ranges::all_of(line, isAddressCharacter, &LabelCharacter::code);
}

bool cutAddresses(LabelText& line) {
    const LabelText text = std::exchange(line, {});
    LabelText& kept = line;
    std::optional<std::size_t> seam;
    for (std::size_t i = 0; i < text.size();) {
        if (const std::size_t end = writtenOutTagEnd(text, i); end != i) {
            kept.insert(kept.end(), text.begin() + std::ptrdiff_t(i), text.begin() + std::ptrdiff_t(end));
            i = end;
            continue;
        }
        const std::optional<std::size_t> from = hostStart(text, i);
        if (!from) {
            kept.push_back(text[i]);
            ++i;
            continue;
        }
        if (text[i].code == U':') kept.resize(kept.size() - schemeLength(kept));
        const std::size_t run = addressRun(text, *from);
        // A quote and '>' typed right behind it are the end of a tag the author broke.
        const auto typed = [&text](std::size_t at, std::u32string_view any) {
            return at < text.size() && text[at].written && any.contains(text[at].code);
        };
        const std::size_t close = typed(run, U"'\"") ? run + 1 : run;
        i = closeUp(kept, seam, text, addressEnd(text, *from, run), typed(close, U">") ? close + 1 : 0);
    }
    if (seam && !holdsWord(kept)) kept.clear();
    return seam.has_value();
}

} // namespace wallpaperx::we
