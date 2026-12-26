// SPDX-License-Identifier: GPL-3.0-or-later

// app/qml/Main.qml offscreen, as main.cpp loads it, with a real KScreenClient reading a fake KScreen
// on a private bus, a real LibraryManager and Importer over scratch folders, and the real
// DaemonClient and ApplyController talking to stand-ins for the daemon and plasmashell. Each phase has a
// window and stand-ins of its own (App below), so it finds alone what it finds in the whole run. Goals
// S15.54, S15.55, S15.82, S15.243, S15.245, S15.248-S15.250, S15.483-S15.486, S15.913, S15.1262-S15.1272, S15.1274, S15.1275,
// S15.1280-S15.1284, S15.1290-S15.1294, S15.1350-S15.1356, S15.1460-S15.1462, S15.1465 and P4.382-P4.384 in GOALS.md, and those named below. Moving and resizing the window, the blur and the glow are the
// live desktop's.

#include "apply_controller.h"
#include "daemon_client.h"
#include "daemon_rules.h"
#include "fake_kscreen.h"
#include "fake_wallpaperx.h"
#include "importer.h"
#include "plasma_controller.h"
#include "plasma_update.h"
#include "preview_color.h"
#include "preview_image_provider.h"
#include "kscreen_client.h"
#include "kscreen_config.h"
#include "kscreen_fixtures.h"
#include "library_manager.h"
#include "library_shelf.h"
#include "open_counter.h"
#include "qml_load.h"
#include "we_fixtures.h"
#include "wpx_fixtures.h"

#include <QDBusArgument>
#include <QDBusObjectPath>
#include <QDropEvent>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QtQuickTest/quicktest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

// Where the app reads what is mounted; a table of this file's own while one is set (MountTable). No test may mount a
// network drive, so this open() takes the place of libc's for the test's own binary and hands every other call on.
namespace {
std::mutex g_tableLock;
std::string g_table;
std::atomic<int> g_tableReads{0};
} // namespace

extern "C" int open(const char* path, int flags, ...) {
    static const auto real = reinterpret_cast<int (*)(const char*, int, mode_t)>(::dlsym(RTLD_NEXT, "open"));
    mode_t mode = 0;
    if ((flags & (O_CREAT | O_TMPFILE)) != 0) {
        va_list rest;
        va_start(rest, flags);
        mode = static_cast<mode_t>(va_arg(rest, unsigned int));
        va_end(rest);
    }
    if (std::strcmp(path, "/proc/self/mountinfo") == 0) {
        std::string table;
        {
            const std::scoped_lock lock(g_tableLock);
            table = g_table;
        }
        if (!table.empty()) {
            ++g_tableReads;
            return real(table.c_str(), flags, mode);
        }
    }
    return real(path, flags, mode);
}

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::check;
using wallpaperx::testing::notVerified;

namespace {

constexpr const char* kGoals = "S15.54, S15.55, S15.82, S15.243, S15.245, S15.248-S15.250, S15.483-S15.486, S15.913, S15.1262-S15.1272, S15.1274, S15.1275, S15.1280-S15.1284, S15.1290-S15.1294, S15.1350-S15.1356, S15.1380-S15.1386, S15.1460-S15.1462, S15.1465, P4.18, P4.30, "
                               "P4.382-P4.384, P4.400, P4.416, P4.419, P4.420, P4.432, P4.435, P4.436, P4.443, P4.451, P4.452, P4.471, P4.475";
constexpr int kWaitMs = 5000;

// Qt answers a platform plugin it cannot load with qFatal, which aborts before this file can
// report anything. That is a property of the Qt install, so it becomes a skip naming it.
QtMessageHandler g_qtHandler = nullptr;
void skipWithoutPlatform(QtMsgType type, const QMessageLogContext& context, const QString& message) {
    if (type == QtFatalMsg && message.contains(QLatin1String("Qt platform plugin"))) {
        notVerified(kGoals, "Qt could not load the offscreen platform plugin: " + message.toStdString());
        std::fflush(stderr);
        std::_Exit(77);
    }
    if (g_qtHandler) {
        g_qtHandler(type, context, message);
    }
}

bool isView(const QQuickItem* item, const char* name) {
    return QLatin1String(item->metaObject()->className()).startsWith(QLatin1String(name));
}

// The first item of the app's view `name` ("WallpaperPanel"), shown or not.
QQuickItem* viewIn(QQuickItem* item, const char* name) {
    for (QQuickItem* child : item->childItems()) {
        if (isView(child, name)) {
            return child;
        }
        if (QQuickItem* found = viewIn(child, name)) {
            return found;
        }
    }
    return nullptr;
}

// The items below `item` standing for one T each: a tile a Wallpaper, a screen or a mirror's band a Monitor.
template <typename T>
void collect(QQuickItem* item, QList<QQuickItem*>& out) {
    for (QQuickItem* child : item->childItems()) {
        if (child->property("modelData").metaType() == QMetaType::fromType<T>()) {
            out.append(child);
        }
        collect<T>(child, out);
    }
}

// The first shown item whose text starts with `prefix`.
QQuickItem* labelStarting(QQuickItem* root, const QString& prefix) {
    for (QQuickItem* item : allInheriting(root, "QQuickItem")) {
        if (item->isVisible() && item->property("text").toString().startsWith(prefix)) {
            return item;
        }
    }
    return nullptr;
}

// The texts shown below `item`, in the order of the file.
QStringList textsUnder(QQuickItem* item) {
    QStringList out;
    for (const QQuickItem* text : allInheriting(item, "QQuickText")) {
        if (text->isVisible() && !text->property("text").toString().isEmpty()) {
            out.append(text->property("text").toString());
        }
    }
    return out;
}

// How many shown texts hold `sentence`: one said in two places counts twice.
int timesShown(QQuickItem* root, const QString& sentence) {
    return int(std::ranges::count_if(textsUnder(root), [&](const QString& text) { return text.contains(sentence); }));
}

QQuickItem* buttonNamed(QQuickItem* root, const QString& text) {
    for (QQuickItem* button : allInheriting(root, "QQuickAbstractButton")) {
        if (button->isVisible() && button->property("text").toString() == text) {
            return button;
        }
    }
    return nullptr;
}

// The row of a setting, by its name.
QQuickItem* rowNamed(QQuickItem* root, const QString& label) {
    for (QQuickItem* row : allInheriting(root, "QQuickColumnLayout")) {
        if (row->isVisible() && row->property("label").toString() == label) {
            return row;
        }
    }
    return nullptr;
}

QQuickItem* shownInheriting(QQuickItem* root, const char* className) {
    for (QQuickItem* item : allInheriting(root, className)) {
        if (item->isVisible()) {
            return item;
        }
    }
    return nullptr;
}

QRectF sceneRect(const QQuickItem* item) {
    return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
}

// Layouts place their children only when the window is polished.
bool settle(QQuickWindow& window) {
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
    return !QQuickTest::qIsPolishScheduled(&window) || QQuickTest::qWaitForPolish(&window, kWaitMs);
}

// A click in the middle of `item`, as the user makes one.
void clickOn(QQuickWindow& window, QQuickItem* item) {
    QTest::mouseClick(&window, Qt::LeftButton, {}, item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint());
}

const QString kSetOnEvery = QStringLiteral("Set on every screen");

struct Screen {
    const char* name;
    qlonglong id;
    qlonglong x, y, width, height;
    QVariant mirrorOf = {};
    // 1 is KDE's primary.
    qlonglong priority = 2;
    // The name its EDID gives; none leaves it called by its connector.
    const char* model = nullptr;
};

QVariantMap layoutOf(const QList<Screen>& screens) {
    QVariantList outputs;
    for (const Screen& s : screens) {
        outputs.append(output({.name = QString::fromUtf8(s.name), .id = s.id, .x = s.x, .y = s.y, .width = s.width, .height = s.height,
                               .priority = s.priority, .replicationSource = s.mirrorOf}));
    }
    return configOf(outputs);
}

struct Window {
    QQuickWindow& window;
    KScreenClient& client;
    FakeKScreen& fake;

    // Serves `config`, waits until the client holds it and the window is laid out, and returns the
    // picker; nothing, with the check failed, when that does not happen.
    QQuickItem* show(const char* scenario, const QVariantMap& config, QSize size) {
        const auto want = parseKScreenConfig(config);
        window.resize(size);
        fake.config = config;
        client.refresh();
        if (!want || !waitFor([&] { return client.state() == KScreenClient::State::Ready && client.monitors() == *want; }, kWaitMs)) {
            expect(false, QStringLiteral("%1: the client never took the layout; it is state %2").arg(QLatin1String(scenario)).arg(int(client.state())));
            return nullptr;
        }
        if (!waitFor([&] { return window.width() == size.width() && window.height() == size.height(); }, kWaitMs) || !settle(window)) {
            notVerified(scenario, "the offscreen window was not resized and laid out");
            return nullptr;
        }
        QQuickItem* picker = viewIn(window.contentItem(), "MonitorPicker");
        if (!picker) {
            expect(false, QStringLiteral("%1: Main.qml holds no MonitorPicker").arg(QLatin1String(scenario)));
        }
        return picker;
    }
};

struct Services {
    FakeDaemon& daemonFake;
    DaemonClient& daemon;
    ApplyController& applier;
};

// What an App finds at its start.
struct Given {
    QList<Screen> screens = {};
    // The wallpaper folders, by name.
    QList<QPair<QString, Entries>> wallpapers = {};
    // Connector -> the folder of the video wallpaper the daemon says it shows.
    QMap<QString, QString> showing = {};
    // Read once the other services are, for what depends on the order they answer in.
    enum class Last { Any, Library, Daemon } last = Last::Any;
    // The library's quiet period; a long one leaves only rescan() and an import to start a scan.
    int settleMs = 30;
    // The wallpapers folder is a file, so the library cannot be read.
    bool libraryIsFile = false;
    // Listed as a Workshop item.
    QList<QPair<QString, Entries>> items = {};
    bool canMinimise = true;
    // The daemon has its name and answers no GetStatus, until a phase releases them. It then has nothing to be read.
    bool daemonHangs = false;
    // The screen the app is started for, asked for before anything is read, as main.cpp does.
    QString asked = {};
};

// Every value a colour of the window has had, from before anything was read: one of a moment is among them.
class Colours {
public:
    void follow(QObject& window, const char* property) {
        m_colour = std::make_unique<QQmlExpression>(qmlContext(&window), &window, QString::fromLatin1(property));
        m_colour->setNotifyOnValueChanged(true);
        QObject::connect(m_colour.get(), &QQmlExpression::valueChanged, m_colour.get(), [this] { note(); });
        note();
    }
    void stop() { m_colour.reset(); }
    QString last() const { return m_seen.value(m_seen.size() - 1); }
    QString text() const { return m_seen.join(u' '); }

private:
    void note() {
        const QString now = m_colour->evaluate().value<QColor>().name();
        if (m_seen.isEmpty() || m_seen.last() != now) m_seen.append(now);
    }
    std::unique_ptr<QQmlExpression> m_colour;
    QStringList m_seen;
};

// The app's window and what stands behind it, made and wired as main.cpp does.
class App {
public:
    // `folder` must not exist yet: everything the app reads or writes is in it.
    App(const QString& folder, const Given& given) : m_folder(folder) {
        fake = std::make_unique<FakeKScreen>(QStringLiteral("io.wallpaperx.test.FakeKScreen.main"));
        daemonFake = std::make_unique<FakeDaemon>(QStringLiteral("io.wallpaperx.test.Daemon.main"), &m_log);
        shellFake = std::make_unique<FakeShell>(QStringLiteral("io.wallpaperx.test.PlasmaShell.main"), &m_log);
        const QString wallpapers = wallpapersDirectory(folder);
        steam = folder + QStringLiteral("/steam");
        bool written = QDir().mkpath(steamItemFolder(steam)) && writeSteamRoot(steam, {steam}).isEmpty() &&
                       (given.libraryIsFile ? writeBytes(wallpapers, "a file") : QDir().mkpath(wallpapers));
        for (const auto& [name, entries] : given.wallpapers) written = written && writeFolder(wallpapers + u'/' + name, entries).isEmpty();
        for (const auto& [id, entries] : given.items) written = written && writeItem(steam, id, entries).isEmpty();
        if (!written) {
            testing::harnessFailure("the app's folders could not be written in " + folder.toStdString());
            return;
        }
        const QString fault = fake->start() + daemonFake->start() + shellFake->start();
        if (!fault.isEmpty()) {
            notVerified(kGoals, "the stand-ins for KScreen, the daemon and plasmashell could not stand up: " + fault.toStdString());
            return;
        }
        // A screen with no name in its EDID keeps its connector's: its read is never answered.
        const bool named = std::ranges::any_of(given.screens, [](const Screen& s) { return s.model != nullptr; });
        fake->edidMode = named ? FakeKScreen::Mode::Answer : FakeKScreen::Mode::Hold;
        fake->config = layoutOf(given.screens);
        QJsonArray desktops;
        for (const Screen& s : given.screens) {
            const QString connector = QString::fromUtf8(s.name);
            const int index = int(shellFake->state.order.size());
            shellFake->state.order.append(connector);
            desktops.append(plasmaDesktop(index, index, "A"));
            daemonFake->outputs.insert(connector, index);
            if (s.model != nullptr) fake->edids.insert(int(s.id), edidNamed(s.model));
            if (const QString shows = given.showing.value(connector); !shows.isEmpty()) {
                daemonFake->wallpapers.insert(index);
                daemonFake->screens.insert(index, FakeDaemon::Shown{QStringLiteral("video"), wallpapers + u'/' + shows + QStringLiteral("/assets/video.mp4"), {}});
            }
        }
        shellFake->state.desktops = desktops;

        client = std::make_unique<KScreenClient>(dbusSource(fake->service()));
        library = std::make_unique<LibraryManager>(wallpapers, given.settleMs, 200, LibraryManager::Watching::Inotify, 2000, QStringList{steam});
        importer = std::make_unique<Importer>(folder, wallpapers, 30);
        // As main.cpp connects them; beforeReveal is what a phase does at that moment.
        importer->setWallpapers([this] {
            return library->state() == LibraryManager::State::Loading ? std::nullopt : std::optional(library->wallpapers());
        });
        QObject::connect(library.get(), &LibraryManager::stateChanged, importer.get(), &Importer::wallpapersListed);
        QObject::connect(importer.get(), &Importer::imported, library.get(), [this](const QString& path) {
            if (beforeReveal) beforeReveal();
            library->reveal(path);
        });
        daemon = std::make_unique<DaemonClient>(QDBusConnection::sessionBus(), daemonFake->service(), DaemonTimeouts{given.daemonHangs ? 600000 : 2000, 1500});
        plasma = std::make_unique<PlasmaController>(QDBusConnection::sessionBus(), shellFake->service(), 2000);
        applier = std::make_unique<ApplyController>(*client, *library, *daemon, *plasma, folder + QStringLiteral("/screen-settings.json"));
        shelf = std::make_unique<LibraryShelf>(*library, *daemon, folder + QStringLiteral("/library.json"));
        QObject::connect(applier.get(), &ApplyController::wallpaperSet, shelf.get(), &LibraryShelf::noteSet);
        update = std::make_unique<PlasmaUpdate>(QDBusConnection::sessionBus(), *daemon);
        engine = std::make_unique<QQmlEngine>();
        engine->addImageProvider(QString::fromLatin1(kPreviewProviderId), new PreviewImageProvider);
        QQmlComponent component(engine.get());
        component.loadFromModule("WallpaperX", "Main");
        const QVariantMap properties{{QStringLiteral("kscreen"), QVariant::fromValue(client.get())},
                                     {QStringLiteral("library"), QVariant::fromValue(library.get())},
                                     {QStringLiteral("shelf"), QVariant::fromValue(shelf.get())},
                                     {QStringLiteral("importer"), QVariant::fromValue(importer.get())},
                                     {QStringLiteral("daemon"), QVariant::fromValue(daemon.get())},
                                     {QStringLiteral("applier"), QVariant::fromValue(applier.get())},
                                     {QStringLiteral("plasmaUpdate"), QVariant::fromValue(update.get())},
                                     {QStringLiteral("canMinimise"), given.canMinimise}};
        object.reset(component.createWithInitialProperties(properties));
        window = qobject_cast<QQuickWindow*>(object.get());
        if (window == nullptr) {
            // Blamed on the file, the test's own initial properties, or a missing Qt module (qml_load.h).
            // CONTROL: control_batch.sh 2026-12-20, reverted: app/qml/Main.qml given `required property int neverGiven` -> red,
            //       "FAIL: app/qml/Main.qml did not load: ...Required property neverGiven was not initialized".
            reportLoadFailure(component, properties, QStringLiteral("app/qml/Main.qml"));
            return;
        }
        panelColours.follow(*object, "panelAccent");
        windowColours.follow(*object, "accent");
        window->requestActivate();
        if (!QTest::qWaitForWindowExposed(window) || !QTest::qWaitForWindowActive(window)) {
            notVerified(kGoals, "the offscreen window was never exposed and active");
            return;
        }
        client->ask(given.asked);
        client->refresh();
        const auto want = parseKScreenConfig(fake->config.toMap());
        const auto screensRead = [&] {
            return client->state() == KScreenClient::State::Ready && want && client->monitors().size() == want->size() &&
                   std::ranges::all_of(given.screens, [&](const Screen& s) {
                       return s.model == nullptr || client->screenName(QString::fromUtf8(s.name)) == QLatin1String(s.model);
                   });
        };
        if (given.daemonHangs) daemonFake->hold = {QStringLiteral("GetStatus")};
        const auto daemonRead = [&] { return given.daemonHangs ? !daemonFake->held.isEmpty() : daemon->state() == DaemonClient::State::Ready; };
        const auto libraryRead = [&] {
            return library->state() != LibraryManager::State::Loading && library->wallpapers().size() == given.wallpapers.size() + given.items.size();
        };
        bool read = true;
        if (given.last != Given::Last::Daemon) daemon->refresh();
        if (given.last != Given::Last::Library) library->rescan();
        if (given.last == Given::Last::Daemon) {
            read = waitFor([&] { return screensRead() && libraryRead(); }, kWaitMs);
            daemon->refresh();
        } else if (given.last == Given::Last::Library) {
            read = waitFor([&] { return screensRead() && daemonRead(); }, kWaitMs);
            library->rescan();
        }
        read = waitFor([&] { return screensRead() && daemonRead() && libraryRead(); }, kWaitMs) && read;
        // CONTROL: test-side, control_batch.sh 2026-12-20, reverted: the library never read (rescan() above taken out) -> red, "the app never
        //       read its screens (state 1), its daemon (1) and its library (0".
        if (!read || !settle(*window)) {
            expect(false, QStringLiteral("the app never read its screens (state %1), its daemon (%2) and its library (%3, %4 listed)")
                              .arg(int(client->state())).arg(int(daemon->state())).arg(int(library->state())).arg(library->wallpapers().size()));
            return;
        }
        m_ok = true;
    }
    ~App() {
        panelColours.stop();
        windowColours.stop();
        // The window first: its bindings read everything else.
        object.reset();
        engine.reset();
        update.reset();
        shelf.reset();
        applier.reset();
        plasma.reset();
        daemon.reset();
        shellFake.reset();
        daemonFake.reset();
        importer.reset();
        library.reset();
        client.reset();
        fake.reset();
    }
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    // False, with the reason reported, when there is no window to grade or it never read what stands behind it.
    bool ok() const { return m_ok; }
    QQuickItem* root() const { return window->contentItem(); }
    QString folderOf(const char* name) const { return library->directory() + u'/' + QString::fromLatin1(name); }
    Window view() const { return Window{*window, *client, *fake}; }
    Services services() const { return Services{*daemonFake, *daemon, *applier}; }

    // The item standing for the wallpaper in the folder `name`, or for the screen `connector`.
    QQuickItem* tile(const char* name) const {
        QList<QQuickItem*> tiles;
        collect<Wallpaper>(root(), tiles);
        for (QQuickItem* tile : tiles) {
            if (tile->property("modelData").value<Wallpaper>().filePath == folderOf(name)) return tile;
        }
        return nullptr;
    }
    QQuickItem* screen(const char* connector) const {
        QList<QQuickItem*> tiles;
        collect<Monitor>(root(), tiles);
        for (QQuickItem* tile : tiles) {
            if (tile->property("modelData").value<Monitor>().outputName == QLatin1String(connector)) return tile;
        }
        return nullptr;
    }
    // A click as the user makes one; false, with a check failed, where there is nothing shown to click. One in a column that
    // scrolls is scrolled to first.
    bool click(QQuickItem* item, const char* what, bool twice = false) {
        settle(*window);
        if (item == nullptr || !item->isVisible()) {
            expect(false, QStringLiteral("the window shows no %1 to click").arg(QLatin1String(what)));
            return false;
        }
        QQuickItem* const scrolled = scrolledBy(item);
        if (scrolled != nullptr && scrolled->parentItem()->inherits("QQuickScrollView")) {
            bringIntoView(scrolled, item);
            settle(*window);
        }
        if (twice) {
            QTest::mouseDClick(window, Qt::LeftButton, {}, sceneRect(item).center().toPoint());
        } else {
            clickOn(*window, item);
        }
        return settle(*window);
    }

    // What the daemon was sent since `from`, but for its status, a wallpaper as "river on 0". Read once no Apply runs, whose later
    // calls go only as its earlier ones are answered, and after a status read sent last, which the bus brings it last.
    QString sentSince(qsizetype from) {
        settle(*window);
        if (!waitFor([&] { return applier->applyState() != ApplyController::Progress::Working; }, kWaitMs)) {
            return QStringLiteral("(an Apply never ended)");
        }
        const qsizetype reads = daemonFake->named(QStringLiteral("GetStatus")).size();
        daemon->refresh();
        if (!waitFor([&] { return daemonFake->named(QStringLiteral("GetStatus")).size() > reads; }, kWaitMs)) {
            return QStringLiteral("(its status was never read)");
        }
        QStringList out;
        for (const FakeCall& call : daemonFake->calls.mid(from)) {
            if (call.member == u"SetWallpaperWithProperties") {
                out.append(QStringLiteral("%1 on %2").arg(call.args.value(1).toString().section(u'/', -3, -3)).arg(call.args.value(2).toInt()));
            } else if (call.member != u"GetStatus") {
                out.append(call.member);
            }
        }
        return out.join(u", ");
    }

    // What the panel says it is about, in its own order: "Showing now" where the wallpaper is the screen's, its title, the Set
    // button, the screen, and what that screen has where there is no wallpaper to show. "Selected" and "x", a button that closes
    // it, are looked for because the panel must have neither: every phase that opens a wallpaper compares the whole. "Set on every
    // screen" is left out: which screens there are and what they show decide it, not what the panel is about (setButtons).
    QString panelSays() const {
        settle(*window);
        QQuickItem* const panel = viewIn(root(), "WallpaperPanel");
        if (panel == nullptr || !panel->isVisible()) {
            return QStringLiteral("(no panel)");
        }
        QStringList titles{QStringLiteral("Selected"), QStringLiteral("Showing now"), QStringLiteral("WallpaperX cannot show this one")};
        for (const Wallpaper& w : library->wallpapers()) titles.append(w.displayTitle());
        QStringList out;
        for (const QString& text : textsUnder(panel)) {
            if (text == kSetOnEvery) continue;
            if (titles.contains(text) || text.startsWith(u"On ") || text.startsWith(u"Set on ") || text.startsWith(u"Choose a screen") || text.contains(u" shows ")) {
                out.append(text);
            }
        }
        if (buttonNamed(panel, QStringLiteral("Close")) != nullptr) out.append(QStringLiteral("x"));
        return out.join(u'|');
    }

    std::unique_ptr<FakeKScreen> fake;
    std::unique_ptr<FakeDaemon> daemonFake;
    std::unique_ptr<FakeShell> shellFake;
    std::unique_ptr<KScreenClient> client;
    std::unique_ptr<LibraryManager> library;
    std::unique_ptr<Importer> importer;
    std::unique_ptr<DaemonClient> daemon;
    std::unique_ptr<PlasmaController> plasma;
    std::unique_ptr<ApplyController> applier;
    std::unique_ptr<LibraryShelf> shelf;
    std::unique_ptr<PlasmaUpdate> update;
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QObject> object;
    QQuickWindow* window = nullptr;
    QString steam;
    std::function<void()> beforeReveal;
    // Every colour the panel, and the window, had since it was made.
    Colours panelColours;
    Colours windowColours;

private:
    QString m_folder;
    CallLog m_log;
    bool m_ok = false;
};

// PLAN's video under another title and with a preview of one colour.
Entries videoOf(const char* title, QRgb colour) {
    QImage image(128, 72, QImage::Format_RGB32);
    image.fill(colour);
    Entries entries = planEntries(titled(title));
    QBuffer buffer(&entries[1].second);
    buffer.open(QIODevice::WriteOnly | QIODevice::Truncate);
    image.save(&buffer, "PNG");
    return entries;
}
constexpr QRgb kRed = qRgb(200, 30, 30);
constexpr QRgb kGreen = qRgb(30, 200, 30);
constexpr QRgb kBlue = qRgb(30, 30, 200);

// Three wallpapers that can be used and one that cannot, "fort".
QList<QPair<QString, Entries>> someWallpapers() {
    return {{QStringLiteral("ocean"), videoOf("Ocean Waves", kRed)},
            {QStringLiteral("river"), videoOf("River", kGreen)},
            {QStringLiteral("night"), videoOf("Night", kBlue)},
            {QStringLiteral("fort"), {{QStringLiteral("wallpaper.json"), "hello"}}}};
}
// Two screens side by side by their names, the first the primary.
QList<Screen> twoScreens() {
    return {{"DP-1", 1, 0, 0, 1920, 1080, {}, 1, "Studio"}, {"DP-2", 2, 1920, 0, 1920, 1080, {}, 2, "Dell"}};
}

// The settings for every screen, opened with the gear and closed with their own button, as the user does; reported where
// they do not.
void everyScreenSettings(QQuickWindow& window, bool open) {
    QQuickItem* const settings = viewIn(window.contentItem(), "SettingsView");
    if (settings == nullptr) {
        expect(false, QStringLiteral("the window has no settings for every screen"));
        return;
    }
    if (settings->isVisible() != open) {
        settle(window);
        if (QQuickItem* button = buttonNamed(window.contentItem(), open ? QStringLiteral("Settings") : QStringLiteral("Close settings"))) {
            clickOn(window, button);
        }
    }
    const bool done = waitFor([&] { return settings->isVisible() == open; }, kWaitMs) && settle(window);
    expect(done, open ? QStringLiteral("the settings for every screen did not open from the \"Settings\" button")
                      : QStringLiteral("the settings for every screen did not close from \"Close settings\""));
}

// The choice box, or the switch, of the shown setting named `label`; null for none. The settings for every screen and the panel are never
// shown together, so of a name both have it is the one the user sees.
QQuickItem* boxNamed(QQuickItem* root, const char* label) {
    QQuickItem* const row = rowNamed(root, QString::fromLatin1(label));
    return row != nullptr ? shownInheriting(row, "QQuickComboBox") : nullptr;
}
QQuickItem* switchNamed(QQuickItem* root, const char* label) {
    QQuickItem* const row = rowNamed(root, QString::fromLatin1(label));
    return row != nullptr ? shownInheriting(row, "QQuickSwitch") : nullptr;
}

// What a choice box shows, quoted, or how a switch stands, "none" where none is drawn; then " greyed" while it cannot be used.
QString valueOf(const QQuickItem* control) {
    if (control == nullptr) return QStringLiteral("(missing)");
    const QString greyed = control->isEnabled() ? QString() : QStringLiteral(" greyed");
    if (control->inherits("QQuickComboBox")) return u'"' + control->property("displayText").toString() + u'"' + greyed;
    bool drawn = control->isVisible();
    for (const QQuickItem* up = control; up != nullptr; up = up->parentItem()) drawn = drawn && up->opacity() > 0.05;
    return (!drawn ? QStringLiteral("none") : control->property("checked").toBool() ? QStringLiteral("on") : QStringLiteral("off")) + greyed;
}

// Chooses entry `index` of a choice box as the ComboBox does (see S15.245).
void chooseEntry(QQuickItem* box, int index) {
    box->setProperty("currentIndex", index);
    QMetaObject::invokeMethod(box, "activated", Q_ARG(int, index));
}

void screenFollowed(const QString& scratch) {
    // DP-2 is the primary, listed second; the third screen shows nothing of WallpaperX's.
    const Given given{.screens = {{"DP-1", 1, 0, 0, 1920, 1080, {}, 2, "Studio"}, {"DP-2", 2, 1920, 0, 1920, 1080, {}, 1, "Dell"},
                                  {"DP-3", 3, 3840, 0, 1920, 1080, {}, 3, "Beamer"}},
                      .wallpapers = someWallpapers(),
                      .showing = {{QStringLiteral("DP-1"), QStringLiteral("river")}, {QStringLiteral("DP-2"), QStringLiteral("ocean")}}};
    const QString dell = QStringLiteral("Showing now|Ocean Waves|Set on Dell again|On Dell");

    // GOAL: S15.1262 -- the window starts with the primary screen chosen and the panel on the wallpaper it has, whichever is read last,
    //       the library or what the screens show.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/Main.qml, onWantedSelectionChanged deleted -> red, "S15.1262: at
    //       the start, the library read last, "; app/kde/kscreen_client.cpp, the primary not looked for -> red, "S15.1262: at the start,
    //       the daemon read last, DP-1 is chosen".
    {
        Given last = given;
        last.last = Given::Last::Library;
        App app(scratch + QStringLiteral("/followed-library-last"), last);
        if (!app.ok()) return;
        const QString says = app.panelSays();
        expect(app.client->selectedOutput() == u"DP-2" && says == dell,
               QStringLiteral("S15.1262: at the start, the library read last, %1 is chosen and the panel says [%2]").arg(app.client->selectedOutput(), says));
    }
    Given last = given;
    last.last = Given::Last::Daemon;
    App app(scratch + QStringLiteral("/followed"), last);
    if (!app.ok()) return;
    const QString atStart = app.panelSays();
    expect(app.client->selectedOutput() == u"DP-2" && atStart == dell,
           QStringLiteral("S15.1262: at the start, the daemon read last, %1 is chosen and the panel says [%2]").arg(app.client->selectedOutput(), atStart));

    // GOAL: S15.1262 -- while the user has opened nothing, choosing a screen turns the panel to what that screen has, one after another;
    //       none of them counts as opened. A wallpaper the user opened stays, whatever other screen is chosen, with no "Selected" over it
    //       and no button to close it; on a screen that shows it, it is under "Showing now".
    // WHY-THIS-SHAPE: what a following that counts as opening breaks is only the next choice, so three are made in a row; screens and
    //       wallpapers are clicked, and the panel is read as the user reads it. River is opened with Dell chosen and is what Studio shows,
    //       and Beamer, which shows nothing, comes after it, so "stays open" is not taken for "follows".
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: onSelectionChanged opening whatever the library has
    //       selected, wanted or not -> red, "S15.1262: choosing Studio, Beamer and Dell"; chosenFolder's `?.folder` made `?.none` -> red,
    //       the same; openedPath emptied whenever another screen is chosen -> red, "S15.1262: River opened, then Studio and Beamer
    //       chosen"; the panel's `opened` made `window.openedPath !== ""` -> red, the same; app/qml/WallpaperPanel.qml's caption saying "Selected" over an opened one -> red, "the panel says [Selected|River";
    //       a button "Close" shown there with one opened -> red, "the panel says [River|Set on Dell|On Dell|x]".
    app.click(app.screen("DP-1"), "Studio");
    const QString studio = app.panelSays();
    app.click(app.screen("DP-3"), "Beamer");
    const QString beamer = app.panelSays();
    app.click(app.screen("DP-2"), "Dell");
    const QString back = app.panelSays();
    expect(studio == u"Showing now|River|Set on Studio again|On Studio" && beamer == u"On Beamer|Beamer shows nothing set by WallpaperX." && back == dell,
           QStringLiteral("S15.1262: choosing Studio, Beamer and Dell, the panel says [%1], [%2] and [%3]").arg(studio, beamer, back));
    app.click(app.tile("river"), "River");
    const QString opened = app.panelSays();
    app.click(app.screen("DP-1"), "Studio");
    const QString openedStudio = app.panelSays();
    app.click(app.screen("DP-3"), "Beamer");
    const QString openedBeamer = app.panelSays();
    expect(opened == u"River|Set on Dell|On Dell" && openedStudio == studio && openedBeamer == u"River|Set on Beamer|On Beamer",
           QStringLiteral("S15.1262: River opened, then Studio and Beamer chosen, the panel says [%1], [%2] and [%3]").arg(opened, openedStudio, openedBeamer));

    // GOAL: S15.1290 -- with a wallpaper opened, a click on the screen already chosen, a click on the wallpaper that screen shows, and a
    //       Set each put the panel back on what the chosen screen shows, and it follows that screen from then on.
    // WHY-THIS-SHAPE: each way starts from a wallpaper opened anew, checked, and is followed by another screen chosen, since a panel that
    //       only looks right would stay behind there. Beamer shows nothing, so a click on it is the only way back.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/MonitorPicker.qml not saying the chosen screen was clicked
    //       again -> red, "S15.1290: a wallpaper opened and the screen already chosen clicked"; app/qml/Main.qml's open() opening the
    //       chosen screen's own too -> red, "S15.1290: a wallpaper opened and the wallpaper the screen shows clicked"; its
    //       onSetShownChanged deleted -> red, "S15.1290: a wallpaper opened and it set".
    // COVERAGE-ASSERT: all three ways were graded.
    struct Way {
        const char* what;
        const char* connector;
        const char* opens;
        const char* openedSays;
        std::function<void()> act;
        QString then;
    };
    const Way ways[] = {
        {"the screen already chosen clicked", "DP-3", "river", "River|Set on Beamer|On Beamer", [&] { app.click(app.screen("DP-3"), "Beamer"); }, beamer},
        {"the wallpaper the screen shows clicked", "DP-2", "night", "Night|Set on Dell|On Dell", [&] { app.click(app.tile("ocean"), "Ocean Waves"); }, dell},
        {"it set", "DP-2", "night", "Night|Set on Dell|On Dell",
         [&] {
             app.click(buttonNamed(app.root(), QStringLiteral("Set on Dell")), "\"Set on Dell\"");
             static_cast<void>(waitFor([&] { return app.applier->applyState() != ApplyController::Progress::Working && app.panelSays().startsWith(u"Showing now"); }, kWaitMs));
         },
         QStringLiteral("Showing now|Night|Set on Dell again|On Dell")},
    };
    int graded = 0;
    for (const Way& way : ways) {
        // Twice: the first may be the way back itself, from a wallpaper the way before left open.
        app.click(app.screen(way.connector), way.connector);
        app.click(app.screen(way.connector), way.connector);
        app.click(app.tile(way.opens), way.opens);
        const QString before = app.panelSays();
        way.act();
        const QString then = app.panelSays();
        app.click(app.screen("DP-1"), "Studio");
        const QString next = app.panelSays();
        expect(before == QLatin1String(way.openedSays) && then == way.then && next == studio,
               QStringLiteral("S15.1290: a wallpaper opened and %1, the panel said [%2], then [%3], and with Studio chosen [%4]")
                   .arg(QLatin1String(way.what), before, then, next));
        ++graded;
    }
    expect(graded == 3, QStringLiteral("S15.1290: %1 of 3 ways were graded").arg(graded));
    app.click(app.screen("DP-2"), "Dell");
    const QString now = app.panelSays();

    // GOAL: S15.1262 -- one that cannot be used opens like any other, with why and no Set button; an opened wallpaper that leaves the library
    //       is forgotten, and the panel is back on the chosen screen's.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: panelWallpaper always the library's selected one ->
    //       red, "S15.1262: the broken one opened"; onOpenedWallpaperChanged's `window.openedPath = ""` deleted -> red, "S15.1262: the
    //       broken one gone from the library"; app/qml/WallpaperPanel.qml, the Set buttons' column visible whatever is chosen -> red, "Set on
    //       Dell|On Dell], and "Set on every screen" 1".
    app.click(app.tile("fort"), "the broken wallpaper");
    const QString broken = app.panelSays();
    const bool every = buttonNamed(app.root(), kSetOnEvery) != nullptr;
    expect(broken == u"fort|WallpaperX cannot show this one|On Dell" && !every,
           QStringLiteral("S15.1262: the broken one opened, the panel says [%1], and \"Set on every screen\" %2").arg(broken).arg(every));
    const bool gone = QDir(app.folderOf("fort")).removeRecursively() && waitFor([&] { return app.library->wallpapers().size() == 3; }, kWaitMs);
    const QString after = app.panelSays();
    expect(gone && after == now && now.startsWith(u"Showing now|Night"), QStringLiteral("S15.1262: the broken one gone from the library (%1), the panel says [%2]").arg(gone).arg(after));
}

// What the window says each screen shows: every screen in the drawing with its words and the wallpaper its picture is of, the
// wallpaper the tint behind them is made from, the accent, and the marks in the library.
QString shownEverywhere(App& app) {
    settle(*app.window);
    const auto pictureOf = [&](const QQuickItem* image) {
        const QUrl source = image->property("source").toUrl();
        for (const Wallpaper& w : app.library->wallpapers()) {
            if (!source.isEmpty() && source == w.previewSource()) return w.displayTitle();
        }
        return source.isEmpty() ? QStringLiteral("no picture") : source.toString();
    };
    QStringList out;
    QList<QQuickItem*> screens;
    collect<Monitor>(app.root(), screens);
    for (QQuickItem* screen : std::as_const(screens)) {
        QStringList pictures;
        for (const QQuickItem* image : allInheriting(screen, "QQuickImage")) pictures.append(pictureOf(image));
        out.append(QStringLiteral("%1 [%2]").arg(textsUnder(screen).join(u'/'), pictures.join(u'/')));
    }
    for (QQuickItem* image : allInheriting(app.root(), "QQuickImage")) {
        bool ofAView = false;
        for (const QQuickItem* above = image; above != nullptr; above = above->parentItem()) {
            ofAView = ofAView || isView(above, "LibraryView") || isView(above, "WallpaperPanel") || isView(above, "SettingsView");
        }
        if (!ofAView) out.append(QStringLiteral("tint [%1]").arg(pictureOf(image)));
    }
    out.append(QStringLiteral("accent %1").arg(app.window->property("accent").value<QColor>().name()));
    QList<QQuickItem*> tiles;
    collect<Wallpaper>(app.root(), tiles);
    for (QQuickItem* tile : std::as_const(tiles)) {
        for (const QString& text : textsUnder(tile)) {
            if (text.startsWith(u"On ")) out.append(tile->property("modelData").value<Wallpaper>().displayTitle() + u' ' + text);
        }
    }
    return out.join(u"; ");
}

QString accentOf(QRgb colour) {
    QImage image(64, 36, QImage::Format_RGB32);
    image.fill(colour);
    const auto accent = pictureColor(image);
    return accent ? accent->name() : QStringLiteral("(none)");
}

// GOAL: S15.1460 -- started for a screen that is not the primary, the window comes up on it and its wallpaper. S15.1461: a screen asked for of
//       the open window closes the settings and shows that screen, also when it was the chosen one; with none open they stay closed.
//       S15.1462: a name that is no screen here leaves the settings open and the screen as it was.
// WHY-THIS-SHAPE: asked of the KScreenClient, as main.cpp's handler does; how the name gets there is app_single_instance's (screenAsked).
//       Each row starts from the settings as given, so that one which only turns them over is caught where none were open.
// CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/kde/kscreen_client.cpp, settleReady()'s ask() deleted -> red, "S15.1460:
//       started for DP-2 the window has [DP-1"; ask() saying so whatever select() answers -> red, "S15.1462: asked for one there is none of";
//       app/qml/Main.qml, onAskedFor() emptied -> red, "S15.1461: asked for DP-1, the settings open 1"; its test of settingsOpen removed ->
//       red, "S15.1461: asked for DP-1, no settings open"; made onSelectionChanged() -> red, "S15.1461: asked for DP-1, the chosen one".
void screenAskedFor(const QString& scratch) {
    Given given{.screens = twoScreens(), .wallpapers = someWallpapers(),
                .showing = {{QStringLiteral("DP-1"), QStringLiteral("river")}, {QStringLiteral("DP-2"), QStringLiteral("ocean")}}};
    given.asked = QStringLiteral("DP-2");
    App app(scratch + QStringLiteral("/asked"), given);
    if (!app.ok()) return;
    const QString studio = QStringLiteral("DP-1, settings 0, Showing now|River|Set on Studio again|On Studio");
    const QString dell = QStringLiteral("DP-2, settings 0, Showing now|Ocean Waves|Set on Dell again|On Dell");
    const auto seen = [&] {
        settle(*app.window);
        const QQuickItem* const settings = viewIn(app.root(), "SettingsView");
        const bool open = settings != nullptr && settings->isVisible();
        return QStringLiteral("%1, settings %2, %3").arg(app.client->selectedOutput()).arg(open).arg(open ? QString() : app.panelSays());
    };
    const QString atStart = seen();
    expect(atStart == dell, QStringLiteral("S15.1460: started for DP-2 the window has [%1]").arg(atStart));

    struct Row {
        const char* id;
        const char* what;
        QString name;
        bool settings;
        QString want;
    };
    const QString inSettings = QStringLiteral("DP-1, settings 1, ");
    for (const Row& row : {Row{"S15.1461", "DP-1", QStringLiteral("DP-1"), true, studio}, Row{"S15.1461", "DP-1, the chosen one", QStringLiteral("DP-1"), true, studio},
                           Row{"S15.1461", "DP-1, no settings open", QStringLiteral("DP-1"), false, studio},
                           Row{"S15.1462", "one there is none of", QStringLiteral("DP-9"), true, inSettings}, Row{"S15.1462", "none", {}, true, inSettings},
                           Row{"S15.1462", "a hostile one", QStringLiteral("DP-2\n<b>%1</b>; rm -rf ~"), true, inSettings},
                           Row{"S15.1461", "DP-2", QStringLiteral("DP-2"), true, dell}}) {
        everyScreenSettings(*app.window, row.settings);
        app.client->ask(row.name);
        const QString now = seen();
        expect(now == row.want, QStringLiteral("%1: asked for %2, the settings open %3, the window has [%4]")
                                    .arg(QLatin1String(row.id), QLatin1String(row.what)).arg(row.settings).arg(now));
    }

    // GOAL: S15.1465 -- with a wallpaper opened from the library, a screen asked for has the panel show what it has, whether it is the chosen
    //       one or another, and with the settings open too. A name that is no screen here leaves the opened one, and so does a click on
    //       another screen in the window.
    // WHY-THIS-SHAPE: the rows above open nothing, so the panel follows the screen there whatever the request does. Here Night, which no
    //       screen shows, is opened anew before each row, checked, or a row could pass on what the one before left.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/Main.qml, onAskedFor() without its window.open() -> red, "S15.1465:
    //       Night opened and the chosen screen asked for"; opening only where the screen stayed the same -> red, "another screen asked
    //       for"; opening only where no settings were closed -> red, "a screen asked for from the settings"; onChosenScreenChanged
    //       emptying openedPath -> red, "another screen clicked"; app/kde/kscreen_client.cpp, ask() saying so whatever select()
    //       answers -> red, "an unknown screen asked for".
    struct Request {
        const char* what;
        bool settings;
        std::function<void()> act;
        QString want;
    };
    const auto ask = [&](const char* name) { return [&app, name] { app.client->ask(QLatin1String(name)); }; };
    for (const Request& row : {Request{"the chosen screen asked for", false, ask("DP-2"), dell}, Request{"another screen asked for", false, ask("DP-1"), studio},
                               Request{"a screen asked for from the settings", true, ask("DP-2"), dell},
                               Request{"an unknown screen asked for", false, ask("DP-9"), QStringLiteral("DP-2, settings 0, Night|Set on Dell|On Dell")},
                               Request{"another screen clicked", false, [&app] { app.click(app.screen("DP-1"), "Studio"); },
                                       QStringLiteral("DP-1, settings 0, Night|Set on Studio|On Studio")}}) {
        everyScreenSettings(*app.window, false);
        app.click(app.tile("night"), "Night");
        const QString before = seen();
        everyScreenSettings(*app.window, row.settings);
        row.act();
        const QString now = seen();
        expect(before.contains(u"settings 0, Night|Set on ") && now == row.want,
               QStringLiteral("S15.1465: Night opened and %1, the window had [%2], then [%3]").arg(QLatin1String(row.what), before, now));
    }
}

void openingChangesNothing(const QString& scratch) {
    App app(scratch + QStringLiteral("/opening"),
            {.screens = twoScreens(), .wallpapers = someWallpapers(), .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}}});
    if (!app.ok()) return;
    const QString red = accentOf(kRed);
    const QString green = accentOf(kGreen);
    const auto accentIs = [&](const QString& name) { return waitFor([&] { return app.window->property("accent").value<QColor>().name() == name; }, kWaitMs); };

    // GOAL: S15.1263 -- opening a wallpaper, by one click on it, sends nothing to a screen and leaves everything that says what a screen
    //       shows as it was: the drawing's titles and pictures, the tint behind it, the accent and the marks in the library. Set on
    //       <screen> then turns all of them to the new one.
    // WHY-THIS-SHAPE: a window that took the opened wallpaper's colour would do so only once its preview is read, off this thread; so before
    //       the window is read again, a colour asked for after the click, by the reader the window's own goes through, one at a time, is
    //       waited for. The two previews differ in colour, checked, or the accent could not tell them apart.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: chosenPicture made the panel's wallpaper's -> red,
    //       "tint [River]; accent"; `shown` giving the chosen screen the opened wallpaper -> red, "S15.1263: River opened, the window
    //       says [Studio/River [River]"; showingOn doing so -> red, "River On Studio] and the daemon was sent []"; open() also calling
    //       `window.applier.apply()` -> red, "and the daemon was sent [river on 0"; `shown` with no folder for the opened wallpaper ->
    //       red, "S15.1263: River set"; the accent's `source` made undefined -> red, "S15.1263: with Ocean Waves on Studio the window
    //       says".
    const QString before = QStringLiteral("Studio/Ocean Waves [Ocean Waves]; Dell/Not set by WallpaperX [no picture]; tint [Ocean Waves]; accent %1; "
                                          "Ocean Waves On Studio").arg(red);
    accentIs(red);
    const QString first = shownEverywhere(app);
    expect(first == before && red != green, QStringLiteral("S15.1263: with Ocean Waves on Studio the window says [%1], not [%2]").arg(first, before));
    qsizetype from = app.daemonFake->calls.size();
    app.click(app.tile("river"), "River");
    const QString opened = app.panelSays();
    PreviewColor later;
    for (const Wallpaper& w : app.library->wallpapers()) {
        if (w.filePath == app.folderOf("night")) later.setSource(w.previewSource());
    }
    if (!waitFor([&] { return later.color().isValid(); }, kWaitMs)) {
        testing::harnessFailure("S15.1263: the colour asked for after the click never came, so the window's own may still be on its way");
        return;
    }
    const QString still = shownEverywhere(app);
    const QString sent = app.sentSince(from);
    expect(opened.startsWith(u"River|") && still == before && sent.isEmpty(),
           QStringLiteral("S15.1263: River opened, the window says [%1] and the daemon was sent [%2]; the panel says [%3]").arg(still, sent, opened));

    from = app.daemonFake->calls.size();
    app.click(buttonNamed(app.root(), QStringLiteral("Set on Studio")), "\"Set on Studio\"");
    const QString set = app.sentSince(from);
    const QString want = QStringLiteral("Studio/River [River]; Dell/Not set by WallpaperX [no picture]; tint [River]; accent %1; River On Studio").arg(green);
    accentIs(green);
    const QString after = shownEverywhere(app);
    expect(set == u"river on 0" && after == want, QStringLiteral("S15.1263: River set, the daemon was sent [%1] and the window says [%2]").arg(set, after));
}

void doubleClick(const QString& scratch) {
    App app(scratch + QStringLiteral("/double-click"),
            {.screens = twoScreens(), .wallpapers = someWallpapers(),
             .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}, {QStringLiteral("DP-2"), QStringLiteral("night")}}});
    if (!app.ok()) return;
    const auto twice = [&](const char* name) {
        const qsizetype from = app.daemonFake->calls.size();
        app.click(app.tile(name), name, true);
        return app.sentSince(from);
    };
    // GOAL: S15.1264 -- a double click on a wallpaper sets it, once, on the chosen screen; on the one that screen already shows, and on one
    //       that cannot be used, it sends the daemon nothing.
    // WHY-THIS-SHAPE: the daemon's calls are compared whole, read once no Apply runs and after a later status read, so "nothing" is not a
    //       wait that ran out. The wallpaper that sends nothing on Studio is then sent to Dell, so it is the screen that decides; the
    //       broken one is tried with Ocean Waves open, which Dell does not show and which must not be sent in its place.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: onSetRequested without its liveOutput test -> red,
    //       "S15.1264: on Studio, a double click on what it shows sent [ocean on 0]"; its `window.applier.apply()` deleted -> red, "on
    //       River [], and"; opening one that cannot be used leaving the library's selection as it was -> red, "on the broken one [ocean
    //       on 1]".
    const QString shown = twice("ocean");
    const QString river = twice("river");
    const QString again = twice("river");
    expect(shown.isEmpty() && river == u"river on 0" && again.isEmpty(),
           QStringLiteral("S15.1264: on Studio, a double click on what it shows sent [%1], on River [%2], and on River once there [%3]").arg(shown, river, again));
    app.click(app.screen("DP-2"), "Dell");
    const QString night = twice("night");
    app.click(app.tile("ocean"), "Ocean Waves");
    const QString broken = twice("fort");
    const QString ocean = twice("ocean");
    expect(night.isEmpty() && broken.isEmpty() && ocean == u"ocean on 1",
           QStringLiteral("S15.1264: with Dell chosen, a double click on what it shows sent [%1], on the broken one [%2] and on Ocean Waves [%3]").arg(night, broken, ocean));
}

// The window's own object of a class: Qt's file window, or what asks the desktop for one.
QObject* childOf(App& app, const char* className) {
    for (QObject* child : app.window->findChildren<QObject*>()) {
        if (child->inherits(className)) return child;
    }
    return nullptr;
}

void importOpens(const QString& scratch) {
    const auto package = zipBytes(scratch + QStringLiteral("/import.scratch"), videoOf("Dropped", kBlue));
    const QString file = scratch + QStringLiteral("/dropped.wpx");
    if (!package || !writeBytes(file, *package)) {
        testing::harnessFailure("S15.1265: the package could not be written");
        return;
    }
    // GOAL: S15.1265 -- a file picked in the window's Import opens in the panel once it is in the library, whatever screen is chosen meanwhile.
    //       Opening another wallpaper before that drops it: the library gets it, and the one the user opened stays; also where that is
    //       the one the screen shows, already selected in the library, which the panel then says it shows now, or one that cannot be used.
    // WHY-THIS-SHAPE: the library's scans are held from the moment the import ends, so "meanwhile" is a state and not a race; that the
    //       import is not listed yet is checked before the held scan is let go. Listed later, it settles in the same turn whether it
    //       is opened. The library's quiet period outlasts the test, so no scan of its own comes first.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: onImportRequested made `{}` -> red, "the Import
    //       button opened no window with the file to pick"; importAll() importing nothing -> red, "S15.1265: nothing done meanwhile";
    //       onSelectionChanged not opening what was selected elsewhere -> red, the same; followWanted() calling select() -> red,
    //       "S15.1265: Dell chosen meanwhile"; open() following the wallpaper instead of selecting it -> red, "S15.1265: River opened
    //       meanwhile"; selecting only one not selected yet -> red, "S15.1265: Ocean Waves, which Studio shows, opened meanwhile"; open()
    //       without clearSelection() -> red, "S15.1265: the broken one opened meanwhile"; the button named otherwise in
    //       app/qml/LibraryView.qml -> red, "the window shows no Import to click".
    // COVERAGE-ASSERT: all five were graded.
    struct Meanwhile {
        const char* what;
        std::function<void(App&)> act;
        const char* wanted;
    };
    const Meanwhile cases[] = {
        {"nothing done", [](App&) {}, "Dropped|Set on Studio|On Studio"},
        {"Dell chosen", [](App& app) { app.click(app.screen("DP-2"), "Dell"); }, "Dropped|Set on Dell|On Dell"},
        {"River opened", [](App& app) { app.click(app.tile("river"), "River"); }, "River|Set on Studio|On Studio"},
        {"Ocean Waves, which Studio shows, opened", [](App& app) { app.click(app.tile("ocean"), "Ocean Waves"); },
         "Showing now|Ocean Waves|Set on Studio again|On Studio"},
        {"the broken one opened", [](App& app) { app.click(app.tile("fort"), "the broken wallpaper"); },
         "fort|WallpaperX cannot show this one|On Studio"},
    };
    int graded = 0;
    for (const Meanwhile& c : cases) {
        const QString goal = QStringLiteral("S15.1265: %1 meanwhile").arg(QLatin1String(c.what));
        App app(scratch + QStringLiteral("/import-%1").arg(graded),
                {.screens = twoScreens(), .wallpapers = someWallpapers(),
                 .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}, {QStringLiteral("DP-2"), QStringLiteral("night")}}, .settleMs = 600000});
        if (!app.ok()) return;
        std::optional<PoolHold> scans;
        bool ended = false;
        app.beforeReveal = [&] {
            scans.emplace(2 * kWaitMs);
            ended = true;
        };
        QObject* const dialog = childOf(app, "QQuickFileDialog");
        if (dialog != nullptr) dialog->setProperty("selectedFile", QUrl::fromLocalFile(file));
        app.click(buttonNamed(app.root(), QStringLiteral("Import wallpapers")), "Import");
        // No desktop portal is on this bus, so the window that lists the files is Qt's.
        const auto openButton = [&]() -> QQuickItem* {
            for (QWindow* one : QGuiApplication::allWindows()) {
                auto* const window = qobject_cast<QQuickWindow*>(one);
                if (window == nullptr || !window->isVisible()) continue;
                QQuickItem* const button = buttonNamed(window->contentItem(), QStringLiteral("Open"));
                if (button != nullptr && button->isEnabled()) return button;
            }
            return nullptr;
        };
        if (dialog == nullptr || !waitFor([&] { return dialog->property("visible").toBool() && openButton() != nullptr; }, kWaitMs)) {
            expect(false, goal + QStringLiteral(": the Import button opened no window with the file to pick (there is one %1, open %2)")
                                     .arg(dialog != nullptr).arg(dialog != nullptr && dialog->property("visible").toBool()));
            return;
        }
        settle(*openButton()->window());
        clickOn(*openButton()->window(), openButton());
        const bool imported = waitFor([&] { return ended; }, kWaitMs);
        if (imported && !scans->ok()) {
            testing::harnessFailure((goal + QStringLiteral(": the library's scans could not be held")).toStdString());
            return;
        }
        c.act(app);
        const bool waiting = imported && app.library->wallpapers().size() == 4;
        scans.reset();
        const bool listed = imported && waitFor([&] { return app.library->wallpapers().size() == 5; }, kWaitMs);
        const QString says = app.panelSays();
        expect(waiting && listed && says == QLatin1String(c.wanted),
               goal + QStringLiteral(", the import (ended %1, not listed yet %2) was listed %3 and the panel says [%4]").arg(imported).arg(waiting).arg(listed).arg(says));
        ++graded;
    }
    expect(graded == 5, QStringLiteral("S15.1265: %1 of 5 cases were graded").arg(graded));
}

QString rectText(const QRectF& r);

// The bar across the window whose text holds `sentence`, or null.
QQuickItem* barSaying(QQuickItem* root, const QString& sentence) {
    for (QQuickItem* item : allInheriting(root, "QQuickRectangle")) {
        if (item->isVisible() && isView(item, "MessageBar") && item->property("text").toString().contains(sentence)) {
            return item;
        }
    }
    return nullptr;
}

void importMessages(const QString& scratch) {
    if (::geteuid() == 0) {
        notVerified("S15.82, S15.1266 (the import's messages)", "running as root, which can write into a read-only folder");
        return;
    }
    App app(scratch + QStringLiteral("/import-messages"), {.screens = twoScreens()});
    if (!app.ok()) return;
    const auto package = zipBytes(scratch + QStringLiteral("/message.scratch"), videoOf("Dropped", kBlue));
    const QString drop = app.importer->dropDirectory();
    const QString wallpapers = app.library->directory();

    // GOAL: S15.82 -- the window's empty library names the folder the window's importer reads.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, reverted: the note's `.arg(root.importer.dropDirectory)` made the library's folder -> red,
    //       "S15.82: the window's empty library does not say".
    const QString empty = QStringLiteral("A .wpx put in %1 is imported by itself.").arg(drop);
    expect(timesShown(app.root(), empty) == 1, QStringLiteral("S15.82: the window's empty library does not say \"%1\" once").arg(empty));

    // GOAL: S15.82, S15.1266 -- an import that failed and one that worked are each said once in the whole window, with the settings for every
    //       screen open too, and each until its own Dismiss.
    // WHY-THIS-SHAPE: both are up at once, so a Dismiss that takes the other's message is seen; each sentence is counted over the whole
    //       window, so one also left in the library, where it was, counts twice. The file is dropped while wallpapers/ is read-only, so its
    //       import fails, and imported by the rescan after.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-20, each alone, reverted: the failures' bar's text made "" -> red, "S15.1266: the
    //       failed import is said 0 time(s)"; the successes' -> red, "S15.1266: the import that worked is said 0 time(s)"; the failures'
    //       onDismissed dismissing the notices -> red, "S15.1266: after the failure's Dismiss it is said 1 time(s), the other 0"; the
    //       successes' made `{}` -> red, "S15.1266: after the other's Dismiss it is said 1 time(s)"; app/qml/LibraryView.qml's tab row also
    //       showing `importer.problems` -> red, "S15.1266: the failed import is said 2 time(s)".
    const QString failure = QStringLiteral("x.wpx could not be imported.");
    const QString success = QStringLiteral("Imported Dropped.");
    const bool dropped = package && setMode(wallpapers, 0555) && writeBytes(drop + QStringLiteral("/x.wpx"), *package);
    app.importer->rescan();
    const bool failed = dropped && waitFor([&] { return !app.importer->problems().isEmpty() && !app.importer->busy(); }, kWaitMs);
    if (!setMode(wallpapers, 0755) || !dropped) {
        testing::harnessFailure("S15.1266: x.wpx could not be dropped beside a read-only wallpapers/");
        return;
    }
    const auto said = [&](const QString& sentence) {
        settle(*app.window);
        return timesShown(app.root(), sentence);
    };
    const int failureSaid = said(failure);
    everyScreenSettings(*app.window, true);
    const int failureInSettings = said(failure);
    everyScreenSettings(*app.window, false);
    expect(failed && failureSaid == 1 && failureInSettings == 1,
           QStringLiteral("S15.1266: the failed import is said %1 time(s), and %2 with the settings open (failed %3: %4)")
               .arg(failureSaid).arg(failureInSettings).arg(failed).arg(app.importer->problems().join(u" | ")));
    app.importer->rescan();
    const bool imported = waitFor([&] { return !app.importer->notices().isEmpty() && app.library->wallpapers().size() == 1; }, kWaitMs);
    const int successSaid = said(success);
    expect(imported && successSaid == 1 && said(failure) == 1,
           QStringLiteral("S15.1266: the import that worked is said %1 time(s) beside the other's failure %2 (imported %3)").arg(successSaid).arg(said(failure)).arg(imported));

    // GOAL: S15.1284 -- the window's messages are across its bottom, one above the other and the lowest at the window's edge, under the
    //       library and the panel, never over them, nor over the window's buttons or the logo.
    // WHY-THIS-SHAPE: two at once, so a stack that grows upwards over the page shows; what lies over what is read from where each is drawn.
    // CONTROL: app/qml/Main.qml, the import's two message bars moved above the library and the panel in its column (control_batch.sh
    //       2026-12-21, reverted) -> red, "S15.1284: the messages are at".
    {
        settle(*app.window);
        const QQuickItem* const failed = barSaying(app.root(), failure);
        const QQuickItem* const worked = barSaying(app.root(), success);
        const QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
        const QQuickItem* const library = viewIn(app.root(), "LibraryView");
        const QRectF one = failed != nullptr ? sceneRect(failed) : QRectF();
        const QRectF other = worked != nullptr ? sceneRect(worked) : QRectF();
        const QRectF bars = one | other;
        const double above = std::max(panel != nullptr ? sceneRect(panel).bottom() : 1e9, library != nullptr ? sceneRect(library).bottom() : 1e9);
        expect(!one.isEmpty() && !other.isEmpty() && !one.intersects(other) && std::abs(bars.bottom() - app.window->height()) < 0.5 &&
                   std::abs(bars.height() - one.height() - other.height()) < 0.5 && above <= bars.top() + 0.5,
               QStringLiteral("S15.1284: the messages are at %1 and %2 in a window %3 high, the library and the panel ending at %4")
                   .arg(rectText(one), rectText(other)).arg(app.window->height()).arg(above));
    }
    const auto dismiss = [&](const QString& sentence) {
        QQuickItem* const bar = barSaying(app.root(), sentence);
        return bar != nullptr && app.click(buttonNamed(bar, QStringLiteral("Dismiss")), "Dismiss");
    };
    const bool first = dismiss(failure);
    const int failureAfter = said(failure);
    const int successAfter = said(success);
    expect(first && failureAfter == 0 && successAfter == 1,
           QStringLiteral("S15.1266: after the failure's Dismiss it is said %1 time(s), the other %2").arg(failureAfter).arg(successAfter));
    const bool second = dismiss(success);
    expect(second && said(success) == 0, QStringLiteral("S15.1266: after the other's Dismiss it is said %1 time(s)").arg(said(success)));
}

void unlistedMessage(const QString& scratch) {
    App app(scratch + QStringLiteral("/unlisted"),
            {.screens = twoScreens(), .libraryIsFile = true, .items = {{QStringLiteral("1001"), videoItem(QStringLiteral("Rain"))}}});
    if (!app.ok()) return;
    // GOAL: P4.18, P4.30, S15.1266 -- while the library is Ready with a problem, the window says "Some wallpapers could not be listed." and
    //       each reason, once, with no Dismiss; also where nothing is listed but the import instructions show. When the library is Unavailable
    //       only the middle of the library says why, and with no problem nothing does.
    // WHY-THIS-SHAPE: one library taken through the four, so the bar is seen to come and go; the reason is counted over the whole window,
    //       which is what catches it said by the bar and the library both.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-20, each alone, reverted: the bar's state test deleted -> red, "P4.18: with nothing
    //       listed the bar says it 1 time(s) and the reason is said 2"; the bar needing `window.library.wallpapers.length > 0` -> red,
    //       "P4.30: an empty library with only a Steam problem"; the bar made dismissible -> red, "P4.18: beside a listed item it is said 1
    //       time(s) with its reason 1, Dismiss 1"; `problems.length > 0` made `true` -> red, "P4.18: with no problem it is said 1 time(s)".
    const QString heading = QStringLiteral("Some wallpapers could not be listed.");
    const QString reason = app.library->directory() + QStringLiteral(" is not a folder.");
    const auto said = [&](const QString& sentence) {
        settle(*app.window);
        return timesShown(app.root(), sentence);
    };
    const int beside = said(heading + u'\n' + reason);
    QQuickItem* const bar = barSaying(app.root(), heading);
    const bool dismissible = bar != nullptr && buttonNamed(bar, QStringLiteral("Dismiss")) != nullptr;
    expect(app.library->state() == LibraryManager::State::Ready && said(heading) == 1 && beside == 1 && said(reason) == 1 && !dismissible,
           QStringLiteral("P4.18: beside a listed item it is said %1 time(s) with its reason %2, Dismiss %3").arg(said(heading)).arg(beside).arg(dismissible));

    const bool emptied = QDir(steamItemFolder(app.steam) + QStringLiteral("/1001")).removeRecursively() &&
                         waitFor([&] { return app.library->state() == LibraryManager::State::Unavailable; }, kWaitMs);
    const int middle = said(QStringLiteral("Wallpapers could not be listed. %1").arg(reason));
    expect(emptied && said(heading) == 0 && said(reason) == 1 && middle == 1,
           QStringLiteral("P4.18: with nothing listed the bar says it %1 time(s) and the reason is said %2, in the middle %3").arg(said(heading)).arg(said(reason)).arg(middle));

    if (!QFile::remove(app.library->directory()) || !writeFolder(app.folderOf("ocean"), videoOf("Ocean Waves", kRed)).isEmpty()) {
        testing::harnessFailure("P4.18: the library folder could not be put back");
        return;
    }
    app.library->rescan();
    const bool clean = waitFor([&] { return app.library->state() == LibraryManager::State::Ready && app.library->problems().isEmpty() &&
                                            app.library->wallpapers().size() == 1; }, kWaitMs);
    expect(clean && said(heading) == 0, QStringLiteral("P4.18: with no problem it is said %1 time(s) (clean %2)").arg(said(heading)).arg(clean));

    if (!QDir(app.folderOf("ocean")).removeRecursively() || !writeBytes(app.steam + QStringLiteral("/steamapps/libraryfolders.vdf"), "\"libraryfolders\" {")) {
        testing::harnessFailure("P4.30: the library could not be emptied, or the list cut off");
        return;
    }
    app.library->rescan();
    const bool steamOnly = waitFor([&] { return app.library->state() == LibraryManager::State::Ready && app.library->wallpapers().isEmpty() &&
                                                app.library->problems().size() == 1; }, kWaitMs);
    const int instructions = said(QStringLiteral("You can also import a video, "));
    const int steamSaid = said(heading + u'\n' + app.library->problems().value(0));
    expect(steamOnly && instructions == 1 && steamSaid == 1,
           QStringLiteral("P4.30: an empty library with only a Steam problem (reached %1) shows how to import %2 time(s) and says the problem %3")
               .arg(steamOnly).arg(instructions).arg(steamSaid));
}

// A stand-in for the desktop portal's file window: it takes each request, or refuses it, and answers one when told to.
class FakePortal : public QDBusVirtualObject {
public:
    FakePortal() : m_bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("fake-portal"))) {}
    ~FakePortal() override {
        go();
        m_bus.unregisterObject(kPath, QDBusConnection::UnregisterTree);
        QDBusConnection::disconnectFromBus(m_bus.name());
    }
    // Empty on success, otherwise why it could not stand up.
    QString start() {
        if (!m_bus.registerVirtualObject(kPath, this, QDBusConnection::SubPath) || !m_bus.registerService(kName)) {
            return QStringLiteral("not registered: ") + m_bus.lastError().message();
        }
        const QString owner = QDBusConnection::sessionBus().interface()->serviceOwner(kName);
        return owner == m_bus.baseService() ? QString() : QStringLiteral("the name is owned by ") + owner;
    }
    void go() { m_bus.unregisterService(kName); }
    // 0 with the files chosen, 1 as the user closing it, 2 otherwise.
    void answer(uint response, const QStringList& files = {}) {
        QStringList uris;
        for (const QString& file : files) uris.append(QUrl::fromLocalFile(file).toString(QUrl::FullyEncoded));
        QDBusMessage signal = QDBusMessage::createSignal(m_request, QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"));
        signal.setArguments({response, QVariantMap{{QStringLiteral("uris"), uris}}});
        m_bus.send(signal);
    }

    bool refuses = false;
    int requests = 0;

    QString introspect(const QString&) const override { return {}; }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
        if (message.member() != u"OpenFile") return false;
        ++requests;
        if (refuses) return connection.send(message.createErrorReply(QStringLiteral("org.freedesktop.portal.Error.Failed"), QStringLiteral("no window for you")));
        const QVariantMap options = qdbus_cast<QVariantMap>(message.arguments().value(2));
        m_request = kPath + QStringLiteral("/request/") + message.service().mid(1).replace(u'.', u'_') + u'/' + options.value(QStringLiteral("handle_token")).toString();
        return connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(m_request))));
    }

private:
    const QString kName = QStringLiteral("org.freedesktop.portal.Desktop");
    const QString kPath = QStringLiteral("/org/freedesktop/portal/desktop");
    QDBusConnection m_bus;
    QString m_request;
};

void importWindow(const QString& scratch) {
    App app(scratch + QStringLiteral("/import-window"), {.screens = twoScreens(), .wallpapers = someWallpapers()});
    if (!app.ok()) return;
    FakePortal portal;
    if (const QString fault = portal.start(); !fault.isEmpty()) {
        testing::harnessFailure("S15.1293: the stand-in for the desktop portal could not stand up: " + fault.toStdString());
        return;
    }
    QObject* const dialog = childOf(app, "QQuickFileDialog");
    QObject* const picker = childOf(app, "wallpaperx::FilePicker");
    if (dialog == nullptr || picker == nullptr) {
        expect(false, QStringLiteral("S15.1293: the window has Qt's file window %1 and asks the desktop for one %2").arg(dialog != nullptr).arg(picker != nullptr));
        return;
    }
    const auto qtsOpen = [&] { return dialog->property("visible").toBool(); };
    // Presses Import and waits for the desktop to have been asked; then what `answer` does, and until the asking is over.
    const auto pressed = [&](const std::function<void()>& answer) {
        const int before = portal.requests;
        app.click(buttonNamed(app.root(), QStringLiteral("Import wallpapers")), "Import");
        const bool asked = waitFor([&] { return portal.requests == before + 1; }, kWaitMs) && settle(*app.window);
        answer();
        const bool over = waitFor([&] { return !picker->property("isOpen").toBool(); }, kWaitMs) && settle(*app.window);
        const QString what = QStringLiteral("asked %1, over %2, Qt's window %3").arg(asked).arg(over).arg(qtsOpen());
        if (qtsOpen()) {
            QMetaObject::invokeMethod(dialog, "close");
            if (!waitFor([&] { return !qtsOpen(); }, kWaitMs)) testing::harnessFailure("S15.1293: Qt's file window did not close");
            settle(*app.window);
        }
        return what;
    };
    // GOAL: S15.1293 -- Import asks the desktop for its file window. Where the desktop refuses, fails with no window shown, or goes away
    //       before one could, Qt's opens in its place; where the user closed the desktop's, by Cancel or by its title bar, none does, and
    //       Import can be pressed again. The files chosen in it are imported, all of them, and a second press meanwhile asks for no second one.
    // WHY-THIS-SHAPE: one window through them all, so each press also shows the one before left Import usable. A desktop may answer a title
    //       bar's close as it does a failure, and the app having lost the focus tells them apart; that is the signal Qt sends, sent here, as
    //       no other program can take the focus offscreen. Whether Qt's opens is settled in the turn the asking ends, which is waited for, so
    //       "none" is no wait that ran out.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted. app/qml/Main.qml: chooseImports() opening Qt's at once -> red,
    //       "S15.1293: the desktop refusing its file window: asked 0"; onUnavailable made `{}` -> red, "S15.1293: the desktop refusing
    //       its file window: asked 1, over 1, Qt's window 0"; onChosen importing nothing -> red, "S15.1293: two files chosen in the
    //       desktop's file window: asked 1, over 1, Qt's window 0; the picture is listed 0". app/file_picker.cpp: onResponse() giving up
    //       on no answer -> red, "S15.1293: the desktop's file window failing: asked 1, over 1, Qt's window 0"; on the user's closing too
    //       -> red, "S15.1293: the desktop's file window closed by Cancel: asked 1, over 1, Qt's window 1"; wherever the focus is -> red,
    //       "S15.1293: the desktop's file window closed by its title bar: asked 1, over 1, Qt's window 1"; a portal that goes only ending
    //       the asking -> red, "S15.1293: the desktop's portal gone before any window: asked 1, over 1, Qt's window 0"; open() without
    //       its isOpen() test -> red, "S15.1293: the desktop was asked 7 time(s)".
    // COVERAGE-ASSERT: the desktop was asked once for each of the six presses that counted.
    const QString opensQts = QStringLiteral("asked 1, over 1, Qt's window 1");
    const QString opensNone = QStringLiteral("asked 1, over 1, Qt's window 0");
    portal.refuses = true;
    const QString refused = pressed([] {});
    portal.refuses = false;
    const QString failed = pressed([&] { portal.answer(2); });
    expect(refused == opensQts, QStringLiteral("S15.1293: the desktop refusing its file window: %1").arg(refused));
    expect(failed == opensQts, QStringLiteral("S15.1293: the desktop's file window failing: %1").arg(failed));
    const QString cancelled = pressed([&] { portal.answer(1); });
    const QString titleBar = pressed([&] {
        emit qGuiApp->applicationStateChanged(Qt::ApplicationInactive);
        portal.answer(2);
    });
    expect(cancelled == opensNone, QStringLiteral("S15.1293: the desktop's file window closed by Cancel: %1").arg(cancelled));
    expect(titleBar == opensNone, QStringLiteral("S15.1293: the desktop's file window closed by its title bar: %1").arg(titleBar));

    const QString picture = scratch + QStringLiteral("/Sunset one.png");
    const auto package = zipBytes(scratch + QStringLiteral("/picked.scratch"), videoOf("Picked", kBlue));
    if (!package || !writeBytes(scratch + QStringLiteral("/picked.wpx"), *package) || !writeBytes(picture, pngBytes(640, 360))) {
        testing::harnessFailure("S15.1293: the files to pick could not be written");
        return;
    }
    const auto listed = [&](const char* title) {
        return std::ranges::any_of(app.library->wallpapers(), [&](const Wallpaper& w) { return w.usable() && w.displayTitle() == QLatin1String(title); });
    };
    const QString chosen = pressed([&] {
        app.click(buttonNamed(app.root(), QStringLiteral("Import wallpapers")), "Import");
        portal.answer(0, {picture, scratch + QStringLiteral("/picked.wpx")});
    });
    const bool both = waitFor([&] { return listed("Sunset one") && listed("Picked"); }, kWaitMs);
    expect(chosen == opensNone && both,
           QStringLiteral("S15.1293: two files chosen in the desktop's file window: %1; the picture is listed %2 and the package %3")
               .arg(chosen).arg(listed("Sunset one")).arg(listed("Picked")));
    const QString gone = pressed([&] { portal.go(); });
    expect(gone == opensQts, QStringLiteral("S15.1293: the desktop's portal gone before any window: %1").arg(gone));
    expect(portal.requests == 6, QStringLiteral("S15.1293: the desktop was asked %1 time(s) for a file window, not 6").arg(portal.requests));
}

void droppedFiles(const QString& scratch) {
    App app(scratch + QStringLiteral("/dropped"), {.screens = twoScreens(), .wallpapers = someWallpapers()});
    if (!app.ok()) return;
    const auto fileOf = [&](const char* name) { return scratch + u'/' + QString::fromLatin1(name); };
    const auto package = zipBytes(fileOf("thrown.scratch"), videoOf("Thrown", kBlue));
    // Of a size each: the same bytes again would be the wallpaper already there.
    if (!package || !writeBytes(fileOf("thrown.wpx"), *package) || !writeBytes(fileOf("Meadow.png"), pngBytes(640, 360)) ||
        !writeBytes(fileOf("Lake.png"), pngBytes(320, 180)) || !writeBytes(fileOf("Harbour.png"), pngBytes(480, 270))) {
        testing::harnessFailure("S15.1292: the files to drop could not be written");
        return;
    }
    const QString over = QStringLiteral("Drop to import");
    // Carried in, held over the window and let go, as by a file manager that would rather move them: what the window says before,
    // while and after, and whether it takes them as copies.
    const auto drop = [&](const QStringList& files, const char* where) {
        QMimeData carried;
        QList<QUrl> urls;
        for (const QString& file : files) urls.append(QUrl::fromLocalFile(file));
        carried.setUrls(urls);
        settle(*app.window);
        const QQuickItem* const on = viewIn(app.root(), where);
        const QPointF at = on != nullptr ? sceneRect(on).center() : QPointF();
        const Qt::DropActions offered = Qt::CopyAction | Qt::MoveAction;
        const int before = timesShown(app.root(), over);
        QDragEnterEvent enter(at, offered, &carried, Qt::LeftButton, Qt::ShiftModifier);
        QCoreApplication::sendEvent(app.window, &enter);
        // As Qt sends it after the first, and answers the source by.
        QDragMoveEvent move(at, offered, &carried, Qt::LeftButton, Qt::ShiftModifier);
        QCoreApplication::sendEvent(app.window, &move);
        settle(*app.window);
        const int held = timesShown(app.root(), over);
        QDropEvent let(at, offered, &carried, Qt::LeftButton, Qt::ShiftModifier);
        QCoreApplication::sendEvent(app.window, &let);
        settle(*app.window);
        const auto taken = [](const QDropEvent& event) { return !event.isAccepted() ? 0 : int(event.dropAction()); };
        return QStringLiteral("said %1, %2 and %3 time(s), taken as %4, then %5").arg(before).arg(held).arg(timesShown(app.root(), over)).arg(enter.isAccepted() ? taken(move) : 0).arg(taken(let));
    };
    const auto listed = [&](const char* title) {
        return waitFor([&] { return std::ranges::any_of(app.library->wallpapers(), [&](const Wallpaper& w) { return w.usable() && w.displayTitle() == QLatin1String(title); }); }, kWaitMs);
    };
    // GOAL: S15.1292 -- files dropped anywhere on the window are imported, every one of them, over the library, over the panel and over the
    //       settings alike; while they are held over it the window says "Drop to import", and it takes them only as copies, so the program
    //       they come from keeps them.
    // WHY-THIS-SHAPE: two at once, so taking only the first shows; a move is what the source proposes, so a window that takes what it is offered
    //       shows. LIMIT: the events are sent to the window as Qt sends them; that a file manager's drag reaches it is the live desktop's.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: importAll() stopping after the first -> red,
    //       "S15.1292: two files dropped on the library: said 0, 1 and 0 time(s), taken as 1, then 1; the picture is listed 1 and the
    //       package 0"; onDropped importing nothing -> red, "it is listed 0"; onPositionChanged deleted -> red, "time(s), taken as 2,
    //       then"; onDropped accepting what is proposed -> red, "time(s), taken as 1, then 2"; the words never shown -> red, "said 0, 0
    //       and 0 time(s)"; the drop area only as wide as the library -> red, "S15.1292: a picture dropped on the panel: said"; off while
    //       the settings are open -> red, "S15.1292: a picture dropped on the settings: said".
    const QString right = QStringLiteral("said 0, 1 and 0 time(s), taken as 1, then 1");
    const QString onLibrary = drop({fileOf("Meadow.png"), fileOf("thrown.wpx")}, "LibraryView");
    const bool meadow = listed("Meadow");
    const bool thrown = listed("Thrown");
    expect(onLibrary == right && meadow && thrown,
           QStringLiteral("S15.1292: two files dropped on the library: %1; the picture is listed %2 and the package %3").arg(onLibrary).arg(meadow).arg(thrown));
    const QString onPanel = drop({fileOf("Lake.png")}, "WallpaperPanel");
    const bool lake = listed("Lake");
    expect(onPanel == right && lake, QStringLiteral("S15.1292: a picture dropped on the panel: %1; it is listed %2").arg(onPanel).arg(lake));
    everyScreenSettings(*app.window, true);
    const QString onSettings = drop({fileOf("Harbour.png")}, "SettingsView");
    const bool harbour = listed("Harbour");
    expect(onSettings == right && harbour, QStringLiteral("S15.1292: a picture dropped on the settings: %1; it is listed %2").arg(onSettings).arg(harbour));
}

void panelColour(const QString& scratch) {
    App app(scratch + QStringLiteral("/colour"),
            {.screens = twoScreens(), .wallpapers = someWallpapers(),
             .showing = {{QStringLiteral("DP-1"), QStringLiteral("river")}, {QStringLiteral("DP-2"), QStringLiteral("night")}}});
    if (!app.ok()) return;
    // GOAL: S15.1291 -- the panel is in the colour of the wallpaper it shows, opened or not, and the rest of the window in that of the one the
    //       chosen screen shows. While a colour is being read each keeps the one it had, never the logo's red; one with no preview gives the
    //       panel that red.
    // WHY-THIS-SHAPE: every value both colours ever had is compared, from the window's making on, so a red of one moment shows; each
    //       wallpaper's colour is read here for the first time, so each change goes through a reading. The one with no preview comes last and
    //       shows that a red would be recorded. That the panel draws in its colour is read from its Set button.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: panelAccent always the window's -> red, "S15.1291:
    //       Ocean Waves opened, the panel was [#cfd3d9 #1ec81e], its button #1ec81e"; the window's colour from the panel's wallpaper ->
    //       red, "S15.1291: Ocean Waves opened, the panel was"; the panel's `plain` deleted -> red, "S15.1291: the one with no preview
    //       opened, the panel is"; the panel's palette.accent the window's -> red, "its button #1ec81e"; app/library/preview_color.cpp
    //       answering "no colour" until the reading ends -> red, "S15.1291: at the start, River on Studio, the panel was [#cfd3d9 #ff4d6d
    //       #1ec81e]".
    const QString logo = QStringLiteral("#ff4d6d");
    // Theme.unknownAccent, until something was read.
    const QString none = QStringLiteral("#cfd3d9");
    const QString green = accentOf(kGreen), blue = accentOf(kBlue), red = accentOf(kRed);
    if (QSet<QString>{logo, none, green, blue, red}.size() != 5) {
        testing::harnessFailure("S15.1291: the wallpapers' colours cannot be told apart, or from the logo's");
        return;
    }
    const auto became = [&](const Colours& colours, const QString& wanted) {
        return waitFor([&] { return colours.last() == wanted; }, kWaitMs) && settle(*app.window);
    };
    const auto drawn = [&](const char* text) {
        const QQuickItem* const button = buttonNamed(app.root(), QString::fromLatin1(text));
        const auto* background = button != nullptr ? button->property("background").value<QQuickItem*>() : nullptr;
        return background != nullptr ? background->property("color").value<QColor>().name() : QStringLiteral("(none)");
    };
    static_cast<void>(became(app.panelColours, green) && became(app.windowColours, green));
    expect(app.panelColours.text() == none + u' ' + green && app.windowColours.text() == none + u' ' + green,
           QStringLiteral("S15.1291: at the start, River on Studio, the panel was [%1] and the window [%2]; River is %3")
               .arg(app.panelColours.text(), app.windowColours.text(), green));
    app.click(app.tile("ocean"), "Ocean Waves");
    static_cast<void>(became(app.panelColours, red));
    const QString opened = drawn("Set on Studio");
    expect(app.panelColours.text() == QStringList{none, green, red}.join(u' ') && opened == red && app.windowColours.text() == none + u' ' + green,
           QStringLiteral("S15.1291: Ocean Waves opened, the panel was [%1], its button %2, and the window [%3]; Ocean Waves is %4")
               .arg(app.panelColours.text(), opened, app.windowColours.text(), red));
    app.click(app.screen("DP-2"), "Dell");
    static_cast<void>(became(app.windowColours, blue));
    expect(app.panelColours.text() == QStringList{none, green, red}.join(u' ') && app.windowColours.text() == QStringList{none, green, blue}.join(u' '),
           QStringLiteral("S15.1291: Dell chosen, which shows Night, the panel was [%1] and the window [%2]; Night is %3")
               .arg(app.panelColours.text(), app.windowColours.text(), blue));
    app.click(app.tile("fort"), "the broken wallpaper");
    static_cast<void>(became(app.panelColours, logo));
    expect(app.panelColours.last() == logo && app.windowColours.last() == blue,
           QStringLiteral("S15.1291: the one with no preview opened, the panel is %1 and the window %2").arg(app.panelColours.last(), app.windowColours.last()));
}

// The popups open in the window -- lists, questions, the colour picker, Qt's own import window -- but for tooltips.
int popupsOpen(App& app) {
    QList<QObject*> open;
    QList<QObject*> all = app.window->findChildren<QObject*>();
    for (QQuickItem* item : allInheriting(app.root(), "QQuickItem")) all += item->findChildren<QObject*>();
    for (QObject* object : std::as_const(all)) {
        if (object->inherits("QQuickPopup") && !object->inherits("QQuickToolTip") && object->property("visible").toBool() && !open.contains(object)) {
            open.append(object);
        }
    }
    return int(open.size());
}

// Two screens, the first showing Ocean Waves, and more wallpapers than the window has room for.
Given manyWallpapers() {
    Given given{.screens = twoScreens(), .wallpapers = someWallpapers(), .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}}};
    for (int i = 10; i < 34; ++i) {
        given.wallpapers.append({QStringLiteral("zoo%1").arg(i), videoOf(qPrintable(QStringLiteral("Zoo %1").arg(i)), kBlue)});
    }
    return given;
}

// The wallpapers in view under the tabs, more than half of each, as the user reads them; where the first of them is, and how many
// there are beside each other.
struct InView {
    QStringList titles;
    double top = 0;
    int perRow = 0;
    bool operator==(const InView&) const = default;
};
InView wallpapersInViewOf(App& app) {
    settle(*app.window);
    QQuickItem* const library = viewIn(app.root(), "LibraryView");
    const QQuickItem* const tab = buttonNamed(library, QStringLiteral("All"));
    if (tab == nullptr) return {};
    QList<QQuickItem*> tiles;
    collect<Wallpaper>(library, tiles);
    tiles.removeIf([&](const QQuickItem* tile) {
        const double middle = sceneRect(tile).center().y();
        return !tile->isVisible() || middle < sceneRect(tab).bottom() || middle > sceneRect(library).bottom();
    });
    const auto place = [](const QQuickItem* tile) { return std::pair(std::round(sceneRect(tile).y()), sceneRect(tile).x()); };
    std::ranges::sort(tiles, {}, place);
    InView in;
    for (const QQuickItem* tile : std::as_const(tiles)) {
        in.titles.append(tile->property("modelData").value<Wallpaper>().displayTitle());
        in.perRow += place(tile).first == place(tiles[0]).first ? 1 : 0;
    }
    if (!tiles.isEmpty()) in.top = place(tiles[0]).first;
    return in;
}
QString inViewText(const InView& in) {
    return QStringLiteral("[%1] from %2, %3 to a row").arg(in.titles.join(u", ")).arg(in.top).arg(in.perRow);
}

// The library's grid; null, with the check failed, where it has not one.
QQuickItem* gridOf(App& app, const char* goal) {
    const QList<QQuickItem*> grids = allInheriting(viewIn(app.root(), "LibraryView"), "QQuickGridView");
    expect(grids.size() == 1, QStringLiteral("%1: the library has %2 grid(s)").arg(QLatin1String(goal)).arg(grids.size()));
    return grids.size() == 1 ? grids[0] : nullptr;
}

void settingsKeepPlace(const QString& scratch) {
    App app(scratch + QStringLiteral("/settings-place"), manyWallpapers());
    if (!app.ok()) return;
    QQuickItem* const grid = gridOf(app, "S15.1267");
    if (grid == nullptr) return;
    // GOAL: S15.1267 -- a library scrolled to its end is at its end once the settings are closed again: the same wallpapers are in view, where
    //       they were.
    // WHY-THIS-SHAPE: a phase of its own, and at the end, where what the settings do to the library behind them shows most:
    //       settingsScreen()'s place, a few rows down, survives it. The wallpapers in view are compared, not only the scroll.
    // CONTROL: control_batch.sh 2026-12-21, reverted: app/qml/Main.qml's library as wide as the window while the settings are open (`width:
    //       window.settingsOpen ? parent.width : panel.x`) and app/qml/LibraryView.qml's grid not put back (its onShapeChanged deleted) -> red,
    //       "S15.1267: scrolled to its end, the library shows". Either alone stays green: the library keeps its width, and its place too.
    const InView atTop = wallpapersInViewOf(app);
    wheelOver(*app.window, grid, QPoint(0, -120 * 80));
    const InView before = wallpapersInViewOf(app);
    everyScreenSettings(*app.window, true);
    everyScreenSettings(*app.window, false);
    const InView after = wallpapersInViewOf(app);
    if (before == atTop || !before.titles.contains(QStringLiteral("Zoo 33"))) {
        testing::harnessFailure("S15.1267: the wheel did not bring the library to its end");
        return;
    }
    expect(after == before, QStringLiteral("S15.1267: scrolled to its end, the library shows %1 and, once the settings are closed, %2").arg(inViewText(before), inViewText(after)));
}

void resizedInPlace(const QString& scratch) {
    App app(scratch + QStringLiteral("/resized"), manyWallpapers());
    if (!app.ok()) return;
    QQuickItem* const grid = gridOf(app, "S15.1275");
    if (grid == nullptr) return;
    // GOAL: S15.1275 -- the window resized while the settings are open: once they are closed, a larger window still shows every wallpaper that
    //       was in view, a smaller one those from the first of them on, as many as fit, and one as large as before the same ones where they
    //       were. The same for a window resized with the library in view.
    // WHY-THIS-SHAPE: the rows are of another length at each size, and the first wallpaper in view starts a row at the first size alone, so a
    //       place kept as a row, a scroll or a share of the page ends on other wallpapers. In the smaller window the first of them is held to the top
    //       row in view: what fits after it follows.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-21, each alone, reverted: the grid's onShapeChanged deleted -> red, "S15.1275:
    //       resized behind the settings, larger, the library shows"; notePlace() without its shapeNow() test -> red, "S15.1275: resized behind the
    //       settings, as large as before again, the library shows" and "S15.1275: resized in view, smaller, the library shows"; the place kept as a
    //       row's number -> red, "S15.1275: resized behind the settings, larger, the library shows"; putBack() doing nothing while the library is
    //       in view -> red, "S15.1275: resized in view, larger, the library shows".
    // COVERAGE-ASSERT: both ways were graded at the three sizes, each with rows of another length.
    const auto resizeTo = [&](QSize size, bool behindSettings) {
        if (behindSettings) everyScreenSettings(*app.window, true);
        app.window->resize(size);
        const bool sized = waitFor([&] { return app.window->size() == size; }, kWaitMs) && settle(*app.window);
        if (behindSettings) everyScreenSettings(*app.window, false);
        if (!sized) testing::harnessFailure("S15.1275: the offscreen window was not resized");
        return wallpapersInViewOf(app);
    };
    wheelOver(*app.window, grid, QPoint(0, -120 * 10));
    const InView before = wallpapersInViewOf(app);
    // Its place in the library's order, which the rows follow.
    const QList<Wallpaper> all = app.library->wallpapers();
    const qsizetype first = std::ranges::find(all, before.titles.value(0), &Wallpaper::displayTitle) - all.begin();
    int graded = 0;
    for (const bool behind : {true, false}) {
        const QString how = QStringLiteral("S15.1275: resized %1, ").arg(behind ? QStringLiteral("behind the settings") : QStringLiteral("in view"));
        const InView larger = resizeTo(QSize(1600, 1000), behind);
        const InView smaller = resizeTo(QSize(1050, 640), behind);
        const InView back = resizeTo(QSize(1280, 800), behind);
        if (before.titles.isEmpty() || larger.perRow <= before.perRow || smaller.perRow >= before.perRow || smaller.perRow == 0 || first % before.perRow != 0 ||
            first % larger.perRow == 0 || first % smaller.perRow == 0) {
            expect(false, how + QStringLiteral("nothing can be graded: wallpaper %1 is first in view, at %2, larger %3, smaller %4")
                                    .arg(first).arg(inViewText(before), inViewText(larger), inViewText(smaller)));
            return;
        }
        expect(std::ranges::all_of(before.titles, [&](const QString& title) { return larger.titles.contains(title); }),
               how + QStringLiteral("larger, the library shows %1; before it %2").arg(inViewText(larger), inViewText(before)));
        const qsizetype at = smaller.titles.indexOf(before.titles[0]);
        expect(at >= 0 && at < smaller.perRow,
               how + QStringLiteral("smaller, the library shows %1; before it %2").arg(inViewText(smaller), inViewText(before)));
        expect(back == before, how + QStringLiteral("as large as before again, the library shows %1; before it %2").arg(inViewText(back), inViewText(before)));
        ++graded;
    }
    expect(graded == 2, QStringLiteral("S15.1275: %1 of 2 ways were graded").arg(graded));
}

void settingsScreen(const QString& scratch) {
    App app(scratch + QStringLiteral("/settings"), manyWallpapers());
    if (!app.ok()) return;
    QQuickItem* const library = viewIn(app.root(), "LibraryView");
    const QList<QQuickItem*> grids = allInheriting(library, "QQuickGridView");
    QQuickItem* const search = shownInheriting(library, "QQuickTextField");
    if (grids.size() != 1 || search == nullptr) {
        expect(false, QStringLiteral("S15.1267: the library has %1 grid(s) and a search field %2").arg(grids.size()).arg(search != nullptr));
        return;
    }
    const auto seen = [&] {
        settle(*app.window);
        const auto shown = [&](const char* name) {
            const QQuickItem* view = viewIn(app.root(), name);
            return view != nullptr && view->isVisible();
        };
        return QStringLiteral("screens %1, search %2, panel %3, settings %4").arg(shown("MonitorPicker")).arg(search->isVisible()).arg(shown("WallpaperPanel")).arg(shown("SettingsView"));
    };
    const auto asLeft = [&] {
        settle(*app.window);
        int listed = 0;
        QList<QQuickItem*> tiles;
        collect<Wallpaper>(library, tiles);
        for (const QQuickItem* tile : std::as_const(tiles)) listed += tile->isVisible() ? 1 : 0;
        return QStringLiteral("scrolled %1, searching \"%2\", %3 tiles, panel [%4]").arg(grids[0]->property("contentY").toDouble()).arg(search->property("text").toString()).arg(listed).arg(app.panelSays());
    };
    const auto escape = [&] {
        QTest::keyClick(app.window, Qt::Key_Escape);
        return settle(*app.window);
    };
    const QString inLibrary = QStringLiteral("screens 1, search 1, panel 1, settings 0");
    const QString inSettings = QStringLiteral("screens 0, search 0, panel 0, settings 1");

    // GOAL: S15.1267 -- the gear shows the settings for every screen in place of the screens, the search and the panel; the settings' ×
    //       and Escape each close them, and the library is as it was: as far scrolled, searching the same, with the same wallpaper open.
    // WHY-THIS-SHAPE: once scrolled far with River open, closed with the ×, and once with a search typed and the keyboard still in it, closed
    //       with Escape: a view made anew, or one that takes its keys, loses one of them. The state before is checked not to be the first.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/Main.qml, the library shown whatever is open -> red, "S15.1267: the
    //       gear leaves screens 1, search 1, panel 0, settings 1"; panelShown made `true` -> red, "S15.1267: the gear leaves screens 0, search
    //       0, panel 1, settings 1"; onSettingsRequested made `{}` -> red, "the settings for every screen did not open from"; the settings'
    //       onCloseRequested made `{}` -> red, "did not close from "Close settings""; closing them also emptying openedPath -> red,
    //       "S15.1267: opened with River open and scrolled, and closed with the ×"; app/qml/SettingsView.qml, its Escape shortcut never enabled ->
    //       red, "S15.1267: Escape with nothing open over the settings leaves screens 0".
    const QString untouched = asLeft();
    app.click(app.tile("river"), "River");
    wheelOver(*app.window, grids[0], QPoint(0, -120 * 4));
    const QString scrolled = asLeft();
    const QString before = seen();
    everyScreenSettings(*app.window, true);
    const QString open = seen();
    everyScreenSettings(*app.window, false);
    const QString back = asLeft();
    expect(before == inLibrary && open == inSettings && seen() == inLibrary, QStringLiteral("S15.1267: the gear leaves %1; the × %2; before it %3").arg(open, seen(), before));
    expect(back == scrolled && scrolled != untouched && scrolled.contains(u"[River|"),
           QStringLiteral("S15.1267: opened with River open and scrolled, and closed with the ×, the library was %1 and is %2").arg(scrolled, back));
    wheelOver(*app.window, grids[0], QPoint(0, 120 * 40));
    app.click(search, "search field");
    for (const char c : {'z', 'o', 'o', ' ', '1'}) QTest::keyClick(app.window, c);
    const QString searched = asLeft();
    everyScreenSettings(*app.window, true);
    escape();
    const QString closed = seen();
    const QString backSearching = asLeft();
    expect(closed == inLibrary, QStringLiteral("S15.1267: Escape with nothing open over the settings leaves %1").arg(closed));
    expect(backSearching == searched && searched.contains(u"\"zoo 1\""),
           QStringLiteral("S15.1267: opened while searching, and closed with Escape, the library was %1 and is %2").arg(searched, backSearching));
    if (closed != inLibrary) everyScreenSettings(*app.window, false);

    // GOAL: S15.1267 -- Escape closes only what is on top: a list open in the settings, or the question before a heavier frame rate, which
    //       then sends nothing, and only the next Escape closes the settings. The colour picker closes on Escape with the
    //       wallpaper still open, and does not stay over the settings when they open.
    // WHY-THIS-SHAPE: what is open is counted before each Escape and after it, so a list that never opened, or a question left behind the
    //       library, does not pass for one that Escape closed. LIMIT: Escape under a tooltip is not graded: with the tooltip made to take it, a
    //       check of it stayed green offscreen.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/style/ComboBox.qml, its list closed by a press outside only -> red,
    //       "S15.1267: with a list open (1) Escape leaves"; app/qml/FrameRateChoice.qml's question never closed by a key -> red, "S15.1267: with the question
    //       open (1) Escape leaves"; its onRejected sending the rate -> red, "S15.1267: the question closed with Escape sent [SetFrameRate]"; app/qml/WallpaperPanel.qml, onVisibleChanged not closing the picker, nor app/qml/style/ColorPicker.qml on a press elsewhere ->
    //       red, "S15.1267: the settings opened with the colour picker open"; app/qml/style/ColorPicker.qml without its Escape -> red, "S15.1267: with
    //       the colour picker open (1) Escape leaves".
    QQuickItem* const settings = viewIn(app.root(), "SettingsView");
    const auto boxOf = [&](const char* label) {
        QQuickItem* const row = rowNamed(settings, QString::fromLatin1(label));
        return row != nullptr ? shownInheriting(row, "QQuickComboBox") : nullptr;
    };
    const auto overSettings = [&](const char* what, const std::function<void()>& openIt) {
        everyScreenSettings(*app.window, true);
        openIt();
        const bool opened = waitFor([&] { return popupsOpen(app) == 1; }, kWaitMs) && settle(*app.window);
        escape();
        const bool shut = waitFor([&] { return popupsOpen(app) == 0; }, kWaitMs);
        const QString one = seen();
        escape();
        const QString two = seen();
        expect(opened && shut && one == inSettings && two == inLibrary,
               QStringLiteral("S15.1267: with %1 open (%2) Escape leaves %3 and %4 open, and another %5").arg(QLatin1String(what)).arg(opened).arg(one).arg(popupsOpen(app)).arg(two));
        everyScreenSettings(*app.window, false);
    };
    overSettings("a list", [&] { app.click(boxOf("Other application fullscreen"), "the fullscreen choice"); });
    const qsizetype from = app.daemonFake->calls.size();
    overSettings("the question", [&] {
        if (QQuickItem* const box = boxOf("Frame rate")) chooseEntry(box, 3);
    });
    const QString sent = app.sentSince(from);
    expect(sent.isEmpty(), QStringLiteral("S15.1267: the question closed with Escape sent [%1]").arg(sent));

    QQuickItem* const tint = rowNamed(viewIn(app.root(), "WallpaperPanel"), QStringLiteral("Tint"));
    QQuickItem* const swatch = tint != nullptr ? shownInheriting(tint, "QQuickAbstractButton") : nullptr;
    const auto picking = [&] { return app.click(swatch, "Tint's colour") && waitFor([&] { return popupsOpen(app) == 1; }, kWaitMs); };
    const QString panel = app.panelSays();
    const bool picks = picking();
    escape();
    const bool shut = waitFor([&] { return popupsOpen(app) == 0; }, kWaitMs);
    expect(picks && shut && seen() == inLibrary && app.panelSays() == panel,
           QStringLiteral("S15.1267: with the colour picker open (%1) Escape leaves %2 and %3 open, the panel at [%4]").arg(picks).arg(seen()).arg(popupsOpen(app)).arg(app.panelSays()));
    const bool picksAgain = picking();
    // Once for a press that only closes the picker, as the desktop's may.
    if (QQuickItem* const gear = buttonNamed(library, QStringLiteral("Settings"))) clickOn(*app.window, gear);
    settle(*app.window);
    everyScreenSettings(*app.window, true);
    const bool none = waitFor([&] { return popupsOpen(app) == 0; }, 1000);
    expect(picksAgain && none && seen() == inSettings,
           QStringLiteral("S15.1267: the settings opened with the colour picker open (%1) show %2, with %3 open over them").arg(picksAgain).arg(seen()).arg(popupsOpen(app)));
    everyScreenSettings(*app.window, false);
}

// A refused change of the chosen screen's own setting, which the panel says, with the settings open over it.
void screenFailureOnce(const QString& scratch) {
    App app(scratch + QStringLiteral("/screen-failure"), {.screens = twoScreens(), .wallpapers = someWallpapers()});
    if (!app.ok()) return;
    // GOAL: S15.1266 -- why a change of the chosen screen's own setting failed is said once: in the panel, and across the window while the
    //       settings hide the panel.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-20, each alone, reverted: that bar's `window.panelShown ? "" :` deleted -> red, "S15.1266:
    //       a refused pause (failed 1) is said 2 time(s)"; the bar's text made "" -> red, "is said 1 time(s), 0 with the settings open".
    app.daemonFake->refuse.insert(QStringLiteral("SetMonitorPause"), {QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"), QStringLiteral("no")});
    app.applier->setPauseMode(QStringLiteral("always_paused"));
    const bool failed = waitFor([&] { return app.applier->pauseState() == ApplyController::Progress::Failed; }, kWaitMs) && settle(*app.window);
    const QString sentence = app.applier->pauseMessage();
    const int inPanel = timesShown(app.root(), sentence);
    everyScreenSettings(*app.window, true);
    const int inSettings = timesShown(app.root(), sentence);
    everyScreenSettings(*app.window, false);
    const int after = timesShown(app.root(), sentence);
    expect(failed && !sentence.isEmpty() && inPanel == 1 && inSettings == 1 && after == 1,
           QStringLiteral("S15.1266: a refused pause (failed %1) is said %2 time(s), %3 with the settings open and %4 after: \"%5\"")
               .arg(failed).arg(inPanel).arg(inSettings).arg(after).arg(sentence));
}

QString rectText(const QRectF& r) {
    return QStringLiteral("%1,%2 %3x%4").arg(std::round(r.x())).arg(std::round(r.y())).arg(std::round(r.width())).arg(std::round(r.height()));
}

// The window's own buttons shown, by name, in their order.
QString windowButtonsOf(App& app) {
    settle(*app.window);
    QStringList names;
    QQuickItem* const row = viewIn(app.root(), "WindowButtons");
    for (const QQuickItem* button : row != nullptr ? allInheriting(row, "QQuickAbstractButton") : QList<QQuickItem*>{}) {
        if (button->isVisible()) names.append(button->property("text").toString());
    }
    return names.join(u'|');
}

bool becomes(App& app, QWindow::Visibility v) {
    return waitFor([&] { return app.window->visibility() == v; }, kWaitMs) && settle(*app.window);
}

void windowButtons(const QString& scratch) {
    // GOAL: S15.1268 -- the window has none of the system's frame but its own Minimise, Maximise and Close, in its top-right corner over
    //       the panel, each doing that, Close also from the corner's last pixel; a maximised one has Restore in Maximise's place, which
    //       brings it back. Ctrl+Q quits. Where the desktop cannot minimise there is no Minimise, and the others stay.
    // WHY-THIS-SHAPE: each button is clicked where it is drawn, so one under the window's resize edges, or under another item, fails as it
    //       would for the user; Close is clicked at the window's very corner, where the resize edges meet. Maximising is graded by the
    //       window's own state.
    // CONTROL: control_batch.sh 2026-12-21, each alone, reverted: app/qml/Main.qml, `flags` deleted -> red, "S15.1268: the window has the
    //       system's frame"; WindowButtons' `anchors.right` deleted -> red, "S15.1268: the window's buttons are at 0,0"; app/qml/WindowButtons.qml,
    //       Minimise's onClicked made `{}` -> red, "S15.1268: Minimise 0"; Maximise's -> red, "S15.1268: Maximise 0"; Close's -> red, "S15.1268:
    //       Close from the corner's last pixel 0"; Maximise's text always "Maximise" -> red, "S15.1268: maximised, the window has
    //       Minimise|Maximise|Close"; app/qml/WindowState.qml, toggleMaximised() always maximising -> red, "S15.1268: Maximise 1, Restore 0";
    //       app/qml/WindowEdges.qml's strips taking the left button -> red, "S15.1268: Close from the corner's last pixel 0"; Main.qml's
    //       `canMinimise: window.canMinimise` deleted -> red, "S15.1268: where the desktop cannot minimise the window has
    //       Minimise|Maximise|Close"; its Ctrl+Q shortcut deleted -> red, "S15.1268: Ctrl+Q asked to quit 0".
    {
        App app(scratch + QStringLiteral("/window-buttons"), {.screens = twoScreens()});
        if (!app.ok()) return;
        QQuickItem* const row = viewIn(app.root(), "WindowButtons");
        const auto press = [&](const char* name) { return app.click(buttonNamed(row, QString::fromLatin1(name)), name); };
        const QString atStart = windowButtonsOf(app);
        expect(app.window->flags().testFlag(Qt::FramelessWindowHint) && atStart == u"Minimise|Maximise|Close",
               QStringLiteral("S15.1268: the window has the system's frame, or its buttons are %1").arg(atStart));
        const QRectF buttonsAt = row != nullptr ? sceneRect(row) : QRectF();
        const QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
        expect(!buttonsAt.isEmpty() && panel != nullptr && std::abs(buttonsAt.right() - app.window->width()) < 0.5 && std::abs(buttonsAt.top()) < 0.5 &&
                   buttonsAt.left() >= sceneRect(panel).left(),
               QStringLiteral("S15.1268: the window's buttons are at %1, not in its top-right corner over the panel, which starts at %2")
                   .arg(rectText(buttonsAt)).arg(panel != nullptr ? sceneRect(panel).left() : -1));
        const bool maximised = press("Maximise") && becomes(app, QWindow::Maximized);
        const QString then = windowButtonsOf(app);
        const bool restored = press(maximised ? "Restore" : "Maximise") && becomes(app, QWindow::Windowed);
        expect(then == u"Minimise|Restore|Close" || !maximised, QStringLiteral("S15.1268: maximised, the window has %1").arg(then));
        expect(maximised && restored, QStringLiteral("S15.1268: Maximise %1, Restore %2").arg(maximised).arg(restored));
        const bool minimised = press("Minimise") && becomes(app, QWindow::Minimized);
        app.window->showNormal();
        const bool shownAgain = becomes(app, QWindow::Windowed);
        expect(minimised && shownAgain, QStringLiteral("S15.1268: Minimise %1 (shown again %2)").arg(minimised).arg(shownAgain));
        // Not press(): nothing is laid out any more once the window is gone.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, QPoint(app.window->width() - 1, 0));
        const bool closes = waitFor([&] { return !app.window->isVisible(); }, kWaitMs);
        expect(closes, QStringLiteral("S15.1268: Close from the corner's last pixel %1").arg(closes));
    }
    App app(scratch + QStringLiteral("/window-buttons-no-minimise"), {.screens = twoScreens(), .canMinimise = false});
    if (!app.ok()) return;
    const QString without = windowButtonsOf(app);
    expect(without == u"Maximise|Close", QStringLiteral("S15.1268: where the desktop cannot minimise the window has %1").arg(without));
    QSignalSpy quits(app.engine.get(), &QQmlEngine::quit);
    QTest::keyClick(app.window, Qt::Key_Q, Qt::ControlModifier);
    settle(*app.window);
    expect(quits.size() == 1, QStringLiteral("S15.1268: Ctrl+Q asked to quit %1 time(s)").arg(quits.size()));
}

// The logo in the window's corner, over the screens' glow; empty where it is not shown.
QRectF logoAt(App& app) {
    QQuickItem* const stage = viewIn(app.root(), "ScreenStage");
    for (QQuickItem* child : stage != nullptr ? stage->childItems() : QList<QQuickItem*>{}) {
        if (child->isVisible() && child->inherits("QQuickImage")) return sceneRect(child);
    }
    return {};
}

void emptyParts(const QString& scratch) {
    App app(scratch + QStringLiteral("/empty-parts"), {.screens = twoScreens(), .wallpapers = someWallpapers(), .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}}});
    if (!app.ok()) return;
    const auto twiceAt = [&](QPointF at) {
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, at.toPoint());
        return settle(*app.window);
    };
    // Near the top-left of a view that reaches the window's top, under the resize edge and left of the window's buttons.
    const auto viewTop = [&](const char* view) -> std::optional<QPointF> {
        const QQuickItem* const in = viewIn(app.root(), view);
        if (in == nullptr || !in->isVisible()) return std::nullopt;
        return sceneRect(in).topLeft() + QPointF(40, 20);
    };
    // GOAL: S15.1280 -- a double click on an empty part of the window maximises it, and another restores it: on the glow beside the logo,
    //       on the panel's top beside the window's buttons and on the settings' top.
    // WHY-THIS-SHAPE: each part is found where the user sees it, not by the item that serves it -- next to the logo, which the screens keep
    //       clear of; 20 px down and 40 in from the panel's and the settings' top-left corners -- and clicked there, so a control or an edge lying over it takes the click as it would
    //       from the user. The second double click is made in the maximised window.
    // CONTROL: control_batch.sh 2026-12-21, each alone, reverted: app/qml/WindowHandle.qml's TapHandler deleted -> red, "S15.1280: a double
    //       click on the glow beside the logo maximises 0"; app/qml/LibraryView.qml's stage handle made a plain Item -> red, the same;
    //       app/qml/WallpaperPanel.qml's top handle so -> red, "S15.1280: a double click on the panel's top maximises 0";
    //       app/qml/SettingsView.qml's -> red, "S15.1280: a double click on the settings' top maximises 0".
    // COVERAGE-ASSERT: all three parts were graded.
    struct Part {
        const char* name;
        std::function<std::optional<QPointF>()> at;
        bool inSettings;
    };
    const Part parts[] = {
        {"the glow beside the logo", [&]() -> std::optional<QPointF> {
             const QRectF logo = logoAt(app);
             if (logo.isEmpty()) return std::nullopt;
             return QPointF(logo.right() + 8, logo.center().y());
         }, false},
        {"the panel's top", [&] { return viewTop("WallpaperPanel"); }, false},
        {"the settings' top", [&] { return viewTop("SettingsView"); }, true},
    };
    int graded = 0;
    for (const Part& part : parts) {
        everyScreenSettings(*app.window, part.inSettings);
        const auto at = part.at();
        if (!at) {
            expect(false, QStringLiteral("S15.1280: the window shows no %1").arg(QLatin1String(part.name)));
            continue;
        }
        const bool maximises = twiceAt(*at) && becomes(app, QWindow::Maximized);
        const auto again = part.at();
        const bool restores = maximises && again && twiceAt(*again) && becomes(app, QWindow::Windowed);
        expect(maximises && restores, QStringLiteral("S15.1280: a double click on %1 maximises %2, and another restores it %3").arg(QLatin1String(part.name)).arg(maximises).arg(restores));
        if (app.window->visibility() != QWindow::Windowed) {
            app.window->showNormal();
            becomes(app, QWindow::Windowed);
        }
        ++graded;
    }
    expect(graded == 3, QStringLiteral("S15.1280: %1 of 3 empty parts were graded").arg(graded));
    everyScreenSettings(*app.window, false);

    // GOAL: S15.1280 -- two clicks in quick succession, the first on a control and the second on the empty glow beside it, do not maximise
    //       the window: no double click began on the empty part.
    // WHY-THIS-SHAPE: the two clicks are 3 px apart and within the double-click time, so the system makes a double click of them; the first
    //       is seen to reach the screen it was on (Studio becomes chosen). That nothing happened is not waited for: a real double click at the
    //       same point follows, and the window must then be maximised -- were the pair taken for one, it would be restored again.
    // CONTROL: app/qml/WindowHandle.qml's TapHandler replaced by `onDoubleClicked: windowState.toggleMaximised()` (control_batch.sh
    //       2026-12-21, reverted) -> red, "S15.1280: a click on Studio and then one beside it, chosen DP-1, leave the window maximised 1; a
    //       double click there after them maximises it 0".
    app.client->select(QStringLiteral("DP-2"));
    settle(*app.window);
    QQuickItem* const studio = app.screen("DP-1");
    const QRectF studioAt = studio != nullptr ? sceneRect(studio) : QRectF();
    const QPoint on(qRound(studioAt.left()) + 1, qRound(studioAt.center().y()));
    const QPoint beside = on - QPoint(3, 0);
    QList<QQuickItem*> screens;
    collect<Monitor>(app.root(), screens);
    const bool clear = beside.x() > 12 && std::ranges::none_of(screens, [&](const QQuickItem* s) { return sceneRect(s).contains(beside); });
    if (studio == nullptr || !studio->isVisible() || !clear) {
        expect(false, QStringLiteral("S15.1280: Studio is at %1, with no empty glow left of it").arg(rectText(studioAt)));
        return;
    }
    QTest::mouseClick(app.window, Qt::LeftButton, {}, on);
    QTest::lastMouseTimestamp -= QTest::mouseDoubleClickInterval;
    QTest::mouseClick(app.window, Qt::LeftButton, {}, beside);
    settle(*app.window);
    const QString chosen = app.client->selectedOutput();
    const bool pairMaximised = app.window->visibility() == QWindow::Maximized;
    const bool thenMaximised = twiceAt(beside) && becomes(app, QWindow::Maximized);
    expect(chosen == u"DP-1" && !pairMaximised && thenMaximised,
           QStringLiteral("S15.1280: a click on Studio and then one beside it, chosen %1, leave the window maximised %2; a double click there "
                          "after them maximises it %3")
               .arg(chosen).arg(pairMaximised).arg(thenMaximised));
}

// Where the window keeps the panel's width, read anew: the number, -1 for a file with none, -2 for no file.
QString windowFile() {
    return qEnvironmentVariable("XDG_STATE_HOME") + QStringLiteral("/wallpaperx/window.json");
}
double keptWidth() {
    QFile file(windowFile());
    if (!file.open(QIODevice::ReadOnly)) return -2;
    const QJsonValue width = QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("panel_width"));
    return width.isDouble() ? width.toDouble() : -1;
}

// The line between the library and the panel, pressed and pulled to `x` as the user does, and let go.
void pullLine(App& app, double x) {
    settle(*app.window);
    QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
    if (panel == nullptr) return;
    const QPoint from(qRound(sceneRect(panel).left()), app.window->height() / 2);
    const QPoint to(qRound(x), from.y());
    QTest::mousePress(app.window, Qt::LeftButton, {}, from);
    for (int i = 1; i <= 4; ++i) QTest::mouseMove(app.window, from + (to - from) * i / 4);
    QTest::mouseRelease(app.window, Qt::LeftButton, {}, to);
    settle(*app.window);
}

void panelWidth(const QString& scratch) {
    const Given given{.screens = twoScreens(), .wallpapers = someWallpapers(), .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}}};
    // Every window of this file reads the same file: none is left for the phases after this one.
    struct Forget {
        ~Forget() { QFile::remove(windowFile()); }
    } forget;
    if (QFile::exists(windowFile()) && !QFile::remove(windowFile())) {
        testing::harnessFailure("S15.1281: " + windowFile().toStdString() + " could not be removed");
        return;
    }
    const auto widthOf = [](App& app) {
        settle(*app.window);
        const QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
        return panel != nullptr ? panel->width() : -1;
    };
    // Each start a lambda: one that cannot go on still leaves the next to be graded.
    [&] {
        App app(scratch + QStringLiteral("/panel-width"), given);
        if (!app.ok()) return;
        QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
        QQuickItem* const library = viewIn(app.root(), "LibraryView");
        const auto left = [&] { return sceneRect(panel).left(); };
        // GOAL: S15.1281 -- the line between the library and the panel, pulled, makes the panel as much wider or narrower, and what it comes
        //       to is kept; never wider than 640 px nor narrower than the panel's controls need; a double click on it brings back the usual
        //       360 px and keeps none.
        // WHY-THIS-SHAPE: pulled with the pointer from where the line is drawn, and the kept file read from the disk, so a drag that only moves
        //       the picture, or a width that never reaches the file, shows. The least is the panel's own, whatever the text size makes it.
        // CONTROL: control_batch.sh 2026-12-21, each alone, reverted, in app/qml/Main.qml: the line's onPositionChanged made `{}` -> red, "S15.1281:
        //       pulled 100 px left, the panel is 360 px wide"; onReleased not keeping it -> red, "pulled 100 px left, the panel is 360 px wide and -2 is kept"; the panel's `Theme.widestPanel`
        //       deleted -> red, "S15.1281: pulled to the window's left"; its `Math.max(leastWidth,` deleted -> red, "S15.1281: pulled to the
        //       window's right"; the TapHandler's double tap made `{}` -> red, "S15.1281: a double click on the line".
        const double usual = widthOf(app);
        const double least = panel != nullptr ? panel->property("leastWidth").toDouble() : 0;
        if (panel == nullptr || library == nullptr || least < 200 || least >= usual) {
            expect(false, QStringLiteral("S15.1281: the panel is %1 px wide at the start, its least %2").arg(usual).arg(least));
            return;
        }
        pullLine(app, left() - 100);
        const double wider = widthOf(app);
        const double keptWider = keptWidth();
        expect(usual == 360 && wider == 460 && keptWider == 460,
               QStringLiteral("S15.1281: at the start the panel is %1 px wide; pulled 100 px left, the panel is %2 px wide and %3 is kept").arg(usual).arg(wider).arg(keptWider));
        pullLine(app, 30);
        const double widest = widthOf(app);
        expect(widest == 640 && keptWidth() == 640, QStringLiteral("S15.1281: pulled to the window's left, the panel is %1 px wide and %2 is kept").arg(widest).arg(keptWidth()));
        pullLine(app, app.window->width() - 30);
        const double narrowest = widthOf(app);
        expect(narrowest == least && keptWidth() == least,
               QStringLiteral("S15.1281: pulled to the window's right, the panel is %1 px wide, its least %2, and %3 is kept").arg(narrowest).arg(least).arg(keptWidth()));
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, QPoint(qRound(left()), app.window->height() / 2));
        const double back = widthOf(app);
        expect(back == usual && keptWidth() == -1, QStringLiteral("S15.1281: a double click on the line makes the panel %1 px wide and keeps %2").arg(back).arg(keptWidth()));

        // GOAL: S15.1281 -- in a window too narrow for the panel's kept width beside the library at its least, the panel gives way, down to
        //       its own least, the library keeping its least; a wider window gives it back that width, which stays kept throughout.
        // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-21, reverted: the panel's `body.width - libraryView.leastWidth` deleted -> red,
        //       "S15.1281: kept at 520 px, in a window 700 px wide the panel is 520".
        // COVERAGE-ASSERT: the window narrow enough that the panel had to give way, and at the window's least, were each graded.
        pullLine(app, left() - 160);
        const double kept = widthOf(app);
        QStringList sizes;
        int graded = 0;
        for (const int w : {700, app.window->minimumWidth(), 1280}) {
            app.window->resize(w, 800);
            if (!waitFor([&] { return app.window->width() == w; }, kWaitMs) || !settle(*app.window)) {
                testing::harnessFailure("S15.1281: the offscreen window was not resized");
                return;
            }
            const double now = widthOf(app);
            const double libraryLeast = library->property("leastWidth").toDouble();
            const bool givesWay = w == 1280 ? now == kept : std::abs(now - std::max(least, w - libraryLeast)) < 0.5 && now < kept;
            const bool libraryWhole = sceneRect(library).width() >= libraryLeast - 0.5 && std::abs(sceneRect(panel).right() - w) < 0.5;
            graded += givesWay && w != 1280 ? 1 : 0;
            expect(givesWay && libraryWhole && keptWidth() == kept,
                   QStringLiteral("S15.1281: kept at %1 px, in a window %2 px wide the panel is %3, the library %4 of its least %5, and %6 is kept")
                       .arg(kept).arg(w).arg(now).arg(sceneRect(library).width()).arg(libraryLeast).arg(keptWidth()));
        }
        expect(kept == 520 && graded == 2, QStringLiteral("S15.1281: the panel was pulled to %1 px, and gave way in %2 of 2 narrow windows").arg(kept).arg(graded));
    }();

    // GOAL: S15.1281 -- the panel's width is the one kept when the app starts again.
    // CONTROL: app/window_settings.cpp, the constructor reading nothing (control_batch.sh 2026-12-21, reverted) -> red, "S15.1281: started again
    //       with 520 kept, the panel is 360 px wide".
    [&] {
        App app(scratch + QStringLiteral("/panel-width-again"), given);
        if (!app.ok()) return;
        const double kept = keptWidth();
        const double now = widthOf(app);
        expect(kept == 520 && now == 520, QStringLiteral("S15.1281: started again with %1 kept, the panel is %2 px wide").arg(kept).arg(now));
    }();

    // GOAL: S15.1282 -- a kept file that is damaged, or holds no width the panel can have, gives the panel its usual 360 px at the start.
    // WHY-THIS-SHAPE: four ways the file can be wrong, each a start of its own, and the file is checked to be there as written before each.
    // CONTROL: app/qml/Main.qml's `windowSettings.panelWidth > 0` made `>= 0` (control_batch.sh 2026-12-21, reverted) -> red, "S15.1282: with
    //       the file holding [not json{], the panel is".
    // COVERAGE-ASSERT: all four were graded.
    int graded = 0;
    int started = 0;
    for (const QByteArray& damaged : {QByteArray("not json{"), QByteArray("[520]"), QByteArray(R"({"panel_width": "wide"})"), QByteArray(R"({"panel_width": -520})")}) {
        if (!QDir().mkpath(QFileInfo(windowFile()).path()) || !writeBytes(windowFile(), damaged)) {
            testing::harnessFailure("S15.1282: " + windowFile().toStdString() + " could not be written");
            return;
        }
        App app(scratch + QStringLiteral("/panel-damaged-%1").arg(started++), given);
        if (!app.ok()) continue;
        const double now = widthOf(app);
        expect(now == 360, QStringLiteral("S15.1282: with the file holding [%1], the panel is %2 px wide").arg(QString::fromUtf8(damaged)).arg(now));
        ++graded;
    }
    expect(graded == 4, QStringLiteral("S15.1282: %1 of 4 damaged files were graded").arg(graded));
}

void screensFit(const QString& scratch) {
    // GOAL: S15.54 -- at any size of the window every screen is whole in view, clear of the logo, beside the panel and above the tabs, with its
    //       name in it, a mirror's band and the chosen one's mark too; and a larger window draws them larger.
    // WHY-THIS-SHAPE: the window itself, since what the drawing is given comes from Main.qml, the stage and the library's page; the drawing's
    //       own arithmetic is app_monitor_picker's. Beside a portrait screen the height binds, four in a row the width, and the stacked pair
    //       with a mirror is the highest. The lowest is chosen, so its mark, drawn apart from it, hangs below it.
    // CONTROL: control_batch.sh 2026-12-21, each alone, reverted: app/qml/ScreenStage.qml, the drawing twice as high as its place -> red, "S15.54:
    //       landscape beside portrait at 1280x800: "; its `corner` given no size -> red, "S15.54: landscape beside portrait at 700x480: DP-1, at
    //       24,33 187x105, lies over the logo, at 24,21 125x22"; app/qml/Main.qml, stageHeight always the least -> red, "S15.54: four in a row, or
    //       the others, no larger in a larger window"; app/qml/LibraryView.qml, the tabs drawn half a stage higher -> red, "is not above the tabs
    //       and beside the panel, 0,0 340x138"; app/qml/MonitorPicker.qml, a name only on a screen drawn 200 high -> red, "does not say its name";
    //       the chosen one's mark 30 px lower -> red, "DP-2, at 207,63 95x205, is not above the tabs and beside the panel".
    // COVERAGE-ASSERT: every screen of every layout was measured at every size, and the chosen one's mark with it.
    struct Layout {
        const char* name;
        QList<Screen> screens;
        const char* chosen;
        // Whose width shows how large the drawing is.
        const char* measured;
    };
    const Layout layouts[] = {
        {"landscape beside portrait", {{"DP-1", 1, 0, 0, 2560, 1440}, {"DP-2", 2, 2560, 0, 1440, 2560}}, "DP-2", "DP-1"},
        {"four in a row", {{"DP-1", 1, 0, 0, 1920, 1080}, {"DP-2", 2, 1920, 0, 1920, 1080}, {"DP-3", 3, 3840, 0, 1920, 1080}, {"DP-4", 4, 5760, 0, 1920, 1080}},
         "DP-4", "DP-1"},
        {"stacked, the lower mirrored", {{"DP-1", 1, 0, 0, 1920, 1080}, {"DP-2", 2, 0, 1080, 1920, 1080}, {"HDMI-A-1", 3, 0, 1080, 1920, 1080, qlonglong(2)}},
         "DP-2", "DP-1"},
    };
    App app(scratch + QStringLiteral("/fit"), {.screens = {layouts[0].screens}});
    if (!app.ok()) return;
    Window w = app.view();
    int measured = 0;
    int marks = 0;
    for (const Layout& layout : layouts) {
        QList<double> widths;
        for (const QSize size : {QSize(700, 480), QSize(1280, 800), QSize(1280, 2000), QSize(2560, 1400)}) {
            const QString at = QStringLiteral("S15.54: %1 at %2x%3: ").arg(QLatin1String(layout.name)).arg(size.width()).arg(size.height());
            QQuickItem* const picker = w.show("S15.54", layoutOf(layout.screens), size);
            if (picker == nullptr || !w.client.select(QLatin1String(layout.chosen)) || !settle(w.window)) {
                expect(false, at + QStringLiteral("the screens were never shown with one chosen"));
                return;
            }
            const QQuickItem* const gear = buttonNamed(app.root(), QStringLiteral("Settings"));
            const QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
            const QRectF room(QPointF(0, 0), QPointF(panel != nullptr ? sceneRect(panel).left() : 0, gear != nullptr ? sceneRect(gear).top() : 0));
            const QRectF logo = logoAt(app);
            QRectF mark;
            for (QQuickItem* part : allInheriting(picker, "QQuickItem")) {
                if (part->isVisible() && isView(part, "AccentMark")) mark = sceneRect(part);
            }
            for (const Screen& s : layout.screens) {
                const QQuickItem* const tile = app.screen(s.name);
                if (tile == nullptr || !tile->isVisible()) {
                    expect(false, at + QStringLiteral("%1 is not drawn").arg(QLatin1String(s.name)));
                    continue;
                }
                QRectF whole = sceneRect(tile);
                if (QLatin1String(s.name) == QLatin1String(layout.chosen) && !mark.isEmpty()) {
                    whole |= mark;
                    ++marks;
                }
                expect(room.adjusted(-0.5, -0.5, 0.5, 0.5).contains(whole),
                       at + QStringLiteral("%1, at %2, is not above the tabs and beside the panel, %3").arg(QLatin1String(s.name), rectText(whole), rectText(room)));
                expect(!logo.isEmpty() && !logo.intersects(whole), at + QStringLiteral("%1, at %2, lies over the logo, at %3").arg(QLatin1String(s.name), rectText(whole), rectText(logo)));
                // A mirror's band may be too low for any words: mirrorWords() has those.
                expect(s.mirrorOf.isValid() || textsUnder(const_cast<QQuickItem*>(tile)).contains(QLatin1String(s.name)),
                       at + QStringLiteral("%1 does not say its name").arg(QLatin1String(s.name)));
                if (QLatin1String(s.name) == QLatin1String(layout.measured)) widths.append(tile->width());
                ++measured;
            }
        }
        expect(widths.size() == 4 && widths[3] > 1.3 * widths[1] && widths[1] > widths[0],
               QStringLiteral("S15.54: four in a row, or the others, no larger in a larger window: %1 is %2, %3 and %4 px wide")
                   .arg(QLatin1String(layout.name)).arg(widths.value(0)).arg(widths.value(1)).arg(widths.value(3)));
    }
    expect(measured == 36 && marks == 12, QStringLiteral("S15.54: %1 screens were measured, not 36, and %2 marks, not 12").arg(measured).arg(marks));
}

void mirrorWords(const QString& scratch) {
    // GOAL: S15.54 -- a mirror's band shows its name where that fits in it below the chosen screen's mark, and under it what it mirrors where
    //       both fit, and no line it would cut off. Whatever it shows, what a screen reader is given names the screen and the one it mirrors.
    // WHY-THIS-SHAPE: a small screen mirrored beside a large one, so the band is low enough for no line at the smaller windows; window sizes
    //       from those to ones with room for both, so a line dropped too early shows. What a line needs is its own height as it is in the
    //       largest window, and its room the band below the mark of the screen it mirrors, which is chosen, never whether it is shown.
    //       LIMIT: a band within 1.5 px of what a line needs may do either.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-21, each alone, reverted: the name shown whatever the room -> red, "S15.54: in a
    //       window 1280x640 the mirror's band has 15 px below the mark (at 647,236 45x3) and says [HDMI-A-1], cut off 1"; the line under it so ->
    //       red, "says [HDMI-A-1|mirrors DP-2], cut off 1"; the name only where twice its height fits -> red, "and says [], cut off 0; its name
    //       needs"; the line under it given room for two -> red, "says [HDMI-A-1], cut off 0; its name needs"; the room not counting the mark ->
    //       red, "has 29 px below the mark (at 767,547 74x3) and says [HDMI-A-1|mirrors DP-2], cut off 1"; the name never shown -> red, "S15.54: in a window 2560x2400 the mirror's band"; the accessible name "" while the name is not shown -> red, "a screen
    //       reader is told "" of the mirror's band".
    // COVERAGE-ASSERT: sizes showing no line, the name alone and both were each met.
    App app(scratch + QStringLiteral("/mirror"),
            {.screens = {{"DP-1", 1, 0, 0, 3840, 2160, {}, 1}, {"DP-2", 2, 3840, 1560, 1024, 600}, {"HDMI-A-1", 3, 3840, 1560, 1024, 600, qlonglong(2)}}});
    if (!app.ok() || !app.client->select(QStringLiteral("DP-2"))) return;
    const QStringList both{QStringLiteral("HDMI-A-1"), QStringLiteral("mirrors DP-2")};
    double nameNeeds = 0;
    double bothNeed = 0;
    int counts[3] = {0, 0, 0};
    QList<QSize> sizes{QSize(2560, 2400)};
    for (int height = 2000; height >= 480; height -= 40) sizes.append(QSize(1280, height));
    for (int width = 2500; width >= 1300; width -= 60) sizes.append(QSize(width, 1400));
    for (int width = 1200; width >= 600; width -= 50) sizes.append(QSize(width, 480));
    for (const QSize size : sizes) {
        const QString in = QStringLiteral("S15.54: in a window %1x%2").arg(size.width()).arg(size.height());
        app.window->resize(size);
        const bool sized = waitFor([&] { return app.window->size() == size; }, kWaitMs) && settle(*app.window);
        QQuickItem* const band = app.screen("HDMI-A-1");
        if (!sized || band == nullptr || !band->isVisible()) {
            expect(false, in + QStringLiteral(" (sized %1) the mirror has no band").arg(sized));
            return;
        }
        QList<QQuickItem*> lines = allInheriting(band, "QQuickText");
        lines.removeIf([](const QQuickItem* line) { return !line->isVisible(); });
        const QStringList says = textsUnder(band);
        if (sizes.indexOf(size) == 0) {
            if (says != both) {
                expect(false, in + QStringLiteral(" the mirror's band, %1 high, says [%2]").arg(band->height()).arg(says.join(u'|')));
                return;
            }
            nameNeeds = lines[0]->implicitHeight();
            bothNeed = nameNeeds + lines[1]->implicitHeight();
        }
        QRectF mark;
        for (QQuickItem* part : allInheriting(viewIn(app.root(), "MonitorPicker"), "QQuickItem")) {
            if (part->isVisible() && isView(part, "AccentMark")) mark = sceneRect(part);
        }
        const QRectF bandAt = sceneRect(band);
        // Below the mark where it hangs into the band, and inside the band's 1 px border.
        const double top = std::max(bandAt.top(), mark.isEmpty() ? bandAt.top() : mark.bottom());
        const double bottom = bandAt.bottom() - 1;
        double above = top;
        bool cut = false;
        for (const QQuickItem* line : std::as_const(lines)) {
            const double lineTop = sceneRect(line).top();
            const double lineBottom = lineTop + std::max(line->height(), line->implicitHeight());
            cut = cut || lineTop < above - 0.5 || lineBottom > bottom + 0.5;
            above = lineBottom;
        }
        const double room = bottom - top;
        const bool enough = says == both.first(says.size()) && (says.size() >= 1 || room < nameNeeds + 1.5) && (says.size() >= 2 || room < bothNeed + 1.5);
        expect(!mark.isEmpty() && !cut && enough,
               in + QStringLiteral(" the mirror's band has %1 px below the mark (at %2) and says [%3], cut off %4; its name needs %5 and both lines %6")
                        .arg(room).arg(rectText(mark)).arg(says.join(u'|')).arg(cut).arg(nameNeeds).arg(bothNeed));
        QQmlExpression name(qmlContext(band), band, QStringLiteral("Accessible.name"));
        const QString read = name.evaluate().toString();
        expect(read == u"HDMI-A-1, mirrors DP-2", in + QStringLiteral(" a screen reader is told \"%1\" of the mirror's band, which says [%2]").arg(read, says.join(u'|')));
        ++counts[std::min<qsizetype>(says.size(), 2)];
    }
    expect(counts[0] > 0 && counts[1] > 0 && counts[2] > 0,
           QStringLiteral("S15.54: the mirror's band said nothing at %1 sizes, its name alone at %2 and both lines at %3").arg(counts[0]).arg(counts[1]).arg(counts[2]));
}

void wallpapersInView(const QString& scratch) {
    // GOAL: P4.436 -- at 1280x800 with two monitors, one chosen, a whole row of wallpapers is in view under the tabs.
    // CONTROL: app/qml/style/Theme.qml, control_batch.sh 2026-12-21, reverted: stageShare 1 / 3 made 0.7 -> red, "P4.436: the first wallpaper is at".
    App app(scratch + QStringLiteral("/row"),
            {.screens = {{"DP-1", 1, 0, 0, 2560, 1440}, {"DP-2", 2, 2560, 0, 1440, 2560}}, .wallpapers = someWallpapers()});
    if (!app.ok()) return;
    if (app.view().show("P4.436", app.fake->config.toMap(), QSize(1280, 800)) == nullptr) return;
    QQuickItem* const tile = app.tile("ocean");
    const QQuickItem* const gear = buttonNamed(app.root(), QStringLiteral("Settings"));
    const QRectF at = tile != nullptr ? sceneRect(tile) : QRectF();
    expect(!at.isEmpty() && gear != nullptr && at.top() >= sceneRect(gear).bottom() && at.bottom() <= app.window->height(),
           QStringLiteral("P4.436: the first wallpaper is at %1, the tabs end at %2 and the window at %3")
               .arg(rectText(at)).arg(gear != nullptr ? sceneRect(gear).bottom() : 0).arg(app.window->height()));
}

void percentInName(const QString& scratch) {
    App app(scratch + QStringLiteral("/percent"),
            {.screens = {{"DP-1", 1, 0, 0, 1920, 1080, {}, 1, "Dell %2"}}, .wallpapers = someWallpapers(), .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}}});
    if (!app.ok()) return;
    // GOAL: S15.55 -- a screen's name holding "%2" comes out whole wherever the window says it: the Set button, the heading of the screen's own
    //       settings, the mark in the library and the line under Set.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-22, each alone, reverted: the Set button's text filled as `qsTr("Set
    //       on %1%2") .arg(root.screenName).arg("")` -> red, "S15.55: the panel says [River|Set on Dell |"; the heading's the same way ->
    //       red, "|On Dell ]"; the line under Set -> red, "and it keeps its wallpaper 0"; app/qml/LibraryView.qml's mark -> red, "S15.55:
    //       ... the library marks what it shows 0 time(s)".
    app.click(app.tile("river"), "River");
    const QString says = app.panelSays();
    const int marks = timesShown(viewIn(app.root(), "LibraryView"), QStringLiteral("On Dell %2"));
    const int keeps = timesShown(app.root(), QStringLiteral("Dell %2 keeps its wallpaper until you set this one."));
    expect(says == u"River|Set on Dell %2|On Dell %2" && marks == 1 && keeps == 1,
           QStringLiteral("S15.55: the panel says [%1]; the library marks what it shows %2 time(s), and it keeps its wallpaper %3").arg(says).arg(marks).arg(keeps));
}

void setOnScreen(const QString& scratch) {
    QList<QPair<QString, Entries>> wallpapers = someWallpapers();
    wallpapers.append({QStringLiteral("glow"), planEntries(shaderManifest())});
    App app(scratch + QStringLiteral("/set"), {.screens = {{"DP-1", 1, 0, 0, 1920, 1080}, {"HDMI-A-1", 2, 1920, 0, 1920, 1080}}, .wallpapers = wallpapers});
    if (!app.ok() || !app.client->select(QStringLiteral("DP-1"))) return;
    // GOAL: S15.243 -- in the app's window, "Set on <screen>" can be pressed for a video on a chosen monitor,
    //       and pressing it sets it there; for a shader it cannot be pressed and the window says why.
    // WHY-THIS-SHAPE: the real Main.qml, so the binding that decides is the one the app runs; the
    //       press is a click on the button, graded by the daemon stand-in receiving the wallpaper.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/daemon/apply_controller.cpp, wallpaperBlock()'s shader branch deleted ->
    //       red, "S15.243: with the shader open Set is enabled and the reason is shown 0 time(s)";
    //       app/qml/WallpaperPanel.qml Set's `onClicked: root.applier.apply()` made `{}` -> red,
    //       "S15.243: Set for ocean on DP-1 is enabled; clicking it sent []".
    const QString shaderReason = QStringLiteral("WallpaperX cannot draw shader wallpapers yet, so this one cannot be applied.");
    app.click(app.tile("ocean"), "Ocean Waves");
    QQuickItem* set = buttonNamed(app.root(), QStringLiteral("Set on DP-1"));
    const bool enabledForVideo = set != nullptr && set->isEnabled();
    const qsizetype from = app.daemonFake->calls.size();
    if (enabledForVideo) app.click(set, "Set on DP-1");
    const QString sent = app.sentSince(from);
    expect(enabledForVideo && sent == u"ocean on 0" && app.applier->applyState() == ApplyController::Progress::Done,
           QStringLiteral("S15.243: Set for ocean on DP-1 is %1; clicking it sent [%2] (%3)")
               .arg(enabledForVideo ? QStringLiteral("enabled") : QStringLiteral("disabled"), sent, app.applier->applyMessage()));
    app.click(app.tile("glow"), "the shader wallpaper");
    set = buttonNamed(app.root(), QStringLiteral("Set on DP-1"));
    const int reasons = timesShown(app.root(), shaderReason);
    expect(set != nullptr && !set->isEnabled() && reasons == 1,
           QStringLiteral("S15.243: with the shader open Set is %1 and the reason is shown %2 time(s)")
               .arg(set ? (set->isEnabled() ? QStringLiteral("enabled") : QStringLiteral("disabled")) : QStringLiteral("missing")).arg(reasons));
}

// The window of the settings' scenarios: two screens, DP-1 chosen and showing Ocean Waves.
Given settingsWindow() {
    return {.screens = {{"DP-1", 1, 0, 0, 1920, 1080}, {"HDMI-A-1", 2, 1920, 0, 1920, 1080}},
            .wallpapers = {{QStringLiteral("ocean"), planEntries(QByteArray(kPlanManifest))}, {QStringLiteral("river"), videoOf("River", kGreen)}},
            .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}}};
}

// The daemon's status read anew and shown.
bool readAnew(App& app) {
    bool read = false;
    const auto c = QObject::connect(app.daemon.get(), &DaemonClient::statusRead, [&] { read = true; });
    app.daemon->refresh();
    const bool ok = waitFor([&] { return read; }, kWaitMs) && settle(*app.window);
    QObject::disconnect(c);
    return ok;
}

const auto kRefusal = QPair{QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("disk full")};

// How often a refused change is said, `label`'s setting being shown: at it, and in the whole window. Its reason must end it.
QString saidAt(App& app, const char* label, const QString& sentence) {
    settle(*app.window);
    QQuickItem* const row = rowNamed(app.root(), QString::fromLatin1(label));
    const QQuickItem* const text = row != nullptr ? labelStarting(row, sentence) : nullptr;
    const bool why = text != nullptr && text->property("text").toString().endsWith(kRefusal.second);
    return QStringLiteral("%1 at it, %2 in all").arg(row != nullptr && why ? timesShown(row, sentence) : 0).arg(timesShown(app.root(), sentence));
}

// The same for a change of a setting for every screen, made by `change`, that is refused only once the settings are closed: before that,
// after it, and once dismissed. Leaves the settings closed.
QString saidLate(App& app, const QString& method, const QString& sentence, const std::function<void()>& change) {
    FakeDaemon& fake = *app.daemonFake;
    everyScreenSettings(*app.window, true);
    fake.hold = {method};
    change();
    if (!waitFor([&] { return fake.held.size() == 1; }, kWaitMs)) {
        fake.hold.clear();
        everyScreenSettings(*app.window, false);
        return QStringLiteral("never sent");
    }
    everyScreenSettings(*app.window, false);
    const int before = timesShown(app.root(), sentence);
    fake.refuseAt(0, kRefusal.first, kRefusal.second);
    fake.hold.clear();
    const bool said = waitFor([&] { return timesShown(app.root(), sentence) > 0; }, kWaitMs) && settle(*app.window);
    const int after = timesShown(app.root(), sentence);
    QQuickItem* const bar = said ? barSaying(app.root(), sentence) : nullptr;
    if (bar != nullptr) app.click(buttonNamed(bar, QStringLiteral("Dismiss")), "Dismiss");
    return QStringLiteral("%1 before, %2 after, %3 dismissed").arg(before).arg(after).arg(timesShown(app.root(), sentence));
}
const QString kSaidLate = QStringLiteral("0 before, 1 after, 0 dismissed");

void pauseModes(App& app) {
    // GOAL: S15.245 -- the panel's "Pause", under the chosen screen's name, offers exactly the daemon's four modes, by the
    //       daemon's names (backend/daemon/pause_mode.h) and in words that say what each does; choosing each sends it for the
    //       chosen screen and the box then shows it; a mode the daemon reports that this app does not know shows "Set by a newer
    //       WallpaperX".
    // WHY-THIS-SHAPE: a choice is made as the ComboBox makes it -- currentIndex set, then its `activated` signal -- rather than
    //       through the popup, whose offscreen geometry is not what is graded here; what is graded is the name each entry sends and
    //       what is shown. The words are written out: two of them exchanged would send the wrong mode for what the user picked.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/ScreenSettings.qml, "paused_while_focused" of its `actions` made
    //       "paused_while_focus" -> red, "S15.245: the selector offers [play,always_paused,paused_while_focus,paused_while_maximized]";
    //       its words for play and always_paused exchanged -> red, "S15.245: the modes are worded [Always,Never,"; app/daemon/daemon_client.cpp,
    //       pauseModes()'s `value_or(QString())` made `value_or(QStringLiteral("play"))` -> red, "S15.245: with a mode the daemon does not
    //       name the selector reads "Never""; setPauseMode() in app/daemon/apply_controller.cpp sending to `monitorId + 1` -> red, "S15.245:
    //       choosing entry 0 sent "play" for 1".
    // COVERAGE-ASSERT: the daemon's table is pinned at four modes, so a table that shrank on both sides at once cannot
    //       pass "offered == daemon" with fewer choices graded. Controlled with the row of WhileWindowMaximized, its enum value and its
    //       case taken out of backend/daemon/pause_mode.h and out of ScreenSettings.qml's `actions` (control_batch.sh 2026-12-20, reverted) ->
    //       red, "S15.245: the daemon names 3 mode(s), not 4".
    FakeDaemon& fake = *app.daemonFake;
    QQuickItem* const box = boxNamed(app.root(), "Pause");
    if (box == nullptr) {
        expect(false, QStringLiteral("S15.245: the panel shows no \"Pause\" with DP-1 chosen"));
        return;
    }
    QStringList offered;
    QStringList words;
    for (const QVariant& entry : box->property("model").toList()) {
        offered.append(entry.toMap().value(QStringLiteral("action")).toString());
        words.append(entry.toMap().value(QStringLiteral("text")).toString());
    }
    QStringList daemonNames;
    for (const std::string& n : daemonPauseModeNames()) {
        daemonNames.append(QString::fromStdString(n));
    }
    expect(offered == daemonNames, QStringLiteral("S15.245: the selector offers [%1], the daemon takes [%2]").arg(offered.join(u','), daemonNames.join(u',')));
    expect(daemonNames.size() == 4, QStringLiteral("S15.245: the daemon names %1 mode(s), not 4").arg(daemonNames.size()));
    expect(words == QStringList{QStringLiteral("Never"), QStringLiteral("Always"), QStringLiteral("While a window has the focus"), QStringLiteral("While a window is maximized")},
           QStringLiteral("S15.245: the modes are worded [%1]").arg(words.join(u',')));
    const int id = fake.outputs.value(QStringLiteral("DP-1"), -1);
    for (int i = 0; i < offered.size(); ++i) {
        const qsizetype before = fake.named(QStringLiteral("SetMonitorPause")).size();
        chooseEntry(box, i);
        const bool sent = waitFor([&] {
            return fake.named(QStringLiteral("SetMonitorPause")).size() > before && app.applier->pauseState() != ApplyController::Progress::Working;
        }, kWaitMs) && settle(*app.window);
        const auto calls = fake.named(QStringLiteral("SetMonitorPause"));
        const QVariantList got = calls.isEmpty() ? QVariantList() : calls.back().args;
        expect(sent && got == QVariantList{id, daemonNames.value(i)} && valueOf(box) == u'"' + words.value(i) + u'"',
               QStringLiteral("S15.245: choosing entry %1 sent \"%2\" for %3 and the selector shows %4; the daemon's name is \"%5\" and DP-1's id %6")
                   .arg(i).arg(got.value(1).toString()).arg(got.value(0).toInt()).arg(valueOf(box), daemonNames.value(i)).arg(id));
    }
    fake.pause.insert(id, QJsonValue::Null);
    const bool read = readAnew(app);
    expect(read && id >= 0 && valueOf(box) == u"\"Set by a newer WallpaperX\"",
           QStringLiteral("S15.245: with a mode the daemon does not name the selector reads %1").arg(valueOf(box)));
}

void scopedMessages(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    const auto open = [&](const char* folder) { return app.click(app.tile(folder), folder); };
    const auto choose = [&](const char* connector) { return app.click(app.screen(connector), connector); };

    // GOAL: S15.250 -- the panel says a wallpaper was set only while that wallpaper is open and the screen it went to chosen.
    // WHY-THIS-SHAPE: wallpapers and screens are clicked and the sentence is counted among what the window shows, so one left under
    //       River or HDMI-A-1 is caught as the user would see it.
    // CONTROL: app/daemon/apply_controller.cpp, applyMessage()'s `selected` made `true`, or `emit applyChanged();` deleted from the
    //       library's selectionChanged handler (control_batch.sh 2026-12-22, each alone, reverted) -> red, "S15.250: in the window, "Ocean Waves is
    //       on DP-1." shows there 1, with River 1". Deleted from the KScreen one it stays green here, where the wallpaper changes with the
    //       screen; lookDuringSet sees that.
    const auto shown = [&] { return timesShown(app.root(), QStringLiteral("Ocean Waves is on DP-1.")); };
    open("ocean");
    app.click(buttonNamed(app.root(), QStringLiteral("Set on DP-1 again")), "Set on DP-1 again");
    const bool done = waitFor([&] { return app.applier->applyState() == ApplyController::Progress::Done; }, kWaitMs) && settle(*app.window);
    const int there = shown();
    const int onRiver = open("river") ? shown() : -1;
    const int backOcean = open("ocean") ? shown() : -1;
    const int onHdmi = choose("HDMI-A-1") ? shown() : -1;
    const int backDp1 = choose("DP-1") ? shown() : -1;
    expect(done && there == 1 && onRiver == 0 && backOcean == 1 && onHdmi == 0 && backDp1 == 1,
           QStringLiteral("S15.250: in the window, \"Ocean Waves is on DP-1.\" shows there %1, with River %2, back %3, on HDMI-A-1 %4, back %5")
               .arg(there).arg(onRiver).arg(backOcean).arg(onHdmi).arg(backDp1));

    QQuickItem* const box = boxNamed(app.root(), "Pause");
    if (box == nullptr) {
        expect(false, QStringLiteral("S15.248: the panel shows no \"Pause\" with DP-1 chosen"));
        return;
    }
    // GOAL: S15.248 -- in the window, a pause change still running shows its mode under DP-1 only; under HDMI-A-1 "Pause" shows what the
    //       daemon has for it.
    // CONTROL: app/daemon/apply_controller.cpp, control_batch.sh 2026-12-20, each alone, reverted: forSelected() -- which pendingPauseMode() reads --
    //       made `return true` -> red, "S15.248: with DP-1's change held the selector shows "Always" greyed on DP-1, "Always" greyed on
    //       HDMI-A-1"; `emit pauseChanged();` deleted from the KScreen selectionChanged handler -> red, the same line.
    fake.hold.insert(QStringLiteral("SetMonitorPause"));
    chooseEntry(box, 1);
    const bool held = waitFor([&] { return !fake.held.isEmpty(); }, kWaitMs) && settle(*app.window);
    const QString pendingDp1 = valueOf(box);
    const QString pendingHdmi = choose("HDMI-A-1") ? valueOf(box) : QString();
    const QString pendingBack = choose("DP-1") ? valueOf(box) : QString();
    // Greyed on both: one change runs at a time.
    expect(held && pendingDp1 == u"\"Always\" greyed" && pendingHdmi == u"\"Never\" greyed" && pendingBack == pendingDp1,
           QStringLiteral("S15.248: with DP-1's change held the selector shows %1 on DP-1, %2 on HDMI-A-1, %3 back on DP-1 (held %4)")
               .arg(pendingDp1, pendingHdmi, pendingBack).arg(held));
    fake.hold.clear();
    fake.release();
    if (!waitFor([&] { return app.applier->pauseState() != ApplyController::Progress::Working; }, kWaitMs) || !settle(*app.window)) {
        testing::harnessFailure("S15.249: the held pause change never finished, so the failure case cannot start");
        return;
    }

    // GOAL: S15.249 -- in the window, a refused pause change's sentence shows under DP-1, the screen it was for, not under HDMI-A-1, and
    //       again on returning to DP-1.
    // WHY-THIS-SHAPE: the window, not only the getter: counted among what it shows, so a line said twice or left behind is seen.
    // CONTROL: app/daemon/apply_controller.h, pauseMessage() returning `m_pause.message` whatever is chosen (control_batch.sh 2026-12-20,
    //       reverted) -> red, "S15.249: in the window the refusal shows on DP-1 1, on HDMI-A-1 1". `emit pauseChanged();` deleted from the KScreen
    //       selectionChanged handler stays green here, and red in S15.248 above: the panel's lines are read again whenever another screen is chosen.
    fake.refuse.insert(QStringLiteral("SetMonitorPause"), kRefusal);
    chooseEntry(box, 2);
    const bool failed = waitFor([&] { return app.applier->pauseState() == ApplyController::Progress::Failed; }, kWaitMs) && settle(*app.window);
    const auto refusal = [&] { return timesShown(app.root(), QStringLiteral("The pause setting for DP-1 was not changed.")); };
    const int onDp1 = refusal();
    const int onOther = choose("HDMI-A-1") ? refusal() : -1;
    const int returned = choose("DP-1") ? refusal() : -1;
    expect(failed && onDp1 == 1 && onOther == 0 && returned == 1,
           QStringLiteral("S15.249: in the window the refusal shows on DP-1 %1, on HDMI-A-1 %2, back on DP-1 %3 (failed %4)")
               .arg(onDp1).arg(onOther).arg(returned).arg(failed));
}

void soundSwitches(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    QQuickItem* const root = app.root();
    const auto choose = [&](const char* connector) { return app.click(app.screen(connector), connector); };
    QQuickItem* const screen = switchNamed(root, "Sound on this screen");
    everyScreenSettings(*app.window, true);
    QQuickItem* const global = switchNamed(root, "Sound on every screen");
    if (global == nullptr || screen == nullptr) {
        expect(false, QStringLiteral("S15.483: the settings show %1 switch for every screen and the panel %2 for the screen")
                          .arg(global ? QStringLiteral("a") : QStringLiteral("no"), screen ? QStringLiteral("a") : QStringLiteral("no")));
        return;
    }
    const auto held = [&](qsizetype n) { return waitFor([&] { return fake.held.size() == n; }, kWaitMs) && settle(*app.window); };
    const auto released = [&] {
        fake.hold.clear();
        fake.release();
    };

    // GOAL: S15.483 -- in the settings, "Sound on every screen" shows the daemon's setting; a click sends SetSound with the new value;
    //       while the change is held the switch shows that value and cannot be clicked; once it is done the switch still shows it;
    //       afterwards it follows the daemon again, a value a newer build wrote shown as on.
    // WHY-THIS-SHAPE: the daemon's own value is changed behind the window after the click, so a switch the click cut loose from its
    //       binding is caught; the held reply makes the pending value the only source the switch can be showing.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/SettingsView.qml, the row's `shown` made `root.daemon.sound` alone ->
    //       red, "S15.483: the every-screen switch started on; held 1, it was on greyed"; app/qml/SwitchRow.qml, `enabled` without the Working
    //       test -> red, "S15.483: the every-screen switch started on; held 1, it was off; done"; its onToggled re-binding replaced by
    //       `box.checked = box.checked;` -> red, "S15.483: the every-screen switch started on; held 1, it was off greyed; done 1 it is off; it followed
    //       the daemon to off". Deleting the re-binding line instead stayed green (2026-12-16): in this Qt a click does not break the
    //       `checked` binding, so the line guards an assignment.
    {
        const QString starts = valueOf(global);
        fake.hold.insert(QStringLiteral("SetSound"));
        app.click(global, "Sound on every screen");
        const bool isHeld = held(1);
        const QString during = valueOf(global);
        released();
        const bool done = waitFor([&] { return app.applier->soundState() == ApplyController::Progress::Done; }, kWaitMs) && settle(*app.window);
        const QString after = valueOf(global);
        QStringList follows;
        for (const QJsonValue& value : {QJsonValue(true), QJsonValue(false), QJsonValue(QJsonValue::Null)}) {
            fake.sound = value;
            follows.append(readAnew(app) ? valueOf(global) : QStringLiteral("(not read)"));
        }
        const auto sent = fake.named(QStringLiteral("SetSound"));
        expect(starts == u"on" && isHeld && during == u"off greyed" && done && after == u"off" && sent.size() == 1 && sent[0].args == QVariantList{false} &&
                   follows == QStringList{QStringLiteral("on"), QStringLiteral("off"), QStringLiteral("on")},
               QStringLiteral("S15.483: the every-screen switch started %1; held %2, it was %3; done %4 it is %5; it followed the daemon to %6 "
                              "(on, off and a newer build's value); sent %7 SetSound")
                   .arg(starts).arg(isHeld).arg(during).arg(done).arg(after, follows.join(u',')).arg(sent.size()));
        fake.sound = true;
        static_cast<void>(readAnew(app));
    }
    everyScreenSettings(*app.window, false);

    // GOAL: S15.484 -- in the panel, "Sound on this screen" shows the chosen screen's setting; a click on DP-1's sends SetMonitorSound(DP-1's
    //       id, false); while held, it shows off under DP-1 and HDMI-A-1's own on; once done DP-1 still shows off and HDMI-A-1 on, and
    //       it follows the daemon again afterwards.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/ScreenSettings.qml, shownSound ignoring the pending value -> red, "S15.484:
    //       the screen switch started on; held 1: on greyed, HDMI-A-1 on greyed, back on greyed"; app/daemon/apply_controller.cpp, forSelected()
    //       made `return true` -> red, "S15.484: the screen switch started on; held 1: off greyed, HDMI-A-1 off greyed"; app/qml/SwitchRow.qml's
    //       re-binding as for S15.483 -> red, "S15.484: the screen switch started on; held 1: off greyed, HDMI-A-1 off greyed" too;
    //       app/daemon/daemon_client.cpp reading a listed monitor's `heard` in place of `enabled` -> red, "S15.484: the screen switch
    //       started off": DP-1 shows a wallpaper, so the stand-in daemon lists it as the real one does.
    const int dp1 = fake.outputs.value(QStringLiteral("DP-1"), -1);
    {
        const QString starts = valueOf(screen);
        fake.hold.insert(QStringLiteral("SetMonitorSound"));
        app.click(screen, "Sound on this screen");
        const bool isHeld = held(1);
        const QString during = valueOf(screen);
        const QString hdmi = choose("HDMI-A-1") ? valueOf(screen) : QString();
        const QString back = choose("DP-1") ? valueOf(screen) : QString();
        released();
        const bool done = waitFor([&] { return app.applier->screenSoundState() == ApplyController::Progress::Done; }, kWaitMs) && settle(*app.window);
        const auto sent = fake.named(QStringLiteral("SetMonitorSound"));
        const QString after = valueOf(screen);
        const QString hdmiAfter = choose("HDMI-A-1") ? valueOf(screen) : QString();
        choose("DP-1");
        fake.screenSound.remove(dp1);
        const QString follows = readAnew(app) ? valueOf(screen) : QStringLiteral("(not read)");
        expect(starts == u"on" && isHeld && during == u"off greyed" && hdmi == u"on greyed" && back == during && done && dp1 >= 0 && sent.size() == 1 &&
                   sent[0].args == QVariantList{dp1, false} && after == u"off" && hdmiAfter == u"on" && follows == u"on",
               QStringLiteral("S15.484: the screen switch started %1; held %2: %3, HDMI-A-1 %4, back %5; done %6: %7, HDMI-A-1 %8; followed the "
                              "daemon to %9; sent %10 SetMonitorSound")
                   .arg(starts).arg(isHeld).arg(during, hdmi, back).arg(done).arg(after, hdmiAfter, follows).arg(sent.size()));
    }

    // GOAL: S15.485 -- once the daemon has answered, both switches show the new value before the
    //       status read that follows comes back.
    // WHY-THIS-SHAPE: the setters are held first, so DP-1's bind is over before GetStatus is held; the
    //       switches can then only be showing what the reply recorded. Each is read where the user finds it, the status still held.
    // CONTROL: app/daemon/daemon_client.cpp, `record();` deleted from sendSetting()'s Ready branch (control_batch.sh 2026-12-20, reverted) ->
    //       red, "S15.485: with the status read held (1), the switches show every screen on and DP-1 on".
    {
        fake.hold = {QStringLiteral("SetSound"), QStringLiteral("SetMonitorSound")};
        app.click(screen, "Sound on this screen");
        everyScreenSettings(*app.window, true);
        app.click(global, "Sound on every screen");
        const bool settersHeld = held(2);
        fake.hold = {QStringLiteral("GetStatus")};
        fake.release();
        const bool done = waitFor([&] {
            return app.applier->soundState() == ApplyController::Progress::Done && app.applier->screenSoundState() == ApplyController::Progress::Done;
        }, kWaitMs) && settle(*app.window);
        const QString everyScreen = valueOf(global);
        everyScreenSettings(*app.window, false);
        const QString thisScreen = valueOf(screen);
        // The status read crosses the bus after the replies are handled, so its arrival is waited for.
        const bool statusHeld = settersHeld && waitFor([&] {
            return std::ranges::any_of(fake.held, [](const QDBusMessage& m) { return m.member() == u"GetStatus"; });
        }, kWaitMs);
        expect(settersHeld && done && statusHeld && everyScreen == u"off" && thisScreen == u"off",
               QStringLiteral("S15.485: with the status read held (%1), the switches show every screen %2 and DP-1 %3 once the daemon "
                              "answered (done %4)")
                   .arg(statusHeld).arg(everyScreen, thisScreen).arg(done));
        released();
    }

    // GOAL: S15.486 -- a refused sound change says so with its reason: every screen's at its switch in the settings, or across the window,
    //       whichever screen is chosen, where it is refused only once they are closed; the screen's in the panel, under DP-1 only.
    // WHY-THIS-SHAPE: no screen can be chosen while the settings are open, so "whichever is chosen" is asked of the late one.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/daemon/apply_controller.h, screenSoundMessage() returning the message
    //       whatever is chosen -> red, "S15.486: DP-1's refusal shows under DP-1 1, under HDMI-A-1 1"; app/qml/ScreenSettings.qml's `failures` without
    //       it -> red, "S15.486: DP-1's refusal shows under DP-1 0"; app/qml/PanelRow.qml, its failure's text made "" -> red, "S15.486: every
    //       screen's refusal is said 0 at it, 0 in all"; app/qml/Main.qml, the bar without soundMessage -> red, "S15.486: every screen's
    //       refusal, refused late, is said 0 before, 0 after".
    {
        fake.refuse.insert(QStringLiteral("SetSound"), kRefusal);
        fake.refuse.insert(QStringLiteral("SetMonitorSound"), kRefusal);
        const auto said = [&] { return timesShown(root, QStringLiteral("The sound setting for DP-1 was not changed.")); };
        app.click(screen, "Sound on this screen");
        const bool failed = waitFor([&] { return app.applier->screenSoundState() == ApplyController::Progress::Failed; }, kWaitMs) && settle(*app.window);
        const int onDp1 = said();
        const int onHdmi = choose("HDMI-A-1") ? said() : -1;
        expect(failed && onDp1 == 1 && onHdmi == 0,
               QStringLiteral("S15.486: DP-1's refusal shows under DP-1 %1, under HDMI-A-1 %2 (failed %3)").arg(onDp1).arg(onHdmi).arg(failed));

        const QString sentence = QStringLiteral("Sound was not changed for every screen.");
        everyScreenSettings(*app.window, true);
        app.click(global, "Sound on every screen");
        const bool globalFailed = waitFor([&] { return app.applier->soundState() == ApplyController::Progress::Failed; }, kWaitMs);
        const QString at = saidAt(app, "Sound on every screen", sentence);
        expect(globalFailed && at == u"1 at it, 1 in all", QStringLiteral("S15.486: every screen's refusal is said %1 (failed %2)").arg(at).arg(globalFailed));
        fake.refuse.clear();
        const auto click = [&] { app.click(global, "Sound on every screen"); };
        const QString late = saidLate(app, QStringLiteral("SetSound"), sentence, click);
        const QString lateDp1 = choose("DP-1") ? saidLate(app, QStringLiteral("SetSound"), sentence, click) : QString();
        expect(late == kSaidLate && lateDp1 == kSaidLate,
               QStringLiteral("S15.486: every screen's refusal, refused late, is said %1 with HDMI-A-1 chosen and %2 with DP-1").arg(late, lateDp1));
    }
}

void frameRateControls(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    const int dp1 = fake.outputs.value(QStringLiteral("DP-1"), -1);
    fake.frameRate = 120;
    fake.screenFrameRate.remove(dp1);
    if (!readAnew(app) || app.daemon->frameRate() != 120 || dp1 < 0) {
        testing::harnessFailure("S15.913: the stand-in's 120 never reached the window, or it has no monitor for DP-1");
        return;
    }
    QQuickItem* const screen = boxNamed(app.root(), "Frame rate");
    everyScreenSettings(*app.window, true);
    QQuickItem* const global = boxNamed(app.root(), "Frame rate");
    if (global == nullptr || screen == nullptr || global == screen) {
        expect(false, QStringLiteral("S15.913: the settings show a frame rate %1, the panel its screen's %2").arg(global != nullptr).arg(screen != nullptr));
        return;
    }

    // GOAL: S15.913 -- with no daemon the two frame-rate selectors are greyed out and show nothing, and they are usable again, showing
    //       what it has, once it is back.
    // WHY-THIS-SHAPE: read before, during and after, so a control that is always disabled fails the "before" half rather than passing.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: the daemon-state test deleted from the `enabled:` of the selector in
    //       app/qml/SettingsView.qml -> red, "S15.913: every screen's frame rate read "120 frames a second (heavier on your PC)"; with no daemon
    //       (gone 1) "";"; from that in app/qml/ScreenSettings.qml -> red, "S15.913: this screen's frame rate read "Same as all screens"; with no
    //       daemon (gone 1) "";".
    for (QQuickItem* const box : {global, screen}) {
        everyScreenSettings(*app.window, box == global);
        const QString want = box == global ? QStringLiteral("\"120 frames a second (heavier on your PC)\"") : QStringLiteral("\"Same as all screens\"");
        const QString before = valueOf(box);
        fake.stop();
        const bool gone = waitFor([&] { return app.daemon->state() == DaemonClient::State::Unavailable; }, kWaitMs) && settle(*app.window);
        const QString without = valueOf(box);
        const QString why = fake.start();
        const bool back = why.isEmpty() && waitFor([&] { return app.daemon->state() == DaemonClient::State::Ready; }, kWaitMs) && settle(*app.window);
        const QString after = valueOf(box);
        expect(before == want && gone && without == u"\"\" greyed" && back && after == want,
               QStringLiteral("S15.913: %1 frame rate read %2; with no daemon (gone %3) %4; back %5 it reads %6")
                   .arg(box == global ? QStringLiteral("every screen's") : QStringLiteral("this screen's"), before).arg(gone).arg(without).arg(back).arg(after));
    }

    // GOAL: S15.913 -- a refused frame-rate change says so with its reason, as the sound and pause refusals do: every screen's at its
    //       setting, or across the window where it is refused once the settings are closed; this screen's in the panel, under DP-1 only.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/SettingsView.qml, the row's `failure` made "" -> red, "S15.913:
    //       every screen's refusal is said 0 at it, 0 in all"; app/qml/Main.qml, the bar without frameRateMessage -> red, "S15.913: every
    //       screen's refusal, refused late, is said 0 before, 0 after"; app/qml/ScreenSettings.qml's `failures` without this one -> red,
    //       "S15.913: DP-1's refusal shows under DP-1 0"; app/daemon/apply_controller.h, screenFrameRateMessage() returning the message
    //       whatever is chosen -> red, "S15.913: DP-1's refusal shows under DP-1 1, under HDMI-A-1 1".
    {
        fake.refuse.insert(QStringLiteral("SetFrameRate"), kRefusal);
        fake.refuse.insert(QStringLiteral("SetMonitorFrameRate"), kRefusal);
        const auto said = [&] { return timesShown(app.root(), QStringLiteral("The frame rate for DP-1 was not changed.")); };
        chooseEntry(screen, 2);
        const bool failed = waitFor([&] { return app.applier->screenFrameRateState() == ApplyController::Progress::Failed; }, kWaitMs) && settle(*app.window);
        const int onDp1 = said();
        const int onHdmi = app.click(app.screen("HDMI-A-1"), "HDMI-A-1") ? said() : -1;
        expect(failed && onDp1 == 1 && onHdmi == 0,
               QStringLiteral("S15.913: DP-1's refusal shows under DP-1 %1, under HDMI-A-1 %2 (failed %3)").arg(onDp1).arg(onHdmi).arg(failed));
        const QString sentence = QStringLiteral("The frame rate was not changed for every screen.");
        everyScreenSettings(*app.window, true);
        chooseEntry(global, 0);
        const bool globalFailed = waitFor([&] { return app.applier->frameRateState() == ApplyController::Progress::Failed; }, kWaitMs);
        const QString at = saidAt(app, "Frame rate", sentence);
        expect(globalFailed && at == u"1 at it, 1 in all", QStringLiteral("S15.913: every screen's refusal is said %1 (failed %2)").arg(at).arg(globalFailed));
        fake.refuse.clear();
        const QString late = saidLate(app, QStringLiteral("SetFrameRate"), sentence, [&] { chooseEntry(global, 0); });
        expect(late == kSaidLate, QStringLiteral("S15.913: every screen's refusal, refused late, is said %1").arg(late));
    }
}

void serviceAway(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    const int dp1 = fake.outputs.value(QStringLiteral("DP-1"), -1);
    QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
    const auto shows = [&] {
        settle(*app.window);
        return QStringLiteral("Pause %1, Frame rate %2, Sound %3").arg(valueOf(boxNamed(panel, "Pause")), valueOf(boxNamed(panel, "Frame rate")), valueOf(switchNamed(panel, "Sound on this screen")));
    };
    // GOAL: S15.1271 -- while the WallpaperX service is not there, the panel's Pause, Frame rate and Sound show no value and cannot be used, and
    //       once it is back they show what it has.
    // WHY-THIS-SHAPE: DP-1 has a setting of its own for each before, and another for each after, none of them the default, so neither
    //       the last value, nor a default, nor one read too early passes. A switch has no look for a value nobody knows: none is drawn.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/ScreenSettings.qml, shownMode without its `known` test -> red, "S15.1271: with
    //       the service gone (1) the panel shows Pause "Never" greyed"; app/qml/SettingChoice.qml, displayText saying noneText whether known
    //       or not -> red, "S15.1271: with the service gone (1) the panel shows Pause "Set by a newer WallpaperX" greyed"; app/qml/FrameRateChoice.qml,
    //       displayText without its state test -> red, "S15.1271: with the service gone (1) the panel shows Pause "" greyed, Frame rate "Same as
    //       all screens" greyed"; app/qml/SwitchRow.qml, its switch always drawn -> red, "S15.1271: with the service gone (1) the panel shows Pause ""
    //       greyed, Frame rate "" greyed, Sound on greyed"; app/daemon/daemon_client.cpp not reading the status when the service comes back -> red,
    //       "S15.1271: with the service back (0)".
    fake.pause.insert(dp1, QStringLiteral("always_paused"));
    fake.screenFrameRate.insert(dp1, 15);
    fake.screenSound.insert(dp1, false);
    const bool read = readAnew(app);
    const QString before = shows();
    if (!read || before != u"Pause \"Always\", Frame rate \"15 frames a second\", Sound off") {
        expect(false, QStringLiteral("S15.1271: with DP-1's own settings read (%1) the panel shows %2").arg(read).arg(before));
        return;
    }
    fake.stop();
    const bool gone = waitFor([&] { return app.daemon->state() == DaemonClient::State::Unavailable; }, kWaitMs);
    const QString without = shows();
    expect(gone && without == u"Pause \"\" greyed, Frame rate \"\" greyed, Sound none greyed",
           QStringLiteral("S15.1271: with the service gone (%1) the panel shows %2").arg(gone).arg(without));
    fake.pause.insert(dp1, QStringLiteral("paused_while_focused"));
    fake.screenFrameRate.insert(dp1, 30);
    const QString why = fake.start();
    const bool back = why.isEmpty() && waitFor([&] { return app.daemon->state() == DaemonClient::State::Ready; }, kWaitMs);
    const QString after = shows();
    expect(back && after == u"Pause \"While a window has the focus\", Frame rate \"30 frames a second\", Sound off",
           QStringLiteral("S15.1271: with the service back (%1) the panel shows %2").arg(back).arg(after));
}

// The panel's two ways to set the wallpaper it shows, each "on" or "off" as it can be pressed or not, or "none" where it is not shown.
QString setButtons(App& app) {
    settle(*app.window);
    QString chosen = QStringLiteral("none");
    QString every = chosen;
    for (const QQuickItem* button : allInheriting(viewIn(app.root(), "WallpaperPanel"), "QQuickAbstractButton")) {
        const QString text = button->property("text").toString();
        if (!button->isVisible() || !text.startsWith(u"Set on ")) continue;
        (text == kSetOnEvery ? every : chosen) = button->isEnabled() ? QStringLiteral("on") : QStringLiteral("off");
    }
    return QStringLiteral("chosen %1, every %2").arg(chosen, every);
}

// "Set on every screen" pressed with a click; true once the daemon holds back its answers for `screens` of them.
bool pressEvery(App& app, qsizetype screens) {
    app.daemonFake->hold = {QStringLiteral("SetWallpaperWithProperties")};
    app.click(buttonNamed(app.root(), kSetOnEvery), "\"Set on every screen\"");
    return waitFor([&] { return app.daemonFake->held.size() == screens; }, kWaitMs) && settle(*app.window);
}
// The answers held back given, the last of them handled.
bool answerAll(App& app) {
    app.daemonFake->hold.clear();
    app.daemonFake->release();
    return waitFor([&] { return app.applier->applyState() != ApplyController::Progress::Working; }, kWaitMs) && readAnew(app);
}
// Then all but `connector`'s, which is refused; the stand-in keeps there what it had, as a daemon that refuses does.
bool answerAllBut(App& app, const char* connector, const FakeDaemon::Shown& had) {
    FakeDaemon& fake = *app.daemonFake;
    const int id = fake.outputs.value(QLatin1String(connector), -1);
    for (qsizetype i = 0; i < fake.held.size(); ++i) {
        if (fake.held[i].arguments().value(2).toInt() != id) continue;
        fake.screens.insert(id, had);
        fake.refuseAt(i, kRefusal.first, kRefusal.second);
        return answerAll(app);
    }
    return false;
}

void everyScreen(const QString& scratch) {
    // GOAL: S15.1350 -- the panel has "Set on every screen" with two or more screens a wallpaper can be set on, and with fewer not; a
    //       screen mirroring another is not one.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-22, each alone, reverted: the button always visible -> red, "S15.1350:
    //       with one screen the panel's Set buttons are: chosen on, every on"; severalScreens counting every monitor, selectable or not ->
    //       red, "S15.1350: with one and its mirror the panel's Set buttons are: chosen on, every on".
    // COVERAGE-ASSERT: all three layouts were graded.
    struct Layout {
        const char* what;
        QList<Screen> screens;
        const char* want;
    };
    const Layout layouts[] = {
        {"one screen", {{"DP-1", 1, 0, 0, 1920, 1080, {}, 1, "Studio"}}, "chosen on, every none"},
        {"one and its mirror", {{"DP-1", 1, 0, 0, 1920, 1080, {}, 1, "Studio"}, {"DP-2", 2, 0, 0, 1920, 1080, qlonglong(1), 2, "Dell"}}, "chosen on, every none"},
        {"two screens", twoScreens(), "chosen on, every on"},
    };
    int graded = 0;
    for (const Layout& layout : layouts) {
        App app(scratch + QStringLiteral("/every-%1").arg(graded), {.screens = layout.screens, .wallpapers = someWallpapers()});
        if (!app.ok()) return;
        app.click(app.tile("river"), "River");
        const QString buttons = setButtons(app);
        expect(buttons == QLatin1String(layout.want), QStringLiteral("S15.1350: with %1 the panel's Set buttons are: %2").arg(QLatin1String(layout.what), buttons));
        ++graded;
    }
    expect(graded == 3, QStringLiteral("S15.1350: %1 of 3 layouts were graded").arg(graded));

    App app(scratch + QStringLiteral("/every"),
            {.screens = twoScreens(), .wallpapers = someWallpapers(),
             .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}, {QStringLiteral("DP-2"), QStringLiteral("night")}}});
    if (!app.ok()) return;
    FakeDaemon& fake = *app.daemonFake;
    // What the daemon holds for each screen: the wallpaper and its Position.
    const auto holds = [&] {
        QStringList out;
        for (const int id : {0, 1}) {
            const FakeDaemon::Shown shown = fake.screens.value(id);
            out.append(shown.path.section(u'/', -3, -3) + u' ' + shown.properties.value(QString::fromLatin1(kPositionKey)).toString());
        }
        return out.join(u", ");
    };
    // GOAL: S15.1351 -- "Set on every screen" sets the opened wallpaper, with the settings the panel shows, on every one of them, once each.
    //       The panel then says so and is on "Showing now".
    // WHY-THIS-SHAPE: Position is changed first, and to a value that is no default, so a Set with the wallpaper's defaults is seen; what
    //       counts is what the daemon holds afterwards, not the panel's sentence.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/WallpaperPanel.qml, its onClicked calling apply() -> red,
    //       "S15.1351: ... the daemon was sent [river on 0] and holds [river stretch, night ]"; app/daemon/apply_controller.cpp, applyTo()
    //       sending the wallpaper's defaults (re-run 2026-12-26, T78b) -> red, "and holds [river stretch, river cover]".
    // GOAL: S15.1352 -- it cannot be pressed while a Set runs, nor once every screen shows the wallpaper with these settings; one screen's
    //       settings changed, it can be again.
    // WHY-THIS-SHAPE: the daemon's answers are held, so "while a Set runs" is a state and not a moment. Off is read with the other button
    //       on, and on again after it, so a button that is always off, or a panel with both off, does not pass.
    // CONTROL: app/daemon/apply_controller.cpp, control_batch.sh 2026-12-22, each alone, reverted: canApplyToEveryScreen() without its Working
    //       test -> red, "while it runs (held 1): chosen off, every on"; without holdsOpen() -> red, "after it: chosen on, every on"; holdsOpen()
    //       not comparing the settings (re-run 2026-12-26, T78b) -> red, "S15.1352: Position changed on Dell alone ... the buttons are: chosen on, every off".
    app.click(app.tile("river"), "River");
    app.click(buttonNamed(app.root(), QStringLiteral("Stretch")), "Stretch");
    const QString before = setButtons(app);
    const qsizetype from = fake.calls.size();
    const bool held = pressEvery(app, 2);
    const QString during = setButtons(app);
    const bool ended = answerAll(app);
    QStringList sent = app.sentSince(from).split(QStringLiteral(", "));
    sent.sort();
    const QString after = setButtons(app);
    const QString says = app.panelSays();
    const int said = timesShown(app.root(), QStringLiteral("River is on every screen."));
    expect(held && ended && sent.join(u", ") == u"river on 0, river on 1" && holds() == u"river stretch, river stretch" && said == 1 &&
               says == u"Showing now|River|Set on Studio again|On Studio",
           QStringLiteral("S15.1351: River set with Position on Stretch, the daemon was sent [%1] and holds [%2]; the panel says [%3], and that it is on every screen %4 time(s)")
               .arg(sent.join(u", "), holds(), says).arg(said));
    expect(before == u"chosen on, every on" && held && during == u"chosen off, every off" && after == u"chosen on, every off",
           QStringLiteral("S15.1352: before the Set the buttons are: %1; while it runs (held %2): %3; after it: %4").arg(before).arg(held).arg(during, after));
    app.click(app.screen("DP-2"), "Dell");
    app.click(buttonNamed(app.root(), QStringLiteral("Fit")), "Fit");
    const bool changed = waitFor([&] { return holds() == u"river stretch, river fit"; }, kWaitMs) && readAnew(app);
    const QString differs = setButtons(app);
    expect(changed && differs == u"chosen on, every on",
           QStringLiteral("S15.1352: Position changed on Dell alone (the daemon holds [%1]), the buttons are: %2").arg(holds(), differs));

    // GOAL: S15.1352 -- after a Set that left the desktops themselves not switched to WallpaperX it stays on, though every screen has the
    //       wallpaper; pressed again, with the desktops switched, it is off.
    // WHY-THIS-SHAPE: the daemon holds the wallpaper with these settings on both, checked, so nothing but the desktops keeps it on.
    // CONTROL: app/daemon/apply_controller.cpp, control_batch.sh 2026-12-22, each alone, reverted: `m_notSwitched.insert(connector);` deleted
    //       -> red, "S15.1352: no desktop switched ... the buttons are: chosen on, every off"; `m_notSwitched.remove(connector);` deleted -> red,
    //       "pressed again and switched: chosen on, every on".
    app.shellFake->state.widgetsLocked = true;
    const bool pressed = pressEvery(app, 2) && answerAll(app);
    const QString locked = setButtons(app);
    const int why = timesShown(app.root(), QStringLiteral("but the desktop there was not switched to WallpaperX."));
    const QString held2 = holds();
    app.shellFake->state.widgetsLocked = false;
    const bool again = pressEvery(app, 2) && answerAll(app);
    const QString unlocked = setButtons(app);
    expect(pressed && held2 == u"river fit, river fit" && locked == u"chosen on, every on" && why == 1 && again && unlocked == u"chosen on, every off",
           QStringLiteral("S15.1352: no desktop switched (said %1 time(s), the daemon holds [%2]), the buttons are: %3; pressed again and switched: %4")
               .arg(why).arg(held2, locked, unlocked));
}

void everyScreenRefused(const QString& scratch) {
    QList<Screen> screens = twoScreens();
    screens.append({"DP-3", 3, 3840, 0, 1920, 1080, {}, 3, "Beamer"});
    App app(scratch + QStringLiteral("/every-refused"),
            {.screens = screens, .wallpapers = someWallpapers(),
             .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}, {QStringLiteral("DP-2"), QStringLiteral("night")}}});
    if (!app.ok()) return;
    const FakeDaemon::Shown night = app.daemonFake->screens.value(1);
    // The panel's sentence on a refusal, as often as it is shown: the screen and the reason, no other screen named.
    const auto refusals = [&](const QString& title) {
        settle(*app.window);
        return int(std::ranges::count_if(textsUnder(app.root()), [&](const QString& text) {
            return text.startsWith(title + QStringLiteral(" was not applied to Dell. ")) && text.endsWith(kRefusal.second);
        }));
    };
    // GOAL: S15.1353 -- a screen that refuses is named with its reason, once, and keeps none of the others from being set.
    // GOAL: S15.1354 -- the wallpaper opened for the chosen screen, which refused it, stays open there across a look at another screen that
    //       took it, after the Set or while it runs. On that other screen the panel says "Showing now".
    // WHY-THIS-SHAPE: the refusing screen is the chosen one and the others take the wallpaper, so a panel that counts any screen's yes as
    //       this one's closes it; the one looked at answers last, whose yes such a panel would keep. The daemon's answers are held, so
    //       the look falls inside the Set for certain.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/daemon/apply_controller.cpp, the refusing screen named by its connector,
    //       or its reason left out -> red, "S15.1353: refused by Dell alone, the panel names it with the reason 0 time(s)"; applyTo() stopping
    //       after the first screen -> red, "and the others have [river ]"; app/qml/Main.qml, onWallpaperSet taking any screen's yes, with
    //       onChosenScreenChanged deleted -> red, "S15.1354: refused by Dell, Beamer looked at after the Set: ... [Showing now|Night|Set on Dell
    //       again|On Dell] back on Dell"; onWallpaperSet asking for the screen chosen now, not at the press -> red, the same "while it runs";
    //       the panel's `opened` made `window.openedPath !== ""` -> red, "[River|Set on Beamer again|On Beamer] on Beamer".
    // COVERAGE-ASSERT: both looks were graded.
    struct Look {
        const char* what;
        const char* folder;
        QString title;
        bool during;
    };
    const Look looks[] = {{"after the Set", "river", QStringLiteral("River"), false}, {"while it runs", "ocean", QStringLiteral("Ocean Waves"), true}};
    int graded = 0;
    for (const Look& look : looks) {
        app.click(app.screen("DP-2"), "Dell");
        app.click(app.tile(look.folder), look.folder);
        const QString opened = app.panelSays();
        const bool held = pressEvery(app, 3);
        if (look.during) app.click(app.screen("DP-3"), "Beamer");
        const bool ended = answerAllBut(app, "DP-2", night);
        if (!look.during) {
            const int said = refusals(look.title);
            const QString others = app.daemonFake->screens.value(0).path.section(u'/', -3, -3) + u' ' + app.daemonFake->screens.value(2).path.section(u'/', -3, -3);
            expect(held && ended && said == 1 && others == u"river river",
                   QStringLiteral("S15.1353: refused by Dell alone, the panel names it with the reason %1 time(s) and the others have [%2]").arg(said).arg(others));
            app.click(app.screen("DP-3"), "Beamer");
        }
        const QString there = app.panelSays();
        app.click(app.screen("DP-2"), "Dell");
        const QString back = app.panelSays();
        const int still = refusals(look.title);
        expect(held && ended && opened == look.title + u"|Set on Dell|On Dell" && there == u"Showing now|" + look.title + u"|Set on Beamer again|On Beamer" &&
                   back == opened && still == 1,
               QStringLiteral("S15.1354: refused by Dell, Beamer looked at %1: the panel says [%2] before, [%3] on Beamer and [%4] back on Dell, with the refusal %5 time(s)")
                   .arg(QLatin1String(look.what), opened, there, back).arg(still));
        ++graded;
    }
    expect(graded == 2, QStringLiteral("S15.1354: %1 of 2 looks were graded").arg(graded));

    // GOAL: S15.1353 -- it can be pressed and says the same with no screen chosen, beside what "Set on a screen" waits for.
    // WHY-THIS-SHAPE: the screen the user chose is unplugged, the way the app comes to have none chosen while there are others.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/WallpaperPanel.qml, the outcome shown only while nothing blocks the
    //       chosen screen's Set, or app/daemon/apply_controller.cpp's applyMessage() without `m_applyOutputs.size() > 1` -> red, "S15.1353: with
    //       no screen chosen ... the panel names it with the reason 0 time(s)".
    app.click(app.screen("DP-3"), "Beamer");
    app.fake->config = layoutOf(twoScreens());
    app.client->refresh();
    if (!waitFor([&] { return app.client->monitors().size() == 2 && app.client->selectedOutput().isEmpty(); }, kWaitMs)) {
        testing::harnessFailure("S15.1353: Beamer unplugged, a screen is still chosen, so the case cannot start");
        return;
    }
    app.click(app.tile("river"), "River");
    const QString buttons = setButtons(app);
    const bool ended = pressEvery(app, 2) && answerAllBut(app, "DP-2", night);
    const int choose = timesShown(app.root(), QStringLiteral("Choose a screen at the top to set it on."));
    const int said = refusals(QStringLiteral("River"));
    expect(buttons == u"chosen off, every on" && ended && choose == 1 && said == 1,
           QStringLiteral("S15.1353: with no screen chosen the buttons are: %1; refused by Dell alone (ended %2), the panel names it with the reason %3 time(s) and says to choose a screen %4")
               .arg(buttons).arg(ended).arg(said).arg(choose));
}

void lookDuringSet(const QString& scratch) {
    App app(scratch + QStringLiteral("/look-during-set"),
            {.screens = twoScreens(), .wallpapers = someWallpapers(),
             .showing = {{QStringLiteral("DP-1"), QStringLiteral("ocean")}, {QStringLiteral("DP-2"), QStringLiteral("night")}}});
    if (!app.ok()) return;
    // GOAL: S15.1355 -- a wallpaper set on the chosen screen is under "Showing now" there once the service says so, also where the user
    //       looked at another screen before that. For that other screen it stays open, as the user may want it there too.
    // WHY-THIS-SHAPE: the service's status after the Set is held back, so the look falls before it for certain; it comes with the user back
    //       on the screen, or still on the other, which end in the same panels by different ways. The Set's own answer is held first: it
    //       reads the status before it sends, and would never be sent.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: the panel's `opened` made `window.openedPath !== ""` ->
    //       red, "then [River|Set on Studio again|On Studio] on Studio"; onChosenScreenChanged deleted -> red, "and [Showing now|Night|Set on
    //       Dell again|On Dell] on Dell".
    // GOAL: S15.250 -- that it was set is said on that screen only, the wallpaper staying open while another is chosen.
    // WHY-THIS-SHAPE: scopedMessages' wallpaper is the screen's own and goes with it, so what it sees there comes of the wallpaper changing.
    // CONTROL: app/daemon/apply_controller.cpp, `emit applyChanged();` deleted from the KScreen selectionChanged handler (control_batch.sh 2026-12-22,
    //       reverted) -> red, "S15.250: River set on Studio, the panel says so there 1 time(s) and 1 on Dell".
    // COVERAGE-ASSERT: both ways were graded.
    struct Way {
        const char* what;
        const char* folder;
        QString title;
        bool backFirst;
    };
    const Way ways[] = {{"back before the status", "river", QStringLiteral("River"), true}, {"back after it", "ocean", QStringLiteral("Ocean Waves"), false}};
    int graded = 0;
    for (const Way& way : ways) {
        FakeDaemon& fake = *app.daemonFake;
        app.click(app.screen("DP-1"), "Studio");
        app.click(app.tile(way.folder), way.folder);
        fake.hold = {QStringLiteral("SetWallpaperWithProperties")};
        app.click(buttonNamed(app.root(), QStringLiteral("Set on Studio")), "\"Set on Studio\"");
        const bool sent = waitFor([&] { return fake.held.size() == 1; }, kWaitMs);
        fake.hold = {QStringLiteral("GetStatus")};
        fake.release();
        const bool held = sent && waitFor([&] { return app.applier->applyState() == ApplyController::Progress::Done && !fake.held.isEmpty(); }, kWaitMs);
        app.click(app.screen("DP-2"), "Dell");
        if (way.backFirst) app.click(app.screen("DP-1"), "Studio");
        const QString unread = app.panelSays();
        fake.hold.clear();
        fake.release();
        const bool read = readAnew(app);
        if (!way.backFirst) app.click(app.screen("DP-1"), "Studio");
        const auto said = [&] { return timesShown(app.root(), way.title + QStringLiteral(" is on Studio.")); };
        const QString there = app.panelSays();
        const int saidThere = said();
        app.click(app.screen("DP-2"), "Dell");
        const QString other = app.panelSays();
        const int saidOther = said();
        expect(saidThere == 1 && saidOther == 0,
               QStringLiteral("S15.250: %1 set on Studio, the panel says so there %2 time(s) and %3 on Dell").arg(way.title).arg(saidThere).arg(saidOther));
        const QString wantUnread = way.title + (way.backFirst ? u"|Set on Studio|On Studio" : u"|Set on Dell|On Dell");
        expect(held && read && unread == wantUnread && there == u"Showing now|" + way.title + u"|Set on Studio again|On Studio" && other == way.title + u"|Set on Dell|On Dell",
               QStringLiteral("S15.1355: %1 set on Studio and Dell looked at, %2: the panel says [%3] before the status (held %4), then [%5] on Studio and [%6] on Dell")
                   .arg(way.title, QLatin1String(way.what), unread).arg(held).arg(there, other));
        ++graded;
    }
    expect(graded == 2, QStringLiteral("S15.1355: %1 of 2 ways were graded").arg(graded));
}

// The window's bar about the WallpaperX service, and the timer it waits on.
struct ServiceBar {
    QQuickItem* bar = nullptr;
    QObject* patience = nullptr;

    bool found() const { return bar != nullptr && patience != nullptr; }
    bool waiting() const { return patience->property("running").toBool(); }
    // What it says; empty while it is not shown.
    QString text() const { return bar->isVisible() ? bar->property("text").toString() : QString(); }
    // The rest of its wait over at once: a new interval starts a running QML Timer's wait anew. Nothing where it waits for nothing.
    bool lapse() const {
        const QVariant whole = patience->property("interval");
        patience->setProperty("interval", 1);
        const bool came = waitFor([&] { return !waiting(); }, kWaitMs);
        patience->setProperty("interval", whole);
        return came;
    }
    // Never over by itself, for a phase about the time before it is.
    void holdOff() const { patience->setProperty("interval", 600000); }
};
ServiceBar serviceBarOf(const App& app) {
    for (QObject* timer : app.window->findChildren<QObject*>()) {
        if (!timer->inherits("QQmlTimer")) continue;
        for (QObject* up = timer->parent(); up != nullptr; up = up->parent()) {
            auto* const item = qobject_cast<QQuickItem*>(up);
            if (item != nullptr && isView(item, "MessageBar")) return {item, timer};
        }
    }
    testing::harnessFailure("the window's bar about the service, a MessageBar with a Timer in it, could not be found");
    return {};
}

const QString kNotRunning = QStringLiteral("The WallpaperX service (wallpaperx-daemon) is not running.");
const QString kNoAnswer = QStringLiteral("The WallpaperX service did not answer.");
const auto kNoReply = QPair{QStringLiteral("org.freedesktop.DBus.Error.NoReply"), QStringLiteral("no reply")};

// How often each of the three places that can say `reason` does.
QString placesSaying(App& app, const ServiceBar& service, const QString& reason) {
    settle(*app.window);
    return QStringLiteral("bar %1, panel %2, Settings %3").arg(service.text().count(reason))
        .arg(timesShown(viewIn(app.root(), "WallpaperPanel"), reason)).arg(timesShown(viewIn(app.root(), "SettingsView"), reason));
}
bool daemonBecomes(App& app, DaemonClient::State state) {
    return waitFor([&] { return app.daemon->state() == state; }, kWaitMs) && settle(*app.window);
}
// The service back on the bus and answering nothing: its status is being waited for.
bool startHung(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    fake.hold.clear();
    fake.release();
    fake.hold = {QStringLiteral("GetStatus")};
    return fake.start().isEmpty() && waitFor([&] { return !fake.held.isEmpty(); }, kWaitMs) && daemonBecomes(app, DaemonClient::State::Loading);
}

void serviceBar(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    const ServiceBar service = serviceBarOf(app);
    if (!service.found()) return;
    // GOAL: S15.1380 -- the bar about the service waits 5 seconds: a service gone and back before that never brings it. Until it comes the
    //       panel says the reason, once, and the settings instead while they are open.
    // WHY-THIS-SHAPE: the 5 seconds are read off the bar's timer, not waited out; back in time is then that nothing is waited for any more,
    //       which no later moment can undo. Looking for the bar after a real 3 s would show the same and cost them.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/Main.qml, `patience.stop()` deleted -> red, "in time, the bar still
    //       waits 1"; the timer's 5000 made 3000 -> red, "the bar waits 3000 ms"; the bar's text given without waiting -> red, "not running is said
    //       by bar 1, panel 1"; app/qml/WallpaperPanel.qml, the note where there is no Set button emptied -> red, "bar 0, panel 0, Settings 0";
    //       app/qml/SettingsView.qml, the reason taken out -> red, "and with the settings open by bar 0, panel 0, Settings 0".
    const int whole = service.patience->property("interval").toInt();
    fake.stop();
    const bool gone = daemonBecomes(app, DaemonClient::State::Unavailable);
    const QString first = placesSaying(app, service, kNotRunning);
    const bool waits = service.waiting();
    everyScreenSettings(*app.window, true);
    const QString inSettings = placesSaying(app, service, kNotRunning);
    everyScreenSettings(*app.window, false);
    const bool back = fake.start().isEmpty() && daemonBecomes(app, DaemonClient::State::Ready);
    const QString after = placesSaying(app, service, kNotRunning);
    expect(whole == 5000 && gone && waits && first == u"bar 0, panel 1, Settings 0" && inSettings == u"bar 0, panel 0, Settings 1",
           QStringLiteral("S15.1380: the service gone (%1), the bar waits %2 ms (waiting %3); not running is said by %4, and with the settings open by %5")
               .arg(gone).arg(whole).arg(waits).arg(first, inSettings));
    expect(back && !service.waiting() && after == u"bar 0, panel 0, Settings 0" && service.text().isEmpty(),
           QStringLiteral("S15.1380: the service back (%1) in time, the bar still waits %2, says [%3], and not running is said by %4")
               .arg(back).arg(service.waiting()).arg(service.text(), after));

    // GOAL: S15.1381 -- restarts and re-reads before the bar has come do not put it off, and once it has come they do not take it away: it
    //       says what is wrong then, alone, until the status is read.
    // WHY-THIS-SHAPE: every change the timer and the bar make is counted, so one stopped and started again within a step, which ends in
    //       the same picture, is seen.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: `patience.start()` made `restart()` -> red, "its wait
    //       started or stopped 9 time(s)"; follow() ending the wait at any state but Unavailable -> red, "5 time(s)"; the bar empty while the status
    //       is awaited -> red, "the bar came or went 5 time(s)"; `serviceSaid` not given to the panel -> red, "said by bar 1, panel 1"; not given to
    //       the settings -> red, "with the settings open by bar 1, panel 0, Settings 1".
    QSignalSpy timed(service.patience, SIGNAL(runningChanged()));
    fake.stop();
    bool reached = daemonBecomes(app, DaemonClient::State::Unavailable);
    for (int i = 0; i < 2; ++i) {
        reached = reached && startHung(app);
        fake.stop();
        reached = reached && daemonBecomes(app, DaemonClient::State::Unavailable);
    }
    expect(reached && service.waiting() && timed.size() == 1 && service.text().isEmpty(),
           QStringLiteral("S15.1381: two restarts later (reached %1) the bar waits %2, its wait started or stopped %3 time(s), and it says [%4]")
               .arg(reached).arg(service.waiting()).arg(timed.size()).arg(service.text()));
    QSignalSpy shown(service.bar, SIGNAL(visibleChanged()));
    const bool lapsed = service.lapse();
    const QString late = placesSaying(app, service, kNotRunning);
    everyScreenSettings(*app.window, true);
    const QString lateSettings = placesSaying(app, service, kNotRunning);
    everyScreenSettings(*app.window, false);
    const bool tryAway = buttonNamed(service.bar, QStringLiteral("Try again")) != nullptr;
    expect(lapsed && late == u"bar 1, panel 0, Settings 0" && lateSettings == late && !tryAway,
           QStringLiteral("S15.1381: the wait over (%1), not running is said by %2, and with the settings open by %3; \"Try again\" %4")
               .arg(lapsed).arg(late, lateSettings).arg(tryAway));
    const bool hung = startHung(app);
    const QString waitingSays = service.text();
    fake.stop();
    const bool goneAgain = daemonBecomes(app, DaemonClient::State::Unavailable);
    const QString goneSays = placesSaying(app, service, kNotRunning);
    const bool hungAgain = startHung(app);
    fake.refuseAt(0, kNoReply.first, kNoReply.second);
    const bool silent = daemonBecomes(app, DaemonClient::State::Unavailable);
    const QString silentSays = placesSaying(app, service, kNoAnswer);
    expect(hung && goneAgain && hungAgain && silent && shown.size() == 1 && waitingSays == u"Waiting for the WallpaperX service to answer…" &&
               goneSays == u"bar 1, panel 0, Settings 0" && silentSays == goneSays,
           QStringLiteral("S15.1381: through a restart (%1), its end (%2) and one that answers nothing (%3, %4) the bar came or went %5 time(s); it said [%6], "
                          "then not running by %7, no answer by %8")
               .arg(hung).arg(goneAgain).arg(hungAgain).arg(silent).arg(shown.size()).arg(waitingSays, goneSays, silentSays));

    // GOAL: S15.1382 -- a click on the bar's "Try again" asks the service for its status, once; it cannot be pressed while that is awaited,
    //       and the bar goes once it is read.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-22, each alone, reverted: the button's onClicked made `{}` -> red, "asked 0
    //       time(s)"; its `enabled` deleted -> red, "can be pressed meanwhile 1".
    const auto asked = [&] { return fake.named(QStringLiteral("GetStatus")).size(); };
    const qsizetype before = asked();
    app.click(buttonNamed(service.bar, QStringLiteral("Try again")), "\"Try again\"");
    const bool asks = waitFor([&] { return asked() > before && !fake.held.isEmpty(); }, kWaitMs) && settle(*app.window);
    const QQuickItem* const again = buttonNamed(service.bar, QStringLiteral("Try again"));
    const bool pressable = again != nullptr && again->isEnabled();
    const QString asking = service.text();
    const qsizetype times = asked() - before;
    fake.hold.clear();
    fake.release();
    const bool read = daemonBecomes(app, DaemonClient::State::Ready);
    expect(asks && times == 1 && !pressable && asking == waitingSays && read && service.text().isEmpty() && !service.waiting(),
           QStringLiteral("S15.1382: \"Try again\" asked %1 time(s), can be pressed meanwhile %2, the bar saying [%3]; the status read (%4), it says [%5]")
               .arg(times).arg(pressable).arg(asking).arg(read).arg(service.text()));
}

void serviceHungFromStart(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    const ServiceBar service = serviceBarOf(app);
    if (!service.found()) return;
    // GOAL: S15.1383 -- a service that answers nothing from the app's start brings the bar too, after the same 5 seconds.
    // WHY-THIS-SHAPE: the status has been awaited since before the window was, so nothing changes that the bar could go by; a phase that
    //       starts with a service read, as every other does, cannot see that.
    // CONTROL: app/qml/Main.qml, the bar's Component.onCompleted deleted (control_batch.sh 2026-12-22, reverted) -> red, "the bar waits 5 s
    //       for it 0, then (1) says []".
    const bool loading = app.daemon->state() == DaemonClient::State::Loading;
    const bool waits = service.waiting() && service.patience->property("interval").toInt() == 5000 && service.text().isEmpty();
    const bool lapsed = service.lapse() && settle(*app.window);
    const QString says = service.text();
    fake.hold.clear();
    fake.release();
    const bool read = daemonBecomes(app, DaemonClient::State::Ready);
    expect(loading && waits && lapsed && says == u"Waiting for the WallpaperX service to answer…" && read && service.text().isEmpty(),
           QStringLiteral("S15.1383: a service hung from the start (awaited %1): the bar waits 5 s for it %2, then (%3) says [%4], and once it is read (%5) [%6]")
               .arg(loading).arg(waits).arg(lapsed).arg(says).arg(read).arg(service.text()));
}

void ownReasonBesideService(App& app) {
    const ServiceBar service = serviceBarOf(app);
    if (!service.found()) return;
    // GOAL: S15.1384 -- why a wallpaper itself cannot be set is said while the service is away too: beside the service's reason in the
    //       panel, and alone there once the bar says that.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/WallpaperPanel.qml, the wallpaper's note empty while the service's
    //       has text, or app/daemon/apply_controller.cpp, wallpaperBlock() asking isAway() first -> red, "the wallpaper's own reason is said by bar
    //       0, panel 0, Settings 0".
    const QString own = QStringLiteral("WallpaperX cannot draw shader wallpapers yet, so this one cannot be applied.");
    app.click(app.tile("glow"), "the shader wallpaper");
    app.daemonFake->stop();
    const bool gone = daemonBecomes(app, DaemonClient::State::Unavailable);
    const QString ownFirst = placesSaying(app, service, own);
    const QString first = placesSaying(app, service, kNotRunning);
    const bool lapsed = service.lapse();
    const QString ownLate = placesSaying(app, service, own);
    const QString late = placesSaying(app, service, kNotRunning);
    expect(gone && ownFirst == u"bar 0, panel 1, Settings 0" && first == ownFirst && lapsed && ownLate == ownFirst && late == u"bar 1, panel 0, Settings 0",
           QStringLiteral("S15.1384: the service gone (%1), the wallpaper's own reason is said by %2, the service's by %3; with the bar there (%4) by %5 and %6")
               .arg(gone).arg(ownFirst, first).arg(lapsed).arg(ownLate, late));
}

void setWithoutService(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    const ServiceBar service = serviceBarOf(app);
    if (!service.found()) return;
    service.holdOff();
    // GOAL: S15.1356 -- while the WallpaperX service is not running neither Set button can be pressed and the panel says why, once. Once it
    //       is back, both can be pressed.
    // GOAL: S15.1385 -- that a Set failed stays in the panel while the service is away and once it is back, for its own wallpaper alone; that
    //       one worked is not said while the service, which knows, is away.
    // WHY-THIS-SHAPE: each earlier outcome is seen in the panel before the service goes. After one that worked, the panel shows nothing
    //       while the service is away, so the wallpaper is opened again: the outcome is that one's. The reason is counted over the window.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/daemon/apply_controller.cpp, wallpaperBlock() without isAway() -> red,
    //       "The service gone (1): chosen on, every on"; statusChanged not connected to blockedReasonChanged -> red, "chosen on, every off"; not to
    //       everyScreenChanged -> red, "chosen off, every on"; app/qml/WallpaperPanel.qml, the service's note under the Set buttons emptied -> red,
    //       "the reason 0"; the note above it saying the service's reason too -> red, "the reason 2".
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/WallpaperPanel.qml, the outcome hidden while the service is away ->
    //       red, "The service gone (1): chosen off, every off; the reason 1, the outcome 0"; shown whatever it is -> red, after the Set that worked,
    //       "the reason 1, the outcome 1"; app/daemon/apply_controller.cpp, applyMessage() giving a failure for any wallpaper -> red, "River was not
    //       is said 1 time(s), and 1 with the service back"; the outcome dropped on serviceStarted -> red, "River opened again: chosen on, every on;
    //       the reason 0, the outcome 0".
    // COVERAGE-ASSERT: both outcomes were graded.
    int graded = 0;
    for (const bool works : {false, true}) {
        const QString outcome = works ? QStringLiteral("River is on DP-1.") : QStringLiteral("River was not applied to DP-1.");
        const auto outcomes = [&] {
            settle(*app.window);
            return timesShown(app.root(), outcome);
        };
        const auto now = [&] {
            const QString buttons = setButtons(app);
            return QStringLiteral("%1; the reason %2, the outcome %3").arg(buttons).arg(timesShown(app.root(), kNotRunning)).arg(outcomes());
        };
        app.click(app.tile("river"), "River");
        if (!works) fake.refuse.insert(QStringLiteral("SetWallpaperWithProperties"), kRefusal);
        app.click(buttonNamed(app.root(), QStringLiteral("Set on DP-1")), "\"Set on DP-1\"");
        const auto wanted = works ? ApplyController::Progress::Done : ApplyController::Progress::Failed;
        const bool ended = waitFor([&] { return app.applier->applyState() == wanted; }, kWaitMs) && readAnew(app);
        fake.refuse.clear();
        const QString before = now();
        fake.stop();
        const bool gone = daemonBecomes(app, DaemonClient::State::Unavailable);
        if (works) app.click(app.tile("river"), "River");
        const QString without = now();
        app.click(app.tile("ocean"), "Ocean Waves");
        const int otherAway = outcomes();
        const bool back = fake.start().isEmpty() && daemonBecomes(app, DaemonClient::State::Ready);
        const int otherBack = outcomes();
        app.click(app.tile("river"), "River");
        const QString after = now();
        const auto want = [](const char* buttons, int reason, int said) {
            return QStringLiteral("%1; the reason %2, the outcome %3").arg(QLatin1String(buttons)).arg(reason).arg(said);
        };
        expect(ended && before == want("chosen on, every on", 0, 1) && gone && without == want("chosen off, every off", 1, works ? 0 : 1) && back &&
                   after.startsWith(u"chosen on, every on; the reason 0"),
               QStringLiteral("S15.1356: after a Set that %1 (ended %2): %3. The service gone (%4): %5. Back (%6): %7")
                   .arg(works ? QStringLiteral("worked") : QStringLiteral("failed")).arg(ended).arg(before).arg(gone).arg(without).arg(back).arg(after));
        expect(otherAway == 0 && otherBack == 0 && (works || after.endsWith(u"the outcome 1")),
               QStringLiteral("S15.1385: with Ocean Waves opened, that River %1 is said %2 time(s), and %3 with the service back; River opened again: %4")
                   .arg(works ? QStringLiteral("was set") : QStringLiteral("was not")).arg(otherAway).arg(otherBack).arg(after));
        ++graded;
    }
    expect(graded == 2, QStringLiteral("S15.1356: %1 of 2 outcomes were graded").arg(graded));

    // GOAL: S15.1386 -- a Set the service did not answer ends with that reason, and the panel then says it once, not again about the service.
    // CONTROL: app/qml/WallpaperPanel.qml, serviceProblem without its test of the panel's own failures (control_batch.sh 2026-12-22, reverted)
    //       -> red, "the reason is said by bar 0, panel 2".
    fake.refuse = {{QStringLiteral("GetStatus"), kNoReply}};
    app.click(app.tile("night"), "Night");
    app.click(buttonNamed(app.root(), QStringLiteral("Set on DP-1")), "\"Set on DP-1\"");
    const bool failed = waitFor([&] { return app.applier->applyState() == ApplyController::Progress::Failed; }, kWaitMs) &&
                        daemonBecomes(app, DaemonClient::State::Unavailable);
    const int sentence = timesShown(app.root(), QStringLiteral("Night was not applied to DP-1. ") + kNoAnswer);
    const QString places = placesSaying(app, service, kNoAnswer);
    expect(failed && sentence == 1 && places == u"bar 0, panel 1, Settings 0",
           QStringLiteral("S15.1386: a Set not answered (failed %1) says so with the reason %2 time(s); the reason is said by %3").arg(failed).arg(sentence).arg(places));
}

void pausedSwitch(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
    // What the panel's switch shows, and which screens the daemon holds paused.
    const auto now = [&] {
        settle(*app.window);
        const auto held = [&](const char* connector) {
            return fake.screens.value(fake.outputs.value(QString::fromLatin1(connector), -1)).properties.value(QStringLiteral("paused")).toBool() ? u"paused" : u"playing";
        };
        return QStringLiteral("%1 with DP-1 %2 and HDMI-A-1 %3").arg(valueOf(switchNamed(panel, "Paused")), held("DP-1"), held("HDMI-A-1"));
    };
    const auto press = [&] {
        const qsizetype sent = fake.named(QStringLiteral("SetWallpaperProperties")).size();
        app.click(switchNamed(panel, "Paused"), "Paused");
        return waitFor([&] { return fake.named(QStringLiteral("SetWallpaperProperties")).size() > sent; }, kWaitMs) && readAnew(app) ? now() : QStringLiteral("nothing sent, ") + now();
    };
    const auto choose = [&](const char* connector) {
        app.click(app.screen(connector), connector);
        return readAnew(app) ? now() : QStringLiteral("(not read)");
    };
    // GOAL: S15.1272 -- the panel's "Paused" pauses the wallpaper on the chosen screen and plays it again, and no other screen's; choosing
    //       another screen it shows how that one stands.
    // WHY-THIS-SHAPE: both screens show the same wallpaper, so a switch kept per wallpaper instead of per screen is seen. Each screen is
    //       paused and looked at with the other in the other state, and what is paused is read from the daemon.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/WallpaperPanel.qml, the switch's onToggled made `{}` -> red, "S15.1272: Paused on
    //       DP-1: nothing sent, on with"; its `checked` made `false`, or linkSelected() in app/daemon/apply_controller.cpp
    //       keeping its link whatever screen is chosen -> red, "S15.1272: HDMI-A-1 chosen: on with DP-1 paused and HDMI-A-1 playing"; app/daemon/daemon_client.cpp, setProperties() sending to monitor 0 -> red, "S15.1272: Paused there too: on with
    //       DP-1 paused and HDMI-A-1 playing".
    // COVERAGE-ASSERT: every step is compared, and the calls the whole of it made are the three presses'.
    const qsizetype from = fake.calls.size();
    const std::pair<const char*, const char*> steps[] = {
        {"at the start", "off with DP-1 playing and HDMI-A-1 playing"},
        {"Paused on DP-1", "on with DP-1 paused and HDMI-A-1 playing"},
        {"HDMI-A-1 chosen", "off with DP-1 paused and HDMI-A-1 playing"},
        {"Paused there too", "on with DP-1 paused and HDMI-A-1 paused"},
        {"DP-1 chosen", "on with DP-1 paused and HDMI-A-1 paused"},
        {"played on DP-1", "off with DP-1 playing and HDMI-A-1 paused"},
        {"HDMI-A-1 chosen again", "on with DP-1 playing and HDMI-A-1 paused"},
    };
    const QStringList got{now(), press(), choose("HDMI-A-1"), press(), choose("DP-1"), press(), choose("HDMI-A-1")};
    for (qsizetype i = 0; i < got.size(); ++i) {
        expect(got[i] == QLatin1String(steps[i].second), QStringLiteral("S15.1272: %1: %2").arg(QLatin1String(steps[i].first), got[i]));
    }
    const QString sent = app.sentSince(from);
    expect(got.size() == std::ssize(steps) && sent == u"SetWallpaperProperties, SetWallpaperProperties, SetWallpaperProperties",
           QStringLiteral("S15.1272: pausing twice and playing once sent [%1]").arg(sent));
}

// The two frame-rate selectors, the question each asks, and what the stand-in daemon was sent.
struct RateBoxes {
    App& app;
    QQuickItem* every = nullptr;
    QQuickItem* own = nullptr;
    qsizetype mark = 0;

    FakeDaemon& fake() const { return *app.daemonFake; }
    static QObject* questionOf(QQuickItem* box) {
        for (QObject* child : box->findChildren<QObject*>()) {
            if (child->inherits("QQuickDialog")) {
                return child;
            }
        }
        return nullptr;
    }
    static bool asking(QQuickItem* box) { return questionOf(box)->property("visible").toBool(); }
    static QString shows(QQuickItem* box) { return box->property("displayText").toString(); }
    // Shows `box` where the user finds it: every screen's in the settings, a screen's own in the panel.
    void at(const QQuickItem* box) { everyScreenSettings(*app.window, box == every); }

    // The entry for `rate`, as a user picks it. The order is the selectors' own, written out.
    void choose(QQuickItem* box, int rate) {
        const int at = int(QList<int>{15, 25, 30, 60, 120, -1}.indexOf(rate));
        chooseEntry(box, rate == 0 ? 0 : box == own ? at + 1 : at);
    }
    // Waits for the question to be open; false when it does not open.
    bool asked(QQuickItem* box) {
        return waitFor([&] { return questionOf(box)->property("opened").toBool(); }, kWaitMs) && settle(*app.window);
    }
    bool closed(QQuickItem* box) { return waitFor([&] { return !asking(box); }, kWaitMs) && settle(*app.window); }
    // Clicks the open question's button and waits for it to close.
    bool answer(QQuickItem* box, const char* text) {
        auto* footer = questionOf(box)->property("footer").value<QQuickItem*>();
        QQuickItem* button = footer != nullptr ? buttonNamed(footer, QString::fromLatin1(text)) : nullptr;
        if (button == nullptr) {
            return false;
        }
        clickOn(*app.window, button);
        return closed(box);
    }
    // Two status reads sent and landed after every change so far ended: a setter sent before this is in `sent`,
    // and what the selectors show comes from the daemon.
    bool landed() {
        using Progress = ApplyController::Progress;
        const auto idle = [&] {
            return app.applier->frameRateState() != Progress::Working && app.applier->screenFrameRateState() != Progress::Working;
        };
        bool ok = true;
        for (int i = 0; ok && i < 2; ++i) {
            ok = waitFor(idle, kWaitMs) && readAnew(app);
        }
        return ok;
    }
    // The frame-rate setters that arrived since `mark`.
    QString sent() const {
        QStringList out;
        for (const FakeCall& c : fake().calls.mid(mark)) {
            if (c.member == u"SetFrameRate" || c.member == u"SetMonitorFrameRate") {
                out.append(c.member + u' ' + c.args.value(0).toString() + (c.args.size() > 1 ? u' ' + c.args.value(1).toString() : QString()));
            }
        }
        return out.join(QStringLiteral(", "));
    }
    // `box` shown and usable with `output` chosen, and the given settings in force: JSON as GetStatus carries them, undefined for
    // a screen with none of its own.
    bool begin(QQuickItem* box, const QString& output, const QJsonValue& everyScreen, const QJsonValue& ownRate) {
        const int id = fake().outputs.value(output, -1);
        fake().frameRate = everyScreen;
        if (ownRate.isUndefined()) {
            fake().screenFrameRate.remove(id);
        } else {
            fake().screenFrameRate.insert(id, ownRate);
        }
        at(box);
        const bool ready = id >= 0 && app.client->select(output) && landed() && !asking(every) && !asking(own) && box->isVisible() && box->isEnabled();
        mark = fake().calls.size();
        return ready;
    }
    // Whatever a failed check left open would cover the window for the next one.
    void dismiss() {
        for (QQuickItem* box : {every, own}) {
            if (asking(box)) {
                QMetaObject::invokeMethod(questionOf(box), "close");
                closed(box);
            }
        }
    }
};

const char* const kAsFast = "As fast as your screen (heavier on your PC)";

void frameRatesFromStart(App& app) {
    // GOAL: P4.384 -- from the app's start, with no frame rate ever chosen, every screen's frame rate shows 25 in the settings
    //       and a screen's own "Same as all screens" in the panel.
    // WHY-THIS-SHAPE: a window of its own and no setting touched: any change of the rate makes a selector
    //       that came up blank look right from then on.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted, in
    //       app/qml/FrameRateChoice.qml: `currentIndex: root.shownIndex()` made `root.indexOfValue(root.shown)` ->
    //       red, "P4.384: at the start every screen's frame rate shows "Set by a newer WallpaperX""; made one too
    //       many for one screen -> red, "P4.384: at the start DP-1's frame rate shows "15 frames a second"". The first break
    //       leaves DP-1's green: a blank box falls back to its first entry.
    const QString ownShows = valueOf(boxNamed(app.root(), "Frame rate"));
    expect(app.client->selectedOutput() == u"DP-1" && ownShows == u"\"Same as all screens\"", QStringLiteral("P4.384: at the start DP-1's frame rate shows %1").arg(ownShows));
    everyScreenSettings(*app.window, true);
    const QString everyShows = valueOf(boxNamed(app.root(), "Frame rate"));
    expect(everyShows == u"\"25 frames a second\"", QStringLiteral("P4.384: at the start every screen's frame rate shows %1").arg(everyShows));
}

void frameRateQuestion(App& app) {
    FakeDaemon& fake = *app.daemonFake;
    const QString dp1 = QStringLiteral("DP-1");
    const QString hdmi = QStringLiteral("HDMI-A-1");
    RateBoxes r{app};
    r.own = boxNamed(app.root(), "Frame rate");
    everyScreenSettings(*app.window, true);
    r.every = boxNamed(app.root(), "Frame rate");
    if (r.every == nullptr || r.own == nullptr || r.every == r.own || RateBoxes::questionOf(r.every) == nullptr || RateBoxes::questionOf(r.own) == nullptr) {
        expect(false, QStringLiteral("P4.382: the settings and the panel show no two frame-rate selectors that can ask"));
        return;
    }
    const QJsonValue none(QJsonValue::Undefined);
    const QJsonValue unknown(QJsonValue::Null);
    const QJsonValue screen(QStringLiteral("screen"));

    // GOAL: P4.382 -- choosing 60, 120 or as fast as the screen asks first when it is later in the list than
    //       the setting in force, on both selectors; "Same as all screens" and a screen's setting this app does
    //       not know count as the every-screen setting. Nothing is sent before the answer; "Use it anyway" sends
    //       exactly that choice, once, for that screen; "Cancel" sends nothing. Anything else is sent unasked.
    //       P4.383 -- the question names the rate chosen, or what "Same as all screens" comes to.
    // WHY-THIS-SHAPE: each asking row is cancelled and then accepted, and the whole list of setters is compared
    //       each time, after status reads sent later have landed, so "nothing sent" is not a wait that ran out.
    //       An unasked row must have sent its one call with no question ever opened.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted, in
    //       app/qml/FrameRateChoice.qml: never asking -> red, "P4.382: every screen with 25 in force and 25 for every screen, 60 chosen:
    //       asked 0"; asking for every heavier choice, up or down -> red, "P4.382: every screen with 120 in force and 120 for every screen,
    //       60 chosen: asked 1 and sent []"; asking for every step up -> red, "P4.382: every screen with 15 in force and 15 for every screen,
    //       25 chosen: asked 1"; place() not taking 0 and an unknown setting as every screen's -> red, "P4.382: DP-1 with none of its own in
    //       force and 60 for every screen, 60 chosen: asked 1"; `onAccepted` deleted -> red, "accepted 1, sent []"; `onRejected` also sending ->
    //       red, "cancelled 1, after which it was sent [SetFrameRate 60]"; the choice sent as the question opens -> red,
    //       "nothing sent before the answer 0"; onAccepted sending `question.applied` -> red, "P4.382: DP-1 with 30 in force and 60 for every
    //       screen, 0 chosen: accepted 1, sent [SetMonitorFrameRate 0 60]"; `applied` set to the choice itself -> red, "the question reads
    //       "Drawing moving wallpapers at 0 frames a second".
    // COVERAGE-ASSERT: the numbers of rows that asked and that did not are compared with the table's.
    struct Row {
        QJsonValue every;
        QJsonValue own;
        bool onOwn;
        int rate;
        const char* names;  // what the question must name; nullptr when none may open
        QString output = QStringLiteral("DP-1");
    };
    const char* at60 = "at 60 frames a second makes";
    const char* at120 = "at 120 frames a second makes";
    const char* asScreen = "as fast as your screen refreshes makes";
    const Row rows[] = {
        {25, none, false, 60, at60},
        {25, none, false, 120, at120},
        {25, none, false, -1, asScreen},
        {60, none, false, 120, at120},
        {120, none, false, -1, asScreen},
        {unknown, none, false, 60, at60},
        {120, none, false, 60, nullptr},
        {screen, none, false, 120, nullptr},
        {60, none, false, 60, nullptr},
        {screen, none, false, -1, nullptr},
        {15, none, false, 25, nullptr},
        {15, none, false, 30, nullptr},
        {60, none, false, 15, nullptr},
        {25, none, true, 60, at60},
        {25, none, true, 120, at120},
        {25, none, true, -1, asScreen},
        {25, none, true, 60, at60, hdmi},
        {15, 60, true, 120, at120},
        {60, 30, true, 0, at60},
        {screen, 120, true, 0, asScreen},
        {25, unknown, true, 60, at60},
        {60, unknown, true, 60, nullptr},
        {60, none, true, 60, nullptr},
        {60, 120, true, 0, nullptr},
        {25, 15, true, 0, nullptr},
        {15, 120, true, 60, nullptr},
        {15, 60, true, 60, nullptr},
        {25, 15, true, 30, nullptr},
    };
    int askedRows = 0;
    int unaskedRows = 0;
    for (const Row& row : rows) {
        QQuickItem* box = row.onOwn ? r.own : r.every;
        const auto named = [](const QJsonValue& v) {
            return v.isUndefined() ? QStringLiteral("none of its own") : v.isNull() ? QStringLiteral("an unknown one") : v.toVariant().toString();
        };
        const QString what = QStringLiteral("%1 with %2 in force and %3 for every screen, %4 chosen")
                                 .arg(row.onOwn ? row.output : QStringLiteral("every screen"), named(row.onOwn ? row.own : row.every), named(row.every))
                                 .arg(row.rate);
        if (!r.begin(box, row.output, row.every, row.own)) {
            testing::harnessFailure("P4.382: " + what.toStdString() + ": the settings to start from never reached the window");
            return;
        }
        const QString want = row.onOwn ? QStringLiteral("SetMonitorFrameRate %1 %2").arg(fake.outputs.value(row.output)).arg(row.rate)
                                       : QStringLiteral("SetFrameRate %1").arg(row.rate);
        const QString before = RateBoxes::shows(box);
        r.choose(box, row.rate);
        const bool asking = RateBoxes::asking(box);
        if (row.names == nullptr) {
            const bool done = r.landed();
            const QString sent = r.sent();
            expect(!asking && done && sent == want,
                   QStringLiteral("P4.382: %1: asked %2 and sent [%3]; expected no question and [%4]").arg(what).arg(asking).arg(sent, want));
            ++unaskedRows;
            r.dismiss();
            continue;
        }
        const bool open = asking && r.asked(box);
        const auto* words = RateBoxes::questionOf(box)->property("contentItem").value<QQuickItem*>();
        const QString text = words != nullptr ? words->property("text").toString() : QString();
        const bool unsent = r.landed() && r.sent().isEmpty();
        const bool stillOpen = RateBoxes::asking(box);
        const bool cancelled = open && r.answer(box, "Cancel");
        const bool nothing = r.landed() && r.sent().isEmpty();
        const QString sentByCancel = r.sent();
        expect(open && unsent && stillOpen && cancelled && nothing && RateBoxes::shows(box) == before,
               QStringLiteral("P4.382: %1: asked %2, nothing sent before the answer %3 (still open %4); cancelled %5, after which it was "
                              "sent [%6] and shows \"%7\"")
                   .arg(what).arg(open).arg(unsent).arg(stillOpen).arg(cancelled).arg(sentByCancel, RateBoxes::shows(box)));
        expect(open && text.startsWith(QStringLiteral("Drawing moving wallpapers ") + QLatin1StringView(row.names)),
               QStringLiteral("P4.383: %1: the question reads \"%2\"").arg(what, text.left(70)));
        r.dismiss();
        r.mark = fake.calls.size();
        r.choose(box, row.rate);
        const bool accepted = r.asked(box) && r.answer(box, "Use it anyway");
        const bool done = r.landed();
        const QString sent = r.sent();
        expect(accepted && done && sent == want,
               QStringLiteral("P4.382: %1: accepted %2, sent [%3]; expected [%4]").arg(what).arg(accepted).arg(sent, want));
        ++askedRows;
        r.dismiss();
    }
    expect(askedRows == 14 && unaskedRows == 14,
           QStringLiteral("P4.382: %1 rows that ask and %2 that do not were graded, not 14 and 14").arg(askedRows).arg(unaskedRows));

    // GOAL: P4.383 -- an open question closes, and nothing is sent, when the selected screen or the every-screen
    //       setting changes, or the daemon goes.
    // WHY-THIS-SHAPE: one cause at a time: the every-screen setting is 25 when the daemon goes, which is also
    //       what the app shows without one, so that change cannot close the question instead. The question must
    //       have been open, and a later status read have landed, before "nothing sent" is read.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted, in
    //       app/qml/FrameRateChoice.qml: `onOutputChanged` deleted -> red, "P4.383: the question was DP-1's,
    //       HDMI-A-1 selected: it was open 1 and closed by itself 0", made to accept instead -> red, "P4.383: the question was DP-1's,
    //       HDMI-A-1 selected: it was open 1 and closed by itself 1; the daemon (there 1) was sent [SetMonitorFrameRate 1 60]";
    //       `onEveryScreenChanged` deleted -> red, "P4.383: the question was every screen's, the every-screen setting changed: it was open 1 and
    //       closed by itself 0"; the close in `onEnabledChanged` deleted -> red, "P4.383: the question was DP-1's, the daemon gone: it was open 1
    //       and closed by itself 0".
    // COVERAGE-ASSERT: all five cases were graded.
    struct Closing {
        const char* what;
        bool onOwn;
        std::function<void()> act;
    };
    const auto change = [&] {
        fake.frameRate = 15;
        app.daemon->refresh();
    };
    const Closing closings[] = {
        {"DP-1's, HDMI-A-1 selected", true, [&] { app.client->select(hdmi); }},
        {"DP-1's, the every-screen setting changed", true, change},
        {"every screen's, the every-screen setting changed", false, change},
        {"DP-1's, the daemon gone", true, [&] { fake.stop(); }},
        {"every screen's, the daemon gone", false, [&] { fake.stop(); }},
    };
    int closingsGraded = 0;
    for (const Closing& c : closings) {
        QQuickItem* box = c.onOwn ? r.own : r.every;
        if (!r.begin(box, dp1, 25, none)) {
            testing::harnessFailure(std::string("P4.383: ") + c.what + ": the settings to start from never reached the window");
            return;
        }
        r.choose(box, 60);
        const bool open = r.asked(box);
        c.act();
        const bool gone = r.closed(box);
        r.dismiss();
        const QString fault = fake.start();
        const bool back = fault.isEmpty() && waitFor([&] { return app.daemon->state() == DaemonClient::State::Ready; }, kWaitMs) && r.landed();
        const QString sent = r.sent();
        expect(open && gone && back && sent.isEmpty(),
               QStringLiteral("P4.383: the question was %1: it was open %2 and closed by itself %3; the daemon (there %4) was sent [%5]")
                   .arg(QLatin1StringView(c.what)).arg(open).arg(gone).arg(back).arg(sent));
        ++closingsGraded;
    }
    expect(closingsGraded == 5, QStringLiteral("P4.383: %1 of 5 closings were graded").arg(closingsGraded));

    // GOAL: P4.384 -- both selectors show a newly accepted setting before the daemon's next status: a rate, and
    //       a screen's own given up for "Same as all screens".
    // WHY-THIS-SHAPE: the status read that follows is held unanswered while the selectors are read, so what
    //       they show cannot have come from it. The setter is held first, so that the read held is one made
    //       after the daemon accepted. One setting at a time: setting a screen reads the status first, which
    //       would already carry an every-screen rate set together with it.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted, in
    //       app/daemon/daemon_client.cpp: setFrameRate()'s record emptied -> red, "P4.384: SetFrameRate 30 accepted,
    //       the next status not yet read (1): the selector shows "25 frames a second""; setScreenFrameRate()'s
    //       insert deleted -> red, "P4.384: SetMonitorFrameRate 15 accepted, the next status not yet read (1): the selector shows "Same as all
    //       screens""; its remove deleted -> red, "P4.384: SetMonitorFrameRate 0 accepted, the next status not yet read (1): the selector shows
    //       "15 frames a second"".
    if (!r.begin(r.every, dp1, 25, none)) {
        testing::harnessFailure("P4.384: 25 for every screen never reached the window");
        return;
    }
    struct Accepted {
        QQuickItem* box;
        int rate;
        const char* member;
        const char* shows;
    };
    for (const Accepted& c : {Accepted{r.every, 30, "SetFrameRate", "30 frames a second"}, Accepted{r.own, 15, "SetMonitorFrameRate", "15 frames a second"},
                              Accepted{r.own, 0, "SetMonitorFrameRate", "Same as all screens"}}) {
        r.at(c.box);
        fake.hold = {QString::fromLatin1(c.member)};
        r.choose(c.box, c.rate);
        const bool held = waitFor([&] { return fake.held.size() == 1; }, kWaitMs);
        fake.hold = {QStringLiteral("GetStatus")};
        fake.release();
        const bool taken = held && waitFor([&] {
            return (c.box == r.own ? app.applier->screenFrameRateState() : app.applier->frameRateState()) == ApplyController::Progress::Done &&
                   std::ranges::any_of(fake.held, [](const QDBusMessage& m) { return m.member() == u"GetStatus"; });
        }, kWaitMs) && settle(*app.window);
        const QString now = RateBoxes::shows(c.box);
        fake.hold.clear();
        fake.release();
        const bool read = r.landed();
        const QString after = RateBoxes::shows(c.box);
        expect(taken && now == QLatin1StringView(c.shows) && read && after == now,
               QStringLiteral("P4.384: %1 %2 accepted, the next status not yet read (%3): the selector shows \"%4\", and \"%5\" once it is")
                   .arg(QLatin1StringView(c.member)).arg(c.rate).arg(taken).arg(now, after));
    }

    // GOAL: P4.384 -- both selectors show "as fast as your screen" once the daemon's status has been read again.
    // CONTROL: app/daemon/daemon_client.cpp, frameRateOf()'s "screen" test deleted (control_batch.sh 2026-12-20, reverted) -> red, "P4.384: with the
    //       daemon reporting "screen" for both, the selectors show "Set by a newer WallpaperX" and "Set by a newer WallpaperX"".
    if (!r.begin(r.every, dp1, screen, screen)) {
        testing::harnessFailure("P4.384: \"screen\" for both selectors was never read by the app");
        return;
    }
    const QString everyShows = RateBoxes::shows(r.every);
    r.at(r.own);
    expect(everyShows == QLatin1StringView(kAsFast) && RateBoxes::shows(r.own) == QLatin1StringView(kAsFast),
           QStringLiteral("P4.384: with the daemon reporting \"screen\" for both, the selectors show \"%1\" and \"%2\"")
               .arg(everyShows, RateBoxes::shows(r.own)));
}

// One of the settings of every screen that are a few choices: its name in the settings, its method, where the stand-in
// daemon holds it, and its choices.
struct OtherAppSetting {
    struct Choice {
        const char* action;
        const char* words;
    };
    const char* goal;
    const char* label;
    const char* method;
    const char* notChanged;
    QJsonValue FakeDaemon::*held;
    bool FakeDaemon::*reported;
    ApplyController::Progress (ApplyController::*state)() const;
    QList<Choice> choices;
    QStringList sharedNames;
};

template <class Table>
QStringList namesIn(const Table& table) {
    QStringList names;
    for (const auto& row : table) {
        names.append(QString::fromLatin1(row.name));
    }
    return names;
}

void otherAppChoice(App& app, const OtherAppSetting& setting) {
    using Progress = ApplyController::Progress;
    FakeDaemon& fake = *app.daemonFake;
    const QString goal = QLatin1StringView(setting.goal) + QStringLiteral(": ");
    const QString method = QString::fromLatin1(setting.method);
    const auto state = [&] { return (app.applier.get()->*setting.state)(); };
    everyScreenSettings(*app.window, true);
    QQuickItem* const box = boxNamed(app.root(), setting.label);
    if (box == nullptr) {
        expect(false, goal + QStringLiteral("the settings show no choice under \"%1\"").arg(QLatin1StringView(setting.label)));
        return;
    }
    const auto quoted = [](const char* words) { return u'"' + QString::fromUtf8(words) + u'"'; };
    // The daemon's setting changed by somebody else, and read by the app.
    const auto inForce = [&](const QJsonValue& action, bool reported) {
        fake.*setting.held = action;
        fake.*setting.reported = reported;
        return readAnew(app);
    };
    const auto sent = [&](qsizetype since) {
        QStringList out;
        for (const FakeCall& c : fake.calls.mid(since)) {
            if (c.member == method) {
                out.append(c.args.value(0).toString());
            }
        }
        return out.join(QLatin1Char(','));
    };

    // GOAL: P4.400, P4.416, P4.435, P4.443, P4.471 -- the setting offers the choices of its shared list, in its order, in these
    //       words, and shows the one in force, by whoever it was set.
    // WHY-THIS-SHAPE: names and words are written out, and the names are compared with the shared table too, so
    //       neither a choice missing from the selector nor one added to the table alone passes. Each choice is
    //       put in force at the daemon, so what the selector shows cannot be its own last choice.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted, in app/qml/SettingsView.qml: the audio setting's words of
    //       "mute" and "pause" exchanged -> red, "P4.416: entry 1 is mute "Pause""; it given the fullscreen one's list -> red, "P4.416: 3
    //       choices graded, the selector has 5"; the battery's two words exchanged -> red, "P4.443: entry 0 is keep_running "Pause"";
    //       "stop" of a display asleep worded "Pause" -> red, "P4.471: entry 1 is stop "Pause""; "disabled" of the post-processing worded
    //       "Enabled" -> red, "P4.435: entry 0 is disabled "Enabled"". In app/daemon/daemon_client.cpp: actionNames() without its last name ->
    //       red, "P4.400: 5 choices graded, the selector has 4"; readAction() reading every known choice as "mute" -> red, "P4.400: entry 0 is
    //       keep_running "Keep running" (shared list agrees 1); with keep_running in force (read 1) the selector shows "Mute"".
    // COVERAGE-ASSERT: the choices put in force are as many as the shared table has.
    const QList<OtherAppSetting::Choice>& choices = setting.choices;
    const QString another = QString::fromLatin1(choices[1].action);
    int graded = 0;
    for (qsizetype i = 0; i < choices.size(); ++i) {
        const QString action = QString::fromLatin1(choices[i].action);
        QVariant value;
        QMetaObject::invokeMethod(box, "valueAt", Q_RETURN_ARG(QVariant, value), Q_ARG(int, int(i)));
        QString text;
        QMetaObject::invokeMethod(box, "textAt", Q_RETURN_ARG(QString, text), Q_ARG(int, int(i)));
        const bool read = inForce(action, true);
        const bool inTable = setting.sharedNames.value(i) == action;
        expect(read && inTable && value.toString() == action && text == QLatin1StringView(choices[i].words) && valueOf(box) == quoted(choices[i].words),
               goal + QStringLiteral("entry %1 is %2 \"%3\" (shared list agrees %4); with %5 in force (read %6) the selector shows %7")
                   .arg(i).arg(value.toString(), text).arg(inTable).arg(action).arg(read).arg(valueOf(box)));
        ++graded;
    }
    expect(graded == setting.sharedNames.size() && box->property("count").toInt() == graded,
           goal + QStringLiteral("%1 choices graded, the selector has %2").arg(graded).arg(box->property("count").toInt()));

    // GOAL: P4.400, P4.416, P4.435, P4.443, P4.471 -- picking a choice sends it once, the selector shows it while the daemon has not
    //       answered and is greyed out meanwhile, and shows it once the daemon has it.
    // WHY-THIS-SHAPE: the setter is held, so "while" is a state and not a race; one pick per choice, each from
    //       another one in force, so a pick that sent a fixed name is seen.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/daemon/daemon_client.cpp, setOtherAppFullscreen() sending "stop" -> red,
    //       "P4.400: picking keep_running sent [stop]"; app/qml/SettingsView.qml: the fullscreen one not showing the pending choice -> red,
    //       "P4.400: picking keep_running sent [keep_running] (held 1), showed "Mute" greyed meanwhile"; the audio, the battery and the
    //       display-asleep one each setting the fullscreen one instead -> red, "P4.416: picking keep_running sent [] (held 0)", "P4.443: picking
    //       keep_running sent [] (held 0)" and "P4.471: picking pause sent [] (held 0)"; the textures setting the post-processing -> red,
    //       "P4.435: picking high_quality sent [] (held 0)"; app/qml/SettingChoice.qml, `enabled` without the Working test -> red,
    //       "P4.400: picking keep_running sent [keep_running] (held 1), showed "Keep running" meanwhile".
    for (int i = 0; i < int(choices.size()); ++i) {
        const QString action = QString::fromLatin1(choices[i].action);
        if (!inForce(QString::fromLatin1(choices[(i + 1) % choices.size()].action), true)) {
            testing::harnessFailure((goal + QStringLiteral("the stand-in's setting never reached the window")).toStdString());
            return;
        }
        const qsizetype mark = fake.calls.size();
        fake.hold = {method};
        chooseEntry(box, i);
        const bool held = waitFor([&] { return fake.held.size() == 1; }, kWaitMs) && settle(*app.window);
        const QString during = valueOf(box);
        fake.hold.clear();
        fake.release();
        const bool done = waitFor([&] { return state() == Progress::Done; }, kWaitMs) && settle(*app.window);
        const QString words = quoted(choices[i].words);
        expect(held && sent(mark) == action && during == words + u" greyed" && done && valueOf(box) == words && fake.*setting.held == QJsonValue(action),
               goal + QStringLiteral("picking %1 sent [%2] (held %3), showed %4 meanwhile; done %5, then %6")
                   .arg(action, sent(mark)).arg(held).arg(during).arg(done).arg(valueOf(box)));
    }

    // GOAL: P4.400, P4.416, P4.435, P4.443, P4.471 -- the selector is greyed out without a daemon, and with one that has no such
    //       setting, where it shows nothing; a choice this app does not know is said to be a newer one's, and can be replaced.
    // WHY-THIS-SHAPE: usable before and after each, so a selector that is always greyed fails.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: in app/qml/SettingChoice.qml, `root.known` dropped from `enabled:` -> red,
    //       "P4.400: in force "Mute"; with an older daemon "";", and "Set by a newer WallpaperX" made empty -> red, "with a newer choice "";". In
    //       app/qml/SettingsView.qml: the audio setting asking whether the fullscreen one is known -> red, "P4.416: in force "Mute"; with
    //       an older daemon "Set by a newer WallpaperX";"; the battery one -> red, "P4.443: in force "Pause"; with an older daemon "Set by a
    //       newer WallpaperX";"; the display-asleep one -> red, "P4.471: in force "Stop (free memory)"; with an older daemon "Set by a newer
    //       WallpaperX";".
    {
        const QString before = inForce(another, true) ? valueOf(box) : QStringLiteral("(not read)");
        const QString older = inForce(another, false) ? valueOf(box) : QStringLiteral("(not read)");
        const QString newer = inForce(QJsonValue::Null, true) ? valueOf(box) : QStringLiteral("(not read)");
        fake.stop();
        const bool gone = waitFor([&] { return app.daemon->state() == DaemonClient::State::Unavailable; }, kWaitMs) && settle(*app.window);
        const QString without = valueOf(box);
        const QString why = fake.start();
        const bool back = why.isEmpty() && waitFor([&] { return app.daemon->state() == DaemonClient::State::Ready; }, kWaitMs) && inForce(another, true);
        const QString words = quoted(choices[1].words);
        expect(before == words && older == u"\"\" greyed" && newer == u"\"Set by a newer WallpaperX\"" && gone && without == u"\"\" greyed" && back && valueOf(box) == words,
               goal + QStringLiteral("in force %1; with an older daemon %2; with a newer choice %3; without a daemon (gone %4) %5; back (%6) %7")
                   .arg(before, older, newer).arg(gone).arg(without).arg(back).arg(valueOf(box)));
    }

    // GOAL: P4.400, P4.416, P4.435, P4.443, P4.471 -- a refused change says so at its setting, with the reason, and the selector goes
    //       back to the choice in force; refused once the settings are closed, the window says so across its bottom, until Dismiss.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/PanelRow.qml, its failure's text made "" -> red, "P4.400: a refused
    //       choice (failed 1) is said 0 at it, 0 in all"; in app/qml/SettingsView.qml, the audio, the battery and the display-asleep setting given the
    //       fullscreen one's message -> red, "P4.416: a refused choice (failed 1) is said 0 at it", "P4.443: a refused choice (failed 1) is said 0 at it" and
    //       "P4.471: a refused choice (failed 1) is said 0 at it"; app/daemon/apply_controller.h, the refused choice kept as the pending one -> red, "and
    //       leaves the selector on "Stop (free memory)""; app/qml/Main.qml, the bar without this setting's message, for each of the six -> red,
    //       "refused late, it is said 0 before, 0 after". onActivated not restoring the binding stayed green (2026-12-13): the
    //       pending choice coming and going moves the selector anyway.
    fake.refuse.insert(method, kRefusal);
    chooseEntry(box, int(choices.size()) - 1);
    const bool failed = waitFor([&] { return state() == Progress::Failed; }, kWaitMs) && settle(*app.window);
    const QString at = saidAt(app, setting.label, QString::fromLatin1(setting.notChanged));
    expect(failed && at == u"1 at it, 1 in all" && valueOf(box) == quoted(choices[1].words),
           goal + QStringLiteral("a refused choice (failed %1) is said %2 and leaves the selector on %3").arg(failed).arg(at, valueOf(box)));
    fake.refuse.clear();
    const QString late = saidLate(app, method, QString::fromLatin1(setting.notChanged), [&] { chooseEntry(box, int(choices.size()) - 1); });
    expect(late == kSaidLate, goal + QStringLiteral("refused late, it is said %1").arg(late));
}

// GOAL: P4.443 -- "While on battery" comes straight after "Other application playing audio".
// WHY-THIS-SHAPE: the two settings' places in the window, not their order in the file, which a layout could show in
//       another order; "straight after" is no setting of their section between the two. What else that section and the others hold is
//       sceneSections()'s.
// CONTROL: app/qml/SettingsView.qml, the battery setting moved before the audio one (control_batch.sh 2026-12-20, reverted) -> red, "P4.443: "While on
//       battery" is not straight after "Other application playing audio"".
void batteryAfterAudio(App& app) {
    everyScreenSettings(*app.window, true);
    QQuickItem* const audio = rowNamed(app.root(), QStringLiteral("Other application playing audio"));
    QQuickItem* const battery = rowNamed(app.root(), QStringLiteral("While on battery"));
    if (audio == nullptr || battery == nullptr) {
        expect(false, QStringLiteral("P4.443: the audio setting (%1) or the battery one (%2) is not shown").arg(audio != nullptr).arg(battery != nullptr));
        return;
    }
    const double from = sceneRect(audio).bottom();
    const double to = sceneRect(battery).top();
    int between = 0;
    for (const QQuickItem* row : audio->parentItem()->childItems()) {
        const double y = sceneRect(row).center().y();
        between += row->isVisible() && row != audio && row != battery && y > from && y < to ? 1 : 0;
    }
    expect(audio->parentItem() == battery->parentItem() && to >= from && between == 0,
           QStringLiteral("P4.443: \"While on battery\" is not straight after \"Other application playing audio\": it is at %1, that one ends at %2, and "
                          "%3 settings are between")
               .arg(to).arg(from).arg(between));
}

// What of the library's search, Import and Settings the user cannot reach: one that is not whole between the window's left edge and the
// panel, or lies over another; also a search that cuts off its own "Search". Then "" where all can be.
QString outOfReach(App& app) {
    settle(*app.window);
    QQuickItem* const library = viewIn(app.root(), "LibraryView");
    const double end = sceneRect(viewIn(app.root(), "WallpaperPanel")).left();
    QQuickItem* const search = shownInheriting(library, "QQuickTextField");
    const std::pair<const char*, const QQuickItem*> wanted[] = {
        {"the search", search}, {"Import", buttonNamed(library, QStringLiteral("Import wallpapers"))}, {"Settings", buttonNamed(library, QStringLiteral("Settings"))}};
    QStringList out;
    QList<QRectF> places;
    for (const auto& [name, item] : wanted) {
        const QRectF at = item != nullptr ? sceneRect(item) : QRectF();
        const bool over = std::ranges::any_of(places, [&](const QRectF& other) { return other.adjusted(0.5, 0.5, -0.5, -0.5).intersects(at); });
        if (at.isEmpty() || at.left() < -0.5 || at.right() > end + 0.5 || over) {
            out.append(QStringLiteral("%1 from %2 to %3").arg(QLatin1String(name)).arg(at.left()).arg(at.right()));
        }
        places.append(at);
    }
    for (const QQuickItem* word : search != nullptr ? allInheriting(search, "QQuickText") : QList<QQuickItem*>{}) {
        if (word->isVisible() && word->property("truncated").toBool()) out.append(QStringLiteral("the search says \"%1\" cut off").arg(word->property("text").toString()));
    }
    return out.isEmpty() ? QString() : out.join(u", ") + QStringLiteral(", the panel from %1").arg(end);
}

// Whether a click on the gear, where it is drawn, opens the settings; they are closed again.
bool gearOpensSettings(App& app) {
    QQuickItem* const settings = viewIn(app.root(), "SettingsView");
    if (QQuickItem* const gear = buttonNamed(viewIn(app.root(), "LibraryView"), QStringLiteral("Settings"))) clickOn(*app.window, gear);
    settle(*app.window);
    const bool open = settings != nullptr && settings->isVisible();
    if (open) everyScreenSettings(*app.window, false);
    return open;
}

void gearInReach(App& app) {
    // GOAL: S15.1267 -- in a window half as wide as a 1920 px screen, as one tiled beside another is, the search, Import and Settings are whole
    //       beside the panel, and a click on the gear opens the settings.
    // WHY-THIS-SHAPE: a button behind the panel still counts as shown, so where it is drawn is compared with the panel, and the gear is
    //       clicked: the click goes to whatever lies on top there.
    // CONTROL: control_batch.sh 2026-12-21, each alone, reverted: app/qml/LibraryView.qml's search always 200 px wide and its tabs never narrower than
    //       their words (`Layout.minimumWidth: tabRow.implicitWidth`) -> red, "S15.1267: in a 960 px window out of reach: [the search from"; one of the
    //       two alone stays green, the other giving way; app/qml/Main.qml's library as wide as the window, under the panel -> red, "a click on
    //       the gear opens the settings 0".
    app.window->resize(960, 800);
    if (!waitFor([&] { return app.window->width() == 960; }, kWaitMs) || !settle(*app.window)) {
        testing::harnessFailure("S15.1267: the offscreen window was not resized");
        return;
    }
    const QString out = outOfReach(app);
    const bool opens = gearOpensSettings(app);
    expect(out.isEmpty() && opens, QStringLiteral("S15.1267: in a 960 px window out of reach: [%1]; a click on the gear opens the settings %2").arg(out).arg(opens));
}

void leastWidth(App& app) {
    // GOAL: S15.1274 -- the window gives the desktop a least width, and that narrow the search, Import and Settings are still in reach, while an
    //       import runs too; it is no wider than half a 1920 px screen.
    // WHY-THIS-SHAPE: the width is the window's own answer, whatever it is, and not a number of this file's. LIMIT: only a desktop holds a window
    //       to it; the offscreen platform does not, so that nothing gets narrower is the live desktop's.
    // CONTROL: control_batch.sh, Main.qml's 2026-12-21 and LibraryView.qml's 2026-12-22, each alone, reverted: app/qml/Main.qml's minimumWidth deleted -> red, "S15.1274: the least width the window
    //       gives the desktop is 0"; without the panel's width -> red, "out of reach: [the search from"; app/qml/LibraryView.qml's leastWidth without
    //       the room for Import and Settings -> red, "out of reach: [Settings from"; without that for the word "Search" -> red, "the search says
    //       "Search" cut off"; its leastTabs 0 -> red, "S15.1274: as narrow, while an import runs, out of reach: [Settings from"; 500 -> red,
    //       "S15.1274: the least width the window gives the desktop is 1086"; without the room for the order's icon -> red, "as narrow, while an import runs, out of reach: [Settings from"; the search given `enabled: false` -> red, "the search took """.
    const int least = app.window->minimumWidth();
    expect(least > 0 && least <= 960, QStringLiteral("S15.1274: the least width the window gives the desktop is %1").arg(least));
    if (least <= 0) return;
    app.window->resize(least, 800);
    if (!waitFor([&] { return app.window->width() == least; }, kWaitMs) || !settle(*app.window)) {
        testing::harnessFailure("S15.1274: the offscreen window was not resized");
        return;
    }
    QQuickItem* const library = viewIn(app.root(), "LibraryView");
    QQuickItem* const search = shownInheriting(library, "QQuickTextField");
    const QString out = outOfReach(app);
    if (search != nullptr) clickOn(*app.window, search);
    for (const char c : {'r', 'i'}) QTest::keyClick(app.window, c);
    const QString typed = search != nullptr ? search->property("text").toString() : QString();
    const bool opens = gearOpensSettings(app);
    expect(out.isEmpty() && typed == u"ri" && opens,
           QStringLiteral("S15.1274: in a window as narrow as may be, %1 px, out of reach: [%2]; the search took \"%3\" and a click on the gear opens the settings %4")
               .arg(least).arg(out, typed).arg(opens));
    PoolHold imports(2 * kWaitMs);
    if (imports.ok()) app.importer->importPath(app.library->directory() + QStringLiteral("/none.wpx"));
    if (!imports.ok() || !waitFor([&] { return app.importer->busy() && shownInheriting(library, "QQuickBusyIndicator") != nullptr; }, kWaitMs)) {
        testing::harnessFailure("S15.1274: no import could be held running");
        return;
    }
    const QString outMeanwhile = outOfReach(app);
    expect(outMeanwhile.isEmpty(), QStringLiteral("S15.1274: as narrow, while an import runs, out of reach: [%1]").arg(outMeanwhile));
}

// The settings for every screen as they are laid out: each section by its heading, with the settings under it, one column after the
// other; then what can be pressed or picked outside of them.
QString settingsListed(App& app) {
    settle(*app.window);
    QQuickItem* const view = viewIn(app.root(), "SettingsView");
    const auto named = [](QQuickItem* in, const char* property) {
        QList<QQuickItem*> out;
        for (QQuickItem* item : allInheriting(in, "QQuickColumnLayout")) {
            if (item->isVisible() && !item->property(property).toString().isEmpty()) out.append(item);
        }
        std::ranges::stable_sort(out, [](const QQuickItem* a, const QQuickItem* b) {
            const QPointF one = sceneRect(a).topLeft(), other = sceneRect(b).topLeft();
            return std::pair(one.x(), one.y()) < std::pair(other.x(), other.y());
        });
        return out;
    };
    QStringList sections;
    QList<QQuickItem*> rows;
    for (QQuickItem* section : named(view, "title")) {
        QStringList settings;
        for (QQuickItem* row : named(section, "label")) {
            settings.append(row->property("label").toString());
            rows.append(row);
        }
        sections.append(section->property("title").toString() + QStringLiteral(": ") + settings.join(QStringLiteral(", ")));
    }
    QStringList apart;
    for (const char* kind : {"QQuickAbstractButton", "QQuickComboBox", "QQuickSlider", "QQuickTextField"}) {
        for (const QQuickItem* control : allInheriting(view, kind)) {
            if (control->isVisible() && std::ranges::none_of(rows, [&](QQuickItem* row) { return row->isAncestorOf(control); })) apart.append(control->property("text").toString());
        }
    }
    return sections.join(QStringLiteral(" | ")) + QStringLiteral(" || ") + apart.join(QStringLiteral(", "));
}

void sceneSections(App& app) {
    // GOAL: S15.1269, P4.435 -- the settings hold exactly the settings that work, in their sections; the two sections about scenes are among them
    //       only while the library lists a scene, one that cannot be used too, and go with the last one.
    // WHY-THIS-SHAPE: the whole list is written out and compared, so a setting that is only announced, greyed out or in a section of its own,
    //       is one too many whatever it is called. One item, first without its package and then with it, so only whether it can be used differs; it
    //       comes and goes with the settings open.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/library/library_manager.cpp, holdsScenes() asking for a usable one -> red, "S15.1269: with
    //       a scene that cannot be used the settings are"; app/qml/SettingsView.qml: `scenes` made `true` -> red, "S15.1269: with no scene the settings
    //       are", as when only the two sections' `visible` is made true; a greyed-out "Anti-aliasing" added under "Scene quality" -> red, "Texture
    //       resolution, Anti-aliasing"; a greyed-out button "Shadows (not yet)" under the columns -> red, "Close settings, Shadows (not yet)".
    everyScreenSettings(*app.window, true);
    const QString plain = QStringLiteral("Performance: Preset, Frame rate"
                                         " | When something else runs: Other application fullscreen, Other application playing audio, While on battery, Display asleep"
                                         " | Sound: Sound on every screen%1 | Library: Library folder, Wallpaper Engine, Look for new wallpapers || Close settings");
    const QString without = plain.arg(QString());
    const QString with = plain.arg(QStringLiteral(" | Scene quality: Post-processing, Texture resolution | Scenes: Compress pictures, Show the music playing"));
    const auto look = [&](const char* when, const QString& want) {
        const QString got = settingsListed(app);
        expect(got == want, QStringLiteral("S15.1269: with %1 the settings are [%2]").arg(QLatin1String(when), got));
    };
    const auto listed = [&](const std::function<bool(const Wallpaper&)>& is, bool there) {
        app.library->rescan();
        return waitFor([&] { return std::ranges::any_of(app.library->wallpapers(), is) == there; }, kWaitMs);
    };
    look("no scene", without);
    Entries item = sceneItem(QStringLiteral("Night"));
    const auto package = item.takeLast();
    const auto night = [](const Wallpaper& found) { return found.title == u"Night"; };
    if (!writeItem(app.steam, QStringLiteral("3001"), item).isEmpty() || !listed([&](const Wallpaper& found) { return night(found) && !found.usable(); }, true)) {
        testing::harnessFailure("S15.1269: the scene with no package was not listed as one that cannot be used");
        return;
    }
    look("a scene that cannot be used", with);
    const QString folder = steamItemFolder(app.steam) + QStringLiteral("/3001/");
    if (!writeBytes(folder + package.first, package.second) || !listed([&](const Wallpaper& found) { return night(found) && found.usable(); }, true)) {
        testing::harnessFailure("S15.1269: the scene was not listed as usable");
        return;
    }
    look("a scene", with);
    if (!QDir(folder).removeRecursively() || !listed(night, false)) {
        testing::harnessFailure("S15.1269: the scene did not leave the library");
        return;
    }
    look("the scene gone again", without);
}

// While it lives, the app reads this in place of the machine's mounts: `folder` is on a drive of `type`, the rest on a local disk.
class MountTable {
public:
    MountTable(const QString& file, const QString& folder, const char* type) {
        const QByteArray lines = "1 0 8:1 / / rw - ext4 /dev/sda1 rw\n2 1 0:999 / " + QFile::encodeName(folder) + " rw - " + type + " server:/steam rw\n";
        if (!writeBytes(file, lines)) return;
        const std::scoped_lock lock(g_tableLock);
        g_table = QFile::encodeName(file).toStdString();
        g_tableReads = 0;
    }
    ~MountTable() {
        const std::scoped_lock lock(g_tableLock);
        g_table.clear();
    }
    MountTable(const MountTable&) = delete;
    MountTable& operator=(const MountTable&) = delete;
    int reads() const { return g_tableReads; }
};

void engineWhereItIs(App& app) {
    // GOAL: S15.1294 -- the settings say of Wallpaper Engine whether it is found; where the only one is on a network drive, that it cannot be
    //       used where it is, with the folder, the kind of drive and that a local disk is needed.
    // WHY-THIS-SHAPE: one folder through the three, so only where it is differs; what is mounted is told by a table of the test's own, whose
    //       reading is counted, since a test may not mount a network drive.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted. app/qml/SettingsView.qml: the words for a refusal deleted -> red,
    //       "S15.1294: with Steam on a network drive the settings say [Wallpaper Engine|Not found in a Steam library"; its reason deleted
    //       -> red, "the settings say [Wallpaper Engine|Cannot be used where it is]"; an install never said found -> red, "and with it
    //       [Wallpaper Engine|Not found". app/library/wallpaper_engine.cpp refusing no file system -> red, "S15.1294: with Steam on a
    //       network drive the settings say [Wallpaper Engine|Found in your Steam library]".
    everyScreenSettings(*app.window, true);
    const auto becomes = [&](const QString& wanted) {
        app.library->rescan();
        const auto says = [&] {
            QQuickItem* const row = rowNamed(app.root(), QStringLiteral("Wallpaper Engine"));
            return row != nullptr ? textsUnder(row).join(u'|') : QStringLiteral("(no such setting)");
        };
        static_cast<void>(waitFor([&] { return says() == wanted; }, kWaitMs));
        return says();
    };
    const QString missing = QStringLiteral("Wallpaper Engine|Not found in a Steam library");
    const QString found = QStringLiteral("Wallpaper Engine|Found in your Steam library");
    const QString refused = QStringLiteral("Wallpaper Engine|Cannot be used where it is|Scenes cannot be drawn: %1 is on a file system (nfs4) that is not read "
                                           "from, because a network drive that stops answering would freeze every screen. Wallpaper Engine has to be in a "
                                           "Steam library on a local disk.").arg(app.steam);
    const QString before = becomes(missing);
    if (!QDir().mkpath(steamInstallFolder(app.steam) + QStringLiteral("/assets"))) {
        testing::harnessFailure("S15.1294: Wallpaper Engine's folder could not be made");
        return;
    }
    const QString there = becomes(found);
    expect(before == missing && there == found, QStringLiteral("S15.1294: without Wallpaper Engine the settings say [%1], and with it [%2]").arg(before, there));
    const MountTable table(app.steam + QStringLiteral(".mounts"), app.steam, "nfs4");
    const QString remote = becomes(refused);
    if (table.reads() == 0) {
        testing::harnessFailure("S15.1294: the test's own table of mounts was never read");
        return;
    }
    expect(remote == refused, QStringLiteral("S15.1294: with Steam on a network drive the settings say [%1]").arg(remote));
}

void rescanInSettings(const QString& scratch) {
    // GOAL: S15.1270 -- "Rescan" in the settings reads the library anew, once for each press: a wallpaper put in its folder is in the library
    //       after it.
    // WHY-THIS-SHAPE: the library's quiet period outlasts the test, so it does not find the folder by itself, which is checked before each
    //       press; readings are counted by the library's folder being opened. A second reading asked for by the same press starts as the first
    //       ends, so the count is read once the threads that read are idle.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted, in app/qml/SettingsView.qml: `root.library.rescan();` deleted -> red, "S15.1270: Rescan pressed: River
    //       listed 0 before and 0 after"; written twice -> red, "S15.1270: Rescan pressed: River listed 0 before and 1 after, in 2 reading(s)".
    {
        Given given = settingsWindow();
        given.wallpapers.removeLast();
        given.settleMs = 600000;
        App app(scratch + QStringLiteral("/rescan"), given);
        if (!app.ok()) return;
        OpenCounter readings(app.library->directory());
        if (!readings.ok()) {
            testing::harnessFailure("S15.1270: the open counter was already counting another folder");
            return;
        }
        everyScreenSettings(*app.window, true);
        for (const auto& [folder, title] : {std::pair{"river", "River"}, {"night", "Night"}}) {
            const auto listed = [&, title = title] {
                return std::ranges::any_of(app.library->wallpapers(), [&](const Wallpaper& found) { return found.title == QLatin1String(title); });
            };
            if (!writeFolder(app.folderOf(folder), videoOf(title, kGreen)).isEmpty()) {
                testing::harnessFailure("S15.1270: a wallpaper could not be put in the library's folder");
                return;
            }
            settle(*app.window);
            const bool before = listed();
            static_cast<void>(readings.take());
            app.click(buttonNamed(app.root(), QStringLiteral("Rescan")), "Rescan");
            const bool after = waitFor(listed, kWaitMs);
            const bool idle = QThreadPool::globalInstance()->waitForDone(kWaitMs) && settle(*app.window) && QThreadPool::globalInstance()->waitForDone(kWaitMs);
            const int count = readings.take().scans;
            expect(!before && after && idle && count == 1,
                   QStringLiteral("S15.1270: Rescan pressed: %1 listed %2 before and %3 after, in %4 reading(s) (idle %5)").arg(QLatin1String(title)).arg(before).arg(after).arg(count).arg(idle));
        }
        everyScreenSettings(*app.window, false);
        expect(app.tile("river") != nullptr && app.tile("night") != nullptr, QStringLiteral("S15.1270: with the settings closed the library does not show both River and Night"));
    }

    // GOAL: S15.1270, S15.82 -- it tries the import folder's files again too: one whose import failed is imported once the reason is gone.
    // WHY-THIS-SHAPE: the file is dropped while wallpapers/ is read-only, so its import fails; the folder is made writable with no event the
    //       import folder's watch reports, and nothing is imported in ten of its quiet periods, so only the button brings the retry.
    // CONTROL: app/qml/SettingsView.qml, `root.importer.rescan();` deleted (control_batch.sh 2026-12-20, reverted) -> red, "S15.1270: after Rescan the import
    //       is told []".
    if (::geteuid() == 0) {
        notVerified("S15.1270 (the import retried)", "running as root, which can write into a read-only folder");
        return;
    }
    App app(scratch + QStringLiteral("/rescan-import"), {.screens = twoScreens()});
    if (!app.ok()) return;
    const auto package = zipBytes(scratch + QStringLiteral("/rescan.scratch"), videoOf("Dropped", kBlue));
    const QString wallpapers = app.library->directory();
    const bool dropped = package && setMode(wallpapers, 0555) && writeBytes(app.importer->dropDirectory() + QStringLiteral("/x.wpx"), *package);
    app.importer->rescan();
    const bool failed = dropped && waitFor([&] { return !app.importer->problems().isEmpty() && !app.importer->busy(); }, kWaitMs);
    if (!setMode(wallpapers, 0755) || !failed) {
        testing::harnessFailure("S15.1270: x.wpx was not refused beside a read-only wallpapers/");
        return;
    }
    pump(300);
    if (!app.importer->notices().isEmpty() || !app.library->wallpapers().isEmpty()) {
        testing::harnessFailure("S15.1270: the import was retried without Rescan");
        return;
    }
    everyScreenSettings(*app.window, true);
    app.click(buttonNamed(app.root(), QStringLiteral("Rescan")), "Rescan");
    const bool imported = waitFor([&] { return !app.importer->notices().isEmpty() && app.library->wallpapers().size() == 1; }, kWaitMs);
    everyScreenSettings(*app.window, false);
    const int inLibrary = timesShown(viewIn(app.root(), "LibraryView"), QStringLiteral("Dropped"));
    expect(imported && app.importer->notices() == QStringList{QStringLiteral("Imported Dropped.")} && inLibrary == 1,
           QStringLiteral("S15.1270: after Rescan the import is told [%1] and the library shows it %2 time(s)").arg(app.importer->notices().join(u" | ")).arg(inLibrary));
}

// A switch for every scene: what it is called, what it sends, what a refusal says, and where the stand-in daemon and the app keep it.
struct SceneSwitch {
    const char* goal;
    const char* label;
    const char* method;
    const char* notChanged;
    QJsonValue FakeDaemon::* value;
    bool FakeDaemon::* reported;
    ApplyController::Progress (ApplyController::*state)() const;
};

void sceneSwitch(App& app, const SceneSwitch& of) {
    using Progress = ApplyController::Progress;
    FakeDaemon& fake = *app.daemonFake;
    const QString goal = QLatin1String(of.goal) + QStringLiteral(": ");
    const QString method = QString::fromLatin1(of.method);
    everyScreenSettings(*app.window, true);
    QQuickItem* const box = switchNamed(app.root(), of.label);
    if (box == nullptr) {
        expect(false, goal + QStringLiteral("the settings show no \"%1\" switch").arg(QLatin1String(of.label)));
        return;
    }
    const auto shows = [&](const QJsonValue& value, bool reported) {
        fake.*of.value = value;
        fake.*of.reported = reported;
        return readAnew(app) ? valueOf(box) : QStringLiteral("(not read)");
    };
    const auto ended = [&](Progress want) { return waitFor([&] { return (app.applier.get()->*of.state)() == want; }, kWaitMs) && settle(*app.window); };

    // GOAL: P4.452, P4.475 -- the switch shows what the daemon has, whoever set it; with a daemon that has no such setting none is shown,
    //       and it cannot be used.
    // CONTROL: app/qml/SettingsView.qml, control_batch.sh 2026-12-20, each alone, reverted: either row's `known` made `true` -> red, "P4.452: with off, on, no such
    //       setting and on in force the switch shows [off,on,off,on]" and "P4.475: with off, on, no such setting and on in force the switch
    //       shows [off,on,off,on]".
    const QStringList seen{shows(QStringLiteral("off"), true), shows(QStringLiteral("on"), true), shows({}, false), shows(QStringLiteral("on"), true)};
    expect(seen == QStringList{QStringLiteral("off"), QStringLiteral("on"), QStringLiteral("none greyed"), QStringLiteral("on")},
           goal + QStringLiteral("with off, on, no such setting and on in force the switch shows [%1]").arg(seen.join(u',')));

    // GOAL: P4.452, P4.475 -- a click sends the other value once; until the daemon answers the switch shows it and cannot be used, and after
    //       it shows what the daemon has.
    // WHY-THIS-SHAPE: the setter is held, so "until" is a state and not a race; from each value, so a fixed one is seen.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/daemon/daemon_client.cpp, setPictureCompression() always sending "on" -> red, "P4.452: a
    //       click with on in force sent [on]"; app/qml/SettingsView.qml, either row not showing the pending value -> red, "P4.452: a click with on in
    //       force sent [off] (held 1), showed on greyed meanwhile" and "P4.475: a click with on in force sent [off] (held 1), showed on greyed
    //       meanwhile".
    for (const bool on : {true, false}) {
        static_cast<void>(shows(on ? QStringLiteral("on") : QStringLiteral("off"), true));
        const QString other = on ? QStringLiteral("off") : QStringLiteral("on");
        const qsizetype mark = fake.calls.size();
        fake.hold = {method};
        app.click(box, of.label);
        const bool held = waitFor([&] { return fake.held.size() == 1; }, kWaitMs) && settle(*app.window);
        const QString during = valueOf(box);
        fake.hold.clear();
        fake.release();
        const bool done = ended(Progress::Done);
        QStringList sent;
        for (const FakeCall& c : fake.calls.mid(mark)) {
            if (c.member == method) sent.append(c.args.value(0).toString());
        }
        expect(held && during == other + u" greyed" && done && valueOf(box) == other && sent == QStringList{other},
               goal + QStringLiteral("a click with %1 in force sent [%2] (held %3), showed %4 meanwhile; done %5, then %6")
                   .arg(on ? u"on" : u"off", sent.join(u',')).arg(held).arg(during).arg(done).arg(valueOf(box)));
    }

    // GOAL: P4.452, P4.475, P4.435 -- a change refused says why at the switch, which shows the daemon's value again; one refused after the
    //       settings were closed says so across the window, until Dismiss.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/SettingsView.qml, either row given no message -> red, "P4.452: a refused change (failed 1) is
    //       said 0 at it" and "P4.475: a refused change (failed 1) is said 0 at it"; app/qml/Main.qml, the bar without either's -> red, "P4.452:
    //       refused late, it is said 0 before, 0 after" and "P4.475: refused late, it is said 0 before, 0 after".
    static_cast<void>(shows(QStringLiteral("on"), true));
    fake.refuse.insert(method, kRefusal);
    app.click(box, of.label);
    const bool failed = ended(Progress::Failed);
    const QString at = saidAt(app, of.label, QString::fromLatin1(of.notChanged));
    expect(failed && at == u"1 at it, 1 in all" && valueOf(box) == u"on",
           goal + QStringLiteral("a refused change (failed %1) is said %2, the switch %3").arg(failed).arg(at, valueOf(box)));
    fake.refuse.clear();
    const QString late = saidLate(app, method, QString::fromLatin1(of.notChanged), [&] { app.click(box, of.label); });
    expect(late == kSaidLate, goal + QStringLiteral("refused late, it is said %1").arg(late));
}

void sceneSwitches(App& app) {
    sceneSwitch(app, {"P4.452", "Compress pictures", "SetPictureCompression", "Picture compression was not changed.", &FakeDaemon::pictureCompression,
                      &FakeDaemon::reportsPictureCompression, &ApplyController::pictureCompressionState});
    sceneSwitch(app, {"P4.475", "Show the music playing", "SetMediaIntegration", "Whether scenes show the music playing was not changed.", &FakeDaemon::mediaIntegration,
                      &FakeDaemon::reportsMediaIntegration, &ApplyController::mediaIntegrationState});
}

void picturesNote(App& app) {
    // GOAL: P4.451 -- the note why a scene's pictures are not compressed stands in the panel at that scene while the chosen screen shows it and
    //       the daemon gives one; not once it gives none.
    // CONTROL: app/qml/WallpaperPanel.qml, the note given no text (control_batch.sh 2026-12-20, reverted) -> red, "P4.451: at the scene the note reads []".
    FakeDaemon& fake = *app.daemonFake;
    const int dp1 = fake.outputs.value(QStringLiteral("DP-1"), -1);
    if (dp1 < 0 || !app.library->select(steamItemFolder(app.steam) + QStringLiteral("/3001"))) {
        testing::harnessFailure("P4.451: the scene could not be opened with DP-1 chosen");
        return;
    }
    fake.screens.insert(dp1, FakeDaemon::Shown{QStringLiteral("scene"), app.library->selectedWallpaper().assetPath, {}});
    const auto noted = [&](const QJsonObject& says) {
        fake.wallpaperExtras.insert(dp1, QJsonObject{{QStringLiteral("scene"), says}});
        QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
        const QQuickItem* label = readAnew(app) ? labelStarting(panel, QStringLiteral("This screen shows the scene's pictures uncompressed")) : nullptr;
        return label != nullptr ? label->property("text").toString() : QString();
    };
    const QString given = noted({{QStringLiteral("pictures_not_compressed"), QStringLiteral("no memory")}});
    // As of a scene the daemon has built; without any field it would be one it has not.
    const QString gone = noted({{QStringLiteral("moving"), true}});
    expect(given.endsWith(u"no memory") && gone.isEmpty(), QStringLiteral("P4.451: at the scene the note reads [%1], and after [%2]").arg(given, gone));
}

void gapNotes(App& app) {
    // GOAL (P4.657): the panel says what a scene misses: the sentence and the storage note one under the other, above "This wallpaper", and the settings note under that and above the first setting; a long sentence whole, over several lines; none of them once there is nothing to say.
    // WHY-THIS-SHAPE: read from the window, by where each text stands in it: the applier's words alone would pass with none of them shown.
    // CONTROL: control_batch.sh 2026-12-24 (T76b), each restored green, --phase gapNotes, app/qml/WallpaperPanel.qml: any of the three given no text (p_sentence, p_storage, p_settings) -> "FAIL: P4.657: the notes stand at ..."; the storage note put with the settings' (p_place) -> the same; app/qml/style/InfoNote.qml of one line (p_line) -> "FAIL: P4.657: a long sentence
    //       ..."; app/daemon/daemon_client.cpp the notes' fields not read (p_read) -> the first.
    FakeDaemon& fake = *app.daemonFake;
    const int dp1 = fake.outputs.value(QStringLiteral("DP-1"), -1);
    if (dp1 < 0 || !app.library->select(steamItemFolder(app.steam) + QStringLiteral("/3002"))) {
        testing::harnessFailure("P4.657: the scene could not be opened with DP-1 chosen");
        return;
    }
    fake.screens.insert(dp1, FakeDaemon::Shown{QStringLiteral("scene"), app.library->selectedWallpaper().assetPath, {}});
    QString sentence = QStringLiteral("partly supported, not drawn yet: ");
    for (int i = 0; i < 40; ++i) sentence += QStringLiteral("some thing %1, ").arg(i);
    sentence += QStringLiteral("and the last");
    const QString storage = QStringLiteral("What you move is forgotten"), settings = QStringLiteral("Some of its settings");
    // The texts looked for, from the top down, those shown; and the sentence's.
    const QQuickItem* long_ = nullptr;
    const auto standing = [&](const QJsonObject& says) {
        fake.wallpaperExtras.insert(dp1, QJsonObject{{QStringLiteral("scene"), says}});
        if (!readAnew(app)) return QStringLiteral("(not read)");
        QQuickItem* const panel = viewIn(app.root(), "WallpaperPanel");
        // The words themselves, not the note around them, which has the same text.
        const auto words = allInheriting(panel, "QQuickText");
        const auto found = std::ranges::find_if(words, [](const QQuickItem* item) { return item->isVisible() && item->property("text").toString().startsWith(u"Partly supported"); });
        long_ = found != words.end() ? *found : nullptr;
        QMap<double, QString> at;
        for (const auto& [starts, name] : {std::pair{QStringLiteral("Partly supported"), "sentence"}, {storage, "storage"}, {QStringLiteral("This wallpaper"), "heading"}, {settings, "settings"}, {QStringLiteral("Glow"), "first"}}) {
            if (const QQuickItem* const label = labelStarting(panel, starts)) at.insert(sceneRect(label).top(), QString::fromLatin1(name));
        }
        return QStringList(at.values()).join(u',');
    };
    const QString given = standing({{QStringLiteral("partly_supported"), sentence}, {QStringLiteral("choices_forgotten"), storage}, {QStringLiteral("settings_left_out"), settings}});
    const QString shown = long_ != nullptr ? long_->property("text").toString() : QString();
    const bool whole = long_ != nullptr && !long_->property("truncated").toBool() && long_->property("lineCount").toInt() > 3 && long_->height() + 1 >= long_->property("contentHeight").toDouble();
    const QString gone = standing({{QStringLiteral("partly_supported"), QString()}});
    expect(given == u"sentence,storage,heading,settings,first" && gone == u"heading,first", QStringLiteral("P4.657: the notes stand at [%1], and with nothing to say [%2]").arg(given, gone));
    expect(whole && shown == u'P' + sentence.mid(1) + u'.', QStringLiteral("P4.657: a long sentence is shown whole %1: %2").arg(whole).arg(shown));

    // GOAL (P4.658): the settings note of an item whose project.json has a setting of a kind the app does not know is there before any screen shows it.
    // CONTROL: control_batch.sh 2026-12-24 (T76b), restored green, --phase gapNotes, app/daemon/apply_controller.cpp settingsLeftOutNotice() not asking the item (p_item) -> "FAIL: P4.658: ...".
    fake.wallpaperExtras.clear();
    const bool other = app.library->select(steamItemFolder(app.steam) + QStringLiteral("/3003"));
    const QString before = standing({});
    expect(other && before == u"heading,settings,first", QStringLiteral("P4.658: before a screen shows the item its page has [%1]").arg(before));
}

void ownPicture(App& app) {
    // GOAL (P4.683): a scene's picture setting in the panel shows the name of the file chosen for it, sends its path to the service, and has a button back to
    //       the wallpaper's own, which is sent too and leaves no name there.
    // WHY-THIS-SHAPE: chosen as the user does, by "Choose…" and the Open of the window that lists the files, and read from the row. Going back is seen in what the
    //       service holds afterwards, whichever way "none" is written.
    // CONTROL: control_batch.sh 2026-12-26 (T78b), each red on its own line and restored green, --phase ownPicture, app/qml/WallpaperPanel.qml: the row's name left empty (win_name) -> "P4.683: the file chosen
    //       was sent 1 ..., its name shown before 0, after 0"; takePicture() keeping the file to itself (win_send) -> "... was sent 0"; the button back doing nothing (win_back) -> "...
    //       going back was sent 0".
    FakeDaemon& fake = *app.daemonFake;
    const QString key = QStringLiteral("scene.card"), name = QStringLiteral("my holiday.gif"), file = app.steam + u'/' + name;
    const int dp1 = fake.outputs.value(QStringLiteral("DP-1"), -1);
    if (!writeBytes(file, "a picture") || dp1 < 0 || !app.library->select(steamItemFolder(app.steam) + QStringLiteral("/3004"))) {
        testing::harnessFailure("P4.683: the scene could not be opened with DP-1 chosen, or the file not written");
        return;
    }
    fake.wallpapers.insert(dp1);
    fake.screens.insert(dp1, FakeDaemon::Shown{QStringLiteral("scene"), app.library->selectedWallpaper().assetPath, {}});
    if (!readAnew(app)) return testing::harnessFailure("P4.683: the service was not read again");
    const auto row = [&] { return rowNamed(viewIn(app.root(), "WallpaperPanel"), QStringLiteral("Card")); };
    const auto named = [&] { return settle(*app.window) && row() != nullptr && textsUnder(row()).contains(name); };
    const auto holds = [&] { return fake.screens.value(dp1).properties.value(key).toString(); };
    if (row() == nullptr) return expect(false, QStringLiteral("P4.683: the panel has no row for the picture setting"));
    const bool before = named();
    QObject* dialog = nullptr;
    for (QObject* child : app.window->findChildren<QObject*>()) {
        if (child->inherits("QQuickFileDialog") && child->property("title").toString().contains(u"picture or video")) dialog = child;
    }
    if (dialog != nullptr) dialog->setProperty("selectedFile", QUrl::fromLocalFile(file));
    app.click(buttonNamed(row(), QStringLiteral("Choose…")), "Choose…");
    const auto openButton = [&]() -> QQuickItem* {
        for (QWindow* one : QGuiApplication::allWindows()) {
            auto* const window = qobject_cast<QQuickWindow*>(one);
            if (window == nullptr || !window->isVisible()) continue;
            QQuickItem* const button = buttonNamed(window->contentItem(), QStringLiteral("Open"));
            if (button != nullptr && button->isEnabled()) return button;
        }
        return nullptr;
    };
    // No desktop portal is on this bus, so the window is Qt's.
    if (dialog == nullptr || !waitFor([&] { return dialog->property("visible").toBool() && openButton() != nullptr; }, kWaitMs)) {
        expect(false, QStringLiteral("P4.683: \"Choose…\" opened no window with the file to pick (there is one %1)").arg(dialog != nullptr));
        return;
    }
    settle(*openButton()->window());
    clickOn(*openButton()->window(), openButton());
    const bool sent = waitFor([&] { return holds() == file; }, kWaitMs);
    const bool chosen = named();
    expect(!before && sent && chosen, QStringLiteral("P4.683: the file chosen was sent %1 (the service holds \"%2\"), its name shown before %3, after %4: [%5]")
                                          .arg(sent).arg(holds()).arg(before).arg(chosen).arg(textsUnder(row()).join(u'|')));
    QQuickItem* const back = buttonNamed(row(), QStringLiteral("Back to the wallpaper's own"));
    if (back == nullptr) return expect(false, QStringLiteral("P4.683: the row has no button back to the wallpaper's own"));
    app.click(back, "the button back");
    const bool taken = waitFor([&] { return holds().isEmpty(); }, kWaitMs);
    expect(taken && !named(), QStringLiteral("P4.683: going back was sent %1 (the service holds \"%2\"), the row then reads [%3]").arg(taken).arg(holds(), textsUnder(row()).join(u'|')));
}

void presets(App& app) {
    using Progress = ApplyController::Progress;
    FakeDaemon& fake = *app.daemonFake;
    everyScreenSettings(*app.window, true);
    QQuickItem* const row = rowNamed(app.root(), QStringLiteral("Preset"));
    if (row == nullptr || buttonNamed(row, QStringLiteral("Medium")) == nullptr) {
        expect(false, QStringLiteral("P4.432: the settings show no \"Preset\" with a Medium to pick (the setting %1)").arg(row != nullptr));
        return;
    }
    // The preset shown chosen, what its note says where there is none, and whether another can be picked.
    const auto shows = [&] {
        settle(*app.window);
        QStringList out;
        for (const QQuickItem* one : allInheriting(row, "QQuickAbstractButton")) {
            if (one->isVisible() && one->property("checked").toBool()) out.append(one->property("text").toString());
        }
        if (timesShown(row, QStringLiteral("None of these is in force.")) > 0) out.append(QStringLiteral("none said"));
        return out.join(u'+') + (buttonNamed(row, QStringLiteral("Medium"))->isEnabled() ? u"" : u" greyed");
    };
    const auto inForce = [&](int rate, const char* postProcessing) {
        fake.frameRate = rate;
        fake.postProcessing = QString::fromLatin1(postProcessing);
        return readAnew(app);
    };

    // GOAL: P4.432 -- the preset shown is the one the frame rate and the post-processing in force come to, "None of these is in force" for
    //       any other pair; with a daemon that has no post-processing none can be picked.
    // WHY-THIS-SHAPE: the pairs are put in force at the daemon and written out here. Two of them differ from a preset in the
    //       rate alone and two in the post-processing alone.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: shared/scene_quality_setting.h, presetOf() comparing the rate alone -> red, "P4.432:
    //       the presets shown are [Low,Low,High,Ultra,High,Low,Ultra,none said]"; app/qml/SettingsView.qml, the note not saying there is none -> red, "P4.432: the
    //       presets shown are [Low,Medium,High,Ultra,,,,]"; the choice usable whatever the daemon knows -> red, "P4.432: with a daemon that has no
    //       post-processing the presets shown are []".
    QStringList got;
    for (const auto& [rate, glow] : {std::pair{15, "disabled"}, {15, "enabled"}, {25, "enabled"}, {30, "ultra"}, {25, "ultra"}, {15, "ultra"},
                                     {30, "enabled"}, {60, "ultra"}}) {
        got.append(inForce(rate, glow) ? shows() : QStringLiteral("(not read)"));
    }
    const QString none = QStringLiteral("none said");
    expect(got == QStringList{QStringLiteral("Low"), QStringLiteral("Medium"), QStringLiteral("High"), QStringLiteral("Ultra"), none, none, none, none},
           QStringLiteral("P4.432: the presets shown are [%1]").arg(got.join(u',')));
    fake.reportsSceneQuality = false;
    const QString older = inForce(25, "ultra") ? shows() : QStringLiteral("(not read)");
    fake.reportsSceneQuality = true;
    expect(older == u" greyed", QStringLiteral("P4.432: with a daemon that has no post-processing the presets shown are [%1]").arg(older));

    // GOAL: P4.432 -- picking one sends its name, once; it shows chosen at once, and cannot be changed until the daemon has answered.
    // WHY-THIS-SHAPE: clicked, and the call held, so what shows meanwhile is a state and not a race; from no preset in force.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/daemon/daemon_client.cpp, setPreset() always sending low -> red, "P4.432: picking Medium (held
    //       1) sent [SetPreset low]"; app/qml/SettingsView.qml, the pending one not shown -> red, "P4.432: picking Medium (held 1) sent [SetPreset
    //       medium], showed none said greyed meanwhile".
    static_cast<void>(inForce(60, "ultra"));
    const qsizetype mark = fake.calls.size();
    fake.hold = {QStringLiteral("SetPreset")};
    app.click(buttonNamed(row, QStringLiteral("Medium")), "Medium");
    const bool held = waitFor([&] { return fake.held.size() == 1; }, kWaitMs);
    const QString during = shows();
    fake.hold.clear();
    fake.release();
    const bool set = waitFor([&] { return app.applier->presetState() == Progress::Done; }, kWaitMs);
    const QString after = shows();
    QStringList sent;
    for (const FakeCall& c : fake.calls.mid(mark)) {
        if (c.member.startsWith(u"Set")) {
            sent.append(c.member + u' ' + c.args.value(0).toString());
        }
    }
    expect(held && set && sent == QStringList{QStringLiteral("SetPreset medium")} && during == u"Medium greyed" && after == u"Medium",
           QStringLiteral("P4.432: picking Medium (held %1) sent [%2], showed %3 meanwhile; done %4, then %5").arg(held).arg(sent.join(u','), during).arg(set).arg(after));

    // GOAL: P4.432, P4.435 -- a preset refused says so at its setting, with the reason, and the one in force shows chosen, not the one
    //       picked; refused once the settings are closed, the window says so across its bottom, until Dismiss.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/SettingsView.qml, the row's `failure` made "" -> red, "P4.432: Ultra refused (failed 1) is said 0 at it";
    //       app/qml/style/SegmentedChoice.qml, the pressed one left chosen -> red, "P4.432: Ultra refused (failed 1) is said 1 at it, 1 in all, showing
    //       Medium+Ultra"; app/qml/Main.qml, the bar without presetMessage -> red, "P4.432: refused late, it is said 0 before, 0 after".
    fake.refuse.insert(QStringLiteral("SetPreset"), kRefusal);
    app.click(buttonNamed(row, QStringLiteral("Ultra")), "Ultra");
    const bool failed = waitFor([&] { return app.applier->presetState() == Progress::Failed; }, kWaitMs);
    const QString at = saidAt(app, "Preset", QStringLiteral("The preset was not set."));
    expect(failed && at == u"1 at it, 1 in all" && shows() == u"Medium", QStringLiteral("P4.432: Ultra refused (failed %1) is said %2, showing %3").arg(failed).arg(at, shows()));
    fake.refuse.clear();
    const QString late = saidLate(app, QStringLiteral("SetPreset"), QStringLiteral("The preset was not set."), [&] { app.click(buttonNamed(row, QStringLiteral("Low")), "Low"); });
    expect(late == kSaidLate, QStringLiteral("P4.432: refused late, it is said %1").arg(late));
}

// P4.435: the settings for scenes, and how a change of one that fails is told.
void sceneSettings(App& app) {
    using Progress = ApplyController::Progress;
    FakeDaemon& fake = *app.daemonFake;
    otherAppChoice(app, {"P4.435", "Post-processing", "SetPostProcessing", "Post-processing was not changed.", &FakeDaemon::postProcessing,
                         &FakeDaemon::reportsSceneQuality, &ApplyController::postProcessingState,
                         {{"disabled", "Disabled"}, {"enabled", "Enabled"}, {"ultra", "Ultra"}}, namesIn(kPostProcessing)});
    otherAppChoice(app, {"P4.435", "Texture resolution", "SetTextureResolution", "The texture resolution was not changed.",
                         &FakeDaemon::textureResolution, &FakeDaemon::reportsSceneQuality, &ApplyController::textureResolutionState,
                         {{"high_quality", "High Quality"}, {"high_performance", "High Performance"}, {"automatic", "Automatic"}},
                         namesIn(kTextureResolutions)});
    everyScreenSettings(*app.window, true);
    QQuickItem* const glow = boxNamed(app.root(), "Post-processing");
    QQuickItem* const textures = boxNamed(app.root(), "Texture resolution");
    if (glow == nullptr || textures == nullptr) {
        return;
    }
    const auto shown = [&](const char* text) { return timesShown(app.root(), QString::fromUtf8(text)); };

    // GOAL: P4.435 -- a change that fails while the settings are open says so there, once, and no more after they are closed;
    //       one answered after they were closed says so in the main window, and once only when they are opened again.
    // WHY-THIS-SHAPE: every shown text holding the reason is counted over the whole window, so the same sentence in both
    //       places at once, or left behind, shows. The late answer is held until the settings are closed.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: in app/qml/SettingsView.qml, the message given to the other setting's row -> red,
    //       "P4.435: a failure (1) with the settings open is shown 1 time(s), at its setting 0"; in app/qml/Main.qml, closing them not forgetting
    //       the failures -> red, "P4.435: a failure (1) with the settings open is shown 1 time(s), at its setting 1, after closing them 1"; the bar
    //       shown with the settings open too -> red, "P4.435: a failure (1) with the settings open is shown 2 time(s)"; the bar without this
    //       setting's message -> red, "P4.435: a failure (1) that came with the settings closed is shown 0 time(s)".
    const auto failed = [&] { return waitFor([&] { return app.applier->postProcessingState() == Progress::Failed; }, kWaitMs) && settle(*app.window); };
    fake.refuse.insert(QStringLiteral("SetPostProcessing"), {QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("first reason")});
    chooseEntry(glow, 0);
    const bool failedOpen = failed();
    const int whileOpen = shown("first reason");
    const int atItsSetting = timesShown(rowNamed(app.root(), QStringLiteral("Post-processing")), QStringLiteral("first reason"));
    everyScreenSettings(*app.window, false);
    const int onceClosed = shown("first reason");
    fake.refuse.clear();
    fake.hold = {QStringLiteral("SetPostProcessing")};
    everyScreenSettings(*app.window, true);
    chooseEntry(glow, 0);
    const bool held = waitFor([&] { return fake.held.size() == 1; }, kWaitMs);
    everyScreenSettings(*app.window, false);
    fake.refuseAt(0, QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("second reason"));
    fake.hold.clear();
    const bool failedLate = held && failed();
    const int inWindow = shown("second reason");
    everyScreenSettings(*app.window, true);
    const int openedAgain = shown("second reason");
    everyScreenSettings(*app.window, false);
    const int inTheEnd = shown("second reason");
    expect(failedOpen && whileOpen == 1 && atItsSetting == 1 && onceClosed == 0,
           QStringLiteral("P4.435: a failure (%1) with the settings open is shown %2 time(s), at its setting %3, after closing them %4")
               .arg(failedOpen).arg(whileOpen).arg(atItsSetting).arg(onceClosed));
    expect(failedLate && inWindow == 1 && openedAgain == 1 && inTheEnd == 0,
           QStringLiteral("P4.435: a failure (%1) that came with the settings closed is shown %2 time(s), once opened %3, closed again %4")
               .arg(failedLate).arg(inWindow).arg(openedAgain).arg(inTheEnd));

    // GOAL: P4.435 -- a texture change not answered in time says so without saying it was not changed, and the selector can
    //       be used and shows the daemon's value; the answer, when it comes, replaces that: the new value, or the reason.
    // WHY-THIS-SHAPE: the app's wait is its own setting (DaemonTimeouts::texturesMs), longer here than the usual answer takes
    //       and shorter than a test's patience. Nothing reads the daemon's status while the answer is out.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted, in app/daemon/apply_controller.cpp: the timer never
    //       started -> red, "P4.435: a texture change unanswered in time (0)"; its sentence saying "was not changed"
    //       -> red, "P4.435: a texture change unanswered in time (1) says so 0"; an answer after it passed over -> red, "P4.435: a
    //       late yes (0)".
    everyScreenSettings(*app.window, true);
    const char* const kLate = "The WallpaperX service has not finished changing the texture resolution: it is still at it, or it does not answer.";
    const auto late = [&](int choice) {
        fake.hold = {QStringLiteral("SetTextureResolution")};
        chooseEntry(textures, choice);
        return waitFor([&] { return fake.held.size() == 1 && app.applier->textureResolutionState() == Progress::Failed; }, kWaitMs) && settle(*app.window);
    };
    fake.textureResolution = QStringLiteral("automatic");
    if (!readAnew(app) || valueOf(textures) != u"\"Automatic\"") {
        testing::harnessFailure("P4.435: automatic never reached the window");
        return;
    }
    const bool late1 = late(1);
    const bool said = shown(kLate) == 1 && shown("The texture resolution was not changed") == 0;
    const QString meanwhile = valueOf(textures);
    fake.hold.clear();
    fake.release();
    const bool yes = waitFor([&] { return app.applier->textureResolutionState() == Progress::Done; }, kWaitMs) && settle(*app.window);
    const bool replaced = shown(kLate) == 0 && valueOf(textures) == u"\"High Performance\"";
    const bool late2 = late(0);
    fake.refuseAt(0, QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("monitor 1 has no room"));
    fake.hold.clear();
    const bool no = waitFor([&] { return shown("monitor 1 has no room") == 1; }, kWaitMs);
    const bool reason = shown("The texture resolution was not changed.") == 1 && shown(kLate) == 0;
    expect(late1 && said && meanwhile == u"\"Automatic\"",
           QStringLiteral("P4.435: a texture change unanswered in time (%1) says so %2; the selector shows %3")
               .arg(late1).arg(said).arg(meanwhile));
    expect(yes && replaced && late2 && no && reason,
           QStringLiteral("P4.435: a late yes (%1) replaces the sentence with the new value %2; a late no (%3, %4) with its reason %5")
               .arg(yes).arg(replaced).arg(late2).arg(no).arg(reason));
}

void settingsWheel(App& app) {
    // GOAL: P4.436 -- the wheel over a selector of these settings scrolls them and changes nothing, and sideways neither.
    // WHY-THIS-SHAPE: a selector of this style takes the wheel only where it is told to, so it is told, and is given the same
    //       event itself first: it must change then, or its keeping still under the page's says nothing.
    // CONTROL: app/qml/WheelScroll.qml, control_batch.sh 2026-12-20, reverted: the wheel's area put under the controls -> red, "P4.436: the wheel over a
    //       selector scrolls the settings".
    FakeDaemon& fake = *app.daemonFake;
    everyScreenSettings(*app.window, true);
    app.window->resize(800, 420);
    const bool small = waitFor([&] { return app.window->height() == 420; }, kWaitMs) && settle(*app.window);
    QQuickItem* const textures = boxNamed(app.root(), "Texture resolution");
    QQuickItem* const view = textures != nullptr ? scrolledBy(textures) : nullptr;
    const double room = view != nullptr ? view->property("contentHeight").toDouble() - view->height() : 0;
    if (!small || room < 130 || !bringIntoView(view, textures)) {
        expect(false, QStringLiteral("P4.436: the settings do not scroll in a small window (room %1)").arg(room));
        return;
    }
    const auto scrolled = [&] { return view->property("contentY").toDouble(); };
    const auto index = [&] { return textures->property("currentIndex").toInt(); };
    const auto landed = [&] {
        return waitFor([&] { return app.applier->textureResolutionState() != ApplyController::Progress::Working; }, kWaitMs) && settle(*app.window);
    };
    textures->setProperty("wheelEnabled", true);
    chooseEntry(textures, 2);
    landed();
    wheelInto(textures, QPoint(0, 120));
    const bool takes = landed() && index() == 1;
    wheelInto(textures, QPoint(120, 0));
    const bool takesSideways = landed() && index() != 1;
    chooseEntry(textures, 1);
    landed();
    const auto wheeled = [&](QPoint angle) {
        bringIntoView(view, textures);
        const qsizetype before = fake.calls.size();
        const double from = scrolled();
        wheelOver(*app.window, textures, angle);
        const double moved = from - scrolled();
        const bool kept = landed() && index() == 1;
        const bool nothing = std::ranges::none_of(fake.calls.mid(before), [](const FakeCall& c) { return c.member.startsWith(u"Set"); });
        return std::tuple(moved, kept, nothing);
    };
    const auto [moved, kept, nothing] = wheeled(QPoint(0, 120));
    // Whatever the first wheel did to it, from the same value again.
    chooseEntry(textures, 1);
    landed();
    const auto [movedSideways, keptSideways, nothingSideways] = wheeled(QPoint(120, 0));
    textures->setProperty("wheelEnabled", false);
    if (!takes || !takesSideways) {
        testing::harnessFailure("P4.436: the selector does not take the wheel given to it, so nothing was graded");
        return;
    }
    expect(moved > 20 && kept && nothing,
           QStringLiteral("P4.436: the wheel over a selector scrolls the settings %1 px, keeps its value %2 and sends nothing %3").arg(moved).arg(kept).arg(nothing));
    expect(movedSideways == 0 && keptSideways && nothingSideways,
           QStringLiteral("P4.436: the sideways wheel over a selector scrolls the settings %1 px, keeps its value %2 and sends nothing %3").arg(movedSideways).arg(keptSideways).arg(nothingSideways));
}

// The colour a switch is drawn in while on, and the accent a popup's controls take.
QString trackColour(const QQuickItem* toggle) {
    const auto* track = toggle != nullptr ? toggle->property("indicator").value<QQuickItem*>() : nullptr;
    return track != nullptr ? track->property("color").value<QColor>().name() : QStringLiteral("(none)");
}
QString accentIn(QObject* popup) {
    if (popup == nullptr || qmlContext(popup) == nullptr) return QStringLiteral("(none)");
    QQmlExpression accent(qmlContext(popup), popup, QStringLiteral("palette.accent"));
    return accent.evaluate().value<QColor>().name();
}

void settingsRed(App& app) {
    // GOAL: S15.1283 -- the settings for every screen are drawn in the logo's red (#ff4d6d), their question before a heavier frame rate too;
    //       the panel, on the chosen screen's wallpaper, and its own question keep that one's colour, the window's, also once they are closed.
    // WHY-THIS-SHAPE: a switch that is on is drawn in the accent, so its track is read in both places; the question opens on the window's
    //       overlay, outside the settings, so its own accent is read for each selector that asks it. The window's colour is checked not to be
    //       the red, or the panel's could not tell.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/SettingsView.qml's `palette.accent` deleted -> red, "S15.1283:
    //       in the settings a switch is drawn"; app/qml/FrameRateChoice.qml's question without `palette.accent: root.palette.accent` ->
    //       red, "S15.1283: in the settings a switch is drawn #ff4d6d and their question "; app/qml/Main.qml's `accent` made
    //       `Theme.logoRed` -> red, "S15.1283: the window's colour is #ff4d6d"; the panel's palette.accent made so -> red, "S15.1283: the
    //       window's colour is".
    const QString red = QStringLiteral("#ff4d6d");
    // Theme.unknownAccent, until the chosen screen's picture is read.
    if (!waitFor([&] { return app.window->property("accent").value<QColor>().name() != u"#cfd3d9"; }, kWaitMs) || !settle(*app.window)) {
        testing::harnessFailure("S15.1283: the colour of the chosen screen's wallpaper never came");
        return;
    }
    QQuickItem* const own = switchNamed(app.root(), "Sound on this screen");
    QQuickItem* const ownBox = boxNamed(app.root(), "Frame rate");
    const QString windowColour = app.window->property("accent").value<QColor>().name();
    const QString inPanel = trackColour(own);
    const QString panelQuestion = accentIn(ownBox != nullptr ? RateBoxes::questionOf(ownBox) : nullptr);
    everyScreenSettings(*app.window, true);
    QQuickItem* const every = switchNamed(app.root(), "Sound on every screen");
    QQuickItem* const everyBox = boxNamed(app.root(), "Frame rate");
    const QString inSettings = trackColour(every);
    const QString settingsQuestion = accentIn(everyBox != nullptr ? RateBoxes::questionOf(everyBox) : nullptr);
    everyScreenSettings(*app.window, false);
    const QString after = trackColour(own);
    const bool on = own != nullptr && every != nullptr && own->property("checked").toBool() && every->property("checked").toBool();
    expect(on && windowColour != red && inPanel == windowColour && panelQuestion == windowColour && after == windowColour,
           QStringLiteral("S15.1283: the window's colour is %1; in the panel a switch that is on (%2) is drawn %3 and its question %4, and %5 once the "
                          "settings are closed").arg(windowColour).arg(on).arg(inPanel, panelQuestion, after));
    expect(inSettings == red && settingsQuestion == red,
           QStringLiteral("S15.1283: in the settings a switch is drawn %1 and their question %2, not the logo's %3").arg(inSettings, settingsQuestion, red));
}

// P4.419, P4.420: the line that asks to restart Plasma. No systemd is on this bus, so a restart fails at once.
void plasmaNotice(Window& w, QQuickItem* root, FakeDaemon& fake, PlasmaUpdate& update) {
    const QString ask = QStringLiteral("Restart Plasma to finish the update. The panels and the desktop disappear for a few seconds, then come back.");
    const auto shown = [&] {
        static_cast<void>(settle(w.window));
        return QStringLiteral("%1 message(s), button %2").arg(timesShown(root, ask)).arg(buttonNamed(root, QStringLiteral("Restart Plasma")) != nullptr);
    };
    const auto after = [&](const char* answer, PlasmaUpdate::State state) {
        fake.plasmaPlugin = QString::fromLatin1(answer);
        update.check();
        return waitFor([&] { return update.state() == state; }, kWaitMs) ? shown() : QStringLiteral("(state never came)");
    };
    // GOAL: P4.419, S15.1266 -- the window shows the message, once, and the button while the plugin loaded is outdated, and neither
    //       before nor once it is current.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-20, reverted: the bar's `visible` made `true` -> red, "P4.419: the window
    //       shows [1 message(s), button 1]".
    const QString before = shown();
    const QString outdated = after("outdated", PlasmaUpdate::State::OutOfDate);
    const QString current = after("current", PlasmaUpdate::State::UpToDate);
    const QString nothing = QStringLiteral("0 message(s), button 0");
    expect(before == nothing && outdated == u"1 message(s), button 1" && current == nothing,
           QStringLiteral("P4.419: the window shows [%1], outdated [%2], current [%3]").arg(before, outdated, current));

    // GOAL: P4.419, P4.420 -- a click on the button starts the restart, and one that fails shows why, the command to run by
    //       hand and "Try again", each once.
    // CONTROL: app/qml/Main.qml, control_batch.sh 2026-12-20, each alone, reverted: the button's onClicked made `{}` -> red, "P4.420: the click
    //       led to a failure 0"; the bar with the command never shown -> red, "P4.420: the click led to a failure 1, its reason shown 1
    //       time(s), "Try again" 1, the command """.
    static_cast<void>(after("outdated", PlasmaUpdate::State::OutOfDate));
    QQuickItem* const button = buttonNamed(root, QStringLiteral("Restart Plasma"));
    if (button != nullptr) clickOn(w.window, button);
    const bool failed = waitFor([&] { return update.state() == PlasmaUpdate::State::Failed; }, kWaitMs);
    static_cast<void>(settle(w.window));
    const int why = update.message().isEmpty() ? 0 : timesShown(root, update.message());
    const bool again = buttonNamed(root, QStringLiteral("Try again")) != nullptr;
    QString command;
    for (QQuickItem* field : allInheriting(root, "QQuickTextField")) {
        if (field->isVisible() && field->property("readOnly").toBool()) command = field->property("text").toString();
    }
    expect(failed && why == 1 && again && command == u"systemctl --user restart plasma-plasmashell.service",
           QStringLiteral("P4.420: the click led to a failure %1, its reason shown %2 time(s), \"Try again\" %3, the command \"%4\"")
               .arg(failed).arg(why).arg(again).arg(command));
    static_cast<void>(after("current", PlasmaUpdate::State::UpToDate));
}

} // namespace

int main(int argc, char* argv[]) {
    wallpaperx::testing::g_testName = "main_window";
    // Before the QGuiApplication, whose platform theme may connect to the session bus.
    if (const auto refused = refuseUnlessUnderDbusRunSession()) {
        return *refused;
    }
    QTemporaryDir scratchDir;
    if (!scratchDir.isValid()) {
        notVerified(kGoals, "no temporary folder could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    const QString scratch = scratchDir.path();
    isolateXdg(scratch);
    // Set here, not only by ctest: a run by hand must never open a window on the desktop.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    g_qtHandler = qInstallMessageHandler(skipWithoutPlatform);
    QGuiApplication app(argc, argv);
    qInstallMessageHandler(g_qtHandler);
    // Each phase closes its window.
    QGuiApplication::setQuitOnLastWindowClosed(false);
    // As main.cpp: the tooltips every control shares are the style's.
    QQuickStyle::setStyle(QStringLiteral("WallpaperXStyle"));
    if (const auto refused = refuseUnlessPrivateBus()) {
        return *refused;
    }

    // The window: what it shows, opens, says and closes.
    const std::pair<const char*, void (*)(const QString&)> windowPhases[] = {
        {"screenFollowed", screenFollowed},       {"openingChangesNothing", openingChangesNothing},
        {"screenAskedFor", screenAskedFor},
        {"doubleClick", doubleClick},             {"importOpens", importOpens},
        {"importWindow", importWindow},           {"droppedFiles", droppedFiles},
        {"panelColour", panelColour},
        {"importMessages", importMessages},       {"unlistedMessage", unlistedMessage},
        {"screenFailureOnce", screenFailureOnce}, {"settingsScreen", settingsScreen},
        {"settingsKeepPlace", settingsKeepPlace}, {"resizedInPlace", resizedInPlace},
        {"windowButtons", windowButtons},        {"emptyParts", emptyParts},
        {"panelWidth", panelWidth},               {"screensFit", screensFit},
        {"mirrorWords", mirrorWords},             {"wallpapersInView", wallpapersInView},
        {"percentInName", percentInName},         {"setOnScreen", setOnScreen},
        {"everyScreen", everyScreen},             {"everyScreenRefused", everyScreenRefused},
        {"lookDuringSet", lookDuringSet},
    };
    for (const auto& [name, phase] : windowPhases) {
        runPhase(name, [&] { phase(scratch); });
    }

    // The settings: those for every screen, and the chosen screen's own in the panel.
    const auto settingsPhase = [&](const char* name, void (*phase)(App&), const std::function<void(Given&)>& with = {}) {
        runPhase(name, [&] {
            Given given = settingsWindow();
            if (with) with(given);
            App app(scratch + u'/' + QString::fromLatin1(name), given);
            if (app.ok()) phase(app);
        });
    };
    const auto withScene = [](Given& given) { given.items = {{QStringLiteral("3001"), sceneItem(QStringLiteral("Night"))}}; };
    settingsPhase("frameRatesFromStart", frameRatesFromStart);
    settingsPhase("plasmaNotice", [](App& app) {
        Window w = app.view();
        plasmaNotice(w, app.root(), *app.daemonFake, *app.update);
    });
    settingsPhase("pauseModes", pauseModes);
    settingsPhase("scopedMessages", scopedMessages);
    settingsPhase("soundSwitches", soundSwitches);
    settingsPhase("frameRateControls", frameRateControls);
    settingsPhase("serviceAway", serviceAway);
    settingsPhase("serviceBar", serviceBar);
    settingsPhase("serviceHungFromStart", serviceHungFromStart, [](Given& given) { given.daemonHangs = true; });
    settingsPhase("ownReasonBesideService", ownReasonBesideService,
                  [](Given& given) { given.wallpapers.append({QStringLiteral("glow"), planEntries(shaderManifest())}); });
    settingsPhase("setWithoutService", setWithoutService,
                  [](Given& given) { given.wallpapers.append({QStringLiteral("night"), videoOf("Night", kBlue)}); });
    settingsPhase("pausedSwitch", pausedSwitch, [](Given& given) { given.showing.insert(QStringLiteral("HDMI-A-1"), QStringLiteral("ocean")); });
    settingsPhase("frameRateQuestion", frameRateQuestion);
    settingsPhase("otherAppFullscreen", [](App& app) {
        otherAppChoice(app, {"P4.400", "Other application fullscreen", "SetOtherAppFullscreen",
                             "What a fullscreen application does was not changed.", &FakeDaemon::otherApp, &FakeDaemon::reportsOtherApp,
                             &ApplyController::otherAppFullscreenState,
                             {{"keep_running", "Keep running"}, {"mute", "Mute"}, {"pause_per_monitor", "Pause per monitor"},
                              {"pause_all", "Pause all"}, {"stop", "Stop (free memory)"}},
                             namesIn(kOtherAppActions)});
    });
    settingsPhase("otherAppAudio", [](App& app) {
        otherAppChoice(app, {"P4.416", "Other application playing audio", "SetOtherAppAudio",
                             "What another application's audio does was not changed.", &FakeDaemon::otherAudio, &FakeDaemon::reportsOtherAudio,
                             &ApplyController::otherAppAudioState,
                             {{"keep_running", "Keep running"}, {"mute", "Mute"}, {"pause", "Pause"}}, namesIn(kOtherAudioActions)});
    });
    settingsPhase("onBattery", [](App& app) {
        otherAppChoice(app, {"P4.443", "While on battery", "SetOnBattery", "What the wallpapers do on battery was not changed.",
                             &FakeDaemon::onBattery, &FakeDaemon::reportsOnBattery, &ApplyController::onBatteryState,
                             {{"keep_running", "Keep running"}, {"pause", "Pause"}}, namesIn(kBatteryActions)});
    });
    settingsPhase("batteryAfterAudio", batteryAfterAudio);
    settingsPhase("displayAsleep", [](App& app) {
        otherAppChoice(app, {"P4.471", "Display asleep", "SetDisplayAsleep", "What the wallpapers do while a display is asleep was not changed.",
                             &FakeDaemon::displayAsleep, &FakeDaemon::reportsDisplayAsleep, &ApplyController::displayAsleepState,
                             {{"pause", "Pause"}, {"stop", "Stop (free memory)"}}, namesIn(kDisplayAsleepActions)});
    });
    settingsPhase("settingsRed", settingsRed);
    settingsPhase("gearInReach", gearInReach);
    settingsPhase("leastWidth", leastWidth);
    settingsPhase("sceneSections", sceneSections);
    settingsPhase("engineWhereItIs", engineWhereItIs);
    runPhase("rescanInSettings", [&] { rescanInSettings(scratch); });
    settingsPhase("presets", presets);
    settingsPhase("sceneSettings", sceneSettings, withScene);
    settingsPhase("sceneSwitches", sceneSwitches, withScene);
    settingsPhase("picturesNote", picturesNote, withScene);
    settingsPhase("gapNotes", gapNotes, [](Given& given) {
        given.items = {{QStringLiteral("3002"), sceneItemWith(QStringLiteral("Dusk"), R"({"glow":{"order":1,"text":"Glow","type":"slider","value":0.5,"min":0,"max":1}})")},
                       {QStringLiteral("3003"), sceneItemWith(QStringLiteral("Dawn"), R"({"glow":{"order":1,"text":"Glow","type":"slider","value":0.5,"min":0,"max":1},"dial":{"order":2,"text":"Dial","type":"dial","value":1}})")}};
    });
    settingsPhase("ownPicture", ownPicture, [](Given& given) {
        given.items = {{QStringLiteral("3004"), sceneItemWith(QStringLiteral("Frame"), R"({"card":{"order":1,"text":"Card","type":"scenetexture","value":""}})")}};
    });
    settingsPhase("settingsWheel", settingsWheel, withScene);

    const bool failed = wallpaperx::testing::reportCheckFailures();
    const bool faulted = wallpaperx::testing::reportHarnessFaults("in this test file or its stand-ins, not in the app");
    if (failed || faulted) {
        return 1;
    }
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
