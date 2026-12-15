// SPDX-License-Identifier: GPL-2.0-or-later

// GetPlasmaPlugin (daemon/plasma_plugin.cpp): the real DbusService on the private bus, asked about a
// stand-in plasmashell. This process is the stand-in: it owns org.kde.plasmashell and maps the files a
// plasmashell would have loaded, under the names a plugin has had and may get.
// Draws nothing and opens no GPU driver. Goals P4.417, P4.418, P4.456 and P4.457.

#include "daemon/dbus_service.h"
#include "daemon/plasma_plugin.h"
#include "daemon/wallpaper_manager.h"
#include "../shared/plugin_compatibility.h"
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

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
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
constexpr const char* kModuleFolder = "contents/ui/WallpaperXPlugin";
constexpr const char* kShellName = "org.kde.plasmashell";
constexpr size_t kMapped = 4096;

// The plugin's file name with that compatibility number, or with none, as before there was one.
constexpr int kOurs = wallpaperx::kPluginCompatibility;
constexpr int kOther = kOurs + 1;
constexpr int kNone = -1;
std::string moduleName(int number) {
    return "libwallpaperxplugin" + (number == kNone ? std::string() : "-" + std::to_string(number)) + ".so";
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

    // A package holding a plugin with that number, which its qmldir names, and nothing else. What is there already is
    // replaced, not written over.
    fs::path install(const fs::path& directory, int number, char content = 'a') {
        const fs::path package = directory / kPackage;
        fs::remove_all(package);
        writeFile(package / "metadata.json", "{}");
        const fs::path module = package / kModuleFolder / moduleName(number);
        writeFile(module, std::string(kMapped, content));
        writeFile(package / kModuleFolder / "qmldir", "module WallpaperXPlugin\nplugin " + module.stem().string().substr(3) + "\n");
        return module;
    }
    // Takes one file out of the package in that directory, as an install under way may not have written it yet.
    static void takeOut(const fs::path& directory, const fs::path& file) {
        if (!fs::remove(directory / kPackage / file)) throw std::runtime_error("no " + file.string() + " to take out");
    }
    void load(const fs::path& path) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        map(fd, path.string());
    }
    // Loads a plugin whose path is longer than the 4096 bytes a path given to the kernel may have.
    void loadBeyondPathLimit(int number) {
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
        for (const fs::path& part : fs::path(kModuleFolder)) into(part.string());
        const int fd = at >= 0 ? ::openat(at, moduleName(number).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600) : -1;
        if (at >= 0) ::close(at);
        const std::string bytes(kMapped, 'a');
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

void answers(const fs::path& scratch) {
    Daemon daemon;
    const auto proxy = client();
    const auto grade = [](const char* what, const std::string& got, const char* want) {
        check(got == want, (std::string("P4.417: ") + what + ": answered " + got + ", not " + want).c_str());
    };
    // CONTROL: control_batch.sh 2026-12-14, each alone, reverted (bytes restored, green again): NameHasNoOwner answered as unknown
    //       (backend/daemon/dbus_service.cpp) -> "no plasmashell runs: answered unknown, not none"; a maps file that cannot
    //       be opened answered as none (backend/daemon/plasma_plugin.cpp, run again 2026-12-15) -> "a process that is gone: the
    //       answer is not unknown".
    grade("no plasmashell runs", ask(*proxy), "none");
    check(wallpaperx::plasmaPluginIn(0x7ffffff0) == PlasmaPlugin::Unknown, "P4.417: a process that is gone: the answer is not unknown");

    // GOAL: P4.417, P4.456, P4.457 -- GetPlasmaPlugin says whether the loaded plugin works with this daemon: "current" for this
    //       daemon's compatibility number, of whatever build, wherever its file lies and also replaced; "outdated"
    //       for another number or none while the installed plugin has this one, "mismatched" while a whole installed
    //       package names another, so that a restart of Plasma would not help; "none" without a plugin or a
    //       plasmashell; "unknown" when it cannot tell, as with a package half there, gone or unreadable.
    // WHY-THIS-SHAPE: each row asks the real daemon over the bus about files really mapped executable here. Giving
    //       plasmaPluginIn() a faked maps file is simpler, but what the kernel writes for a replaced file, and for
    //       one with a very long path, is exactly what can be got wrong.
    // CONTROL: control_batch.sh 2026-12-15, each alone, reverted (bytes restored, green again), backend/daemon/plasma_plugin.cpp:
    //       every number taken as working -> eleven rows, "another number, and ours installed over it: answered current"
    //       first; none taken as working -> the four "current" rows answered outdated; the installed package judged by
    //       our library lying in it, not by its qmldir -> "another number installed, with ours left beside it: answered
    //       outdated"; judgeByInstalled() answering Mismatched for a package half there -> the three rows of a package without
    //       its library, its qmldir or its metadata.json answered mismatched.
    // COVERAGE-ASSERT: the number of rows asked is asserted.
    struct Row {
        const char* what;
        const char* want;
        std::function<void(Desktop&)> arrange;
    };
    const Row rows[] = {
        {"plasmashell without the plugin", "none", [](Desktop& d) { d.install(d.home, kOurs); }},
        {"the installed file loaded", "current", [](Desktop& d) { d.load(d.install(d.home, kOurs)); }},
        {"the same number loaded from another folder", "current",
         [](Desktop& d) {
             d.install(d.home, kOurs);
             d.load(d.install(d.shared, kOurs));
         }},
        {"another build with the same number installed over the loaded one", "current",
         [](Desktop& d) {
             d.load(d.install(d.home, kOurs, 'a'));
             d.install(d.home, kOurs, 'b');
         }},
        {"another number, and ours installed over it", "outdated",
         [](Desktop& d) {
             d.load(d.install(d.home, kOther));
             d.install(d.home, kOurs);
         }},
        {"a plugin from before there was a number", "outdated",
         [](Desktop& d) {
             d.load(d.install(d.home, kNone));
             d.install(d.home, kOurs);
         }},
        {"another number, also installed", "mismatched", [](Desktop& d) { d.load(d.install(d.home, kOther)); }},
        {"the package in the home folder hides the shared one", "mismatched",
         [](Desktop& d) {
             d.load(d.install(d.home, kOther));
             d.install(d.shared, kOurs);
         }},
        {"a package in the home folder that works hides the shared one", "outdated",
         [](Desktop& d) {
             d.install(d.home, kOurs);
             d.load(d.install(d.shared, kOther));
         }},
        {"a plugin with a very long path", "current",
         [](Desktop& d) {
             d.install(d.home, kOurs);
             d.loadBeyondPathLimit(kOurs);
         }},
        {"another number with a very long path, beside ours", "outdated",
         [](Desktop& d) {
             d.load(d.install(d.home, kOurs));
             d.loadBeyondPathLimit(kOther);
         }},
        {"ours installed, with another number left beside it", "outdated",
         [](Desktop& d) {
             const fs::path left = d.install(d.home, kOurs).replace_filename(moduleName(kOther));
             writeFile(left, std::string(kMapped, 'a'));
             d.load(left);
         }},
        {"another number installed, with ours left beside it", "mismatched",
         [](Desktop& d) {
             fs::path module = d.install(d.home, kOther);
             d.load(module);
             writeFile(module.replace_filename(moduleName(kOurs)), std::string(kMapped, 'a'));
         }},
        {"a package without the library its qmldir names", "unknown",
         [](Desktop& d) {
             d.load(d.install(d.home, kOther));
             d.takeOut(d.home, fs::path(kModuleFolder) / moduleName(kOther));
         }},
        {"a package without its qmldir", "unknown",
         [](Desktop& d) {
             d.load(d.install(d.home, kOther));
             d.takeOut(d.home, fs::path(kModuleFolder) / "qmldir");
         }},
        {"a package without metadata.json, before a whole one of another number", "unknown",
         [](Desktop& d) {
             d.load(d.install(d.shared, kOther));
             d.install(d.home, kOther);
             d.takeOut(d.home, "metadata.json");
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
    check(asked == 16, "P4.417: not all sixteen cases were asked");

    // GOAL: P4.417 -- the daemon asks plasmashell nothing to answer.
    // WHY-THIS-SHAPE: a filter on the stand-in sees every call, whatever object or interface it names; the one call
    //       made here comes after the daemon's on the bus and shows that the filter counts.
    // CONTROL: control_batch.sh 2026-12-15, reverted: completeGetPlasmaPlugin() sending plasmashell a Ping
    //       (backend/daemon/dbus_service.cpp) -> "plasmashell was called 16 times by the daemon".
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
    if (!stateHome.ok() || !scratch.ok()) {
        notVerified("P4.417, P4.418", "no scratch directory could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    if (phaseSelected("answers")) guardedPhase("answers", [&] { answers(scratch.path()); });
    if (phaseSelected("lockOrder")) guardedPhase("lockOrder", lockOrder);
    if (phaseSelected("questions")) guardedPhase("questions", [&] { questions(scratch.path()); });
    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
