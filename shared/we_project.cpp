// SPDX-License-Identifier: GPL-2.0-or-later

#include "we_project.h"

#include "ascii_case.h"
#include "json_document.h"
#include "wallpaper_manifest.h"
#include "we_numbers.h"

#include <algorithm>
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

// "r g b".
std::optional<Setting::Rgb> parseRgb(std::string_view text) {
    return numberArray<std::tuple_size_v<Setting::Rgb>>(text);
}

std::unexpected<std::string> refuse(std::string_view what) {
    return std::unexpected(std::format("project.json {}", what));
}

// Names are not quoted back: they can hold anything, a bidirectional override included.
std::expected<Setting, std::string> parseSetting(const std::string& name, const Json& spec) {
    if (!spec.is_object()) return refuse("has a setting that is not an object.");
    Setting setting;
    setting.name = name;

    if (const auto type = spec.find("type"); type == spec.end()) {
        setting.type = Setting::Type::Label;
    } else if (!type->is_string()) {
        return refuse("has a setting whose type is not text.");
    } else {
        setting.typeName = type->get<std::string>();
        setting.type = typeOf(setting.typeName);
    }
    const auto text = [&spec](const char* key, std::string& into) {
        const auto it = spec.find(key);
        if (it == spec.end()) return true;
        if (!it->is_string()) return false;
        into = it->get<std::string>();
        return true;
    };
    if (!text("text", setting.text)) return refuse("has a setting whose label is not text.");
    if (!text("condition", setting.condition)) return refuse("has a setting whose condition is not text.");
    if (const auto order = spec.find("order"); order != spec.end()) {
        if (!order->is_number_integer()) return refuse("has a setting whose order is not a whole number.");
        setting.order = wholeNumber(*order);
    }

    const auto value = spec.find("value");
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
        const auto number = [&spec](const char* key) -> std::optional<double> {
            const auto it = spec.find(key);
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
        if (const auto precision = spec.find("precision"); precision != spec.end()) {
            if (!precision->is_number_integer() || wholeNumber(*precision) < 0 ||
                wholeNumber(*precision) > std::numeric_limits<int>::max()) {
                return refuse("has a slider setting whose precision is not a whole number.");
            }
            setting.precision = int(wholeNumber(*precision));
        }
        if (const auto fraction = spec.find("fraction"); fraction != spec.end()) {
            if (!fraction->is_boolean()) return refuse("has a slider setting whose fraction is not true or false.");
            setting.fraction = fraction->get<bool>();
        }
        break;
    }
    case Combo: {
        if (!hasValue || !value->is_string()) return refuse("has a choice setting whose value is not text.");
        setting.value = value->get<std::string>();
        const auto options = spec.find("options");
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
    case SceneTexture:
        if (!hasValue || !value->is_string()) return refuse("has a text setting whose value is not text.");
        setting.value = value->get<std::string>();
        break;
    case Text:
    case Group:
    case Label:
    case Unknown:
        break;
    }
    return setting;
}

// general.properties into `project`, each malformed setting left out with its sentence, and its
// supportsaudioprocessing.
void readSettings(const Json& doc, Project& project) {
    const auto general = doc.find("general");
    if (general == doc.end() || general->is_null()) return;
    if (!general->is_object()) {
        project.settingProblems.push_back("project.json has a \"general\" that is not an object.");
        return;
    }
    if (const auto audio = general->find("supportsaudioprocessing"); audio != general->end()) {
        project.reactsToSound = audio->is_boolean() && audio->get<bool>();
    }
    const auto properties = general->find("properties");
    if (properties == general->end() || properties->is_null()) return;
    if (!properties->is_object()) {
        project.settingProblems.push_back("project.json has settings that are not an object.");
        return;
    }
    for (const auto& [name, spec] : properties->items()) {
        if (auto setting = parseSetting(name, spec)) {
            project.settings.push_back(std::move(*setting));
        } else {
            project.settingProblems.push_back(std::move(setting.error()));
        }
    }
    std::ranges::stable_sort(project.settings, {}, &Setting::order);
}

constexpr std::string_view kAccentColour = "schemecolor";
constexpr std::string_view kSceneFileSuffix = ".json";

// A label as plain text: an author's may hold HTML, which is never shown as such (nor its images
// fetched), so tags are dropped, the common entities read and runs of white space made one.
std::string plainLabel(std::string_view html) {
    static constexpr std::pair<std::string_view, std::string_view> kEntities[] = {
        {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&nbsp;", " "}};
    std::string text;
    bool space = false;
    const auto put = [&](std::string_view part) {
        for (const char c : part) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                space = !text.empty();
                continue;
            }
            if (space) text += ' ';
            space = false;
            text += c;
        }
    };
    // As HTML reads it: '<' opens a tag only before a letter, '/', '!' or '?'; any other is text.
    const auto opensTag = [html](std::size_t i) {
        if (html[i] != '<' || i + 1 >= html.size()) return false;
        const char next = html[i + 1];
        return (next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') || next == '/' || next == '!' || next == '?';
    };
    for (std::size_t i = 0; i < html.size();) {
        if (const std::size_t end = opensTag(i) ? html.find('>', i) : std::string_view::npos; end != std::string_view::npos) {
            put(" ");
            i = end + 1;
            continue;
        }
        if (html[i] == '&') {
            const auto entity = std::ranges::find_if(kEntities, [&](const auto& e) { return html.substr(i).starts_with(e.first); });
            if (entity != std::end(kEntities)) {
                put(entity->second);
                i += entity->first.size();
                continue;
            }
        }
        put(html.substr(i, 1));
        ++i;
    }
    return text;
}

std::uint8_t colourByte(double fraction) {
    return static_cast<std::uint8_t>(std::lround(std::clamp(fraction, 0.0, 1.0) * 255.0));
}

// `setting` as a property keyed `key`, and the most text bytes a value it accepts can hold; or why
// it cannot be offered.
std::expected<std::pair<manifest::Property, std::size_t>, std::string> asProperty(const Setting& setting, std::string key) {
    using Type = manifest::Property::Type;
    manifest::Property property;
    property.key = std::move(key);
    // A label with a control or direction-changing character is not shown, as no item text is.
    property.label = plainLabel(setting.text);
    if (property.label.empty() || !showsAsWritten(property.label)) property.label = setting.name;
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
        property.fallback = toString(Colour{colourByte((*rgb)[0]), colourByte((*rgb)[1]), colourByte((*rgb)[2])});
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
                const bool shown = !label.empty() && showsAsWritten(label);
                property.options.push_back({shown ? std::move(label) : option.value, option.value});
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
    case Setting::Type::Text:
    case Setting::Type::Group:
    case Setting::Type::SceneTexture:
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
        return true;
    case Text:
    case Group:
    case SceneTexture:
    case Label:
    case Unknown:
        return false;
    }
    return false;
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
        if (text != nullptr) return *text;
        return std::nullopt;
    case Text:
    case Group:
    case SceneTexture:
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
    auto texts = out.properties | std::views::filter([](const manifest::Property& p) { return p.type == manifest::Property::Type::Text; });
    if (const auto count = static_cast<std::size_t>(std::ranges::distance(texts)); count > 0) {
        const std::size_t share = (kMaxPropertyTextTotalBytes - textReserved) / count;
        for (manifest::Property& text : texts) {
            text.maxBytes = std::min(kMaxPropertyTextBytes, std::get<std::string>(text.fallback).size() + share);
        }
    }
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
    return project;
}

} // namespace wallpaperx::we
