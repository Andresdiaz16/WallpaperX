// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "daemon/we_scripts/script_store.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace wallpaperx {

// A change is written this long after it is made, together with those that come until then; and one file no sooner than
// kStorageWrittenEvery after it was last written, as a script may save in every frame.
inline constexpr std::chrono::seconds kStorageWrittenAfter{1};
inline constexpr std::chrono::seconds kStorageWrittenEvery{10};
// How long from the start of a stop the daemon waits for these files, and the least it does so for, where something else took
// that time. The config, written at the same time, has a wait of its own.
inline constexpr std::chrono::seconds kStorageFlushLimit{2};
constexpr std::chrono::milliseconds kLeastFlushWait{200};
// Of all files together. Past either, those not used for the longest go.
inline constexpr std::size_t kMaxStorageFiles = 2000;
inline constexpr std::uintmax_t kMaxStorageBytes = 64u << 20;

// What the scripts of scenes keep with localStorage, on disk between runs: a file for each item and screen, and one for
// each item on every screen, in a folder only the user can read. Damaged files are passed over. They are written by a
// thread of its own; one that cannot be is tried again with the next change, and at the end.
class SceneStorage {
public:
    // An empty `folder` keeps nothing on disk. `savingMoved` is called on the writing thread, with nothing locked, each time a
    // store's ScriptStore::unsaved() moves; must not throw.
    explicit SceneStorage(std::filesystem::path folder, std::function<void()> savingMoved = {});
    // Waits for nothing but a `savingMoved` under way: flush() first.
    ~SceneStorage();
    SceneStorage(const SceneStorage&) = delete;
    SceneStorage& operator=(const SceneStorage&) = delete;

    // What the item in that folder keeps for the screen of that name, or with an empty name for every screen: one store,
    // for as long as anybody holds it. Reads a file, so not for a thread that draws; one call at a time.
    std::shared_ptr<we::ScriptStore> open(const std::string& item, const std::string& screen);

    // Retires the item's store for that screen and the one for every screen (ScriptStore::retire()), and removes their files:
    // open() gives empty ones from here on. Any thread; waits for no file.
    void forget(const std::string& item, const std::string& screen);

    // Has everything written, and waits for that until `until`: one already past has it only begun.
    void flush(std::chrono::steady_clock::time_point until) noexcept;

private:
    struct Worker;
    // `file`: fileOf() the two.
    std::shared_ptr<we::ScriptStore> make(const std::string& file, const std::string& item, const std::string& screen,
                                          we::ScriptStore::Values held) const;

    // Shared with its thread, which must be abandonable: a write on a stalled mount cannot be interrupted.
    const std::shared_ptr<Worker> m_worker;
};

}  // namespace wallpaperx
