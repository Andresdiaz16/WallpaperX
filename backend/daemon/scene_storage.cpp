// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_storage.h"

#include "daemon/we_compat/sha256.h"
#include "log_escape.h"
#include "log_line.h"
#include "record_file.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <map>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace wallpaperx {
namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kKeyItem = "item";
constexpr const char* kKeyScreen = "screen";
constexpr const char* kKeyValues = "values";

// Above a full store with everything in it escaped: twice its size for the values, which are JSON already, and six times
// for the names.
constexpr off_t kMaxFileBytes = 1 << 20;

// Of one whose last write failed: only another change, or the end, has it tried again.
constexpr Clock::time_point kNotAgain = Clock::time_point::max();

std::string fileOf(const std::string& item, const std::string& screen) {
    std::string both = item;
    both.push_back('\0');
    both += screen;
    return we::hex(we::sha256(both)) + ".json";
}

void tell(const std::string& what) { writeLogLine(sanitizeForLog(what, 1024, LogFraming::Bare)); }

// Nothing for a file that is damaged, or another's.
std::optional<we::ScriptStore::Values> valuesIn(const std::string& text, const std::string& item, const std::string& screen) {
    const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (!root.is_object()) return std::nullopt;
    const auto says = [&](const char* key, const std::string& value) {
        const auto at = root.find(key);
        return at != root.end() && at->is_string() && at->get_ref<const std::string&>() == value;
    };
    const auto values = root.find(kKeyValues);
    if (!says(kKeyItem, item) || !says(kKeyScreen, screen) || values == root.end() || !values->is_object()) return std::nullopt;
    we::ScriptStore::Values out;
    for (const auto& [name, value] : values->items()) {
        if (value.is_string()) out.emplace(name, value.get<std::string>());
    }
    return out;
}

// Has the folder within its limits. `keep` stays.
void prune(const std::filesystem::path& folder, const std::filesystem::path& keep) {
    struct File {
        std::filesystem::path path;
        std::filesystem::file_time_type used;
        std::uintmax_t bytes = 0;
    };
    std::vector<File> files;
    std::uintmax_t bytes = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator at(folder, ec), end; !ec && at != end; at.increment(ec)) {
        std::error_code gone;
        File file{at->path(), at->last_write_time(gone), 0};
        if (!gone) file.bytes = at->file_size(gone);
        if (gone) continue;
        bytes += file.bytes;
        files.push_back(std::move(file));
    }
    std::ranges::sort(files, {}, &File::used);
    std::size_t left = files.size();
    for (const File& file : files) {
        if (left <= kMaxStorageFiles && bytes <= kMaxStorageBytes) return;
        if (file.path == keep || !std::filesystem::remove(file.path, ec)) continue;
        bytes -= file.bytes;
        --left;
    }
}

}  // namespace

struct SceneStorage::Worker {
    struct Unsaved {
        std::shared_ptr<we::ScriptStore> store;
        std::string item;
        std::string screen;
        Clock::time_point due;
    };

    // Empty: nothing is saved.
    std::filesystem::path folder;
    std::mutex mutex;
    // The thread waiting for work, and flush() for its end.
    std::condition_variable wake;
    std::condition_variable settled;
    // By file name, as the other two: those somebody holds, none retired. An unsaved one is among them, so none is read again
    // from a file it is ahead of.
    std::map<std::string, std::weak_ptr<we::ScriptStore>> open;
    std::map<std::string, Unsaved> unsaved;
    // When a file was last written, while that can still put off its next write.
    std::map<std::string, Clock::time_point> written;
    // How often forget() was called: a file read before one is not to be believed after it.
    std::uint64_t forgets = 0;
    bool running = false;
    bool writing = false;
    bool ends = false;

    // Of its own, as the callback takes locks. Cleared as the storage goes, which this may outlive.
    std::mutex noticeMutex;
    std::function<void()> savingMoved;

    // Both return why it could not be done, or empty.
    std::string save(const std::string& file, const Unsaved& unsaved) const;
    std::string trySave(const std::string& file, const Unsaved& unsaved) const;
    void run();
    bool idle() const {
        return !writing && std::ranges::all_of(unsaved, [](const auto& entry) { return entry.second.due == kNotAgain; });
    }
    // Has the thread look at what is unsaved. Caller holds `mutex`.
    static void rouse(const std::shared_ptr<Worker>& worker);
};

std::string SceneStorage::Worker::save(const std::string& file, const Unsaved& unsaved) const {
    const std::filesystem::path path = folder / file;
    const we::ScriptStore::Values values = unsaved.store->values();
    if (values.empty()) {
        if (::unlink(path.c_str()) == 0 || errno == ENOENT) return {};
        return "could not remove " + path.string() + ": " + std::strerror(errno);
    }
    nlohmann::json held = nlohmann::json::object();
    for (const auto& [name, text] : values) held[name] = text;
    // An item's path that is no UTF-8 is replaced, and the file then never taken for that item's.
    const std::string text = nlohmann::json{{kKeyItem, unsaved.item}, {kKeyScreen, unsaved.screen}, {kKeyValues, std::move(held)}}.dump(
                                 -1, ' ', false, nlohmann::json::error_handler_t::replace) +
                             "\n";
    std::error_code ec;
    std::filesystem::create_directories(folder.parent_path(), ec);
    // The user's alone, whatever the files in it allow. Where it cannot be made, the write says why.
    ::mkdir(folder.c_str(), 0700);
    const bool isNew = !fileIdentityOf(path.string());
    std::string error = replaceRecordFile(path, text);
    if (error.empty() && isNew) prune(folder, path);
    return error;
}

std::string SceneStorage::Worker::trySave(const std::string& file, const Unsaved& unsaved) const {
    try {
        return save(file, unsaved);
    } catch (const std::exception& e) {
        return e.what();
    }
}

void SceneStorage::Worker::run() {
    // Said once, until a write succeeds.
    bool failing = false;
    std::unique_lock<std::mutex> lock(mutex);
    for (;;) {
        const auto next = std::ranges::min_element(unsaved, {}, [](const auto& entry) { return entry.second.due; });
        if (next == unsaved.end() || next->second.due == kNotAgain) {
            settled.notify_all();
            if (ends) return;
            wake.wait(lock);
            continue;
        }
        if (next->second.due > Clock::now()) {
            wake.wait_until(lock, next->second.due);
            continue;
        }
        // Out of the list first, as a change made during the write is one more to save.
        auto entry = unsaved.extract(next);
        writing = true;
        lock.unlock();
        const std::string error = trySave(entry.key(), entry.mapped());
        if (!error.empty() && !failing) tell("what a wallpaper keeps is not saved for now: " + error);
        failing = !error.empty();
        if (entry.mapped().store->setUnsaved(failing)) {
            std::lock_guard<std::mutex> notice(noticeMutex);
            if (savingMoved) savingMoved();
        }
        lock.lock();
        writing = false;
        const Clock::time_point now = Clock::now();
        std::erase_if(written, [&](const auto& one) { return now - one.second >= kStorageWrittenEvery; });
        written.insert_or_assign(entry.key(), now);
        if (!failing) continue;
        // Not where it changed meanwhile: that is in the list with a time of its own.
        entry.mapped().due = kNotAgain;
        unsaved.insert(std::move(entry));
    }
}

void SceneStorage::Worker::rouse(const std::shared_ptr<Worker>& worker) {
    if (!worker->running) {
        try {
            std::thread([worker] { worker->run(); }).detach();
            worker->running = true;
        } catch (const std::system_error&) {
            // The next change tries again.
        }
    }
    worker->wake.notify_one();
}

SceneStorage::SceneStorage(std::filesystem::path folder, std::function<void()> savingMoved) : m_worker(std::make_shared<Worker>()) {
    m_worker->folder = std::move(folder);
    m_worker->savingMoved = std::move(savingMoved);
}

SceneStorage::~SceneStorage() {
    {
        std::lock_guard<std::mutex> lock(m_worker->noticeMutex);
        m_worker->savingMoved = nullptr;
    }
    std::lock_guard<std::mutex> lock(m_worker->mutex);
    m_worker->ends = true;
    m_worker->wake.notify_one();
}

std::shared_ptr<we::ScriptStore> SceneStorage::make(const std::string& file, const std::string& item, const std::string& screen,
                                                    we::ScriptStore::Values held) const {
    if (m_worker->folder.empty()) return std::make_shared<we::ScriptStore>(std::move(held));
    return std::make_shared<we::ScriptStore>(
        std::move(held), [worker = m_worker, file, item, screen](const std::shared_ptr<we::ScriptStore>& store) {
            std::lock_guard<std::mutex> lock(worker->mutex);
            // Since this change: the file is another store's by now.
            if (store->retired()) return;
            Clock::time_point due = Clock::now() + kStorageWrittenAfter;
            if (const auto last = worker->written.find(file); last != worker->written.end()) {
                due = std::max(due, last->second + kStorageWrittenEvery);
            }
            // One in the list already keeps its time, or a script saving without end would put it off without end.
            worker->unsaved.try_emplace(file, Worker::Unsaved{store, item, screen, due});
            for (auto& [name, other] : worker->unsaved) {
                if (other.due == kNotAgain) other.due = due;
            }
            Worker::rouse(worker);
        });
}

std::shared_ptr<we::ScriptStore> SceneStorage::open(const std::string& item, const std::string& screen) {
    const std::string file = fileOf(item, screen);
    for (;;) {
        std::uint64_t forgets = 0;
        {
            std::lock_guard<std::mutex> lock(m_worker->mutex);
            std::erase_if(m_worker->open, [](const auto& entry) { return entry.second.expired(); });
            if (const auto at = m_worker->open.find(file); at != m_worker->open.end()) {
                if (auto store = at->second.lock()) return store;
            }
            forgets = m_worker->forgets;
        }
        // Not under the lock, which a change made on the drawing thread takes.
        we::ScriptStore::Values held;
        if (!m_worker->folder.empty()) {
            const std::filesystem::path path = m_worker->folder / file;
            if (auto values = valuesIn(readRecordFile(path, kMaxFileBytes), item, screen)) {
                held = std::move(*values);
                // For prune(): it is in use.
                ::utimensat(AT_FDCWD, path.c_str(), nullptr, AT_SYMLINK_NOFOLLOW);
            } else if (fileIdentityOf(path.string())) {
                tell("what a wallpaper keeps cannot be read and is passed over: " + path.string() + ", item " + item);
            }
        }
        std::shared_ptr<we::ScriptStore> store = make(file, item, screen, std::move(held));
        std::lock_guard<std::mutex> lock(m_worker->mutex);
        if (m_worker->forgets != forgets) continue;
        m_worker->open.insert_or_assign(file, store);
        return store;
    }
}

void SceneStorage::forget(const std::string& item, const std::string& screen) {
    std::lock_guard<std::mutex> lock(m_worker->mutex);
    ++m_worker->forgets;
    for (const std::string& location : {screen, std::string()}) {
        const std::string file = fileOf(item, location);
        std::weak_ptr<we::ScriptStore>& known = m_worker->open[file];
        if (const auto store = known.lock()) store->retire();
        // What takes its place, saving which removes the file.
        const std::shared_ptr<we::ScriptStore> empty = make(file, item, location, {});
        known = empty;
        if (!m_worker->folder.empty()) m_worker->unsaved.insert_or_assign(file, Worker::Unsaved{empty, item, location, Clock::now()});
    }
    if (!m_worker->folder.empty()) Worker::rouse(m_worker);
}

void SceneStorage::flush(Clock::time_point until) noexcept {
    std::unique_lock<std::mutex> lock(m_worker->mutex);
    if (m_worker->idle() && m_worker->unsaved.empty()) return;
    for (auto& [file, entry] : m_worker->unsaved) entry.due = Clock::now();
    Worker::rouse(m_worker);
    if (m_worker->running) m_worker->settled.wait_until(lock, until, [this] { return m_worker->idle(); });
}

}  // namespace wallpaperx
