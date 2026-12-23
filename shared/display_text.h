// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What text is safe to show and log as it is written: one definition for the daemon's log escaping
// and for the property text the daemon, the app and wpxctl accept. Standard library only.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace wallpaperx {

// Not `detail`: this header reaches the app, whose files may declare that name themselves.
namespace utf8 {

// One decoded UTF-8 scalar, or a rejection. `length` is always >= 1 so a caller advancing
// by it cannot loop forever; `valid == false` always pairs with `length == 1`, so a run of
// garbage escapes byte by byte instead of swallowing the good bytes after it.
struct Utf8Scalar {
    std::uint32_t code;
    std::size_t length;
    bool valid;
};

inline Utf8Scalar decodeUtf8(std::string_view text, std::size_t i) {
    const auto byteAt = [&text](std::size_t k) { return static_cast<unsigned char>(text[k]); };
    const unsigned char lead = byteAt(i);
    if (lead < 0x80) return {lead, 1, true};

    std::size_t length = 0;
    std::uint32_t code = 0;
    std::uint32_t lowest = 0;
    if ((lead & 0xE0) == 0xC0) {
        length = 2;
        code = lead & 0x1Fu;
        lowest = 0x80;
    } else if ((lead & 0xF0) == 0xE0) {
        length = 3;
        code = lead & 0x0Fu;
        lowest = 0x800;
    } else if ((lead & 0xF8) == 0xF0) {
        length = 4;
        code = lead & 0x07u;
        lowest = 0x10000;
    } else {
        // A continuation byte with no lead, or 0xF8..0xFF, which UTF-8 never uses.
        return {0, 1, false};
    }

    if (i + length > text.size()) return {0, 1, false};
    for (std::size_t j = 1; j < length; ++j) {
        const unsigned char cont = byteAt(i + j);
        if ((cont & 0xC0) != 0x80) return {0, 1, false};
        code = (code << 6) | (cont & 0x3Fu);
    }

    // Overlong encodings, surrogates and anything past U+10FFFF pass a
    // length-and-continuation check but are not valid UTF-8, and both consumers of this
    // output reject them.
    if (code < lowest) return {0, 1, false};
    if (code >= 0xD800 && code <= 0xDFFF) return {0, 1, false};
    if (code > 0x10FFFF) return {0, 1, false};
    return {code, length, true};
}

// `text` cut to at most `most` bytes, between two characters: continuation bytes are 10xxxxxx.
inline std::string_view cut(std::string_view text, std::size_t most) {
    if (text.size() <= most) return text;
    while (most > 0 && (static_cast<unsigned char>(text[most]) & 0xC0) == 0x80) --most;
    return text.substr(0, most);
}

// Code points that choose how the line *renders* rather than what it says. None contains a
// control byte, so a byte-classifying filter passes every one through.
inline bool isDisplayControl(std::uint32_t code) {
    if (code >= 0x0080 && code <= 0x009F) return true;  // C1 controls: CSI, OSC, ...
    if (code == 0x061C) return true;                    // ARABIC LETTER MARK
    if (code == 0x200E || code == 0x200F) return true;  // LEFT/RIGHT-TO-LEFT MARK
    if (code >= 0x2028 && code <= 0x202E) return true;  // separators, embeddings, overrides
    if (code >= 0x2066 && code <= 0x2069) return true;  // isolates
    return false;
}

// Every code point sanitizeForLog() escapes for what it does rather than for the framing.
inline bool isControl(std::uint32_t code) { return code < 0x20 || code == 0x7F || isDisplayControl(code); }

}  // namespace utf8

// Whether the whole input decodes as UTF-8. nlohmann::json::dump() throws on anything else,
// so a caller putting a raw string into JSON checks this first: sanitizeForLog is
// display-safe but not round-trip-safe, and a persisted path needs the bytes back exactly.
inline bool isValidUtf8(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const utf8::Utf8Scalar scalar = utf8::decodeUtf8(text, i);
        if (!scalar.valid) return false;
        i += scalar.length;
    }
    return true;
}

// `text` as one line for a person to read, valid UTF-8 of at most `most` bytes: a run of control characters and of bytes
// that are no text is one space, and a mark that only turns the direction, which takes no room, is left out.
inline std::string oneLine(std::string_view text, std::size_t most) {
    std::string out;
    for (std::size_t i = 0; i < text.size() && out.size() < most;) {
        const utf8::Utf8Scalar scalar = utf8::decodeUtf8(text, i);
        const std::uint32_t code = scalar.code;
        if (scalar.valid && !utf8::isControl(code)) {
            out += text.substr(i, scalar.length);
        } else if (scalar.valid && code > 0x9F && code != 0x2028 && code != 0x2029) {
            // One of isDisplayControl()'s marks.
        } else if (!out.empty() && out.back() != ' ') {
            out += ' ';
        }
        i += scalar.length;
    }
    return std::string(utf8::cut(out, most));
}

// Whether sanitizeForLog() would escape nothing in `text` but a quote or a backslash, which JSON
// carries: text a reply may hold as it was written.
inline bool showsAsWritten(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const utf8::Utf8Scalar scalar = utf8::decodeUtf8(text, i);
        if (!scalar.valid || utf8::isControl(scalar.code)) return false;
        i += scalar.length;
    }
    return true;
}

}  // namespace wallpaperx
