// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Whether a member that is not there was asked for as Wallpaper Engine's, or is one a scene's scripts made up for themselves: as
// theirs is taken one that is not known (script_members.h) and that some script of the scene writes and some reads.

#include "script_protocol.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wallpaperx::we {

struct AskedMember {
    // Called: one that is there and does nothing, or a function nothing calls.
    enum class Use : std::uint8_t { Read, Written, Called };
    std::int32_t script = 0;
    ScriptObject object = ScriptObject::Scene;
    Use use = Use::Read;
    // "()" ends one called.
    std::string name;
};

struct ScriptText {
    explicit ScriptText(std::string_view text) : written(text), code(codeOf(text)) {}

    std::string written;
    // The same with blanks for its comments and for what its quotes, templates and regular expressions hold, each byte in its place.
    // Nothing where one cannot tell for sure which is which, or it does not end as it should: then nothing is to be told by it.
    std::optional<std::string> code;

private:
    static std::optional<std::string> codeOf(std::string_view text);
};

// The texts of a scene's scripts.
class ScriptTexts {
public:
    // A search goes over all of them: what is past this is not kept, and its members count as Wallpaper Engine's.
    static constexpr std::size_t kMostBytes = 1u << 20;

    void add(std::int32_t script, ScriptText text);
    // Of a member that is known (knownMember()), once its script was added, and by that one's text alone; of any other once every
    // script was.
    bool isGap(const AskedMember& asked);
    // Whether isGap() has searched every text for the name, and answers for any script that reads or writes it without another search.
    bool searched(const std::string& name) const { return m_uses.contains(name); }

private:
    struct Text {
        std::int32_t script;
        ScriptText text;
    };
    // What all of them together do with a member of that name, by the name.
    struct Uses {
        bool named = false;
        bool read = false;
        bool written = false;
        // The scripts that only call it, and only if it is there.
        std::vector<std::int32_t> optional;
    };
    const Uses& usesOf(const std::string& name);

    std::vector<Text> m_texts;
    std::map<std::string, Uses> m_uses;
    std::size_t m_bytes = 0;
    bool m_cut = false;
};

// Each member a script calls of a module it imports whole ("import * as WEMath from 'WEMath'"), as the module and the member: a
// module's members cannot be watched as an object's are. By the text alone, so not one that is also named without a call, as
// where a script looks whether it is there; and none that is only read or passed on.
using ModuleMember = std::pair<std::string, std::string>;
std::vector<ModuleMember> moduleMembersCalled(const ScriptText& text);

} // namespace wallpaperx::we
