// SPDX-License-Identifier: GPL-2.0-or-later

// What the KDE plugin tells the daemon about the windows on its screen: SetOutputFocusState(name,
// focus, maximized), sent from the item's windowFocused, desktopFocused and windowMaximized properties
// (which ScreenWindows.qml sets), falling back to SetOutputFocus(name, focused, maximized) for a daemon
// that does not know the newer method, and when it is sent again. Also the two reports chunk 3d made immediate:
// setting `output` sends visibility and focus at once rather than after the size report's settle. And the report
// of a fullscreen window, SetOutputFullscreen(name, yes), with the hiding that stands in for it beside a daemon
// from before it; every phase but the fullscreen-* ones runs against such an older daemon.
//
// A stub on this run's private bus stands in for the daemon (tests/report_stub.h) and records every
// report with its arrival time. The item is the plugin's own registered type in a QQuickWindow on
// the offscreen platform; nothing here renders, so no OpenGL is needed. One process, one phase per
// scenario (WALLPAPERX_TEST_PHASE), each on a screen name of its own so the record of one phase
// cannot answer for another; each phase's scene is destroyed before the next begins, so a daemon
// restart staged in one reaches no item from another.

#include "tests/pump.h"
#include "tests/report_stub.h"
#include "tests/stderr_capture.h"
#include "tests/test_phase.h"
#include "tests/private_test_bus.h"
#include "tests/test_report.h"

#if WALLPAPERX_HAVE_DPMS
#include <kscreendpms/dpms.h>
#endif

#include <QByteArray>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScreen>
#include <QString>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <dlfcn.h>

namespace {

using wallpaperx::testing::check;
using wallpaperx::testing::kService;
using wallpaperx::testing::notVerified;
using wallpaperx::testing::phaseSelected;
using wallpaperx::testing::pumpFor;
using wallpaperx::testing::pumpUntil;
using wallpaperx::testing::ReportStub;
using wallpaperx::testing::StderrCapture;

const QString kSize = QStringLiteral("SetOutputSize");
const QString kVisible = QStringLiteral("SetOutputVisible");
const QString kFocus = QStringLiteral("SetOutputFocusState");
// The same report as a daemon older than SetOutputFocusState takes it.
const QString kLegacyFocus = QStringLiteral("SetOutputFocus");
const QString kFullscreen = QStringLiteral("SetOutputFullscreen");
const QString kUnknownMethod = QStringLiteral("org.freedesktop.DBus.Error.UnknownMethod");
const QString kUnknownOutput = QStringLiteral("io.wallpaperx.Daemon.Error.UnknownOutput");
const QString kRenderFailed = QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed");
// A refusal neither reportSize nor reportWindows retries: what stays refused for good.
const QString kInvalidArgs = QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs");

// The plugin's retry interval, written out rather than included, for the reason
// item_size_report_test gives. A timer never fires early by more than QTimer's coarse 5%.
constexpr qint64 kRetryFloorMs = 1800;
// How long a phase waits for something that must happen, and the span over which "nothing more"
// is read: three retry intervals, so a retry that was going to come has had three chances.
constexpr int kArrivalLimitMs = 5000;
constexpr int kQuietSpanMs = 6000;
// Long enough for the item's zero-delay report timer and a bus round trip, many times over.
constexpr int kTurnMs = 300;
// Under the paint watch's first tick after arming, kPaintDeadlineMs (1 s) in wallpaperx_item.cpp:
// that tick re-reads hiddenByState() and reports whatever it now says, and the one 250 ms later
// reports the screen dark on its own. A hide seen within this of the arming is not the watch's.
// The never phase measures when the watch's own dark report arrives and fails if that is inside this.
constexpr int kPaintWatchFloorMs = 800;
// A refusal run's first two waits, 2 s and 4 s, plus kArrivalLimitMs-worth of slack.
constexpr int kBackoffLimitMs = 2000 + 4000 + 3000;
// Between the base wait (2 s) and the 8 s an item that kept a two-refusal run's pace would use: a
// timer never fires early, so the wrong retry cannot come before 7.6 s, and a correct item misses
// this bound only with its event loop stalled for four seconds.
constexpr qint64 kBaseWaitCeilingMs = 6000;
// Long enough for a retry at the wrong 8 s wait to arrive, so a slow retry is graded by its gap.
constexpr int kRetryArrivalLimitMs = 10000;

// The log line the item writes when the daemon refuses a window report it does not treat as silent.
const QString kWindowRefusalLog = QStringLiteral("refused this screen's window state");

// SetOutputFocusState(name, focus, maximized) with `focus` by its wire name.
bool focusStateIs(const ReportStub::Call& call, const QString& focus, bool maximized) {
    return call.method == kFocus && call.args.size() == 3 && call.args.at(1).typeId() == QMetaType::QString &&
           call.args.at(1).toString() == focus && call.args.at(2).toBool() == maximized;
}

// A window report saying whether a window has the focus, in whichever of the two methods `call` is.
bool focusArgsAre(const ReportStub::Call& call, bool focused, bool maximized) {
    if (call.method == kFocus) return focusStateIs(call, focused ? QStringLiteral("window") : QStringLiteral("none"), maximized);
    return call.args.size() == 3 && call.args.at(1).typeId() == QMetaType::Bool && call.args.at(1).toBool() == focused &&
           call.args.at(2).toBool() == maximized;
}

// What the daemon holds for `method` on `out` from the calls after `since`: the last one it
// accepted, since a refused call stores nothing. Read only after `since`, so a value held from
// before a context change cannot answer for one sent after it.
std::optional<ReportStub::Call> heldSince(const ReportStub& stub, const QString& method, const QString& out, std::size_t since) {
    const std::vector<ReportStub::Call> calls = stub.calls(method, out, since);
    for (auto it = calls.rbegin(); it != calls.rend(); ++it) {
        if (it->error.isEmpty()) return *it;
    }
    return std::nullopt;
}
bool holdsVisible(const ReportStub& stub, const QString& out, std::size_t since) {
    const std::optional<ReportStub::Call> held = heldSince(stub, kVisible, out, since);
    return held && held->args.value(1).toBool();
}
bool holdsFocus(const ReportStub& stub, const QString& out, std::size_t since, bool focused, bool maximized) {
    const std::optional<ReportStub::Call> held = heldSince(stub, kFocus, out, since);
    return held && focusArgsAre(*held, focused, maximized);
}

// The size report the change causes was refused for good: refused with an error reportSize never
// retries, and never accepted. A phase about the direct sends needs this, or the size report's
// success could be what sent them.
bool sizeRefusedForGood(const ReportStub& stub, const QString& out, std::size_t since) {
    const std::vector<ReportStub::Call> sizes = stub.calls(kSize, out, since);
    if (sizes.empty()) return false;
    for (const ReportStub::Call& call : sizes) {
        if (call.error != kInvalidArgs) return false;
    }
    return true;
}

// One WallpaperXRenderer in its own root Item, parented into the shared window.
struct Scene {
    std::unique_ptr<QObject> root;
    QQuickItem* renderer = nullptr;
    QQuickItem* rootItem() const { return qobject_cast<QQuickItem*>(root.get()); }
};

class Harness {
public:
    Harness(QQmlEngine& engine, QQuickWindow& window, ReportStub& stub) : m_engine(engine), m_window(window), m_stub(stub) {}

    Scene make(const QString& tag) {
        QQmlComponent component(&m_engine);
        component.setData(QByteArrayLiteral("import QtQuick\nimport WallpaperXPlugin\n"
                                            "Item { width: 300; height: 170; property Item rendererItem: renderer\n"
                                            "  WallpaperXRenderer { id: renderer; anchors.fill: parent; monitorId: 0 } }\n"),
                          QUrl::fromLocalFile(QCoreApplication::applicationDirPath() +
                                              QStringLiteral("/item_window_report_%1.qml").arg(tag)));
        Scene scene;
        scene.root.reset(component.create());
        if (scene.root == nullptr) {
            for (const QQmlError& error : component.errors()) std::fprintf(stderr, "  qml: %s\n", qPrintable(error.toString()));
            return scene;
        }
        scene.rootItem()->setParentItem(m_window.contentItem());
        scene.renderer = qvariant_cast<QQuickItem*>(scene.root->property("rendererItem"));
        return scene;
    }

    // A scene on `output` whose first reports have all been answered: the size, and the visibility
    // and window reports that follow it. Every count a phase then takes starts from quiet.
    Scene settled(const QString& output) {
        Scene scene = make(output);
        if (scene.renderer == nullptr) return scene;
        scene.renderer->setProperty("output", output);
        if (!pumpUntil([&] { return !m_stub.calls(kSize, output).empty(); }, kArrivalLimitMs)) {
            scene.renderer = nullptr;
            return scene;
        }
        pumpFor(kTurnMs);
        return scene;
    }

private:
    QQmlEngine& m_engine;
    QQuickWindow& m_window;
    ReportStub& m_stub;
};

// A phase that could not build its scene says so, and every check in it is skipped.
bool ready(const Scene& scene, const char* phase) {
    if (scene.renderer != nullptr) return true;
    notVerified(phase, "the scene could not be built, or its first size report never reached the stub");
    return false;
}

// The log half of a phase: graded only when stderr was really captured, since a capture that failed
// says nothing about what the item logged.
// CONTROL: observed 2026-10-01 by hand, the unknown-output-retry capture pointed into a directory
//       that does not exist -> "NOT VERIFIED -- the unknown-output-retry phase's log clause ...
//       stderr could not be captured", ctest Skipped, no FAIL line.
void checkNotLogged(const StderrCapture& capture, const QString& logged, const char* phase, const char* what) {
    if (!capture.ok()) {
        notVerified(phase, "stderr could not be captured, so whether the item logged is unknown");
        return;
    }
    check(!logged.contains(kWindowRefusalLog), what);
}

// Sets windowFocused and waits for the stub to accept the report it causes.
bool focusAccepted(ReportStub& stub, const Scene& scene, const QString& out) {
    const std::size_t mark = stub.mark();
    scene.renderer->setProperty("windowFocused", true);
    return pumpUntil(
        [&] {
            const std::vector<ReportStub::Call> calls = stub.calls(kFocus, out, mark);
            return !calls.empty() && calls.back().error.isEmpty();
        },
        kArrivalLimitMs);
}

// The session's screen locker on its own connection, as KDE's answers org.freedesktop.ScreenSaver.
// Registered before any item exists: the plugin's lock watch is process-wide and starts with the
// first item, so what GetActive answers then is what the lock-start phase grades.
class LockerStub : public QDBusVirtualObject {
public:
    bool active = false;
    // The next this many GetActive calls are answered with a plain failure, as a lost reply is.
    int failNext = 0;
    // The next GetActive is left unanswered and kept here.
    bool holdNext = false;
    std::optional<QDBusMessage> held;
    // When each GetActive arrived, on `clock`.
    std::vector<qint64> asks;
    QElapsedTimer clock;
    LockerStub() { clock.start(); }
    QString introspect(const QString&) const override { return QString(); }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
        if (message.interface() != QLatin1String("org.freedesktop.ScreenSaver") ||
            message.member() != QLatin1String("GetActive")) {
            return false;
        }
        asks.push_back(clock.elapsed());
        if (holdNext) {
            // Answered later through `held`, as a slow locker's reply is.
            holdNext = false;
            message.setDelayedReply(true);
            held = message;
            return true;
        }
        if (failNext > 0) {
            --failNext;
            return connection.send(message.createErrorReply(QStringLiteral("org.freedesktop.DBus.Error.Failed"),
                                                            QStringLiteral("the stand-in locker failed this call")));
        }
        return connection.send(message.createReply(QVariant(active)));
    }
};

bool sendActiveChanged(QDBusConnection& from, bool active) {
    QDBusMessage signal = QDBusMessage::createSignal(QStringLiteral("/ScreenSaver"), QStringLiteral("org.freedesktop.ScreenSaver"),
                                                     QStringLiteral("ActiveChanged"));
    signal.setArguments({active});
    return from.send(signal);
}

bool holdsHidden(const ReportStub& stub, const QString& out, std::size_t since) {
    const std::optional<ReportStub::Call> held = heldSince(stub, kVisible, out, since);
    return held && !held->args.value(1).toBool();
}

// Sets windowFocused and has the stub refuse it twice as RenderFailed, the second answer handled:
// the item then holds a retry due in 4 s, and the next refusal of the same run would wait 8 s.
bool backedOff(ReportStub& stub, const Scene& scene, const QString& out) {
    stub.refuseNext(kFocus, out, kRenderFailed);
    stub.refuseNext(kFocus, out, kRenderFailed);
    const std::size_t mark = stub.mark();
    scene.renderer->setProperty("windowFocused", true);
    const bool two = pumpUntil([&] { return stub.calls(kFocus, out, mark).size() >= 2; }, kArrivalLimitMs);
    pumpFor(kTurnMs);
    const std::vector<ReportStub::Call> calls = stub.calls(kFocus, out, mark);
    return two && calls.size() == 2 && calls[0].error == kRenderFailed && calls[1].error == kRenderFailed;
}

// GOAL: S15.402 -- an item created with no session bus says, once, that it cannot hear config changes ("could
//       not subscribe to WallpaperX config changes"). False if it says nothing -- the screen then
//       never learns of a new wallpaper and nothing explains why -- or says it more than once.
// WHY-THIS-SHAPE: a process of its own (the entry item_window_report_no_bus), because QtDBus makes
//       its session connection once per process; the address names a socket that does not exist, set
//       before Qt connects. It still runs only under isolated_run.sh's private session.
// CONTROL: in WallpaperXItem::connectToDaemon (backend/kde/wallpaperx_item.cpp),
//       `watchConfigChanged(this, SLOT(onConfigChanged()));` replaced by the same
//       QDBusConnection::sessionBus().connect(...) call made directly -> this line red, logged 0 times.
//       Via control_run.sh 2026-10-08. Reverted.
// COVERAGE-ASSERT: the session bus must be disconnected and the item instantiated, or not verified.
int noBusRun(int argc, char** argv) {
    constexpr const char* kClause = "the item's failed config-change subscription is reported";
    if (const std::optional<int> refused = wallpaperx::testing::refuseOffPrivateTestBus()) return *refused;
    if (!phaseSelected("no-bus")) return wallpaperx::testing::reportNotVerifiedOrPassed();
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
    QQmlEngine engine;
    engine.addImportPath(QString::fromUtf8(WALLPAPERX_QML_MODULE_PATH));
    QQuickWindow window;
    window.setGeometry(0, 0, 400, 300);
    window.show();
    ReportStub unused;
    Harness harness(engine, window, unused);
    StderrCapture capture;
    Scene scene = harness.make(QStringLiteral("no-bus"));
    if (scene.renderer != nullptr) scene.renderer->setProperty("output", QStringLiteral("DP-NO-BUS"));
    pumpFor(kTurnMs * 2);
    const QString logged = capture.text();
    if (!capture.ok() || scene.renderer == nullptr) {
        notVerified(kClause, !capture.ok() ? "stderr could not be captured" : "the item could not be instantiated");
    } else {
        const int lines = static_cast<int>(logged.count(QStringLiteral("could not subscribe to WallpaperX config changes")));
        check(lines == 1, "an item created with no bus says once that it cannot hear config changes");
        std::fprintf(stderr, "  logged %d time(s)\n", lines);
    }
    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}

// Two offscreen screens, WPX-A and WPX-B, for the QGuiApplication made next; false, with one, when they could not
// be described.
bool useTwoScreens(const QTemporaryDir& screensDir) {
    const QString screensFile = screensDir.path() + QStringLiteral("/screens.json");
    QFile json(screensFile);
    const QByteArray text = R"({"screens":[
        {"name":"WPX-A","x":0,"y":0,"width":1280,"height":720,"logicalDpi":96,"logicalBaseDpi":96},
        {"name":"WPX-B","x":1280,"y":0,"width":1280,"height":720,"logicalDpi":96,"logicalBaseDpi":96}]})";
    // Without the file only shell-focus loses its second screen, and its own guard reports that.
    // CONTROL (test-side, 2026-10-29, reverted): `written` forced false -> this line printed, lock-retry
    //       still passed, and shell-focus reported NOT VERIFIED (ctest: Skipped), not a FAIL.
    const bool written = screensDir.isValid() && json.open(QIODevice::WriteOnly) && json.write(text) == text.size();
    qputenv("QT_QPA_PLATFORM", written ? QByteArray("offscreen:configfile=") + QFile::encodeName(screensFile)
                                       : QByteArray("offscreen"));
    if (!written) std::fprintf(stderr, "  the two-screen configuration could not be written; one screen this run\n");
    return written;
}

#if WALLPAPERX_HAVE_DPMS
// The compositor's word about the displays, spoken by the displays phase: libkscreen's object without its Wayland client.
// Defined here, these two come before the library's own for the plugin too; the rest of the class is the library's.
bool g_waylandStandIn = false;
KScreen::Dpms* g_dpms = nullptr;
#endif

}  // namespace

#if WALLPAPERX_HAVE_DPMS
namespace KScreen {
class AbstractDpmsHelper {};
Dpms::Dpms(QObject* parent) : QObject(parent) { g_dpms = this; }
bool Dpms::isSupported() const { return true; }
}  // namespace KScreen

// "wayland" for the displays phase alone, whose platform is offscreen: the plugin asks nobody about displays elsewhere.
QString QGuiApplication::platformName() {
    if (g_waylandStandIn) return QStringLiteral("wayland");
    static const auto real = reinterpret_cast<QString (*)()>(::dlsym(RTLD_NEXT, "_ZN15QGuiApplication12platformNameEv"));
    return real != nullptr ? real() : QString();
}
#endif

// GOAL: P4.468, P4.469 -- the plugin tells the daemon of every display as the compositor says it and hides the screen
//       of one asleep; one that leaves in its sleep is still told of as asleep, to a daemon started since too; and
//       one that wakes is told of and shown again.
// WHY-THIS-SHAPE: a process of its own, as whom the plugin asks is settled with its first item. A second daemon is
//       what makes the display that left observable: to the first its going changes nothing and nothing is sent.
//       LIMIT: that KWin says what the stand-in does is taken as given, and the screen that leaves is only announced
//       as gone, not taken out of Qt's list.
// CONTROL: control_batch.sh 2026-12-16 (T56a), entry item_window_report_displays, each alone, each restored green, in
//       DisplaySleep (backend/kde/wallpaperx_item.cpp) unless named: a first word of "on" passed over -> "FAIL: two displays
//       that are on are reported awake"; only Standby taken for sleep -> "FAIL: one that goes to sleep is reported asleep";
//       hiddenByState() not asking it -> "FAIL: the screen of a display asleep is reported hidden"; a second display's
//       sleep taken for "on" -> "FAIL: both are reported asleep"; a display that leaves always forgotten -> "FAIL: a display
//       that left in its sleep is still reported asleep"; "on" after sleep passed over -> "FAIL: displays that wake are
//       reported awake"; only sleep announced to the items -> "FAIL: the screen of a display that wakes is shown again".
int displaysRun(int argc, char** argv) {
    if (const std::optional<int> refused = wallpaperx::testing::refuseOffPrivateTestBus()) return *refused;
    const char* kGoals = "P4.468, P4.469 (what the plugin says of the displays)";
    if (!phaseSelected("displays")) return wallpaperx::testing::reportNotVerifiedOrPassed();
#if WALLPAPERX_HAVE_DPMS
    QTemporaryDir screensDir;
    useTwoScreens(screensDir);
    QGuiApplication app(argc, argv);
    QDBusConnection bus = wallpaperx::testing::stubConnection();
    ReportStub stub;
    const QList<QScreen*> screens = QGuiApplication::screens();
    if (screens.size() != 2 || !wallpaperx::testing::claimDaemonName(bus, stub)) {
        notVerified(kGoals, "there are not two screens, or this run could not own io.wallpaperx.Daemon");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    g_waylandStandIn = true;
    QQmlEngine engine;
    engine.addImportPath(QString::fromUtf8(WALLPAPERX_QML_MODULE_PATH));
    QQuickWindow window;
    window.setGeometry(0, 0, 400, 300);
    window.show();
    Harness harness(engine, window, stub);
    const QString a = screens[0]->name(), b = screens[1]->name();
    Scene scene = harness.settled(a);
    if (g_dpms == nullptr) {
        wallpaperx::testing::harnessFailure("the plugin did not ask the stand-in about the displays");
    } else if (ready(scene, "the displays phase")) {
        using Mode = KScreen::Dpms::Mode;
        const auto told = [&](bool aAsleep, bool bAsleep, const char* what) {
            const QMap<QString, bool> want{{a, aAsleep}, {b, bAsleep}};
            const bool ok = pumpUntil([&] { return !stub.sleepReports.empty() && stub.sleepReports.back() == want; }, kArrivalLimitMs);
            check(ok, what);
            return ok;
        };
        emit g_dpms->modeChanged(Mode::On, screens[0]);
        emit g_dpms->modeChanged(Mode::On, screens[1]);
        told(false, false, "two displays that are on are reported awake");
        std::size_t mark = stub.mark();
        emit g_dpms->modeChanged(Mode::Off, screens[0]);
        // Within the paint watch's floor, as in the lock phase: later the watch reports this undrawn window dark by itself.
        check(pumpUntil([&] { return holdsHidden(stub, a, mark); }, kPaintWatchFloorMs), "the screen of a display asleep is reported hidden");
        told(true, false, "one that goes to sleep is reported asleep, the other awake");
        emit g_dpms->modeChanged(Mode::Off, screens[1]);
        if (told(true, true, "both are reported asleep")) {
            emit app.screenRemoved(screens[1]);
            pumpFor(kTurnMs);
            stub.sleepReports.clear();
            mark = stub.mark();
            // Until the new daemon has the hidden screen too: that late report would else show the screen for the wake below.
            if (!wallpaperx::testing::restartDaemonName(bus) || !pumpUntil([&] { return holdsHidden(stub, a, mark); }, kArrivalLimitMs)) {
                notVerified(kGoals, "the stub could not retake the bus name, or was not told of the hidden screen again");
            } else {
                pumpFor(kTurnMs);
                told(true, true, "a display that left in its sleep is still reported asleep to a new daemon");
            }
        }
        mark = stub.mark();
        emit g_dpms->modeChanged(Mode::On, screens[0]);
        emit g_dpms->modeChanged(Mode::On, screens[1]);
        told(false, false, "displays that wake are reported awake");
        check(pumpUntil([&] { return holdsVisible(stub, a, mark); }, kArrivalLimitMs), "the screen of a display that wakes is shown again");
    }
#else
    notVerified(kGoals, "the plugin was built without libkscreen");
#endif
    const bool failed = wallpaperx::testing::reportCheckFailures();
    if (wallpaperx::testing::reportHarnessFaults("in this test file, not in the plugin") || failed) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}

// GOAL: P4.397 -- the lock screen's process never reports a fullscreen window: it draws above every window.
// WHY-THIS-SHAPE: the item decides by its program's name, so this binary runs again as a copy under that name;
//       a symbolic link would still read as the test's own. It must be seen to report at all, or the silence
//       would be an item that sends nothing.
// CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again), entry
//       item_window_report_locker, in FullscreenReports::report() (backend/kde/wallpaperx_item.cpp):
//       `!inScreenLocker() &&` dropped -> "and never says that one is" red; returning at once in the lock
//       screen's process -> "the lock screen's item reports whether ..." red.
int lockerRun(int argc, char** argv) {
    if (const std::optional<int> refused = wallpaperx::testing::refuseOffPrivateTestBus()) return *refused;
    const QString kName = QStringLiteral("kscreenlocker_greet");
    if (!phaseSelected("locker")) return wallpaperx::testing::reportNotVerifiedOrPassed();
    QGuiApplication app(argc, argv);
    if (QFileInfo(QCoreApplication::applicationFilePath()).fileName() != kName) {
        QTemporaryDir dir;
        const QString copy = dir.path() + QLatin1Char('/') + kName;
        QProcess child;
        child.setProcessChannelMode(QProcess::ForwardedChannels);
        if (dir.isValid() && QFile::copy(QCoreApplication::applicationFilePath(), copy)) child.start(copy, {QStringLiteral("locker")});
        if (!child.waitForStarted(5000)) {
            wallpaperx::testing::harnessFailure("this test could not be run under the lock screen's name");
        } else if (!child.waitForFinished(60000)) {
            child.kill();
            child.waitForFinished(5000);
            wallpaperx::testing::harnessFailure("the run under the lock screen's name did not end in 60 s");
        } else if (child.exitStatus() != QProcess::NormalExit || child.exitCode() != 0) {
            return child.exitStatus() == QProcess::NormalExit ? child.exitCode() : 1;
        }
        if (wallpaperx::testing::reportHarnessFaults("in this test file, not in the plugin")) return 1;
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    QDBusConnection bus = wallpaperx::testing::stubConnection();
    ReportStub stub;
    stub.knowsFullscreen = true;
    if (!wallpaperx::testing::claimDaemonName(bus, stub)) {
        notVerified("the locker phase", "no session bus this run could own io.wallpaperx.Daemon on");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    QQmlEngine engine;
    engine.addImportPath(QString::fromUtf8(WALLPAPERX_QML_MODULE_PATH));
    QQuickWindow window;
    window.setGeometry(0, 0, 400, 300);
    window.show();
    Harness harness(engine, window, stub);
    const QString out = QStringLiteral("DP-LOCKER");
    Scene scene = harness.settled(out);
    if (ready(scene, "the locker phase")) {
        scene.renderer->setProperty("desktopCovered", true);
        pumpFor(kTurnMs * 2);
        const std::vector<ReportStub::Call> calls = stub.calls(kFullscreen, out);
        const bool yes = std::any_of(calls.begin(), calls.end(), [](const ReportStub::Call& call) { return call.args.value(1).toBool(); });
        check(!calls.empty(), "the lock screen's item reports whether a fullscreen window is there");
        check(!yes, "and never says that one is");
        std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(calls).c_str());
    }
    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}

int main(int argc, char** argv) {
    wallpaperx::testing::g_testName = "item_window_report_test";
    if (argc > 1 && std::strcmp(argv[1], "no-bus") == 0) return noBusRun(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "locker") == 0) return lockerRun(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "displays") == 0) return displaysRun(argc, argv);
    // X.34: nothing owned or sent off the private bus.
    if (const std::optional<int> refused = wallpaperx::testing::refuseOffPrivateTestBus()) return *refused;
    // Two screens, for the shell-focus phase; every other phase stays on the first.
    QTemporaryDir screensDir;
    useTwoScreens(screensDir);
    QGuiApplication app(argc, argv);

    QDBusConnection bus = wallpaperx::testing::stubConnection();
    ReportStub stub;
    if (!wallpaperx::testing::claimDaemonName(bus, stub)) {
        notVerified("every goal in this file", "no session bus this run could own io.wallpaperx.Daemon on: " +
                                                   bus.lastError().message().toStdString());
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    QDBusConnection lockerBus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("wallpaperx-locker-stub"));
    LockerStub locker;
    const QString lockerName = QStringLiteral("org.freedesktop.ScreenSaver");
    const bool lockerUp = lockerBus.isConnected() && lockerBus.registerService(lockerName) &&
                          lockerBus.registerVirtualObject(QStringLiteral("/ScreenSaver"), &locker);
    // Whether the locker holds its name now: the lock phase gives it up and takes it back.
    bool lockerOwned = lockerUp;
    // Read before any item exists, so the lock watch's first GetActive gets this answer.
    const bool lockStart = phaseSelected("lock-start");
    if (lockStart) locker.active = true;

    QQmlEngine engine;
    engine.addImportPath(QString::fromUtf8(WALLPAPERX_QML_MODULE_PATH));
    QQuickWindow window;
    window.setGeometry(0, 0, 400, 300);
    window.show();
    Harness harness(engine, window, stub);

    if (lockStart) {
        const QString out = QStringLiteral("DP-LOCKSTART");
        Scene scene = harness.settled(out);
        if (!lockerUp) {
            notVerified("the lock-start phase", "the stand-in locker could not take org.freedesktop.ScreenSaver");
        } else if (ready(scene, "the lock-start phase")) {
            // GOAL: S15.978 -- an item whose process starts while the session is locked (GetActive answers
            //       true, no ActiveChanged ever sent) reports its screen hidden, and the locker's
            //       ActiveChanged(false) then shows it.
            // WHY-THIS-SHAPE: the phase runs first and the locker's answer is set before any item exists,
            //       because the watch is process-wide and asks once when the first item makes it. Graded on
            //       what the stub holds, not on the first report: setOutput reports at once, before the
            //       asynchronous answer can arrive (printed below).
            // CONTROL: via control_batch.sh 2026-10-27, `ask();` deleted from ScreenLockWatch's constructor
            //       (backend/kde/wallpaperx_item.cpp) -> "FAIL: an item started while the session is locked
            //       reports its screen hidden". Reverted.
            const bool hidden = pumpUntil([&] { return holdsHidden(stub, out, 0); }, kArrivalLimitMs);
            check(hidden, "an item started while the session is locked reports its screen hidden");
            const std::size_t mark = stub.mark();
            locker.active = false;
            sendActiveChanged(lockerBus, false);
            check(pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs),
                  "and the locker's ActiveChanged(false) shows it");
            std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out)).c_str());
        }
        locker.active = false;
        if (lockerUp) sendActiveChanged(lockerBus, false);
        pumpFor(kTurnMs);
    }

    if (phaseSelected("argument-order")) {
        const QString out = QStringLiteral("DP-ORDER");
        Scene scene = harness.settled(out);
        if (ready(scene, "the argument-order phase")) {
            // GOAL: a window focused on this screen is reported as SetOutputFocusState(name, "window",
            //       false), and one maximized as (name, "none", true): the daemon reads the fields by position.
            // WHY-THIS-SHAPE: one fact at a time, so a swapped pair cannot pass by symmetry.
            // CONTROL: report.windows.focused and report.windows.maximized swapped in
            //       WallpaperXItem::sendWindowReport's SetOutputFocusState arguments
            //       (backend/kde/wallpaperx_item.cpp) -> both lines red. Re-run 2026-10-11 through
            //       control_batch.sh, --phase '^argument-order$'; the other controls in this file were observed
            //       2026-10-01 or later, phase by phase, and reverted.
            std::size_t mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            const bool sent = pumpUntil([&] { return !stub.calls(kFocus, out, mark).empty(); }, kArrivalLimitMs);
            const bool rightOrder = sent && focusArgsAre(stub.calls(kFocus, out, mark).front(), true, false);
            check(rightOrder, "a focused window is reported as SetOutputFocusState(name, \"window\", false)");
            if (!rightOrder) std::fprintf(stderr, "  saw %s\n", ReportStub::describe(stub.calls(kFocus, out, mark)).c_str());

            scene.renderer->setProperty("windowFocused", false);
            pumpFor(kTurnMs);
            mark = stub.mark();
            scene.renderer->setProperty("windowMaximized", true);
            const bool sentMax = pumpUntil([&] { return !stub.calls(kFocus, out, mark).empty(); }, kArrivalLimitMs);
            check(sentMax && focusArgsAre(stub.calls(kFocus, out, mark).front(), false, true),
                  "a maximized window is reported as SetOutputFocusState(name, \"none\", true)");
        }
    }

    if (phaseSelected("one-call")) {
        const QString out = QStringLiteral("DP-BURST");
        Scene scene = harness.settled(out);
        if (ready(scene, "the one-call phase")) {
            // GOAL: both facts changing in one turn of the event loop -- what one QML update does when
            //       a window is focused and maximized together -- cost the daemon one call, carrying both.
            // WHY-THIS-SHAPE: the two properties are set without returning to the event loop, so no
            //       timer can fire between them on any machine and "exactly one" is not a claim about
            //       scheduling.
            // CONTROL: `m_windowReportTimer.start(0);` replaced by `reportWindows();` in all three setters
            //       (backend/kde/wallpaperx_item.cpp) -> this line red. Re-run 2026-10-11, --phase '^one-call$'.
            // COVERAGE-ASSERT: the one call must have arrived; zero calls fails as surely as two.
            const std::size_t mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            scene.renderer->setProperty("windowMaximized", true);
            pumpFor(kTurnMs);
            const std::vector<ReportStub::Call> calls = stub.calls(kFocus, out, mark);
            check(calls.size() == 1 && focusArgsAre(calls.front(), true, true),
                  "two facts changed in one turn are one SetOutputFocusState carrying both");
            if (calls.size() != 1) std::fprintf(stderr, "  saw %s\n", ReportStub::describe(calls).c_str());
        }
    }

    if (phaseSelected("unchanged")) {
        const QString out = QStringLiteral("DP-SAME");
        Scene scene = harness.settled(out);
        if (ready(scene, "the unchanged phase")) {
            // GOAL: a state equal to the last one the daemon accepted is not sent again: a window
            //       focused and unfocused inside one update costs nothing.
            // WHY-THIS-SHAPE: a real change and its undo in one turn, so the report timer fires on a
            //       state that matches the accepted one; with nothing changed at all the setters'
            //       own equality test would send nothing whatever the item remembered.
            // CONTROL: `|| m_windowsReported == report` removed from reportWindows's early return ->
            //       the first line red.
            // COVERAGE-ASSERT: the same item then reports a real change, so a silence here is not an
            //       item that has stopped reporting.
            std::size_t mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            scene.renderer->setProperty("windowFocused", false);
            pumpFor(kTurnMs);
            check(stub.calls(kFocus, out, mark).empty(),
                  "a state equal to the last one accepted is not sent again");
            if (!stub.calls(kFocus, out, mark).empty()) {
                std::fprintf(stderr, "  saw %s\n", ReportStub::describe(stub.calls(kFocus, out, mark)).c_str());
            }
            mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            check(pumpUntil([&] { return !stub.calls(kFocus, out, mark).empty(); }, kArrivalLimitMs),
                  "and the same item still reports a real change");
        }
    }

    if (phaseSelected("daemon-restart")) {
        const QString out = QStringLiteral("DP-RESTART");
        Scene scene = harness.settled(out);
        if (ready(scene, "the daemon-restart phase")) {
            // GOAL: a daemon that takes the bus name over is told the current window state, though it
            //       has not changed: a restarted daemon starts with no report and would play a video
            //       under a maximized window.
            // WHY-THIS-SHAPE: the stub gives the name up and takes it back, a real NameOwnerChanged
            //       pair on the bus the item watches. The size report succeeds here, so either the
            //       direct send at the arrival or the size report's success can satisfy this line;
            //       the direct send alone is graded in restart-size-refused.
            // CONTROL: `m_windowsReported.reset();` deleted from the DaemonWatch::replaced handler in
            //       WallpaperXItem::connectToDaemon (backend/kde/wallpaperx_item.cpp) -> this line red:
            //       both paths then see the state as already sent. Re-run 2026-10-05 via control_batch.sh,
            //       --phase '^daemon-restart$'. Reverted.
            std::size_t mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            const bool accepted = pumpUntil([&] { return !stub.calls(kFocus, out, mark).empty(); }, kArrivalLimitMs);
            mark = stub.mark();
            if (!accepted || !wallpaperx::testing::restartDaemonName(bus)) {
                notVerified("the daemon-restart phase", "the first report never arrived, or the stub could not give "
                                                        "up and retake the bus name");
            } else {
                const bool again = pumpUntil([&] { return !stub.calls(kFocus, out, mark).empty(); }, kArrivalLimitMs);
                check(again && focusArgsAre(stub.calls(kFocus, out, mark).front(), true, false),
                      "a new daemon owner is told the unchanged window state");
            }
        }
    }

    if (phaseSelected("immediate")) {
        // GOAL: setting `output` on an item on the screen sends SetOutputVisible(name, true) and
        //       SetOutputFocusState(name, ...) before the size report, which waits to settle: a video stays
        //       stopped until the daemon hears its screen is visible. Properties set while `output`
        //       was empty are what that first SetOutputFocusState carries.
        // WHY-THIS-SHAPE: graded by order against SetOutputSize, not by a time bound: the size report
        //       cannot leave before its settle, so "before it" holds on any machine and an upper bound
        //       on the arrival time would grade the scheduler.
        // CONTROL: the `reportVisible();` and `reportWindows();` calls deleted from
        //       WallpaperXItem::setOutput, the `restartWindowRetry();` between them kept -> the two
        //       order checks and the rename check red. The "carries the state" check is controlled by
        //       deleting the reportWindows() call in setOutput AND in reportSize's success branch --
        //       either alone leaves the report going out.
        const QString out = QStringLiteral("DP-LATE");
        Scene scene = harness.make(out);
        if (ready(scene, "the immediate phase")) {
            const std::size_t mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            scene.renderer->setProperty("windowMaximized", true);
            pumpFor(kTurnMs);
            // GOAL: an item with no screen name sends no window report. The daemon has nowhere to file
            //       it, and an empty name is one it refuses as invalid.
            // CONTROL: `m_output.isEmpty() ||` removed from reportWindows's early return -> this line red.
            check(stub.calls(kFocus, QString(), mark).empty(), "an item with no screen name sends no window report");

            scene.renderer->setProperty("output", out);
            const bool sized = pumpUntil([&] { return !stub.calls(kSize, out, mark).empty(); }, kArrivalLimitMs);
            pumpFor(kTurnMs);
            const std::vector<ReportStub::Call> calls = stub.callsFor(out, mark);
            int sizeAt = -1, visibleAt = -1, focusAt = -1;
            for (int i = 0; i < static_cast<int>(calls.size()); ++i) {
                if (sizeAt < 0 && calls[static_cast<size_t>(i)].method == kSize) sizeAt = i;
                if (visibleAt < 0 && calls[static_cast<size_t>(i)].method == kVisible) visibleAt = i;
                if (focusAt < 0 && calls[static_cast<size_t>(i)].method == kFocus) focusAt = i;
            }
            if (!sized) {
                notVerified("the immediate phase's order", "no size report arrived to order the others against");
            } else {
                check(visibleAt >= 0 && visibleAt < sizeAt && calls[static_cast<size_t>(visibleAt)].args.value(1).toBool(),
                      "setting the screen name sends SetOutputVisible(name, true) before the size report");
                check(focusAt >= 0 && focusAt < sizeAt, "and SetOutputFocusState before the size report");
            }
            check(focusAt >= 0 && focusArgsAre(calls[static_cast<size_t>(focusAt)], true, true),
                  "the window state set before the screen had a name is reported once it has one");
            std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(calls).c_str());

            // GOAL: renaming a shown screen sends both reports under the new name at once, as the
            //       first name did.
            // CONTROL: the same deletion from setOutput -> this line red too.
            const QString renamed = QStringLiteral("DP-LATE-RENAMED");
            const std::size_t renameMark = stub.mark();
            scene.renderer->setProperty("output", renamed);
            const bool renamedSized =
                pumpUntil([&] { return !stub.calls(kSize, renamed, renameMark).empty(); }, kArrivalLimitMs);
            const std::vector<ReportStub::Call> after = stub.callsFor(renamed, renameMark);
            bool focusFirst = false;
            for (const ReportStub::Call& call : after) {
                if (call.method == kSize) break;
                if (call.method == kFocus && focusArgsAre(call, true, true)) focusFirst = true;
            }
            check(renamedSized && focusFirst, "a renamed screen's window state is sent under the new name before its size");
        }
    }

    if (phaseSelected("immediate-refusal")) {
        // GOAL: an immediate report the daemon refuses as UnknownOutput -- the name not bound yet -- is
        //       sent again once the size report succeeds, with nothing having changed. The size
        //       report's success is the only signal that the daemon now knows the name.
        // CONTROL: `reportVisible();` deleted from reportSize's success branch -> the visibility line
        //       red; `reportWindows();` deleted from the same branch -> the focus line red.
        const QString out = QStringLiteral("DP-EARLY");
        stub.refuseNext(kVisible, out, kUnknownOutput);
        stub.refuseNext(kFocus, out, kUnknownOutput);
        Scene scene = harness.make(out);
        if (ready(scene, "the immediate-refusal phase")) {
            const std::size_t mark = stub.mark();
            scene.renderer->setProperty("output", out);
            const bool resent = pumpUntil(
                [&] { return stub.calls(kVisible, out, mark).size() >= 2 && stub.calls(kFocus, out, mark).size() >= 2; },
                kArrivalLimitMs);
            const std::vector<ReportStub::Call> calls = stub.callsFor(out, mark);
            const auto resentAfterSize = [&](const QString& method) {
                bool refused = false, sized = false;
                for (const ReportStub::Call& call : calls) {
                    if (call.method == method && !call.error.isEmpty()) refused = true;
                    if (refused && call.method == kSize && call.error.isEmpty()) sized = true;
                    if (sized && call.method == method && call.error.isEmpty()) return true;
                }
                return false;
            };
            check(resentAfterSize(kVisible), "a visibility report refused as UnknownOutput is sent again after the size is accepted");
            check(resentAfterSize(kFocus), "a window report refused as UnknownOutput is sent again after the size is accepted");
            if (!resent) std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(calls).c_str());
        }
    }

    // A report refused as UnknownOutput after the screen was known -- the daemon lost the name -- waits
    // for the ConfigChanged naming the screen sends, then goes again behind the size report.
    // `refused` stages the refusal; `method` is what it refused.
    const auto unknownOutputWaitsForNotice = [&](const char* phase, const QString& out, const QString& method,
                                                 const std::function<void(const Scene&)>& refused) {
        Scene scene = harness.settled(out);
        if (!ready(scene, phase)) return;
        StderrCapture capture;
        stub.refuseNext(method, out, kUnknownOutput);
        const std::size_t mark = stub.mark();
        refused(scene);
        const bool sent = pumpUntil([&] { return !stub.calls(method, out, mark).empty(); }, kArrivalLimitMs);
        pumpFor(kQuietSpanMs);
        const std::vector<ReportStub::Call> quiet = stub.callsFor(out, mark);
        if (!sent || quiet.front().method != method || quiet.front().error != kUnknownOutput) {
            notVerified(phase, "the staged report was never sent and refused as UnknownOutput (" +
                                   ReportStub::describe(quiet) + ")");
            return;
        }
        const std::string name = method.toStdString();
        check(quiet.size() == 1, (name + " refused as UnknownOutput sends nothing more without a ConfigChanged").c_str());
        const std::size_t noticeMark = stub.mark();
        if (!wallpaperx::testing::announceConfigChanged(bus)) {
            notVerified(phase, "the stub could not send ConfigChanged");
            return;
        }
        pumpUntil(
            [&] {
                const std::vector<ReportStub::Call> calls = stub.calls(method, out, noticeMark);
                return !calls.empty() && calls.back().error.isEmpty();
            },
            kArrivalLimitMs);
        pumpFor(kTurnMs);
        const QString logged = capture.text();
        const std::vector<ReportStub::Call> after = stub.callsFor(out, noticeMark);
        // The size first, accepted, then the refused report, accepted.
        bool sized = false, again = false;
        for (const ReportStub::Call& call : after) {
            if (call.method == kSize && call.error.isEmpty()) sized = true;
            if (sized && call.method == method && call.error.isEmpty()) again = true;
        }
        check(sized && again, (name + " refused as UnknownOutput goes again at ConfigChanged, after the size").c_str());
        checkNotLogged(capture, logged, phase, "and the refusal is not logged");
        std::fprintf(stderr, "  %s: %s | after the notice: %s\n", qPrintable(out), ReportStub::describe(quiet).c_str(),
                     ReportStub::describe(after).c_str());
    };

    if (phaseSelected("unknown-output-notice")) {
        // GOAL: S15.190 -- a window report refused as UnknownOutput after the screen was known sends
        //       nothing more -- neither the report nor the size -- over a 6 s span, and at the daemon's
        //       next ConfigChanged sends the size and then the window report, both accepted; nothing is
        //       logged.
        // WHY-THIS-SHAPE: refused once the size report has already succeeded, because a refusal of the
        //       immediate report is cured by the size report's first success anyway. Ordered on the
        //       stub's record, not timed: the size's success is what re-sends the report, so "size,
        //       then report" is the property and any gap is the scheduler's.
        // CONTROL: `if (!m_sizeReportTimer.isActive()) m_sizeReportTimer.start(kRefusedRetryMs);` put
        //       back after `forgetSizeReport();` in reportWindows's UnknownOutput branch
        //       (backend/kde/wallpaperx_item.cpp) -> "sends nothing more without a ConfigChanged" red, and the
        //       "goes again" line with it (the size went before the notice). Re-run 2026-12-13.
        // CONTROL: `forgetSizeReport();` deleted from the same branch -> "goes again at
        //       ConfigChanged, after the size" red. Re-run 2026-12-13.
        unknownOutputWaitsForNotice("the unknown-output-notice phase", QStringLiteral("DP-LOST"), kFocus,
                                    [](const Scene& scene) { scene.renderer->setProperty("windowFocused", true); });
    }

    if (phaseSelected("visible-unknown-notice")) {
        // GOAL: S15.388 -- the same for a visibility report: hidden, refused as UnknownOutput, it sends
        //       nothing more until ConfigChanged, then the size and the visibility report, both accepted.
        // WHY-THIS-SHAPE: as the phase above; hidden through the scene's root, which is the change
        //       that sends visibility.
        // CONTROL: `forgetSizeReport();` deleted from reportVisible's UnknownOutput branch
        //       (backend/kde/wallpaperx_item.cpp) -> "SetOutputVisible refused as UnknownOutput goes again
        //       at ConfigChanged, after the size" red. Re-run 2026-12-13.
        unknownOutputWaitsForNotice("the visible-unknown-notice phase", QStringLiteral("DP-LOST-VISIBLE"), kVisible,
                                    [](const Scene& scene) { scene.rootItem()->setVisible(false); });
    }

    if (phaseSelected("silent-refusals")) {
        // GOAL: a window report a daemon older than both focus methods refuses (UnknownMethod, then
        //       UnknownMethod again for SetOutputFocus) is not logged and neither is sent again; one
        //       sent while no daemon is on the bus (ServiceUnknown) is not
        //       logged, and the daemon that arrives next is told the state. This follows every focus
        //       change, so a log line or a retry here repeats for the life of the session.
        // WHY-THIS-SHAPE: the older daemon starts refusing only once the scene has settled with its
        //       reports accepted, so the refusal under test is the first of a run: refused from the
        //       start, the reports at setOutput already make a run whose backed-off retry falls after
        //       the span read here. "Not sent again" is read over three retry intervals. The
        //       no-daemon half claims no "not retried": a retry with no daemon never reaches the stub,
        //       and the next owner's re-report replaces it, so nothing here could see one.
        // CONTROL: in sendWindowReport's reply handler (backend/kde/wallpaperx_item.cpp), via
        //       control_batch.sh, re-run 2026-10-11, --phase '^silent-refusals$', each reverted. The early
        //       `return` for `Refusal::Absent || ... UnknownMethod` deleted -> both log lines red. UnknownMethod
        //       dropped from that return and from classifyRefusal's Permanent test, so it is retried -> "is not
        //       sent again, in either method" red, and the older daemon's log line with it.
        // COVERAGE-ASSERT: the one report must have arrived and been refused with UnknownMethod, so
        //       a staging that did not take cannot pass the silence.
        const QString old = QStringLiteral("DP-OLD-DAEMON");
        const QString unknownMethod = kUnknownMethod;
        Scene oldScene = harness.settled(old);
        const QString gone = QStringLiteral("DP-NO-DAEMON");
        Scene goneScene = harness.settled(gone);
        if (ready(oldScene, "the silent-refusals phase") && ready(goneScene, "the silent-refusals phase")) {
            stub.refuseAlways(kFocus, old, unknownMethod);
            stub.refuseAlways(kLegacyFocus, old, unknownMethod);
            StderrCapture capture;
            const std::size_t mark = stub.mark();
            oldScene.renderer->setProperty("windowFocused", true);
            pumpFor(kQuietSpanMs);
            // Read, and stderr given back, before anything is checked: a FAIL line written while
            // captured would land in the file instead of the run's output.
            const QString oldLog = capture.text();
            const std::vector<ReportStub::Call> oldCalls = stub.calls(kFocus, old, mark);
            const std::vector<ReportStub::Call> legacyCalls = stub.calls(kLegacyFocus, old, mark);
            check(!oldCalls.empty() && oldCalls.front().error == unknownMethod && !legacyCalls.empty() &&
                      legacyCalls.front().error == unknownMethod,
                  "the older daemon's refusal was staged: both reports arrived and were refused as UnknownMethod");
            check(oldCalls.size() == 1 && legacyCalls.size() == 1,
                  "a window report an older daemon does not know is not sent again, in either method");
            if (oldCalls.size() != 1 || legacyCalls.size() != 1) {
                std::fprintf(stderr, "  %s: %s\n", qPrintable(old), ReportStub::describe(stub.callsFor(old, mark)).c_str());
            }
            checkNotLogged(capture, oldLog, "the silent-refusals phase's older-daemon log clause",
                           "and an older daemon's refusal is not logged");

            // The no-daemon half destroys the older-daemon scene first: the restart that ends it would
            // otherwise send that scene's report into the span being read.
            oldScene.root.reset();
            StderrCapture goneCapture;
            const bool unregistered = bus.unregisterService(QString::fromUtf8(kService));
            pumpFor(kTurnMs);
            goneScene.renderer->setProperty("windowFocused", true);
            pumpFor(kTurnMs * 3);
            const QString goneLog = goneCapture.text();
            const std::size_t back = stub.mark();
            const bool reregistered = bus.registerService(QString::fromUtf8(kService));
            if (!unregistered || !reregistered) {
                notVerified("the no-daemon half of the silent-refusals phase", "the stub could not give up and retake the name");
            } else {
                checkNotLogged(goneCapture, goneLog, "the silent-refusals phase's no-daemon log clause",
                               "a window report sent while no daemon is on the bus is not logged");
                // And the state reaches the next daemon, so silence lost nothing.
                const bool reported = pumpUntil([&] { return !stub.calls(kFocus, gone, back).empty(); }, kArrivalLimitMs);
                check(reported && focusArgsAre(stub.calls(kFocus, gone, back).front(), true, false),
                      "and the daemon that arrives next is told that state");
            }
        }
    }

    if (phaseSelected("stale-refusal")) {
        const QString out = QStringLiteral("DP-STALE");
        Scene scene = harness.settled(out);
        if (ready(scene, "the stale-refusal phase")) {
            // GOAL: a refusal that arrives for a report a newer one has already replaced changes
            //       nothing: the newer report, accepted, stands; nothing is logged or sent again.
            // WHY-THIS-SHAPE: the stub holds the first report's answer until the second has been
            //       accepted, which is the only way to put the two answers in that order on any
            //       machine. The refusal is RenderFailed, one the item retries, so a wrongly honoured
            //       refusal is visible as a resend as well as a log line.
            // CONTROL: `if (m_windowsReported != report) return;` deleted from sendWindowReport's reply
            //       handler (backend/kde/wallpaperx_item.cpp) -> both lines red. Re-run 2026-10-11, --phase
            //       '^stale-refusal$'.
            stub.holdNext(kFocus);
            const std::size_t mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            const bool held = pumpUntil([&] { return stub.isHolding(); }, kArrivalLimitMs);
            scene.renderer->setProperty("windowMaximized", true);
            const bool newer = pumpUntil([&] { return stub.calls(kFocus, out, mark).size() >= 2; }, kArrivalLimitMs);
            if (!held || !newer) {
                notVerified("the stale-refusal phase", "the first report was not held, or the second never arrived");
                stub.releaseHeld(QString());
            } else {
                StderrCapture capture;
                const std::size_t afterBoth = stub.mark();
                stub.releaseHeld(kRenderFailed);
                pumpFor(kQuietSpanMs / 2);
                const QString logged = capture.text();
                check(stub.calls(kFocus, out, afterBoth).empty(),
                      "a refusal of a report already replaced sends nothing again");
                checkNotLogged(capture, logged, "the stale-refusal phase's log clause", "and is not logged");
                std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, mark)).c_str());
            }
        }
    }

    if (phaseSelected("off-screen")) {
        const QString out = QStringLiteral("DP-HIDDEN");
        Scene scene = harness.settled(out);
        if (ready(scene, "the off-screen phase")) {
            // GOAL: an item off the screen sends no window report, whatever its properties do, and
            //       sends the state it has when it comes back. Plasma keeps a hidden copy of the
            //       plugin per activity under the same screen name, and a hidden copy's report would
            //       stand for the screen the user is looking at.
            // WHY-THIS-SHAPE: hidden through its parent, as Plasma hides a containment. The silence is
            //       read over a span many times the item's zero-delay report timer.
            // CONTROL: `!m_onScreen ||` removed from reportWindows's early return -> both lines red (the
            //       hidden item's report is then the last one, so showing it sends nothing new).
            //       `reportWindows();` deleted from updateOnScreen's on-screen branch -> the second red.
            scene.rootItem()->setVisible(false);
            pumpFor(kTurnMs);
            const std::size_t mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            pumpFor(kTurnMs * 2);
            check(stub.calls(kFocus, out, mark).empty(), "an item off the screen sends no window report");
            const std::size_t shown = stub.mark();
            scene.rootItem()->setVisible(true);
            const bool reported = pumpUntil([&] { return !stub.calls(kFocus, out, shown).empty(); }, kArrivalLimitMs);
            check(reported && focusArgsAre(stub.calls(kFocus, out, shown).front(), true, false),
                  "and coming back on the screen sends the state it has");
            std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, mark)).c_str());
        }
    }

    if (phaseSelected("back-on-screen")) {
        const QString out = QStringLiteral("DP-RETURN");
        Scene scene = harness.settled(out);
        if (ready(scene, "the back-on-screen phase")) {
            // GOAL: an item coming back on the screen sends its window state even when that state is
            //       unchanged since it last reported: while it was off the screen another copy for
            //       the same name may have reported over it.
            // WHY-THIS-SHAPE: nothing changes while hidden, unlike the off-screen phase, whose change
            //       makes the re-send happen whatever the item remembered. The state is a focused
            //       window, not the default, so the report counted is this one.
            // CONTROL: `m_windowsReported.reset();` deleted from updateOnScreen's off-screen branch
            //       (backend/kde/wallpaperx_item.cpp) -> this line red.
            if (!focusAccepted(stub, scene, out)) {
                notVerified("the back-on-screen phase", "the focused state was never accepted before hiding");
            } else {
                scene.rootItem()->setVisible(false);
                pumpFor(kTurnMs);
                const std::size_t shown = stub.mark();
                scene.rootItem()->setVisible(true);
                pumpUntil([&] { return !stub.calls(kFocus, out, shown).empty(); }, kArrivalLimitMs);
                pumpFor(kTurnMs);
                const std::vector<ReportStub::Call> calls = stub.calls(kFocus, out, shown);
                check(calls.size() == 1 && focusArgsAre(calls.front(), true, false),
                      "coming back on the screen sends the unchanged window state, once");
                std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(calls).c_str());
            }
        }
    }

    if (phaseSelected("monitor-change")) {
        const QString out = QStringLiteral("DP-REBOUND");
        Scene scene = harness.settled(out);
        if (ready(scene, "the monitor-change phase")) {
            // GOAL: after a new monitor id, the daemon holds SetOutputVisible(name, true) and the
            //       unchanged window state again. The app rebinds the name before the plugin hears the
            //       new id, and the rebinding erases both, so a maximized window would otherwise play
            //       the video.
            // WHY-THIS-SHAPE: graded on what the daemon ends up holding from the calls after the
            //       change, read once the size report has arrived, not on order against the size
            //       report: the daemon's erase happens before the plugin learns the id, so a report
            //       sent at the change is as good as one sent after the size. The state is a focused
            //       window, so the report counted cannot be a default the daemon assumes anyway.
            // CONTROL: in WallpaperXItem::setMonitorId (backend/kde/wallpaperx_item.cpp),
            //       `m_windowsReported.reset();` deleted -> the window line red; `m_visibleReported.reset();`
            //       deleted -> the visibility line red: the direct send and the size report's success
            //       both see the value as already sent.
            if (!focusAccepted(stub, scene, out)) {
                notVerified("the monitor-change phase", "the focused state was never accepted before the change");
            } else {
                const std::size_t mark = stub.mark();
                scene.renderer->setProperty("monitorId", 1);
                const bool sized = pumpUntil([&] { return !stub.calls(kSize, out, mark).empty(); }, kArrivalLimitMs);
                pumpFor(kTurnMs);
                if (!sized) {
                    notVerified("the monitor-change phase", "no size report followed the change, so what the item "
                                                            "sends because of it may not all have arrived");
                } else {
                    check(holdsVisible(stub, out, mark), "after a new monitor id the daemon holds SetOutputVisible(name, true) again");
                    check(holdsFocus(stub, out, mark, true, false), "and the unchanged window state again");
                }
                std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, mark)).c_str());
            }
        }
    }

    if (phaseSelected("transient-backoff")) {
        const QString out = QStringLiteral("DP-BUSY");
        Scene scene = harness.settled(out);
        if (ready(scene, "the transient-backoff phase")) {
            // GOAL: a window report the daemon keeps refusing as RenderFailed is retried with waits that
            //       double (2 s, then 4 s), never through the size report, and the run is logged once.
            //       A refusal that does not clear otherwise costs a call, a size report and a log line
            //       every two seconds for the session.
            // WHY-THIS-SHAPE: the stub starts refusing once the scene has settled, so the run begins
            //       at a change and its first wait is the base one. The waits are lower bounds -- a
            //       timer never fires early -- so the doubling is read as "the second wait is at least
            //       two retry floors", which no fixed interval reaches.
            // CONTROL: in sendWindowReport's reply handler (backend/kde/wallpaperx_item.cpp), via
            //       control_batch.sh, re-run 2026-10-11, --phase '^transient-backoff$', each reverted. The line
            //       doubling `m_windowRetryMs` deleted -> the doubling line red, and the log-count line
            //       (the wait never leaves the base the log condition reads). `forgetSizeReport();`
            //       and a `m_sizeReportTimer.start(kRefusedRetryMs)` added to the `Refusal::Retried`
            //       branch (re-run 2026-12-13) -> the size line red, and the doubling line. The log condition made
            //       `if (true)` -> the log-count line alone.
            // COVERAGE-ASSERT: three refused calls must have arrived, so two waits were measured.
            stub.refuseAlways(kFocus, out, kRenderFailed);
            StderrCapture capture;
            const std::size_t mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            const bool three = pumpUntil([&] { return stub.calls(kFocus, out, mark).size() >= 3; }, kBackoffLimitMs);
            const QString logged = capture.text();
            const std::vector<ReportStub::Call> calls = stub.calls(kFocus, out, mark);
            const std::vector<ReportStub::Call> sizes = stub.calls(kSize, out, mark);
            check(three, "a window report refused as RenderFailed is retried while the refusal lasts");
            if (three) {
                const qint64 first = calls[1].atMs - calls[0].atMs;
                const qint64 second = calls[2].atMs - calls[1].atMs;
                check(first >= kRetryFloorMs && second >= 2 * kRetryFloorMs,
                      "each retry of a refusal that does not clear waits twice as long as the one before");
                std::fprintf(stderr, "  waits: %lld ms, then %lld ms\n", static_cast<long long>(first),
                             static_cast<long long>(second));
            }
            check(sizes.empty(), "and none of the retries goes through the size report");
            if (!capture.ok()) {
                notVerified("the transient-backoff phase's log clause", "stderr could not be captured");
            } else {
                const int lines = static_cast<int>(logged.count(kWindowRefusalLog));
                check(lines == 1, "and the run of refusals is logged once");
                if (lines != 1) std::fprintf(stderr, "  logged %d time(s)\n", lines);
            }
            std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, mark)).c_str());
        }
    }

    if (phaseSelected("refusal-kinds")) {
        // GOAL: S15.403 -- a window report refused for any reason but its arguments or an unknown method is resent
        //       after about 2 s and accepted -- LimitsExceeded, NoMemory, AccessDenied, Disconnected and an
        //       error name the plugin does not know among them -- while one refused as InvalidArgs is not
        //       resent. False if a busy or short-of-memory daemon leaves a screen wrongly paused or playing
        //       until the next window change, or if a refusal no resend can cure is resent forever.
        // WHY-THIS-SHAPE: one screen per error, all at once, each refused once (InvalidArgs always), so
        //       the resend is graded between the 1.8 s floor and kBaseWaitCeilingMs. "Not resent" is read
        //       over kQuietSpanMs, three retry intervals.
        // CONTROL: in classifyRefusal (backend/kde/wallpaperx_item.cpp), via control_run.sh 2026-10-08,
        //       --phase '^refusal-kinds$', each reverted. The default made `Refusal::Permanent` -> the five
        //       retried kinds' lines red, InvalidArgs green. InvalidArgs dropped from the Permanent test ->
        //       InvalidArgs's line alone.
        // COVERAGE-ASSERT: every report must have arrived and been refused with its staged error, or the
        //       phase is not verified.
        struct Kind {
            QString output;
            QString error;
            bool retried;
            Scene scene;
        };
        std::vector<Kind> kinds;
        kinds.push_back({QStringLiteral("DP-W-LIMITS"), QStringLiteral("org.freedesktop.DBus.Error.LimitsExceeded"), true, {}});
        kinds.push_back({QStringLiteral("DP-W-NOMEMORY"), QStringLiteral("org.freedesktop.DBus.Error.NoMemory"), true, {}});
        kinds.push_back({QStringLiteral("DP-W-ACCESS"), QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"), true, {}});
        kinds.push_back({QStringLiteral("DP-W-DISCONNECTED"), QStringLiteral("org.freedesktop.DBus.Error.Disconnected"), true, {}});
        kinds.push_back({QStringLiteral("DP-W-UNKNOWN-ERROR"), QStringLiteral("io.wallpaperx.Daemon.Error.SomethingNew"), true, {}});
        kinds.push_back({QStringLiteral("DP-W-INVALIDARGS"), kInvalidArgs, false, {}});
        bool built = true;
        for (Kind& k : kinds) {
            k.scene = harness.settled(k.output);
            built = built && k.scene.renderer != nullptr;
        }
        if (!built) {
            notVerified("the refusal-kinds phase", "a scene could not be built, or its first size report never arrived");
        } else {
            const std::size_t mark = stub.mark();
            for (Kind& k : kinds) {
                if (k.retried) {
                    stub.refuseNext(kFocus, k.output, k.error);
                } else {
                    stub.refuseAlways(kFocus, k.output, k.error);
                }
                k.scene.renderer->setProperty("windowFocused", true);
            }
            pumpFor(kQuietSpanMs);
            bool staged = true;
            for (const Kind& k : kinds) {
                const std::vector<ReportStub::Call> calls = stub.calls(kFocus, k.output, mark);
                staged = staged && !calls.empty() && calls.front().error == k.error;
            }
            if (!staged) {
                notVerified("the refusal-kinds phase", "not every report arrived and was refused with its staged error");
            } else {
                for (const Kind& k : kinds) {
                    const std::vector<ReportStub::Call> calls = stub.calls(kFocus, k.output, mark);
                    const std::string name = k.error.toStdString();
                    if (k.retried) {
                        const qint64 gap = calls.size() >= 2 ? calls[1].atMs - calls[0].atMs : -1;
                        check(calls.size() == 2 && calls[1].error.isEmpty() && focusArgsAre(calls[1], true, false) &&
                                  gap >= kRetryFloorMs && gap <= kBaseWaitCeilingMs,
                              ("a window report refused with " + name + " is resent after about 2 s and accepted").c_str());
                    } else {
                        check(calls.size() == 1, ("a window report refused with " + name + " is not resent").c_str());
                    }
                    std::fprintf(stderr, "  %s: %s\n", qPrintable(k.output), ReportStub::describe(calls).c_str());
                }
            }
        }
    }

    if (phaseSelected("retry-reset")) {
        const QString out = QStringLiteral("DP-STREAK");
        Scene scene = harness.settled(out);
        if (ready(scene, "the retry-reset phase")) {
            // GOAL: once a report is accepted, the next refusal is retried after the base wait again,
            //       not after the longer wait the previous run of refusals had reached.
            // WHY-THIS-SHAPE: two refusals then an acceptance leave a forgetful item at an 8 s wait, a
            //       correct one at 2 s; kBaseWaitCeilingMs sits between the two.
            // CONTROL: `m_windowRetryMs = kRefusedRetryMs;` deleted from sendWindowReport's success branch
            //       (backend/kde/wallpaperx_item.cpp) -> this line red. Re-run 2026-10-11, --phase '^retry-reset$'.
            stub.refuseNext(kFocus, out, kRenderFailed);
            stub.refuseNext(kFocus, out, kRenderFailed);
            std::size_t mark = stub.mark();
            scene.renderer->setProperty("windowFocused", true);
            const bool ended = pumpUntil([&] { return stub.calls(kFocus, out, mark).size() >= 3; }, kBackoffLimitMs);
            const std::vector<ReportStub::Call> streak = stub.calls(kFocus, out, mark);
            if (!ended || streak[0].error != kRenderFailed || streak[1].error != kRenderFailed ||
                !streak[2].error.isEmpty()) {
                notVerified("the retry-reset phase", "the run of two refusals never ended in an accepted report (" +
                                                         ReportStub::describe(streak) + ")");
            } else {
                stub.refuseNext(kFocus, out, kRenderFailed);
                mark = stub.mark();
                scene.renderer->setProperty("windowMaximized", true);
                const bool retried =
                    pumpUntil([&] { return stub.calls(kFocus, out, mark).size() >= 2; }, kRetryArrivalLimitMs);
                const std::vector<ReportStub::Call> calls = stub.calls(kFocus, out, mark);
                check(retried && calls[0].error == kRenderFailed && calls[1].error.isEmpty() &&
                          calls[1].atMs - calls[0].atMs < kBaseWaitCeilingMs,
                      "after an accepted report, the next refusal is retried after the base wait again");
                std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(calls).c_str());
            }
        }
    }

    // GOAL: a run of window-report refusals that begins in a new reporting context -- a new daemon
    //       owner, a new monitor id, the item back on the screen, a new screen name -- is retried
    //       after the base wait and logged, whatever wait the previous context's run had reached.
    //       Otherwise the new context's refusal waits up to a minute with nothing in the log.
    // WHY-THIS-SHAPE: two refusals before the change leave a pending retry at 4 s and the next wait
    //       at 8 s, so a carried-over pace is both slow (kBaseWaitCeilingMs) and silent (the item logs
    //       only a run's first refusal). The gap is read between the new context's refusal and its
    //       retry, both stub arrival times, so the change's own settle is not in it.
    // CONTROL: `restartWindowRetry();` deleted at each site in backend/kde/wallpaperx_item.cpp, one
    //       control per site with its phase -> for updateOnScreen's off-screen branch, that phase's
    //       wait line and log line red (retry about 8 s after the refusal); for the owner-change
    //       handler, setMonitorId and setOutput the log line alone, since each sends at once and the
    //       size report's success re-sends the refused state 0.25 s later whatever the timer holds.
    //       The wait line at the owner-change and setMonitorId sites is controlled by deleting
    //       `restartWindowRetry();` there together with `reportWindows();` in reportSize's success
    //       branch -> that phase's wait line red.
    const auto freshRun = [&](const char* phase, const char* site, const QString& out, const QString& target,
                              bool waitGraded, const std::function<bool(const Scene&)>& change) {
        Scene scene = harness.settled(out);
        if (!ready(scene, phase)) return;
        if (!backedOff(stub, scene, out)) {
            notVerified(phase, "the run of two RenderFailed refusals before the change was not staged (" +
                                   ReportStub::describe(stub.callsFor(out, 0)) + ")");
            return;
        }
        StderrCapture capture;
        stub.refuseNext(kFocus, target, kRenderFailed);
        const std::size_t mark = stub.mark();
        if (!change(scene)) {
            notVerified(phase, "the context change could not be made: the property was not set, or the stub "
                               "could not give up and retake the bus name");
            return;
        }
        const bool retried = pumpUntil([&] { return stub.calls(kFocus, target, mark).size() >= 2; }, kRetryArrivalLimitMs);
        const QString logged = capture.text();
        const std::vector<ReportStub::Call> calls = stub.calls(kFocus, target, mark);
        const bool refusedFirst = !calls.empty() && calls[0].error == kRenderFailed;
        if (waitGraded) {
            check(retried && refusedFirst && calls[1].error.isEmpty() && calls[1].atMs - calls[0].atMs < kBaseWaitCeilingMs,
                  ("after " + std::string(site) + ", a new refusal is retried after the base wait").c_str());
        }
        if (!refusedFirst) {
            notVerified(phase, "the change sent no window report for the stub to refuse");
        } else if (!capture.ok()) {
            notVerified(phase, "stderr could not be captured, so whether the item logged is unknown");
        } else {
            check(logged.contains(kWindowRefusalLog), ("and after " + std::string(site) + ", that refusal is logged").c_str());
        }
        std::fprintf(stderr, "  %s: %s\n", qPrintable(target), ReportStub::describe(stub.callsFor(target, mark)).c_str());
    };

    if (phaseSelected("fresh-run-restart")) {
        freshRun("the fresh-run-restart phase", "a daemon restart", QStringLiteral("DP-FRESH-OWNER"),
                 QStringLiteral("DP-FRESH-OWNER"), true,
                 [&](const Scene&) { return wallpaperx::testing::restartDaemonName(bus); });
    }

    if (phaseSelected("fresh-run-monitor")) {
        freshRun("the fresh-run-monitor phase", "a new monitor id", QStringLiteral("DP-FRESH-MONITOR"),
                 QStringLiteral("DP-FRESH-MONITOR"), true,
                 [](const Scene& scene) { return scene.renderer->setProperty("monitorId", 1); });
    }

    if (phaseSelected("fresh-run-screen")) {
        freshRun("the fresh-run-screen phase", "the item leaves the screen and comes back",
                 QStringLiteral("DP-FRESH-SHOWN"), QStringLiteral("DP-FRESH-SHOWN"), true, [](const Scene& scene) {
                     scene.rootItem()->setVisible(false);
                     pumpFor(kTurnMs);
                     scene.rootItem()->setVisible(true);
                     return true;
                 });
    }

    if (phaseSelected("fresh-run-output")) {
        // WHY-THIS-SHAPE: the wait is not graded for a new screen name: the size report's success
        //       re-sends the state about 0.25 s after the refusal whatever the retry timer holds, so
        //       an item that carried the old pace over is caught by its missing log line alone.
        // CONTROL: `restartWindowRetry();` deleted from WallpaperXItem::setOutput -> the log line
        //       red, and only it.
        freshRun("the fresh-run-output phase", "a new screen name", QStringLiteral("DP-FRESH-NAME"),
                 QStringLiteral("DP-FRESH-NAME-2"), false,
                 [](const Scene& scene) { return scene.renderer->setProperty("output", QStringLiteral("DP-FRESH-NAME-2")); });
    }

    if (phaseSelected("queued-report-rebind")) {
        const QString out = QStringLiteral("DP-QUEUED");
        Scene scene = harness.settled(out);
        if (ready(scene, "the queued-report-rebind phase")) {
            // GOAL: a window state changed in the same turn as a new monitor id is what the daemon
            //       ends up holding, with the size report succeeding: the change's queued report is
            //       stopped by setMonitorId, so something after the stop must send the current state.
            // WHY-THIS-SHAPE: the change queues the item's zero-delay report timer, and the new id
            //       is set before the event loop runs, so that timer is provably pending at the
            //       change on any machine. Graded on the state held after the change, not on order
            //       against the size report (see monitor-change). monitor-size-refused grades the same
            //       turn with the size report refused, where the direct send is the only path.
            // CONTROL: `reportWindows();` deleted from WallpaperXItem::setMonitorId and from
            //       reportSize's success branch (backend/kde/wallpaperx_item.cpp) -> this line red.
            //       Deleting `m_windowReportTimer.stop();` from restartWindowRetry no longer turns it
            //       red: the direct send reads the current state, so the timer left running finds it
            //       already sent and sends nothing.
            if (!focusAccepted(stub, scene, out)) {
                notVerified("the queued-report-rebind phase", "the focused state was never accepted before the change");
            } else {
                const std::size_t mark = stub.mark();
                scene.renderer->setProperty("windowMaximized", true);
                scene.renderer->setProperty("monitorId", 1);
                const bool sized = pumpUntil([&] { return !stub.calls(kSize, out, mark).empty(); }, kArrivalLimitMs);
                pumpFor(kTurnMs);
                if (!sized) {
                    notVerified("the queued-report-rebind phase", "no size report followed the change, so what the "
                                                                  "item sends because of it may not all have arrived");
                } else {
                    check(holdsFocus(stub, out, mark, true, true),
                          "a window state changed with the monitor id is what the daemon holds after the change");
                }
                std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, mark)).c_str());
            }
        }
    }

    if (phaseSelected("monitor-size-refused")) {
        const QString out = QStringLiteral("DP-MOVED-NOSIZE");
        Scene scene = harness.settled(out);
        if (ready(scene, "the monitor-size-refused phase")) {
            // GOAL: after a new monitor id whose size report is refused for good, the daemon holds
            //       SetOutputVisible(name, true) and the current window state, including a change made
            //       in the same turn as the new id. The size report has failures it never retries,
            //       and the rebinding has erased both reports.
            // WHY-THIS-SHAPE: refused with InvalidArgs, which reportSize neither retries nor answers
            //       with a re-send, so the size report's success cannot be what sent them; the phase is
            //       not verified unless that refusal is what happened. The change is queued on the
            //       report timer before the id is set, so setMonitorId's stop drops it on any machine.
            // CONTROL: in WallpaperXItem::setMonitorId (backend/kde/wallpaperx_item.cpp), the
            //       `reportVisible();` after `scheduleSizeReport();` deleted -> the visibility line red;
            //       the `reportWindows();` after it deleted -> the window line red.
            if (!focusAccepted(stub, scene, out)) {
                notVerified("the monitor-size-refused phase", "the focused state was never accepted before the change");
            } else {
                stub.refuseNext(kSize, out, kInvalidArgs);
                const std::size_t mark = stub.mark();
                scene.renderer->setProperty("windowMaximized", true);
                scene.renderer->setProperty("monitorId", 1);
                const bool sized = pumpUntil([&] { return !stub.calls(kSize, out, mark).empty(); }, kArrivalLimitMs);
                pumpFor(kTurnMs);
                if (!sized || !sizeRefusedForGood(stub, out, mark)) {
                    notVerified("the monitor-size-refused phase", "the size report after the change was not refused for "
                                                                  "good as staged (" +
                                                                      ReportStub::describe(stub.callsFor(out, mark)) + ")");
                } else {
                    check(holdsVisible(stub, out, mark),
                          "after a new monitor id whose size report is refused, the daemon holds SetOutputVisible(name, true)");
                    check(holdsFocus(stub, out, mark, true, true),
                          "and the window state changed in the same turn as the id");
                }
                std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, mark)).c_str());
            }
        }
    }

    if (phaseSelected("monitor-second-chance")) {
        const QString out = QStringLiteral("DP-MOVED-AGAIN");
        Scene scene = harness.settled(out);
        if (ready(scene, "the monitor-second-chance phase")) {
            // GOAL: a window report sent at a monitor-id change and refused is sent again when the size
            //       report succeeds, so the daemon ends up holding the state.
            // WHY-THIS-SHAPE: the direct send is refused with InvalidArgs, a refusal reportWindows
            //       does not retry on its own, so the size report's success is the only way the state
            //       can come back; a RenderFailed refusal would be re-sent by the window retry timer
            //       too, and the check would need a timing bound to tell the two apart.
            // CONTROL: `reportWindows();` deleted from reportSize's success branch
            //       (backend/kde/wallpaperx_item.cpp) -> this line red.
            if (!focusAccepted(stub, scene, out)) {
                notVerified("the monitor-second-chance phase", "the focused state was never accepted before the change");
            } else {
                stub.refuseNext(kFocus, out, kInvalidArgs);
                const std::size_t mark = stub.mark();
                scene.renderer->setProperty("monitorId", 1);
                const bool sized = pumpUntil([&] { return !stub.calls(kSize, out, mark).empty(); }, kArrivalLimitMs);
                pumpUntil([&] { return holdsFocus(stub, out, mark, true, false); }, kArrivalLimitMs);
                pumpFor(kTurnMs);
                const std::vector<ReportStub::Call> focus = stub.calls(kFocus, out, mark);
                const std::vector<ReportStub::Call> sizes = stub.calls(kSize, out, mark);
                if (!sized || sizes.front().error != QString() || focus.empty() || focus.front().error != kInvalidArgs ||
                    focus.front().atMs > sizes.front().atMs) {
                    notVerified("the monitor-second-chance phase", "the direct report was not refused before an accepted "
                                                                   "size report, as staged (" +
                                                                       ReportStub::describe(stub.callsFor(out, mark)) + ")");
                } else {
                    check(holdsFocus(stub, out, mark, true, false),
                          "a window report refused at a monitor change is sent again when the size report succeeds");
                }
                std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, mark)).c_str());
            }
        }
    }

    if (phaseSelected("restart-size-refused")) {
        const QString out = QStringLiteral("DP-RESTART-NOSIZE");
        Scene scene = harness.settled(out);
        if (ready(scene, "the restart-size-refused phase")) {
            // GOAL: a daemon that takes the bus name over and refuses the size report for good still
            //       ends up holding SetOutputVisible(name, true) and the current window state: the
            //       pause modes otherwise act on the new daemon's defaults until the next window change.
            // WHY-THIS-SHAPE: as monitor-size-refused: InvalidArgs is never retried, so the size
            //       report's success cannot be what sent them, and the phase is not verified unless
            //       that refusal is what happened. daemon-restart cannot tell the two paths apart.
            // CONTROL: in the DaemonWatch::replaced handler of WallpaperXItem::connectToDaemon
            //       (backend/kde/wallpaperx_item.cpp), `if (m_onScreen) reportVisible();` deleted -> the
            //       visibility line red; the `reportWindows();` after it deleted -> the window line red;
            //       both deleted -> both red, the size report's refusal the only call after the restart.
            //       The first two re-run 2026-10-05 via control_batch.sh, --phase '^restart-size-refused$'.
            if (!focusAccepted(stub, scene, out)) {
                notVerified("the restart-size-refused phase", "the focused state was never accepted before the restart");
            } else {
                stub.refuseNext(kSize, out, kInvalidArgs);
                const std::size_t mark = stub.mark();
                if (!wallpaperx::testing::restartDaemonName(bus)) {
                    notVerified("the restart-size-refused phase", "the stub could not give up and retake the bus name");
                } else {
                    const bool sized = pumpUntil([&] { return !stub.calls(kSize, out, mark).empty(); }, kArrivalLimitMs);
                    pumpFor(kTurnMs);
                    if (!sized || !sizeRefusedForGood(stub, out, mark)) {
                        notVerified("the restart-size-refused phase", "the size report after the restart was not refused "
                                                                      "for good as staged (" +
                                                                          ReportStub::describe(stub.callsFor(out, mark)) + ")");
                    } else {
                        check(holdsVisible(stub, out, mark),
                              "a new daemon owner that refuses the size report holds SetOutputVisible(name, true)");
                        check(holdsFocus(stub, out, mark, true, false), "and the current window state");
                    }
                }
                std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, mark)).c_str());
            }
        }
    }

    if (phaseSelected("restart-unknown")) {
        const QString out = QStringLiteral("DP-RESTART-UNKNOWN");
        Scene scene = harness.settled(out);
        if (ready(scene, "the restart-unknown phase")) {
            // GOAL: a new daemon that does not know the name yet -- every report refused as
            //       UnknownOutput, the size report once -- ends up holding SetOutputVisible(name, true)
            //       and the current window state once it announces ConfigChanged (the screen named) and
            //       the size report that sends is accepted.
            // WHY-THIS-SHAPE: the first visibility, window and size reports after the restart are
            //       all refused, so neither direct send can satisfy the lines; only the size report sent
            //       at the notice and its success's re-send can. The phase is not verified unless the
            //       direct sends were what the stub refused.
            // CONTROL: in reportSize's success branch (backend/kde/wallpaperx_item.cpp),
            //       `reportVisible();` deleted -> the visibility line red. `|| refusal == Refusal::Unnamed`
            //       deleted from reportSize's `if (refusal == Refusal::Absent || ...)` reset-and-return
            //       -> both lines red. Via control_run.sh 2026-10-08, --phase '^restart-unknown$'.
            //       Deleting `forgetSizeReport();` from either reply handler's UnknownOutput branch (re-run
            //       2026-12-13) leaves it green: the size report's own refusal clears the same record here.
            if (!focusAccepted(stub, scene, out)) {
                notVerified("the restart-unknown phase", "the focused state was never accepted before the restart");
            } else {
                stub.refuseNext(kVisible, out, kUnknownOutput);
                stub.refuseNext(kFocus, out, kUnknownOutput);
                stub.refuseNext(kSize, out, kUnknownOutput);
                const std::size_t mark = stub.mark();
                if (!wallpaperx::testing::restartDaemonName(bus)) {
                    notVerified("the restart-unknown phase", "the stub could not give up and retake the bus name");
                } else {
                    // The three refusals first, then the notice that says the name is known again.
                    pumpUntil(
                        [&] {
                            return !stub.calls(kVisible, out, mark).empty() && !stub.calls(kFocus, out, mark).empty() &&
                                   !stub.calls(kSize, out, mark).empty();
                        },
                        kArrivalLimitMs);
                    pumpFor(kTurnMs);
                    const bool noticed = wallpaperx::testing::announceConfigChanged(bus);
                    if (noticed) {
                        pumpUntil([&] { return holdsVisible(stub, out, mark) && holdsFocus(stub, out, mark, true, false); },
                                  kArrivalLimitMs);
                    }
                    pumpFor(kTurnMs);
                    const std::vector<ReportStub::Call> visible = stub.calls(kVisible, out, mark);
                    const std::vector<ReportStub::Call> focus = stub.calls(kFocus, out, mark);
                    const std::vector<ReportStub::Call> sizes = stub.calls(kSize, out, mark);
                    if (!noticed) {
                        notVerified("the restart-unknown phase", "the stub could not send ConfigChanged");
                    } else if (visible.empty() || visible.front().error != kUnknownOutput || focus.empty() ||
                               focus.front().error != kUnknownOutput || sizes.empty() ||
                               sizes.front().error != kUnknownOutput) {
                        notVerified("the restart-unknown phase", "the first reports after the restart were not refused as "
                                                                 "UnknownOutput as staged (" +
                                                                     ReportStub::describe(stub.callsFor(out, mark)) + ")");
                    } else {
                        check(holdsVisible(stub, out, mark),
                              "a new daemon that did not know the name holds SetOutputVisible(name, true) once it does");
                        check(holdsFocus(stub, out, mark, true, false), "and the current window state");
                    }
                }
                std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, mark)).c_str());
            }
        }
    }

    if (phaseSelected("desktop-focus")) {
        const QString out = QStringLiteral("DP-DESKTOP");
        Scene scene = harness.settled(out);
        if (ready(scene, "the desktop-focus phase")) {
            // GOAL: S15.466 -- desktopFocused changing alone is reported, as SetOutputFocusState(name,
            //       "desktop", false); with a maximized window as ("desktop", true); and the desktop losing
            //       the focus as ("none", true).
            // WHY-THIS-SHAPE: one property per step and nothing else changing, so a setter that queued no
            //       report shows as a step with no call.
            // CONTROL: via control_batch.sh, --phase '^desktop-focus$', 2026-10-11, each alone, reverted, in
            //       backend/kde/wallpaperx_item.cpp: `m_windowReportTimer.start(0);` deleted from setDesktopFocused
            //       -> both lines red; sendWindowReport naming the desktop "none" -> the first line red (re-run
            //       2026-10-27 on the expression with shellFocused).
            // COVERAGE-ASSERT: each step must have produced a call to compare.
            struct Step {
                const char* property;
                bool value;
                const char* focus;
                bool maximized;
            };
            const Step steps[] = {{"desktopFocused", true, "desktop", false},
                                  {"windowMaximized", true, "desktop", true},
                                  {"desktopFocused", false, "none", true}};
            int compared = 0;
            bool right = true;
            for (const Step& step : steps) {
                const std::size_t mark = stub.mark();
                scene.renderer->setProperty(step.property, step.value);
                const bool sent = pumpUntil([&] { return !stub.calls(kFocus, out, mark).empty(); }, kArrivalLimitMs);
                const std::vector<ReportStub::Call> calls = stub.calls(kFocus, out, mark);
                if (sent) ++compared;
                if (!sent || !focusStateIs(calls.front(), QString::fromLatin1(step.focus), step.maximized)) {
                    right = false;
                    std::fprintf(stderr, "  %s=%d: saw %s\n", step.property, step.value, ReportStub::describe(calls).c_str());
                }
            }
            check(right, "the desktop's focus is reported as SetOutputFocusState(name, \"desktop\", maximized), "
                         "and its loss as \"none\"");
            check(compared == 3, "each desktop-focus step sent a report");
        }
    }

    if (phaseSelected("window-wins")) {
        const QString out = QStringLiteral("DP-WINS");
        Scene scene = harness.settled(out);
        if (ready(scene, "the window-wins phase")) {
            // GOAL: S15.467 -- with both windowFocused and desktopFocused true the report names "window",
            //       in one call; the window then losing the focus leaves "desktop".
            // WHY-THIS-SHAPE: both set in one turn of the event loop, so exactly one report carries them
            //       both on any machine.
            // CONTROL: via control_batch.sh, --phase '^window-wins$', 2026-10-11, sendWindowReport testing
            //       desktopFocused before focused (backend/kde/wallpaperx_item.cpp) -> the first line red; naming
            //       the desktop "none" -> "FAIL: and the window losing the focus leaves "desktop"". Both re-run
            //       2026-10-27 on the expression with shellFocused. Reverted.
            std::size_t mark = stub.mark();
            scene.renderer->setProperty("desktopFocused", true);
            scene.renderer->setProperty("windowFocused", true);
            pumpFor(kTurnMs);
            const std::vector<ReportStub::Call> both = stub.calls(kFocus, out, mark);
            check(both.size() == 1 && focusStateIs(both.front(), QStringLiteral("window"), false),
                  "a focused window and a focused desktop together are reported as one \"window\"");
            if (both.size() != 1) std::fprintf(stderr, "  saw %s\n", ReportStub::describe(both).c_str());
            mark = stub.mark();
            scene.renderer->setProperty("windowFocused", false);
            const bool sent = pumpUntil([&] { return !stub.calls(kFocus, out, mark).empty(); }, kArrivalLimitMs);
            check(sent && focusStateIs(stub.calls(kFocus, out, mark).front(), QStringLiteral("desktop"), false),
                  "and the window losing the focus leaves \"desktop\"");
        }
    }

    if (phaseSelected("older-daemon")) {
        const QString out = QStringLiteral("DP-OLDER");
        const QString picky = QStringLiteral("DP-PICKY");
        Scene scene = harness.settled(out);
        Scene pickyScene = harness.settled(picky);
        if (ready(scene, "the older-daemon phase") && ready(pickyScene, "the older-daemon phase")) {
            // GOAL: S15.468 -- a daemon that answers SetOutputFocusState with UnknownMethod is told the same
            //       report as SetOutputFocus(name, window focused, maximized), once per change and after the
            //       refusal, and from then on is sent SetOutputFocus alone while it owns the name; desktop-only
            //       focus reaches it as (false, false), a maximized window as (false, true); nothing is logged.
            // WHY-THIS-SHAPE: the first two changes are read after a quiet span of three retry intervals, so
            //       "once per change" is a count and a fallback that repeated or never stopped shows. The
            //       maximized step comes after those counts are taken, with the window not focused, so a
            //       maximized flag forced false, copied from focused, or swapped with it shows.
            // CONTROL: listed with the checks below.
            // COVERAGE-ASSERT: the first newer call must have been refused as staged, or the phase is not graded.
            stub.refuseAlways(kFocus, out, kUnknownMethod);
            stub.refuseAlways(kFocus, picky, kInvalidArgs);
            const std::size_t mark = stub.mark();
            std::optional<StderrCapture> capture;
            capture.emplace();
            scene.renderer->setProperty("windowFocused", true);
            pumpUntil([&] { return !stub.calls(kLegacyFocus, out, mark).empty(); }, kArrivalLimitMs);
            const std::size_t second = stub.mark();
            scene.renderer->setProperty("windowFocused", false);
            scene.renderer->setProperty("desktopFocused", true);
            pumpFor(kQuietSpanMs);
            const std::vector<ReportStub::Call> newer = stub.calls(kFocus, out, mark);
            const std::vector<ReportStub::Call> legacy = stub.calls(kLegacyFocus, out, mark);
            const std::vector<ReportStub::Call> newerAfter = stub.calls(kFocus, out, second);
            const std::vector<ReportStub::Call> legacyAfter = stub.calls(kLegacyFocus, out, second);
            const std::size_t third = stub.mark();
            scene.renderer->setProperty("windowMaximized", true);
            pumpUntil([&] { return !stub.calls(kLegacyFocus, out, third).empty() || !stub.calls(kFocus, out, third).empty(); },
                      kArrivalLimitMs);
            const std::vector<ReportStub::Call> maximized = stub.calls(kLegacyFocus, out, third);
            const QString logged = capture->text();
            const bool captured = capture->ok();
            // Released before the InvalidArgs refusal, which the item logs as it should.
            capture.reset();

            // GOAL: S15.469 -- a refusal of SetOutputFocusState by any other name sends no SetOutputFocus.
            // WHY-THIS-SHAPE: read once the item has handled the InvalidArgs reply -- it has logged the refusal,
            //       or sent a fallback -- and behind a later report from the same item: the bus keeps one
            //       sender's messages in order, so a fallback sent from that handler arrives before it. A fixed
            //       wait would pass a fallback still in flight. The wait ends on a fallback as well as on the
            //       log, so a handler that falls back without logging is graded, not skipped.
            std::optional<StderrCapture> pickyCapture;
            pickyCapture.emplace();
            const std::size_t pickyMark = stub.mark();
            pickyScene.renderer->setProperty("windowFocused", true);
            const bool pickyHandled = pumpUntil(
                [&] {
                    return pickyCapture->count(kWindowRefusalLog.toStdString()) > 0 || !stub.calls(kLegacyFocus, picky, pickyMark).empty();
                },
                kArrivalLimitMs);
            const std::size_t pickyBarrier = stub.mark();
            pickyScene.renderer->setProperty("windowFocused", false);
            const bool pickyBehind = pumpUntil([&] { return !stub.callsFor(picky, pickyBarrier).empty(); }, kArrivalLimitMs);
            pickyCapture.reset();

            const bool staged = !newer.empty() && newer.front().error == kUnknownMethod &&
                                !stub.calls(kFocus, picky, pickyMark).empty() &&
                                stub.calls(kFocus, picky, pickyMark).front().error == kInvalidArgs && pickyHandled && pickyBehind;
            if (!staged) {
                notVerified("the older-daemon phase", "the newer reports were not refused and handled as staged (" +
                                                          ReportStub::describe(stub.callsFor(out, mark)) + "; " +
                                                          ReportStub::describe(stub.callsFor(picky, pickyMark)) + ")");
            } else {
                // CONTROL: via control_batch.sh, --phase '^older-daemon$', 2026-10-11, each alone, reverted, in
                //       backend/kde/wallpaperx_item.cpp: the fallback sendWindowReport(WindowFocus) deleted ->
                //       "FAIL: ... is sent SetOutputFocus after the refusal" and the "alone, once" line;
                //       reportWindows' `older` forced false -> "FAIL: and the next change goes to it as
                //       SetOutputFocus alone, once" and the maximized line; the legacy call sending `focused ||
                //       desktopFocused` -> the desktop-only and maximized lines; its maximized sent as false ->
                //       "FAIL: and a maximized window reaches it as SetOutputFocus(name, false, true)" alone; the
                //       fallback taken for any error name -> "FAIL: a refusal by any other name sends no
                //       SetOutputFocus" alone; a refusal line printed before the fallback -> "FAIL: and the
                //       fallback is not logged" alone; the owner comparison dropped from `older` -> S15.491's
                //       line alone.
                const auto calls = stub.callsFor(out, mark);
                const bool afterRefusal = !calls.empty() && calls.front().method == kFocus;
                check(afterRefusal && !legacy.empty() && focusArgsAre(legacy.front(), true, false) && legacy.front().error.isEmpty(),
                      "a daemon refusing SetOutputFocusState as UnknownMethod is sent SetOutputFocus after the refusal");
                check(newer.size() == 1 && legacy.size() == 2 && newerAfter.empty(),
                      "and the next change goes to it as SetOutputFocus alone, once");
                check(legacyAfter.size() == 1 && focusArgsAre(legacyAfter.front(), false, false),
                      "and desktop-only focus reaches it as SetOutputFocus(name, false, false)");
                check(!maximized.empty() && focusArgsAre(maximized.front(), false, true),
                      "and a maximized window reaches it as SetOutputFocus(name, false, true)");
                check(stub.calls(kLegacyFocus, picky, pickyMark).empty(), "a refusal by any other name sends no SetOutputFocus");
                if (!captured) {
                    notVerified("the older-daemon phase's log clause", "stderr could not be captured");
                } else {
                    check(!logged.contains(kWindowRefusalLog), "and the fallback is not logged");
                }
                std::fprintf(stderr, "  %s: %s\n  %s: %s\n", qPrintable(out), ReportStub::describe(calls).c_str(),
                             qPrintable(picky), ReportStub::describe(stub.callsFor(picky, pickyMark)).c_str());

                // GOAL: S15.491 -- once another daemon owns the name, one that knows SetOutputFocusState, the
                //       item sends SetOutputFocusState again.
                // WHY-THIS-SHAPE: the name moves to a second connection carrying the same stub, so the owner's
                //       unique name changes as a restarted daemon's does; restartDaemonName() keeps the same
                //       connection and so the same owner. The item's resent size report shows it has seen the
                //       new owner before the focus is changed.
                QDBusConnection newerBus =
                    QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("wallpaperx-report-stub-newer"));
                stub.stopRefusing(kFocus, out);
                const std::size_t ownerMark = stub.mark();
                const bool moved = newerBus.isConnected() && newerBus.registerVirtualObject(QString::fromUtf8(wallpaperx::testing::kPath), &stub) &&
                                   wallpaperx::testing::handDaemonName(bus, newerBus);
                const bool seen = moved && pumpUntil([&] { return !stub.calls(kSize, out, ownerMark).empty(); }, kArrivalLimitMs);
                if (!seen) {
                    notVerified("the older-daemon phase's owner change", moved ? "the item sent no size report to the new owner"
                                                                                 : "the name could not be moved to a second connection");
                } else {
                    const std::size_t changed = stub.mark();
                    scene.renderer->setProperty("windowFocused", true);
                    const bool asked = pumpUntil([&] { return !stub.calls(kFocus, out, changed).empty(); }, kArrivalLimitMs);
                    check(asked && focusArgsAre(stub.calls(kFocus, out, changed).front(), true, true),
                          "after another daemon takes the name, SetOutputFocusState is sent again");
                    if (!asked) std::fprintf(stderr, "  after the owner change: %s\n", ReportStub::describe(stub.callsFor(out, ownerMark)).c_str());
                }
                if (moved) static_cast<void>(wallpaperx::testing::handDaemonName(newerBus, bus));
                newerBus.unregisterObject(QString::fromUtf8(wallpaperx::testing::kPath));
                QDBusConnection::disconnectFromBus(QStringLiteral("wallpaperx-report-stub-newer"));
            }
        }
    }

    if (phaseSelected("lock")) {
        const QString out = QStringLiteral("DP-LOCK");
        const QString off = QStringLiteral("DP-LOCK-OFF");
        Scene scene = harness.settled(out);
        Scene away = harness.settled(off);
        if (!lockerUp) {
            notVerified("the lock phase", "the stand-in locker could not take org.freedesktop.ScreenSaver");
        } else if (ready(scene, "the lock phase") && ready(away, "the lock phase")) {
            away.renderer->setVisible(false);
            pumpFor(kTurnMs);
            const std::size_t start = stub.mark();
            // GOAL: S15.978 -- ActiveChanged(true) from a connection that does not own
            //       org.freedesktop.ScreenSaver hides nothing.
            // WHY-THIS-SHAPE: sent from the daemon stub's own connection while the real locker is on the bus,
            //       so only the sender differs from the lock the next step sends.
            // CONTROL: via control_batch.sh 2026-10-27, the service argument of ScreenLockWatch's
            //       bus.connect (backend/kde/wallpaperx_item.cpp) made QString() -> this line red. Reverted.
            sendActiveChanged(bus, true);
            pumpFor(kTurnMs * 2);
            check(stub.calls(kVisible, out, start).empty(),
                  "ActiveChanged(true) from a sender that does not own org.freedesktop.ScreenSaver hides nothing");

            // GOAL: S15.978 -- the locker's ActiveChanged(true) hides an on-screen item with nothing being
            //       drawn, and (false) shows it.
            // WHY-THIS-SHAPE: the unlock arms the paint watch, which with no pass on this offscreen window
            //       reports the screen dark about 1.25 s later, so a hide is waited for only within
            //       kPaintWatchFloorMs of the lock (and of the unlock, for the relock below): a plain
            //       kArrivalLimitMs wait would take the watch's report for the lock's.
            // CONTROL: via control_batch.sh 2026-10-27, in backend/kde/wallpaperx_item.cpp, the connect of
            //       ScreenLockWatch::lockedChanged in the item's constructor deleted -> both lines red;
            //       `&& !hiddenByState()` dropped from reportVisible -> the first line red. Reverted. Both re-run
            //       2026-10-28 with the floor-bounded wait: still red.
            std::size_t mark = stub.mark();
            sendActiveChanged(lockerBus, true);
            check(pumpUntil([&] { return holdsHidden(stub, out, mark); }, kPaintWatchFloorMs),
                  "the locker's ActiveChanged(true) reports an on-screen item's screen hidden");
            mark = stub.mark();
            QElapsedTimer sinceUnlock;
            sinceUnlock.start();
            sendActiveChanged(lockerBus, false);
            check(pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs),
                  "and its ActiveChanged(false) shows it again");

            // GOAL: S15.978 -- the locker leaving the bus while locked counts as unlocked.
            // WHY-THIS-SHAPE: the relock follows the unlock's visible report directly: the unlock armed the
            //       paint watch, so the relock's hide is read within kPaintWatchFloorMs of it, and anything
            //       waited for in between would eat that window and make the step ungradable.
            // CONTROL: control_batch.sh 2026-10-29, --phase lock, reverted: `onActiveChanged(false);` deleted
            //       from the serviceOwnerChanged handler (backend/kde/wallpaperx_item.cpp) -> this line red.
            mark = stub.mark();
            sendActiveChanged(lockerBus, true);
            const qint64 relockBound = std::max<qint64>(0, kPaintWatchFloorMs - sinceUnlock.elapsed());
            const bool relocked = pumpUntil([&] { return holdsHidden(stub, out, mark); }, static_cast<int>(relockBound));
            mark = stub.mark();
            const bool gone = lockerBus.unregisterService(lockerName);
            if (gone) lockerOwned = false;
            if (!relocked || !gone) {
                notVerified("the lock phase's locker-leaves step", "the screen was not locked again, or the locker could not leave");
            } else {
                check(pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs),
                      "the locker leaving the bus while locked counts as unlocked");
            }

            // GOAL: S15.979 -- an item off the screen sends no visibility report when the lock changes.
            // WHY-THIS-SHAPE: read after the relock and the locker leaving, over every call since `start`, so
            //       it covers all four lock changes without a wait between the unlock and the relock.
            // CONTROL: two guards hold this, so each alone stays green (T6b); both broken together, via
            //       control_batch.sh 2026-10-29, --phase lock, reverted, in backend/kde/wallpaperx_item.cpp:
            //       hiddenByStateChanged's `if (!m_onScreen) return;` deleted and reportVisible's `m_onScreen &&`
            //       dropped -> this line red. Re-run 2026-12-13 (T47a), still red.
            pumpFor(kTurnMs);
            check(stub.calls(kVisible, off, start).empty(), "an item off the screen sends no visibility report on a lock change");

            // Not graded here: that GetActive carries NO_AUTO_START. QtDBus reports every received call as
            // allowing a start, whatever its header says, so only a bus monitor could read it.
            lockerOwned = lockerBus.registerService(lockerName);
            std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, start)).c_str());
        }
    }

    if (phaseSelected("lock-retry")) {
        const QString out = QStringLiteral("DP-LOCK-RETRY");
        Scene scene = harness.settled(out);
        if (!lockerOwned) {
            notVerified("the lock-retry phase", "the stand-in locker does not hold org.freedesktop.ScreenSaver");
        } else if (ready(scene, "the lock-retry phase")) {
            // GOAL: S15.1091 -- a GetActive the locker fails (not ServiceUnknown or NameHasNoOwner) is asked
            //       again, after a wait that doubles: two failures give a second ask no sooner than 2 s after the
            //       first and a third no sooner than 4 s after the second, and the third's answer is taken. The
            //       retries are capped at five (graded in the lock-cap phase); two failures are within the cap.
            // WHY-THIS-SHAPE: graded on the locker's own record of when it was asked, not on a hide report: this
            //       offscreen window's paint watch reports the screen dark on its own within the same seconds, so
            //       a hide could not be told from the lock's. The owner change (leave and take the name back) is
            //       what makes the watch ask, as a locker restarting does. Each wait has a failure branch.
            // CONTROL: control_batch.sh 2026-10-29, --phase lock-retry, each alone, reverted, in
            //       backend/kde/wallpaperx_item.cpp ScreenLockWatch::ask(): the retry's QTimer::singleShot deleted ->
            //       "...asked again after a failure"; `m_failedAsks++` made `0` -> "...the wait doubles".
            locker.failNext = 2;
            locker.active = true;
            const std::size_t asked = locker.asks.size();
            const bool gone = lockerBus.unregisterService(lockerName);
            pumpFor(kTurnMs);
            lockerOwned = lockerBus.registerService(lockerName);
            if (!gone || !lockerOwned) {
                notVerified("the lock-retry phase", "the stand-in locker could not leave the bus and take its name back");
            } else {
                const bool three = pumpUntil([&] { return locker.asks.size() >= asked + 3; }, kBackoffLimitMs);
                const std::vector<qint64> times(locker.asks.begin() + static_cast<std::ptrdiff_t>(asked), locker.asks.end());
                check(times.size() >= 2 && times[1] - times[0] >= 2000 - kTurnMs,
                      "S15.1091 a failed GetActive is asked again after a failure, no sooner than the base wait");
                check(three && times.size() >= 3 && times[2] - times[1] >= 4000 - kTurnMs,
                      "S15.1091 a second failure is asked again after the wait doubles");
                pumpFor(kTurnMs);
                check(locker.failNext == 0 && locker.asks.size() == asked + 3,
                      "S15.1091 the answer after two failures is taken: no fourth GetActive");
                std::fprintf(stderr, "  GetActive asked at");
                for (const qint64 t : times) std::fprintf(stderr, " %lld", static_cast<long long>(t - times.front()));
                std::fprintf(stderr, " ms\n");
            }
            locker.failNext = 0;
            locker.active = false;
            sendActiveChanged(lockerBus, false);
            pumpFor(kTurnMs);
        }
    }

    if (phaseSelected("lock-cap")) {
        const QString out = QStringLiteral("DP-LOCK-CAP");
        Scene scene = harness.settled(out);
        if (!lockerOwned) {
            notVerified("the lock-cap phase", "the stand-in locker does not hold org.freedesktop.ScreenSaver");
        } else if (ready(scene, "the lock-cap phase")) {
            // GOAL: S15.1151 (D13-g) -- a locker that fails every GetActive is asked at most 6 times after its
            //       owner changes (one ask and five retries), then not again until the owner changes; and a
            //       second owner change during a retry wait leaves one retry chain, not two.
            // WHY-THIS-SHAPE: the second owner change comes 1 s into the first chain's 2 s wait, so a chain left
            //       running asks between the new chain's asks: a gap under the base wait, and more than six asks.
            //       Counting after the last retry's 8 s wait has passed again is what makes "no seventh" a
            //       verdict rather than an early read. Every wait has a failure branch.
            // CONTROL: backend/kde/wallpaperx_item.cpp ScreenLockWatch::ask(), control_batch.sh 2026-10-29,
            //       --phase lock-cap, each alone, reverted: (1) `if (m_failedAsks < kLockRetries)` made `if (true)`
            //       -> "S15.1151 a locker failing every GetActive is asked 6 times after an owner change, no
            //       more", alone; (2) `m_retry.start(...)` made an unnamed `QTimer::singleShot(..., this,
            //       &ScreenLockWatch::ask)` -> "S15.1151 ... one retry chain: no two asks closer than the base wait"
            //       and the count line (asks at 0 1352 1899 5353 10299 13352 18352 ms: the old chain's 1352).
            constexpr int kAllRetriesMs = 2000 + 4000 + 8000 + 8000 + 8000;
            locker.failNext = 1000;
            locker.active = false;
            const bool firstGone = lockerBus.unregisterService(lockerName);
            pumpFor(kTurnMs);
            lockerOwned = lockerBus.registerService(lockerName);
            const std::size_t firstAsked = locker.asks.size();
            const bool firstAsk = lockerOwned && pumpUntil([&] { return locker.asks.size() > firstAsked; }, kArrivalLimitMs);
            pumpFor(1000 - kTurnMs);
            const bool secondGone = lockerBus.unregisterService(lockerName);
            const std::size_t asked = locker.asks.size();
            lockerOwned = lockerBus.registerService(lockerName);
            if (!firstGone || !secondGone || !lockerOwned || !firstAsk) {
                notVerified("the lock-cap phase", "the stand-in locker could not change owner twice, or was not asked");
            } else {
                const bool six = pumpUntil([&] { return locker.asks.size() >= asked + 6; }, kAllRetriesMs + 3000);
                // Past the longest retry wait again, so a seventh ask would have come.
                pumpFor(8000 + 2 * kTurnMs);
                const std::vector<qint64> times(locker.asks.begin() + static_cast<std::ptrdiff_t>(asked), locker.asks.end());
                std::fprintf(stderr, "  GetActive asked after the second owner change at");
                for (const qint64 t : times) std::fprintf(stderr, " %lld", static_cast<long long>(t - times.front()));
                std::fprintf(stderr, " ms\n");
                bool spaced = times.size() >= 2;
                for (std::size_t i = 1; i < times.size(); ++i) spaced = spaced && times[i] - times[i - 1] >= 2000 - kTurnMs;
                check(spaced, "S15.1151 a second owner change during a retry wait leaves one retry chain: no two asks "
                              "closer than the base wait");
                check(six && times.size() == 6, "S15.1151 a locker failing every GetActive is asked 6 times after an owner "
                                                "change, no more");
                // Not graded: that an owner change after the cap asks afresh. No break of that ask leaves this
                // phase's first ask standing, so it could not be shown red here. The owner change puts the
                // watch back on an answered "unlocked" for later phases.
                locker.failNext = 0;
                lockerBus.unregisterService(lockerName);
                pumpFor(kTurnMs);
                lockerOwned = lockerBus.registerService(lockerName);
            }
            locker.failNext = 0;
            pumpFor(kTurnMs);
        }
    }

    if (phaseSelected("lock-late")) {
        const QString out = QStringLiteral("DP-LOCK-LATE");
        Scene scene = harness.settled(out);
        if (!lockerOwned) {
            notVerified("the lock-late phase", "the stand-in locker does not hold org.freedesktop.ScreenSaver");
        } else if (ready(scene, "the lock-late phase")) {
            // GOAL: S15.1153 (D13-g) -- a GetActive answer that arrives after the locker's owner has changed
            //       again does not change the lock state: the replaced owner's late "locked" is not taken.
            // WHY-THIS-SHAPE: the late answer is released right after an unlock that armed the paint watch, so a
            //       hide within kPaintWatchFloorMs is the lock's, not the paint watch's own dark report; a window
            //       shorter than kTurnMs is reported as not verified rather than read as "no hide".
            // CONTROL: backend/kde/wallpaperx_item.cpp ScreenLockWatch::ask(), control_batch.sh 2026-10-29,
            //       --phase lock-late, reverted: `if (asked != m_lastAsk) return;` deleted -> "S15.1153 a late
            //       GetActive answer from a replaced locker does not lock the screen".
            locker.active = false;
            locker.failNext = 0;
            locker.holdNext = true;
            const bool firstGone = lockerBus.unregisterService(lockerName);
            pumpFor(kTurnMs);
            lockerOwned = lockerBus.registerService(lockerName);
            const bool held = lockerOwned && pumpUntil([&] { return locker.held.has_value(); }, kArrivalLimitMs);
            const std::size_t asked = locker.asks.size();
            const bool secondGone = lockerBus.unregisterService(lockerName);
            pumpFor(kTurnMs);
            lockerOwned = lockerBus.registerService(lockerName);
            const bool answered = lockerOwned && pumpUntil([&] { return locker.asks.size() > asked; }, kArrivalLimitMs);
            pumpFor(kTurnMs);
            // Lock and unlock by signal, so the unlock arms the paint watch just before the late answer.
            std::size_t mark = stub.mark();
            sendActiveChanged(lockerBus, true);
            const bool locked = pumpUntil([&] { return holdsHidden(stub, out, mark); }, kArrivalLimitMs);
            mark = stub.mark();
            sendActiveChanged(lockerBus, false);
            const bool unlocked = pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs);
            QElapsedTimer sinceUnlock;
            sinceUnlock.start();
            if (!firstGone || !secondGone || !held || !answered || !locked || !unlocked) {
                notVerified("the lock-late phase", "the locker could not change owner twice with one answer held, or the "
                                                   "screen did not lock and unlock by signal");
            } else {
                mark = stub.mark();
                lockerBus.send(locker.held->createReply(QVariant(true)));
                const qint64 bound = kPaintWatchFloorMs - sinceUnlock.elapsed();
                if (bound < kTurnMs) {
                    notVerified("the lock-late phase", "the late answer could not be sent within the paint watch's floor");
                } else {
                    const bool hid = pumpUntil([&] { return holdsHidden(stub, out, mark); }, static_cast<int>(bound));
                    check(!hid, "S15.1153 a late GetActive answer from a replaced locker does not lock the screen");
                }
            }
            locker.held.reset();
            locker.holdNext = false;
            sendActiveChanged(lockerBus, false);
            pumpFor(kTurnMs);
        }
    }

    if (phaseSelected("cover")) {
        const QString out = QStringLiteral("DP-COVER");
        const QString off = QStringLiteral("DP-COVER-OFF");
        Scene scene = harness.settled(out);
        Scene away = harness.settled(off);
        if (ready(scene, "the cover phase") && ready(away, "the cover phase")) {
            away.renderer->setVisible(false);
            pumpFor(kTurnMs);
            const std::size_t start = stub.mark();
            // GOAL: S15.977, P4.398 -- beside a daemon that does not know SetOutputFullscreen, desktopCovered set
            //       true hides the screen with nothing being drawn, and false shows it again.
            // WHY-THIS-SHAPE: waited for only within kPaintWatchFloorMs: an item that ignored the cover
            //       has its paint watch armed, and with no pass on this offscreen window the watch itself
            //       reports the screen dark about 1.25 s later -- a wait of seconds passed with the cover ignored.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase cover, in backend/kde/wallpaperx_item.cpp: the covered line deleted from
            //       hiddenByState, and setDesktopCovered's changeHiddenInput made a bare assignment -> "a
            //       covered screen is reported hidden" red each.
            scene.renderer->setProperty("desktopCovered", true);
            away.renderer->setProperty("desktopCovered", true);
            check(pumpUntil([&] { return holdsHidden(stub, out, start); }, kPaintWatchFloorMs), "a covered screen is reported hidden");
            const std::size_t mark = stub.mark();
            scene.renderer->setProperty("desktopCovered", false);
            away.renderer->setProperty("desktopCovered", false);
            check(pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs), "and uncovering it shows it again");
            // GOAL: S15.979 -- an item off the screen sends no visibility report when its cover changes.
            // CONTROL: as the lock phase's twin (both guards broken together, --phase cover, 2026-10-29,
            //       reverted; re-run 2026-12-13, T47a) -> this line red.
            pumpFor(kTurnMs);
            check(stub.calls(kVisible, off, start).empty(), "an item off the screen sends no visibility report on a cover change");
            std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out, start)).c_str());
        }
    }

    // Beside an older daemon, the pause mode "play" is the user's "Never": a fullscreen window does not hide such a screen.
    if (phaseSelected("never")) {
        const QString out = QStringLiteral("DP-NEVER");
        Scene scene = harness.settled(out);
        if (ready(scene, "the never phase")) {
            QQuickItem* item = scene.renderer;
            // Covers then uncovers under `mode`; true if the cover hid the screen and the uncover showed it,
            // nullopt if too little of the window was left to grade. Each hide is read only until
            // kPaintWatchFloorMs after the uncover that armed the watch (`watchArmed`), not after the cover:
            // the visible report waited for in between would push the window past the watch's own dark report.
            QElapsedTimer watchArmed;
            const auto coverHides = [&](const QString& mode) -> std::optional<bool> {
                item->setProperty("pauseMode", mode);
                std::size_t mark = stub.mark();
                const qint64 bound = watchArmed.isValid() ? kPaintWatchFloorMs - watchArmed.elapsed() : kPaintWatchFloorMs;
                item->setProperty("desktopCovered", true);
                const bool hid = bound >= kTurnMs && pumpUntil([&] { return holdsHidden(stub, out, mark); }, static_cast<int>(bound));
                mark = stub.mark();
                watchArmed.start();
                item->setProperty("desktopCovered", false);
                const bool shown = pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs);
                if (bound < kTurnMs) return std::nullopt;
                return hid && shown;
            };
            // Arms the watch afresh with the screen reported visible: an uncovered screen under a hiding mode.
            const bool fresh = coverHides(QStringLiteral("always_paused")).value_or(false);
            // GOAL: S15.1030 -- every mode but "play", and an empty mode (a daemon that sends none),
            //       still hides a covered screen, and uncovering shows it.
            // WHY-THIS-SHAPE: one loop over the four modes with a count, so a mode list cut short fails;
            //       each read is bounded by kPaintWatchFloorMs from the watch's last arming (see coverHides),
            //       and a mode whose window was used up by a slow visible report is reported not verified.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase never: hiddenByState's covered line (backend/kde/wallpaperx_item.cpp) given
            //       `!m_pauseMode.isEmpty() &&` -> the mode "" line red.
            // COVERAGE-ASSERT: modesGraded must be 4 (each graded, or reported not verified).
            int modesGraded = 0;
            for (const QString& mode : {QStringLiteral("always_paused"), QStringLiteral("paused_while_focused"),
                                        QStringLiteral("paused_while_maximized"), QString()}) {
                const QString line = QStringLiteral("a covered screen under mode \"%1\" is hidden, and shown again").arg(mode);
                const std::optional<bool> hides = coverHides(mode);
                if (!hides) {
                    notVerified(qPrintable(line), "the visible report before it left no window before the paint watch's own");
                } else {
                    check(*hides, qPrintable(line));
                }
                ++modesGraded;
            }
            check(modesGraded == 4, "the never phase graded all four hiding modes");

            // GOAL: S15.1030 -- under "play" a fullscreen window does not hide the screen.
            // WHY-THIS-SHAPE: the uncover just before re-armed the watch with the screen visible, so no
            //       hidden report inside kPaintWatchFloorMs can be the watch's; a longer quiet span would
            //       catch the watch's own dark report on this offscreen window.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase never: hiddenByState's covered line (backend/kde/wallpaperx_item.cpp) made `if
            //       (m_covered && daemonLacksFullscreen()) return true;` -> this line red.
            item->setProperty("pauseMode", QStringLiteral("play"));
            std::size_t mark = stub.mark();
            item->setProperty("desktopCovered", true);
            const qint64 quietBound = kPaintWatchFloorMs - watchArmed.elapsed();
            if (!fresh || quietBound < kTurnMs) {
                notVerified("the never phase's play step",
                            "the screen's visible report came too late to leave a quiet window before the paint watch's own");
            } else {
                pumpFor(static_cast<int>(quietBound));
                check(heldSince(stub, kVisible, out, mark) == std::nullopt, "a covered screen under \"play\" sends no visibility report");
            }

            // GOAL: S15.1031 -- a mode change while covered takes effect at once: out of "play" hides,
            //       into "play" shows again (re-arming the paint watch, which is what reports it visible).
            // WHY-THIS-SHAPE: the hide is waited for only until kPaintWatchFloorMs after a fresh arming (the
            //       uncover below), timed from before that uncover: read after the quiet wait above, the
            //       watch's own dark report answered for a mode change the item ignored.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase never: setPauseMode's changeHiddenInput (backend/kde/wallpaperx_item.cpp) made a
            //       bare assignment -> "a covered screen leaving "play" ..." red. The
            //       window must end before the watch's first tick (kPaintDeadlineMs, 1 s), which re-reads hiddenByState
            //       and so would report the hide the item ignored. A window under kTurnMs is reported not verified.
            // Set up by cover changes made while uncovered or under a hiding mode, never by a mode change while
            // covered: a setter that ignored mode changes would otherwise skip this step instead of failing it.
            item->setProperty("desktopCovered", false);
            item->setProperty("pauseMode", QStringLiteral("always_paused"));
            item->setProperty("desktopCovered", true);
            const bool recovered = pumpUntil([&] { return holdsHidden(stub, out, 0); }, kArrivalLimitMs);
            QElapsedTimer sinceArm;
            sinceArm.start();
            mark = stub.mark();
            item->setProperty("desktopCovered", false);
            const bool armed = recovered && pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs);
            item->setProperty("pauseMode", QStringLiteral("play"));
            item->setProperty("desktopCovered", true);
            mark = stub.mark();
            item->setProperty("pauseMode", QStringLiteral("paused_while_focused"));
            const int leaveBound = static_cast<int>(std::max<qint64>(0, kPaintWatchFloorMs - sinceArm.elapsed()));
            if (!armed || leaveBound < kTurnMs) {
                notVerified("the never phase's mode-change steps",
                            "the screen was not shown with a fresh paint watch in time to read the mode change within the floor");
            } else {
                check(pumpUntil([&] { return holdsHidden(stub, out, mark); }, leaveBound),
                      "a covered screen leaving \"play\" is reported hidden");
            }
            mark = stub.mark();
            QElapsedTimer sincePlayArm;
            sincePlayArm.start();
            item->setProperty("pauseMode", QStringLiteral("play"));
            check(pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs),
                  "a covered screen entering \"play\" is reported visible again");

            // GOAL: S15.1032 -- on a "play" screen a fullscreen window coming or going sends no report
            //       and does not re-arm the paint watch (which is what asks for a redraw).
            // WHY-THIS-SHAPE: graded once the watch has reported the screen dark on its own: re-arming then
            //       marks the screen painting and reports it visible, so a re-arm is visible on the wire. On
            //       a visible screen a re-arm sends nothing, and the check could not fail.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase never: changeHiddenInput (backend/kde/wallpaperx_item.cpp) made to call
            //       hiddenByStateChanged() unconditionally -> this line red.
            const bool dark = pumpUntil([&] { return holdsHidden(stub, out, mark); }, kArrivalLimitMs);
            // GOAL: every floor-bounded hide in this file assumes the paint watch's own dark report comes later
            //       than kPaintWatchFloorMs after its arming; false if the item's deadline drops under the floor.
            // WHY-THIS-SHAPE: measured on the real watch (armed by entering "play" above) rather than copied from
            //       wallpaperx_item.cpp's kPaintDeadlineMs, which is file-local: a shorter deadline would hollow out
            //       the lock, cover and never checks silently, and fails here instead.
            // CONTROL: control_batch.sh 2026-10-29, --phase never, reverted: kPaintDeadlineMs
            //       (backend/kde/wallpaperx_item.cpp) made 300 -> this line red.
            const qint64 darkAfter = sincePlayArm.elapsed();
            if (dark) {
                check(darkAfter > kPaintWatchFloorMs, "the paint watch's own dark report comes after kPaintWatchFloorMs");
                if (darkAfter <= kPaintWatchFloorMs) std::fprintf(stderr, "  dark report %lld ms after arming\n", static_cast<long long>(darkAfter));
            }
            if (!dark) {
                notVerified("the never phase's cover toggle", "the paint watch never reported the screen dark");
            } else {
                mark = stub.mark();
                item->setProperty("desktopCovered", false);
                pumpFor(kTurnMs);
                item->setProperty("desktopCovered", true);
                pumpFor(kTurnMs);
                check(stub.calls(kVisible, out, mark).empty(), "a fullscreen window coming or going on a \"play\" screen sends no report");
            }

            // GOAL: S15.1033 -- the lock screen still hides a "play" screen, covered or not.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase never: hiddenByState (backend/kde/wallpaperx_item.cpp) given `if (m_pauseMode ==
            //       "play") return false;` before the cover and lock terms -> the covered line red.
            if (!lockerOwned) {
                notVerified("the never phase's lock steps",
                            "the stand-in locker could not take org.freedesktop.ScreenSaver, or could not take it back after the lock phase");
            } else {
                for (const bool covered : {true, false}) {
                    // Shown with the watch freshly armed: a hiding mode's uncover, then "play" and the cover
                    // state, neither of which moves the answer, so the lock's hide is read within the floor.
                    item->setProperty("pauseMode", QStringLiteral("always_paused"));
                    item->setProperty("desktopCovered", true);
                    mark = stub.mark();
                    QElapsedTimer sinceUncover;
                    sinceUncover.start();
                    item->setProperty("desktopCovered", false);
                    const bool shown = pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs);
                    item->setProperty("pauseMode", QStringLiteral("play"));
                    item->setProperty("desktopCovered", covered);
                    const qint64 lockBound = kPaintWatchFloorMs - sinceUncover.elapsed();
                    if (!shown || lockBound < kTurnMs) {
                        notVerified("the never phase's lock steps",
                                    "the screen was not reported visible early enough to read the lock within the floor");
                        continue;
                    }
                    mark = stub.mark();
                    sendActiveChanged(lockerBus, true);
                    check(pumpUntil([&] { return holdsHidden(stub, out, mark); }, static_cast<int>(lockBound)),
                          covered ? "the lock hides a covered \"play\" screen" : "the lock hides an uncovered \"play\" screen");
                    mark = stub.mark();
                    sendActiveChanged(lockerBus, false);
                    static_cast<void>(pumpUntil([&] { return holdsVisible(stub, out, mark); }, kArrivalLimitMs));
                }
            }
            std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out)).c_str());
        }
    }

    // SetOutputFullscreen, against a daemon that has it. The plugin keeps what it learned of the daemon until
    // the name changes owner, so each of these phases begins with a restart, and the last puts the older one
    // back for the phases that follow.
    const auto becomeDaemon = [&](bool knowsFullscreen) {
        stub.knowsFullscreen = knowsFullscreen;
        stub.declinedFullscreen.clear();
        const bool back = wallpaperx::testing::restartDaemonName(bus);
        pumpFor(kTurnMs);
        return back;
    };
    const auto fullscreenCalls = [&](const QString& out, std::size_t since) { return stub.calls(kFullscreen, out, since); };
    // The values sent for `out` since `since`, as "TFT".
    const auto sentSince = [&](const QString& out, std::size_t since) {
        std::string values;
        for (const ReportStub::Call& call : fullscreenCalls(out, since)) values += call.args.value(1).toBool() ? 'T' : 'F';
        return values;
    };
    // Waits until the last value accepted for `out` since `since` is `want`.
    const auto settlesFullscreen = [&](const QString& out, std::size_t since, bool want, int limitMs) {
        return pumpUntil(
            [&] {
                const std::optional<ReportStub::Call> held = heldSince(stub, kFullscreen, out, since);
                return held && held->args.value(1).toBool() == want;
            },
            limitMs);
    };
    const auto checkSent = [&](bool ok, const char* what, const QString& out, std::size_t since) {
        check(ok, what);
        if (!ok) std::fprintf(stderr, "  %s saw %s\n", qPrintable(out), ReportStub::describe(fullscreenCalls(out, since)).c_str());
    };

    if (phaseSelected("fullscreen-report")) {
        const QString out = QStringLiteral("DP-FULL");
        const bool up = becomeDaemon(true);
        Scene scene = harness.settled(out);
        if (!up) {
            notVerified("the fullscreen-report phase", "the stub could not give up and retake the bus name");
        } else if (ready(scene, "the fullscreen-report phase")) {
            QQuickItem* item = scene.renderer;
            // GOAL: P4.397 -- a fullscreen window over the screen is reported as SetOutputFullscreen(name, true),
            //       once, and its end as (name, false), once; it changes neither the maximized report nor, with
            //       a daemon that takes this one, the screen's visibility; and a maximized window sends none.
            // WHY-THIS-SHAPE: each change is set twice and a whole turn is given before counting, so a repeat is
            //       seen; the visibility is read within kPaintWatchFloorMs of the scene's last arming, before the
            //       paint watch can report the dark offscreen window by itself.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-report, in backend/kde/wallpaperx_item.cpp: reportFullscreen() deleted
            //       from setDesktopCovered, and called twice there -> "a fullscreen window is reported once
            //       ..." each; `setWindowMaximized(covered);` added there -> "... changes nothing in the window
            //       report"; hiddenByState's `daemonLacksFullscreen() &&` dropped -> "... does not hide the
            //       screen from a daemon told of it"; `setDesktopCovered(maximized);` added to
            //       setWindowMaximized -> "a maximized window is reported as maximized and as no fullscreen
            //       one".
            std::size_t mark = stub.mark();
            item->setProperty("windowMaximized", true);
            pumpFor(kTurnMs);
            checkSent(sentSince(out, mark).empty() && !stub.calls(kFocus, out, mark).empty(),
                      "a maximized window is reported as maximized and as no fullscreen one", out, mark);
            // Back, so that one reported with the cover would be a change.
            item->setProperty("windowMaximized", false);
            pumpFor(kTurnMs);
            mark = stub.mark();
            item->setProperty("desktopCovered", true);
            item->setProperty("desktopCovered", true);
            pumpFor(kTurnMs);
            const std::vector<ReportStub::Call> first = fullscreenCalls(out, mark);
            checkSent(first.size() == 1 && first[0].args.size() == 2 && first[0].args[0].typeId() == QMetaType::QString &&
                          first[0].args[1].typeId() == QMetaType::Bool && first[0].args[1].toBool(),
                      "a fullscreen window is reported once, as SetOutputFullscreen(name, true)", out, mark);
            check(stub.calls(kFocus, out, mark).empty(), "a fullscreen window changes nothing in the window report");
            check(stub.calls(kVisible, out, mark).empty(), "a fullscreen window does not hide the screen from a daemon told of it");
            mark = stub.mark();
            item->setProperty("desktopCovered", false);
            item->setProperty("desktopCovered", false);
            pumpFor(kTurnMs);
            checkSent(sentSince(out, mark) == "F", "and its end once, as SetOutputFullscreen(name, false)", out, mark);

            // GOAL: P4.397 -- a daemon that takes the name over is told of a fullscreen window that has not
            //       changed, before its size report is even sent: one started during a game must hear it at once.
            // WHY-THIS-SHAPE: the size report's success would send it as well, so the order against the first
            //       SetOutputSize is what grades the report at the arrival.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-report: reportFullscreen() deleted from the DaemonWatch::replaced
            //       handler in WallpaperXItem::connectToDaemon (backend/kde/wallpaperx_item.cpp) -> this line
            //       red: the size report's success still sent it, too late.
            item->setProperty("desktopCovered", true);
            const bool told = settlesFullscreen(out, mark, true, kArrivalLimitMs);
            mark = stub.mark();
            const bool restarted = wallpaperx::testing::restartDaemonName(bus);
            const bool sized = pumpUntil([&] { return !stub.calls(kSize, out, mark).empty(); }, kArrivalLimitMs);
            const std::vector<ReportStub::Call> again = fullscreenCalls(out, mark);
            if (!told || !restarted || !sized) {
                notVerified("the fullscreen-report phase's new-daemon step", "the window was not reported first, the name could not be "
                                                                             "retaken, or no size report followed");
            } else {
                checkSent(!again.empty() && again[0].args.value(1).toBool() && again[0].atMs <= stub.calls(kSize, out, mark)[0].atMs &&
                              sentSince(out, mark).find('F') == std::string::npos,
                          "a new daemon is told of the fullscreen window before the screen's size", out, mark);
            }
            pumpFor(kTurnMs);

            // GOAL: P4.397 -- the report is withdrawn when the item leaves the screen, given again when it comes
            //       back, moved to the new name when the screen is renamed, and withdrawn when the item goes.
            // WHY-THIS-SHAPE: the window stays over the screen throughout, so only the item's own leaving can
            //       send the false; each step starts from an accepted true. The item alone is deleted: deleting
            //       the scene takes it off the screen first, which the first step already grades.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-report, in backend/kde/wallpaperx_item.cpp, reportFullscreen() deleted
            //       from: updateOnScreen's off-screen branch -> the first line red; its on-screen branch ->
            //       "and coming back ..."; setOutput for `left` -> "... withdrawn under the old name";
            //       setOutput for the new name and reportSize's success branch together, since each alone
            //       leaves the other -> "and given under the new one"; the destructor -> "an item destroyed
            //       ...".
            mark = stub.mark();
            item->setVisible(false);
            checkSent(settlesFullscreen(out, mark, false, kArrivalLimitMs), "an item leaving the screen withdraws its report", out, mark);
            mark = stub.mark();
            item->setVisible(true);
            checkSent(settlesFullscreen(out, mark, true, kArrivalLimitMs), "and coming back gives it again", out, mark);
            const QString renamed = QStringLiteral("DP-FULL-NEW");
            mark = stub.mark();
            item->setProperty("output", renamed);
            const bool leftOld = settlesFullscreen(out, mark, false, kArrivalLimitMs);
            checkSent(leftOld, "a renamed screen's report is withdrawn under the old name", out, mark);
            checkSent(settlesFullscreen(renamed, mark, true, kArrivalLimitMs), "and given under the new one", renamed, mark);
            pumpFor(kTurnMs);
            mark = stub.mark();
            delete scene.renderer;
            checkSent(settlesFullscreen(renamed, mark, false, kArrivalLimitMs), "an item destroyed withdraws its report", renamed, mark);
        }
    }

    if (phaseSelected("fullscreen-two-items")) {
        // GOAL: P4.397 -- while another item on the same screen says a fullscreen window is there, one that
        //       leaves the screen, is renamed or is destroyed withdraws nothing: no false is ever sent. Once
        //       the other's window ends too, one is.
        // WHY-THIS-SHAPE: the one that goes is the older item, so an answer taken from the first on the list is
        //       seen; a false inside the burst is enough to fail, not only a false at its end, since the daemon
        //       acts on each. The second item's end follows in each round, so the silence is of an item that
        //       does report.
        // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
        //       --phase fullscreen-two-items, in backend/kde/wallpaperx_item.cpp: FullscreenReports::report()
        //       asking only the first item of g_items -> the lines for leaving the screen and for being renamed
        //       red; the destructor's report sent as a plain false -> the line for being destroyed.
        // COVERAGE-ASSERT: three ways of going, each graded or the phase reported not verified.
        const bool up = becomeDaemon(true);
        int ways = 0;
        for (const char* way : {"leaving the screen", "being renamed", "being destroyed"}) {
            const QString out = QStringLiteral("DP-TWO-%1").arg(ways);
            Scene first = harness.settled(out);
            Scene second = harness.make(out + QStringLiteral("-b"));
            if (!up || !ready(first, "the fullscreen-two-items phase") || !ready(second, "the fullscreen-two-items phase")) break;
            second.renderer->setProperty("output", out);
            first.renderer->setProperty("desktopCovered", true);
            second.renderer->setProperty("desktopCovered", true);
            const bool covered = settlesFullscreen(out, 0, true, kArrivalLimitMs);
            pumpFor(kTurnMs * 2);
            std::size_t mark = stub.mark();
            if (ways == 0) first.renderer->setVisible(false);
            else if (ways == 1) first.renderer->setProperty("output", out + QStringLiteral("-elsewhere"));
            else delete first.renderer;
            pumpFor(kTurnMs * 2);
            const std::string kept = sentSince(out, mark);
            mark = stub.mark();
            second.renderer->setProperty("desktopCovered", false);
            const bool ended = settlesFullscreen(out, mark, false, kArrivalLimitMs);
            if (!covered) {
                notVerified("the fullscreen-two-items phase", "the two items' report was never accepted");
                break;
            }
            const std::string line = std::string("an item ") + way + " withdraws nothing while another on the screen is covered";
            check(kept.find('F') == std::string::npos, line.c_str());
            if (kept.find('F') != std::string::npos) std::fprintf(stderr, "  it sent %s\n", kept.c_str());
            checkSent(ended, "and the last covered item's end is reported", out, mark);
            ++ways;
        }
        if (ways != 3) notVerified("the fullscreen-two-items phase", "only " + std::to_string(ways) + " of 3 ways were graded");
    }

    if (phaseSelected("fullscreen-retry")) {
        const QString out = QStringLiteral("DP-FULL-RETRY");
        const QString other = QStringLiteral("DP-FULL-RETRY-B");
        const bool up = becomeDaemon(true);
        Scene scene = harness.settled(out);
        Scene beside = harness.settled(other);
        if (!up) {
            notVerified("the fullscreen-retry phase", "the stub could not give up and retake the bus name");
        } else if (ready(scene, "the fullscreen-retry phase") && ready(beside, "the fullscreen-retry phase")) {
            pumpFor(kTurnMs);
            // GOAL: P4.398 -- a refused report is sent again after a wait that doubles, until it is taken, and
            //       then no more; and another screen's refused report waits its own 2 s, not this one's 4 s.
            // WHY-THIS-SHAPE: the other screen is refused at the start of this one's 4 s wait, so a wait shared
            //       by the screens sends it too late (4 s) or sends this one too early (2 s). Lower bounds are what
            //       a timer cannot beat; the one upper bound is the longer wait itself.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-retry, in FullscreenReports::answered()
            //       (backend/kde/wallpaperx_item.cpp): the wait not doubled (`pending->refusals++` made 0), and
            //       the repeat never sent -> the first line red each; one refusal count shared by every screen
            //       -> "another screen's refused report ...".
            std::size_t mark = stub.mark();
            stub.refuseNext(kFullscreen, out, kRenderFailed);
            stub.refuseNext(kFullscreen, out, kRenderFailed);
            scene.renderer->setProperty("desktopCovered", true);
            const bool second = pumpUntil([&] { return fullscreenCalls(out, mark).size() >= 2; }, kArrivalLimitMs);
            pumpFor(kTurnMs);
            stub.refuseNext(kFullscreen, other, kRenderFailed);
            beside.renderer->setProperty("desktopCovered", true);
            const bool taken = settlesFullscreen(out, mark, true, kBackoffLimitMs);
            const std::vector<ReportStub::Call> calls = fullscreenCalls(out, mark);
            checkSent(second && taken && calls.size() == 3 && calls[1].atMs - calls[0].atMs >= kRetryFloorMs &&
                          calls[2].atMs - calls[1].atMs >= 2 * kRetryFloorMs && sentSince(out, mark) == "TTT",
                      "a report refused twice is sent again after 2 s and then 4 s", out, mark);
            const std::vector<ReportStub::Call> besides = fullscreenCalls(other, mark);
            checkSent(besides.size() == 2 && besides[1].error.isEmpty() && besides[1].atMs - besides[0].atMs >= kRetryFloorMs &&
                          calls.size() == 3 && besides[1].atMs < calls[2].atMs,
                      "another screen's refused report keeps its own 2 s wait", other, mark);
            const std::size_t settled = stub.mark();

            // GOAL: P4.398 -- a newer report replaces a refused one: nothing is sent when the refused one's
            //       wait ends.
            // WHY-THIS-SHAPE: the withdrawal is made inside the refused report's wait and taken at once, then
            //       two base waits pass: the old repeat would have come in the first. The other screen's silence
            //       over the same span is the "and then no more" of the goal above.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-retry, in FullscreenReports::answered()
            //       (backend/kde/wallpaperx_item.cpp): the repeat sent whatever the number of the last report
            //       -> "a newer report replaces ..." red; a taken report sent again after 2 s -> "and a report
            //       once taken ...".
            // A turn after each answer, so the item has read it: until then the earlier refusals still count,
            // and the wait below would be the 8 s one, past what is watched.
            pumpFor(kTurnMs);
            scene.renderer->setProperty("desktopCovered", false);
            static_cast<void>(settlesFullscreen(out, settled, false, kArrivalLimitMs));
            pumpFor(kTurnMs);
            mark = stub.mark();
            stub.refuseNext(kFullscreen, out, kRenderFailed);
            scene.renderer->setProperty("desktopCovered", true);
            const bool refused = pumpUntil([&] { return !fullscreenCalls(out, mark).empty(); }, kArrivalLimitMs);
            pumpFor(kTurnMs);
            scene.renderer->setProperty("desktopCovered", false);
            pumpFor(4500);
            checkSent(refused && sentSince(out, mark) == "TF", "a newer report replaces the refused one: its repeat never comes", out, mark);
            checkSent(fullscreenCalls(other, settled).empty(), "and a report once taken is not sent again", other, settled);

            // GOAL: P4.398 -- a withdrawal the daemon refuses is sent again although the item that owed it is
            //       gone: left standing, the daemon would hold the screens still for a window nobody reports.
            // WHY-THIS-SHAPE: the item is destroyed, so nothing but the process can hold the retry.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-retry: the repeat in FullscreenReports::answered()
            //       (backend/kde/wallpaperx_item.cpp) sent only while an item still names the screen -> this
            //       line red.
            mark = stub.mark();
            scene.renderer->setProperty("desktopCovered", true);
            const bool on = settlesFullscreen(out, mark, true, kArrivalLimitMs);
            pumpFor(kTurnMs);
            mark = stub.mark();
            stub.refuseNext(kFullscreen, out, kRenderFailed);
            delete scene.renderer;
            const bool withdrawn = settlesFullscreen(out, mark, false, kArrivalLimitMs);
            checkSent(on && withdrawn && sentSince(out, mark) == "FF", "a destroyed item's refused withdrawal is sent again", out, mark);

            // GOAL: P4.398 -- a report refused because the daemon does not know the screen's name yet is sent
            //       again once it does.
            // WHY-THIS-SHAPE: no timer may do it, so a span longer than the retry passes first; ConfigChanged is
            //       how the daemon says a screen was named.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-retry: `item->forgetSizeReport();` deleted from
            //       FullscreenReports::answered() (backend/kde/wallpaperx_item.cpp) -> this line red.
            mark = stub.mark();
            stub.refuseNext(kFullscreen, other, kUnknownOutput);
            beside.renderer->setProperty("desktopCovered", false);
            pumpFor(2500);
            const std::string waited = sentSince(other, mark);
            const bool announced = wallpaperx::testing::announceConfigChanged(bus);
            const bool named = settlesFullscreen(other, mark, false, kArrivalLimitMs);
            checkSent(waited == "F" && announced && named, "a report for a screen not named yet is sent once it is named", other, mark);
            std::fprintf(stderr, "  %s: %s\n  %s: %s\n", qPrintable(out), ReportStub::describe(fullscreenCalls(out, 0)).c_str(),
                         qPrintable(other), ReportStub::describe(fullscreenCalls(other, 0)).c_str());
        }
    }

    if (phaseSelected("fullscreen-older")) {
        const QString out = QStringLiteral("DP-FULL-OLDER");
        const bool up = becomeDaemon(false);
        Scene scene = harness.make(out);
        if (!up) {
            notVerified("the fullscreen-older phase", "the stub could not give up and retake the bus name");
        } else if (ready(scene, "the fullscreen-older phase")) {
            QQuickItem* item = scene.renderer;
            // GOAL: P4.398 -- a screen already covered when the daemon answers that it does not know the call is
            //       reported hidden there and then, as before the call existed.
            // WHY-THIS-SHAPE: covered before the screen is named, so nothing but that answer can hide it: the
            //       cover phase's items learn it first; and its size refused for good, since the size report's
            //       success sends the visibility too. Within kPaintWatchFloorMs, before the paint watch's own
            //       dark report.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-older: hiddenByStateChanged() not called for the items found shown in
            //       FullscreenReports::answered() (backend/kde/wallpaperx_item.cpp) -> this line red.
            const std::size_t start = stub.mark();
            stub.refuseAlways(kSize, out, kInvalidArgs);
            item->setProperty("desktopCovered", true);
            item->setProperty("output", out);
            check(pumpUntil([&] { return holdsHidden(stub, out, start); }, kPaintWatchFloorMs),
                  "a covered screen is reported hidden once the daemon turns out to be older");

            // GOAL: P4.398 -- and the older daemon is not asked again, however often windows change.
            // WHY-THIS-SHAPE: counted from the first answer, over changes that each send a report to a daemon
            //       that takes them; three full seconds, past the retry a refusal would have had.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-older: `|| daemonLacksIt()` deleted from FullscreenReports::report()
            //       (backend/kde/wallpaperx_item.cpp) -> this line red.
            pumpFor(kTurnMs);
            const std::size_t asked = stub.declinedFullscreen.size();
            for (const bool covered : {false, true, false, true}) {
                item->setProperty("desktopCovered", covered);
                pumpFor(kTurnMs);
            }
            pumpFor(2500);
            check(asked >= 1 && stub.declinedFullscreen.size() == asked, "an older daemon is not asked again");
            if (stub.declinedFullscreen.size() != asked) {
                std::fprintf(stderr, "  asked %zu time(s) at first, %zu in the end\n", asked, stub.declinedFullscreen.size());
            }

            // GOAL: P4.398 -- the daemon that replaces it is told at once, though nothing has changed.
            // WHY-THIS-SHAPE: within 1.5 s, under the shortest retry, and before the size report as in the
            //       fullscreen-report phase.
            // CONTROL: control_batch.sh, 2026-12-13 (T47a), each alone, reverted (bytes restored, green again),
            //       --phase fullscreen-older: `m_lacking = false;` deleted from FullscreenReports' constructor
            //       (backend/kde/wallpaperx_item.cpp) -> this line red.
            stub.knowsFullscreen = true;
            const std::size_t mark = stub.mark();
            const bool replaced = wallpaperx::testing::restartDaemonName(bus);
            if (!replaced) {
                notVerified("the fullscreen-older phase's replacement step", "the stub could not give up and retake the bus name");
            } else {
                checkSent(settlesFullscreen(out, mark, true, 1500) &&
                              (stub.calls(kSize, out, mark).empty() || fullscreenCalls(out, mark)[0].atMs <= stub.calls(kSize, out, mark)[0].atMs),
                          "the daemon replacing an older one is told of the fullscreen window at once", out, mark);
            }
        }
    }

    if (phaseSelected("displays-unknown")) {
        // GOAL: P4.470 -- a plugin that cannot know the displays' state tells each daemon so, with an empty report:
        //       one that is starting loads no picture until it has heard.
        // WHY-THIS-SHAPE: this process is not on Wayland, which is one of the ways it cannot know. After a change of
        //       daemon, as the first report went out with the process's first item.
        // CONTROL: control_batch.sh 2026-12-16 (T56a), --phase displays-unknown, restored green: DisplaySleep::tell()
        //       (backend/kde/wallpaperx_item.cpp) sending no empty report at all -> "FAIL: a plugin that cannot know".
        stub.sleepReports.clear();
        Scene scene = harness.settled(QStringLiteral("DP-UNKNOWN"));
        if (!wallpaperx::testing::restartDaemonName(bus)) {
            notVerified("the displays-unknown phase", "the stub could not give up and retake the bus name");
        } else if (ready(scene, "the displays-unknown phase")) {
            check(pumpUntil([&] { return !stub.sleepReports.empty() && stub.sleepReports.back().isEmpty(); }, kArrivalLimitMs),
                  "a plugin that cannot know the displays' state says so to a new daemon");
        }
    }

    if (phaseSelected("stopped-reason")) {
        const QString out = QStringLiteral("DP-STOPPED");
        // GOAL: P4.415, P4.399 -- an item with no picture says what the daemon answers now: only that there is none
        //       yet while a daemon is starting, that it is stopped for now once the daemon reports the stop,
        //       the daemon's own words once the stop has ended, and a failed load's error when that is announced.
        // WHY-THIS-SHAPE: one item through all of them, each text awaited before the next step, so every one has
        //       to replace the one before. Nothing announces a picture, which would have the item ask anyway: each
        //       change of answer is followed by the one thing the item is to ask again at, and by nothing else.
        // CONTROL: control_batch.sh, 2026-12-13 (T48b), each alone, reverted (bytes restored, green again),
        //       --phase stopped-reason, in backend/kde/wallpaperx_item.cpp: takeFrameReply naming a fullscreen
        //       application whatever `m_stopped` says -> "blames no application while the daemon is starting" red;
        //       the fetch deleted from setStopped -> "says it is shown once no application is fullscreen" red, as
        //       the check below was named until its text changed, and red again 2026-12-16 (T56a), as was the first;
        //       made only where a stop begins -> "says what the daemon says now once the stop has ended" red; the
        //       fetch deleted from onConfigChanged -> "says why a load failed once that is announced" red.
        Scene scene = harness.settled(out);
        if (ready(scene, "the stopped-reason phase")) {
            const auto reason = [&] { return scene.renderer->property("unavailableReason").toString(); };
            const auto says = [&](const QString& want, const char* what) {
                const bool said = pumpUntil([&] { return reason() == want; }, kArrivalLimitMs);
                check(said, what);
                if (!said) std::fprintf(stderr, "  it says \"%s\"\n", qPrintable(reason()));
                return said;
            };
            const QString usual = stub.frameMessage;
            const QString stopped = QStringLiteral("io.wallpaperx.Daemon.Error.Stopped");
            const QString usualError = stub.frameError;
            const bool first = pumpUntil([&] { return reason() == usual; }, kArrivalLimitMs);
            stub.frameError = stopped;
            if (!first || !wallpaperx::testing::restartDaemonName(bus)) {
                notVerified("the stopped-reason phase", "the stub's usual refusal never showed, or its name could not be retaken");
            } else if (says(QStringLiteral("WallpaperX has no frame for this screen yet."),
                            "an item with no picture blames no application while the daemon is starting")) {
                // As main.qml sets it from /config.
                scene.renderer->setProperty("stopped", true);
                says(QStringLiteral("This wallpaper is stopped for now and comes back by itself."),
                     "an item with no picture says it is stopped for now");
                stub.frameError = usualError;
                scene.renderer->setProperty("stopped", false);
                says(usual, "and says what the daemon says now once the stop has ended");
                stub.frameError = kRenderFailed;
                stub.frameMessage = QStringLiteral("this stub could not load the file");
                if (!wallpaperx::testing::announceConfigChanged(bus)) {
                    notVerified("the stopped-reason phase's failed load", "the stub could not send ConfigChanged");
                } else {
                    says(stub.frameMessage, "and says why a load failed once that is announced");
                }
            }
            stub.frameError = usualError;
            stub.frameMessage = usual;
        }
    }
    if (stub.knowsFullscreen && !becomeDaemon(false)) {
        notVerified("the phases after the fullscreen ones", "the stub could not give up and retake the bus name");
    }

    // Last: it moves the process's focus away from the window every other phase's item is in.
    if (phaseSelected("shell-focus")) {
        const QString out = QStringLiteral("DP-SHELL");
        Scene scene = harness.settled(out);
        const QList<QScreen*> screens = QGuiApplication::screens();
        const auto focusedOn = [](QWindow* w) { return pumpUntil([w] { return QGuiApplication::focusWindow() == w; }, kArrivalLimitMs); };
        const auto lastFocus = [&](std::size_t since) {
            const std::vector<ReportStub::Call> calls = stub.calls(kFocus, out, since);
            return calls.empty() ? QString() : calls.back().args.value(1).toString();
        };
        const auto settlesOn = [&](std::size_t since, const QString& focus) {
            pumpUntil([&] { return lastFocus(since) == focus; }, kArrivalLimitMs);
            pumpFor(kTurnMs);
            return lastFocus(since) == focus;
        };
        QWindow panel;
        QWindow popup;
        panel.setScreen(screens.value(0));
        panel.setGeometry(20, 400, 200, 40);
        popup.setScreen(screens.value(1));
        popup.setGeometry(1300, 400, 200, 40);
        window.requestActivate();
        if (screens.size() != 2) {
            notVerified("the shell-focus phase", "the offscreen platform did not come up with two screens");
        } else if (!ready(scene, "the shell-focus phase") || !focusedOn(&window) || window.screen() != screens.value(0)) {
            notVerified("the shell-focus phase", "the item's own window could not be focused on the first screen");
        } else {
            // GOAL: S15.981 -- another window of this process focused on the item's screen reports
            //       "desktop"; an application window (windowFocused) still wins with "window".
            // CONTROL: via control_batch.sh 2026-10-27, in sendWindowReport (backend/kde/wallpaperx_item.cpp):
            //       `|| report.windows.shellFocused` dropped -> the first line red; shellFocused tested
            //       before focused -> "FAIL: and an application window still wins with "window"". Reverted.
            std::size_t mark = stub.mark();
            panel.show();
            panel.requestActivate();
            if (!focusedOn(&panel)) {
                notVerified("the shell-focus phase", "the stand-in panel never took the focus");
            } else {
                check(settlesOn(mark, QStringLiteral("desktop")),
                      "a window of this process focused on the item's screen reports \"desktop\"");
                mark = stub.mark();
                scene.renderer->setProperty("windowFocused", true);
                check(settlesOn(mark, QStringLiteral("window")), "and an application window still wins with \"window\"");
                scene.renderer->setProperty("windowFocused", false);
                pumpFor(kTurnMs);
            }
            panel.hide();
            window.requestActivate();
            const bool home = focusedOn(&window) && settlesOn(0, QStringLiteral("none"));
            // Marked once the last report is "none": calls on one connection arrive in order, so a late
            // "desktop" from the panel step is already behind it, and the scan below sees only the popup's.
            mark = stub.mark();
            // GOAL: S15.981 -- one focused on the other screen leaves this one "none", and one whose screen
            //       becomes this one only after it has the focus (a popup Wayland places late) reports "desktop".
            // CONTROL: via control_batch.sh 2026-10-27, in WallpaperXItem::updateShellFocus
            //       (backend/kde/wallpaperx_item.cpp): `&& focus->screen() == own->screen()` dropped -> the
            //       first line red; the screenChanged connect deleted -> the second line red. Reverted. The first
            //       re-run 2026-10-28 with the mark moved after the settle: still red (with the second).
            popup.show();
            popup.requestActivate();
            if (!home || !focusedOn(&popup) || popup.screen() != screens.value(1)) {
                notVerified("the shell-focus phase's other-screen steps", "the focus did not come home, or the popup "
                                                                          "was not focused on the second screen");
            } else {
                pumpFor(kTurnMs);
                bool claimed = false;
                for (const ReportStub::Call& call : stub.calls(kFocus, out, mark)) {
                    if (call.args.value(1).toString() != QLatin1String("none")) claimed = true;
                }
                check(!claimed && settlesOn(0, QStringLiteral("none")), "a window focused on the other screen leaves this one \"none\"");
                mark = stub.mark();
                popup.setGeometry(300, 400, 200, 40);
                const bool moved = pumpUntil([&] { return popup.screen() == screens.value(0); }, kArrivalLimitMs);
                if (!moved || QGuiApplication::focusWindow() != &popup) {
                    notVerified("the shell-focus phase's late-screen step", "the offscreen platform did not move the "
                                                                            "focused popup onto the first screen");
                } else {
                    check(settlesOn(mark, QStringLiteral("desktop")),
                          "a focused window whose screen becomes this one afterwards reports \"desktop\"");
                }
            }
            std::fprintf(stderr, "  %s: %s\n", qPrintable(out), ReportStub::describe(stub.callsFor(out)).c_str());
        }
        popup.hide();
        panel.hide();
    }

    if (wallpaperx::testing::reportCheckFailures()) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
