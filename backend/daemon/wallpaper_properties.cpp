// SPDX-License-Identifier: GPL-3.0-or-later

#include "wallpaper_properties.h"

#include "log_escape.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>

namespace wallpaperx {
namespace {

constexpr const char* kSpeed = "speed";
constexpr const char* kMute = "mute";
constexpr const char* kVolume = "volume";
constexpr const char* kPaused = "paused";
constexpr std::string_view kAppliedKeys[] = {kSpeed, kMute, kVolume, kPaused, kPositionKey, kPositionZoomKey,
                                             kPositionXKey, kPositionYKey};

// What a wallpaper's texts take of their bounds. A text setting's may look like a path, so those count in both together.
struct TextBytes {
    std::size_t plain = 0;
    std::size_t paths = 0;

    void add(const PropertyValue& value) {
        const auto* text = std::get_if<std::string>(&value);
        if (text != nullptr) (isPicturePath(*text) ? paths : plain) += text->size();
    }
    bool within() const {
        return plain <= kMaxPropertyTextTotalBytes && plain + paths <= kMaxPropertyTextTotalBytes + kMaxPicturePathTotalBytes;
    }
};

std::string propertyError(const std::string& key, const PropertyValue& value) {
    if (!isPropertyKey(key)) {
        return "property name " + sanitizeForLog(key, 128) + " must be 1 to " + std::to_string(kMaxPropertyKeyBytes) +
               " ASCII letters, digits, '_', '-' or '.'";
    }
    const double* number = std::get_if<double>(&value);
    if (number != nullptr && !std::isfinite(*number)) return "property " + key + " is not a finite number";
    const bool mode = std::holds_alternative<PositionMode>(value);
    if (key == kPositionKey) {
        return mode ? std::string() : "property position must be " + positionModesText("or");
    }
    const auto* text = std::get_if<std::string>(&value);
    if (mode || (text != nullptr && !isSceneSettingKey(key))) {
        return "property " + key + " is a string but not a colour \"#rrggbb\"";
    }
    if (text != nullptr) {
        if (isPropertyText(*text) || isPicturePath(*text)) return {};
        if (text->starts_with('/') && text->size() > kMaxPicturePathBytes) {
            return "property " + key + " is a path longer than " + std::to_string(kMaxPicturePathBytes) + " bytes";
        }
        return text->size() > kMaxPropertyTextBytes && !text->starts_with('/')
                   ? "property " + key + " is text longer than " + std::to_string(kMaxPropertyTextBytes) + " bytes"
                   : "property " + key + " is text that is not valid UTF-8 or holds a control character";
    }
    if (key == kPositionZoomKey && (number == nullptr || !positionZoomAllowed(*number))) {
        return "property position.zoom must be a number from " + std::format("{} to {}", kMinPositionZoom, kMaxPositionZoom);
    }
    if ((key == kPositionXKey || key == kPositionYKey) && (number == nullptr || !positionOffsetAllowed(*number))) {
        return "property " + key + " must be a number from " +
               std::format("{} to {}", -kMaxPositionOffset, kMaxPositionOffset);
    }
    if (key == kSpeed && (number == nullptr || !std::ranges::contains(kPlaybackSpeeds, *number))) {
        return "property speed must be " + playbackSpeedsText("or");
    }
    if (key == kMute && !std::holds_alternative<bool>(value)) return "property mute must be a boolean";
    if (key == kPaused && !std::holds_alternative<bool>(value)) return "property paused must be a boolean";
    if (key == kVolume && (number == nullptr || *number < 0 || *number > 1)) {
        return "property volume must be a number from 0 to 1";
    }
    return {};
}

nlohmann::json toJson(const PropertyValue& value) {
    if (const auto* colour = std::get_if<Colour>(&value)) return toString(*colour);
    if (const auto* mode = std::get_if<PositionMode>(&value)) return toString(*mode);
    if (const auto* text = std::get_if<std::string>(&value)) return *text;
    if (const auto* flag = std::get_if<bool>(&value)) return *flag;
    return std::get<double>(value);
}

}  // namespace

std::optional<PropertyValue> propertyFromText(std::string_view text) {
    if (const auto colour = parseColour(text)) return *colour;
    if (const auto mode = positionModeFromName(text)) return *mode;
    return std::nullopt;
}

bool isSceneSettingKey(std::string_view key) {
    return key.size() > kSceneSettingPrefix.size() && key.starts_with(kSceneSettingPrefix);
}

std::optional<PropertyValue> propertyFromText(std::string_view key, std::string_view text) {
    if (!isSceneSettingKey(key)) return propertyFromText(text);
    return std::string(text);
}

std::string propertiesError(const WallpaperProperties& properties) {
    if (properties.size() > kMaxProperties) {
        return "at most " + std::to_string(kMaxProperties) + " properties, got " + std::to_string(properties.size());
    }
    for (const auto& [key, value] : properties) {
        if (std::string why = propertyError(key, value); !why.empty()) return why;
    }
    TextBytes texts;
    for (const auto& [key, value] : properties) texts.add(value);
    if (!texts.within()) {
        return "at most " + std::to_string(kMaxPropertyTextTotalBytes) + " bytes of text and " +
               std::to_string(kMaxPicturePathTotalBytes) + " bytes of picture paths across a wallpaper's properties";
    }
    return {};
}

WallpaperProperties usableProperties(const WallpaperProperties& properties, int& dropped, int& clampedVolumes,
                                     int& snappedSpeeds) {
    WallpaperProperties usable;
    TextBytes kept;
    const auto consider = [&](const std::string& key, const PropertyValue& read) {
        PropertyValue value = read;
        double* volume = key == kVolume ? std::get_if<double>(&value) : nullptr;
        const bool clamped = volume != nullptr && std::isfinite(*volume) && (*volume < 0 || *volume > 1);
        if (clamped) *volume = std::clamp(*volume, 0.0, 1.0);
        double* speed = key == kSpeed ? std::get_if<double>(&value) : nullptr;
        const bool snapped = speed != nullptr && std::isfinite(*speed) && *speed > 0 &&
                             !std::ranges::contains(kPlaybackSpeeds, *speed);
        if (snapped) *speed = nearestPlaybackSpeed(*speed);
        TextBytes with = kept;
        with.add(value);
        if (usable.size() < kMaxProperties && with.within() && propertyError(key, value).empty()) {
            kept = with;
            usable.emplace(key, std::move(value));
            if (clamped) ++clampedVolumes;
            if (snapped) ++snappedSpeeds;
        } else {
            ++dropped;
        }
    };
    // The keys the daemon applies first, so the cap only ever drops keys it passes through.
    for (const std::string_view applied : kAppliedKeys) {
        if (const auto it = properties.find(std::string(applied)); it != properties.end()) {
            consider(it->first, it->second);
        }
    }
    for (const auto& [key, read] : properties) {
        if (!std::ranges::contains(kAppliedKeys, std::string_view(key))) consider(key, read);
    }
    return usable;
}

std::string positionError(const WallpaperProperties& properties, std::string_view type) {
    const PositionMode mode = placement(properties).mode;
    if (positionModeAllowed(type, mode)) return {};
    return "property position " + std::string(toString(mode)) + " is for still images only";
}

Placement placement(const WallpaperProperties& properties) {
    const auto number = [&](std::string_view key, double fallback) {
        const auto it = properties.find(std::string(key));
        const double* value = it == properties.end() ? nullptr : std::get_if<double>(&it->second);
        return value != nullptr ? *value : fallback;
    };
    Placement result;
    const auto it = properties.find(std::string(kPositionKey));
    if (const auto* mode = it == properties.end() ? nullptr : std::get_if<PositionMode>(&it->second)) {
        result.mode = *mode;
    }
    if (result.mode != PositionMode::Free) return result;
    result.zoom = number(kPositionZoomKey, result.zoom);
    result.x = number(kPositionXKey, result.x);
    result.y = number(kPositionYKey, result.y);
    return result;
}

double playbackSpeed(const WallpaperProperties& properties) {
    const auto it = properties.find(kSpeed);
    const double* speed = it == properties.end() ? nullptr : std::get_if<double>(&it->second);
    return speed == nullptr ? 1.0 : nearestPlaybackSpeed(*speed);
}

bool wallpaperMuted(const WallpaperProperties& properties) {
    const auto it = properties.find(kMute);
    const bool* mute = it == properties.end() ? nullptr : std::get_if<bool>(&it->second);
    return mute != nullptr && *mute;
}

bool wallpaperPaused(const WallpaperProperties& properties) {
    const auto it = properties.find(kPaused);
    const bool* paused = it == properties.end() ? nullptr : std::get_if<bool>(&it->second);
    return paused != nullptr && *paused;
}

float wallpaperVolume(const WallpaperProperties& properties) {
    const auto it = properties.find(kVolume);
    const double* volume = it == properties.end() ? nullptr : std::get_if<double>(&it->second);
    if (volume == nullptr || !std::isfinite(*volume)) return 1.0f;
    const auto position = static_cast<float>(std::clamp(*volume, 0.0, 1.0));
    // Cubed, as desktop mixers do, so the slider's middle sounds like the middle.
    return position * position * position;
}

nlohmann::json toJson(const WallpaperProperties& properties) {
    nlohmann::json object = nlohmann::json::object();
    for (const auto& [key, value] : properties) object[key] = toJson(value);
    return object;
}

// Not toJson(properties).dump(): destroying a non-empty nlohmann object allocates inside its
// noexcept destructor, and this runs on every manager call that saves, where an allocation
// failure must stay a std::bad_alloc rather than std::terminate. Scalars allocate nothing when
// destroyed, so each key and value is still dumped by nlohmann, in the map order dump() uses.
std::string toJsonText(const WallpaperProperties& properties) {
    if (properties.empty()) return {};
    std::string text = "{";
    for (const auto& [key, value] : properties) {
        if (text.size() > 1) text += ',';
        text += nlohmann::json(key).dump();
        text += ':';
        text += toJson(value).dump();
    }
    text += '}';
    return text;
}

std::string changedPropertiesText(const WallpaperProperties& before, const WallpaperProperties& after) {
    std::string text = "{";
    const auto add = [&text](const std::string& key, const nlohmann::json& value) {
        if (text.size() > 1) text += ',';
        text += nlohmann::json(key).dump();
        text += ':';
        text += value.dump();
    };
    for (const auto& [key, value] : after) {
        const auto was = before.find(key);
        if (was == before.end() || was->second != value) add(key, toJson(value));
    }
    for (const auto& [key, value] : before) {
        if (!after.contains(key)) add(key, nullptr);
    }
    text += '}';
    return text;
}

WallpaperProperties propertiesFromJson(const std::string& text, int& dropped) {
    WallpaperProperties properties;
    if (text.empty()) return properties;
    const nlohmann::json field = nlohmann::json::parse(text, nullptr, false);
    if (!field.is_object()) {
        ++dropped;
        return properties;
    }
    for (const auto& [key, value] : field.items()) {
        if (value.is_number()) {
            properties.emplace(key, value.get<double>());
        } else if (value.is_boolean()) {
            properties.emplace(key, value.get<bool>());
        } else if (const auto text = value.is_string() ? propertyFromText(key, value.get<std::string>()) : std::nullopt) {
            properties.emplace(key, *text);
        } else {
            ++dropped;
        }
    }
    return properties;
}

}  // namespace wallpaperx
