// SPDX-License-Identifier: GPL-3.0-or-later

// Plasma's settings page in the desktop's own dialog: the screen it is for, the picture as it is drawn, and what
// answers on the service's port. Plasma never tells the page its screen; the page finds out from the wallpaper on
// the desktop the dialog belongs to. That takes Plasma's own dialog class (ConfigView) and a containment, which the
// QML harness has not, and that harness's engine loads no picture. The rest is in qml/tst_config_pane.qml.
//
// The page is the real one and so are its reads. Headless, on two made-up monitors, drawn by the processor.

#include "kde/config_read.h"
#include "tests/loopback_stub.h"

#include <KPluginMetaData>
#include <Plasma/Containment>
#include <Plasma/Corona>
#include <PlasmaQuick/ConfigView>

#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonObject>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScreen>
#include <QTemporaryDir>
#include <QTimer>

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const char* what, const QString& got) {
    ++g_checks;
    if (ok) return;
    ++g_failures;
    std::printf("FAIL: %s -- got [%s]\n", what, qPrintable(got.left(200)));
}

int harnessFault(const QString& why) {
    std::printf("FAIL (harness): %s\n", qPrintable(why));
    return 1;
}

class Shell : public Plasma::Corona {
public:
    QRect screenGeometry(uint) const override { return QRect(0, 0, 800, 600); }
};

// What answers on the service's port.
class Service {
public:
    enum class Mode { Good, Redirect, Trickle };

    Service() {
        m_server.Get("/wallpaper", [this](const httplib::Request& request, httplib::Response& response) {
            {
                const std::lock_guard<std::mutex> lock(m_mutex);
                m_asked = request.get_param_value("output");
            }
            switch (mode.load()) {
            case Mode::Good: return response.set_content(goodAnswer(), "application/json");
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
            response.set_content(goodAnswer(), "application/json");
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

    std::atomic<Mode> mode{Mode::Good};
    std::atomic<int> trickling{0};
    std::atomic<int> elsewhere{0};

private:
    // 448 x 252 blue pixels, as blue, green, red in base64: some 450 KB.
    static std::string goodAnswer() {
        std::string pixels;
        for (int i = 0; i < 448 * 252; ++i) pixels += "/wAA";
        return R"({"set":true,"title":"Rainy Street","picture_of":"one","failed":false,"picture":")" + pixels + "\"}";
    }

    mutable std::mutex m_mutex;
    std::string m_asked;
    std::atomic<bool> m_stopping{false};
    httplib::Server m_server;
    std::thread m_thread;
};

QScreen* screenCalled(const char* name) {
    for (QScreen* screen : QGuiApplication::screens()) {
        if (screen->name() == QLatin1String(name)) return screen;
    }
    return nullptr;
}

// Runs events until `done`, at most `ms`; false when that ran out.
bool within(int ms, const std::function<bool()>& done) {
    QElapsedTimer since;
    since.start();
    while (!done()) {
        if (since.elapsed() > ms) return false;
        QEventLoop loop;
        QTimer::singleShot(10, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return true;
}

QQuickItem* pictureIn(QQuickItem* item) {
    if (item->inherits("QQuickImage") && item->property("source").toString().startsWith(QLatin1String("data:"))) return item;
    for (QQuickItem* child : item->childItems()) {
        if (QQuickItem* found = pictureIn(child)) return found;
    }
    return nullptr;
}

// Takes the change watch's place, whose module is not beside the page in the source tree; the reads are the plugin's.
constexpr const char* kWatch = R"(
import QtQuick
Item {
    signal configChanged()
    function daemonAbsent() { return false; }
    function fetchLabel(output) { return pluginWatch.fetchLabel(output); }
})";

int run(QGuiApplication&) {
    QScreen* const dialogScreen = screenCalled("WPX-DIALOG");
    QScreen* const deskScreen = screenCalled("WPX-DESK");
    if (dialogScreen == nullptr || deskScreen == nullptr) return harnessFault(QStringLiteral("the two monitors are not there"));

    Service service;
    if (!service.start()) return harnessFault(QStringLiteral("the stub could not serve on the service's port"));

    QQuickWindow desk;
    desk.setScreen(deskScreen);
    desk.setGeometry(deskScreen->geometry());
    desk.show();
    auto* const drawn = new QQuickItem(desk.contentItem());

    Shell shell;
    const KPluginMetaData about(QJsonObject{{QStringLiteral("KPlugin"), QJsonObject{{QStringLiteral("Id"), QStringLiteral("wpx.desk")}}}},
                                QString());
    auto* const containment = new Plasma::Containment(&shell, about, {});
    containment->setProperty("wallpaperGraphicsObject", QVariant::fromValue<QObject*>(drawn));

    PlasmaQuick::ConfigView dialog(containment);
    dialog.setScreen(dialogScreen);
    dialog.setGeometry(QRect(dialogScreen->geometry().topLeft(), QSize(600, 400)));
    dialog.show();

    wallpaperx::ConfigWatch pluginWatch;
    QQmlContext context(dialog.rootContext());
    context.setContextProperty(QStringLiteral("pluginWatch"), &pluginWatch);
    QQmlComponent watch(dialog.engine());
    watch.setData(kWatch, QUrl());
    QQmlComponent pane(dialog.engine(), QUrl::fromLocalFile(QStringLiteral(WALLPAPERX_CONFIG_QML)));

    // The page, opened anew and asking at once. Null, with the reason printed, when it could not be.
    const auto open = [&]() -> std::unique_ptr<QQuickItem> {
        std::unique_ptr<QObject> made(pane.createWithInitialProperties(
            {{QStringLiteral("parent"), QVariant::fromValue(dialog.contentItem())},
             {QStringLiteral("width"), 600},
             {QStringLiteral("height"), 400},
             {QStringLiteral("configDialog"), QVariant::fromValue<QObject*>(&dialog)}},
            &context));
        auto* const page = qobject_cast<QQuickItem*>(made.get());
        QObject* loader = nullptr;
        for (QQuickItem* child : page != nullptr ? page->childItems() : QList<QQuickItem*>()) {
            if (child->inherits("QQuickLoader")) loader = child;
        }
        if (loader == nullptr || !loader->setProperty("sourceComponent", QVariant::fromValue(&watch)) ||
            loader->property("item").value<QObject*>() == nullptr) {
            harnessFault(QStringLiteral("the page or its watch did not load: ") + pane.errorString() + watch.errorString());
            return nullptr;
        }
        static_cast<void>(made.release());
        return std::unique_ptr<QQuickItem>(page);
    };
    const auto says = [](const QQuickItem& page) { return page.property("screenSays").toString(); };

    // GOAL: S15.1440 -- in the desktop's own dialog the page is for the monitor that desktop is on, with the dialog on
    //       another. False if it is for the dialog's monitor: it would show the other screen's wallpaper, and its button
    //       open the app on that one.
    // WHY-THIS-SHAPE: two monitors, the dialog on the one the desktop is not on. With one, or both on the same, a page
    //       that asks its own window is right too.
    // CONTROL: control_batch.sh 2026-12-22, each reverted: `root.desktopItem.Screen.name` in backend/kde/kpackage/contents/ui/
    //       config.qml made `root.Screen.name` -> "the service is asked about the monitor the desktop is on -- got
    //       [WPX-DIALOG]"; ConfigRead's bound for /wallpaper made kMaxBodyBytes (backend/kde/config_read.cpp) -> "the
    //       title it answers is shown".
    // COVERAGE-ASSERT: the two windows are checked to be on different monitors first, and the number of checks at the end.
    //       Test-side, same batch: the desktop put on the dialog's monitor -> "the desktop is on WPX-DIALOG and the dialog
    //       on WPX-DIALOG"; a check deleted -> "8 checks ran, 9 expected".
    if (desk.screen() != deskScreen || dialog.screen() != dialogScreen) {
        return harnessFault(QStringLiteral("the desktop is on %1 and the dialog on %2").arg(desk.screen()->name(), dialog.screen()->name()));
    }
    std::unique_ptr<QQuickItem> page = open();
    if (page == nullptr) return 1;
    within(5000, [&] { return !page->property("title").toString().isEmpty(); });
    check(service.asked() == QLatin1String("WPX-DESK"), "the service is asked about the monitor the desktop is on", service.asked());
    check(page->property("title").toString() == QLatin1String("Rainy Street"), "the title it answers is shown", says(*page));

    // GOAL: S15.1441 -- the pixels the service sends are drawn. False if nothing is, or something else.
    // WHY-THIS-SHAPE: read off the dialog as drawn, not from the page's properties: the page writes the picture's header
    //       itself, and one that does not fit leaves an address that looks right and nothing on screen.
    // CONTROL: control_batch.sh 2026-12-22, reverted: the first three characters of stillHeader in config.qml changed -> "the
    //       picture is drawn as the service sent it -- got [no picture shown]".
    QQuickItem* const picture = pictureIn(page.get());
    const bool ready = picture != nullptr && within(5000, [&] { return picture->isVisible() && picture->height() > 0; });
    QString colour = QStringLiteral("no picture shown");
    if (ready) {
        const QPoint middle = picture->mapToScene(QPointF(picture->width() / 2, picture->height() / 2)).toPoint();
        within(3000, [&] {
            const QImage shown = dialog.grabWindow();
            colour = shown.valid(middle) ? shown.pixelColor(middle).name() : QStringLiteral("outside the dialog");
            return colour == QLatin1String("#0000ff");
        });
    }
    check(colour == QLatin1String("#0000ff"), "the picture is drawn as the service sent it", colour);

    // GOAL: S15.1442 -- an answer that sends the page elsewhere is not followed, and the page says it has none. False if
    //       whatever holds the port can make Plasma ask an address of its choosing.
    // CONTROL: control_batch.sh 2026-12-22, reverted: configNetwork()'s ManualRedirectPolicy in backend/kde/config_read.cpp made
    //       NoLessSafeRedirectPolicy -> "a redirect is no answer" and "and is not followed -- got [1]".
    service.mode = Service::Mode::Redirect;
    page = open();
    if (page == nullptr) return 1;
    within(5000, [&] { return !says(*page).isEmpty(); });
    check(says(*page).contains(QLatin1String("did not say what this screen shows")), "a redirect is no answer", says(*page));
    check(service.elsewhere == 0, "and is not followed", QString::number(service.elsewhere));

    // GOAL: S15.1443 -- an answer that trickles in without end is given up after about 5 seconds, and the page says so. False
    //       if every byte begins the wait again: the page would stay blank for as long as they come.
    // WHY-THIS-SHAPE: real bytes and the real limit, waited out this once; a server that sends nothing at all is also
    //       ended by a limit that starts again. Bounded below too, so a read that failed at once is not taken for it.
    // CONTROL: control_batch.sh 2026-12-22, reverted: the QTimer::singleShot in ConfigRead's constructor (backend/kde/
    //       config_read.cpp) made setTransferTimeout(kTimeoutMs) -> "an endless trickle is given up in about 5 s -- got
    //       [9014 ms]" and "and the page says it".
    service.mode = Service::Mode::Trickle;
    QElapsedTimer since;
    since.start();
    page = open();
    if (page == nullptr) return 1;
    const bool said = within(9000, [&] { return !says(*page).isEmpty(); });
    const qint64 took = since.elapsed();
    check(said && took >= 4000 && took < 8000, "an endless trickle is given up in about 5 s", QStringLiteral("%1 ms").arg(took));
    check(says(*page).contains(QLatin1String("did not say what this screen shows")), "and the page says it", says(*page));

    // GOAL: S15.1444 -- when the desktop comes to be on another monitor the page follows, and the question about the earlier one
    //       is dropped at once, its connection closed: the service answers two at a time, and one left waiting there
    //       would make the next "busy". False if the page stays, or the connection lasts to its limit.
    // CONTROL: control_batch.sh 2026-12-22, each reverted, in config.qml's onConnectorChanged: `root.pending?.cancel();` deleted ->
    //       "the question about the earlier monitor is dropped at once"; `root.ask();` deleted -> "the page follows its
    //       desktop to another monitor -- got [WPX-DESK]".
    page = open();
    if (page == nullptr) return 1;
    if (!within(3000, [&] { return service.trickling > 0 && service.asked() == QLatin1String("WPX-DESK"); })) {
        return harnessFault(QStringLiteral("no question about the first monitor is under way"));
    }
    service.mode = Service::Mode::Good;
    desk.setScreen(dialogScreen);
    const bool closed = within(2000, [&] { return service.trickling == 0; });
    check(closed, "the question about the earlier monitor is dropped at once", QString::number(service.trickling));
    within(3000, [&] { return !page->property("title").toString().isEmpty(); });
    check(service.asked() == QLatin1String("WPX-DIALOG"), "the page follows its desktop to another monitor", service.asked());

    constexpr int kExpectedChecks = 9;
    if (g_checks != kExpectedChecks) return harnessFault(QStringLiteral("%1 checks ran, %2 expected").arg(g_checks).arg(kExpectedChecks));
    std::printf("config_pane_desktop: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    const QTemporaryDir scratch;
    QFile monitors(scratch.filePath(QStringLiteral("monitors.json")));
    if (!scratch.isValid() || !monitors.open(QIODevice::WriteOnly)) return harnessFault(QStringLiteral("no scratch folder"));
    monitors.write(R"({"screens": [
        {"name": "WPX-DIALOG", "x": 0, "y": 0, "width": 800, "height": 600, "logicalDpi": 96, "logicalBaseDpi": 96},
        {"name": "WPX-DESK", "x": 800, "y": 0, "width": 800, "height": 600, "logicalDpi": 96, "logicalBaseDpi": 96}]})");
    monitors.close();
    qputenv("QT_QPA_PLATFORM", "offscreen:configfile=" + monitors.fileName().toUtf8());
    qputenv("QT_QUICK_BACKEND", "software");
    QGuiApplication app(argc, argv);
    return run(app);
}
