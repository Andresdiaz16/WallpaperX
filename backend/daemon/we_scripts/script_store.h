// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What the scripts of a scene keep with localStorage in one of its two locations: names, and the JSON text of
// their values, which nothing here reads. Held by every scene session that has that location, whose scripts are
// so told what another of them changed. Any thread.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wallpaperx::we {

class ScriptStore : public std::enable_shared_from_this<ScriptStore> {
public:
    using Values = std::map<std::string, std::string>;
    struct Change {
        std::string name;
        // Nothing for one taken out.
        std::optional<std::string> text;
    };

    // `held`: what it starts with, as far as kMaxScriptStoredBytes and kMaxScriptStoredNames go. `changed` is called after each
    // change, on the thread that made it and with nothing locked; empty for a store that ends with the daemon.
    using Changed = std::function<void(const std::shared_ptr<ScriptStore>&)>;
    explicit ScriptStore(Values held = {}, Changed changed = {});

    bool kept() const { return static_cast<bool>(m_changed); }
    // The user had what it holds forgotten: it is empty for good and takes nothing more, so that no script which knows what it
    // held can put that back. Another takes its place, and those that have this one are to start over.
    void retire();
    bool retired() const { return m_retired; }
    // What it holds could not be written when last tried. The writer's to say; returns whether that is new.
    bool setUnsaved(bool unsaved) { return m_unsaved.exchange(unsaved) != unsaved; }
    bool unsaved() const { return m_unsaved; }
    Values values() const;

    // For one who knows it as of `told`, 0 for not at all, both of these moving that on. What a script changed:
    // false when some of it did not fit beside what others put here, and was left out. `told` is then 0.
    bool take(std::vector<Change> changes, std::uint64_t& told);
    // What others changed since; nothing for nothing.
    struct News {
        // All there is, and whatever else was known is gone.
        bool whole = false;
        Values values;
    };
    std::optional<News> since(std::uint64_t& told) const;

private:
    struct Held {
        std::string text;
        std::uint64_t changed = 0;
    };
    // Whether that is within the limits; `change` is then made.
    bool put(Change& change);
    void changed();

    const Changed m_changed;
    mutable std::mutex m_mutex;
    std::map<std::string, Held> m_held;
    // Of every name and of every text.
    std::size_t m_nameBytes = 0;
    std::size_t m_textBytes = 0;
    // Counts the changes; and the last one that took something out, of which nothing else is left.
    std::uint64_t m_revision = 1;
    std::uint64_t m_removed = 1;
    // Set with m_mutex held.
    std::atomic<bool> m_retired{false};
    std::atomic<bool> m_unsaved{false};
};

// What localStorage gives the scripts of one screen. Null: one that ends with them.
struct ScriptStorage {
    std::shared_ptr<ScriptStore> screen;
    std::shared_ptr<ScriptStore> global;
    // That screen's name, "" for one without; nothing where nothing is kept for a screen, and any may share the scripts.
    std::optional<std::string> storedFor;

    // What is kept for this screen alone was; forgotten(): that, or what is kept for all.
    bool screenForgotten() const { return screen != nullptr && screen->retired(); }
    bool forgotten() const { return screenForgotten() || (global != nullptr && global->retired()); }
    bool unsaved() const { return (screen != nullptr && screen->unsaved()) || (global != nullptr && global->unsaved()); }
};

} // namespace wallpaperx::we
