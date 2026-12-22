// SPDX-License-Identifier: GPL-3.0-or-later

// app/file_picker.cpp against a stand-in for the desktop portal, on the private bus dbus-run-session gives the entry, which can
// start nothing. Goals S15.1344 and S15.1345 in GOALS.md. The window is a child of the app's only under Wayland, so that is not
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
#include <QGuiApplication>
#include <QWindow>
#include <qpa/qwindowsysteminterface.h>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::harnessFailure;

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
    int requests() const { return int(m_options.size()); }
    const QVariantMap& options() const { return m_options.back(); }

    void respond(uint response, const QStringList& uris = {}) {
        QDBusMessage signal = QDBusMessage::createSignal(m_request, QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"));
        signal << response << QVariantMap{{QStringLiteral("uris"), uris}};
        m_bus.send(signal);
    }

    QString introspect(const QString&) const override { return {}; }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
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
        {"a portal whose answer is lost, its window up", true, Way::NoReply, false, Then::Nothing, 0, 0},
        {"files chosen", true, Way::Opens, false, Then::Chosen, 1, 0},
        {"files chosen, through an old portal", true, Way::OpensUnderOldName, false, Then::Chosen, 1, 0},
        {"closed by the user", true, Way::Opens, false, Then::Closed, 1, 0},
        {"closed by the user, who never left the app", true, Way::Opens, true, Then::Closed, 1, 0},
        {"closed by its title bar", true, Way::Opens, false, Then::EndedOtherwise, 1, 0},
        {"it failed before a window was seen", true, Way::Opens, true, Then::EndedOtherwise, 1, 1},
        {"the portal died before a window was seen", true, Way::Silent, true, Then::Dies, 0, 1},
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
        // The focus goes before the lost answer comes, as it does to a window that opened.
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
        // WHY-THIS-SHAPE: every way an answer can come is a row, each with the focus as the desktop would leave it, which is all
        //       that tells a failure from a close. Windows are counted, so none and two are both red.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, app/file_picker.cpp, each reverted: onResponse()'s
        //       `&& m_step == Step::Asked` deleted -> red on closed by its title bar; its `response > 1` made `response > 2` ->
        //       red on it failed before a window was seen; `lost &&` with Showing made false -> red on the lost answer with its
        //       window up; the owner's change always giveUp() -> red on died with its window up; always close() -> red on died
        //       before; the error branch always close() -> red on no portal and the refusal; the application-state
        //       connection deleted -> red on closed by its title bar; the old portal's listen() deleted -> red on the old portal;
        //       open()'s test of isOpen() deleted -> red, "the portal was asked 2 times".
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
    expect(graded == 12, QStringLiteral("S15.1344: %1 of 12 ways were graded").arg(graded));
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
    runPhase("askedAgain", askedAgain);
    return verdict();
}
