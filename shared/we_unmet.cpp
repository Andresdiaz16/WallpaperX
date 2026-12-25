// SPDX-License-Identifier: GPL-3.0-or-later

#include "we_unmet.h"

#include "display_text.h"

#include <algorithm>
#include <format>
#include <utility>

namespace wallpaperx::we {

namespace {

constexpr std::size_t kMostWhat = 96;
constexpr std::size_t kMostFile = 160;
constexpr std::size_t kMostLayer = 48;

std::string_view before(Unmet::Kind kind)
{
    switch (kind) {
    case Unmet::Kind::ShaderInput: return "shader input ";
    case Unmet::Kind::Key:
    case Unmet::Kind::Word:
    case Unmet::Kind::ScriptMember: break;
    }
    return {};
}

} // namespace

void UnmetList::add(Unmet::Kind kind, Unmet::Shows shows, std::string_view what, const UnmetPlace& place, std::optional<NotDrawnKind> said)
{
    add(Unmet{kind, shows, oneLine(what, kMostWhat), {oneLine(place.file, kMostFile), place.object, oneLine(place.layer, kMostLayer)}, {}, said});
}

void UnmetList::add(const UnmetList& other)
{
    for (const Unmet& entry : other.m_entries) add(entry);
}

void UnmetList::addAt(const UnmetList& other, const UnmetPlace& place)
{
    for (const Unmet& entry : other.m_entries) add(entry.kind, entry.shows, entry.what, place, entry.said);
}

bool UnmetList::full(Unmet::Shows shows) const
{
    return std::ranges::any_of(m_entries, [shows](const Unmet& entry) { return entry.shows == shows && !entry.said && entry.what == kMore; });
}

void UnmetList::add(Unmet made)
{
    const auto known = std::ranges::find_if(m_entries, [&](const Unmet& entry) {
        const bool same = entry.kind == made.kind && entry.what == made.what && entry.place.file == made.place.file;
        return same && (made.what != kMore || (entry.shows == made.shows && entry.said == made.said));
    });
    const auto alike = [shows = made.shows, said = made.said](const Unmet& entry) { return entry.shows == shows && entry.said == said; };
    const bool cut = std::ranges::any_of(m_entries, [&](const Unmet& entry) { return alike(entry) && entry.what == kMore; });
    const bool room = !cut && std::size_t(std::ranges::count_if(m_entries, alike)) < kMost;
    // Of any kind: with no file and no layer it counts as shown wherever the rest are.
    Unmet more{made.kind, made.shows, std::string(kMore), {}, {}, made.said};
    if (known != m_entries.end()) {
        const bool joins = made.shows == Unmet::Shows::Seen && known->shows != Unmet::Shows::Seen;
        if (joins) std::swap(*known, made);
        const auto also = [known](std::int64_t layer) {
            if (known->place.object != layer && !std::ranges::contains(known->others, layer)) known->others.push_back(layer);
        };
        if (made.place.object) also(*made.place.object);
        std::ranges::for_each(made.others, also);
        if (!joins || room) return;
        m_entries.erase(known);
    } else if (room) {
        m_entries.push_back(std::move(made));
        return;
    }
    if (!cut) m_entries.push_back(std::move(more));
}

std::vector<std::string> unmetLines(const UnmetList& list)
{
    using enum Unmet::Shows;
    std::vector<std::string> lines;
    for (const auto& [shows, title] : {std::pair{Seen, "seen on screen"}, std::pair{Unknown, "not known whether it is seen"}, std::pair{SettingLost, "settings that cannot be changed"},
                                      std::pair{Setting, "of its settings"}}) {
        std::string line;
        for (const Unmet& entry : list.entries()) {
            if (entry.shows != shows) continue;
            const UnmetPlace& at = entry.place;
            if (entry.what == UnmetList::kMore) {
                line += std::format("; {}", UnmetList::kMore);
                continue;
            }
            std::string layer;
            if (at.object) layer = at.layer.empty() ? std::format(", layer {}", *at.object) : std::format(", layer \"{}\"", at.layer);
            if (!entry.others.empty()) layer += std::format(" and {} more", entry.others.size());
            line += std::format("{}{}{} ({}{})", line.empty() ? "" : "; ", before(entry.kind), entry.what, at.file, layer);
        }
        if (!line.empty()) lines.push_back(std::format("{}: {}", title, line));
    }
    return lines;
}

bool settingsLeftOut(const UnmetList& list)
{
    return std::ranges::contains(list.entries(), Unmet::Shows::SettingLost, &Unmet::shows);
}

} // namespace wallpaperx::we
