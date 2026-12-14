// SPDX-License-Identifier: GPL-2.0-or-later

// GetPlasmaPlugin (daemon/plasma_plugin.cpp): the real DbusService on the private bus, asked about a
// stand-in plasmashell. This process is the stand-in: it owns org.kde.plasmashell and maps the files a
// plasmashell would have loaded, small ELF files written here with the build ids each case needs.
// Draws nothing and opens no GPU driver. Goals P4.417 and P4.418.

#include "daemon/dbus_service.h"
#include "daemon/plasma_plugin.h"
#include "daemon/wallpaper_manager.h"
#include "tests/client/scratch_dir.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <sdbus-c++/sdbus-c++.h>
#include <systemd/sd-bus.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using wallpaperx::DbusService;
using wallpaperx::PlasmaPlugin;
using wallpaperx::testing::check;
using wallpaperx::testing::notVerified;
using namespace std::chrono_literals;

// Written out, not read from the daemon: these are what Plasma and the installed package use.
constexpr const char* kPackage = "plasma/wallpapers/com.wallpaperx.wallpaper";
constexpr const char* kModule = "contents/ui/WallpaperXPlugin/libwallpaperxplugin.so";
constexpr const char* kShellName = "org.kde.plasmashell";
constexpr size_t kMapped = 4096;

// The smallest file the kernel reads a build id from: an ELF header and one note. `id` 0 gives none.
std::string elfBytes(unsigned char id) {
    struct {
        Elf64_Ehdr header;
        Elf64_Phdr segment;
        Elf64_Nhdr note;
        char owner[4];
        unsigned char value[20];
    } file{};
    std::memcpy(file.header.e_ident, ELFMAG, SELFMAG);
    file.header.e_ident[EI_CLASS] = ELFCLASS64;
    file.header.e_ident[EI_DATA] = ELFDATA2LSB;
    file.header.e_ident[EI_VERSION] = EV_CURRENT;
    file.header.e_type = ET_DYN;
    file.header.e_version = EV_CURRENT;
    file.header.e_phoff = offsetof(decltype(file), segment);
    file.header.e_ehsize = sizeof(Elf64_Ehdr);
    file.header.e_phentsize = sizeof(Elf64_Phdr);
    file.header.e_phnum = 1;
    file.segment.p_type = id != 0 ? PT_NOTE : PT_NULL;
    file.segment.p_offset = offsetof(decltype(file), note);
    file.segment.p_filesz = file.segment.p_memsz = sizeof file.note + sizeof file.owner + sizeof file.value;
    file.segment.p_align = 4;
    file.note = {4, sizeof file.value, NT_GNU_BUILD_ID};
    std::memcpy(file.owner, "GNU", 4);
    std::memset(file.value, id, sizeof file.value);
    std::string bytes(reinterpret_cast<const char*>(&file), sizeof file);
    bytes.resize(kMapped);
    return bytes;
}

void writeFile(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << bytes;
    if (!out.flush()) throw std::runtime_error("could not write " + path.string());
}

// One case: the data directories Plasma would search, and the files mapped as plasmashell has them.
class Desktop {
public:
    explicit Desktop(fs::path root) : home(root / "home"), shared(root / "shared"), m_root(std::move(root)) {
        fs::create_directories(m_root);
        if (::setenv("XDG_DATA_HOME", home.c_str(), 1) != 0 || ::setenv("XDG_DATA_DIRS", shared.c_str(), 1) != 0) {
            throw std::runtime_error("the data directories could not be set");
        }
    }
    ~Desktop() {
        for (void* at : m_mapped) ::munmap(at, kMapped);
    }
    Desktop(const Desktop&) = delete;
    Desktop& operator=(const Desktop&) = delete;

    static fs::path module(const fs::path& directory) { return directory / kPackage / kModule; }
    // A package with a module of that build id. A file already there is replaced, not written over.
    fs::path install(const fs::path& directory, unsigned char id) {
        writeFile(directory / kPackage / "metadata.json", "{}");
        fs::remove(module(directory));
        writeFile(module(directory), elfBytes(id));
        return module(directory);
    }
    void load(const fs::path& path) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        map(fd, path.string());
    }
    // Loads a plugin whose path is longer than the 4096 bytes the kernel can give.
    void loadBeyondPathLimit(unsigned char id) {
        const fs::path deep = m_root / "deep";
        fs::create_directories(deep);
        int at = ::open(deep.c_str(), O_DIRECTORY | O_CLOEXEC);
        const auto into = [&at](const std::string& name) {
            const bool made = at >= 0 && ::mkdirat(at, name.c_str(), 0700) == 0;
            const int next = made ? ::openat(at, name.c_str(), O_DIRECTORY | O_CLOEXEC) : -1;
            if (at >= 0) ::close(at);
            at = next;
        };
        for (int i = 0; i < 25; ++i) into(std::string(200, static_cast<char>(97 + i)));
        const fs::path tail(kModule);
        for (const fs::path& part : tail.parent_path()) into(part.string());
        const int fd = at >= 0 ? ::openat(at, tail.filename().c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600) : -1;
        if (at >= 0) ::close(at);
        const std::string bytes = elfBytes(id);
        if (fd >= 0 && ::write(fd, bytes.data(), bytes.size()) != static_cast<ssize_t>(bytes.size())) {
            ::close(fd);
            throw std::runtime_error("the file beyond the path limit could not be written");
        }
        map(fd, "the file beyond the path limit");
    }

    const fs::path home;
    const fs::path shared;

private:
    void map(int fd, const std::string& what) {
        void* const at = fd >= 0 ? ::mmap(nullptr, kMapped, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0) : MAP_FAILED;
        if (fd >= 0) ::close(fd);
        if (at == MAP_FAILED) throw std::runtime_error("could not map " + what);
        m_mapped.push_back(at);
    }
    fs::path m_root;
    std::vector<void*> m_mapped;
};

// This process as plasmashell: holds its bus name, and counts every method call that reaches it.
class Shell {
public:
    Shell() {
        if (sd_bus_open_user(&m_bus) < 0 || sd_bus_add_filter(m_bus, nullptr, &Shell::onMessage, this) < 0 ||
            sd_bus_request_name(m_bus, kShellName, 0) < 0) {
            sd_bus_flush_close_unref(m_bus);
            throw std::runtime_error("the stand-in plasmashell could not take its name");
        }
        m_thread = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                const int did = sd_bus_process(m_bus, nullptr);
                if (did < 0) return;
                if (did == 0) sd_bus_wait(m_bus, 20000);
            }
        });
    }
    ~Shell() {
        m_thread.request_stop();
        m_thread.join();
        sd_bus_flush_close_unref(m_bus);
    }
    Shell(const Shell&) = delete;
    Shell& operator=(const Shell&) = delete;
    int calls() const { return m_calls; }

private:
    static int onMessage(sd_bus_message* message, void* self, sd_bus_error*) {
        if (sd_bus_message_is_method_call(message, nullptr, nullptr) > 0) ++static_cast<Shell*>(self)->m_calls;
        return 0;
    }
    sd_bus* m_bus = nullptr;
    std::atomic<int> m_calls{0};
    std::jthread m_thread;
};

// The daemon on the bus, without a GPU: its manager is asked for nothing that draws.
struct Daemon {
    wallpaperx::WallpaperManager manager{wallpaperx::WallpaperManager::Config{}};
    std::unique_ptr<sdbus::IConnection> connection{sdbus::createSessionBusConnection(sdbus::ServiceName{DbusService::kBusName})};
    DbusService service{*connection, manager};
    Daemon() { connection->enterEventLoopAsync(); }
};

std::unique_ptr<sdbus::IProxy> client() {
    return sdbus::createProxy(sdbus::ServiceName{DbusService::kBusName}, sdbus::ObjectPath{DbusService::kObjectPath});
}

std::string ask(sdbus::IProxy& proxy) {
    std::string loaded;
    try {
        proxy.callMethod("GetPlasmaPlugin").onInterface(DbusService::kInterface).withTimeout(10s).storeResultsTo(loaded);
    } catch (const sdbus::Error& e) {
        return "error " + e.getName();
    }
    return loaded;
}

// The query is Linux 6.11 or newer; before it every answer is "unknown" by design.
bool kernelAnswers() {
    utsname host{};
    int major = 0;
    int minor = 0;
    if (::uname(&host) != 0 || std::sscanf(host.release, "%d.%d", &major, &minor) != 2) return false;
    return major > 6 || (major == 6 && minor >= 11);
}

constexpr unsigned char kOurs = 0xa1;
constexpr unsigned char kOther = 0xb2;
constexpr unsigned char kNoId = 0;

void answers(const fs::path& scratch) {
    Daemon daemon;
    const auto proxy = client();
    const auto grade = [](const char* what, const std::string& got, const char* want) {
        check(got == want, (std::string("P4.417: ") + what + ": answered " + got + ", not " + want).c_str());
    };
    // CONTROL: control_batch.sh 2026-12-14, each alone, reverted (bytes restored, green again): NameHasNoOwner answered as unknown
    //       (backend/daemon/dbus_service.cpp) -> "no plasmashell runs: answered unknown, not none"; a maps file that cannot
    //       be opened answered as none (backend/daemon/plasma_plugin.cpp) -> "a process that is gone: the answer is not unknown".
    grade("no plasmashell runs", ask(*proxy), "none");
    check(wallpaperx::plasmaPluginIn(0x7ffffff0) == PlasmaPlugin::Unknown, "P4.417: a process that is gone: the answer is not unknown");

    // GOAL: P4.417 -- GetPlasmaPlugin compares builds, not files: "current" for the installed build wherever its
    //       file lies and also deleted, "outdated" for another build or one without an id, "none" without a
    //       plugin or a plasmashell, "unknown" when it cannot tell.
    // WHY-THIS-SHAPE: each row asks the real daemon over the bus about files really mapped executable here. Giving
    //       plasmaPluginIn() a faked maps file is simpler, but the kernel query on a deleted file, and on one
    //       whose path it cannot give, is exactly what can be got wrong.
    // CONTROL: control_batch.sh 2026-12-14, each alone, reverted (bytes restored, green again), backend/daemon/plasma_plugin.cpp:
    //       `found` starting as unknown -> "plasmashell without the plugin: answered unknown"; a match left at none ->
    //       "the installed file loaded: answered none"; another path taken for another build -> "loaded from another
    //       folder: answered outdated"; " (deleted)" not cut off -> "the same build installed again ...: answered none"; the
    //       comparison of ids dropped -> "another build ...: answered current"; an empty loaded id as unknown -> "a loaded
    //       plugin without a build id: answered unknown"; an empty installed id let through -> "neither plugin ...: answered
    //       current"; the data directories reversed -> "the package in the home folder ...: answered current"; the search going
    //       on past a package without the module -> "a package without the module ...: answered current"; an empty path
    //       passed over -> "only a file with a path too long ...: answered none"; no second query without the path -> "such a
    //       file and another build: answered unknown"; a match not settling that unknown -> "such a file and the installed
    //       build: answered unknown".
    // COVERAGE-ASSERT: the number of rows asked is asserted.
    struct Row {
        const char* what;
        const char* want;
        std::function<void(Desktop&)> arrange;
    };
    const Row rows[] = {
        {"plasmashell without the plugin", "none", [](Desktop& d) { d.install(d.home, kOurs); }},
        {"the installed file loaded", "current", [](Desktop& d) { d.load(d.install(d.home, kOurs)); }},
        {"the installed build loaded from another folder", "current",
         [](Desktop& d) {
             d.install(d.home, kOurs);
             d.load(d.install(d.shared, kOurs));
         }},
        {"the same build installed again over the loaded one", "current",
         [](Desktop& d) {
             d.load(d.install(d.home, kOurs));
             d.install(d.home, kOurs);
         }},
        {"another build installed over the loaded one", "outdated",
         [](Desktop& d) {
             d.load(d.install(d.home, kOther));
             d.install(d.home, kOurs);
         }},
        {"a loaded plugin without a build id", "outdated",
         [](Desktop& d) {
             d.load(d.install(d.home, kNoId));
             d.install(d.home, kOurs);
         }},
        {"neither plugin with a build id", "unknown", [](Desktop& d) { d.load(d.install(d.home, kNoId)); }},
        {"the package in the home folder hides the shared one", "outdated",
         [](Desktop& d) {
             d.install(d.home, kOurs);
             d.load(d.install(d.shared, kOther));
         }},
        {"a package without the module hides the shared one", "unknown",
         [](Desktop& d) {
             fs::remove(d.install(d.home, kOurs));
             d.load(d.install(d.shared, kOurs));
         }},
        {"only a file with a path too long to give", "unknown",
         [](Desktop& d) {
             d.install(d.home, kOurs);
             d.loadBeyondPathLimit(kOurs);
         }},
        {"such a file and another build", "outdated",
         [](Desktop& d) {
             d.install(d.home, kOurs);
             d.load(d.install(d.shared, kOther));
             d.loadBeyondPathLimit(kOurs);
         }},
        {"such a file and the installed build", "current",
         [](Desktop& d) {
             d.load(d.install(d.home, kOurs));
             d.loadBeyondPathLimit(kOurs);
         }},
    };
    Shell shell;
    int asked = 0;
    for (const Row& row : rows) {
        Desktop desktop(scratch / ("row" + std::to_string(asked)));
        row.arrange(desktop);
        grade(row.what, ask(*proxy), row.want);
        ++asked;
    }
    check(asked == 12, "P4.417: not all twelve cases were asked");

    // GOAL: P4.417 -- the daemon asks plasmashell nothing to answer.
    // WHY-THIS-SHAPE: a filter on the stand-in sees every call, whatever object or interface it names; the one call
    //       made here comes after the daemon's on the bus and shows that the filter counts.
    // CONTROL: control_batch.sh 2026-12-14, reverted: completeGetPlasmaPlugin() sending plasmashell a Ping
    //       (backend/daemon/dbus_service.cpp) -> "plasmashell was called 12 times by the daemon".
    auto own = sdbus::createProxy(sdbus::ServiceName{kShellName}, sdbus::ObjectPath{"/"});
    own->callMethod("Ping").onInterface("org.freedesktop.DBus.Peer").withTimeout(10s);
    check(shell.calls() == 1, ("P4.417: plasmashell was called " + std::to_string(shell.calls() - 1) + " times by the daemon").c_str());
}

// GOAL: P4.418 -- the reader thread drops an answer with its own lock free: while one thread holds a lock that the
//       answer's destruction takes (sdbus-c++ holds its connection's so), that thread's read() returns.
// WHY-THIS-SHAPE: the order of locks itself. A flood of questions brings the two threads to it only by chance, so its
//       being answered says little. Here the destruction is known to be waiting
//       before read() is called, so the wrong order hangs every time. The lock is given up after 10 s, so a hang is a
//       failure with the threads ended, not a hang of the test.
// CONTROL: control_batch.sh 2026-12-14, reverted: PlasmaPluginReader::run() with its lock taken again before the
//       request is destroyed, as it was (backend/daemon/plasma_plugin.cpp) -> "a question asked with the connection's lock held
//       never got past the reader's own lock, held while it drops the answer before".
void lockOrder() {
    std::timed_mutex connection;  // stands for the bus connection's
    std::atomic<bool> gaveUp{false};
    std::promise<void> dropping;
    struct Message {
        std::timed_mutex& lock;
        std::atomic<bool>& gaveUp;
        std::promise<void>& dropping;
        ~Message() {
            dropping.set_value();
            while (!gaveUp) {
                if (!lock.try_lock_for(20ms)) continue;
                lock.unlock();
                return;
            }
        }
    };
    wallpaperx::PlasmaPluginReader reader;
    auto dropped = dropping.get_future();
    std::promise<void> held;
    std::promise<void> asked;
    auto returned = asked.get_future();
    std::atomic<bool> release{false};
    std::promise<PlasmaPlugin> second;
    auto answered = second.get_future();
    bool reached = false;
    {
        std::jthread loop([&, message = std::make_shared<Message>(connection, gaveUp, dropping)]() mutable {
            const std::lock_guard<std::timed_mutex> lock(connection);
            reader.read(::getpid(), [message = std::move(message)](PlasmaPlugin) {});
            held.set_value();
            if (dropped.wait_for(10s) != std::future_status::ready) return;
            reached = true;
            reader.read(::getpid(), [&second](PlasmaPlugin plugin) { second.set_value(plugin); });
            asked.set_value();
        });
        held.get_future().wait();
        const bool inTime = returned.wait_for(20s) == std::future_status::ready;
        gaveUp = true;
        check(inTime, "P4.418: a question asked with the connection's lock held never got past the reader's own lock, "
                      "held while it drops the answer before");
    }
    check(reached, "P4.418: the first answer was never dropped, so the order of locks was not graded");
    check(answered.wait_for(10s) == std::future_status::ready, "P4.418: the question asked while an answer was dropped was never answered");
}

// GOAL: P4.418 -- 2000 questions at once over eight connections are all answered, and the daemon answers another
//       method afterwards.
// CONTROL: control_batch.sh 2026-12-14, reverted: run() taking one waiting question and dropping the others
//       (backend/daemon/plasma_plugin.cpp) -> "235 of 2000 questions at once answered current".
void questions(const fs::path& scratch) {
    constexpr int kClients = 8;
    constexpr int kEach = 250;
    Desktop desktop(scratch / "questions");
    desktop.load(desktop.install(desktop.home, kOurs));
    Shell shell;
    auto daemon = std::make_unique<Daemon>();
    std::mutex mutex;
    std::condition_variable changed;
    int right = 0;
    int wrong = 0;
    std::string firstWrong;
    std::vector<std::unique_ptr<sdbus::IProxy>> clients;
    for (int c = 0; c < kClients; ++c) clients.push_back(client());
    for (int i = 0; i < kEach; ++i) {
        for (const auto& proxy : clients) {
            proxy->callMethodAsync("GetPlasmaPlugin")
                .onInterface(DbusService::kInterface)
                .withTimeout(60s)
                .uponReplyInvoke([&](std::optional<sdbus::Error> error, std::string loaded) {
                    const std::lock_guard<std::mutex> lock(mutex);
                    if (!error && loaded == "current") {
                        ++right;
                    } else if (wrong++ == 0) {
                        firstWrong = error ? std::string(error->getName()) : loaded;
                    }
                    changed.notify_all();
                });
        }
    }
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait_for(lock, 20s, [&] { return right + wrong == kClients * kEach; });
        check(right == kClients * kEach, ("P4.418: " + std::to_string(right) + " of " + std::to_string(kClients * kEach) +
                                          " questions at once answered current; first other answer: " + firstWrong)
                                             .c_str());
    }
    std::string status;
    std::string problem;
    try {
        client()->callMethod("GetStatus").onInterface(DbusService::kInterface).withTimeout(10s).storeResultsTo(status);
    } catch (const sdbus::Error& e) {
        problem = e.getName();
    }
    check(!status.empty(), ("P4.418: after the questions GetStatus was not answered: " + problem).c_str());
    if (wallpaperx::testing::g_failures > 0) {
        // A daemon stopped between two locks cannot be taken down: report and leave.
        static_cast<void>(wallpaperx::testing::reportCheckFailures());
        std::fflush(nullptr);
        std::_Exit(1);
    }
    clients.clear();
}

}  // namespace

int main() {
    wallpaperx::testing::g_testName = "plasma_plugin_test";
    using wallpaperx::testing::guardedPhase;
    using wallpaperx::testing::phaseSelected;
    const wallpaperx::testing::ScratchStateHome stateHome;
    const wallpaperx::testing::ScratchDir scratch("plasmaplugin");
    const bool kernel = kernelAnswers();
    if (!stateHome.ok() || !scratch.ok()) {
        notVerified("P4.417, P4.418", "no scratch directory could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    if (phaseSelected("answers")) {
        if (kernel) {
            guardedPhase("answers", [&] { answers(scratch.path()); });
        } else {
            notVerified("P4.417", "this kernel is older than 6.11 and does not say what build a process has loaded");
        }
    }
    if (phaseSelected("lockOrder")) guardedPhase("lockOrder", lockOrder);
    if (phaseSelected("questions")) {
        if (kernel) {
            guardedPhase("questions", [&] { questions(scratch.path()); });
        } else {
            notVerified("P4.418 (many questions)", "this kernel is older than 6.11, so no answer can be current");
        }
    }
    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
