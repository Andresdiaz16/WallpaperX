// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A Wallpaper Engine scene's settings page as its author laid it out (docs/phase4/spec_project_json.md):
// settings in `order`, labels, collapsible groups, and the `condition` that shows or hides each. Only
// what the page shows; what is sent to the daemon is sceneProperties()' alone.

#include "wallpaper_manifest.h"
#include "we_project.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wallpaperx::we {

// A `condition`. The grammar, with JavaScript's precedence:
//   or      := and ("||" and)*
//   and     := compare ("&&" compare)*
//   compare := unary (("==" | "!=") unary)?
//   unary   := "!" unary | "(" or ")" | name ".value" | "true" | "false" | number | 'text'
// White space anywhere between tokens; a number is decimal with an optional '-' and fraction; text
// runs to the next single quote. Truth and == are JavaScript's: text is true when not empty, a number
// when not 0, and a bool compared with anything else is 0 or 1, text with a number the number it
// spells ("4" == 4, "" == 0).
class Condition {
public:
    // What `name`.value holds, or nothing when it holds none.
    using Lookup = std::function<std::optional<manifest::Value>(std::string_view name)>;

    // Always true.
    Condition() = default;
    // Nothing for text outside the grammar, or nested deeper than a person writes. Empty or blank
    // text is always true.
    static std::optional<Condition> parse(std::string_view text);

    // The names it reads, in order, repeats included.
    std::vector<std::string> names() const;
    // Those of names() that are a side of an == or !=.
    std::vector<std::string> comparedNames() const;
    // Nothing when a name it reads has no value; every name is read, so the answer never depends on
    // one that has none.
    std::optional<bool> holds(const Lookup& valueOf) const;

    friend bool operator==(const Condition&, const Condition&) = default;

private:
    struct Node {
        enum class Kind : std::uint8_t { Name, Literal, Not, Equal, NotEqual, And, Or };
        Kind kind = Kind::Literal;
        // Name: the setting's name; Literal: the value.
        std::string name;
        manifest::Value literal;
        // Operands, by index into m_nodes; Not uses `left` alone.
        std::size_t left = 0;
        std::size_t right = 0;
        friend bool operator==(const Node&, const Node&) = default;
    };
    class Parser;

    std::optional<manifest::Value> evaluate(std::size_t at, const Lookup& valueOf) const;

    // Operands before the nodes using them; the root last. Empty is always true.
    std::vector<Node> m_nodes;
};

// Which conditions of a project can be judged. `project` outlives it.
class ConditionJudge {
public:
    explicit ConditionJudge(const Project& project);
    // The setting's; nothing for one outside the grammar, naming a setting that holds no value, or comparing a colour: it reaches a
    // condition as "#rrggbb", but its author compares it with "r g b" text whose digits are not kept. Such a setting is always shown.
    std::optional<Condition> of(const Setting& setting) const;

private:
    std::set<std::string_view> m_valued;
    std::set<std::string_view> m_colours;
};

// The most decimals a slider's value is shown with, whatever its `precision`.
inline constexpr int kMaxShownDecimals = 6;

struct PageEntry {
    enum class Kind { Setting, Label, Group };
    Kind kind = Kind::Setting;
    // Setting: its property's key.
    std::string key;
    // Label: what it shows; Group: its heading, one line, or none when neither its text nor its name
    // has any to show.
    std::vector<LabelLine> lines;
    // Setting, a slider with a `precision`: the decimals its value is shown with, at most kMaxShownDecimals.
    std::optional<int> decimals;
    Condition condition;
    // The group it is in, by index into the page's entries: the last Group before it. Never set on a Group.
    std::optional<std::size_t> group;

    friend bool operator==(const PageEntry&, const PageEntry&) = default;
};

struct SettingsPage {
    // In the author's order.
    std::vector<PageEntry> entries;
    // Each setting's own value in project.json, by name: what a condition reads of a setting the page
    // is not given a value for.
    std::vector<std::pair<std::string, manifest::Value>> ownValues;
    // The item declares a setting the scene is drawn with, offered or not: one holding a value other than
    // kAccentColour, or one refused when read (Project::settingProblems).
    bool declaresSettings = false;
    // we::settingsLeftOut() of the project.
    bool settingsLeftOut = false;

    friend bool operator==(const SettingsPage&, const SettingsPage&) = default;
};

// `project`'s page: a Setting for each of `offered` (sceneProperties()' properties, each one of
// `project`'s settings) at its setting's place, and each label and group, all in `order`. A label with
// nothing to show is left out. A condition outside the grammar, reading a name that is not one of
// `project`'s settings or one that holds no value (a label, a group), or comparing a colour with == or
// !=, is always true: the page never hides an entry on a guess.
SettingsPage settingsPage(const Project& project, const std::vector<manifest::Property>& offered);

// What a property holds now, by its key, or nothing when it is not given.
using CurrentValue = std::function<std::optional<manifest::Value>(std::string_view key)>;
// Whether each of `page`'s entries is shown: its condition holds, and so does its group's. A condition
// reads a setting's value by its property's key (kSceneSettingPrefix + its name) from `current`, and
// its own value in project.json when `current` gives none.
std::vector<bool> shownEntries(const SettingsPage& page, const CurrentValue& current);

} // namespace wallpaperx::we
