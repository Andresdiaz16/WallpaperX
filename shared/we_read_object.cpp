// SPDX-License-Identifier: GPL-3.0-or-later

#include "we_read_object.h"

#include "display_text.h"
#include "we_numbers.h"

#include <cmath>
#include <format>
#include <string>

namespace wallpaperx::we {

namespace {

using Json = nlohmann::ordered_json;

// Whether `value` is what `usual` names. Numbers are written with more and fewer digits.
bool isUsual(const Json& value, std::string_view usual)
{
    if (value.is_boolean()) return value.get<bool>() == (usual == "true");
    const auto wanted = numberList(usual, 4);
    const auto held = value.is_number() ? std::optional(std::vector{value.get<double>()})
                      : value.is_string() ? numberList(value.get_ref<const std::string&>(), 4)
                                          : std::nullopt;
    if (!wanted || !held) return value.is_string() && value.get_ref<const std::string&>() == usual;
    return std::ranges::equal(*wanted, *held, [](double a, double b) { return std::abs(a - b) < 1e-5; });
}

} // namespace

const Json& member(const Json& object, const char* key)
{
    static const Json kNull;
    const auto it = object.find(key);
    return it != object.end() ? *it : kNull;
}

const Json& plainValue(const Json& written)
{
    const Json* found = &written;
    while (found->is_object()) {
        const auto inside = found->find("value");
        if (inside == found->end()) break;
        found = &*inside;
    }
    return *found;
}

bool isOff(const Json& value)
{
    if (value.is_boolean()) return !value.get<bool>();
    if (value.is_number()) return value.get<double>() == 0;
    if (!value.is_string()) return value.empty();
    const auto& written = value.get_ref<const std::string&>();
    const auto numbers = numberList(written, 4);
    return written.empty() || (numbers && std::ranges::all_of(*numbers, [](double n) { return n == 0; }));
}

bool isDriven(const Json& written)
{
    for (const Json* at = &written; at->is_object(); at = &member(*at, "value")) {
        for (const char* source : {"user", "animation", "script"}) {
            if (!member(*at, source).is_null()) return true;
        }
    }
    return false;
}

bool asksForSomething(std::string_view key, const Json& written, std::span<const UnusedKey> known)
{
    if (written.is_null()) return false;
    const auto of = std::ranges::find(known, key, &UnusedKey::key);
    if (of == known.end()) return saysSomething(written);
    if (!of->shows) return false;
    return of->usual.empty() ? saysSomething(written) : isDriven(written) || !isUsual(plainValue(written), of->usual);
}

void noteUnused(const ReadObject& object, std::string_view whose, std::span<const UnusedKey> known, UnmetList& list, const UnmetPlace& place,
                Unmet::Shows otherwise)
{
    object.eachMember([&](const std::string& key, const Json& written, bool used) {
        if (used || !asksForSomething(key, written, known)) return true;
        const auto of = std::ranges::find(known, std::string_view(key), &UnusedKey::key);
        const Unmet::Shows shows = of != known.end() ? *of->shows : otherwise;
        const std::optional<NotDrawnKind> said = of != known.end() ? of->said : std::nullopt;
        // The walk goes on: what it comes to next may be of another kind.
        if (said || !list.full(shows)) list.add(Unmet::Kind::Key, shows, std::format("{} {}", whose, utf8::cut(key, 128)), place, said);
        return true;
    });
}

} // namespace wallpaperx::we
