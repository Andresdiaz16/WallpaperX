// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Gets Wallpaper Engine scenes ready before they are applied, on a thread of its own: their shaders compiled
// into the shader cache, and their pictures compressed into copies (picture_copy.h). Scenes on screen come
// first, then the library's, in the order given. A scene is gone over again only once it is listed again, or
// compression is switched on. Nothing waits for it: what is not done yet is done when a scene is applied.
//
// It stays light: its threads run only when the processor has nothing else to run (SCHED_IDLE) and read only
// when nothing else does (the idle I/O class), it encodes on a few threads, and while hold() is in force it
// does nothing, finishing later what it had begun.
//
// In the pictures folder, an item whose package is `name` (pictureCopiesName()) has `name`/ (its copies; one
// with no file in it says its pictures were gone over and none needed one), `name`.partial/ (being made),
// `name`.shaders (which compiler its shaders were compiled by) and `name`.refused (two deaths of the daemon
// found it worked on, with no end as asked between them: it is never worked on again). `working` names the
// item worked on, and deaths/ has a file named by each item a death found worked on since a daemon last ended
// as asked. <hash of an item's folder>.item is a link to the `name` that folder was last opened by: what a
// folder that cannot be opened now still keeps. Once a library list has been gone through, everything there
// that is no listed or shown item's, nor handed out by copiesOf() since the last such clean, is removed.

#include "record_file.h"
#include "scene_wallpaper.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace wallpaperx {

namespace we {
class ShaderCompiler;
}

class ScenePreparer {
public:
    struct Config {
        // Where the copies are kept. Must not be empty.
        std::filesystem::path pictures;
        // The compiler and the cache its shaders are compiled into; no cache: shaders are not compiled ahead.
        std::filesystem::path shaderCompiler;
        std::filesystem::path shaderCache;
        // Called on the preparer's thread whenever what copiesOf() answers may have changed. Must not block.
        std::function<void()> copiesChanged;
        // Once the work stops for now after compiling or compressing something: no scene is left to do, or it is held, be it
        // in the middle of one. On any of its threads, several at once too; must not block. Null for nobody to tell.
        std::function<void()> runDone = nullptr;
    };

    explicit ScenePreparer(Config config);
    // Stops what it is doing, keeping what is half done for the next run. Once started, this is the daemon ending
    // as asked, and the deaths before it count no more.
    ~ScenePreparer();

    ScenePreparer(const ScenePreparer&) = delete;
    ScenePreparer& operator=(const ScenePreparer&) = delete;

    // Starts its thread, which counts the last run's death and then works. Call once, and only once this process is
    // the daemon: a second one must not touch the running one's records. Until then nothing is worked on. Throws
    // std::system_error when there can be no thread.
    void start();

    // The folders of scene items of the library, replacing the list given before; `whole` when they are every one,
    // which lets what was kept for any other be removed once these are gone through. Any thread.
    void setLibrary(std::vector<std::string> folders, bool whole);
    // The folders of the scenes on screen, done before any other. Any thread.
    void setOnScreen(std::vector<std::string> folders);
    // While true nothing is worked on. True until first called. Any thread.
    void hold(bool held);
    // Whether pictures are compressed; on until called. Any thread.
    void setCompress(bool on);

    // The finished copies of the item whose package is `package`; empty while there are none, and nothing while they
    // are being removed, which may yet fail: copiesChanged is called once that is settled. What it answers is not
    // removed by a clean begun after it. Any thread; takes no lock the preparer's threads hold for long.
    std::optional<std::filesystem::path> copiesOf(const FileIdentity& package);
    // Puts `copies`, as copiesOf() answered, out of copiesOf()'s reach: they could not be read. The item is
    // compressed again once listed again, or, where they cannot be removed either, not before the next run. Any
    // thread.
    void discard(const std::filesystem::path& copies);

private:
    // Thrown through the work in hand when the daemon stops; no std::exception, so nothing catches it on the way.
    struct Stopped {};
    // Thrown between pictures when the work in hand is to wait: another scene is on screen, or compression
    // was switched off.
    struct SetAside {};

    void run(std::stop_token stop);
    // Counts the last run's death against the item it was working on, if any, and refuses that on the second.
    void recoverFromDeath();
    // The next folder to work on, or empty.
    std::string nextLocked() const;
    bool cleanDueLocked() const;
    // Records that `folder` was opened by `name`. Throws when it cannot: nothing is then to be made under `name`,
    // which the next clean would take for nobody's.
    void recordItem(const std::string& folder, const std::string& name);
    // Removes what is none of `folders`', each of which must have been gone over since it was listed. Removes
    // nothing when what one of them keeps cannot be read.
    void clean(const std::vector<std::string>& folders);
    // Moves the finished copies folder `name` where copiesOf() does not look. Caller must have put `name` in
    // m_removing, and must not hold m_copiesMutex.
    bool moveAside(const std::string& name);
    // Whether it had shaders compiled or pictures compressed, which takes much memory.
    bool prepare(const std::string& folder, const std::stop_token& stop);
    // The marker to write once the item's shaders are compiled, or nothing when they are, or are not compiled ahead.
    std::optional<std::string> shadersOwed(const SceneItem& item, const std::string& name, std::uint64_t listing,
                                           const std::stop_token& stop);
    // What was done, for the log.
    std::string compileShaders(const SceneItem& item, const std::string& folder, const std::string& name,
                               const std::string& marker, const std::stop_token& stop);
    // The pictures it holds copies of.
    std::size_t compressPictures(const SceneItem& item, const std::string& folder, const std::string& name,
                                 const std::stop_token& stop);
    // Blocks while held; throws Stopped once stopping. Takes no lock while not held: the encoders call it
    // between every few hundred blocks.
    void waitWhileHeld(const std::stop_token& stop);
    // Throws SetAside when `folder` is to wait for another.
    void checkStillWanted(const std::string& folder);

    const Config m_config;
    // How many threads encode a picture, this one among them.
    const unsigned m_threads;

    // Taken by the preparer's threads, which run only when nothing else wants the processor and so may wait
    // long to let it go: the clock's thread takes it only when what it tells changes (hold(), setOnScreen()).
    mutable std::mutex m_mutex;
    std::condition_variable_any m_changed;
    std::vector<std::string> m_library;
    // Moves with every library list given.
    std::uint64_t m_listings = 0;
    // A whole library list has been given since the last clean().
    bool m_cleanOwed = false;
    std::vector<std::string> m_onScreen;
    // The folders gone over since they were last listed, and the one being worked on unless it was listed again
    // since it was begun.
    std::set<std::string> m_done;
    // Read without the lock, written under it, so a waiter on m_changed misses no change.
    std::atomic<bool> m_held{true};
    bool m_compress = true;

    // copiesOf() is called with the drawing threads' lock held, so the preparer's thread takes this only to
    // change the sets below, never across a rename or a removal.
    std::mutex m_copiesMutex;
    // The copies names copiesOf() has answered since the last clean.
    std::set<std::string> m_handedOut;
    // The copies names whose folders are being moved out of copiesOf()'s reach, and those discard() could not.
    std::set<std::string> m_removing;

    // The preparer thread's own.
    std::unique_ptr<we::ShaderCompiler> m_compiler;
    // Why the compiler could not be had, and in which listing: not tried again for the items of that one.
    std::optional<std::pair<std::uint64_t, std::string>> m_compilerFailure;

    // Last: it uses everything above. None until start().
    std::jthread m_thread;
};

}  // namespace wallpaperx
