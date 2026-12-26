// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A Wallpaper Engine item's project.json (docs/phase4/spec_project_json.md), and its settings as the
// shared manifest reader's properties (wallpaper_manifest.h).

#include "wallpaper_manifest.h"
#include "we_unmet.h"

#include <array>
#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace wallpaperx::we {

inline constexpr const char* kProjectName = "project.json";
// Far above any real project.json; a larger one is refused, not read.
inline constexpr std::size_t kMaxProjectBytes = 1 << 20;
// Steam's app id for Wallpaper Engine: its Workshop items are under workshop/content/<this>.
inline constexpr const char* kAppId = "431960";
// The setting holding the surrounding interface's accent colour, not the scene's.
inline constexpr std::string_view kAccentColour = "schemecolor";

// One user setting under general.properties.
struct Setting {
    // Label is a heading with no type at all; Unknown is a type this reader does not know.
    enum class Type { Color, Bool, Slider, Combo, TextInput, Text, Group, SceneTexture, Label, Unknown };
    struct Option {
        std::string label;
        std::string value;
        friend bool operator==(const Option&, const Option&) = default;
    };
    using Rgb = std::array<double, 3>;
    // By type: Rgb for Color, bool for Bool, double for Slider (held within min..max unless that is
    // empty), text for Combo (the chosen option's value), TextInput and SceneTexture (the path of the picture or video the user chose, empty
    // for the scene's own, which it always is as read from project.json); nothing for the rest.
    using Value = std::variant<std::monostate, bool, double, std::string, Rgb>;

    // What scenes bind to it by.
    std::string name;
    Type type = Type::Unknown;
    // As written, for Unknown.
    std::string typeName;
    // May hold HTML; never to be shown as rich text.
    std::string text;
    // `order`, or `index` + 100 where it has none (spec_project_json.md: order = index + 100); 0 when it
    // has neither, or an `index` that is not a whole number. Either is a whole number written as an
    // integer or as a float such as 5.0; 2.5 and "5" are not, and an `order` that is not refuses the setting.
    long long order = 0;
    Value value;
    std::string condition;
    // Slider only.
    double minimum = 0.0;
    double maximum = 0.0;
    std::optional<double> step;
    std::optional<int> precision;
    bool fraction = true;
    // Combo only.
    std::vector<Option> options;

    friend bool operator==(const Setting&, const Setting&) = default;
};

struct Project {
    enum class Kind { Scene, Video, Web, Other };

    Kind kind = Kind::Other;
    // As written; compared without case.
    std::string typeName;
    // Plain relative paths, not yet checked to name a file. A scene's file is inside its package.
    // Empty for a kind other than video that names none as a plain path.
    std::string file;
    // Empty when project.json names none, or names it as null or "".
    std::string preview;
    std::string title;
    std::vector<std::string> tags;
    // Ascending by `order`, ties in the file's order; a malformed one is left out.
    std::vector<Setting> settings;
    // A sentence for each setting left out, or for all of them when "general" or its "properties"
    // is malformed.
    std::vector<std::string> settingProblems;
    // What of a scene's project.json is not done.
    UnmetList unmet;
};

// The error is a sentence for the user. Setting types are matched without case. A malformed setting
// never refuses the item.
std::expected<Project, std::string> parseProject(std::string_view json);

// Whether a setting of `type` carries a value a scene is drawn with, and so can be given one.
bool holdsValue(Setting::Type type);

// One line of an author's label, as plain text to be shown as written: never markup.
struct LabelLine {
    enum class Kind { Text, Rule };
    Kind kind = Kind::Text;
    // Text only; empty for a blank line between two others.
    std::string text;
    // Text only: it has a letter, and every letter of it (in any script; a bullet or an emoji is none) was
    // inside <b>, <strong>, a heading or <th>.
    bool bold = false;
    friend bool operator==(const LabelLine&, const LabelLine&) = default;
};
// A label's HTML as lines: split at <br>, <hr> (a Rule) and block tags, table cells and the words either
// side of an image parted by a space, white space collapsed as HTML does, comments dropped, the common and
// numeric entities read. Every other tag is dropped with nothing in its place: a link shows its text, an
// image nothing. An entity for a control or direction-changing character reads as nothing; a line holding
// one written as itself is left out, as no item text is shown with one. No blank line first, last or twice
// in a row.
std::vector<LabelLine> labelLines(std::string_view html);
// labelLines() for an author's note, with every web address in it cut out, wherever its formatting tags fall,
// and with it what it leaves with no word to belong to: the brackets or quotes that held nothing else, loose
// punctuation, and the end of a tag the author broke around it. The words beside it stay, and the punctuation
// that belongs to them. A line left with no word is left out: one of bullets, arrows, dashes, emoji or its
// number in a list. A tag the author escaped, to be read, is kept whole, the address in it too
// (we_note_addresses.h).
std::vector<LabelLine> noteLines(std::string_view html);
// labelLines() as one line: its lines' text joined by spaces, rules and blank lines left out.
std::string plainLabel(std::string_view html);

// The value a setting holds in project.json as a client sends one (a colour as "#rrggbb"), or nothing
// for a setting that holds none.
std::optional<manifest::Value> ownValue(const Setting& setting);

// What `given` sets `setting` to, as the daemon draws it, or nothing when it is not a value of the
// setting's kind: the daemon then draws the item's own value, and wpxctl refuses to send it. A slider's is
// held within min..max unless that is empty; a colour's is "#rrggbb" text.
std::optional<Setting::Value> settingValue(const Setting& setting, const manifest::Value& given);

// The package a scene's file is read from, beside project.json: "scene.json" from "scene.pkg".
// Nothing unless `sceneFile` is a ".json" name with no folder in it.
std::optional<std::string> scenePackageName(std::string_view sceneFile);
// scenePackageName() of a scene's file, or a sentence for the user saying why it has none.
std::expected<std::string, std::string> scenePackage(const Project& project);

// A scene's settings as the properties a client offers and sends: each keyed kSceneSettingPrefix +
// its name, a slider as a float, a switch as a bool, a colour as "#rrggbb", a choice and a text input
// as text. Every value any of them accepts is one the daemon stores, within its count and text
// bounds taken together, a picture as its path or empty; a setting that cannot be offered so is left out, and the daemon draws it
// with the item's own value. The accent colour ("schemecolor") is the surrounding interface's, not
// the scene's, and settings with no value are headings: both are left out silently.
struct SceneProperties {
    // In the settings' order.
    std::vector<manifest::Property> properties;
    // A sentence for each setting with a value that was left out.
    std::vector<std::string> leftOut;
};
SceneProperties sceneProperties(const Project& project);

// A scene item as the app and wpxctl offer it: a wallpaper of type "scene" with the project's title and
// tags, its package as the asset and sceneProperties() as its properties. Whether the package is in the
// item's folder is the caller's to ask. Refuses an item that is not a scene, or names no package, with a
// sentence for the user.
struct SceneWallpaper {
    manifest::Manifest wallpaper;
    // sceneProperties()'s.
    std::vector<std::string> leftOut;
};
std::expected<SceneWallpaper, std::string> sceneWallpaper(const Project& project);

} // namespace wallpaperx::we
