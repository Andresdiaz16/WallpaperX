// SPDX-License-Identifier: GPL-3.0-or-later

#include "we_project.h"

#include "ascii_case.h"
#include "json_document.h"
#include "wallpaper_manifest.h"
#include "we_note_addresses.h"
#include "we_numbers.h"
#include "we_read_object.h"
#include "we_settings_page.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <ranges>
#include <utility>

namespace wallpaperx::we {

namespace {

using Json = nlohmann::ordered_json;

Setting::Type typeOf(std::string_view name) {
    using enum Setting::Type;
    static constexpr std::pair<std::string_view, Setting::Type> kTypes[] = {
        {"color", Color},          {"bool", Bool}, {"slider", Slider}, {"combo", Combo},
        {"textinput", TextInput},  {"text", Text}, {"group", Group},   {"scenetexture", SceneTexture},
    };
    const auto it = std::ranges::find_if(kTypes, [name](const auto& entry) { return equalsIgnoringAsciiCase(entry.first, name); });
    return it == std::end(kTypes) ? Unknown : it->second;
}

// An integer `number`, one above long long's range read as its largest rather than wrapped.
long long wholeNumber(const Json& number) {
    constexpr auto kLargest = std::numeric_limits<long long>::max();
    if (number.is_number_unsigned() && number.get<unsigned long long>() > static_cast<unsigned long long>(kLargest)) {
        return kLargest;
    }
    return number.get<long long>();
}

// `number` when it is a whole number, written as an integer or as a float such as 5.0, held within
// long long's range.
std::optional<long long> placeOf(const Json& number) {
    if (number.is_number_integer()) return wholeNumber(number);
    if (!number.is_number_float()) return std::nullopt;
    const double value = number.get<double>();
    if (!std::isfinite(value) || value != std::floor(value)) return std::nullopt;
    if (value >= 0x1p63) return std::numeric_limits<long long>::max();
    if (value < -0x1p63) return std::numeric_limits<long long>::min();
    return static_cast<long long>(value);
}

// "r g b".
std::optional<Setting::Rgb> parseRgb(std::string_view text) {
    return numberArray<std::tuple_size_v<Setting::Rgb>>(text);
}

std::unexpected<std::string> refuse(std::string_view what) {
    return std::unexpected(std::format("project.json {}", what));
}

const UnmetPlace kProjectPlace{kProjectName, std::nullopt, {}};

// What nothing goes by in project.json.
constexpr UnusedKey kProjectKeys[] = {
    // The Workshop's, about the item.
    {"approved", std::nullopt, {}}, {"authorsteamid", std::nullopt, {}}, {"contentrating", std::nullopt, {}}, {"description", std::nullopt, {}},
    {"monetization", std::nullopt, {}}, {"official", std::nullopt, {}}, {"ratingsex", std::nullopt, {}}, {"ratingviolence", std::nullopt, {}},
    {"timestamp", std::nullopt, {}}, {"version", std::nullopt, {}}, {"visibility", std::nullopt, {}}, {"workshopid", std::nullopt, {}},
    {"workshopurl", std::nullopt, {}},
    // The editor's, about the template it was made from.
    {"templateoptions", std::nullopt, {}}, {"templatewizardshownonce", std::nullopt, {}},
};
constexpr UnusedKey kGeneralKeys[] = {
    // That the scene listens to the sound, which its scripts and shaders say themselves.
    {"supportsaudioprocessing", std::nullopt, {}},
    // That a texture of it is a video, which the texture says itself.
    {"supportsvideo", std::nullopt, {}}, {"supportsvideoflags", std::nullopt, {}},
};

// Nothing for a type that is not text.
std::optional<Setting::Type> typeIn(const Json& spec) {
    const auto type = spec.find("type");
    if (type == spec.end()) return Setting::Type::Label;
    if (!type->is_string()) return std::nullopt;
    return typeOf(type->get_ref<const std::string&>());
}

// Names are not quoted back: they can hold anything, a bidirectional override included.
std::expected<Setting, std::string> parseSetting(const std::string& name, const Json& spec, UnmetList& unmet) {
    if (!spec.is_object()) return refuse("has a setting that is not an object.");
    ReadObject read(spec);
    const auto find = [&](const char* key) {
        read.used(key);
        return spec.find(key);
    };
    Setting setting;
    setting.name = name;

    const auto type = typeIn(spec);
    if (!type) return refuse("has a setting whose type is not text.");
    setting.type = *type;
    if (const auto named = find("type"); named != spec.end()) setting.typeName = named->get<std::string>();
    const auto text = [&](const char* key, std::string& into) {
        const auto it = find(key);
        if (it == spec.end()) return true;
        if (!it->is_string()) return false;
        into = it->get<std::string>();
        return true;
    };
    if (!text("text", setting.text)) return refuse("has a setting whose label is not text.");
    if (!text("condition", setting.condition)) return refuse("has a setting whose condition is not text.");
    const auto index = find("index");
    if (const auto order = find("order"); order != spec.end()) {
        const auto at = placeOf(*order);
        if (!at) return refuse("has a setting whose order is not a whole number.");
        setting.order = *at;
    } else if (index != spec.end()) {
        // Only a hint to place it by, so one that is not a whole number is read as none.
        if (const auto at = placeOf(*index)) {
            constexpr long long kIndexToOrder = 100;
            setting.order = *at > std::numeric_limits<long long>::max() - kIndexToOrder ? std::numeric_limits<long long>::max()
                                                                                         : *at + kIndexToOrder;
        }
    }

    const auto value = find("value");
    const bool hasValue = value != spec.end();
    using enum Setting::Type;
    switch (setting.type) {
    case Color: {
        const auto rgb = hasValue && value->is_string() ? parseRgb(value->get_ref<const std::string&>()) : std::nullopt;
        if (!rgb) return refuse("has a colour setting whose value is not three numbers.");
        setting.value = *rgb;
        break;
    }
    case Bool:
        if (!hasValue || !value->is_boolean()) return refuse("has a switch setting whose value is not true or false.");
        setting.value = value->get<bool>();
        break;
    case Slider: {
        const auto number = [&](const char* key) -> std::optional<double> {
            const auto it = find(key);
            if (it == spec.end() || !it->is_number() || !std::isfinite(it->get<double>())) return std::nullopt;
            return it->get<double>();
        };
        const auto minimum = number("min");
        const auto maximum = number("max");
        const auto current = number("value");
        if (!minimum || !maximum || !current) return refuse("has a slider setting without a numeric value, min and max.");
        setting.minimum = *minimum;
        setting.maximum = *maximum;
        // Held within its range here, so a scene not sent the setting is drawn at the value a client offers.
        setting.value = *minimum <= *maximum ? std::clamp(*current, *minimum, *maximum) : *current;
        if (spec.contains("step")) {
            setting.step = number("step");
            if (!setting.step) return refuse("has a slider setting whose step is not a number.");
        }
        if (const auto precision = find("precision"); precision != spec.end()) {
            if (!precision->is_number_integer() || wholeNumber(*precision) < 0 ||
                wholeNumber(*precision) > std::numeric_limits<int>::max()) {
                return refuse("has a slider setting whose precision is not a whole number.");
            }
            setting.precision = int(wholeNumber(*precision));
        }
        if (const auto fraction = find("fraction"); fraction != spec.end()) {
            if (!fraction->is_boolean()) return refuse("has a slider setting whose fraction is not true or false.");
            setting.fraction = fraction->get<bool>();
        }
        break;
    }
    case Combo: {
        if (!hasValue || !value->is_string()) return refuse("has a choice setting whose value is not text.");
        setting.value = value->get<std::string>();
        const auto options = find("options");
        if (options == spec.end() || !options->is_array()) return refuse("has a choice setting with no options.");
        for (const Json& option : *options) {
            const auto label = option.is_object() ? option.find("label") : option.end();
            const auto chosen = option.is_object() ? option.find("value") : option.end();
            if (!option.is_object() || label == option.end() || !label->is_string() || chosen == option.end() ||
                !chosen->is_string()) {
                return refuse("has a choice setting with an option that is not a label and a text value.");
            }
            setting.options.push_back({label->get<std::string>(), chosen->get<std::string>()});
        }
        break;
    }
    case TextInput:
        if (!hasValue || !value->is_string()) return refuse("has a text setting whose value is not text.");
        setting.value = value->get<std::string>();
        break;
    case SceneTexture:
        // The scene's own texture stands in its slots until the user chooses another. A path written here would be a stranger's word
        // on which of the user's files to read.
        if (hasValue && *value != "") unmet.add(Unmet::Kind::Word, Unmet::Shows::Setting, "a picture setting with a value", kProjectPlace);
        setting.value = std::string();
        break;
    case Text:
    case Group:
    case Label:
    case Unknown:
        break;
    }
    noteUnused(read, "setting", {}, unmet, kProjectPlace, Unmet::Shows::Setting);
    if (setting.type == Unknown) {
        unmet.add(Unmet::Kind::Word, Unmet::Shows::SettingLost, "setting type " + setting.typeName, kProjectPlace);
    }
    return setting;
}

// Whether the entry is there to be read, not set: a heading, a note or a group.
bool isLabel(const Json& spec) {
    using enum Setting::Type;
    if (!spec.is_object()) return false;
    const auto type = typeIn(spec);
    return type == Label || type == Text || type == Group;
}

// general.properties into `project`, each malformed setting left out with its sentence.
void readSettings(const Json& doc, Project& project) {
    const auto lost = [&project](std::string_view what) { project.unmet.add(Unmet::Kind::Word, Unmet::Shows::SettingLost, what, kProjectPlace); };
    const auto general = doc.find("general");
    if (general == doc.end() || general->is_null()) return;
    if (!general->is_object()) {
        project.settingProblems.push_back("project.json has a \"general\" that is not an object.");
        lost("settings that do not read");
        return;
    }
    ReadObject read(*general);
    read.used("properties");
    noteUnused(read, "general", kGeneralKeys, project.unmet, kProjectPlace, Unmet::Shows::Setting);
    const auto properties = general->find("properties");
    if (properties == general->end() || properties->is_null()) return;
    if (!properties->is_object()) {
        project.settingProblems.push_back("project.json has settings that are not an object.");
        lost("settings that do not read");
        return;
    }
    for (const auto& [name, spec] : properties->items()) {
        if (auto setting = parseSetting(name, spec, project.unmet)) {
            project.settings.push_back(std::move(*setting));
        } else {
            // The accent colour is offered to nobody.
            if (!isLabel(spec) && name != kAccentColour) lost("a setting that does not read");
            project.settingProblems.push_back(std::move(setting.error()));
        }
    }
    std::ranges::stable_sort(project.settings, {}, &Setting::order);
    const ConditionJudge judge(project);
    for (const Setting& setting : project.settings) {
        // It is offered, at any time.
        if (!judge.of(setting)) project.unmet.add(Unmet::Kind::Word, Unmet::Shows::Setting, std::format("setting condition {}", utf8::cut(setting.condition, 128)), kProjectPlace);
    }
}

constexpr std::string_view kSceneFileSuffix = ".json";
constexpr std::size_t kMaxLabelBytes = 16 * 1024;

bool isAsciiLetter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool isHtmlSpace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

std::string utf8Of(char32_t code) {
    std::string out;
    if (code < 0x80) {
        out += char(code);
    } else if (code < 0x800) {
        out += char(0xC0 | (code >> 6));
        out += char(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        out += char(0xE0 | (code >> 12));
        out += char(0x80 | ((code >> 6) & 0x3F));
        out += char(0x80 | (code & 0x3F));
    } else {
        out += char(0xF0 | (code >> 18));
        out += char(0x80 | ((code >> 12) & 0x3F));
        out += char(0x80 | ((code >> 6) & 0x3F));
        out += char(0x80 | (code & 0x3F));
    }
    return out;
}

struct Entity {
    // Nothing for one that shows nothing.
    std::optional<char32_t> code;
    std::size_t length;
};
// The entity `at` starts with; nothing when it starts with none this reads.
std::optional<Entity> entityAt(std::string_view at) {
    static constexpr std::pair<std::string_view, char32_t> kEntities[] = {
        {"&amp;", U'&'}, {"&lt;", U'<'}, {"&gt;", U'>'}, {"&quot;", U'"'}, {"&#39;", U'\''}, {"&nbsp;", U' '}};
    for (const auto& [name, code] : kEntities) {
        if (at.starts_with(name)) return Entity{code, name.size()};
    }
    if (!at.starts_with("&#")) return std::nullopt;
    const bool hex = at.size() > 2 && (at[2] == 'x' || at[2] == 'X');
    const char* digits = at.data() + (hex ? 3 : 2);
    const char* end = at.data() + at.size();
    std::uint32_t code = 0;
    const auto [past, error] = std::from_chars(digits, end, code, hex ? 16 : 10);
    if (error != std::errc{} || past == digits || past == end || *past != ';') return std::nullopt;
    if (code == 0 || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) return std::nullopt;
    const std::size_t length = std::size_t(past - at.data()) + 1;
    // A control or direction mark is read as nothing, so it costs the label only itself; white space
    // stays, for the reader to collapse.
    if (utf8::isControl(code) && !(code < 0x80 && isHtmlSpace(char(code)))) return Entity{std::nullopt, length};
    return Entity{char32_t(code), length};
}

// Where the markup opening at `at` ends (its last '>'), or npos when it does not: a comment at its
// "-->", a tag ('<' or "</" before a letter) at the first '>' outside a quoted attribute value, anything
// else (a declaration, "<?") at its first '>'. Anything without a proper end - a comment or quoted value
// never closed, which HTML would run to the end of the text, or that declaration - ends at the next '>'
// only if no '<' comes first, and otherwise does not end: the text after an author's typo is kept, and
// a later tag is never swallowed into it.
std::size_t tagEnd(std::string_view html, std::size_t at) {
    const auto nextGt = [html](std::size_t from) {
        const std::size_t end = html.find_first_of("<>", from);
        return end != std::string_view::npos && html[end] == '>' ? end : std::string_view::npos;
    };
    if (html.substr(at).starts_with("<!--")) {
        // From the first '-', so "<!-->" and "<!--->" end where HTML ends them.
        const std::size_t close = html.find("-->", at + 2);
        return close == std::string_view::npos ? nextGt(at + 1) : close + 2;
    }
    const bool closing = html[at + 1] == '/';
    if (const std::size_t name = at + (closing ? 2 : 1); name >= html.size() || !isAsciiLetter(html[name])) {
        return nextGt(at + 1);
    }
    for (std::size_t k = at + 1; k < html.size(); ++k) {
        if (html[k] == '>') return k;
        if (html[k] != '=') continue;
        while (k + 1 < html.size() && isHtmlSpace(html[k + 1])) ++k;
        if (k + 1 < html.size() && (html[k + 1] == '"' || html[k + 1] == '\'')) {
            const std::size_t quote = k + 1;
            k = html.find(html[quote], quote + 1);
            if (k == std::string_view::npos) return nextGt(quote + 1);
        }
    }
    return std::string_view::npos;
}

// `html` in order: `onText` gets each character of text, entities read, and whether it was written as itself rather
// than through an entity, a byte that is not UTF-8 as a null; `onTag` each tag's lower-case name
// ("" for a comment or declaration), whether it closes, and what stands between its '<' and '>'. As HTML
// reads it, '<' opens a tag only before a letter, '/', '!' or '?', and only one that ends (tagEnd()); any
// other is text.
template <class OnText, class OnTag>
void readHtml(std::string_view html, OnText&& onText, OnTag&& onTag) {
    for (std::size_t i = 0; i < html.size();) {
        if (html[i] == '<' && i + 1 < html.size()) {
            const char next = html[i + 1];
            const std::size_t end = isAsciiLetter(next) || next == '/' || next == '!' || next == '?' ? tagEnd(html, i)
                                                                                                     : std::string_view::npos;
            if (end != std::string_view::npos) {
                const bool closing = next == '/';
                std::string name;
                for (std::size_t k = i + (closing ? 2 : 1); k < end && (isAsciiLetter(html[k]) || (html[k] >= '0' && html[k] <= '9')); ++k) {
                    name += char(html[k] | 0x20);
                }
                onTag(std::string_view(name), closing, html.substr(i + 1, end - i - 1));
                i = end + 1;
                continue;
            }
        }
        if (html[i] == '&') {
            if (const auto entity = entityAt(html.substr(i))) {
                if (entity->code) onText(*entity->code, false);
                i += entity->length;
                continue;
            }
        }
        const utf8::Utf8Scalar scalar = utf8::decodeUtf8(html, i);
        onText(scalar.valid ? char32_t(scalar.code) : U'\0', true);
        i += scalar.length;
    }
}

std::uint8_t colourByte(double fraction) {
    return static_cast<std::uint8_t>(std::lround(std::clamp(fraction, 0.0, 1.0) * 255.0));
}

// "#rrggbb", as a client sends a colour.
std::string colourText(const Setting::Rgb& rgb) {
    return toString(Colour{colourByte(rgb[0]), colourByte(rgb[1]), colourByte(rgb[2])});
}

// `setting` as a property keyed `key`, and the most text bytes a value it accepts can hold; or why
// it cannot be offered.
std::expected<std::pair<manifest::Property, std::size_t>, std::string> asProperty(const Setting& setting, std::string key) {
    using Type = manifest::Property::Type;
    manifest::Property property;
    property.key = std::move(key);
    property.label = plainLabel(setting.text);
    if (property.label.empty()) property.label = setting.name;
    std::size_t textBytes = 0;
    switch (setting.type) {
    case Setting::Type::Slider: {
        const double* value = std::get_if<double>(&setting.value);
        if (value == nullptr || !(setting.minimum < setting.maximum)) return std::unexpected("its range is empty");
        property.type = Type::Float;
        property.minimum = setting.minimum;
        property.maximum = setting.maximum;
        if (setting.step && *setting.step > 0.0 && *setting.step <= setting.maximum - setting.minimum) {
            property.step = *setting.step;
        } else if (!setting.fraction) {
            property.step = 1.0;
        }
        // parseProject() held it within the range.
        property.fallback = *value;
        break;
    }
    case Setting::Type::Bool:
        if (!std::holds_alternative<bool>(setting.value)) return std::unexpected("its value is not true or false");
        property.type = Type::Bool;
        property.fallback = std::get<bool>(setting.value);
        break;
    case Setting::Type::Color: {
        const Setting::Rgb* rgb = std::get_if<Setting::Rgb>(&setting.value);
        if (rgb == nullptr) return std::unexpected("its value is not a colour");
        property.type = Type::Color;
        property.fallback = colourText(*rgb);
        // Sent as text, so it counts against the daemon's text bound.
        textBytes = std::get<std::string>(property.fallback).size();
        break;
    }
    case Setting::Type::Combo: {
        const std::string* value = std::get_if<std::string>(&setting.value);
        property.type = Type::Choice;
        for (const Setting::Option& option : setting.options) {
            if (isPropertyText(option.value) && !std::ranges::contains(property.options, option.value, &manifest::Property::Option::value)) {
                std::string label = plainLabel(option.label);
                property.options.push_back({label.empty() ? option.value : std::move(label), option.value});
                textBytes = std::max(textBytes, option.value.size());
            }
        }
        if (value == nullptr || !std::ranges::contains(property.options, *value, &manifest::Property::Option::value)) {
            return std::unexpected("its chosen option's value is not text WallpaperX can send (at most " +
                                   std::to_string(kMaxPropertyTextBytes) + " bytes, no control characters)");
        }
        property.fallback = *value;
        break;
    }
    case Setting::Type::TextInput: {
        const std::string* value = std::get_if<std::string>(&setting.value);
        if (value == nullptr || !isPropertyText(*value)) {
            return std::unexpected("its text is not text WallpaperX can send (at most " + std::to_string(kMaxPropertyTextBytes) +
                                   " bytes, no control characters)");
        }
        property.type = Type::Text;
        property.fallback = *value;
        // Its own text at least; sceneProperties() shares out the room left.
        textBytes = value->size();
        break;
    }
    case Setting::Type::SceneTexture:
        property.type = Type::Picture;
        property.fallback = std::string();
        break;
    case Setting::Type::Text:
    case Setting::Type::Group:
    case Setting::Type::Label:
    case Setting::Type::Unknown:
        return std::unexpected("it has no value");
    }
    return std::pair{std::move(property), textBytes};
}

} // namespace

std::optional<std::string> scenePackageName(std::string_view sceneFile) {
    if (sceneFile.size() <= kSceneFileSuffix.size() || !sceneFile.ends_with(kSceneFileSuffix) ||
        sceneFile.find('/') != std::string_view::npos) {
        return std::nullopt;
    }
    return std::string(sceneFile.substr(0, sceneFile.size() - kSceneFileSuffix.size())) + ".pkg";
}

bool holdsValue(Setting::Type type) {
    using enum Setting::Type;
    switch (type) {
    case Color:
    case Bool:
    case Slider:
    case Combo:
    case TextInput:
    case SceneTexture:
        return true;
    case Text:
    case Group:
    case Label:
    case Unknown:
        return false;
    }
    return false;
}

namespace {

std::vector<LabelLine> readLabel(std::string_view html, bool withoutAddresses) {
    html = utf8::cut(html, kMaxLabelBytes);
    static constexpr std::string_view kBreaks[] = {"p",  "div", "center", "h1",    "h2",         "h3",  "h4", "h5", "h6", "li",
                                                   "ul", "ol",  "tr",     "table", "blockquote", "pre", "dt", "dd", "caption"};
    // Each starts a new piece of the same line: a table cell, or the words either side of a picture.
    static constexpr std::string_view kGaps[] = {"td", "th", "img"};
    static constexpr std::string_view kBold[] = {"b", "strong", "h1", "h2", "h3", "h4", "h5", "h6", "th"};
    // Nothing stands in these, a comment ("") included.
    static constexpr std::string_view kEmpty[] = {"", "br", "hr", "img", "input", "wbr"};
    std::vector<LabelLine> lines;
    LabelText line;
    // The next character, as the tags before it have it.
    LabelCharacter coming;
    bool space = false;
    std::size_t boldDepth = 0;
    const auto push = [&lines](LabelLine next) {
        const auto blank = [](const LabelLine& l) { return l.kind == LabelLine::Kind::Text && l.text.empty(); };
        if (blank(next) && (lines.empty() || blank(lines.back()))) return;
        lines.push_back(std::move(next));
    };
    const auto endLine = [&](bool keepBlank) {
        // A line that was only an address is not a blank line the author wrote.
        const bool cut = withoutAddresses && cutAddresses(line);
        const auto isControl = [](char32_t code) { return utf8::isControl(code); };
        if ((!line.empty() || (keepBlank && !cut)) && std::ranges::none_of(line, isControl, &LabelCharacter::code)) {
            LabelLine shown;
            for (const LabelCharacter& character : line) shown.text += utf8Of(character.code);
            shown.bold = std::ranges::any_of(line, isLetter, &LabelCharacter::code) &&
                         std::ranges::all_of(line, [](const LabelCharacter& c) { return c.bold || !isLetter(c.code); });
            push(std::move(shown));
        }
        line.clear();
        space = false;
    };
    const auto onText = [&](char32_t code, bool written) {
        if (code < 0x80 && isHtmlSpace(char(code))) {
            space = !line.empty();
            return;
        }
        if (space) line.push_back({.code = U' ', .written = written, .depth = coming.depth, .lowest = coming.depth});
        space = false;
        coming.code = code;
        coming.written = written;
        coming.bold = boldDepth > 0;
        line.push_back(coming);
        coming.afterTag = false;
        coming.afterLink = false;
        coming.lowest = coming.depth;
    };
    readHtml(
        html,
        onText,
        [&](std::string_view name, bool closing, std::string_view inside) {
            // HTML reads an address typed in angle brackets as a tag. As text, it is cut like any other.
            if (withoutAddresses && isAddress(inside)) {
                onText(U'<', true);
                for (const char c : inside) onText(char32_t(static_cast<unsigned char>(c)), true);
                onText(U'>', true);
                return;
            }
            coming.afterTag = true;
            coming.afterLink |= name == "a";
            if (closing) {
                --coming.depth;
                coming.lowest = std::min(coming.lowest, coming.depth);
            } else if (!std::ranges::contains(kEmpty, name)) {
                ++coming.depth;
            }
            if (name == "br") {
                endLine(true);
            } else if (name == "hr") {
                endLine(false);
                push({LabelLine::Kind::Rule, {}, false});
            } else if (std::ranges::contains(kBreaks, name)) {
                endLine(false);
            } else if (std::ranges::contains(kGaps, name)) {
                space = !line.empty();
            }
            if (std::ranges::contains(kBold, name)) {
                if (!closing) {
                    ++boldDepth;
                } else if (boldDepth > 0) {
                    --boldDepth;
                }
            }
        });
    endLine(false);
    if (!lines.empty() && lines.back().kind == LabelLine::Kind::Text && lines.back().text.empty()) lines.pop_back();
    return lines;
}

} // namespace

std::vector<LabelLine> labelLines(std::string_view html) {
    return readLabel(html, false);
}

std::vector<LabelLine> noteLines(std::string_view html) {
    return readLabel(html, true);
}

std::string plainLabel(std::string_view html) {
    std::string text;
    for (const LabelLine& line : labelLines(html)) {
        if (line.text.empty()) continue;
        if (!text.empty()) text += ' ';
        text += line.text;
    }
    return text;
}

std::optional<manifest::Value> ownValue(const Setting& setting) {
    if (const bool* flag = std::get_if<bool>(&setting.value)) return *flag;
    if (const double* number = std::get_if<double>(&setting.value)) return *number;
    if (const std::string* text = std::get_if<std::string>(&setting.value)) return *text;
    if (const Setting::Rgb* rgb = std::get_if<Setting::Rgb>(&setting.value)) return colourText(*rgb);
    return std::nullopt;
}

std::optional<Setting::Value> settingValue(const Setting& setting, const manifest::Value& given) {
    using enum Setting::Type;
    const std::string* text = std::get_if<std::string>(&given);
    switch (setting.type) {
    case Slider:
        if (const double* number = std::get_if<double>(&given)) {
            return setting.minimum <= setting.maximum ? std::clamp(*number, setting.minimum, setting.maximum) : *number;
        }
        return std::nullopt;
    case Bool:
        if (const bool* flag = std::get_if<bool>(&given)) return *flag;
        return std::nullopt;
    case Color: {
        const std::optional<Colour> colour = text != nullptr ? parseColour(*text) : std::nullopt;
        if (!colour) return std::nullopt;
        return Setting::Rgb{colour->red / 255.0, colour->green / 255.0, colour->blue / 255.0};
    }
    case Combo:
        if (text != nullptr && std::ranges::contains(setting.options, *text, &Setting::Option::value)) return *text;
        return std::nullopt;
    case TextInput:
        if (text != nullptr && isPropertyText(*text)) return *text;
        return std::nullopt;
    case SceneTexture:
        if (text != nullptr && (text->empty() || isPicturePath(*text))) return *text;
        return std::nullopt;
    case Text:
    case Group:
    case Label:
    case Unknown:
        return std::nullopt;
    }
    return std::nullopt;
}

std::expected<std::string, std::string> scenePackage(const Project& project) {
    if (auto package = scenePackageName(project.file)) return std::move(*package);
    // parseProject() keeps a scene's file only when it is a plain path inside the item.
    return std::unexpected(project.file.empty()
                               ? "Its project.json does not name the scene's file as a path inside the item."
                               : "Its project.json names a scene file WallpaperX cannot read: it must be a .json file "
                                 "directly in the item's folder.");
}

SceneProperties sceneProperties(const Project& project) {
    SceneProperties out;
    std::size_t textReserved = 0;
    for (const Setting& setting : project.settings) {
        if (!holdsValue(setting.type) || setting.name == kAccentColour) continue;
        // Names are not quoted back, as in parseSetting.
        const auto leaveOut = [&](std::string_view why) {
            out.leftOut.push_back(std::format("A {} setting is not offered: {}.", setting.typeName, why));
        };
        std::string key = std::string(kSceneSettingPrefix) + setting.name;
        if (!isPropertyKey(key)) {
            leaveOut(std::format("its name is not 1 to {} letters, digits, \"_\", \"-\" or \".\"",
                                 kMaxPropertyKeyBytes - kSceneSettingPrefix.size()));
            continue;
        }
        if (std::ranges::contains(out.properties, key, &manifest::Property::key)) {
            leaveOut("another setting has its name");
            continue;
        }
        if (out.properties.size() >= manifest::kMaxWallpaperProperties) {
            leaveOut(std::format("WallpaperX sends at most {} settings for a wallpaper", manifest::kMaxWallpaperProperties));
            continue;
        }
        auto property = asProperty(setting, std::move(key));
        if (!property) {
            leaveOut(property.error());
            continue;
        }
        if (textReserved + property->second > kMaxPropertyTextTotalBytes) {
            leaveOut(std::format("the scene's settings would hold more than the {} bytes of text WallpaperX sends for a "
                                 "wallpaper",
                                 kMaxPropertyTextTotalBytes));
            continue;
        }
        textReserved += property->second;
        out.properties.push_back(std::move(property->first));
    }
    // The text bound left over is shared out among the text settings, each up to the daemon's own
    // bound, so that every value the properties accept together stays within it.
    // So is that of paths, among the picture settings.
    const auto shareOut = [&out](manifest::Property::Type type, std::size_t left, std::size_t most) {
        auto texts = out.properties | std::views::filter([type](const manifest::Property& p) { return p.type == type; });
        const auto count = static_cast<std::size_t>(std::ranges::distance(texts));
        for (manifest::Property& text : texts) text.maxBytes = std::min(most, std::get<std::string>(text.fallback).size() + left / count);
    };
    shareOut(manifest::Property::Type::Text, kMaxPropertyTextTotalBytes - textReserved, kMaxPropertyTextBytes);
    shareOut(manifest::Property::Type::Picture, kMaxPicturePathTotalBytes, kMaxPicturePathBytes);
    return out;
}

std::expected<SceneWallpaper, std::string> sceneWallpaper(const Project& project) {
    if (project.kind != Project::Kind::Scene) return std::unexpected("It is a Wallpaper Engine item but not a scene.");
    auto package = scenePackage(project);
    if (!package) return std::unexpected(std::move(package.error()));
    SceneProperties offered = sceneProperties(project);
    SceneWallpaper out;
    out.wallpaper.type = "scene";
    out.wallpaper.title = project.title;
    out.wallpaper.tags = project.tags;
    out.wallpaper.assetName = std::move(*package);
    out.wallpaper.properties = std::move(offered.properties);
    out.leftOut = std::move(offered.leftOut);
    return out;
}

std::expected<Project, std::string> parseProject(std::string_view json) {
    auto parsed = parseJsonDocument(json, kProjectName);
    if (!parsed) return std::unexpected(std::move(parsed.error()));
    const Json& doc = *parsed;
    if (!doc.is_object()) return refuse("is not a JSON object.");

    Project project;
    const auto type = doc.find("type");
    if (type == doc.end() || !type->is_string() || type->get_ref<const std::string&>().empty()) {
        return refuse("has no type.");
    }
    project.typeName = type->get<std::string>();
    project.kind = equalsIgnoringAsciiCase(project.typeName, "scene")   ? Project::Kind::Scene
                   : equalsIgnoringAsciiCase(project.typeName, "video") ? Project::Kind::Video
                   : equalsIgnoringAsciiCase(project.typeName, "web")   ? Project::Kind::Web
                                                                        : Project::Kind::Other;

    // Required of a video only, so another kind is still told apart by why it cannot be shown.
    if (const auto file = doc.find("file");
        file != doc.end() && file->is_string() && manifest::isPlainRelativePath(file->get_ref<const std::string&>())) {
        project.file = file->get<std::string>();
    } else if (project.kind == Project::Kind::Video) {
        return refuse("does not name its file as a plain path inside the item.");
    }

    if (const auto preview = doc.find("preview");
        preview != doc.end() && !preview->is_null() && !(preview->is_string() && preview->get_ref<const std::string&>().empty())) {
        if (!preview->is_string() || !manifest::isPlainRelativePath(preview->get_ref<const std::string&>())) {
            return refuse("does not name its preview as a plain path inside the item.");
        }
        project.preview = preview->get<std::string>();
    }
    if (const auto title = doc.find("title"); title != doc.end()) {
        if (!title->is_string()) return refuse("has a title that is not text.");
        project.title = title->get<std::string>();
    }
    if (const auto tags = doc.find("tags"); tags != doc.end()) {
        if (!tags->is_array() || !std::ranges::all_of(*tags, &Json::is_string)) {
            return refuse("has tags that are not a list of text.");
        }
        for (const Json& tag : *tags) project.tags.push_back(tag.get<std::string>());
    }
    readSettings(doc, project);
    if (project.kind == Project::Kind::Scene && !sceneProperties(project).leftOut.empty()) project.unmet.add(Unmet::Kind::Word, Unmet::Shows::SettingLost, "a setting that is not offered", kProjectPlace);
    ReadObject read(doc);
    for (const char* key : {"type", "file", "preview", "title", "tags", "general"}) read.used(key);
    noteUnused(read, "project", kProjectKeys, project.unmet, kProjectPlace, Unmet::Shows::Setting);
    // Nothing else is drawn from its project.json.
    if (project.kind != Project::Kind::Scene) project.unmet = {};
    return project;
}

} // namespace wallpaperx::we
