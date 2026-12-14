// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// A setting that is one of a few named choices: its table, and what is derived from that. A setting is an enum
// with a table of ChoiceNames and a tableOf() beside it in this namespace. Header-only: the app does not link the
// daemon.

#include "setting_text.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace wallpaperx {

// One choice of a setting. A setting's table holds enum value i in row i.
template <class Action>
struct ChoiceNames {
    Action action;
    const char* name;         // on the wire, in config.json and in GetStatus
    const char* shortName;    // what wpxctl takes and shows
    const char* description;  // what wpxctl's help says of it
};

template <class Action, std::size_t N>
constexpr bool inEnumOrder(const ChoiceNames<Action> (&table)[N], Action last) {
    for (std::size_t i = 0; i < N; ++i) {
        if (table[i].action != static_cast<Action>(i)) return false;
    }
    return N == static_cast<std::size_t>(last) + 1;
}

// Found by the enum's own namespace when used, so a table declared after this header counts.
template <class Action>
concept NamedChoice = requires(Action action) { tableOf(action); };

template <NamedChoice Action>
const ChoiceNames<Action>& namesOf(Action action) {
    return tableOf(action)[static_cast<std::size_t>(action)];
}

// `column` is the one to look in: name or shortName.
template <NamedChoice Action>
std::optional<Action> actionFrom(std::string_view text, const char* ChoiceNames<Action>::*column = &ChoiceNames<Action>::name) {
    for (const ChoiceNames<Action>& row : tableOf(Action{})) {
        if (text == row.*column) return row.action;
    }
    return std::nullopt;
}

// One column of a table as a sentence's list: "a, b, c or d".
template <NamedChoice Action>
std::string actionsText(const char* ChoiceNames<Action>::*column) {
    return choicesText(tableOf(Action{}), [column](const ChoiceNames<Action>& row) { return row.*column; });
}

// A setting as config.json carries it: JSON text, empty when absent, which means never chosen, and the
// default applies. A choice of the default is written, so a later default leaves it be.
template <NamedChoice Action>
std::string toJsonText(Action action) {
    return std::string("\"") + namesOf(action).name + "\"";
}

// Nothing for a value this build does not know, which a newer build may have written: it is kept as read
// and the default applies.
template <NamedChoice Action>
std::optional<Action> actionFromJson(std::string_view text) {
    const std::optional<std::string_view> name = quotedName(text);
    return name ? actionFrom<Action>(*name) : std::nullopt;
}

}  // namespace wallpaperx
