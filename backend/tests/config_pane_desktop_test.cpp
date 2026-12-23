// SPDX-License-Identifier: GPL-3.0-or-later

// Plasma's settings page in the desktop's own dialog: the screen it is for, the picture it shows of the desktop, and what
// answers on the service's port. The desktop, its wallpaper item and the dialog are made by Plasma's own classes, and so are in
// two QML engines, as in Plasma: in one engine a page that cannot show the desktop's picture there passes. The rest of the page
// is in qml/tst_config_pane.qml.
//
// Real: the page, main.qml and the plugin, from the package as built. Played: the renderer (frames of one plain colour), the
// service, and the monitors' models. Headless, drawn by the processor. Each phase is a process of its own, so one that crashes
// is named and the others still run.

#include "tests/loopback_stub.h"
#include "tests/private_test_bus.h"
#include "tests/test_phase.h"

#include <Plasma/Containment>
#include <Plasma/Corona>
#include <PlasmaQuick/AppletQuickItem>
#include <PlasmaQuick/ConfigView>

#include <QColor>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QHash>
#include <QImage>
#include <QPointer>
#include <QProcess>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QQuickWindow>
#include <QScreen>
#include <QThread>
#include <QTimer>

#include <httplib.h>

#include <dlfcn.h>
#include <sys/prctl.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string>
#include <thread>
#include <utility>

namespace {

using wallpaperx::testing::harnessFailure;

int g_checks = 0;

// Runs events for `ms`. A loop that is run, unlike pump.h's processEvents(): only one of those carries out deleteLater(), by which
// the page's cancelled questions and the closed page itself go.
void pumpFor(int ms) {
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}
// Runs events until `done`, at most `ms`; false when that ran out.
bool pumpUntil(const std::function<bool()>& done, int ms) {
    QElapsedTimer since;
    since.start();
    while (!done()) {
        if (since.elapsed() > ms) return false;
        pumpFor(10);
    }
    return true;
}

bool check(bool ok, const char* what, const QString& got) {
    ++g_checks;
    if (!ok) {
        ++wallpaperx::testing::g_failures;
        std::fprintf(stderr, "FAIL: %s -- got [%s]\n", what, qPrintable(got.left(300)));
    }
    return ok;
}
bool check(bool ok, const char* what, int got) { return check(ok, what, QString::number(got)); }
// `got` read after the condition, which arguments side by side are not.
bool check(bool ok, const char* what, const std::function<QString()>& got) { return check(ok, what, ok ? QString() : got()); }

// Every picture taken of an item in this process passes here (QQuickItem::grabToImage() below).
int g_grabs = 0;
int g_refusals = 0;               // So many of the next are refused, as Qt refuses one it cannot take.
std::atomic<int> g_alive{0};      // Of those begun, the ones not destroyed yet.
std::function<void()> g_atGrab;   // Run once, as the next one is begun and before its frame.

QHash<QString, QString> g_models;  // What the monitors say they are; the offscreen platform knows none.

// What the page and the wallpaper logged: a script error is one of these.
QStringList g_scriptErrors;
void logged(QtMsgType, const QMessageLogContext&, const QString& text) {
    std::fprintf(stderr, "%s\n", qPrintable(text));
    if (text.contains(QLatin1String("com.wallpaperx.wallpaper/contents/ui/"))) g_scriptErrors.append(text);
}

// The colours of the played pictures.
const QColor kLook(0, 192, 0), kOtherLook(192, 0, 192), kDark(16, 16, 16), kMessage(0x1b, 0x1b, 0x1b), kForeign(192, 0, 0);
const QColor kPreview(0, 0, 255), kOtherPreview(255, 255, 0);

bool same(const QColor& a, const QColor& b) {
    return qAbs(a.red() - b.red()) < 4 && qAbs(a.green() - b.green()) < 4 && qAbs(a.blue() - b.blue()) < 4;
}

// What answers on the service's port.
class Service {
public:
    enum class Mode { Good, Busy, Redirect, Trickle };
    // What the screen has. `preview` is one of kPreview's two, by its pixels in base64.
    struct Wallpaper {
        std::string title = "Rainy Street", of = "one", preview = "/wAA";
        int number = 1, drawnFrom = 10, width = 512, height = 256;
        bool set = true, failed = false;
    };

    Service() {
        m_server.Get("/config", [](const httplib::Request& request, httplib::Response& response) {
            response.set_content(R"({"known":true,"path":"/played","monitor_id":0,"output":")" + request.get_param_value("output") + "\"}",
                                 "application/json");
        });
        m_server.Get("/wallpaper", [this](const httplib::Request& request, httplib::Response& response) {
            const std::string held = request.get_param_value("held");
            {
                const std::lock_guard<std::mutex> lock(m_mutex);
                m_asked = request.get_param_value("output");
                m_held = held;
            }
            ++questions;
            switch (mode.load()) {
            case Mode::Good: return response.set_content(answer(held), "application/json");
            case Mode::Busy: response.status = 503; return response.set_content("{}", "application/json");
            case Mode::Redirect: return response.set_redirect("/elsewhere", 302);
            case Mode::Trickle: break;
            }
            ++trickling;
            // A byte every fifth of a second, and no end.
            response.set_content_provider(
                100000, "application/json",
                [this](std::size_t, std::size_t, httplib::DataSink& sink) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    return !m_stopping.load() && sink.write(" ", 1);
                },
                [this](bool) { --trickling; });
        });
        m_server.Get("/elsewhere", [this](const httplib::Request&, httplib::Response& response) {
            ++elsewhere;
            response.set_content(answer(""), "application/json");
        });
    }
    ~Service() {
        m_stopping = true;
        wallpaperx::testing::stopServing(m_server, m_thread);
    }
    bool start() { return wallpaperx::testing::bindDaemonPort(m_server) && wallpaperx::testing::serveOnThread(m_server, m_thread); }

    QString asked() const {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return QString::fromStdString(m_asked);
    }
    QString held() const {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return QString::fromStdString(m_held);
    }
    void give(Wallpaper wallpaper) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_wallpaper = std::move(wallpaper);
    }

    std::atomic<Mode> mode{Mode::Good};
    std::atomic<int> questions{0};
    std::atomic<int> trickling{0};
    std::atomic<int> elsewhere{0};

private:
    // As HttpServer answers: without the pixels when the page holds them.
    std::string answer(const std::string& held) const {
        const std::lock_guard<std::mutex> lock(m_mutex);
        const Wallpaper& w = m_wallpaper;
        if (!w.set) return R"({"set":false})";
        const bool sent = held != w.of;
        const auto square = [](const std::string& pixel, int side) {
            std::string pixels;
            pixels.reserve(std::size_t(side) * std::size_t(side) * 4);
            for (int i = 0; i < side * side; ++i) pixels += pixel;
            return pixels;
        };
        return R"({"set":true,"title":")" + w.title + R"(","failed":)" + (w.failed ? "true" : "false") + R"(,"picture_of":")" + w.of +
               R"(","wallpaper":)" + std::to_string(w.number) + R"(,"drawn_from":)" + std::to_string(w.drawnFrom) + R"(,"picture_width":)" +
               std::to_string(sent ? w.width : 0) + R"(,"picture_height":)" + std::to_string(sent ? w.height : 0) +
               // The blur, a plain purple.
               R"(,"backdrop":")" + (sent ? square("gACA", 48) : "") + R"(","picture":)" + (sent ? "\"" + square(w.preview, 512) + "\"" : "null") + "}";
    }

    mutable std::mutex m_mutex;
    std::string m_asked;
    std::string m_held;
    Wallpaper m_wallpaper;
    std::atomic<bool> m_stopping{false};
    httplib::Server m_server;
    std::thread m_thread;
};

class Shell : public Plasma::Corona {
public:
    QRect screenGeometry(uint) const override { return QRect(0, 0, 800, 600); }
};

QScreen* screenCalled(const QString& name) {
    for (QScreen* screen : QGuiApplication::screens()) {
        if (screen->name() == name) return screen;
    }
    return nullptr;
}

QString installed(const QString& what) { return qEnvironmentVariable("XDG_DATA_HOME") + QStringLiteral("/plasma/") + what; }

// A desktop with WallpaperX on it, as Plasma makes one, and the dialog of its settings. Every step that cannot be had is a
// harness fault, and `ready` or the call says so.
class Plasma6 {
    QDBusConnection m_bus;
    Shell m_shell;
    QQuickWindow m_other;

public:
    Service service;
    QQuickWindow desk;
    Plasma::Containment* desktop = nullptr;
    // Plasma's dialogs delete themselves when they are closed.
    QPointer<PlasmaQuick::ConfigView> dialog;
    const bool ready;

    explicit Plasma6(const char* deskScreen = "WPX-DESK") : m_bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("played-service"))),
          ready(setUp(deskScreen)) {}
    ~Plasma6() {
        g_atGrab = nullptr;
        delete dialog;
    }

    QQuickItem* wallpaper() const { return desktop->property("wallpaperGraphicsObject").value<QQuickItem*>(); }
    // What is played of the renderer; its properties are what each case moves.
    QObject* renderer() const { return wallpaper() != nullptr ? wallpaper()->findChild<QObject*>(QStringLiteral("played")) : nullptr; }

    // The dialog, opened anew on the page, active, and the page asking at once.
    bool open(QSize size = QSize(600, 400), const char* onScreen = "WPX-DIALOG") {
        delete dialog;
        QScreen* const screen = screenCalled(QLatin1String(onScreen));
        dialog = new PlasmaQuick::ConfigView(desktop);
        dialog->setScreen(screen);
        dialog->setGeometry(QRect(screen->geometry().topLeft(), size));
        dialog->show();
        dialog->requestActivate();
        dialog->rootContext()->setContextProperty(QStringLiteral("dialog"), dialog);
        dialog->rootContext()->setContextProperty(QStringLiteral("pageFile"),
                                                  QUrl::fromLocalFile(installed(QStringLiteral("wallpapers/com.wallpaperx.wallpaper/contents/ui/config.qml"))));
        dialog->setSource(QUrl::fromLocalFile(installed(QStringLiteral("dialog.qml"))));
        // Setting it may make the dialog as large as the page asks for.
        dialog->resize(size);
        if (dialog->engine() == qmlEngine(wallpaper())) return refuse("the dialog and the desktop are in one QML engine, not as in Plasma");
        if (page() == nullptr) return refuse("the page did not load");
        if (desk.screen() == dialog->screen()) return refuse("the desktop and the dialog are on one monitor");
        if (!pumpUntil([this] { return dialog->isActive(); }, 3000)) return refuse("the dialog did not become the active window");
        return true;
    }
    // Opened, and what the service answers is there.
    bool openAnswered(QSize size = QSize(600, 400), const char* onScreen = "WPX-DIALOG") {
        return open(size, onScreen) && (pumpUntil([this] { return !title().isEmpty(); }, 5000) || refuse("the page got no answer"));
    }

    QQuickItem* page() const {
        return dialog != nullptr && dialog->rootObject() != nullptr ? dialog->rootObject()->property("page").value<QQuickItem*>() : nullptr;
    }
    QQuickItem* part(const char* name) const { return page() != nullptr ? page()->findChild<QQuickItem*>(QLatin1String(name)) : nullptr; }
    QString title() const { return page() != nullptr ? page()->property("title").toString() : QString(); }
    QString says() const { return part("wallpaperxProblem")->property("text").toString(); }

    // The dialog as drawn, at a share of the page's picture area.
    QColor drawnAt(double across, double down) const {
        const QQuickItem* const area = part("wallpaperxScreenShows");
        const QImage shown = dialog->grabWindow();
        const QPoint at = (area->mapToScene(QPointF(area->width() * across, area->height() * down)) * shown.devicePixelRatio()).toPoint();
        return shown.valid(at) ? shown.pixelColor(at) : QColor();
    }
    // In the middle of the picture, above what is darkened for the words.
    QColor drawn() const { return drawnAt(0.5, 0.25); }
    std::function<QString()> drawnNow() const {
        return [this] { return drawn().name(); };
    }
    // Whether `wanted` comes to be drawn there; false at once when `never` is instead.
    bool shows(const QColor& wanted, int ms = 6000, const QColor& never = QColor()) {
        bool spoilt = false;
        return pumpUntil([&] {
                   const QColor now = drawn();
                   spoilt = never.isValid() && same(now, never);
                   return spoilt || same(now, wanted);
               }, ms) && !spoilt;
    }
    // Whether `wanted` stays drawn there for so long.
    bool keepsShowing(const QColor& wanted, int ms) {
        return !pumpUntil([&] { return !same(drawn(), wanted); }, ms);
    }

    // The service says that something has changed, and its answer about it has arrived.
    bool tellChanged() {
        const int before = service.questions;
        m_bus.send(QDBusMessage::createSignal(QStringLiteral("/io/wallpaperx/Daemon"), QStringLiteral("io.wallpaperx.Daemon"), QStringLiteral("ConfigChanged")));
        return pumpUntil([&] { return service.questions > before && page()->property("pending").value<QObject*>() == nullptr; }, 5000) ||
               refuse("the page did not ask at a change");
    }

    // Into another window, and back.
    bool leave() {
        if (!m_other.isVisible()) {
            m_other.setScreen(dialog->screen());
            m_other.setGeometry(QRect(dialog->screen()->geometry().topLeft(), QSize(100, 100)));
            m_other.show();
        }
        m_other.requestActivate();
        return pumpUntil([this] { return m_other.isActive() && !dialog->isActive(); }, 3000) || refuse("another window did not become the active one");
    }
    bool comeBack() {
        dialog->requestActivate();
        return pumpUntil([this] { return dialog->isActive(); }, 3000) || refuse("the dialog did not become the active window again");
    }

    static bool refuse(const char* why) {
        harnessFailure(why);
        return false;
    }

private:
    bool setUp(const char* deskScreen) {
        if (!service.start()) return refuse("the stub could not serve on the service's port");
        if (!m_bus.registerService(QStringLiteral("io.wallpaperx.Daemon"))) return refuse("the service's name could not be taken on the private bus");
        QScreen* const screen = screenCalled(QLatin1String(deskScreen));
        if (screen == nullptr) return refuse("the desktop's monitor is not there");
        desk.setScreen(screen);
        desk.setGeometry(screen->geometry());
        desk.show();
        desktop = m_shell.createContainment(QStringLiteral("wpx.desk"));
        if (desktop == nullptr) return refuse("Plasma made no desktop");
        desktop->setWallpaperPlugin(QStringLiteral("com.wallpaperx.wallpaper"));
        auto* const item = PlasmaQuick::AppletQuickItem::itemForApplet(desktop);
        if (item == nullptr) return refuse("the desktop has no item");
        item->setParentItem(desk.contentItem());
        item->setSize(desk.size());
        desktop->updateConstraints(Plasma::Applet::StartupCompletedConstraint);
        desktop->flushPendingConstraintsEvents();
        if (!pumpUntil([this] { return renderer() != nullptr && wallpaper()->property("wallpaperShown").toBool(); }, 10000)) {
            return refuse("the desktop's wallpaper item did not come to show its wallpaper");
        }
        return true;
    }
};

const char* const kPictureNotPreview = "the page shows the desktop's own picture";

// GOAL: S15.1440 -- in the desktop's own dialog the page is for the monitor that desktop is on, with the dialog on
//       another. False if it is for the dialog's monitor: it would show the other screen's wallpaper, and its button
//       open the app on that one.
// WHY-THIS-SHAPE: two monitors, the dialog on the one the desktop is not on, which open() makes sure of. With one, or both on
//       the same, a page that asks its own window is right too.
// CONTROL: control_batch.sh 2026-12-23, each reverted: `root.desktopItem.Screen.name` in backend/kde/kpackage/contents/ui/config.qml
//       made `root.Screen.name` -> "the service is asked about the monitor the desktop is on -- got [WPX-DIALOG]"; ConfigRead's
//       bound for /wallpaper made kMaxBodyBytes (backend/kde/config_read.cpp) -> "the title it answers is shown". Test-side:
//       the dialog opened on the desktop's monitor -> "the desktop and the dialog are on one monitor".
void screenPhase() {
    Plasma6 plasma;
    if (!plasma.ready || !plasma.open()) return;
    pumpUntil([&] { return !plasma.title().isEmpty(); }, 5000);
    check(plasma.service.asked() == QLatin1String("WPX-DESK"), "the service is asked about the monitor the desktop is on", plasma.service.asked());
    check(plasma.title() == QLatin1String("Rainy Street"), "the title it answers is shown", plasma.says());
}

// GOAL: S15.1441 -- without a picture of the desktop, the service's preview is drawn, over its own blur, darkened, with the title
//       in white; and when nothing has changed about it, it stays though the service leaves its pixels out, as it does for a page
//       that says it holds them (S15.1481). False if nothing is drawn, or something else.
// WHY-THIS-SHAPE: read off the dialog as drawn, not from the page's properties: the page writes the pictures' headers itself,
//       and one that does not fit leaves an address that looks right and nothing on screen. The desktop shows its message, so no
//       picture of it is to be had.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: the first characters of stillHeader changed -> "the preview is
//       drawn as the service sent it", of backdropHeader -> "over its blur, darkened"; the heading in the theme's highlight
//       colour -> "the title over a picture is white"; "" handed to fetchPicture() as the preview held -> "the page says which
//       preview it holds"; take()'s `?? root.still` deleted -> "and the one it holds stays when the service leaves it out".
void previewPhase() {
    Plasma6 plasma;
    if (!plasma.ready) return;
    plasma.renderer()->setProperty("unavailableReason", "played");
    if (!plasma.openAnswered()) return;
    check(plasma.shows(kPreview), "the preview is drawn as the service sent it", plasma.drawnNow());
    const QColor beside = plasma.drawnAt(0.01, 0.02);
    check(same(beside, QColor(70, 0, 70)), "over its blur, darkened", beside.name());
    const QString words = plasma.part("wallpaperxConfigHeading")->property("color").value<QColor>().name();
    check(words == QLatin1String("#ffffff"), "the title over a picture is white", words);
    if (!plasma.tellChanged()) return;
    check(plasma.service.held() == QLatin1String("one"), "the page says which preview it holds", plasma.service.held());
    check(plasma.keepsShowing(kPreview, 500), "and the one it holds stays when the service leaves it out", plasma.drawnNow());
}

// GOAL: S15.1442 -- an answer that sends the page elsewhere is not followed, and the page says it has none. False if
//       whatever holds the port can make Plasma ask an address of its choosing.
// CONTROL: control_batch.sh 2026-12-23, reverted: configNetwork()'s ManualRedirectPolicy in backend/kde/config_read.cpp made
//       NoLessSafeRedirectPolicy -> "a redirect is no answer" and "and is not followed -- got [1]".
void redirectPhase() {
    Plasma6 plasma;
    if (!plasma.ready) return;
    plasma.service.mode = Service::Mode::Redirect;
    if (!plasma.open()) return;
    pumpUntil([&] { return !plasma.says().isEmpty(); }, 5000);
    check(plasma.says().contains(QLatin1String("did not say what this screen shows")), "a redirect is no answer", plasma.says());
    check(plasma.service.elsewhere == 0, "and is not followed", plasma.service.elsewhere);
}

// GOAL: S15.1443 -- an answer that trickles in without end is given up after about 5 seconds, and the page says so. False
//       if every byte begins the wait again: the page would stay blank for as long as they come.
// WHY-THIS-SHAPE: real bytes and the real limit, waited out this once; a server that sends nothing at all is also
//       ended by a limit that starts again. Bounded below too, so a read that failed at once is not taken for it.
// CONTROL: control_batch.sh 2026-12-23, reverted: the QTimer::singleShot in ConfigRead's constructor (backend/kde/
//       config_read.cpp) made the manager's setTransferTimeout(kTimeoutMs) -> "an endless trickle is given up in about 5 s --
//       got [9059 ms]" and "and the page says it".
void tricklePhase() {
    Plasma6 plasma;
    if (!plasma.ready) return;
    plasma.service.mode = Service::Mode::Trickle;
    QElapsedTimer since;
    since.start();
    if (!plasma.open()) return;
    const bool said = pumpUntil([&] { return !plasma.says().isEmpty(); }, 9000);
    const qint64 took = since.elapsed();
    check(said && took >= 4000 && took < 8000, "an endless trickle is given up in about 5 s", QStringLiteral("%1 ms").arg(took));
    check(plasma.says().contains(QLatin1String("did not say what this screen shows")), "and the page says it", plasma.says());
}

// GOAL: S15.1444 -- when the desktop comes to be on another monitor the page follows, and the question about the earlier one
//       is dropped at once, its connection closed: the service answers two at a time, and one left waiting there
//       would make the next "busy". False if the page stays, or the connection lasts to its limit.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml's onConnectorChanged: `root.pending?.cancel();` deleted ->
//       "the question about the earlier monitor is dropped at once"; `root.ask();` deleted -> "the page follows its
//       desktop to another monitor -- got [WPX-DESK]".
void followPhase() {
    Plasma6 plasma;
    if (!plasma.ready) return;
    plasma.service.mode = Service::Mode::Trickle;
    if (!plasma.open()) return;
    if (!pumpUntil([&] { return plasma.service.trickling > 0 && plasma.service.asked() == QLatin1String("WPX-DESK"); }, 3000)) {
        return harnessFailure("no question about the first monitor is under way");
    }
    plasma.service.mode = Service::Mode::Good;
    plasma.desk.setScreen(screenCalled(QStringLiteral("WPX-DIALOG")));
    check(pumpUntil([&] { return plasma.service.trickling == 0; }, 2000), "the question about the earlier monitor is dropped at once",
          plasma.service.trickling);
    pumpUntil([&] { return !plasma.title().isEmpty(); }, 3000);
    check(plasma.service.asked() == QLatin1String("WPX-DIALOG"), "the page follows its desktop to another monitor", plasma.service.asked());
}

// GOAL: S15.1470 -- in the desktop's dialog the page shows the desktop's own picture, asked for as soon as the page knows its
//       wallpaper. False if the small preview stays, as it did in Plasma while every trial in one engine was right.
// WHY-THIS-SHAPE: drawn in a dialog whose engine is not the desktop's, which open() makes sure of; read off the screen, since the
//       refused way left the page's own state looking busy, not wrong. "At once" is the number of pictures begun when the title
//       arrives, not a time: the later way waits 2 s first.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml's takePicture() and take(): the picture taken with QML's own
//       grabToImage() and a function -> "the page shows the desktop's own picture -- got [#0000ff]", the preview, under Qt's
//       "cannot call function with argument created in a different engine"; `opened && root.due` made false -> "a picture is
//       asked for as the page opens -- got [0]". Test-side: a check deleted -> "1 checks ran, 2 expected".
void ownPhase() {
    Plasma6 plasma;
    if (!plasma.ready || !plasma.openAnswered()) return;
    check(g_grabs == 1, "a picture is asked for as the page opens", g_grabs);
    check(plasma.shows(kLook), kPictureNotPreview, plasma.drawnNow());
}

// GOAL: S15.1471 -- the page never shows as this wallpaper a picture of the desktop's message, or of another plugin's
//       wallpaper; the preview is there instead. False if either is taken, also when the message comes while the picture is on
//       its way.
// WHY-THIS-SHAPE: the other plugin's item says everything ours does but its name, so the name alone keeps it out. The message
//       that comes half way is put up as the picture is begun and before the frame it is taken from, so that picture is of the
//       message for certain; then it goes, and the page must not have kept it. 2.6 s, as a picture is taken 2 s after one is due.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: desktopShowsIt without `item.wallpaperShown === true` -> "not the
//       desktop's message but the preview"; `certain` in takePicture() without desktopShowsIt -> "a message that comes while the
//       picture is on its way is not shown -- got [#1b1b1b]"; the plugin's name not compared -> "not another plugin's
//       wallpaper but the preview".
void messagePhase() {
    Plasma6 plasma;
    if (!plasma.ready) return;
    plasma.renderer()->setProperty("unavailableReason", "played");
    if (!plasma.openAnswered()) return;
    check(plasma.shows(kPreview, 3000, kMessage) && plasma.keepsShowing(kPreview, 2600), "not the desktop's message but the preview", plasma.drawnNow());

    g_atGrab = [&] { plasma.renderer()->setProperty("unavailableReason", "played"); };
    const int before = g_grabs;
    plasma.renderer()->setProperty("unavailableReason", "");
    if (!pumpUntil([&] { return g_grabs > before; }, 5000)) return harnessFailure("no picture was begun once the message had gone");
    pumpFor(500);
    plasma.renderer()->setProperty("unavailableReason", "");
    check(plasma.shows(kLook, 6000, kMessage), "a message that comes while the picture is on its way is not shown", plasma.drawnNow());
}
void foreignPhase() {
    Plasma6 plasma;
    if (!plasma.ready) return;
    plasma.desktop->setWallpaperPlugin(QStringLiteral("wpx.other"));
    if (!pumpUntil([&] { return plasma.wallpaper() != nullptr && plasma.wallpaper()->property("other").toBool(); }, 5000)) {
        return harnessFailure("the other plugin's wallpaper did not come");
    }
    if (!plasma.openAnswered()) return;
    check(plasma.shows(kPreview, 3000, kForeign) && plasma.keepsShowing(kPreview, 2600), "not another plugin's wallpaper but the preview",
          plasma.drawnNow());
}

// GOAL: S15.1472 -- a wallpaper set while the page is open: its preview, for as long as the desktop still shows the one before
//       and while the new one fades in from black, then its own picture. False if the page shows the earlier wallpaper or a dark
//       picture as the new one.
// WHY-THIS-SHAPE: the desktop keeps the earlier wallpaper past the page's 2 s, so a page that only waits takes the wrong one. Then
//       the new one is dark for its first second, which a page that takes it at once would keep.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: `>= root.answer.drawnFrom` made `>= 0` -> "the preview while the
//       desktop shows the one before"; settle's 2000 made 400 -> "and while the new one fades in" and "then the new wallpaper's
//       own picture, not a dark one -- got [#121210]".
void changedPhase() {
    Plasma6 plasma;
    if (!plasma.ready || !plasma.openAnswered()) return;
    if (!plasma.shows(kLook)) return harnessFailure("the first wallpaper's picture did not come");
    plasma.service.give({.title = "Calm Lake", .of = "two", .preview = "AP//", .number = 2, .drawnFrom = 20});
    if (!plasma.tellChanged()) return;
    check(plasma.shows(kOtherPreview, 3000) && plasma.keepsShowing(kOtherPreview, 2600), "the preview while the desktop shows the one before",
          plasma.drawnNow());
    plasma.renderer()->setProperty("look", kDark);
    plasma.renderer()->setProperty("shownGeneration", 20);
    check(plasma.keepsShowing(kOtherPreview, 1000), "and while the new one fades in", plasma.drawnNow());
    plasma.renderer()->setProperty("look", kOtherLook);
    check(plasma.shows(kOtherLook, 6000, kDark), "then the new wallpaper's own picture, not a dark one", plasma.drawnNow());
}

// GOAL: S15.1473 -- back from another window, a look changed there is shown, and the old picture stays until then; several quick
//       returns take one picture. False if the page keeps the old look, blinks to the preview, or takes one at each return.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: `leftSince && root.Window.active` made false in `due` -> "back,
//       the changed look is shown"; the picture let go of on leaving -> "the old picture stays while the user is away", on coming
//       back -> "and no preview before it"; leftSince set at each picture -> "with one picture -- got [3]"; settle's 400 made
//       1 -> "four quick returns take one picture -- got [4]".
void returnPhase() {
    Plasma6 plasma;
    if (!plasma.ready || !plasma.openAnswered()) return;
    if (!plasma.shows(kLook)) return harnessFailure("the first picture did not come");
    if (!plasma.leave()) return;
    plasma.renderer()->setProperty("look", kOtherLook);
    check(plasma.keepsShowing(kLook, 600), "the old picture stays while the user is away", plasma.drawnNow());
    const int before = g_grabs;
    if (!plasma.comeBack()) return;
    check(plasma.shows(kOtherLook, 6000, kPreview), "back, the changed look is shown, and no preview before it", plasma.drawnNow());
    pumpFor(1000);
    check(g_grabs == before + 1, "with one picture", g_grabs - before);

    for (int i = 0; i < 4; ++i) {
        if (!plasma.leave() || !plasma.comeBack()) return;
    }
    pumpFor(1500);
    check(g_grabs == before + 2, "four quick returns take one picture", g_grabs - before - 1);
}

// GOAL: S15.1474 -- a service that does not answer for a moment does not cost the picture: it is shown again as soon as there is
//       an answer. "None" and "failed" let it go. False if the preview stands in for it until another is taken, or if a
//       picture that can never be shown again stays in memory.
// WHY-THIS-SHAPE: two questions in a row go unanswered, since the first takes nothing away; the page's saying so shows that it is
//       past that. "At once" is that no other picture was begun, not a time: the page fades from the preview to the one it kept.
//       Held or not is read from Qt's own picture objects.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml's take(): the picture let go of at a question without an answer ->
//       "and it is the one it had", and none taken after it -> "answered again, the picture is back"; `root.hold(null)` deleted ->
//       "no wallpaper lets the picture go", passed over for a failed one -> "a wallpaper that failed lets the picture go".
void quietPhase() {
    Plasma6 plasma;
    if (!plasma.ready || !plasma.openAnswered()) return;
    if (!plasma.shows(kLook)) return harnessFailure("the first picture did not come");
    plasma.service.mode = Service::Mode::Busy;
    if (!plasma.tellChanged()) return;
    if (!pumpUntil([&] { return !plasma.says().isEmpty(); }, 5000)) return harnessFailure("the page did not come to say that the service is busy");
    pumpFor(300);
    plasma.service.mode = Service::Mode::Good;
    if (!plasma.tellChanged()) return;
    check(plasma.shows(kLook), "answered again, the picture is back", plasma.drawnNow());
    check(g_grabs == 1, "and it is the one it had, not one taken after the wait", g_grabs);

    const Service::Wallpaper gone[] = {{.set = false}, {.failed = true}};
    for (const Service::Wallpaper& wallpaper : gone) {
        // Shown, so held: one only begun is let go of by another rule.
        if (!plasma.shows(kLook) || g_alive != 1) return harnessFailure("no picture is held to let go of");
        plasma.service.give(wallpaper);
        if (!plasma.tellChanged()) return;
        pumpUntil([] { return g_alive == 0; }, 2000);
        check(g_alive == 0, wallpaper.failed ? "a wallpaper that failed lets the picture go" : "no wallpaper lets the picture go", g_alive);
        plasma.service.give({});
        if (!plasma.tellChanged()) return;
    }
}

// GOAL: S15.1475 -- a picture that cannot be taken is tried 3 times, then once at each return to the dialog, with the preview
//       shown meanwhile; one that then works is shown. False if the page gives up earlier, or goes on for as long as it is open.
// WHY-THIS-SHAPE: refused as Qt refuses one, so nothing comes later either. After the last try the page is watched for longer than
//       it waits between two.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: `failedTakes < 3` made `< 99` -> "three tries in a row -- got [4]",
//       made `< 1` -> "got [1]"; onActiveChanged's Math.min() deleted -> "one more for coming back -- got [3]"; the preview hidden
//       after a failure -> "with the preview shown meanwhile"; no picture held after a failure -> "and one that works is shown".
void refusedPhase() {
    Plasma6 plasma;
    if (!plasma.ready) return;
    g_refusals = 100;
    if (!plasma.openAnswered()) return;
    pumpUntil([] { return g_grabs >= 3; }, 9000);
    pumpFor(2600);
    check(g_grabs == 3, "three tries in a row", g_grabs);
    check(same(plasma.drawn(), kPreview), "with the preview shown meanwhile", plasma.drawnNow());
    if (!plasma.leave() || !plasma.comeBack()) return;
    pumpUntil([] { return g_grabs >= 4; }, 5000);
    pumpFor(2600);
    check(g_grabs == 4, "one more for coming back", g_grabs);
    g_refusals = 0;
    if (!plasma.leave() || !plasma.comeBack()) return;
    check(plasma.shows(kLook), "and one that works is shown", plasma.drawnNow());
}

// GOAL: S15.1476 -- on monitors at scale 2 the picture has as many pixels as it is shown with, so it is sharp; and never more than
//       the desktop has, which would cost memory for nothing. False if it is as large as at scale 1, or larger than the desktop.
// WHY-THIS-SHAPE: the picture's own pixels against the area's in the dialog's window. The second case has the dialog alone at scale
//       2, so what the page wants is more than the desktop has: each window's own scale has to count.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml's scaleShown: the desktop window's ratio left out -> "at scale 2 the
//       picture is as large as it is shown -- got [1600x1200]"; Math.min() with 1 deleted -> "and no larger -- got [1200x900]";
//       `* ratio` deleted -> "the picture is as large as the desktop -- got [600x450]".
void scalePhase(const char* deskScreen, const QSize& expected, const char* what) {
    Plasma6 plasma(deskScreen);
    if (!plasma.ready || !plasma.openAnswered(QSize(600, 400), "WPX-DIALOG-2X")) return;
    if (plasma.dialog->effectiveDevicePixelRatio() != 2) return harnessFailure("the dialog is not at scale 2");
    if (!check(plasma.shows(kLook), kPictureNotPreview, plasma.drawnNow())) return;
    // The page may have taken one for the size it opened with first.
    QSize pixels;
    pumpUntil([&] {
        pixels = plasma.part("wallpaperxDesktopPicture")->property("sourceSize").toSize();
        return pixels == expected;
    }, 3000);
    check(pixels == expected, what, QStringLiteral("%1x%2").arg(pixels.width()).arg(pixels.height()));
}

// GOAL: S15.1477 -- the page, or the whole dialog, closed while a picture is on its way: no crash, no script error, and the picture
//       goes too. False if the picture outlives its page, or its end calls into a page that has gone.
// WHY-THIS-SHAPE: both moments it can happen in, each held rather than hoped for. "Waiting" is before the desktop's next frame,
//       which is checked not to have begun. "Drawing" has the desktop's render thread stopped inside that frame until the page is
//       gone. Freed memory is overwritten (MALLOC_PERTURB_, set by main), so using it after is likelier to crash; a use that
//       reads right all the same would pass.
// CONTROL: control_batch.sh 2026-12-23, each reverted: in config.qml the picture's object made with no parent -> page closed, both
//       moments: "the picture on its way goes with the page" and "no script error from the page or the wallpaper"; in
//       backend/kde/desktop_picture.cpp ~DesktopPicture() made to leave a reference -> dialog closed, both moments, the first of
//       these; `ready` connected to a lambda that outlives the object -> both "drawing" phases end in signal 11, once in a hang.
//       NOT seen: ~DesktopPicture() without its UnfinishedPicture stays green, as nothing breaks when drawn by the processor.
void closingPhase(bool wholeDialog, bool drawing) {
    // Before the desktop, whose render thread uses them to its end.
    std::atomic<int> frames{0};
    std::atomic<bool> inFrame{false}, onItsOwnThread{false};
    std::binary_semaphore closed{0};
    bool gone = false;
    int framesAtClosing = -1;
    Plasma6 plasma;
    if (!plasma.ready) return;
    const auto close = [&] {
        framesAtClosing = frames;
        if (wholeDialog) plasma.dialog->close();
        else plasma.dialog->rootObject()->setProperty("open", false);
        gone = true;
    };
    g_atGrab = [&] {
        frames = 0;
        QObject::connect(&plasma.desk, &QQuickWindow::beforeSynchronizing, &plasma.desk, [&] { ++frames; }, Qt::DirectConnection);
        if (!drawing) {
            QMetaObject::invokeMethod(qApp, close, Qt::QueuedConnection);
            return;
        }
        QObject::connect(&plasma.desk, &QQuickWindow::beforeRendering, &plasma.desk, [&] {
            onItsOwnThread = !QThread::isMainThread();
            inFrame = true;
            if (onItsOwnThread) static_cast<void>(closed.try_acquire_for(std::chrono::seconds(5)));
        }, static_cast<Qt::ConnectionType>(Qt::DirectConnection | Qt::SingleShotConnection));
    };
    if (!plasma.open()) return;
    if (drawing) {
        if (!pumpUntil([&] { return inFrame.load(); }, 6000) || !onItsOwnThread) return harnessFailure("the desktop is not being drawn on a thread of its own");
        close();
        // What is deleted later goes now, with the frame still going on.
        pumpFor(200);
        closed.release();
    }
    if (!pumpUntil([&] { return gone; }, 6000)) return harnessFailure("no picture was begun, so nothing was closed on its way");
    if (!drawing && framesAtClosing != 0) return harnessFailure("the desktop's next frame came before the page was closed");
    pumpFor(300);
    if (plasma.page() != nullptr) return harnessFailure("the page is still there");
    pumpUntil([] { return g_alive == 0; }, 3000);
    check(g_grabs == 1 && g_alive == 0, "the picture on its way goes with the page", g_alive);
}

// GOAL: S15.1478 -- the page names its screen as the app does (KScreenClient::screenNames()): by its model, two of one model
//       numbered from the left, the connector where the model is not known; and the name is never cut. False if the page and the
//       app call one screen by two names, or a long name ends in dots.
// WHY-THIS-SHAPE: the desktop's monitor is listed first, and its connector sorts first, but it stands on the right: only by place
//       is it the second. The long name is in a narrow dialog, where one line does not hold it.
// CONTROL: control_batch.sh 2026-12-23, each reverted, in config.qml: the sort in screenName deleted -> "two of one model are told apart
//       by their place -- got [... (1)]"; a number for one alone -> "one alone goes by its model"; the return for no model deleted
//       -> "one of no known model goes by its connector"; the name's first 40 characters taken -> "a long name is said whole";
//       the line made one with dots at its end -> "and none of it is cut".
void namesPhase() {
    const QString longName = QStringLiteral("Acme Professional Reference Display for Colour Work, Model 27-4000, Second Series");
    const struct {
        const char* what;
        QHash<QString, QString> models;
        QString name;
    } cases[] = {
        {"two of one model are told apart by their place",
         {{QStringLiteral("WPX-DIALOG"), QStringLiteral("Acme 27")}, {QStringLiteral("WPX-DESK"), QStringLiteral("Acme 27")}}, QStringLiteral("Acme 27 (2)")},
        {"one alone goes by its model", {{QStringLiteral("WPX-DIALOG"), QStringLiteral("Other")}, {QStringLiteral("WPX-DESK"), QStringLiteral("Acme 27")}}, QStringLiteral("Acme 27")},
        {"one of no known model goes by its connector", {}, QStringLiteral("WPX-DESK")},
        {"a long name is said whole", {{QStringLiteral("WPX-DESK"), longName}}, longName},
    };
    Plasma6 plasma;
    if (!plasma.ready) return;
    for (const auto& one : cases) {
        g_models = one.models;
        if (!plasma.openAnswered(QSize(320, 400))) return;
        pumpFor(100);
        const QString line = plasma.part("wallpaperxOnScreen")->property("text").toString();
        check(line == QStringLiteral("WallpaperX's wallpaper for ") + one.name, one.what, line);
    }
    const QQuickItem* const line = plasma.part("wallpaperxOnScreen");
    const double under = line->mapToItem(plasma.part("wallpaperxScreenShows"), QPointF(0, line->height())).y();
    check(!line->property("truncated").toBool() && line->property("lineCount").toInt() > 1 && line->property("contentWidth").toDouble() <= line->width() + 1 &&
              under <= plasma.part("wallpaperxScreenShows")->height(),
          "and none of it is cut", QStringLiteral("%1 lines, truncated %2").arg(line->property("lineCount").toInt()).arg(line->property("truncated").toBool()));
}

struct Phase {
    const char* name;
    // How many checks it makes, so one that ends early or loses a check is not taken for a pass.
    int checks;
    std::function<void()> run;
};

const Phase kPhases[] = {
    {"screen", 2, screenPhase},
    {"preview", 5, previewPhase},
    {"redirect", 2, redirectPhase},
    {"trickle", 2, tricklePhase},
    {"follow", 2, followPhase},
    {"own-picture", 2, ownPhase},
    {"message", 2, messagePhase},
    {"other-plugin", 1, foreignPhase},
    {"changed", 3, changedPhase},
    {"return", 4, returnPhase},
    {"quiet", 4, quietPhase},
    {"refused", 4, refusedPhase},
    {"scale-both", 2, [] { scalePhase("WPX-DESK-2X", QSize(1200, 900), "at scale 2 the picture is as large as it is shown"); }},
    {"scale-dialog", 2, [] { scalePhase("WPX-DESK", QSize(800, 600), "the picture is as large as the desktop, and no larger"); }},
    {"page-closed-waiting", 1, [] { closingPhase(false, false); }},
    {"page-closed-drawing", 1, [] { closingPhase(false, true); }},
    {"dialog-closed-waiting", 1, [] { closingPhase(true, false); }},
    {"dialog-closed-drawing", 1, [] { closingPhase(true, true); }},
    {"names", 5, namesPhase},
};

// In place of WallpaperSurface.qml: the renderer as main.qml knows it.
constexpr const char* kRenderer = R"(import QtQuick
Rectangle {
    objectName: "played"
    property int monitorId: -1
    property string output
    property string pauseMode
    property bool stopped
    property real pointerRate
    property string unavailableReason
    property bool frameShown: true
    property real shownGeneration: 12
    property color look: "#00c000"
    signal pictureFailed()
    color: look
}
)";
// A wallpaper of another plugin, that says of itself what ours does.
constexpr const char* kOther = R"(import QtQuick
import org.kde.plasma.plasmoid
WallpaperItem {
    property bool other: true
    property bool wallpaperShown: true
    property QtObject shownBy: QtObject { property real shownGeneration: 1000 }
    Rectangle { anchors.fill: parent; color: "#c00000" }
}
)";
// The part of Plasma's own dialog that holds a wallpaper's page, and hands it these.
constexpr const char* kDialog = R"(import QtQuick
Item {
    property bool open: true
    readonly property Item page: held.item
    Loader { id: held; anchors.fill: parent; active: parent.open
        Component.onCompleted: setSource(pageFile, { configDialog: dialog, wallpaperConfiguration: ({}) }) }
}
)";

bool write(const QString& file, const QByteArray& text) {
    QFile out(file);
    return QDir().mkpath(QFileInfo(file).path()) && out.open(QIODevice::WriteOnly) && out.write(text) == text.size();
}

// The package as built, but for the renderer, and beside it a desktop and another plugin's wallpaper, where Plasma looks.
bool installPackages() {
    const QString ours = installed(QStringLiteral("wallpapers/com.wallpaperx.wallpaper"));
    std::error_code failed;
    std::filesystem::create_directories(ours.toStdString(), failed);
    std::filesystem::copy(WALLPAPERX_PACKAGE_BUILD_DIR, ours.toStdString(), std::filesystem::copy_options::recursive, failed);
    const auto metadata = [](const char* id, const char* structure, const char* more) {
        return QByteArray(R"({"KPackageStructure":")") + structure + R"(","KPlugin":{"Id":")" + id + R"(","Name":"Played"},"X-Plasma-API-Minimum-Version":"6.0")" + more + "}";
    };
    const QString surface = ours + QStringLiteral("/contents/ui/WallpaperSurface.qml");
    return !failed && QFile::remove(surface) && write(surface, kRenderer) && write(installed(QStringLiteral("dialog.qml")), kDialog) &&
           write(installed(QStringLiteral("wallpapers/wpx.other/metadata.json")), metadata("wpx.other", "Plasma/Wallpaper", "")) &&
           write(installed(QStringLiteral("wallpapers/wpx.other/contents/ui/main.qml")), kOther) &&
           write(installed(QStringLiteral("plasmoids/wpx.desk/metadata.json")), metadata("wpx.desk", "Plasma/Applet", R"(,"X-Plasma-ContainmentType":"Desktop")")) &&
           write(installed(QStringLiteral("plasmoids/wpx.desk/contents/ui/main.qml")), "import org.kde.plasma.plasmoid\nContainmentItem {}\n");
}

// One phase, in the process main() below started for it.
int runPhase(const Phase& phase, int argc, char** argv) {
    qInstallMessageHandler(logged);
    QGuiApplication app(argc, argv);
    QGuiApplication::setQuitOnLastWindowClosed(false);
    phase.run();
    // S15.1477's other half, and true of every phase.
    if (!g_scriptErrors.isEmpty()) {
        ++wallpaperx::testing::g_failures;
        std::fprintf(stderr, "FAIL: no script error from the page or the wallpaper -- got [%s]\n", qPrintable(g_scriptErrors.first()));
    }
    if (g_checks != phase.checks && wallpaperx::testing::g_failures == 0) {
        harnessFailure(std::to_string(g_checks) + " checks ran, " + std::to_string(phase.checks) + " expected");
    }
    return wallpaperx::testing::g_failures == 0 && wallpaperx::testing::g_harnessFaults == 0 ? 0 : 1;
}

}  // namespace

// In place of Qt's, which they call: the program's own functions come first when the plugin and Qt Quick are bound to theirs.
QSharedPointer<QQuickItemGrabResult> QQuickItem::grabToImage(const QSize& size) {
    using Real = QSharedPointer<QQuickItemGrabResult> (*)(QQuickItem*, const QSize&);
    static const auto real = reinterpret_cast<Real>(dlsym(RTLD_NEXT, "_ZN10QQuickItem11grabToImageERK5QSize"));
    ++g_grabs;
    if (g_refusals > 0) {
        --g_refusals;
        return {};
    }
    QSharedPointer<QQuickItemGrabResult> result = real(this, size);
    if (result) {
        ++g_alive;
        QObject::connect(result.data(), &QObject::destroyed, [] { --g_alive; });
        if (g_atGrab) std::exchange(g_atGrab, {})();
    }
    return result;
}
QString QScreen::model() const { return g_models.value(name()); }

int main(int argc, char** argv) {
    using namespace wallpaperx::testing;
    g_testName = "config_pane_desktop";
    if (const auto refused = refuseOffPrivateTestBus()) return *refused;
    if (argc > 1) {
        for (const Phase& phase : kPhases) {
            if (std::string(argv[1]) == phase.name) return runPhase(phase, argc, argv);
        }
        harnessFailure(std::string("no phase is called ") + argv[1]);
        return 1;
    }

    const QString monitors = installed(QStringLiteral("monitors.json"));
    if (!installPackages() || !write(monitors, R"({"screens": [
            {"name": "WPX-DESK", "x": 800, "y": 0, "width": 800, "height": 600, "logicalDpi": 96, "logicalBaseDpi": 96},
            {"name": "WPX-DIALOG", "x": 0, "y": 0, "width": 800, "height": 600, "logicalDpi": 96, "logicalBaseDpi": 96},
            {"name": "WPX-DESK-2X", "x": 1600, "y": 600, "width": 1600, "height": 1200, "logicalDpi": 192, "logicalBaseDpi": 96},
            {"name": "WPX-DIALOG-2X", "x": 0, "y": 600, "width": 1600, "height": 1200, "logicalDpi": 192, "logicalBaseDpi": 96}]})")) {
        harnessFailure("the played packages could not be written");
        return 1;
    }
    qputenv("QT_QPA_PLATFORM", "offscreen:configfile=" + monitors.toUtf8());
    qputenv("QT_QUICK_BACKEND", "software");
    // A render thread, as Plasma has.
    qputenv("QSG_RENDER_LOOP", "threaded");
    qputenv("MALLOC_PERTURB_", "165");

    for (const Phase& phase : kPhases) {
        if (!phaseSelected(phase.name)) continue;
        QProcess process;
        process.setProcessChannelMode(QProcess::ForwardedChannels);
        process.setChildProcessModifier([] { ::prctl(PR_SET_PDEATHSIG, SIGKILL); });
        process.start(QString::fromLocal8Bit(argv[0]), {QLatin1String(phase.name)});
        const std::string name = std::string("phase '") + phase.name + "'";
        if (!process.waitForFinished(60000)) {
            process.kill();
            process.waitForFinished();
            ++g_failures;
            std::fprintf(stderr, "FAIL: %s did not end\n", name.c_str());
        } else if (process.exitStatus() == QProcess::CrashExit) {
            ++g_failures;
            std::fprintf(stderr, "FAIL: %s ends without a crash -- got [signal %d]\n", name.c_str(), process.exitCode());
        } else if (process.exitCode() != 0) {
            ++g_failures;
            std::fprintf(stderr, "FAIL: %s, for what it says above\n", name.c_str());
        }
    }
    if (reportCheckFailures()) return 1;
    return reportNotVerifiedOrPassed();
}
