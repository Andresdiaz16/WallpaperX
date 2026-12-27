// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "playback_speed.h"
#include "property_rules.h"
#include "wallpaper_position.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <nlohmann/json_fwd.hpp>

namespace wallpaperx {

// wallpaper.json's three property types -- float, bool, color -- the one string the daemon itself
// gives a meaning, "position"'s mode, and the text a scene's own choice or text setting holds.
using PropertyValue = std::variant<double, bool, Colour, PositionMode, std::string>;

// A string value as a client or the config file gives it: "#rrggbb" in either case, or a position
// mode's name. Nothing for any other text.
std::optional<PropertyValue> propertyFromText(std::string_view text);

// The same for the value of `key`, except under a scene's own setting (kSceneSettingPrefix), where
// every string is text as written -- a colour's or a mode's included, since only the item says what
// kind the setting is. Whether the value may be stored under that key is propertiesError()'s to say.
std::optional<PropertyValue> propertyFromText(std::string_view key, std::string_view text);

// Whether `key` names a scene's own setting.
bool isSceneSettingKey(std::string_view key);

// A wallpaper's edited property values by key, as a client set them. The daemon does not read
// wallpaper.json, so a value is checked for what it is and not against the range its wallpaper
// declares: that is the app's to enforce, and nothing here depends on it.
using WallpaperProperties = std::map<std::string, PropertyValue>;

// Why `properties` cannot be stored, or empty when it can, within kMaxProperties. Keys are
// isPropertyKey() (property_rules.h); numbers
// are finite; "speed" is one of kPlaybackSpeeds, "mute" and "paused" bools, "volume" a number from 0 to 1,
// "position" a mode, "position.zoom" and "position.x"/"position.y" numbers within Free mode's bounds,
// the keys the daemon gives a meaning. A mode under any other key is refused. Text is taken only
// under a scene's own setting, within kMaxPropertyTextBytes and kMaxPropertyTextTotalBytes, and only
// text safe to show and log as it is: valid UTF-8 with no control or direction-changing character.
//
// Not whether the mode suits the wallpaper's type: see positionError().
std::string propertiesError(const WallpaperProperties& properties);

// `properties` without the entries propertiesError() would refuse, and without those past
// kMaxProperties -- the keys the daemon gives a meaning counted first -- adding how many were left
// out to `dropped`. For a config file, where one bad value must not cost the wallpaper it rides on.
// Two are moved instead, each counted: a numeric "volume" outside 0 to 1 to the nearer end, in
// `clampedVolumes`, since a build before "volume" was reserved stored whatever range the wallpaper
// declared; and a positive "speed" that is not one of kPlaybackSpeeds to the nearest of all of
// them, in `snappedSpeeds`, since a config file may hold any speed the wallpaper declared. Not the
// nearest the wallpaper offers: the daemon does not know its range.
WallpaperProperties usableProperties(const WallpaperProperties& properties, int& dropped, int& clampedVolumes,
                                     int& snappedSpeeds);

// Why a wallpaper of `type` cannot be shown as `properties` position it, or empty when it can:
// Tile is for still images only.
std::string positionError(const WallpaperProperties& properties, std::string_view type);

// How the four position properties lay the wallpaper out, each absent one at its default. Zoom and
// offset only in Free mode, which alone reads them, so two placements compare equal exactly when
// they draw the same.
Placement placement(const WallpaperProperties& properties);

// What "speed" says a video plays at: 1 without one, else one of kPlaybackSpeeds.
double playbackSpeed(const WallpaperProperties& properties);

// The wallpaper's own sound level: "mute" switches it off, unset means on.
bool wallpaperMuted(const WallpaperProperties& properties);

// Whether "paused" holds the wallpaper on its picture, whatever its screen's pause mode; unset plays.
bool wallpaperPaused(const WallpaperProperties& properties);

// The gain that "volume", a slider's position from 0 to 1, has the sound play at: 0 to 1, and 1 without one.
float wallpaperVolume(const WallpaperProperties& properties);

// An object of numbers, booleans, "#rrggbb" strings, mode names and a scene setting's text: the form
// both the config file and GetStatus carry.
nlohmann::json toJson(const WallpaperProperties& properties);

// toJson() as text, the form a config row carries; empty when there are no properties.
std::string toJsonText(const WallpaperProperties& properties);

// The entries `after` adds or changes over `before`, and those it drops as null, as a JSON object; "{}" for none.
std::string changedPropertiesText(const WallpaperProperties& before, const WallpaperProperties& after);

// The reverse: each value by its JSON type, adding to `dropped` one for each value no PropertyValue
// can hold and one for text that is not an object. Types only; usableProperties() applies the rules.
WallpaperProperties propertiesFromJson(const std::string& text, int& dropped);

}  // namespace wallpaperx
