// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_preparer.h"

#include "daemon/we_compat/picture_copy.h"
#include "daemon/we_compat/sha256.h"
#include "daemon/we_compat/shader_compiler.h"
#include "daemon/we_render/scene_renderer.h"
#include "give_way.h"
#include "log_escape.h"
#include "scene_wallpaper.h"

#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <format>
#include <system_error>
#include <utility>

namespace wallpaperx {

namespace {

constexpr const char* kWorking = "working";
constexpr const char* kDeaths = "deaths";
constexpr const char* kPartial = ".partial";
constexpr const char* kShaders = ".shaders";
constexpr const char* kRefused = ".refused";
constexpr const char* kItem = ".item";
// A finished copies folder on its way out, out of copiesOf()'s reach.
constexpr const char* kRemoving = ".removing";
// The most a marker or a record can be.
constexpr off_t kMaxRecordBytes = 4096;

// Runs the calling thread, and every thread and process it starts, only when nothing else wants the processor
// or the disk. Unprivileged, as it only lowers them; a kernel without either leaves the thread as it was.
void runWhenIdle() {
    sched_param param{};
    if (::sched_setscheduler(0, SCHED_IDLE, &param) != 0) {
        std::fprintf(stderr, "wallpaperx-daemon: scenes are got ready at the normal processor priority: SCHED_IDLE refused\n");
    }
    constexpr int kWhoThread = 1;        // IOPRIO_WHO_PROCESS, which with 0 is the calling thread
    constexpr int kClassIdle = 3 << 13;  // IOPRIO_CLASS_IDLE in the class bits
    ::syscall(SYS_ioprio_set, kWhoThread, 0, kClassIdle);
}

std::string identityText(const FileIdentity& file) {
    return std::format("{}:{}:{}:{}", file.device, file.inode, file.size, file.modifiedNs);
}

unsigned encodingThreads() {
    const unsigned processors = std::max(std::thread::hardware_concurrency(), 1u);
    return std::clamp(processors / 4, 1u, 4u);
}

bool present(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::symlink_status(path, ec));
}

bool isFolder(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_directory(std::filesystem::symlink_status(path, ec));
}

// A copies name as a record holds it: one this preparer could have written.
bool isCopiesName(const std::string& name) {
    return !name.empty() && name.find('/') == std::string::npos && name.find("..") == std::string::npos;
}

std::string itemLinkName(const std::string& folder) { return we::hex(we::sha256(folder)).substr(0, 40) + kItem; }

}  // namespace

ScenePreparer::ScenePreparer(Config config)
    : m_config(std::move(config)), m_threads(encodingThreads()) {}

ScenePreparer::~ScenePreparer() {
    m_thread.request_stop();
    m_changed.notify_all();
    if (m_thread.joinable()) m_thread.join();
}

void ScenePreparer::start() {
    m_thread = std::jthread([this](std::stop_token stop) { run(stop); });
}

void ScenePreparer::setLibrary(std::vector<std::string> folders, bool whole) {
    {
        std::lock_guard lock(m_mutex);
        m_library = std::move(folders);
        ++m_listings;
        m_cleanOwed = whole;
        m_done.clear();
    }
    m_changed.notify_all();
}

void ScenePreparer::setOnScreen(std::vector<std::string> folders) {
    {
        std::lock_guard lock(m_mutex);
        if (m_onScreen == folders) return;
        m_onScreen = std::move(folders);
    }
    m_changed.notify_all();
}

void ScenePreparer::hold(bool held) {
    // Only the clock's thread calls this, so the value cannot change between this look and the store below.
    if (m_held.load() == held) return;
    {
        std::lock_guard lock(m_mutex);
        m_held = held;
    }
    m_changed.notify_all();
}

void ScenePreparer::setCompress(bool on) {
    {
        std::lock_guard lock(m_mutex);
        if (m_compress == on) return;
        m_compress = on;
        // What was gone over without compressing is gone over again.
        if (on) m_done.clear();
    }
    m_changed.notify_all();
}

std::optional<std::filesystem::path> ScenePreparer::copiesOf(const FileIdentity& package) {
    const std::string name = we::pictureCopiesName(identityText(package));
    std::filesystem::path folder = m_config.pictures / name;
    std::lock_guard lock(m_copiesMutex);
    if (m_removing.contains(name)) return std::nullopt;
    std::error_code ec;
    if (!isFolder(folder) || std::filesystem::is_empty(folder, ec) || ec) return std::filesystem::path();
    m_handedOut.insert(name);
    return folder;
}

void ScenePreparer::discard(const std::filesystem::path& copies) {
    const std::string name = copies.filename().string();
    if (copies.parent_path() != m_config.pictures || !isCopiesName(name)) return;
    {
        std::lock_guard lock(m_copiesMutex);
        m_handedOut.erase(name);
        if (!m_removing.insert(name).second) return;
    }
    if (!moveAside(name)) {
        std::error_code ec;
        std::filesystem::remove_all(copies, ec);
        // Kept in m_removing: answered again, they would fail the next build the same way, and so on.
        if (present(copies)) return;
    }
    std::lock_guard lock(m_copiesMutex);
    m_removing.erase(name);
}

bool ScenePreparer::moveAside(const std::string& name) {
    const std::filesystem::path aside = m_config.pictures / (name + kRemoving);
    std::error_code ec;
    // One left there, with files in it, would fail the rename.
    std::filesystem::remove_all(aside, ec);
    std::filesystem::rename(m_config.pictures / name, aside, ec);
    return !ec;
}

std::string ScenePreparer::nextLocked() const {
    for (const auto* list : {&m_onScreen, &m_library}) {
        for (const std::string& folder : *list) {
            if (!m_done.contains(folder)) return folder;
        }
    }
    return {};
}

bool ScenePreparer::cleanDueLocked() const { return m_cleanOwed && nextLocked().empty(); }

void ScenePreparer::run(std::stop_token stop) {
    runWhenIdle();
    recoverFromDeath();
    // Since the last call of runDone below.
    bool loaded = false;
    for (;;) {
        std::string folder;
        bool cleanNow = false;
        std::vector<std::string> folders;
        {
            std::unique_lock lock(m_mutex);
            if (loaded && (m_held || nextLocked().empty())) {
                lock.unlock();
                if (m_config.runDone) m_config.runDone();
                loaded = false;
                lock.lock();
            }
            m_changed.wait(lock, stop, [&] {
                if (m_held) return false;
                folder = nextLocked();
                cleanNow = folder.empty() && cleanDueLocked();
                return !folder.empty() || cleanNow;
            });
            if (stop.stop_requested()) break;
            if (cleanNow) {
                m_cleanOwed = false;
                folders = m_library;
                folders.insert(folders.end(), m_onScreen.begin(), m_onScreen.end());
                // One that is neither any more loses what it kept, so it is gone over again if shown again.
                std::erase_if(m_done, [&](const std::string& done) {
                    return !std::ranges::contains(m_library, done) && !std::ranges::contains(m_onScreen, done);
                });
            } else {
                // Before the work, so a list given or the switch turned on meanwhile clears it with the rest.
                m_done.insert(folder);
            }
        }
        if (cleanNow) {
            clean(folders);
            continue;
        }
        try {
            loaded = prepare(folder, stop) || loaded;
        } catch (const Stopped&) {
            break;
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(m_config.pictures / kDeaths, ec);
}

void ScenePreparer::recoverFromDeath() {
    const std::filesystem::path working = m_config.pictures / kWorking;
    const std::string name = readRecordFile(working, kMaxRecordBytes);
    std::error_code ec;
    if (isCopiesName(name)) {
        // One death proves nothing: the daemon is also ended from outside, or by another wallpaper.
        const std::filesystem::path counted = m_config.pictures / kDeaths / name;
        const bool second = present(counted);
        std::filesystem::create_directories(counted.parent_path(), ec);
        // `working` itself is moved, so a death in here counts the last one neither twice nor not at all.
        std::filesystem::rename(working, second ? m_config.pictures / (name + kRefused) : counted, ec);
        std::fprintf(stderr, "wallpaperx-daemon: the daemon ended %swhile getting a scene ready (pictures %s); %s%s\n",
                     second ? "twice " : "", name.c_str(),
                     second ? "it is no longer got ready ahead, only when applied" : "it is tried once more",
                     ec ? (", and that could not be recorded: " + ec.message()).c_str() : "");
    }
    std::filesystem::remove(working, ec);
}

bool ScenePreparer::prepare(const std::string& folder, const std::stop_token& stop) {
    const auto started = std::chrono::steady_clock::now();
    // Gone over to the end, or given up for a reason of its own: done until listed again.
    bool finished = true;
    bool loaded = false;
    std::string name;
    std::string did;
    const std::filesystem::path working = m_config.pictures / kWorking;
    try {
        const SceneItem item = openSceneItem(folder);
        name = we::pictureCopiesName(identityText(item.opened.package));
        recordItem(folder, name);
        bool compress = false;
        std::uint64_t listing = 0;
        {
            std::lock_guard lock(m_mutex);
            compress = m_compress;
            listing = m_listings;
        }
        // A finished folder with no copy in it still says the pictures were gone over.
        const bool pictures = compress && !isFolder(m_config.pictures / name);
        if (present(m_config.pictures / (name + kRefused))) {
            if (pictures) did = "skipped: the daemon ended twice while getting it ready before";
        } else {
            // The shaders and the pictures are got ready apart: one failing leaves the other to be done.
            std::string shadersFailed;
            std::optional<std::string> shaders;
            try {
                shaders = shadersOwed(item, name, listing, stop);
            } catch (const std::exception& e) {
                shadersFailed = e.what();
            }
            if (shaders || pictures) {
                loaded = true;
                if (const std::string failed = replaceRecordFile(working, name); !failed.empty()) {
                    throw std::runtime_error("its progress cannot be recorded: " + failed);
                }
            }
            if (shaders) {
                try {
                    did = compileShaders(item, folder, name, *shaders, stop);
                } catch (const std::exception& e) {
                    shadersFailed = e.what();
                }
            }
            if (!shadersFailed.empty()) did = "shaders not compiled, left to be done when applied: " + shadersFailed;
            if (pictures) {
                const std::size_t count = compressPictures(item, folder, name, stop);
                did += std::format("{}{} pictures compressed", did.empty() ? "" : ", ", count);
            }
        }
    } catch (const Stopped&) {
        std::error_code ec;
        std::filesystem::remove(working, ec);
        throw;
    } catch (const SetAside&) {
        finished = false;
    } catch (const std::exception& e) {
        did = std::string("not finished, left to be done when applied: ") + e.what();
    }
    std::error_code ec;
    std::filesystem::remove(working, ec);
    if (!finished) {
        std::lock_guard lock(m_mutex);
        m_done.erase(folder);
        return loaded;
    }
    if (did.empty()) return loaded;
    std::printf("wallpaperx-daemon: scene got ready in %.1f s, %s: %s\n",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(),
                sanitizeForLog(did, 1024, LogFraming::Bare).c_str(), sanitizeForLog(folder).c_str());
    std::fflush(stdout);
    return loaded;
}

void ScenePreparer::waitWhileHeld(const std::stop_token& stop) {
    if (stop.stop_requested()) throw Stopped{};
    if (!m_held.load()) return;
    if (m_config.runDone) m_config.runDone();
    std::unique_lock lock(m_mutex);
    m_changed.wait(lock, stop, [&] { return !m_held; });
    if (stop.stop_requested()) throw Stopped{};
}

void ScenePreparer::checkStillWanted(const std::string& folder) {
    std::lock_guard lock(m_mutex);
    if (!m_compress) throw SetAside{};
    if (std::ranges::contains(m_onScreen, folder)) return;
    if (std::ranges::any_of(m_onScreen, [&](const std::string& shown) { return !m_done.contains(shown); })) throw SetAside{};
}

std::optional<std::string> ScenePreparer::shadersOwed(const SceneItem& item, const std::string& name, std::uint64_t listing,
                                                      const std::stop_token& stop) {
    if (m_config.shaderCache.empty()) return std::nullopt;
    if (m_compilerFailure && m_compilerFailure->first == listing) throw std::runtime_error(m_compilerFailure->second);
    const auto failed = [&](std::string why) {
        m_compiler.reset();
        m_compilerFailure.emplace(listing, why);
        return std::runtime_error(std::move(why));
    };
    if (!m_compiler) {
        auto made = we::ShaderCompiler::create(m_config.shaderCompiler.empty() ? defaultShaderCompilerPath() : m_config.shaderCompiler,
                                               we::ShaderCache(m_config.shaderCache));
        if (!made) throw failed(made.error());
        m_compiler = std::make_unique<we::ShaderCompiler>(std::move(*made));
    }
    if (!m_compiler->started()) {
        if (auto started = m_compiler->start(stop); !started) {
            if (stop.stop_requested()) throw Stopped{};
            throw failed("the shader compiler did not start: " + started.error());
        }
    }
    m_compilerFailure.reset();
    std::string marker = we::hex(m_compiler->identity()) + "\n" + identityText(item.opened.project) + "\n";
    if (readRecordFile(m_config.pictures / (name + kShaders), kMaxRecordBytes) == marker) return std::nullopt;
    return marker;
}

std::string ScenePreparer::compileShaders(const SceneItem& item, const std::string& folder, const std::string& name,
                                          const std::string& marker, const std::stop_token& stop) {

    class Pause final : public GiveWay {
    public:
        Pause(ScenePreparer& preparer, const std::stop_token& stop) : m_preparer(preparer), m_stop(stop) {}
        void step() override { m_preparer.waitWhileHeld(m_stop); }
        void await(const std::function<void(std::stop_token)>& work) override {
            m_preparer.waitWhileHeld(m_stop);
            work(m_stop);
            if (m_stop.stop_requested()) throw Stopped{};
        }

    private:
        ScenePreparer& m_preparer;
        std::stop_token m_stop;
    } pause(*this, stop);
    const we::Scene scene = readSceneOf(item, folder);
    const we::SceneRenderer::CompiledAhead compiled =
        we::SceneRenderer::compileAhead(scene, item.files, *m_compiler, item.declared, pause);
    // Not marked: what the compiler failed at is compiled when the scene is applied, and tried again here
    // the next time the item is listed.
    if (compiled.compilerFailures == 0) replaceRecordFile(m_config.pictures / (name + kShaders), marker);
    return std::format("{} shader programs compiled or found compiled{}", compiled.programs,
                       compiled.compilerFailures == 0 ? "" : std::format(", {} not, the compiler failing", compiled.compilerFailures));
}

std::size_t ScenePreparer::compressPictures(const SceneItem& item, const std::string& folder, const std::string& name,
                                           const std::stop_token& stop) {
    std::size_t count = 0;
    const std::filesystem::path partial = m_config.pictures / (name + kPartial);
    std::error_code ec;
    std::filesystem::create_directories(partial, ec);
    if (ec) throw std::runtime_error("its pictures' folder cannot be made: " + ec.message());
    const auto proceed = [&] { waitWhileHeld(stop); };
    for (const we::Package::Entry& entry : item.files.package().entries()) {
        if (!entry.name.ends_with(".tex")) continue;
        checkStillWanted(folder);
        waitWhileHeld(stop);
        const std::filesystem::path target = partial / we::pictureCopyFileName(entry.name);
        if (present(target)) {
            ++count;
            continue;
        }
        const we::Package& package = item.files.package();
        // Nothing to compress, and it may be large.
        if (we::textureVideo(package.descriptor(), entry.offset, entry.size)) continue;
        auto bytes = package.read(entry.name, we::kMaxTextureFileBytes);
        if (!bytes) continue;
        auto texture = we::TextureFile::parse(std::move(*bytes));
        if (!texture || !we::compressible(texture->texture())) continue;
        auto copy = we::encodePictureCopy(*texture, m_threads, proceed);
        // Drawn from its original.
        if (!copy) continue;
        if (const std::string failed = replaceRecordFile(target, *copy); !failed.empty()) {
            throw std::runtime_error("a compressed picture cannot be saved: " + failed);
        }
        ++count;
    }
    const std::filesystem::path finished = m_config.pictures / name;
    std::filesystem::rename(partial, finished, ec);
    if (ec) throw std::runtime_error("its compressed pictures cannot be put in place: " + ec.message());
    // An empty folder is no copies to a scene, so nothing it would take has changed.
    if (count > 0 && m_config.copiesChanged) m_config.copiesChanged();
    return count;
}

void ScenePreparer::recordItem(const std::string& folder, const std::string& name) {
    const std::filesystem::path link = m_config.pictures / itemLinkName(folder);
    std::error_code ec;
    if (std::filesystem::read_symlink(link, ec) == name) return;
    std::filesystem::path temporary = link;
    temporary += ".tmp";
    std::filesystem::create_directories(m_config.pictures, ec);
    std::filesystem::remove(temporary, ec);
    std::filesystem::create_symlink(name, temporary, ec);
    if (!ec) std::filesystem::rename(temporary, link, ec);
    if (ec) throw std::runtime_error("which copies are its own cannot be recorded: " + ec.message());
}

void ScenePreparer::clean(const std::vector<std::string>& folders) {
    std::set<std::string> keep{kWorking, kDeaths};
    for (const std::string& folder : folders) {
        const std::string link = itemLinkName(folder);
        std::error_code linkError;
        // A link, as reading one takes no descriptor: a shortage of them is never taken for a folder keeping nothing.
        const std::string name = std::filesystem::read_symlink(m_config.pictures / link, linkError).string();
        if (linkError == std::errc::no_such_file_or_directory) continue;
        if (linkError) {
            std::fprintf(stderr, "wallpaperx-daemon: what is kept for scenes no longer there is not removed this time, as "
                                 "what is kept for another cannot be read (%s): %s\n",
                         linkError.message().c_str(), sanitizeForLog(folder).c_str());
            return;
        }
        keep.insert(link);
        for (const char* suffix : {"", kPartial, kShaders, kRefused}) keep.insert(name + suffix);
    }
    std::error_code ec;
    std::filesystem::directory_iterator entries(m_config.pictures, ec);
    if (ec) return;
    bool answersMoved = false;
    for (const std::filesystem::directory_entry& entry : entries) {
        const std::string file = entry.path().filename().string();
        if (keep.contains(file)) continue;
        std::error_code removeError;
        std::filesystem::path doomed = entry.path();
        // A finished copies folder is moved out of copiesOf()'s reach first, so it never answers one being
        // removed; one it answered since the last clean may be being read, and stays.
        if (isFolder(entry.path()) && !file.ends_with(kPartial) && !file.ends_with(kRemoving)) {
            {
                std::lock_guard lock(m_copiesMutex);
                if (m_handedOut.contains(file) || !m_removing.insert(file).second) continue;
            }
            // Unlocked: this thread runs only when nothing else wants the processor or the disk, and copiesOf()
            // is called with the drawing threads' lock held.
            const bool moved = moveAside(file);
            {
                std::lock_guard lock(m_copiesMutex);
                m_removing.erase(file);
            }
            // Moved or not: one who asked meanwhile got no answer.
            answersMoved = true;
            if (!moved) continue;
            doomed += kRemoving;
        }
        std::filesystem::remove_all(doomed, removeError);
    }
    {
        std::lock_guard lock(m_copiesMutex);
        m_handedOut.clear();
    }
    if (answersMoved && m_config.copiesChanged) m_config.copiesChanged();
}

}  // namespace wallpaperx
