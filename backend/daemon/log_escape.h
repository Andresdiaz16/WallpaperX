// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Relative, so every target including this finds it without shared/ on its include path.
#include "../../shared/display_text.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace wallpaperx {

// Every client-supplied string the daemon logs or returns passes through here.
//
// Guarantees, for ANY byte sequence -- the input is not assumed to be valid UTF-8, because
// callers exist that pass environment bytes:
//   - The result is valid UTF-8, so it always marshals into a D-Bus reply and survives
//     nlohmann::json::dump(). Ill-formed input is escaped, never propagated.
//   - No C0 control, DEL, C1 control (U+009B CSI and U+009D OSC drive a terminal without
//     any C0 byte), or code point that reorders the display around it -- U+2028/U+2029,
//     U+202A..U+202E, U+2066..U+2069, U+200E/U+200F, U+061C.
//   - An unescaped `"` in the result was written by this function, never by the payload.
//
// Other bytes >= 0x80 pass through: wallpaper paths are usually ordinary UTF-8 and
// escaping all of it would make normal logs unreadable.
//
// Framing quotes the value so the daemon's annotations are never in the same alphabet as the
// payload; callers add no quotes of their own. `Bare` drops them where the value fills a whole
// field (lastError, which JSON quotes itself). Truncation forces quotes back on in both modes:
// the marker is daemon-written text after the value, and a path can contain a copy of it.
enum class LogFraming { Quoted, Bare };

inline std::string sanitizeForLog(std::string_view text, std::size_t maxBytes = 4096,
                                  LogFraming framing = LogFraming::Quoted) {
    const bool truncated = text.size() > maxBytes;

    // Back off to a sequence boundary: continuation bytes are 10xxxxxx, at most three
    // steps. Not needed for validity (the decoder would escape a severed tail) but it stops
    // an ordinary truncation turning a legitimate last character into `\xNN` escapes.
    std::size_t cut = maxBytes;
    while (truncated && cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    const std::string_view head = truncated ? text.substr(0, cut) : text;

    // Truncation forces the frame back on even in Bare mode -- see FRAMING above.
    const bool quoted = framing == LogFraming::Quoted || truncated;

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(head.size() + 32);
    const auto escapeByte = [&out](unsigned char b) {
        out += "\\x";
        out += kHex[b >> 4];
        out += kHex[b & 0x0F];
    };

    if (quoted) out += '"';
    for (std::size_t i = 0; i < head.size();) {
        const utf8::Utf8Scalar scalar = utf8::decodeUtf8(head, i);
        if (!scalar.valid) {
            // One byte at a time, as the byte it is: the escape stays reversible and says
            // exactly what was on the wire, which is the point of logging it at all.
            escapeByte(static_cast<unsigned char>(head[i]));
            i += scalar.length;
            continue;
        }
        if (scalar.code < 0x80) {
            const char raw = head[i];
            switch (raw) {
                case '\\': out += "\\\\"; break;
                case '"': out += "\\\""; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (utf8::isControl(scalar.code)) {
                        // Two hex digits, always -- \x7 and \x07 would otherwise be the
                        // same escape for different bytes.
                        escapeByte(static_cast<unsigned char>(raw));
                    } else {
                        out += raw;
                    }
                    break;
            }
            i += 1;
            continue;
        }
        if (utf8::isControl(scalar.code)) {
            for (std::size_t j = 0; j < scalar.length; ++j) {
                escapeByte(static_cast<unsigned char>(head[i + j]));
            }
            i += scalar.length;
            continue;
        }
        out.append(head.substr(i, scalar.length));
        i += scalar.length;
    }
    if (quoted) out += '"';

    // The total length is diagnostic: without it a truncated 300 000-byte path and a genuine
    // 4096-byte one read identically. `maxBytes` bounds the INPUT -- output is up to 4x, an
    // escaped byte being four characters -- and defaults to PATH_MAX so no real path is
    // truncated in the error a user reads to find their typo.
    if (truncated) {
        out += "... [truncated, ";
        out += std::to_string(text.size());
        out += " bytes total]";
    }
    return out;
}

}  // namespace wallpaperx
