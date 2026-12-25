// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// For implementation files only, as json_document.h is.

#include "we_unmet.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace wallpaperx::we {

// The member `key` of `object`, or null when there is none.
const nlohmann::ordered_json& member(const nlohmann::ordered_json& object, const char* key);

// Of what a file writes for a key. What it stands at: itself, or what it is given beside a setting, an animation or a script; one
// given nothing beside them stays as it is.
const nlohmann::ordered_json& plainValue(const nlohmann::ordered_json& written);
// Off, 0 or empty.
bool isOff(const nlohmann::ordered_json& value);
// A setting, an animation or a script changes it.
bool isDriven(const nlohmann::ordered_json& written);
// Whether it matters that it is passed over.
inline bool saysSomething(const nlohmann::ordered_json& written) { return isDriven(written) || !isOff(plainValue(written)); }

// One object of a file. It remembers which of its members something went by, so the others can be listed. The keys given to it
// outlive it: the literals the readers ask by.
class ReadObject {
public:
    using Json = nlohmann::ordered_json;

    explicit ReadObject(const Json& json) : m_json(&json) {}

    // Null when there is none.
    const Json& written(const char* key) const { return member(*m_json, key); }
    // The same, for whoever goes by it.
    const Json& take(const char* key)
    {
        used(key);
        return written(key);
    }
    void used(std::string_view key)
    {
        if (m_count < m_first.size()) m_first[m_count] = key;
        else m_further.push_back(key);
        ++m_count;
    }
    // It was the last one used, and could not be gone by after all.
    void notUsed(std::string_view key)
    {
        if (m_count == 0 || (m_further.empty() ? m_first[m_count - 1] : m_further.back()) != key) return;
        if (!m_further.empty()) m_further.pop_back();
        --m_count;
    }
    bool isUsed(std::string_view key) const
    {
        return std::ranges::contains(m_first.begin(), m_first.begin() + std::ptrdiff_t(std::min(m_count, m_first.size())), key) ||
               std::ranges::contains(m_further, key);
    }

    const Json& json() const { return *m_json; }

    // Every member in the file's order: each(key, what is written, whether it was used), until that answers false.
    template <class Each> void eachMember(Each&& each) const
    {
        if (!m_json->is_object()) return;
        for (const auto& [key, value] : m_json->items()) {
            if (!each(key, value, isUsed(key))) return;
        }
    }

private:
    const Json* m_json;
    // Nearly every object has no more: a file has one of these for each of its keyframes.
    std::array<std::string_view, 8> m_first;
    std::vector<std::string_view> m_further;
    std::size_t m_count = 0;
};
inline const nlohmann::ordered_json& member(ReadObject& object, const char* key) { return object.take(key); }

// What is known of a key that nothing goes by.
struct UnusedKey {
    std::string_view key;
    // Nothing: it changes nothing that is shown, whatever it holds.
    std::optional<Unmet::Shows> shows;
    // The value it asks for nothing at, "true", "1" or a word; empty where that is off, 0 or nothing.
    std::string_view usual;
    // Of one that is seen: what the user is told of it (Unmet::said).
    std::optional<NotDrawnKind> said = std::nullopt;
};

// Whether it matters that nothing goes by `written` under `key`. One not among `known` asks for nothing where it is off.
bool asksForSomething(std::string_view key, const nlohmann::ordered_json& written, std::span<const UnusedKey> known);

// Onto `list`, as "`whose` <key>": every member of `object` not used that asks for something. One not among `known` is `otherwise`.
void noteUnused(const ReadObject& object, std::string_view whose, std::span<const UnusedKey> known, UnmetList& list, const UnmetPlace& place,
                Unmet::Shows otherwise = Unmet::Shows::Unknown);

} // namespace wallpaperx::we
