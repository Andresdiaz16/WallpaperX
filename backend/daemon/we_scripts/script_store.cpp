// SPDX-License-Identifier: GPL-3.0-or-later

#include "script_store.h"

#include "script_protocol.h"

#include <algorithm>

namespace wallpaperx::we {

ScriptStore::ScriptStore(Values held, Changed changed) : m_changed(std::move(changed))
{
    for (auto& [name, text] : held) {
        Change change{name, std::move(text)};
        put(change);
    }
}

ScriptStore::Values ScriptStore::values() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Values out;
    for (const auto& [name, held] : m_held) out.emplace(name, held.text);
    return out;
}

bool ScriptStore::put(Change& change)
{
    const auto at = m_held.find(change.name);
    if (!change.text) {
        if (at == m_held.end()) return true;
        m_nameBytes -= at->first.size();
        m_textBytes -= at->second.text.size();
        m_held.erase(at);
        m_removed = ++m_revision;
        return true;
    }
    const std::size_t was = at != m_held.end() ? at->second.text.size() : 0;
    if (m_textBytes - was + change.text->size() > kMaxScriptStoredBytes) return false;
    if (at != m_held.end()) {
        if (at->second.text == *change.text) return true;
        at->second = {std::move(*change.text), ++m_revision};
        m_textBytes += at->second.text.size() - was;
        return true;
    }
    if (m_held.size() >= kMaxScriptStoredNames || m_nameBytes + change.name.size() > kMaxScriptStoredBytes) return false;
    m_nameBytes += change.name.size();
    m_textBytes += change.text->size();
    m_held.emplace(std::move(change.name), Held{std::move(*change.text), ++m_revision});
    return true;
}

bool ScriptStore::take(std::vector<Change> changes, std::uint64_t& told)
{
    bool all = true;
    bool moved = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_retired) return true;
        // What makes room first, so that together they never take more than before them or after.
        std::ranges::stable_sort(changes, {}, [this](const Change& change) {
            const auto at = m_held.find(change.name);
            const auto was = std::ptrdiff_t(at != m_held.end() ? at->second.text.size() : 0);
            return std::ptrdiff_t(change.text ? change.text->size() : 0) - was;
        });
        const std::uint64_t before = m_revision;
        for (Change& change : changes) all = put(change) && all;
        moved = m_revision != before;
        if (!all) {
            told = 0;
        } else if (told == before) {
            told = m_revision;
        }
    }
    if (moved) this->changed();
    return all;
}

std::optional<ScriptStore::News> ScriptStore::since(std::uint64_t& told) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_retired || told == m_revision) return std::nullopt;
    News out{.whole = told < m_removed, .values = {}};
    for (const auto& [name, held] : m_held) {
        if (out.whole || held.changed > told) out.values.emplace(name, held.text);
    }
    told = m_revision;
    return out;
}

void ScriptStore::retire()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_retired = true;
    m_held.clear();
    m_nameBytes = m_textBytes = 0;
}

void ScriptStore::changed()
{
    if (m_changed) m_changed(shared_from_this());
}

} // namespace wallpaperx::we
