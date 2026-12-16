// SPDX-License-Identifier: GPL-3.0-or-later

// The packaged QML around the renderer, run for real: main.qml, WallpaperSurface.qml and
// ScreenWindows.qml from the source tree, the plugin's own WallpaperXRenderer, and a stub daemon on
// both of the channels main.qml and the item use -- /config over loopback HTTP on the daemon's port,
// and the screen reports on this run's private bus (tests/report_stub.h). Offscreen; nothing renders.
//
// Three phases (WALLPAPERX_TEST_PHASE):
//   taskmanager-missing -- WallpaperSurface.qml still loads when Plasma's task manager module will
//                          not, and the screen is reported as having no window;
//   copies-switch       -- two copies of the plugin on one screen, as Plasma keeps one per activity:
//                          hiding one and showing the other in one call leaves the screen reported
//                          visible;
//   copies-restart      -- with both copies alive, a daemon restart is answered by the shown copy
//                          alone;
//   unloaded-renderer   -- a renderer the Loader has unloaded, not yet deleted, is not reached by
//                          main.qml's monitor-id or screen-name changes;
//   config-reads        -- main.qml reads /config when the screen is named, at each ConfigChanged
//                          and on a rename, and, while the last answer was good, at nothing else;
//   config-owner        -- it reads when the daemon's bus name loses its owner and when it gains one;
//   config-supersede    -- notices during a slow read cause one more read after it, never two at once;
//   config-rename       -- an answer about a name the screen no longer has is never applied;
//   config-stream       -- answers are applied while notices keep arriving faster than reads end;
//   splash-hold         -- main.qml's `loading`, which keeps Plasma's login splash up: held until the first
//                          picture and never again, for about 2 s at most, and not where nothing is set;
//   package-replaced    -- after the package's files are replaced, a wallpaper made again in the same engine is the
//                          old one;
//   config-named        -- run as `plasma_surface_test config-named`, a process of its own (the entry
//                          plasma_surface_named): a daemon already named when the first change watch
//                          is created causes one more read, from the watch's first owner lookup;
//   config-retry-*      -- run as `plasma_surface_test config-retry` (the entry plasma_surface_retry):
//                          a failed read is retried on a growing wait, and only when the next read may
//                          fix it;
//   config-retry-no-bus -- run as `plasma_surface_test config-retry-no-bus` (plasma_surface_retry_no_bus):
//                          with no bus, so no owner known, a failed read is still retried.
//
// Plasma's task manager and KWindowSystem modules are replaced by stand-ins on the import path
// (tests/qml_standins/), so ScreenWindows.qml loads the same way on any host.

#include "tests/loopback_stub.h"
#include "tests/private_test_bus.h"
#include "tests/pump.h"
#include "tests/report_stub.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QMetaMethod>
#include <QMetaProperty>
#include <QPointer>
#include <QQmlAbstractUrlInterceptor>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickWindow>
#include <QString>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>

#include <httplib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using wallpaperx::testing::check;
using wallpaperx::testing::notVerified;
using wallpaperx::testing::phaseSelected;
using wallpaperx::testing::pumpFor;
using wallpaperx::testing::pumpUntil;
using wallpaperx::testing::ReportStub;

const QString kOutput = QStringLiteral("DP-ACTIVITY");
const QString kVisible = QStringLiteral("SetOutputVisible");
const QString kFocus = QStringLiteral("SetOutputFocusState");
const QString kSize = QStringLiteral("SetOutputSize");
constexpr int kArrivalLimitMs = 5000;

// The package as assembled in the build tree: its QML imports the renderer module from beside itself.
const QString kUiDir = QStringLiteral(WALLPAPERX_PACKAGE_BUILD_DIR "/contents/ui");

// /config, answering every screen as known, set, and on monitorId (0 unless a phase moves it, or
// names an id for that screen) -- what makes main.qml load its renderer. Records the screen each
// request asked about, and how many were unanswered at once. The answer is fixed when the request
// arrives, so a held request carries the state from before anything the test changed meanwhile.
class ConfigStub {
public:
    ~ConfigStub() { stop(); }
    std::atomic<int> monitorId{0};
    bool start(std::string& why) {
        m_server.Get("/config", [this](const httplib::Request& req, httplib::Response& res) {
            const std::string output = req.get_param_value("output");
            int id = 0;
            std::string path;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                path = m_path;
                const auto named = m_idFor.find(output);
                id = named != m_idFor.end() ? named->second : monitorId.load();
                m_asked.push_back(output);
                m_peak = std::max(m_peak, ++m_inFlight);
                if (m_holding) {
                    const int ticket = ++m_held;
                    m_changed.notify_all();
                    // Bounded, so a phase that never releases cannot wedge the server's stop. Running
                    // out is harness trouble, not a release: answered 503, counted, said on stderr, and
                    // each holding phase then reports NOT VERIFIED rather than grading the 503.
                    // CONTROL: test-side, control_batch.sh 2026-11-03, reverted: this wait made 0 s with
                    //       a predicate that never holds -> config-supersede printed "NOT VERIFIED -- ...
                    //       a held answer ran out unreleased" and ctest counted the run as passed (the
                    //       runner reported NOT RED: a withheld verdict is not a failure).
                    if (!m_changed.wait_for(lock, std::chrono::seconds(20),
                                            [&] { return !m_holding || m_released >= ticket; })) {
                        ++m_holdsExpired;
                        --m_inFlight;
                        std::fprintf(stderr, "  the /config stub's hold ran out unreleased -- answered 503\n");
                        res.status = 503;
                        return;
                    }
                }
            }
            res.set_content(R"({"output":"DP-ACTIVITY","known":true,"path":")" + path + R"(","monitor_id":)" +
                                std::to_string(id) + "}",
                            "application/json");
            // Before the reply is written, so a read main.qml sends only after this answer is never
            // counted as overlapping it.
            std::lock_guard<std::mutex> lock(m_mutex);
            --m_inFlight;
        });
        if (!wallpaperx::testing::bindDaemonPort(m_server)) {
            why = "127.0.0.1:18462 could not be bound -- another daemon or test holds main.qml's port";
            return false;
        }
        if (!wallpaperx::testing::serveOnThread(m_server, m_thread)) {
            why = "the /config stub's listener gave up before serving";
            return false;
        }
        return true;
    }
    void stop() {
        unhold();
        wallpaperx::testing::stopServing(m_server, m_thread);
    }

    // Requests so far, and those that asked about `output`.
    int requests() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(m_asked.size());
    }
    int requestsFor(const QString& output) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(std::count(m_asked.begin(), m_asked.end(), output.toStdString()));
    }

    // The answer for `output` from now on, whatever monitorId says.
    void setIdFor(const QString& output, int id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_idFor[output.toStdString()] = id;
    }

    // The wallpaper every screen has from now on; empty for none set.
    void setPath(const std::string& path) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_path = path;
    }

    // Most requests unanswered at once since resetPeak().
    int peak() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_peak;
    }
    void resetPeak() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_peak = m_inFlight;
    }

    // From hold(), the n-th request to arrive is not answered until releaseThrough(n) or unhold().
    // held() counts the requests that have arrived since hold().
    void hold() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_holding = true;
        m_held = 0;
        m_released = 0;
    }
    void releaseThrough(int n) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_released = n;
        }
        m_changed.notify_all();
    }
    void unhold() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_holding = false;
        }
        m_changed.notify_all();
    }
    int held() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_held;
    }
    int holdsExpired() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_holdsExpired;
    }

private:
    httplib::Server m_server;
    std::thread m_thread;
    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    std::vector<std::string> m_asked;
    std::map<std::string, int> m_idFor;
    std::string m_path = "/w.png";
    int m_inFlight = 0;
    int m_peak = 0;
    bool m_holding = false;
    int m_held = 0;
    int m_released = 0;
    int m_holdsExpired = 0;
};

// Counts a signal of `target`'s, by signature, from the moment it is made.
class SignalCount : public QObject {
    Q_OBJECT
public:
    SignalCount(QObject* target, const char* signature) {
        const int index = target != nullptr ? target->metaObject()->indexOfSignal(signature) : -1;
        m_connected = index >= 0 && QMetaObject::connect(target, index, this, staticMetaObject.indexOfSlot("hit()"));
    }
    bool connected() const { return m_connected; }
    int count = 0;
public slots:
    void hit() { ++count; }

private:
    bool m_connected = false;
};

// Every value a property of `target`'s takes, through its notify signal.
class PropertyTrail : public QObject {
    Q_OBJECT
public:
    PropertyTrail(QObject* target, const char* name) : m_target(target), m_name(name) {
        const QMetaObject* meta = target->metaObject();
        const QMetaProperty property = meta->property(meta->indexOfProperty(name));
        m_connected = property.hasNotifySignal() &&
                      QMetaObject::connect(target, property.notifySignalIndex(), this, staticMetaObject.indexOfSlot("record()"));
    }
    bool connected() const { return m_connected; }
    bool took(int value) const { return std::find(values.begin(), values.end(), value) != values.end(); }
    std::vector<int> values;
public slots:
    void record() { values.push_back(m_target->property(m_name).toInt()); }

private:
    QObject* m_target;
    const char* m_name;
    bool m_connected = false;
};

std::string joined(const std::vector<int>& values) {
    std::string out;
    for (int v : values) out += (out.empty() ? "" : ", ") + std::to_string(v);
    return out.empty() ? "(none)" : out;
}

// Makes Plasma's task manager module unloadable in one engine, whatever the host has installed.
class BlockTaskManager : public QQmlAbstractUrlInterceptor {
public:
    QUrl intercept(const QUrl& path, DataType type) override {
        if (type != QmldirFile || !path.toString().contains(QLatin1String("org/kde/taskmanager"))) return path;
        ++blocked;
        return QUrl::fromLocalFile(QStringLiteral("/nonexistent/wallpaperx-taskmanager-blocked-by-this-test/qmldir"));
    }
    int blocked = 0;
};

// One copy of the wallpaper plugin, as Plasma holds one per activity: main.qml in a parent Item that
// is shown or hidden the way Plasma shows or hides a containment.
struct Copy {
    std::unique_ptr<QQmlComponent> component;
    std::unique_ptr<QObject> holder;
    QQuickItem* parentItem() const { return qobject_cast<QQuickItem*>(holder.get()); }
    QObject* plugin() const { return holder ? qvariant_cast<QObject*>(holder->property("plugin")) : nullptr; }
    QObject* surfaceLoader() const {
        QObject* main = plugin();
        return main != nullptr ? main->findChild<QObject*>(QStringLiteral("wallpaperxSurface")) : nullptr;
    }
    QObject* renderer() const {
        QObject* loader = surfaceLoader();
        return loader != nullptr ? qvariant_cast<QObject*>(loader->property("item")) : nullptr;
    }
    // The change watch main.qml loaded, whose configChanged is what makes it read.
    QObject* configWatch() const {
        QObject* main = plugin();
        QObject* loader = main != nullptr ? main->findChild<QObject*>(QStringLiteral("wallpaperxConfigWatch")) : nullptr;
        return loader != nullptr ? qvariant_cast<QObject*>(loader->property("item")) : nullptr;
    }
};

Copy makeCopy(QQmlEngine& engine, QQuickWindow& window, bool shown, const QString& uiDir = kUiDir) {
    Copy copy;
    copy.component = std::make_unique<QQmlComponent>(&engine);
    const QByteArray qml = "import QtQuick\nItem { width: 400; height: 300\n"
                           "  property alias plugin: loader.item\n"
                           "  Loader { id: loader; anchors.fill: parent; source: \"" +
                           QUrl::fromLocalFile(uiDir + QStringLiteral("/main.qml")).toString().toUtf8() + "\" } }\n";
    copy.component->setData(qml, QUrl::fromLocalFile(QCoreApplication::applicationDirPath() + QStringLiteral("/copy.qml")));
    copy.holder.reset(copy.component->create());
    if (copy.holder == nullptr || copy.plugin() == nullptr) {
        for (const QQmlError& error : copy.component->errors()) std::fprintf(stderr, "  qml: %s\n", qPrintable(error.toString()));
        copy.holder.reset();
        return copy;
    }
    copy.parentItem()->setVisible(shown);
    copy.parentItem()->setParentItem(window.contentItem());
    // Naming the screen is what makes main.qml ask /config; nothing here asks for it.
    copy.plugin()->setProperty("connectorOverride", kOutput);
    return copy;
}

bool loadingOf(const Copy& copy) { return copy.plugin()->property("loading").toBool(); }

int monitorIdOf(const Copy& copy) { return copy.plugin()->property("monitorId").toInt(); }

std::vector<bool> visibilitySince(const ReportStub& stub, std::size_t mark) {
    std::vector<bool> out;
    for (const ReportStub::Call& call : stub.calls(kVisible, kOutput, mark)) out.push_back(call.args.value(1).toBool());
    return out;
}

std::string describe(const std::vector<bool>& values) {
    std::string out;
    for (bool v : values) out += (out.empty() ? "" : ", ") + std::string(v ? "true" : "false");
    return out.empty() ? "(none)" : out;
}

void addImportPaths(QQmlEngine& engine) {
    engine.addImportPath(QString::fromUtf8(WALLPAPERX_QML_MODULE_PATH));
    engine.addImportPath(QString::fromUtf8(WALLPAPERX_STANDIN_QML_PATH));
}

// GOAL: S15.389 -- a daemon that already owns its bus name when the first change watch in the
//       process is created still causes one more /config read, from that watch's first owner lookup:
//       main.qml's first read may have gone before the daemon's port answered, and nothing else
//       would ever announce that daemon. False if the screen is left on its first answer.
// WHY-THIS-SHAPE: a process of its own (the entry plasma_surface_named), because the lookup answers
//       once per process; in the main entry the config phases spend it before they count. Exactly two
//       reads, the second within 5 s and nothing more over 1.5 s: the first is main.qml's own at
//       naming, and nothing here announces anything.
// CONTROL: the `connect(watch, &DaemonWatch::named, ...)` block deleted from ConfigWatch's constructor
//       (backend/kde/config_read.cpp) -> "a daemon already named when the first change watch is
//       created causes one more /config read" red, with 1 read. Re-run via control_batch.sh 2026-11-02. Reverted.
// COVERAGE-ASSERT: the name is owned before main.qml is created (main() claims it first), and the
//       change watch must have loaded, or the phase is not verified.
void configNamedPhase() {
    constexpr const char* kClause = "S15.389's first-lookup clause";
    ConfigStub config;
    std::string why;
    if (!config.start(why)) {
        notVerified(kClause, why);
        return;
    }
    QQmlEngine engine;
    addImportPaths(engine);
    QQuickWindow window;
    window.setGeometry(0, 0, 400, 300);
    window.show();
    Copy a = makeCopy(engine, window, true);
    if (!a.holder) {
        notVerified(kClause, "main.qml could not be loaded");
        return;
    }
    const bool first = pumpUntil([&] { return config.requests() >= 1; }, kArrivalLimitMs);
    const bool second = first && pumpUntil([&] { return config.requests() >= 2; }, kArrivalLimitMs);
    pumpFor(1500);
    if (a.configWatch() == nullptr) {
        notVerified(kClause, "main.qml's change watch did not load, so no lookup could answer through it");
        return;
    }
    check(first, "a named screen reads /config");
    check(second && config.requests() == 2,
          "a daemon already named when the first change watch is created causes one more /config read");
    std::fprintf(stderr, "  reads: %d\n", config.requests());
}

// Creates a change watch of the plugin's own type and waits for its first owner lookup to answer:
// that answer comes once per process, so no main.qml copy made afterwards reads /config because of it.
bool spendFirstLookup() {
    QQmlEngine engine;
    addImportPaths(engine);
    QQmlComponent component(&engine);
    component.setData("import WallpaperXPlugin\nWallpaperXConfigWatch {}\n",
                      QUrl::fromLocalFile(QCoreApplication::applicationDirPath() + QStringLiteral("/first_lookup.qml")));
    std::unique_ptr<QObject> watch(component.create());
    SignalCount heard(watch.get(), "configChanged()");
    return heard.connected() && pumpUntil([&] { return heard.count > 0; }, kArrivalLimitMs);
}

// ---- The failed-read retry: the runs `config-retry` and `config-retry-no-bus` ----

qint64 nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// /config answering scripted statuses -- 200, on monitorId, once the script runs out -- and recording
// which screen each request asked about and when it arrived. Can stop and serve again on the same port,
// for a daemon whose port stops answering while its bus name stays owned.
class RetryStub {
public:
    ~RetryStub() { stop(); }
    std::atomic<int> monitorId{0};
    bool start(std::string& why) {
        m_server = std::make_unique<httplib::Server>();
        m_server->Get("/config", [this](const httplib::Request& req, httplib::Response& res) {
            const std::string output = req.get_param_value("output");
            int status = 200;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_arrivals.push_back({output, nowMs()});
                m_peak = std::max(m_peak, ++m_inFlight);
                if (!m_script.empty()) {
                    status = m_script.front();
                    m_script.pop_front();
                }
                if (m_holding) {
                    ++m_held;
                    // Bounded, so a phase that never releases cannot wedge the server's stop. Running
                    // out is harness trouble, not a release: answered 503, counted, said on stderr.
                    if (!m_changed.wait_for(lock, std::chrono::seconds(20), [&] { return !m_holding; })) {
                        ++m_holdsExpired;
                        std::fprintf(stderr, "  the retry stub's hold ran out unreleased -- answered 503\n");
                        status = 503;
                    }
                }
            }
            res.status = status;
            res.set_content(status == 200 ? R"({"output":")" + output + R"(","known":true,"path":"/w.png","monitor_id":)" +
                                                std::to_string(monitorId.load()) + "}"
                                          : R"({"error":"scripted )" + std::to_string(status) + R"("})",
                            "application/json");
            std::lock_guard<std::mutex> lock(m_mutex);
            --m_inFlight;
        });
        if (!wallpaperx::testing::bindDaemonPort(*m_server)) {
            why = "127.0.0.1:18462 could not be bound -- another daemon or test holds main.qml's port";
            return false;
        }
        if (!wallpaperx::testing::serveOnThread(*m_server, m_thread)) {
            why = "the /config stub's listener gave up before serving";
            return false;
        }
        return true;
    }
    void stop() {
        if (!m_server) return;
        unhold();
        wallpaperx::testing::stopServing(*m_server, m_thread);
        m_server.reset();
    }

    // The statuses the next requests get, in order, replacing any still unused.
    void script(std::initializer_list<int> statuses) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_script.assign(statuses.begin(), statuses.end());
    }
    void fill(int status, int count) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_script.assign(static_cast<std::size_t>(count), status);
    }

    // When each request about `output` arrived, on nowMs()'s clock.
    std::vector<qint64> arrivals(const QString& output) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<qint64> out;
        for (const auto& [asked, at] : m_arrivals) {
            if (asked == output.toStdString()) out.push_back(at);
        }
        return out;
    }
    int requests(const QString& output) const { return static_cast<int>(arrivals(output).size()); }

    int peak() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_peak;
    }
    void resetPeak() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_peak = m_inFlight;
    }

    // From hold(), no request is answered until unhold(); held() counts those that arrived meanwhile.
    void hold() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_holding = true;
        m_held = 0;
    }
    void unhold() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_holding = false;
        }
        m_changed.notify_all();
    }
    int held() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_held;
    }
    int holdsExpired() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_holdsExpired;
    }

private:
    std::unique_ptr<httplib::Server> m_server;
    std::thread m_thread;
    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    std::deque<int> m_script;
    std::vector<std::pair<std::string, qint64>> m_arrivals;
    int m_inFlight = 0;
    int m_peak = 0;
    bool m_holding = false;
    int m_held = 0;
    int m_holdsExpired = 0;
};

// The retry's waits are 2, 4, then 8 s. A gap is graded no more than 6 % early -- a QML Timer does not
// fire early -- and generously late, but not so late that a wait doubled by mistake fits.
bool inWindow(qint64 gap, int nominalMs) {
    return gap >= nominalMs * 94 / 100 && gap <= nominalMs + std::max(1000, nominalMs / 4);
}
qint64 lateLimit(int nominalMs) { return nominalMs + std::max(1000, nominalMs / 4); }

std::string gapsOf(const std::vector<qint64>& at) {
    std::string out;
    for (std::size_t i = 1; i < at.size(); ++i) out += (out.empty() ? "" : ", ") + std::to_string(at[i] - at[i - 1]);
    return out.empty() ? "(none)" : out;
}

QString stateOf(const Copy& copy) { return copy.plugin()->property("screenState").toString(); }

// main.qml's retry Timer, by its id there: main.qml has another Timer, the login splash's. Null when that id
// names nothing, so a check that reads it is not verified rather than graded on the wrong timer.
QObject* retryTimerOf(const Copy& copy) {
    const QQmlContext* context = QQmlEngine::contextForObject(copy.surfaceLoader());
    return context != nullptr ? context->objectForName(QStringLiteral("retry")) : nullptr;
}

// A copy shown, on a screen name of the phase's own, holding a good answer with nothing scheduled.
// Each phase counts only requests about its own name, so a read a previous phase's copy sent cannot
// land in its count.
Copy settledCopy(QQmlEngine& engine, QQuickWindow& window, RetryStub& config, const QString& output, const char* phase) {
    Copy a = makeCopy(engine, window, true);
    if (a.holder) a.plugin()->setProperty("connectorOverride", output);
    const bool up = a.holder && pumpUntil([&] { return config.requests(output) >= 1 && stateOf(a) == QLatin1String("set"); },
                                          kArrivalLimitMs);
    if (!up) {
        notVerified(phase, "main.qml never asked /config about its screen and showed the answer");
        a.holder.reset();
        return a;
    }
    pumpFor(300);
    if (a.configWatch() == nullptr) {
        notVerified(phase, "main.qml's change watch did not load, so no notice could reach it");
        a.holder.reset();
    }
    return a;
}

void retryBackoffPhase(QDBusConnection& bus, QQmlEngine& engine, QQuickWindow& window, RetryStub& config) {
    // GOAL: S15.404 -- a read answered 500, 503, 408, 429 or 502 is read again with no notice, after
    //       about 2, 4, 8, 8 and 8 s, and the first 200 is applied and ends the retries. False if any of
    //       those statuses is not retried, if the wait does not grow or grows past 8 s, or if the reads
    //       go on after the good answer.
    // WHY-THIS-SHAPE: arrival times on the stub, graded as gaps between reads, not against the notice,
    //       so the first read's own latency is not in any bound. Waited for by count with a deadline past
    //       the sum of the late bounds; a stall fails the line rather than leaving fewer gaps to grade.
    //       The 200 carries monitor id 9, which only that last read can bring.
    // CONTROL: in main.qml (backend/kde/kpackage/contents/ui/main.qml), via control_batch.sh
    //       2026-10-08, --phase '^config-retry-backoff$', each reverted. `retry.start();` deleted -> the
    //       first line red, 1 read; the interval fixed at 2000 -> the first line red, gaps 2000 x5; the
    //       timer calling refresh() instead of read() -> the same, gaps about 2000 x5; 408 and 429 dropped
    //       from the retried set -> the first line red, 3 reads; `&& status !== 200` added to the
    //       definitive test -> the second line alone red, 7 reads.
    // COVERAGE-ASSERT: all five gaps are graded, or the line fails.
    constexpr const char* kPhase = "the config-retry-backoff phase";
    const QString output = QStringLiteral("DP-RETRY-BACKOFF");
    const std::vector<int> waits{2000, 4000, 8000, 8000, 8000};
    Copy a = settledCopy(engine, window, config, output, kPhase);
    if (!a.holder) return;
    config.script({500, 503, 408, 429, 502});
    config.monitorId = 9;
    const int from = config.requests(output);
    if (!wallpaperx::testing::announceConfigChanged(bus)) {
        notVerified(kPhase, "the stub's ConfigChanged could not be sent");
        return;
    }
    qint64 deadline = 2 * kArrivalLimitMs;
    for (int w : waits) deadline += lateLimit(w);
    const bool all = pumpUntil([&] { return config.requests(output) >= from + 6; }, static_cast<int>(deadline));
    const bool applied = all && pumpUntil([&] { return monitorIdOf(a) == 9; }, kArrivalLimitMs);
    std::vector<qint64> at = config.arrivals(output);
    at.erase(at.begin(), at.begin() + from);
    bool shape = all && at.size() >= waits.size() + 1;
    for (std::size_t i = 0; shape && i < waits.size(); ++i) shape = inWindow(at[i + 1] - at[i], waits[i]);
    check(shape, "a read answered 500, 503, 408, 429, then 502 is read again after about 2, 4, 8, 8 and 8 s");
    std::fprintf(stderr, "  %zu reads, gaps %s ms\n", at.size(), gapsOf(at).c_str());
    pumpFor(10000);
    const int after = config.requests(output) - from;
    check(applied && after == 6 && stateOf(a) == QLatin1String("set"),
          "and the 200 that follows is applied, with no read after it over 10 s");
    std::fprintf(stderr, "  %d reads in all; monitor id %d; screen %s\n", after, monitorIdOf(a), qPrintable(stateOf(a)));
}

void retryUnreachablePhase(QDBusConnection& bus, QQmlEngine& engine, QQuickWindow& window, RetryStub& config) {
    // GOAL: S15.405 -- a read nobody answers (status 0) while the daemon's name is still owned is
    //       retried, so the screen returns to its wallpaper once the port answers again, with no notice.
    //       False if the screen stays on "not running" until something is announced.
    // WHY-THIS-SHAPE: the port is closed and reopened by the stub while the name stays held; nothing
    //       is announced after the reopening, so only a retry can bring monitor id 11. Exactly one read
    //       after the reopening: the retry, answered 200, and nothing more.
    // CONTROL: `retry.start();` deleted from retryIfFailed (backend/kde/kpackage/contents/ui/main.qml)
    //       -> this line red, no read after the reopening. Via control_batch.sh 2026-10-08, --phase
    //       '^config-retry-unreachable$'. Reverted. Re-run on the plugin's own read 2026-11-02: same.
    constexpr const char* kPhase = "the config-retry-unreachable phase";
    const QString output = QStringLiteral("DP-RETRY-UNREACHABLE");
    Copy a = settledCopy(engine, window, config, output, kPhase);
    if (!a.holder) return;
    config.stop();
    const bool sent = wallpaperx::testing::announceConfigChanged(bus);
    const bool down = sent && pumpUntil([&] { return stateOf(a) == QLatin1String("unreachable"); }, kArrivalLimitMs);
    pumpFor(300);
    config.monitorId = 11;
    std::string why;
    const bool reopened = config.start(why);
    const int from = config.requests(output);
    if (!down || !reopened) {
        notVerified(kPhase, !down ? "the read with the port closed never showed the daemon as not running"
                                  : "the stub could not serve again: " + why);
        return;
    }
    const bool back = pumpUntil([&] { return monitorIdOf(a) == 11 && stateOf(a) == QLatin1String("set"); },
                                static_cast<int>(lateLimit(2000)) + kArrivalLimitMs);
    pumpFor(1000);
    const int reads = config.requests(output) - from;
    check(back && reads == 1, "a read nobody answered, with the daemon's name owned, is retried until the port answers");
    std::fprintf(stderr, "  reads after the port reopened: %d; screen %s, monitor id %d\n", reads,
                 qPrintable(stateOf(a)), monitorIdOf(a));
}

void retryDefinitivePhase(QDBusConnection& bus, QQmlEngine& engine, QQuickWindow& window, RetryStub& config) {
    // GOAL: S15.406 -- a 400 or a 404 is shown as a refusal and not read again with nothing announced.
    //       False if either is re-read: every screen would then poll a daemon that has already said no.
    // WHY-THIS-SHAPE: 12 s of quiet after each, past the first two retries (2 s, then 4 s more), so a
    //       retry with any wait up to 6 s shows. The refusal must be on screen, so the answer was applied.
    // CONTROL: control_batch.sh 2026-11-03, --phase '^config-retry-definitive$', reverted: retryIfFailed's
    //       definitive test made `outcome === "answered" && status === 200` (backend/kde/kpackage/contents/
    //       ui/main.qml) -> "a 400 is shown as refused and not read again over 12 s" and the 404 line red.
    constexpr const char* kPhase = "the config-retry-definitive phase";
    const QString output = QStringLiteral("DP-RETRY-DEFINITIVE");
    Copy a = settledCopy(engine, window, config, output, kPhase);
    if (!a.holder) return;
    for (int status : {400, 404}) {
        config.script({status});
        const int from = config.requests(output);
        const bool sent = wallpaperx::testing::announceConfigChanged(bus);
        const bool shown = sent && pumpUntil([&] { return stateOf(a) == QLatin1String("refused"); }, kArrivalLimitMs);
        pumpFor(12000);
        const int reads = config.requests(output) - from;
        check(shown && reads == 1, ("a " + std::to_string(status) + " is shown as refused and not read again over 12 s").c_str());
        std::fprintf(stderr, "  %d: %d read(s), screen %s\n", status, reads, qPrintable(stateOf(a)));
    }
}

void retryAbsentPhase(QDBusConnection& bus, QQmlEngine& engine, QQuickWindow& window, RetryStub& config) {
    // GOAL: S15.407 -- while the bus says nobody owns the daemon's name, a failed read is not retried;
    //       when the name is taken again, the screen reads at once and retries that read's failure after
    //       about 2 s. False if a stopped daemon is polled, or if its return is not retried.
    // WHY-THIS-SHAPE: the stub's port stays open answering 503 throughout, so the only thing telling
    //       the two halves apart is the name's owner; 12 s of absence spans the first two retries. The
    //       return is timed from the moment the name is retaken.
    // CONTROL: via control_batch.sh 2026-10-08, --phase '^config-retry-absent$', each reverted. The
    //       owner test in retryIfFailed (backend/kde/kpackage/contents/ui/main.qml) made `if (false)`
    //       -> the first line red, 3 reads while absent; ConfigWatch::daemonAbsent
    //       (backend/kde/config_read.cpp) returning `... && false` -> the same; daemonAbsent
    //       returning `daemon.lifetime != 0` (owner ignored) -> the second line alone red, no retry.
    //       The two daemonAbsent breaks re-run 2026-11-02 via control_batch.sh, same lines red.
    constexpr const char* kPhase = "the config-retry-absent phase";
    const QString output = QStringLiteral("DP-RETRY-ABSENT");
    Copy a = settledCopy(engine, window, config, output, kPhase);
    if (!a.holder) return;
    config.fill(503, 1000);
    const int from = config.requests(output);
    if (!bus.unregisterService(QString::fromUtf8(wallpaperx::testing::kService))) {
        notVerified(kPhase, "the stub could not give up the daemon's bus name");
        return;
    }
    const bool departed = pumpUntil([&] { return config.requests(output) > from; }, kArrivalLimitMs);
    pumpFor(12000);
    const int whileAbsent = config.requests(output) - from;
    if (!bus.registerService(QString::fromUtf8(wallpaperx::testing::kService))) {
        notVerified(kPhase, "the stub could not take the daemon's bus name back");
        config.script({});
        return;
    }
    const qint64 retaken = nowMs();
    const bool two = pumpUntil([&] { return config.requests(output) >= from + whileAbsent + 2; },
                               kArrivalLimitMs + static_cast<int>(lateLimit(2000)));
    std::vector<qint64> at = config.arrivals(output);
    at.erase(at.begin(), at.begin() + from + whileAbsent);
    config.script({});
    check(departed && whileAbsent == 1, "a failed read while the daemon's name has no owner is not retried");
    check(two && at[0] >= retaken && at[0] - retaken < 1000 && inWindow(at[1] - at[0], 2000),
          "and the name retaken reads at once, and retries that read's failure after about 2 s");
    std::fprintf(stderr, "  reads while absent: %d; after the return: %zu, first %lld ms after it, gaps %s ms\n", whileAbsent,
                 at.size(), at.empty() ? -1LL : static_cast<long long>(at[0] - retaken), gapsOf(at).c_str());
}

void retryResetPhase(QDBusConnection& bus, QQmlEngine& engine, QQuickWindow& window, RetryStub& config) {
    // GOAL: S15.408 -- a notice during the wait after failed reads reads at once, and the next wait
    //       starts again at about 2 s. False if the notice waits for the retry, or if the wait goes on
    //       growing from where the earlier failures left it.
    // WHY-THIS-SHAPE: three failures first (reads at 0, 2 and 6 s), so the pending wait is 8 s and a
    //       wait that kept growing is told apart from a reset one; the notice comes 1 s into it, so the
    //       read at the notice cannot be the retry. Waited for by count with a deadline.
    // CONTROL: in refresh() (backend/kde/kpackage/contents/ui/main.qml), via control_batch.sh
    //       2026-10-08, --phase '^config-retry-reset$', each reverted. `root.failedReads = 0;` deleted ->
    //       "and the wait after it starts again at about 2 s" alone red, no fifth read within the
    //       deadline; `if (retry.running) return;` added first -> both lines red, no read at the notice.
    constexpr const char* kPhase = "the config-retry-reset phase";
    const QString output = QStringLiteral("DP-RETRY-RESET");
    Copy a = settledCopy(engine, window, config, output, kPhase);
    if (!a.holder) return;
    config.fill(500, 1000);
    const int from = config.requests(output);
    const bool three = wallpaperx::testing::announceConfigChanged(bus) &&
                       pumpUntil([&] { return config.requests(output) >= from + 3; },
                                 kArrivalLimitMs + static_cast<int>(lateLimit(2000) + lateLimit(4000)));
    if (!three) {
        config.script({});
        notVerified(kPhase, "the first three failed reads never happened, so there was no grown wait to interrupt");
        return;
    }
    pumpFor(1000);
    const qint64 noticed = nowMs();
    const bool sent = wallpaperx::testing::announceConfigChanged(bus);
    const bool five = sent && pumpUntil([&] { return config.requests(output) >= from + 5; },
                                        1000 + static_cast<int>(lateLimit(2000)) + 500);
    std::vector<qint64> at = config.arrivals(output);
    at.erase(at.begin(), at.begin() + from);
    config.script({});
    check(at.size() >= 4 && at[3] >= noticed && at[3] - noticed < 1000, "a notice during the 8 s wait reads at once");
    check(five && inWindow(at[4] - at[3], 2000), "and the wait after it starts again at about 2 s");
    std::fprintf(stderr, "  %zu reads, gaps %s ms; the notice %lld ms after the third\n", at.size(), gapsOf(at).c_str(),
                 at.size() >= 3 ? static_cast<long long>(noticed - at[2]) : -1LL);
}

void retryCancelPhase(QDBusConnection& bus, QQmlEngine& engine, QQuickWindow& window, RetryStub& config) {
    // GOAL: S15.409 -- a good answer to a notice's read cancels a retry still pending from an earlier
    //       failure. False if the stale retry fires anyway, so every good answer after a failure costs
    //       one stray read.
    // WHY-THIS-SHAPE: the second notice is sent only once the retry Timer is seen running, and well
    //       before its 2 s are up, so a stray retry is due inside the 12 s counted.
    // CONTROL: `retry.stop();` deleted from refresh() (backend/kde/kpackage/contents/ui/main.qml) ->
    //       this line red, 3 reads. Via control_batch.sh 2026-12-15, --phase '^config-retry-cancel$'.
    //       Reverted.
    // COVERAGE-ASSERT: the retry Timer must be found and running when the second notice is sent, or not
    //       verified: without a retry pending there is nothing to cancel.
    constexpr const char* kPhase = "the config-retry-cancel phase";
    const QString output = QStringLiteral("DP-RETRY-CANCEL");
    Copy a = settledCopy(engine, window, config, output, kPhase);
    if (!a.holder) return;
    QObject* timer = retryTimerOf(a);
    config.script({500});
    config.monitorId = 12;
    const int from = config.requests(output);
    const bool armed = timer != nullptr && wallpaperx::testing::announceConfigChanged(bus) &&
                       pumpUntil([&] { return stateOf(a) == QLatin1String("refused") && timer->property("running").toBool(); },
                                 kArrivalLimitMs);
    if (!armed) {
        notVerified(kPhase, timer == nullptr ? "main.qml has no Timer with the id retry"
                                             : "the 500 never left a retry pending");
        return;
    }
    const bool sent = wallpaperx::testing::announceConfigChanged(bus);
    const bool good = sent && pumpUntil([&] { return monitorIdOf(a) == 12; }, kArrivalLimitMs);
    pumpFor(12000);
    const int reads = config.requests(output) - from;
    check(good && reads == 2, "a good answer to a notice's read cancels the retry pending from an earlier failure");
    std::fprintf(stderr, "  %d reads over 12 s; monitor id %d\n", reads, monitorIdOf(a));
}

void retryBoundPhase(QDBusConnection& bus, QQmlEngine& engine, QQuickWindow& window, RetryStub& config) {
    // GOAL: S15.410 -- a retry falling due while a notice's read is still unanswered puts no second
    //       read out. False if at any moment two reads are unanswered at the stub.
    // WHY-THIS-SHAPE: deterministic, not a burst of notices against slow reads: a failure arms the
    //       retry, then a notice's read is held at the stub past the moment that retry was due. Two
    //       guards keep this at one -- refresh() stops the timer, and read() queues behind a pending
    //       request -- so no single break of either goes red; the control breaks both.
    // CONTROL: in main.qml (backend/kde/kpackage/contents/ui/main.qml), `retry.stop();` deleted from
    //       refresh() and the Timer's handler made `{ root.pending = null; root.read(); }` -> this line
    //       red, 2 out at once. Each half alone stayed green (1 out at once). Via control_batch.sh
    //       2026-10-08, --phase '^config-retry-bound$'; both together again 2026-12-15. Reverted.
    // COVERAGE-ASSERT: the retry Timer must be running when the notice is sent, and the notice's read
    //       held, or not verified.
    constexpr const char* kPhase = "the config-retry-bound phase";
    const QString output = QStringLiteral("DP-RETRY-BOUND");
    Copy a = settledCopy(engine, window, config, output, kPhase);
    if (!a.holder) return;
    QObject* timer = retryTimerOf(a);
    config.script({500, 500});
    const int from = config.requests(output);
    const bool armed = timer != nullptr && wallpaperx::testing::announceConfigChanged(bus) &&
                       pumpUntil([&] { return config.requests(output) > from && timer->property("running").toBool(); },
                                 kArrivalLimitMs);
    bool heldOut = false;
    if (armed) {
        config.resetPeak();
        config.hold();
        heldOut = wallpaperx::testing::announceConfigChanged(bus) && pumpUntil([&] { return config.held() >= 1; }, 1500);
        if (heldOut) pumpFor(2500);
    }
    const int peakHeld = config.peak();
    config.unhold();
    if (!armed || !heldOut || config.holdsExpired() > 0) {
        notVerified(kPhase, !armed     ? "no failed read left a retry pending"
                            : !heldOut ? "the notice's read never reached the stub"
                                       : "a held answer ran out unreleased, so what was answered is not what was held");
        return;
    }
    pumpUntil([&] { return stateOf(a) == QLatin1String("set"); }, kArrivalLimitMs + static_cast<int>(lateLimit(2000)));
    check(config.peak() == 1, "a retry due while a notice's read is unanswered puts no second read out");
    std::fprintf(stderr, "  at most %d out at once while held, %d in all; %d reads\n", peakHeld, config.peak(),
                 config.requests(output) - from);
}

// The bus-owning run: phases that drive the daemon's name and ConfigChanged. A process of its own, so
// its stub can close and reopen main.qml's port without the other phases' stub holding it.
int configRetryRun(QDBusConnection& bus) {
    const bool backoff = phaseSelected("config-retry-backoff");
    const bool unreachable = phaseSelected("config-retry-unreachable");
    const bool definitive = phaseSelected("config-retry-definitive");
    const bool absent = phaseSelected("config-retry-absent");
    const bool reset = phaseSelected("config-retry-reset");
    const bool cancel = phaseSelected("config-retry-cancel");
    const bool bound = phaseSelected("config-retry-bound");
    // Spent first, as in the main run, so the first owner lookup's read lands in no phase's count and
    // the owner is known -- not "unknown", which is retried whatever the bus says.
    if (!spendFirstLookup()) {
        notVerified("the config-retry phases", "the change watch's first owner lookup did not answer within 5 s");
    } else {
        RetryStub config;
        std::string why;
        if (!config.start(why)) {
            notVerified("the config-retry phases", why);
        } else {
            QQmlEngine engine;
            addImportPaths(engine);
            QQuickWindow window;
            window.setGeometry(0, 0, 400, 300);
            window.show();
            if (backoff) retryBackoffPhase(bus, engine, window, config);
            if (unreachable) retryUnreachablePhase(bus, engine, window, config);
            if (definitive) retryDefinitivePhase(bus, engine, window, config);
            if (absent) retryAbsentPhase(bus, engine, window, config);
            if (reset) retryResetPhase(bus, engine, window, config);
            if (cancel) retryCancelPhase(bus, engine, window, config);
            if (bound) retryBoundPhase(bus, engine, window, config);
        }
    }
    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}

// GOAL: S15.411 -- with no session bus, so the daemon's owner can never be known, a failed read is
//       retried after about 2 s, then 4 s more, until it is answered. False if "owner unknown" is
//       taken for "owner absent": a plugin started before the bus would then never retry at all.
// WHY-THIS-SHAPE: a process of its own (the entry plasma_surface_retry_no_bus): QtDBus makes its
//       session connection once per process, and the address set here names a socket that does not
//       exist. It still runs only under isolated_run.sh's private session.
// CONTROL: ConfigWatch::daemonAbsent (backend/kde/config_read.cpp) made to ignore `lifetime`
//       (`return daemon.owner.empty();`) -> this line red, 1 read and no retry. Via control_batch.sh
//       2026-10-08, --phase '^config-retry-no-bus$'; re-run 2026-11-02. Reverted.
// COVERAGE-ASSERT: the change watch must have loaded, or not verified: without it main.qml retries for
//       want of a watch, and daemonAbsent() is never asked.
int configRetryNoBusRun(int argc, char** argv) {
    constexpr const char* kClause = "the no-bus retry";
    if (const std::optional<int> refused = wallpaperx::testing::refuseOffPrivateTestBus()) return *refused;
    if (!phaseSelected("config-retry-no-bus")) return wallpaperx::testing::reportNotVerifiedOrPassed();
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        notVerified(kClause, "no scratch directory for the absent bus's address");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + QFile::encodeName(scratch.path()) + "/no-bus");
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    if (QDBusConnection::sessionBus().isConnected()) {
        notVerified(kClause, "the session bus connected although its address names no socket");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    RetryStub config;
    std::string why;
    if (!config.start(why)) {
        notVerified(kClause, why);
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    config.script({503, 503});
    // makeCopy's own name: its first read, at naming, is the first one graded.
    const QString output = kOutput;
    QQmlEngine engine;
    addImportPaths(engine);
    QQuickWindow window;
    window.setGeometry(0, 0, 400, 300);
    window.show();
    Copy a = makeCopy(engine, window, true);
    if (!a.holder) {
        notVerified(kClause, "main.qml could not be loaded");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    const bool three = pumpUntil([&] { return config.requests(output) >= 3 && stateOf(a) == QLatin1String("set"); },
                                 kArrivalLimitMs + static_cast<int>(lateLimit(2000) + lateLimit(4000)));
    pumpFor(500);
    const std::vector<qint64> at = config.arrivals(output);
    if (a.configWatch() == nullptr) {
        notVerified(kClause, "main.qml's change watch did not load, so daemonAbsent() was never asked");
    } else {
        check(three && at.size() == 3 && inWindow(at[1] - at[0], 2000) && inWindow(at[2] - at[1], 4000),
              "with no bus, a failed read is retried after about 2 s, then 4 s, until it is answered");
    }
    std::fprintf(stderr, "  %zu reads, gaps %s ms; screen %s\n", at.size(), gapsOf(at).c_str(), qPrintable(stateOf(a)));
    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}

// Plasma keeps its login splash over a desktop whose wallpaper says it is loading.
void splashHoldPhase(QDBusConnection& bus, QQmlEngine& engine, QQuickWindow& window, ConfigStub& config) {
    // Less than the 2 s hold by enough that "still loading" is never the hold having run out.
    constexpr qint64 kWithinHoldMs = 1500;
    const auto hasState = [](const Copy& copy, const char* state) {
        return copy.plugin()->property("screenState").toString() == QLatin1String(state);
    };

    {
        // GOAL: P4.454 -- the wallpaper says it is loading from its creation until its first picture is
        //       shown, and never again: not for another wallpaper, a daemon restart or a resize.
        // WHY-THIS-SHAPE: graded on every value `loading` takes, not on its value at the end, which a
        //       second hold that had run out would pass. Nothing renders offscreen, so a stand-in renderer
        //       says when a picture is up, through the Loader main.qml reads the real one through. The
        //       picture is down again during all three later events, the case a second hold would start in.
        // CONTROL: `else splashHold.start();` added to onSplashDoneChanged (backend/kde/kpackage/contents/ui/main.qml)
        //       -> "FAIL: the wallpaper is loading from its creation to its first picture, and never again",
        //       changes "0, 1". This phase's three via control_batch.sh 2026-12-15, reverted.
        // COVERAGE-ASSERT: each event must have reached main.qml, or the phase is not verified.
        constexpr const char* kPhase = "P4.454 (splash-hold)";
        QQmlComponent standIn(&engine);
        standIn.setData("import QtQuick\nItem { property int monitorId: -1; property string output; property string pauseMode\n"
                        "  property string unavailableReason; property bool stopped; property bool frameShown: false }\n",
                        QUrl());
        QElapsedTimer clock;
        clock.start();
        Copy a = makeCopy(engine, window, true);
        if (!a.holder) {
            notVerified(kPhase, "main.qml could not be loaded");
        } else {
            const bool atCreation = loadingOf(a);
            PropertyTrail trail(a.plugin(), "loading");
            a.surfaceLoader()->setProperty("sourceComponent", QVariant::fromValue(&standIn));
            const bool up = pumpUntil([&] { return hasState(a, "set") && a.renderer() != nullptr; }, kArrivalLimitMs);
            pumpFor(200);
            const qint64 pictureAt = clock.elapsed();
            if (!up || !trail.connected() || pictureAt > kWithinHoldMs) {
                notVerified(kPhase, "no stand-in renderer was up within the hold, or `loading` announces no changes");
            } else {
                const bool untilPicture = loadingOf(a) && trail.values.empty();
                a.renderer()->setProperty("frameShown", true);
                const bool letGo = !loadingOf(a);

                a.renderer()->setProperty("frameShown", false);
                config.setPath("/another.png");
                const bool another =
                    wallpaperx::testing::announceConfigChanged(bus) &&
                    pumpUntil([&] { return a.plugin()->property("wallpaperPath").toString() == QLatin1String("/another.png"); },
                              kArrivalLimitMs);
                const int asked = config.requests();
                const bool restarted = wallpaperx::testing::restartDaemonName(bus) &&
                                       pumpUntil([&] { return config.requests() > asked && hasState(a, "set"); }, kArrivalLimitMs);
                a.parentItem()->setSize(QSizeF(320, 200));
                const bool resized = qobject_cast<QQuickItem*>(a.plugin())->width() == 320;
                pumpFor(300);
                if (!another || !restarted || !resized) {
                    notVerified(kPhase, "another wallpaper, the daemon's restart or the resize never reached main.qml");
                } else {
                    check(atCreation && untilPicture && letGo && trail.values == std::vector<int>{0},
                          "the wallpaper is loading from its creation to its first picture, and never again");
                }
                std::fprintf(stderr, "  loading: at creation %d, held to the picture at %lld ms %d, let go there %d; changes: %s\n",
                             atCreation, static_cast<long long>(pictureAt), untilPicture, letGo, joined(trail.values).c_str());
            }
        }
        config.setPath("/w.png");
    }

    {
        // GOAL: P4.455 -- the wallpaper stops saying it is loading about 2 s after its creation whatever
        //       the daemon does: one that answers but never has a picture, and one that never answers.
        // WHY-THIS-SHAPE: the wait ends at 3.5 s and running out of it is the failure. Both copies must
        //       still be loading once the daemon has done its part, or something other than the limit ended it.
        // CONTROL: the splashHold timer's `interval: 2000` made 20000 (backend/kde/kpackage/contents/ui/main.qml) ->
        //       "FAIL: the wallpaper stops saying it is loading after about 2 s, with no picture and with no
        //       answer", both copies still loading at 3501 ms.
        constexpr const char* kPhase = "P4.455, the limit (splash-hold)";
        Copy pictureless = makeCopy(engine, window, true);
        const bool set = pictureless.holder && pumpUntil([&] { return hasState(pictureless, "set"); }, kArrivalLimitMs);
        const bool setHeld = set && loadingOf(pictureless);
        config.hold();
        QElapsedTimer clock;
        clock.start();
        Copy unanswered = makeCopy(engine, window, true);
        const bool asked = unanswered.holder && pumpUntil([&] { return config.held() >= 1; }, kArrivalLimitMs);
        if (!setHeld || !asked || !loadingOf(unanswered)) {
            notVerified(kPhase, "a copy was not loading once its daemon had answered, or had left it unanswered");
        } else {
            const bool letGo = pumpUntil([&] { return !loadingOf(pictureless) && !loadingOf(unanswered); },
                                         static_cast<int>(3500 - clock.elapsed()));
            check(letGo, "the wallpaper stops saying it is loading after about 2 s, with no picture and with no answer");
            std::fprintf(stderr, "  after %lld ms: loading %d with no picture, %d with no answer\n",
                         static_cast<long long>(clock.elapsed()), loadingOf(pictureless), loadingOf(unanswered));
        }
        config.unhold();
    }

    {
        // GOAL: P4.455 -- where no wallpaper is set for the screen, the hold ends with the answer saying so.
        // WHY-THIS-SHAPE: read at the moment the answer is applied, and only well inside the 2 s: a wait
        //       for `loading` to turn false would pass on the limit.
        // CONTROL: `&& root.screenState !== "unset"` added to splashDone (backend/kde/kpackage/contents/ui/main.qml) ->
        //       "FAIL: where no wallpaper is set the wallpaper stops saying it is loading at once".
        constexpr const char* kPhase = "P4.455, nothing set (splash-hold)";
        config.setPath("");
        QElapsedTimer clock;
        clock.start();
        Copy a = makeCopy(engine, window, true);
        const bool began = a.holder && loadingOf(a);
        const bool unset = began && pumpUntil([&] { return hasState(a, "unset"); }, kArrivalLimitMs);
        const qint64 answeredAt = clock.elapsed();
        if (!unset || answeredAt > kWithinHoldMs) {
            notVerified(kPhase, "the copy was not loading at first, or the answer did not arrive within the hold");
        } else {
            check(!loadingOf(a), "where no wallpaper is set the wallpaper stops saying it is loading at once");
            std::fprintf(stderr, "  answered at %lld ms: loading %d\n", static_cast<long long>(answeredAt), loadingOf(a));
        }
        config.setPath("/w.png");
    }
}

// GOAL: P4.458 -- after an update has replaced the package's folder while Plasma runs, a wallpaper made again in the same
//       engine is all the old QML: main.qml, the change watch, the renderer's file and the window watcher. False if any
//       of them is the new package's, which would then run with the old library.
// WHY-THIS-SHAPE: the engine is told to drop what nothing uses. It does so on its own only past some number of types,
//       so without that call a small test keeps the old files whatever the plugin does. The new files differ by a
//       property, read from the objects themselves.
// CONTROL: control_batch.sh 2026-12-15, reverted: ConfigWatch::componentComplete() keeping no file
//       (backend/kde/config_read.cpp) -> "FAIL: a wallpaper made again after an update, in the same engine, is the old one
//       throughout", all four "new".
// COVERAGE-ASSERT: another engine must find all four new files in the folder, or the phase is not verified.
void packageReplacedPhase(ConfigStub& config) {
    namespace fs = std::filesystem;
    constexpr const char* kPhase = "P4.458 (package-replaced)";
    constexpr const char* kNames[] = {"main.qml", "ConfigWatch.qml", "WallpaperSurface.qml", "ScreenWindows.qml"};
    const QTemporaryDir scratch;
    const fs::path root = scratch.path().toStdString();
    const fs::path installed = root / "com.wallpaperx.wallpaper";
    const fs::path update = root / "update";
    try {
        if (!scratch.isValid()) throw std::runtime_error("no temporary folder");
        fs::copy(WALLPAPERX_PACKAGE_BUILD_DIR, installed, fs::copy_options::recursive);
        fs::copy(WALLPAPERX_PACKAGE_BUILD_DIR, update, fs::copy_options::recursive);
        for (const char* name : kNames) {
            const fs::path file = update / "contents/ui" / name;
            std::ifstream in(file);
            std::string text{std::istreambuf_iterator<char>(in), {}};
            const std::size_t end = text.rfind('}');
            if (end == std::string::npos) throw std::runtime_error(std::string("no closing brace in ") + name);
            text.insert(end, "\n    property bool fromUpdate: true\n");
            std::ofstream out(file);
            out << text;
            if (!out.flush()) throw std::runtime_error(std::string("could not write ") + name);
        }
    } catch (const std::exception& e) {
        notVerified(kPhase, std::string("the two packages could not be made: ") + e.what());
        return;
    }

    const QString ui = QString::fromStdString((installed / "contents/ui").string());
    const auto parts = [](const Copy& copy) -> std::vector<QObject*> {
        if (!copy.holder) return std::vector<QObject*>(4);
        QObject* const renderer = copy.renderer();
        QObject* const windows = renderer != nullptr ? renderer->findChild<QObject*>(QStringLiteral("wallpaperxWindows")) : nullptr;
        return {copy.plugin(), copy.configWatch(), renderer,
                windows != nullptr ? qvariant_cast<QObject*>(windows->property("item")) : nullptr};
    };
    // Which of kNames the copy runs: "old", "new" or "none" for each.
    const auto running = [&](const Copy& copy) {
        pumpUntil([&] { const auto all = parts(copy); return std::find(all.begin(), all.end(), nullptr) == all.end(); },
                  copy.holder ? kArrivalLimitMs : 0);
        std::string out;
        for (const QObject* part : parts(copy)) {
            out += part == nullptr ? "none " : part->property("fromUpdate").isValid() ? "new " : "old ";
        }
        return out;
    };
    config.setPath("/w.png");
    QQuickWindow window;
    window.setGeometry(0, 0, 400, 300);
    window.show();
    QQmlEngine engine;
    addImportPaths(engine);
    const std::string before = running(makeCopy(engine, window, true, ui));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    engine.collectGarbage();
    pumpFor(100);

    // As setup installs: the whole folder swapped, its old files gone.
    std::error_code failed;
    fs::rename(installed, root / "old", failed);
    if (!failed) fs::rename(update, installed, failed);
    if (!failed) fs::remove_all(root / "old", failed);
    engine.trimComponentCache();
    const std::string again = running(makeCopy(engine, window, true, ui));
    QQmlEngine restarted;
    addImportPaths(restarted);
    const std::string afterRestart = running(makeCopy(restarted, window, true, ui));
    if (failed || before != "old old old old " || afterRestart != "new new new new ") {
        notVerified(kPhase, "the package was not whole before, or not replaced after: " + before + "/ " + afterRestart + failed.message());
        return;
    }
    check(again == "old old old old ", "a wallpaper made again after an update, in the same engine, is the old one throughout");
    std::fprintf(stderr, "  main, watch, renderer, windows: %s; in another engine %s\n", again.c_str(), afterRestart.c_str());
}

}  // namespace

int main(int argc, char** argv) {
    wallpaperx::testing::g_testName = "plasma_surface_test";
    // Before Qt connects to any bus: it points the session bus nowhere.
    if (argc > 1 && std::strcmp(argv[1], "config-retry-no-bus") == 0) return configRetryNoBusRun(argc, argv);
    qputenv("QT_QPA_PLATFORM", "offscreen");
    const bool namedRun = argc > 1 && std::strcmp(argv[1], "config-named") == 0;
    const bool retryRun = argc > 1 && std::strcmp(argv[1], "config-retry") == 0;
    QGuiApplication app(argc, argv);

    QDBusConnection bus = wallpaperx::testing::stubConnection();
    ReportStub stub;
    if (!wallpaperx::testing::claimDaemonName(bus, stub)) {
        notVerified("every goal in this file", "no session bus this run could own io.wallpaperx.Daemon on: " +
                                                   bus.lastError().message().toStdString());
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }

    if (namedRun) {
        if (phaseSelected("config-named")) configNamedPhase();
        if (wallpaperx::testing::reportCheckFailures()) return 1;
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    if (retryRun) return configRetryRun(bus);

    const bool readsSelected = phaseSelected("config-reads");
    const bool ownerSelected = phaseSelected("config-owner");
    const bool supersedeSelected = phaseSelected("config-supersede");
    const bool renameSelected = phaseSelected("config-rename");
    const bool streamSelected = phaseSelected("config-stream");
    const bool anyConfigPhase = readsSelected || ownerSelected || supersedeSelected || renameSelected || streamSelected;
    // GOAL (a property of this harness): the config phases count reads with the first owner lookup's
    //       extra read already spent, so no count depends on which phases ran before. False when a
    //       phase run alone counts that read as one main.qml made for its own reasons.
    // WHY-THIS-SHAPE: spent first, before any phase makes a watch or an item, and waited for on the
    //       watch's own signal rather than for a fixed time. If it never answers, the config phases are
    //       not verified: a lookup still due could land inside any count.
    // CONTROL: config-reads run alone without this call -> "a named screen reads /config once" red with
    //       2 reads, the defect the confirming review found. By hand 2026-10-08, restored.
    bool lookupSpent = false;
    if (anyConfigPhase) {
        lookupSpent = spendFirstLookup();
        if (!lookupSpent) {
            notVerified("the config phases", "the change watch's first owner lookup did not answer within 5 s, so it "
                                             "could still add a read inside any count");
        }
    }

    if (phaseSelected("taskmanager-missing")) {
        // GOAL: WallpaperSurface.qml loads, and its renderer reports, when Plasma's task manager
        //       module cannot be imported: the window watcher sits behind a Loader of its own, so a
        //       failure there loses the two window facts and nothing else -- not the wallpaper.
        // WHY-THIS-SHAPE: the module is made unloadable by this test rather than assumed absent (the
        //       host has it installed), and the watcher's Loader is required to be in Error, so a run
        //       in which the block did nothing cannot pass.
        // CONTROL: `import org.kde.taskmanager as TaskManager` and a `TaskManager.TasksModel {}` added
        //       to WallpaperSurface.qml (backend/kde/kpackage/contents/ui/) -> "FAIL: WallpaperSurface.qml
        //       loads without the task manager module"; the import alone, re-observed 2026-11-05 through the
        //       assembled package's copy. This file's controls observed 2026-10-01
        //       through control_batch.sh, each phase alone, and reverted.
        // COVERAGE-ASSERT: the interceptor must have rewritten a task manager qmldir.
        QQmlEngine engine;
        BlockTaskManager block;
        engine.addUrlInterceptor(&block);
        engine.addImportPath(QString::fromUtf8(WALLPAPERX_QML_MODULE_PATH));
        QQuickWindow window;
        window.setGeometry(0, 0, 400, 300);
        window.show();
        QQmlComponent component(&engine, QUrl::fromLocalFile(kUiDir + QStringLiteral("/WallpaperSurface.qml")));
        std::unique_ptr<QObject> surface(component.create());
        check(surface != nullptr, "WallpaperSurface.qml loads without the task manager module");
        if (surface == nullptr) {
            for (const QQmlError& error : component.errors()) std::fprintf(stderr, "  qml: %s\n", qPrintable(error.toString()));
        } else {
            qobject_cast<QQuickItem*>(surface.get())->setParentItem(window.contentItem());
            QObject* windows = surface->findChild<QObject*>(QStringLiteral("wallpaperxWindows"));
            check(block.blocked > 0, "this test made org.kde.taskmanager unloadable, rather than hoping it was absent");
            check(windows != nullptr && windows->property("status").toInt() == 3,
                  "and the window watcher's own Loader is the one in error");
            const std::size_t mark = stub.mark();
            surface->setProperty("monitorId", 0);
            surface->setProperty("output", kOutput);
            const bool reported = pumpUntil([&] { return !stub.calls(kFocus, kOutput, mark).empty(); }, kArrivalLimitMs);
            // CONTROL: backend/kde/wallpaperx_item.h:362 `bool maximized = false;` made `true`, control_batch
            //       2026-10-15, plasma_surface '^taskmanager-missing$' -> "FAIL: and the screen is reported as having
            //       no focused or maximized window", alone; restored, green.
            check(reported && stub.calls(kFocus, kOutput, mark).front().args.value(1).toString() == QLatin1String("none") &&
                      !stub.calls(kFocus, kOutput, mark).front().args.value(2).toBool(),
                  "and the screen is reported as having no focused or maximized window");
        }
    }

    // The main.qml phases need its port and the stand-in window modules.
    ConfigStub config;
    std::string why;
    const bool copiesSelected = phaseSelected("copies-switch");
    const bool restartSelected = phaseSelected("copies-restart");
    const bool unloadedSelected = phaseSelected("unloaded-renderer");
    const bool splashSelected = phaseSelected("splash-hold");
    const bool replacedSelected = phaseSelected("package-replaced");
    const bool configPhases = anyConfigPhase && lookupSpent;
    const bool anyMainPhase =
        copiesSelected || restartSelected || unloadedSelected || splashSelected || replacedSelected || configPhases;
    if (anyMainPhase && !config.start(why)) {
        notVerified("the main.qml phases", why);
    } else if (anyMainPhase) {
        QQmlEngine engine;
        addImportPaths(engine);
        QQuickWindow window;
        window.setGeometry(0, 0, 400, 300);
        window.show();

        if (copiesSelected) {
            // GOAL: hiding one copy and showing another in one call -- what Plasma does on an activity
            //       switch -- leaves the screen reported visible: no "not visible" from the copy going
            //       away arrives after the "visible" from the copy arriving.
            // WHY-THIS-SHAPE: both copies in one process, so their reports share one connection and
            //       arrive in the order they were sent; across processes nothing orders them and the
            //       check would grade the scheduler. Graded on the sequence after the switch: none of
            //       its values may be false once one is true, and the last must be true.
            // CONTROL: in WallpaperXItem::updateOnScreen's off-screen branch (backend/kde/wallpaperx_item.cpp),
            //       `reportVisible();` deferred with `QTimer::singleShot(0, this, [this] { reportVisible(); });`
            //       -> "FAIL: an activity switch leaves the screen reported visible". Unbroken, the sequence
            //       after the switch reads "false, true".
            Copy a = makeCopy(engine, window, true);
            Copy b = makeCopy(engine, window, false);
            const bool up = a.holder && b.holder &&
                            pumpUntil([&] { return a.renderer() != nullptr && !stub.calls(kSize, kOutput).empty(); },
                                      kArrivalLimitMs);
            if (!up) {
                notVerified("the copies-switch phase", "the shown copy never loaded its renderer and reported its size");
            } else {
                pumpFor(300);
                const std::size_t mark = stub.mark();
                a.parentItem()->setVisible(false);
                b.parentItem()->setVisible(true);
                pumpFor(1000);
                const std::vector<bool> seen = visibilitySince(stub, mark);
                bool falseAfterTrue = false, sawTrue = false;
                for (bool v : seen) {
                    if (v) sawTrue = true;
                    if (!v && sawTrue) falseAfterTrue = true;
                }
                check(!seen.empty() && seen.back() && !falseAfterTrue, "an activity switch leaves the screen reported visible");
                std::fprintf(stderr, "  SetOutputVisible after the switch: %s\n", describe(seen).c_str());
            }
        }

        if (restartSelected) {
            // GOAL: when every copy is asked to report again -- a daemon restart -- only the copy on
            //       the screen answers: one SetOutputVisible, true, and one SetOutputFocusState. A hidden
            //       copy that still had a renderer would send "not visible" under the same name, and
            //       whichever arrived last would decide whether the user's video plays.
            // WHY-THIS-SHAPE: counted, not ordered: with two answers their order is a race, measured
            //       wrong in 5 of 10 restarts before the change, so only the count can say there was
            //       nothing to race. Both copies have been shown once before the restart, so the hidden
            //       one has had a renderer.
            //       Renderers unloaded earlier are still alive here (pumpFor never runs deleteLater),
            //       so the count also grades their silence.
            // CONTROL: `root.visible &&` dropped from the surface Loader's `active` in main.qml
            //       (backend/kde/kpackage/contents/ui/main.qml) -> "FAIL: a daemon restart is answered by
            //       the shown copy alone". `if (m_onScreen) reportVisible();` made `reportVisible();` in
            //       the DaemonWatch::replaced handler of WallpaperXItem::connectToDaemon
            //       (backend/kde/wallpaperx_item.cpp) -> the same line red: the unloaded renderers each
            //       send "not visible" after the shown copy's "visible". The second re-run 2026-10-05 via
            //       control_batch.sh, --phase '^copies-restart$'.
            Copy a = makeCopy(engine, window, true);
            Copy b = makeCopy(engine, window, false);
            const bool up = a.holder && b.holder && pumpUntil([&] { return a.renderer() != nullptr; }, kArrivalLimitMs);
            if (!up) {
                notVerified("the copies-restart phase", "the shown copy never loaded its renderer");
            } else {
                a.parentItem()->setVisible(false);
                b.parentItem()->setVisible(true);
                pumpFor(500);
                b.parentItem()->setVisible(false);
                a.parentItem()->setVisible(true);
                pumpFor(800);
                const std::size_t mark = stub.mark();
                if (!wallpaperx::testing::restartDaemonName(bus)) {
                    notVerified("the copies-restart phase", "the stub could not give up and retake the bus name");
                } else {
                    const bool sized = pumpUntil([&] { return !stub.calls(kSize, kOutput, mark).empty(); }, kArrivalLimitMs);
                    pumpFor(1000);
                    const std::vector<bool> seen = visibilitySince(stub, mark);
                    const std::size_t focus = stub.calls(kFocus, kOutput, mark).size();
                    check(sized && seen.size() == 1 && seen.front(), "a daemon restart is answered by the shown copy alone");
                    check(sized && focus == 1, "and with one window report");
                    std::fprintf(stderr, "  after the restart: SetOutputVisible %s; %zu SetOutputFocusState\n",
                                 describe(seen).c_str(), focus);
                }
            }
        }

        if (unloadedSelected) {
            // GOAL: a renderer the Loader has unloaded but not yet deleted is not told main.qml's new
            //       monitor id or screen name. setMonitorId and setOutput send visibility without the
            //       on-screen gate, so a renderer reached off the screen would send "not visible" under
            //       the name while another copy shows it.
            // WHY-THIS-SHAPE: one copy, hidden, so its unloaded renderer is the only thing that could
            //       send; the renderer is held by QPointer and must still be alive (pumpFor never runs
            //       deleteLater), and main.qml must have taken the new id, or the phase proves nothing.
            //       Graded on the wire and on the renderer's own properties.
            // CONTROL: main.qml given `property QtObject lastRenderer: null`, set in the Loader's
            //       onLoaded, and onMonitorIdChanged writing `root.lastRenderer.monitorId` instead of
            //       `surface.item.monitorId` -> both lines red; the same done to onConnectorChanged for
            //       `output` -> both lines red (backend/kde/kpackage/contents/ui/main.qml). The monitor-id
            //       one re-run 2026-10-07 via control_batch.sh once the stub announced ConfigChanged.
            const QString moved = QStringLiteral("DP-ACTIVITY-MOVED");
            const std::size_t start = stub.mark();
            Copy a = makeCopy(engine, window, true);
            const bool up = a.holder && pumpUntil([&] { return a.renderer() != nullptr && !stub.calls(kSize, kOutput, start).empty(); },
                                                  kArrivalLimitMs);
            if (!up) {
                notVerified("the unloaded-renderer phase", "the copy never loaded its renderer and reported its size");
            } else {
                pumpFor(300);
                QPointer<QObject> unloaded = a.renderer();
                a.parentItem()->setVisible(false);
                pumpFor(300);
                if (unloaded.isNull() || a.renderer() != nullptr) {
                    notVerified("the unloaded-renderer phase", "the Loader kept its renderer, or the renderer was deleted at "
                                                               "once, so there is no unloaded renderer to test");
                } else {
                    const std::size_t mark = stub.mark();
                    config.monitorId = 1;
                    // As the daemon does when the app moves a screen: after a good answer, main.qml reads
                    // /config only when told.
                    const bool taken = wallpaperx::testing::announceConfigChanged(bus) &&
                                       pumpUntil([&] { return monitorIdOf(a) == 1; }, kArrivalLimitMs);
                    a.plugin()->setProperty("connectorOverride", moved);
                    pumpFor(1500);
                    if (!taken || unloaded.isNull()) {
                        notVerified("the unloaded-renderer phase", "main.qml never took the new monitor id from /config, or "
                                                                   "the unloaded renderer was deleted meanwhile");
                    } else {
                        const std::size_t sent = stub.callsFor(kOutput, mark).size() + stub.callsFor(moved, mark).size();
                        check(sent == 0, "an unloaded renderer sends nothing when main.qml's monitor id and screen name change");
                        check(unloaded->property("monitorId").toInt() == 0 && unloaded->property("output").toString() == kOutput,
                              "and its monitor id and screen name stay as they were");
                        std::fprintf(stderr, "  after the changes: %s | %s\n",
                                     ReportStub::describe(stub.callsFor(kOutput, mark)).c_str(),
                                     ReportStub::describe(stub.callsFor(moved, mark)).c_str());
                    }
                }
            }
            config.monitorId = 0;
        }

        if (splashSelected) splashHoldPhase(bus, engine, window, config);
        if (replacedSelected) packageReplacedPhase(config);

        // A copy shown, named, and holding its first answer: the start every config phase counts from.
        // Earlier phases asked about the same screen, so the first answer is counted from here.
        const auto answered = [&](const char* phase) {
            const int askedBefore = config.requestsFor(kOutput);
            Copy a = makeCopy(engine, window, true);
            const bool up = a.holder && pumpUntil(
                                            [&] {
                                                return config.requestsFor(kOutput) > askedBefore &&
                                                       a.plugin()->property("screenState").toString() == QLatin1String("set");
                                            },
                                            kArrivalLimitMs);
            if (!up) {
                notVerified(phase, "main.qml never asked /config about its screen and showed the answer");
                a.holder.reset();
            } else {
                pumpFor(300);
            }
            return a;
        };

        if (readsSelected && lookupSpent) {
            // GOAL: S15.389 -- main.qml reads /config once when its screen is named and then, while the
            //       last answer was good, not at all with nothing announced; each ConfigChanged causes
            //       exactly one read, whose answer is applied; and a rename reads once, about the new name.
            //       (A failed answer is retried: S15.404-S15.411, the entry plasma_surface_retry.)
            // WHY-THIS-SHAPE: counted on the stub's own record of requests, over a quiet span of 3.5 s,
            //       long enough for any periodic re-read every 1 s or faster to ask at least three times.
            //       Exactly one, in any phase order, because main() spent the change watch's first owner
            //       lookup before any config phase (config-named grades that extra read on its own). The
            //       answer is graded by the monitor id it carries, which only the notice's read can bring.
            // CONTROL: in backend/kde/kpackage/contents/ui/main.qml, a `Timer { interval: 1000;
            //       repeat: true; running: true; triggeredOnStart: true; onTriggered: root.refresh() }`
            //       added -> "a named screen reads /config once, and not again with nothing announced" red,
            //       and the exactly-one-read line; re-run with the lookup spent first, via control_run.sh
            //       2026-10-08, --phase '^config-reads$'. The body of the `onConfigChanged` handler emptied -> "a
            //       ConfigChanged causes exactly one read, and its answer is applied" alone. The root
            //       `onConnectorChanged: root.refresh()` deleted -> "a screen being named makes main.qml read
            //       /config", the quiet-span line and "a renamed screen reads once" red.
            // COVERAGE-ASSERT: the change watch must have loaded, so a run in which no notice could ever
            //       arrive does not pass the quiet half on that alone.
            // Not answered(): here the first read is graded, not assumed -- a main.qml that never asks at
            // naming fails this phase rather than skipping it.
            const int base = config.requests();
            Copy a = makeCopy(engine, window, true);
            const bool firstRead =
                a.holder && pumpUntil(
                                [&] {
                                    return config.requests() > base &&
                                           a.plugin()->property("screenState").toString() == QLatin1String("set");
                                },
                                kArrivalLimitMs);
            if (!a.holder) notVerified("the config-reads phase", "main.qml could not be loaded");
            if (a.holder) {
                check(firstRead, "a screen being named makes main.qml read /config, and the answer is shown");
                QObject* watch = a.plugin()->findChild<QObject*>(QStringLiteral("wallpaperxConfigWatch"));
                check(watch != nullptr && watch->property("status").toInt() == 1,
                      "main.qml's change watch loads from the build tree's module");
                pumpFor(3500);
                const int quiet = config.requests();
                check(quiet == base + 1, "a named screen reads /config once, and not again with nothing announced");

                config.monitorId = 3;
                const bool sent = wallpaperx::testing::announceConfigChanged(bus);
                const bool applied = sent && pumpUntil([&] { return monitorIdOf(a) == 3; }, kArrivalLimitMs);
                pumpFor(500);
                check(applied && config.requests() == quiet + 1, "a ConfigChanged causes exactly one read, and its answer is applied");

                const QString renamed = QStringLiteral("DP-ACTIVITY-RENAMED");
                const int beforeRename = config.requests();
                a.plugin()->setProperty("connectorOverride", renamed);
                pumpUntil([&] { return config.requestsFor(renamed) >= 1; }, kArrivalLimitMs);
                pumpFor(500);
                check(config.requestsFor(renamed) == 1 && config.requests() == beforeRename + 1,
                      "a renamed screen reads once, about its new name");
                std::fprintf(stderr, "  requests: %d after naming and the quiet span, %d in all; monitor id %d\n",
                             quiet - base, config.requests() - base, monitorIdOf(a));
            }
            config.monitorId = 0;
        }

        if (ownerSelected && lookupSpent) {
            // GOAL: S15.390 -- main.qml reads /config when the daemon's bus name loses its owner and again
            //       when it gains one, with nothing else announced.
            // WHY-THIS-SHAPE: the name is released and the departure's read waited for before the name
            //       is taken again, so the two reads are told apart; restartDaemonName's fixed gap would
            //       let one read stand for both.
            // CONTROL: `connect(watch, &DaemonWatch::replaced, this, &ConfigWatch::configChanged);` deleted
            //       from ConfigWatch's constructor (backend/kde/config_read.cpp) -> both lines red, no read
            //       at all. Re-run 2026-11-02 via control_batch.sh, --phase '^config-owner$'. Reverted.
            Copy a = answered("the config-owner phase");
            if (a.holder) {
                const int before = config.requests();
                if (!bus.unregisterService(QString::fromUtf8(wallpaperx::testing::kService))) {
                    notVerified("the config-owner phase", "the stub could not give up the daemon's bus name");
                } else {
                    const bool onDeparture = pumpUntil([&] { return config.requests() > before; }, kArrivalLimitMs);
                    pumpFor(300);
                    const int departed = config.requests() - before;
                    const bool back = bus.registerService(QString::fromUtf8(wallpaperx::testing::kService));
                    const bool onArrival =
                        back && pumpUntil([&] { return config.requests() > before + departed; }, kArrivalLimitMs);
                    check(onDeparture, "the daemon's bus name losing its owner makes main.qml read /config");
                    if (!back) {
                        notVerified("the config-owner phase's arrival half", "the stub could not take the name back");
                    } else {
                        check(onArrival, "and gaining one makes it read again");
                    }
                    std::fprintf(stderr, "  reads on the departure: %d; in all since: %d\n", departed,
                                 config.requests() - before);
                }
            }
        }

        if (supersedeSelected && lookupSpent) {
            // GOAL: S15.391 -- ConfigChanged notices that arrive while a read is unanswered cause exactly
            //       one more read, sent only once that read is answered, and the screen ends on the state
            //       from after the notices. False if notices pile reads up (one per notice, or two out at
            //       once), or if the queued read never happens and the screen keeps the slow answer.
            // WHY-THIS-SHAPE: the stub holds the first read until the change watch has emitted for every
            //       notice, so the whole burst provably landed while it was out -- a fixed delay would let a
            //       slow machine finish the read mid-burst and make a third read legitimate. It stays held
            //       1 s more, the span the overlap line is read over: a read sent at a notice reaches the
            //       stub some turns of the event loop later, and releasing as soon as the notices were heard
            //       let such reads arrive after the release, one at a time, and pass that line. The held
            //       read carries 4, fixed when it arrived; the stub says 5 from then on, so only a read sent
            //       after the notices can bring 5.
            // CONTROL: in refresh() (backend/kde/kpackage/contents/ui/main.qml), via control_run.sh
            //       2026-10-08, --phase '^config-supersede$', each reverted. `root.askAgain = true;`
            //       deleted -> "notices during a slow read cause exactly one more read after it" and "the
            //       screen ends on the state from after the notices" red; re-run on the plugin's own read
            //       2026-11-02, both red again. The `if (root.pending !== null) { ... }` block deleted
            //       from read(), so every notice reads -> "and never more than one read is out at a time"
            //       red, with the exactly-one-more line (control_batch.sh 2026-11-02, reverted).
            // COVERAGE-ASSERT: all kBurst notices must have reached main.qml's watch while the first read
            //       was held, or the phase is not verified.
            constexpr int kBurst = 20;
            constexpr int kHeldSpanMs = 1000;
            Copy a = answered("the config-supersede phase");
            SignalCount notices(a.holder ? a.configWatch() : nullptr, "configChanged()");
            if (a.holder && !notices.connected()) notVerified("the config-supersede phase", "main.qml's change watch was not found");
            if (a.holder && notices.connected()) {
                const int before = config.requests();
                config.resetPeak();
                config.hold();
                config.monitorId = 4;
                const bool slowOut = wallpaperx::testing::announceConfigChanged(bus) &&
                                     pumpUntil([&] { return config.held() >= 1; }, kArrivalLimitMs);
                config.monitorId = 5;
                bool heard = false;
                if (slowOut) {
                    for (int i = 0; i < kBurst; ++i) wallpaperx::testing::announceConfigChanged(bus);
                    heard = pumpUntil([&] { return notices.count >= 1 + kBurst; }, kArrivalLimitMs);
                    // Still held, long enough for any read the notices sent to reach the stub.
                    if (heard) pumpFor(kHeldSpanMs);
                }
                const int heldMeanwhile = config.held();
                config.unhold();
                if (!slowOut || !heard || config.holdsExpired() > 0) {
                    notVerified("the config-supersede phase",
                                !slowOut ? "the first read never reached the stub"
                                : !heard ? "main.qml's watch did not hear every notice while the first read was held"
                                         : "a held answer ran out unreleased, so what was answered is not what was held");
                } else {
                    const bool settled = pumpUntil(
                        [&] { return config.requests() >= before + 2 && monitorIdOf(a) == 5; }, kArrivalLimitMs);
                    pumpFor(1000);
                    const int reads = config.requests() - before;
                    check(settled && reads == 2, "notices during a slow read cause exactly one more read after it");
                    check(config.peak() == 1, "and never more than one read is out at a time");
                    check(monitorIdOf(a) == 5, "and the screen ends on the state from after the notices");
                    std::fprintf(stderr, "  %d notices: %d reads, %d of them while the first was held; at most %d out at "
                                         "once; monitor id %d\n",
                                 notices.count, reads, heldMeanwhile, config.peak(), monitorIdOf(a));
                }
            }
            config.monitorId = 0;
        }

        if (renameSelected && lookupSpent) {
            // GOAL: S15.400 -- a /config answer about a name the screen no longer has is never applied: renamed
            //       while the old name's read is out, the screen takes the new name's answer only. False
            //       if the old name's monitor id is applied, even briefly -- the renderer would ask for
            //       another screen's frames.
            // WHY-THIS-SHAPE: the old name's read is held at the stub across the rename, so it is
            //       answered after it on any machine. Every value monitorId takes is recorded through its
            //       notify signal, so a value overwritten within one turn of the event loop still shows;
            //       sampling the property would miss it.
            // CONTROL: `asked === root.connector` made `true` in refresh()'s handler
            //       (backend/kde/kpackage/contents/ui/main.qml) -> "a read about the old name, answered
            //       after a rename, is never applied" red, monitor id 7 then 8. Via control_run.sh
            //       2026-10-08, --phase '^config-rename$'. Reverted. Re-run 2026-11-02 on the plugin's own
            //       read: same line red.
            // COVERAGE-ASSERT: the held read must have asked about the old name, and the trail must be
            //       connected, or the phase is not verified.
            const QString renamed = QStringLiteral("DP-ACTIVITY-RENAMED-WHILE-READING");
            Copy a = answered("the config-rename phase");
            if (a.holder) {
                PropertyTrail ids(a.plugin(), "monitorId");
                const int oldAsked = config.requestsFor(kOutput);
                config.hold();
                config.monitorId = 7;
                config.setIdFor(renamed, 8);
                const bool oldOut = ids.connected() && wallpaperx::testing::announceConfigChanged(bus) &&
                                    pumpUntil([&] { return config.held() >= 1; }, kArrivalLimitMs) &&
                                    config.requestsFor(kOutput) == oldAsked + 1;
                if (oldOut) a.plugin()->setProperty("connectorOverride", renamed);
                config.unhold();
                if (!oldOut || config.holdsExpired() > 0) {
                    notVerified("the config-rename phase", !oldOut ? "no read about the old name was held at the stub, "
                                                                     "or the id trail could not be connected"
                                                                   : "a held answer ran out unreleased");
                } else {
                    const bool took = pumpUntil([&] { return monitorIdOf(a) == 8; }, kArrivalLimitMs);
                    pumpFor(500);
                    check(took && !ids.took(7), "a read about the old name, answered after a rename, is never applied");
                    std::fprintf(stderr, "  monitor id took: %s\n", joined(ids.values).c_str());
                }
            }
            config.monitorId = 0;
        }

        if (streamSelected && lookupSpent) {
            // GOAL: S15.401 -- while notices keep arriving faster than reads are answered, each answer is still
            //       applied: the screen follows the daemon during the stream, not only once it stops.
            //       False if an answer with another read queued behind it is dropped -- a steady stream
            //       of notices would then leave the screen on its first answer.
            // WHY-THIS-SHAPE: each read is held until a notice has been heard while it was out, so every
            //       answer has a read queued behind it on any machine; notices merely sent faster than
            //       reads finish would grade the scheduler. Each read carries its own monitor id, fixed
            //       when it arrived, and is released only after the next id is set, so the id applied
            //       names the read.
            // CONTROL: `&& !root.askAgain` added to refresh()'s `asked === root.connector` test
            //       (backend/kde/kpackage/contents/ui/main.qml) -> "with a notice queued behind every
            //       read, each answer is still applied" red, 0 of 5 applied. Via control_run.sh
            //       2026-10-08, --phase '^config-stream$'. Reverted. Re-run 2026-11-02 on the plugin's own
            //       read: same line red.
            // COVERAGE-ASSERT: the check requires kStreamReads answers, each with a notice heard during
            //       its read, so a stream that never formed cannot pass.
            constexpr int kStreamReads = 5;
            Copy a = answered("the config-stream phase");
            SignalCount notices(a.holder ? a.configWatch() : nullptr, "configChanged()");
            if (a.holder && !notices.connected()) notVerified("the config-stream phase", "main.qml's change watch was not found");
            if (a.holder && notices.connected()) {
                int next = 100;
                config.hold();
                config.monitorId = next;
                bool formed = wallpaperx::testing::announceConfigChanged(bus);
                int applied = 0;
                for (int k = 1; formed && k <= kStreamReads; ++k) {
                    const int heard = notices.count;
                    formed = pumpUntil([&] { return config.held() >= k; }, kArrivalLimitMs) &&
                             wallpaperx::testing::announceConfigChanged(bus) &&
                             pumpUntil([&] { return notices.count > heard; }, kArrivalLimitMs);
                    if (!formed) break;
                    const int carried = next;
                    config.monitorId = ++next;
                    config.releaseThrough(k);
                    if (!pumpUntil([&] { return monitorIdOf(a) == carried; }, kArrivalLimitMs)) break;
                    ++applied;
                }
                config.unhold();
                if (config.holdsExpired() > 0) {
                    notVerified("the config-stream phase", "a held answer ran out unreleased");
                } else if (!formed) {
                    notVerified("the config-stream phase", "read " + std::to_string(applied + 1) +
                                                               " never reached the stub, or no notice was heard while "
                                                               "it was held");
                } else {
                    check(applied == kStreamReads, "with a notice queued behind every read, each answer is still applied");
                    std::fprintf(stderr, "  %d of %d answers applied during the stream; monitor id %d\n", applied,
                                 kStreamReads, monitorIdOf(a));
                }
                pumpFor(500);
            }
            config.monitorId = 0;
        }
    }

    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}

#include "plasma_surface_test.moc"
