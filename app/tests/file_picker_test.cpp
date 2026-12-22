// SPDX-License-Identifier: GPL-3.0-or-later

// app/file_picker.cpp against a stand-in for the desktop portal, on the private bus dbus-run-session gives the entry, which can
// start nothing. Goals S15.1344, S15.1345 and S15.1376 in GOALS.md. The window is a child of the app's only under Wayland, so that is not
// graded here.

#include "fake_kscreen.h"
#include "file_picker.h"
#include "wpx_fixtures.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVirtualObject>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QWindow>
#include <qpa/qwindowsysteminterface.h>

#include <atomic>

#include <dlfcn.h>
#include <time.h>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::harnessFailure;

namespace {

// How far this program's clock is ahead of the computer's.
std::atomic<int> g_aheadS{0};

} // namespace

// What every timer here goes by, Qt's and the bus library's.
extern "C" int clock_gettime(clockid_t clock, timespec* now) noexcept {
    static const auto real = reinterpret_cast<int (*)(clockid_t, timespec*)>(::dlsym(RTLD_NEXT, "clock_gettime"));
    const int result = real(clock, now);
    if (result == 0 && clock == CLOCK_MONOTONIC) now->tv_sec += g_aheadS.load();
    return result;
}

namespace {

constexpr int kWaitMs = 5000;
const QString kService = QStringLiteral("org.freedesktop.portal.Desktop");

// Takes requests as the portal does. A request answered with its name stands for a window it opened.
class FakePortal : public QDBusVirtualObject {
public:
    enum class Way { Opens, OpensUnderOldName, Refuses, NoReply, Silent };

    explicit FakePortal(Way way) : m_way(way), m_name(QStringLiteral("portal%1").arg(++s_made)), m_bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, m_name)) {
        m_ok = m_bus.registerVirtualObject(QStringLiteral("/org/freedesktop/portal/desktop"), this, QDBusConnection::SubPath) && m_bus.registerService(kService);
    }
    ~FakePortal() override { leave(); }
    // Off the bus, as when its program dies.
    void leave() {
        if (m_ok) {
            m_bus.unregisterService(kService);
            m_bus.unregisterObject(QStringLiteral("/org/freedesktop/portal/desktop"));
            QDBusConnection::disconnectFromBus(m_name);
            m_ok = false;
        }
    }
    bool ok() const { return m_ok; }
    int windows() const { return m_windows; }
    // Its last window is on the screen: opened, and neither ended by it nor closed by the app.
    bool showing() const { return m_showing; }
    int requests() const { return int(m_options.size()); }
    const QVariantMap& options() const { return m_options.back(); }

    void respond(uint response, const QStringList& uris = {}) {
        QDBusMessage signal = QDBusMessage::createSignal(m_request, QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"));
        signal << response << QVariantMap{{QStringLiteral("uris"), uris}};
        m_showing = false;
        m_bus.send(signal);
    }
    // Way::Silent's answer, with the window it opens then.
    void answer() {
        ++m_windows;
        m_showing = true;
        m_bus.send(m_asked.createReply(QVariant::fromValue(QDBusObjectPath(m_request))));
    }

    QString introspect(const QString&) const override { return {}; }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
        if (message.member() == u"Close" && message.path() == m_request) {
            m_showing = false;
            connection.send(message.createReply());
            return true;
        }
        if (message.member() != u"OpenFile") {
            return false;
        }
        m_options.append(qdbus_cast<QVariantMap>(message.arguments().value(2)));
        const QString sender = message.service().mid(1).replace(u'.', u'_');
        const QString token = m_way == Way::OpensUnderOldName ? QStringLiteral("old") : m_options.back().value(QStringLiteral("handle_token")).toString();
        m_request = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token);
        switch (m_way) {
        case Way::Opens:
        case Way::OpensUnderOldName:
            ++m_windows;
            m_showing = true;
            connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(m_request))));
            break;
        case Way::Refuses:
            connection.send(message.createErrorReply(QStringLiteral("org.freedesktop.DBus.Error.UnknownMethod"), QStringLiteral("no such interface")));
            break;
        case Way::NoReply:
            connection.send(message.createErrorReply(QStringLiteral("org.freedesktop.DBus.Error.NoReply"), QStringLiteral("lost")));
            break;
        case Way::Silent:
            message.setDelayedReply(true);
            m_asked = message;
            break;
        }
        return true;
    }

private:
    inline static int s_made = 0;
    Way m_way;
    QString m_name;
    QDBusConnection m_bus;
    bool m_ok = false;
    int m_windows = 0;
    bool m_showing = false;
    QDBusMessage m_asked;
    QString m_request;
    QList<QVariantMap> m_options;
};

// The app's window, with the focus or without. The offscreen platform gives the focus with the window but never takes it
// away, so that is said to Qt as a platform says it.
class AppWindow {
public:
    AppWindow() { m_window.resize(200, 100); }
    bool focus(bool on) {
        if (on) {
            m_window.show();
            m_window.requestActivate();
        } else {
            QWindowSystemInterface::handleFocusWindowChanged<QWindowSystemInterface::SynchronousDelivery>(nullptr);
        }
        // This window too: the state may still be the one before it.
        return waitUntil([this, on] {
            return (QGuiApplication::applicationState() == Qt::ApplicationActive) == on && (QGuiApplication::focusWindow() == &m_window) == on;
        }, kWaitMs);
    }
    QWindow* window() { return &m_window; }

private:
    QWindow m_window;
};

struct Heard {
    FilePicker picker;
    int unavailable = 0;
    QList<QList<QUrl>> chosen;
    Heard() {
        QObject::connect(&picker, &FilePicker::unavailable, [this] { ++unavailable; });
        QObject::connect(&picker, &FilePicker::chosen, [this](const QList<QUrl>& files) { chosen.append(files); });
    }
};

const QStringList kFilters{QStringLiteral("Videos (*.mp4 *.webm)"), QStringLiteral("Pictures (*.png)")};

// S15.1344
void oneWindow() {
    enum class Then { Nothing, Chosen, Closed, EndedOtherwise, Dies };
    struct Case {
        const char* what;
        bool portal;
        FakePortal::Way way;
        // Whether the app still has the focus when `then` comes: no window took it.
        bool focus;
        Then then;
        // Windows in all: the portal's, and Qt's, which opens at unavailable().
        int portals;
        int qts;
    };
    using Way = FakePortal::Way;
    const Case cases[] = {
        {"no portal", false, Way::Opens, true, Then::Nothing, 0, 1},
        {"a portal that has no file window", true, Way::Refuses, true, Then::Nothing, 0, 1},
        {"a portal whose answer is lost, no window seen", true, Way::NoReply, true, Then::Nothing, 0, 1},
        {"a portal whose answer is lost, another program in use", true, Way::NoReply, false, Then::Nothing, 0, 1},
        {"files chosen", true, Way::Opens, false, Then::Chosen, 1, 0},
        {"files chosen, through an old portal", true, Way::OpensUnderOldName, false, Then::Chosen, 1, 0},
        {"closed by the user", true, Way::Opens, false, Then::Closed, 1, 0},
        {"closed by the user, who never left the app", true, Way::Opens, true, Then::Closed, 1, 0},
        {"closed by its title bar", true, Way::Opens, false, Then::EndedOtherwise, 1, 0},
        {"it failed before a window was seen", true, Way::Opens, true, Then::EndedOtherwise, 1, 1},
        {"the portal died before a window was seen", true, Way::Silent, true, Then::Dies, 0, 1},
        {"the portal died before it answered, another program in use", true, Way::Silent, false, Then::Dies, 0, 1},
        {"the portal died once it had answered, no window seen", true, Way::Opens, true, Then::Dies, 1, 1},
        {"the portal died with its window up", true, Way::Opens, false, Then::Dies, 1, 0},
    };
    int graded = 0;
    for (const Case& c : cases) {
        std::optional<FakePortal> portal;
        if (c.portal) portal.emplace(c.way);
        AppWindow app;
        Heard heard;
        if ((portal && !portal->ok()) || !app.focus(true)) {
            harnessFailure(std::string("S15.1344: ") + c.what + ": the stand-in portal or the window's focus could not be had");
            continue;
        }
        // The focus goes before the lost answer comes.
        const bool early = !c.focus && c.way == Way::NoReply;
        const bool ready = !early || app.focus(false);
        heard.picker.open(app.window(), QStringLiteral("Import"), kFilters);
        // Pressed again at once, and again below, while it is open.
        heard.picker.open(app.window(), QStringLiteral("Import"), kFilters);
        const bool asked = !portal || waitUntil([&] { return portal->requests() > 0; }, kWaitMs);
        pump(50);
        const bool stays = c.then != Then::Nothing;
        const bool open = heard.picker.isOpen();
        if (!ready || !asked || (!early && !c.focus && !app.focus(false))) {
            harnessFailure(std::string("S15.1344: ") + c.what + ": the portal was never asked, or the focus not lost");
            continue;
        }
        if (stays) heard.picker.open(app.window(), QStringLiteral("Import"), kFilters);
        const QStringList uris{QStringLiteral("file:///home/a%20b/c%23.mp4"), QStringLiteral("file:///tmp/two.png")};
        switch (c.then) {
        case Then::Nothing: break;
        case Then::Chosen: portal->respond(0, uris); break;
        case Then::Closed: portal->respond(1); break;
        case Then::EndedOtherwise: portal->respond(2); break;
        case Then::Dies: portal->leave(); break;
        }
        const bool ended = waitUntil([&] { return !heard.picker.isOpen(); }, kWaitMs);
        pump(100);
        const int requests = portal ? portal->requests() : 0;
        // GOAL: S15.1344 -- one press of Import opens one window for choosing files, whatever the portal does: where it opens none,
        //       Qt's opens in its place; where its window was seen, ended or not, no second comes; one the user closed is not
        //       opened again.
        // WHY-THIS-SHAPE: every way an answer can come is a row, each with the focus as the desktop would leave it. A request is
        //       answered before its window opens, so with none given there is no window whoever has the focus; after one, the focus
        //       is all that tells a failure from a close. Windows are counted, so none and two are both red.
        // CONTROL: test7b-kit, control_batch.sh 2026-12-22, app/file_picker.cpp, each reverted: onResponse()'s `&& m_step ==
        //       Step::Asked` deleted -> red on closed by its title bar; its `response > 1` made `response > 2` -> red on it failed
        //       before a window was seen; the owner's change always giveUp() -> red on died with its window up, always close() ->
        //       red on died once it had answered, its `&& !m_unanswered.isActive()` deleted -> red on died before it answered,
        //       another program in use; a refused call always close() -> red on no portal, or with Showing alone -> red on the
        //       lost answer with another program in use; the application-state connection doing nothing -> red on closed by its
        //       title bar; the old portal's listen() deleted -> red on the old portal; open()'s test of isOpen() deleted -> red,
        //       "the portal was asked 2 times".
        expect(open == stays && ended && requests == (c.portal ? 1 : 0) && heard.unavailable == c.qts
                   && (portal ? portal->windows() : 0) == c.portals,
               QStringLiteral("S15.1344: %1: open meanwhile %2, ended %3; the portal was asked %4 times and opened %5, Qt's opened %6 times, wanted %7")
                   .arg(QLatin1StringView(c.what)).arg(open).arg(ended).arg(requests).arg(portal ? portal->windows() : 0).arg(heard.unavailable).arg(c.qts));
        // GOAL: S15.1345 -- what was chosen comes once, every file of it, named as it is on the disk; nothing comes otherwise.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, file_picker.cpp, reverted: QUrl::fromEncoded(uri.toUtf8()) made
        //       QUrl::fromLocalFile(uri) -> red, "S15.1345: files chosen gave".
        QStringList paths;
        for (const QList<QUrl>& files : std::as_const(heard.chosen)) {
            for (const QUrl& url : files) paths.append(url.toLocalFile());
        }
        const QStringList want = c.then == Then::Chosen ? QStringList{QStringLiteral("/home/a b/c#.mp4"), QStringLiteral("/tmp/two.png")} : QStringList();
        expect(paths == want && heard.chosen.size() == (want.isEmpty() ? 0 : 1),
               QStringLiteral("S15.1345: %1 gave [%2] in %3 answers").arg(QLatin1StringView(c.what), paths.join(u", ")).arg(heard.chosen.size()));
        ++graded;
    }
    expect(graded == 14, QStringLiteral("S15.1344: %1 of 14 ways were graded").arg(graded));
}

// `seconds` pass, at once.
bool pass(int seconds) {
    QElapsedTimer passed;
    passed.start();
    g_aheadS += seconds;
    const bool gone = passed.elapsed() >= seconds * 1000;
    pump(100);
    return gone;
}

// S15.1376
void slowPortal() {
    enum class Answers { Never, At20, At27, AtOnce };
    struct Case {
        const char* what;
        Answers answers;
        // Whether the app keeps the focus: no window took it, and the user went to no other program.
        bool focus;
        // Qt's windows once 27 s have passed, and once 31 have.
        int at27;
        int at31;
    };
    const Case cases[] = {
        {"a portal that never answers", Answers::Never, true, 1, 1},
        {"a portal that never answers, another program in use", Answers::Never, false, 1, 1},
        {"a portal that answers after 20 s", Answers::At20, true, 0, 0},
        {"a portal that answers after 20 s, another program in use", Answers::At20, false, 0, 0},
        {"a portal that answers after 27 s", Answers::At27, true, 1, 1},
        {"a portal that answers after 27 s, another program in use", Answers::At27, false, 1, 1},
        {"a portal that answers and shows nothing, Import pressed again", Answers::AtOnce, true, 0, 1},
        {"a portal whose window is up, Import pressed again", Answers::AtOnce, false, 0, 0},
    };
    int graded = 0;
    for (const Case& c : cases) {
        FakePortal portal(FakePortal::Way::Silent);
        AppWindow app;
        Heard heard;
        const auto press = [&] {
            // Back at the app to press it.
            const bool back = app.focus(true);
            heard.picker.open(app.window(), QStringLiteral("Import"), kFilters);
            pump(50);
            return back;
        };
        if (!portal.ok() || !press() || !waitUntil([&] { return portal.requests() == 1; }, kWaitMs)) {
            harnessFailure(std::string("S15.1376: ") + c.what + ": the stand-in portal was never asked");
            continue;
        }
        if (c.answers == Answers::AtOnce) portal.answer();
        pump(50);
        bool staged = c.focus || app.focus(false);
        staged &= pass(20);
        const int at20 = heard.unavailable;
        if (c.answers == Answers::At20) portal.answer();
        pump(50);
        staged &= pass(7);
        if (c.answers == Answers::At27) portal.answer();
        pump(50);
        if (c.answers == Answers::AtOnce) staged &= press();
        const int at27 = heard.unavailable;
        staged &= pass(4);
        if (c.answers == Answers::AtOnce) staged &= press();
        pump(50);
        if (!staged) {
            harnessFailure(std::string("S15.1376: ") + c.what + ": the time could not be made to pass, or the focus not moved");
            continue;
        }
        // GOAL: S15.1376 -- one press of Import ends with one window open however long the portal takes: with no answer after 25 s
        //       Qt's opens, whoever has the focus, and one the portal opens after that is closed; one that answered but shows
        //       nothing is given up at the next press past 30 s, one whose window was seen never.
        // WHY-THIS-SHAPE: the program's own clock is put forward between the steps, so that the app's limits are met as they are
        //       shipped and in no time. Counted is what is left on the screen, the portal's and Qt's, so none and two are both red.
        // CONTROL: test7b-kit, control_batch.sh 2026-12-22, app/file_picker.cpp, each reverted: m_unanswered's connection deleted ->
        //       red on the portal that never answers, "Qt's window opened 0 times", with abandon() for Asked alone -> red on it
        //       with another program in use; the reply's m_unanswered.stop() deleted -> red on 20 s; the late answer's withdraw()
        //       deleted -> red on 27 s, "its own is up 1"; open()'s test of the 30 s made false -> red on shows nothing, made
        //       kCallMs -> the same at 27 s, without `m_step == Step::Asked` -> red on whose window is up; abandon()'s withdraw()
        //       deleted -> red on shows nothing, "its own is up 1".
        // COVERAGE-ASSERT: pass() measures what it did to the clock Qt's timers read; every case must have been graded.
        expect(at20 == 0 && at27 == c.at27 && heard.unavailable == c.at31 && portal.requests() == 1
                   && int(portal.showing()) + heard.unavailable == 1 && heard.picker.isOpen() == portal.showing(),
               QStringLiteral("S15.1376: %1: Qt's window opened %2 times by 20 s, %3 by 27 s and %4 by 31 s, wanted 0, %5 and %6; the "
                              "portal was asked %7 times, its own is up %8, and the app takes one to be open %9")
                   .arg(QLatin1StringView(c.what)).arg(at20).arg(at27).arg(heard.unavailable).arg(c.at27).arg(c.at31)
                   .arg(portal.requests()).arg(portal.showing()).arg(heard.picker.isOpen()));
        ++graded;
    }
    expect(graded == 8, QStringLiteral("S15.1376: %1 of 8 portals were graded").arg(graded));
}

// S15.1345
void askedAgain() {
    FakePortal portal(FakePortal::Way::Opens);
    AppWindow app;
    Heard heard;
    if (!portal.ok() || !app.focus(true)) {
        harnessFailure("S15.1345: the stand-in portal or the window's focus could not be had");
        return;
    }
    // GOAL: S15.1345 -- after one was closed the next press opens another, and several files may be chosen in it.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, file_picker.cpp close()'s `m_step = Step::Closed;` deleted -> red here;
    //       `multiple` made false -> red here.
    for (int press = 1; press <= 2; ++press) {
        heard.picker.open(app.window(), QStringLiteral("Import"), kFilters);
        const bool asked = waitUntil([&] { return portal.requests() == press; }, kWaitMs);
        pump(50);
        portal.respond(1);
        const bool closed = waitUntil([&] { return !heard.picker.isOpen(); }, kWaitMs);
        expect(asked && closed && portal.options().value(QStringLiteral("multiple")).toBool(),
               QStringLiteral("S15.1345: press %1 reached the portal %2 and ended %3; the portal was asked %4 times").arg(press).arg(asked).arg(closed).arg(portal.requests()));
    }
}

} // namespace

int main(int argc, char* argv[]) {
    if (const auto refused = refuseUnlessUnderDbusRunSession()) {
        return *refused;
    }
    wallpaperx::testing::g_testName = "file_picker";
    QGuiApplication app(argc, argv);
    if (const auto refused = refuseUnlessPrivateBus()) {
        return *refused;
    }
    runPhase("oneWindow", oneWindow);
    runPhase("slowPortal", slowPortal);
    runPhase("askedAgain", askedAgain);
    return verdict();
}
