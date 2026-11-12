// SPDX-License-Identifier: GPL-2.0-or-later

#include "json_document.h"

#include <format>

namespace wallpaperx {

namespace {

using Json = nlohmann::ordered_json;

// Whether `json` opens at most `limit` arrays and objects inside one another, read without recursing.
// Brackets inside strings, and inside comments when the parser skips them, are skipped too, so up to
// the first byte the parser refuses, this is the depth it would build. A comment must end exactly where
// nlohmann's lexer ends it (scan_comment), or the brackets after it go uncounted.
bool nestsWithin(std::string_view json, int limit, JsonComments comments) {
    // Explicit length: a plain literal would stop before the NUL.
    constexpr std::string_view kLineEnds("\n\r\0", 3);
    int depth = 0;
    bool inString = false;
    bool escaped = false;
    for (std::size_t i = 0; i < json.size(); ++i) {
        const char c = json[i];
        if (comments == JsonComments::Allowed && !inString && c == '/' && i + 1 < json.size() &&
            (json[i + 1] == '/' || json[i + 1] == '*')) {
            // A quote inside a comment must not start a string here, or the brackets after it would
            // go uncounted.
            const bool line = json[i + 1] == '/';
            const std::size_t end = line ? json.find_first_of(kLineEnds, i + 2) : json.find("*/", i + 2);
            // Past here the parser reads nothing more: the input ends, or it refuses a NUL in a block comment.
            if (end == std::string_view::npos) break;
            if (!line && json.substr(i + 2, end - i - 2).find('\0') != std::string_view::npos) break;
            i = line ? end : end + 1;
        } else if (inString) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                inString = false;
            }
        } else if (c == '"') {
            inString = true;
        } else if (c == '[' || c == '{') {
            if (++depth > limit) return false;
        } else if ((c == ']' || c == '}') && depth > 0) {
            --depth;
        }
    }
    return true;
}

} // namespace

std::expected<Json, std::string> parseJsonDocument(std::string_view json, std::string_view fileName,
                                                   JsonComments comments) {
    if (!nestsWithin(json, kMaxJsonDepth, comments)) {
        return std::unexpected(std::format("{} is nested more than {} levels deep.", fileName, kMaxJsonDepth));
    }
    try {
        return Json::parse(json.begin(), json.end(), nullptr, true, comments == JsonComments::Allowed);
    } catch (const Json::parse_error& e) {
        return std::unexpected(std::format("{} is not valid JSON (at byte {}).", fileName, e.byte));
    } catch (const Json::out_of_range&) {
        // How the parser reports a number literal too large for a double, such as 1e999.
        return std::unexpected(std::format("{} holds a number too large to read.", fileName));
    } catch (const Json::exception& e) {
        return std::unexpected(std::format("{} cannot be read: {}.", fileName, e.what()));
    }
}

} // namespace wallpaperx
