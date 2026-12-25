// SPDX-License-Identifier: GPL-3.0-or-later

#include "asked_members.h"

#include "script_members.h"

#include <algorithm>
#include <initializer_list>

namespace wallpaperx::we {

namespace {

bool inName(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$' || static_cast<unsigned char>(c) >= 0x80;
}

bool isBlank(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

std::string_view afterBlanks(std::string_view text)
{
    const auto at = std::ranges::find_if_not(text, isBlank);
    return text.substr(std::size_t(at - text.begin()));
}

// The name `text` begins with.
std::string_view nameAt(std::string_view text)
{
    return text.substr(0, std::size_t(std::ranges::find_if_not(text, inName) - text.begin()));
}

// Calls each(what stands before it, what after) for every place `name` stands as a word of its own, until that answers false.
template <class Each> void eachWord(std::string_view text, std::string_view name, Each&& each)
{
    if (name.empty()) return;
    for (std::size_t at = text.find(name); at != text.npos; at = text.find(name, at + name.size())) {
        const std::string_view before = text.substr(0, at), after = text.substr(at + name.size());
        if ((!before.empty() && inName(before.back())) || (!after.empty() && inName(after.front()))) continue;
        if (!each(before, after)) return;
    }
}

struct Mentions {
    // As a member of anything, or in quotes.
    std::size_t members = 0;
    // Of those, written "name?.(".
    std::size_t optionalCalls = 0;
    bool read = false;
    bool written = false;

    bool onlyOptional() const { return members > 0 && optionalCalls == members; }
};

Mentions mentionsOf(std::string_view text, std::string_view name)
{
    Mentions out;
    eachWord(text, name, [&](std::string_view before, std::string_view after) {
        const char quote = after.empty() ? '\0' : after.front();
        if ((quote == '\'' || quote == '"' || quote == '`') && before.ends_with(quote)) {
            ++out.members;
            out.read = out.written = true;
            return true;
        }
        const std::string_view next = afterBlanks(after);
        if (!before.ends_with('.') || before.ends_with("..")) {
            // An object's key.
            out.written = out.written || next.starts_with(':');
            return true;
        }
        ++out.members;
        if (next.starts_with("?.(")) ++out.optionalCalls;
        const bool plain = next.starts_with('=') && !next.starts_with("==") && !next.starts_with("=>");
        const std::size_t sign = std::min(next.find_first_not_of("+-*/%&|^?<>"), next.size());
        const bool changed = next.starts_with("++") || next.starts_with("--") ||
                             (sign > 0 && next.substr(sign).starts_with('=') && next.substr(0, sign) != "<" && next.substr(0, sign) != ">");
        out.read = out.read || !plain;
        out.written = out.written || plain || changed;
        return true;
    });
    return out;
}

// Where the line that `at` is in ends.
std::size_t lineEnd(std::string_view text, std::size_t at)
{
    for (at = text.find_first_of("\n\r\xE2", at); at != text.npos; at = text.find_first_of("\n\r\xE2", at + 1)) {
        const std::string_view rest = text.substr(at);
        // The latter two: U+2028 and U+2029.
        if (rest.front() != '\xE2' || rest.starts_with("\xE2\x80\xA8") || rest.starts_with("\xE2\x80\xA9")) return at;
    }
    return text.size();
}

// How many bytes the backslash at `at` and what it escapes take; a line break may be two.
std::size_t escapedAt(std::string_view text, std::size_t at) { return text.substr(at + 1).starts_with("\r\n") ? 3 : 2; }

bool among(std::string_view word, std::initializer_list<std::string_view> words) { return std::ranges::contains(words, word); }

} // namespace

// The engine says of no text which slash begins a regular expression, but the language's own rule is short: one where a value may
// begin. Only after a "}" does that take all of a parser, so there it is not told.
std::optional<std::string> ScriptText::codeOf(std::string_view text)
{
    std::string out(text);
    const auto blank = [&out](std::size_t from, std::size_t to) {
        std::replace_if(out.begin() + std::ptrdiff_t(from), out.begin() + std::ptrdiff_t(to), [](char c) { return c != '\n'; }, ' ');
    };
    // Whether a value may begin, as after an operator, or one has ended.
    enum class Next { Value, Operator, Unsure } next = Next::Value;
    // The last word, unless anything but blanks came since, or it is a member's name.
    std::string_view word;
    bool member = false;
    // What is open: a bracket, 'c' for the "(" of an if, for or while, '$' for a template's "${".
    std::vector<char> open;
    std::size_t at = 0;
    const auto closes = [&open](std::string_view with) {
        if (open.empty() || !with.contains(open.back())) return '\0';
        const char was = open.back();
        open.pop_back();
        return was;
    };
    // From `at`, within a template, past its end or its next "${".
    const auto passTemplate = [&] {
        const std::size_t from = at;
        while (at < text.size() && text[at] != '`' && !text.substr(at).starts_with("${")) at += text[at] == '\\' ? escapedAt(text, at) : 1;
        if (at >= text.size()) return false;
        blank(from, at);
        const bool ends = text[at] == '`';
        if (!ends) open.push_back('$');
        next = ends ? Next::Operator : Next::Value;
        at += ends ? 1 : 2;
        return true;
    };
    while (at < text.size()) {
        const std::string_view rest = text.substr(at);
        const char c = rest.front();
        if (isBlank(c)) {
            ++at;
            continue;
        }
        if (rest.starts_with("//") || (at == 0 && rest.starts_with("#!"))) {
            const std::size_t end = lineEnd(text, at);
            blank(at, end);
            at = end;
            continue;
        }
        if (rest.starts_with("/*")) {
            const std::size_t close = text.find("*/", at + 2);
            if (close == text.npos) return std::nullopt;
            blank(at, close + 2);
            at = close + 2;
            continue;
        }
        const std::string_view before = std::exchange(word, {});
        const bool afterDot = std::exchange(member, false);
        if (inName(c) || (c == '.' && rest.size() > 1 && rest[1] >= '0' && rest[1] <= '9')) {
            const bool number = c == '.' || (c >= '0' && c <= '9');
            const auto ends = std::ranges::find_if_not(rest, [number](char each) { return inName(each) || (number && each == '.'); });
            const std::string_view name = rest.substr(0, std::size_t(ends - rest.begin()));
            at += name.size();
            next = Next::Operator;
            if (number || afterDot) continue;
            word = name == "await" && before == "for" ? before : name;
            if (among(name, {"return", "typeof", "instanceof", "in", "delete", "void", "throw", "new", "else", "do", "case", "await", "yield", "default", "extends"})) {
                next = Next::Value;
            }
            // A name like any other outside of a loop's head.
            if (name == "of") next = Next::Unsure;
            continue;
        }
        if (c == '\'' || c == '"') {
            std::size_t end = at + 1;
            while (end < text.size() && text[end] != c && text[end] != '\n' && text[end] != '\r') end += text[end] == '\\' ? escapedAt(text, end) : 1;
            if (end >= text.size() || text[end] != c) return std::nullopt;
            blank(at + 1, end);
            at = end + 1;
            next = Next::Operator;
            continue;
        }
        if (c == '/' && next != Next::Operator) {
            if (next == Next::Unsure) return std::nullopt;
            std::size_t end = at + 1;
            for (bool listed = false; end < text.size() && (text[end] != '/' || listed); end += text[end] == '\\' ? 2 : 1) {
                if (text[end] == '\n' || text[end] == '\r') return std::nullopt;
                listed = text[end] == '[' || (listed && text[end] != ']');
            }
            if (end >= text.size()) return std::nullopt;
            // Its flags too.
            end += 1 + nameAt(text.substr(end + 1)).size();
            blank(at + 1, end);
            at = end;
            next = Next::Operator;
            continue;
        }
        // Before its operand or after it, which stays what is next.
        if (rest.starts_with("++") || rest.starts_with("--")) {
            at += 2;
            continue;
        }
        if (rest.starts_with("...")) {
            at += 3;
            next = Next::Value;
            continue;
        }
        ++at;
        next = Next::Value;
        switch (c) {
        case '`':
            if (!passTemplate()) return std::nullopt;
            break;
        case '(':
            open.push_back(among(before, {"if", "for", "while"}) ? 'c' : '(');
            break;
        case '[':
        case '{':
            open.push_back(c);
            break;
        case ')':
            if (const char was = closes("(c"); was == '\0') return std::nullopt;
            else if (was == '(') next = Next::Operator;
            break;
        case ']':
            if (closes("[") == '\0') return std::nullopt;
            next = Next::Operator;
            break;
        case '}':
            next = Next::Unsure;
            if (const char was = closes("{$"); was == '\0' || (was == '$' && !passTemplate())) return std::nullopt;
            break;
        case '.':
            member = true;
            break;
        // A letter written by its number, or a text that is none.
        case '\\':
            return std::nullopt;
        default:
            break;
        }
    }
    if (!open.empty()) return std::nullopt;
    return out;
}

void ScriptTexts::add(std::int32_t script, ScriptText text)
{
    if (text.written.size() > kMostBytes - m_bytes) {
        m_cut = true;
        return;
    }
    m_bytes += text.written.size();
    m_texts.push_back({script, std::move(text)});
}

const ScriptTexts::Uses& ScriptTexts::usesOf(const std::string& name)
{
    const auto [at, fresh] = m_uses.try_emplace(name);
    for (std::size_t i = 0; fresh && i < m_texts.size(); ++i) {
        const Mentions there = mentionsOf(m_texts[i].text.written, name);
        at->second.named = at->second.named || there.members > 0;
        at->second.read = at->second.read || there.read;
        at->second.written = at->second.written || there.written;
        if (there.onlyOptional()) at->second.optional.push_back(m_texts[i].script);
    }
    return at->second;
}

bool ScriptTexts::isGap(const AskedMember& asked)
{
    const KnownMember* known = knownMember(asked.object, asked.name);
    if (known != nullptr && !known->shows) return false;
    const auto own = std::ranges::find(m_texts, asked.script, &Text::script);
    if (asked.object == ScriptObject::Handler) {
        if (known != nullptr || own == m_texts.end() || !own->text.code) return known != nullptr;
        // A function of the script's own is named again where it is called.
        std::size_t named = 0;
        eachWord(*own->text.code, std::string_view(asked.name).substr(0, asked.name.size() - 2), [&](std::string_view, std::string_view) { return ++named < 2; });
        return named < 2;
    }
    if (asked.use == AskedMember::Use::Called) return true;
    const bool reads = asked.use == AskedMember::Use::Read;
    // One that is asked for only if it is there is none.
    if (known != nullptr) return !reads || own == m_texts.end() || !mentionsOf(own->text.written, asked.name).onlyOptional();
    const Uses& uses = usesOf(asked.name);
    if (reads && std::ranges::contains(uses.optional, asked.script)) return false;
    // One no script names is put together as they run, as the keys of a list of their own are.
    return m_cut || (uses.named && !(reads ? uses.written : uses.read));
}

std::vector<ModuleMember> moduleMembersCalled(const ScriptText& script)
{
    if (!script.code) return {};
    // More than any script has: what is searched here is a stranger's, and each import searches all of it.
    constexpr std::size_t kMostImports = 16, kMostMembers = 256;
    const std::string_view text = *script.code, written = script.written;
    std::vector<ModuleMember> out;
    // Named otherwise than by a call too.
    std::vector<ModuleMember> looked;
    std::size_t imports = 0;
    eachWord(text, "import", [&](std::string_view, std::string_view after) {
        std::string_view rest = afterBlanks(after);
        const auto skip = [&rest](std::string_view what) {
            if (!rest.starts_with(what)) return false;
            rest = afterBlanks(rest.substr(what.size()));
            return true;
        };
        if (!skip("*") || !skip("as")) return true;
        const std::string_view as = nameAt(rest);
        if (as.empty() || !skip(as) || !skip("from")) return true;
        if (!rest.starts_with('\'') && !rest.starts_with('"')) return true;
        if (++imports > kMostImports) return false;
        const std::string module(nameAt(written.substr(std::size_t(rest.data() - text.data()) + 1)));
        eachWord(text, as, [&](std::string_view before, std::string_view member) {
            if (before.ends_with('.') || !member.starts_with('.')) return true;
            const std::string_view name = nameAt(member.substr(1));
            if (name.empty()) return true;
            auto& of = afterBlanks(member.substr(1 + name.size())).starts_with('(') ? out : looked;
            if (ModuleMember named{module, std::string(name)}; !std::ranges::contains(of, named)) of.push_back(std::move(named));
            return out.size() + looked.size() < kMostMembers;
        });
        return out.size() + looked.size() < kMostMembers;
    });
    std::erase_if(out, [&looked](const ModuleMember& member) { return std::ranges::contains(looked, member); });
    return out;
}

} // namespace wallpaperx::we
