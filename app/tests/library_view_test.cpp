// SPDX-License-Identifier: GPL-3.0-or-later

// app/qml/LibraryView.qml and app/qml/WallpaperPanel.qml, offscreen, driven by a real
// LibraryManager over a scratch library of wallpaper folders and a real Importer, and served
// previews by the real PreviewImageProvider. The panel's screens and daemon are stand-ins on the private
// bus, or services nobody owns there. What Main.qml wires between the two is app_main_window's. Goals S15.45,
// S15.46, S15.52, S15.55, S15.82, S15.1250-S15.1256, S15.1260, S15.1261, S15.1273, S15.1281-S15.1283, S15.1310-S15.1313,
// S15.1318-S15.1320 and P4.250 in GOALS.md, and
// those named below.

#include "animated_preview.h"
#include "apply_controller.h"
#include "daemon_client.h"
#include "fake_kscreen.h"
#include "fake_wallpaperx.h"
#include "importer.h"
#include "kscreen_client.h"
#include "kscreen_fixtures.h"
#include "library_manager.h"
#include "library_shelf.h"
#include "plasma_controller.h"
#include "preview_image_provider.h"
#include "qml_load.h"
#include "state_file.h"
#include "we_fixtures.h"
#include "wpx_fixtures.h"
#include "wpx_package.h"

#include <QBuffer>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFont>
#include <QImageReader>
#include <QGuiApplication>
#include <QStyleHints>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QtQuickTest/quicktest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::check;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::notVerified;

namespace {

constexpr const char* kGoals = "S15.45, S15.46, S15.52, S15.55, S15.82, S15.1250-S15.1256, S15.1260, S15.1261, S15.1273, S15.1281-S15.1283, S15.1310-S15.1313, S15.1318-S15.1320, S15.1387-S15.1389, P4.250";
constexpr int kWaitMs = 5000;
// The width the app gives the panel at first (Theme.panelWidth); the user can make it wider or narrower.
constexpr double kPanelWidth = 360;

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

template <typename T>
void collect(QQuickItem* item, QList<QQuickItem*>& out) {
    for (QQuickItem* child : item->childItems()) {
        if (child->property("modelData").metaType() == QMetaType::fromType<T>()) {
            out.append(child);
        }
        collect<T>(child, out);
    }
}

QQuickItem* firstInheriting(QQuickItem* item, const char* className) {
    const QList<QQuickItem*> found = allInheriting(item, className);
    return found.isEmpty() ? nullptr : found.front();
}

QString textsUnder(QQuickItem* item) {
    QString out;
    for (QQuickItem* child : allInheriting(item, "QQuickItem")) {
        const QVariant text = child->property("text");
        if (child->isVisible() && text.metaType().id() == QMetaType::QString) {
            out += text.toString() + QLatin1Char('|');
        }
    }
    return out;
}

// Rewrites `path` with `bytes` and sets its modification time to `modifiedNs` before closing it, so
// its close is the last event. The time the file then has, or nothing when a step failed.
std::optional<qint64> rewriteWithTime(const QString& path, const QByteArray& bytes, qint64 modifiedNs) {
    const int fd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) {
        return std::nullopt;
    }
    const timespec times[2] = {{0, UTIME_OMIT}, {modifiedNs / 1'000'000'000, modifiedNs % 1'000'000'000}};
    struct stat st {};
    const bool done = ::write(fd, bytes.constData(), size_t(bytes.size())) == bytes.size() && ::futimens(fd, times) == 0 && ::fstat(fd, &st) == 0;
    if (::close(fd) != 0 || !done) {
        return std::nullopt;
    }
    return qint64(st.st_mtim.tv_sec) * 1'000'000'000 + st.st_mtim.tv_nsec;
}

QPoint centreOf(const QQuickItem* item) {
    return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
}

// Layouts place their children only when the window is polished, which the offscreen platform
// does not do until a frame is due; geometry read before that is the unlaid-out default.
bool settleEvents(QQuickWindow& window) {
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
    return !QQuickTest::qIsPolishScheduled(&window) || QQuickTest::qWaitForPolish(&window, kWaitMs);
}

// A view that does not load is blamed on the file, the test's own initial property, or a missing Qt
// module (qml_load.h). Nothing in `size`: as large as the window.
// CONTROL: control_batch.sh 2026-12-20, reverted: app/qml/LibraryView.qml given `required property int neverGiven` -> red,
//       "FAIL: app/qml/LibraryView.qml did not load: ...Required property neverGiven was not initialized".
std::unique_ptr<QQuickItem> load(QQmlEngine& engine, QQuickWindow& window, const char* type, const QVariantMap& given, QSizeF size = {}) {
    QQmlComponent component(&engine);
    component.loadFromModule("WallpaperX", type);
    std::unique_ptr<QObject> object(component.createWithInitialProperties(given));
    auto* item = qobject_cast<QQuickItem*>(object.get());
    if (item == nullptr) {
        reportLoadFailure(component, given, QStringLiteral("app/qml/%1.qml").arg(QLatin1String(type)));
        return nullptr;
    }
    object.release();
    item->setParentItem(window.contentItem());
    item->setSize(size.isEmpty() ? QSizeF(window.width(), window.height()) : size);
    return std::unique_ptr<QQuickItem>(item);
}

// `type` with a shelf of its own for `library`, over a daemon nobody runs; both go with the view, after its items.
std::unique_ptr<QQuickItem> loadWithShelf(QQmlEngine& engine, QQuickWindow& window, const char* type, LibraryManager& library, QVariantMap given,
                                          QSizeF size = {}) {
    static int made = 0;
    auto daemon = std::make_unique<DaemonClient>(QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.Daemon.unowned"));
    auto shelf = std::make_unique<LibraryShelf>(library, *daemon, stateFilePath(QLatin1StringView("shelf-of-view-")) + QString::number(++made));
    given.insert(QStringLiteral("shelf"), QVariant::fromValue(shelf.get()));
    auto view = load(engine, window, type, given, size);
    if (view) {
        shelf.release()->setParent(view.get());
        daemon.release()->setParent(view.get());
    }
    return view;
}
LibraryShelf& shelfOf(const std::unique_ptr<QQuickItem>& view) { return *view->findChild<LibraryShelf*>(Qt::FindDirectChildrenOnly); }

// The library view with no screens above it, on no screen and with nothing open, but for what `more` gives it.
std::unique_ptr<QQuickItem> loadLibrary(QQmlEngine& engine, QQuickWindow& window, LibraryManager& library, Importer& importer,
                                        const QVariantMap& more = {}) {
    QVariantMap given{{QStringLiteral("library"), QVariant::fromValue(&library)},
                      {QStringLiteral("importer"), QVariant::fromValue(&importer)},
                      {QStringLiteral("showingOn"), QVariantMap{}},
                      {QStringLiteral("openPath"), QString()}};
    given.insert(more);
    return loadWithShelf(engine, window, "LibraryView", library, given);
}

// Clients of services nobody owns on this bus: no screen is listed, so nothing can be set anywhere.
struct Unserved {
    Unserved(LibraryManager& library, const QString& settingsFile) : applier(kscreen, library, daemon, plasma, settingsFile) {}

    KScreenClient kscreen{dbusSource(QStringLiteral("io.wallpaperx.test.KScreen.unowned"))};
    DaemonClient daemon{QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.Daemon.unowned")};
    PlasmaController plasma{QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.PlasmaShell.unowned"), 2000};
    ApplyController applier;
};

// The panel showing what the library has selected, as Main.qml keeps it for a wallpaper that can be used: `opened`, or
// taken from the chosen screen.
std::unique_ptr<QQuickItem> loadPanel(QQmlEngine& engine, QQuickWindow& window, LibraryManager& library, KScreenClient& kscreen,
                                      DaemonClient& daemon, ApplyController& applier, bool opened = true) {
    auto view = loadWithShelf(engine, window, "WallpaperPanel", library,
                     {{QStringLiteral("library"), QVariant::fromValue(&library)},
                      {QStringLiteral("applier"), QVariant::fromValue(&applier)},
                      {QStringLiteral("kscreen"), QVariant::fromValue(&kscreen)},
                      {QStringLiteral("daemon"), QVariant::fromValue(&daemon)},
                      {QStringLiteral("everyScreenFrameRate"), 30},
                      {QStringLiteral("shown"), QVariantMap{}},
                      {QStringLiteral("shownKnown"), false},
                      {QStringLiteral("chosen"), QVariant::fromValue(library.selectedWallpaper())},
                      {QStringLiteral("opened"), opened}},
                     QSizeF(kPanelWidth, window.height()));
    if (view) {
        QObject::connect(&library, &LibraryManager::selectionChanged, view.get(), [&library, panel = view.get()] {
            panel->setProperty("chosen", QVariant::fromValue(library.selectedWallpaper()));
        });
    }
    return view;
}

// The first shown text that reads exactly `text`, or null.
QQuickItem* textReading(QQuickItem* view, const QString& text) {
    for (QQuickItem* item : allInheriting(view, "QQuickText")) {
        if (item->isVisible() && item->property("text").toString() == text) {
            return item;
        }
    }
    return nullptr;
}

// The button of `text`, shown or not.
QQuickItem* buttonNamed(QQuickItem* view, const QString& text) {
    for (QQuickItem* button : allInheriting(view, "QQuickAbstractButton")) {
        if (button->property("text").toString() == text) {
            return button;
        }
    }
    return nullptr;
}

// The panel's row named `label`, shown or not.
QQuickItem* rowNamed(QQuickItem* view, const QString& label) {
    for (QQuickItem* row : allInheriting(view, "QQuickColumnLayout")) {
        if (row->property("label").toString() == label) {
            return row;
        }
    }
    return nullptr;
}

// A click as the user makes one: `item` scrolled to first in a column that scrolls, and pressed only where it can be seen.
bool click(QQuickWindow& window, QQuickItem* item) {
    if (item == nullptr || !item->isVisible() || !settleEvents(window)) {
        return false;
    }
    QQuickItem* view = scrolledBy(item);
    if (view != nullptr && view->parentItem()->inherits("QQuickScrollView")) {
        if (!bringIntoView(view, item) || !settleEvents(window)) {
            return false;
        }
    }
    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(item));
    return settleEvents(window);
}

void type(QQuickWindow& window, const QString& text) {
    for (const QChar c : text) {
        QTest::keyClick(&window, c.toLatin1());
    }
    settleEvents(window);
}

QRectF rectOf(const QQuickItem* item) { return item->mapRectToScene(QRectF(0, 0, item->width(), item->height())); }

// The library view's tiles, row by row as the user reads them.
QList<QQuickItem*> tilesOf(QQuickItem* view) {
    QList<QQuickItem*> tiles;
    collect<Wallpaper>(view, tiles);
    tiles.removeIf([](const QQuickItem* tile) { return !tile->isVisible(); });
    std::ranges::sort(tiles, {}, [](const QQuickItem* tile) { return std::pair(std::round(rectOf(tile).top()), rectOf(tile).left()); });
    return tiles;
}
QString titleOf(const QQuickItem* tile) { return tile->property("modelData").value<Wallpaper>().displayTitle(); }
QString titlesOf(QQuickItem* view) {
    QStringList titles;
    for (const QQuickItem* tile : tilesOf(view)) titles.append(titleOf(tile));
    return titles.join(u", ");
}
QQuickItem* tileTitled(QQuickItem* view, const char* title) {
    for (QQuickItem* tile : tilesOf(view)) {
        if (titleOf(tile) == QLatin1String(title)) return tile;
    }
    return nullptr;
}
// The heart of a tile or of the panel, shown or not.
QQuickItem* heartOf(QQuickItem* item) {
    QQuickItem* const heart = item ? buttonNamed(item, QStringLiteral("Add to favourites")) : nullptr;
    return heart || !item ? heart : buttonNamed(item, QStringLiteral("Remove from favourites"));
}
// A tab as the user reads it: its name and how many it holds.
QString tabReads(QQuickItem* view, const char* name) {
    QQuickItem* const tab = buttonNamed(view, QString::fromLatin1(name));
    return tab && tab->isVisible() ? textsUnder(tab).replace(u'|', u' ').trimmed() : QStringLiteral("(none)");
}

double topOf(const QQuickItem* item) {
    return item->mapToScene(QPointF(0, 0)).y();
}

// S15.45, S15.46: the grid.
void grid(QQmlEngine& engine, QQuickWindow& window, LibraryManager& library, Importer& importer, const QString& ocean) {
    library.clearSelection();
    const auto view = loadLibrary(engine, window, library, importer);
    if (!view) {
        return;
    }
    if (!settleEvents(window)) {
        notVerified("S15.45, S15.46 (the grid)", "the offscreen window never finished laying the grid out");
        return;
    }
    QList<QQuickItem*> tiles;
    collect<Wallpaper>(view.get(), tiles);
    QQuickItem* usable = nullptr;
    QQuickItem* broken = nullptr;
    for (QQuickItem* tile : tiles) {
        (tile->property("modelData").value<Wallpaper>().usable() ? usable : broken) = tile;
    }
    if (tiles.size() != 2 || usable == nullptr || broken == nullptr) {
        expect(false, QStringLiteral("S15.46: the grid shows %1 tile(s), not one usable and one broken").arg(tiles.size()));
        return;
    }
    const QString brokenPath = broken->property("modelData").value<Wallpaper>().filePath;

    // GOAL: S15.46 -- a tile WallpaperX cannot show says why, where another says what it is.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-20, reverted: the tile's last line's `tile.modelData.problem`
    //       made `qsTr("Broken")` -> red, "S15.46: the broken tile does not show its reason".
    expect(textsUnder(broken).contains(QStringLiteral("wallpaper.json is not valid JSON")) && textsUnder(usable) == u"Ocean Waves|Video|",
           QStringLiteral("S15.46: the broken tile does not show its reason, or the usable one more than its kind; they show %1 and %2")
               .arg(textsUnder(broken), textsUnder(usable)));

    // GOAL: S15.1250 -- one click on a wallpaper asks once for that wallpaper to be opened, one WallpaperX cannot show
    //       included, and for nothing else: nothing is set on a screen and the library's selection stays. A click between two
    //       wallpapers asks for nothing. A double click asks once to open and then once to set what that opened, and never to
    //       set one that cannot be used.
    // WHY-THIS-SHAPE: every signal of the view is counted, so a click that also asks to set is caught; for the double clicks
    //       the library is given the selection Main.qml gives it, since the view asks to set whatever is selected by then.
    //       That a double click on what the screen already shows sends nothing is Main.qml's.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-20, each alone, reverted: the tile's onClicked also calling
    //       `root.setRequested()` -> red, "S15.1250: one click on each asked to open [broken, ocean] and to set 2 time(s)"; the
    //       tile made as large as its cell -> red, "S15.1250: a click between two wallpapers asked to open"; onDoubleClicked
    //       without its selectedPath test -> red, "S15.1250: a double click on the broken one asked to open 1 time(s) and to set
    //       1"; made `{}` -> red, "S15.1250: a double click on the usable one asked to open 1 time(s) and to set 0".
    QSignalSpy opened(view.get(), SIGNAL(opened(QString)));
    QSignalSpy setAsked(view.get(), SIGNAL(setRequested()));
    const auto asked = [&] {
        QStringList names;
        for (const QList<QVariant>& call : std::as_const(opened)) names.append(call.value(0).toString().section(u'/', -1));
        opened.clear();
        return names.join(u", ");
    };
    click(window, broken);
    click(window, usable);
    const QString clicked = asked();
    expect(clicked == u"broken, ocean" && setAsked.isEmpty() && library.selectedPath().isEmpty(),
           QStringLiteral("S15.1250: one click on each asked to open [%1] and to set %2 time(s), and the library has \"%3\" selected")
               .arg(clicked).arg(setAsked.size()).arg(library.selectedPath()));
    const auto pictureOf = [](QQuickItem* tile) {
        const QQuickItem* picture = firstInheriting(tile, "QQuickImage");
        return picture ? picture->mapRectToScene(QRectF(0, 0, picture->width(), picture->height())) : QRectF();
    };
    QRectF left = pictureOf(broken);
    QRectF right = pictureOf(usable);
    if (left.left() > right.left()) {
        std::swap(left, right);
    }
    if (left.isEmpty() || right.isEmpty() || left.right() + 4 > right.left() || std::abs(left.top() - right.top()) > 1) {
        harnessFailure("S15.1250: the two pictures are not side by side with room between them, so no click falls between");
    } else {
        QTest::mouseClick(&window, Qt::LeftButton, {}, QPointF((left.right() + right.left()) / 2, left.center().y()).toPoint());
        settleEvents(window);
        const QString between = asked();
        expect(between.isEmpty(), QStringLiteral("S15.1250: a click between two wallpapers asked to open [%1]").arg(between));
    }
    // The library holds by the second click what Main.qml has it select on the first: the wallpaper, or nothing for one that
    // cannot be used.
    const auto twice = [&](QQuickItem* tile, const QString& path) {
        if (!library.select(path)) {
            library.clearSelection();
        }
        settleEvents(window);
        opened.clear();
        setAsked.clear();
        QTest::mouseDClick(&window, Qt::LeftButton, {}, centreOf(tile));
        settleEvents(window);
        return QStringLiteral("asked to open %1 time(s) and to set %2").arg(opened.size()).arg(setAsked.size());
    };
    const QString onUsable = twice(usable, ocean);
    const QString onBroken = twice(broken, brokenPath);
    expect(onUsable == u"asked to open 1 time(s) and to set 1", QStringLiteral("S15.1250: a double click on the usable one %1").arg(onUsable));
    expect(onBroken == u"asked to open 1 time(s) and to set 0", QStringLiteral("S15.1250: a double click on the broken one %1").arg(onBroken));
    library.clearSelection();

    // GOAL: S15.1256 -- a wallpaper on a screen says which, "On M27Q P (1) + Studio %1", one on none does not, and neither does
    //       it any more once it is on none; the open one's title is in another colour than the rest.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-20, each alone, reverted: the mark shown whatever the count
    //       (`visible: true`) -> red, "the other [On |"; its text naming the first screen only -> red, "S15.1256: the wallpaper on
    //       two screens reads [On M27Q P (1)|"; the title's `tile.open ? tile.palette.accent :` taken out -> red, "S15.1256: the open
    //       wallpaper's title is in the colour of the other's".
    const auto colour = [&](QQuickItem* tile, const QString& title) {
        const QQuickItem* label = textReading(tile, title);
        return label ? label->property("color").value<QColor>() : QColor();
    };
    const QColor closed = colour(usable, QStringLiteral("Ocean Waves"));
    view->setProperty("showingOn", QVariantMap{{ocean, QStringList{QStringLiteral("M27Q P (1)"), QStringLiteral("Studio %1")}}});
    view->setProperty("openPath", ocean);
    settleEvents(window);
    const QString marked = textsUnder(usable);
    const QString other = textsUnder(broken);
    const QColor open = colour(usable, QStringLiteral("Ocean Waves"));
    view->setProperty("showingOn", QVariantMap{});
    settleEvents(window);
    expect(marked == u"On M27Q P (1) + Studio %1|Ocean Waves|Video|" && !other.contains(QStringLiteral("On ")) &&
               textsUnder(usable) == u"Ocean Waves|Video|",
           QStringLiteral("S15.1256: the wallpaper on two screens reads [%1], the other [%2], and once on none [%3]").arg(marked, other, textsUnder(usable)));
    expect(open.isValid() && closed.isValid() && open != closed,
           QStringLiteral("S15.1256: the open wallpaper's title is in the colour of the other's, %1").arg(open.name()));
    view->setProperty("openPath", QString());

    // GOAL: S15.45 -- a usable tile's preview loads through QML's own image loader from a wallpaper
    //       folder whose path holds a space, '#', '?', '%' and a non-ASCII letter.
    // WHY-THIS-SHAPE: this is the only check that runs the real URL-to-provider path; the package
    //       test's round trip imitates how Qt splits the URL, this one does not have to.
    // CONTROL: app/library/wpx_package.cpp, previewImageId's folder part made the raw `folderPath` instead of its
    //       base64 (control_batch, re-run 2026-12-20 on the new tile, reverted) -> red, "S15.45: the usable tile's preview
    //       ended with status 3".
    QQuickItem* image = firstInheriting(usable, "QQuickImage");
    // Image.Ready is 1 and Image.Error 3; Null (0) and Loading (2) are not an outcome yet.
    const bool loaded = image && waitUntil([&] { const int s = image->property("status").toInt(); return s == 1 || s == 3; }, kWaitMs);
    expect(loaded && image->property("status").toInt() == 1,
           QStringLiteral("S15.45: the usable tile's preview ended with status %1 (1 is Ready) for %2")
               .arg(image ? image->property("status").toInt() : -1)
               .arg(image ? image->property("source").toUrl().toString() : QString()));
}

// S15.46: the panel with a wallpaper open and no screen chosen, and that wallpaper's settings.
void detail(QQmlEngine& engine, QQuickWindow& window, LibraryManager& library, const QString& ocean, const QString& scratchPath) {
    library.clearSelection();
    Unserved unserved(library, scratchPath + QStringLiteral("/screen-settings.json"));
    const auto view = loadPanel(engine, window, library, unserved.kscreen, unserved.daemon, unserved.applier, false);
    if (!view) {
        return;
    }
    if (!settleEvents(window)) {
        notVerified("S15.46 (the panel)", "the offscreen window never finished laying the panel out");
        return;
    }

    // GOAL: S15.1252 -- with nothing opened and no screen chosen, the panel says to choose a screen or open a wallpaper, and
    //       shows no Set button and no settings.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: nothingShown's `if (root.output ===
    //       "")` made `if (false)` -> red, "S15.1252: with nothing opened and no screen chosen the panel reads"; the Set
    //       button's column shown whatever is chosen -> red, "S15.1252: with nothing opened and no screen chosen the panel reads
    //       [Set on a screen".
    const QString blank = textsUnder(view.get());
    expect(blank == u"Choose a screen at the top to see what it shows, or open a wallpaper from the library.|",
           QStringLiteral("S15.1252: with nothing opened and no screen chosen the panel reads [%1]").arg(blank));
    if (!library.select(ocean)) {
        expect(false, QStringLiteral("S15.46: ocean could not be opened for the panel"));
        return;
    }
    view->setProperty("opened", true);
    settleEvents(window);

    // GOAL: S15.46 -- with no screen chosen, the Set button is shown and cannot be pressed, and the panel says to choose one.
    // WHY-THIS-SHAPE: "Reset to defaults" is found by the same search and must be enabled, so a
    //       lookup that returned some disabled button is not mistaken for the Set button. No KScreen answers
    //       here, so nothing is chosen; the button's enabled side is panelOnScreens'.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: the button's `enabled:
    //       root.applier.blockedReason === "" && !root.applying` made `enabled: !root.applying` -> red, "S15.46: with no screen
    //       chosen Set is enabled, Reset is enabled".
    QQuickItem* set = buttonNamed(view.get(), QStringLiteral("Set on a screen"));
    QQuickItem* reset = buttonNamed(view.get(), QStringLiteral("Reset to defaults"));
    const auto stateOf = [](const QQuickItem* button) {
        return button == nullptr || !button->isVisible() ? QStringLiteral("missing") : button->isEnabled() ? QStringLiteral("enabled") : QStringLiteral("disabled");
    };
    const bool said = textReading(view.get(), QStringLiteral("Choose a screen at the top to set it on.")) != nullptr;
    expect(stateOf(set) == u"disabled" && stateOf(reset) == u"enabled" && said,
           QStringLiteral("S15.46: with no screen chosen Set is %1, Reset is %2, and the panel says to choose one %3").arg(stateOf(set), stateOf(reset)).arg(said));

    // GOAL: S15.1310 -- the panel's heart marks the wallpaper it shows as a favourite, and unmarks it.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-22, each alone, reverted: the heart's onClicked made `{}` -> red,
    //       "S15.1310: the panel's heart marked []"; its `marked:` made `false` -> red, "and then offers [Add to favourites]".
    {
        LibraryShelf& shelf = shelfOf(view);
        const auto offers = [&] {
            const QQuickItem* heart = heartOf(view.get());
            return heart && heart->isVisible() ? heart->property("text").toString() : QStringLiteral("(nothing)");
        };
        const QString atFirst = offers();
        click(window, heartOf(view.get()));
        const QStringList marked = shelf.favourites();
        const QString then = offers();
        click(window, heartOf(view.get()));
        expect(atFirst == u"Add to favourites" && marked == QStringList{ocean} && then == u"Remove from favourites" && shelf.favourites().isEmpty(),
               QStringLiteral("S15.1310: the panel's heart marked [%1], offering [%2] before, and then offers [%3]; a second click left [%4]")
                   .arg(marked.join(u", "), atFirst, then, shelf.favourites().join(u", ")));
    }

    QList<QQuickItem*> rows;
    collect<WallpaperProperty>(view.get(), rows);
    std::ranges::sort(rows, {}, [](const QQuickItem* row) { return row->mapToScene(QPointF(0, 0)).y(); });
    QStringList order;
    QQuickItem* speedSlider = nullptr;
    QQuickItem* toggle = nullptr;
    QQuickItem* speedRow = nullptr;
    QQuickItem* muteRow = nullptr;
    QQuickItem* volumeRow = nullptr;
    QQuickItem* zoomRow = nullptr;
    QQuickItem* swatch = nullptr;
    for (QQuickItem* row : rows) {
        const QString key = row->property("modelData").value<WallpaperProperty>().key;
        order.append(key);
        if (key == u"tint") {
            swatch = buttonNamed(row, QStringLiteral("Change…"));
        } else if (key == u"speed") {
            speedSlider = firstInheriting(row, "QQuickSlider");
            speedRow = row;
        } else if (key == u"mute") {
            toggle = firstInheriting(row, "QQuickSwitch");
            muteRow = row;
        } else if (key == u"volume") {
            volumeRow = row;
        } else if (key == u"zoom") {
            zoomRow = row;
        }
    }
    // GOAL: S15.46 -- the panel lists the wallpaper's settings top to bottom in wallpaper.json's order, the
    //       volume the library adds for a video with sound after them.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: the Repeater's `model: root.page` made
    //       `root.page.slice().sort((a, b) => a.setting.key.localeCompare(b.setting.key))` -> red, "S15.46: the settings are
    //       shown as mute,speed,tint,volume,zoom".
    expect(order.join(u',') == u"speed,mute,tint,zoom,volume",
           QStringLiteral("S15.46: the settings are shown as %1, not speed,mute,tint,zoom,volume").arg(order.join(u',')));
    if (!speedRow || !toggle || !volumeRow || !zoomRow) {
        expect(false, QStringLiteral("S15.46: no row for speed, no switch for mute, or no row for volume or zoom"));
        return;
    }
    // The shown texts of a row's labels, left to right.
    const auto textsOf = [](QQuickItem* row) {
        QList<QQuickItem*> labels;
        for (QQuickItem* item : allInheriting(row, "QQuickText")) {
            if (item->isVisible() && !item->property("text").toString().isEmpty()) {
                labels.append(item);
            }
        }
        std::ranges::sort(labels, {}, [](const QQuickItem* item) { return item->mapToScene(QPointF(0, 0)).x(); });
        QStringList texts;
        for (const QQuickItem* item : labels) {
            texts.append(item->property("text").toString());
        }
        return texts;
    };

    // GOAL: S15.482 -- a video's own sound settings are labelled "Sound" and "Volume" whatever
    //       wallpaper.json calls them, and the volume shows as a whole percentage: 100 % at 1, 25 % at
    //       0.25; the speed row shows its label and its three choices, and no number; any other float
    //       (zoom) shows its value as held, without trailing zeros: 1.25 at its default, 0.5 at 0.5.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-21, each alone, reverted: the row's shown() writing the
    //       volume as `x.toFixed(2)` -> red, "the volume row [Volume, 1.00] at 1 and [Volume, 0.25] at 0.25"; the row's label
    //       made `row.modelData.label` -> red, "S15.482: the mute row reads [Mute]"; the speed's `text: qsTr("%1×").arg(speed)`
    //       made `qsTr("%1").arg(speed)` -> red, "the speed row [Speed, 0.5, 1, 2]".
    {
        const QStringList muteTexts = textsOf(muteRow);
        const QStringList speedTexts = textsOf(speedRow);
        const QStringList atOne = textsOf(volumeRow);
        const QStringList zoomDefault = textsOf(zoomRow);
        const bool edited = library.setPropertyValue(QStringLiteral("volume"), 0.25) && library.setPropertyValue(QStringLiteral("zoom"), 0.5);
        settleEvents(window);
        const QStringList atQuarter = textsOf(volumeRow);
        const QStringList zoomHalf = textsOf(zoomRow);
        library.resetPropertyValues();
        settleEvents(window);
        expect(edited && muteTexts.value(0) == u"Sound" && atOne == QStringList{QStringLiteral("Volume"), QStringLiteral("100 %")} &&
                   atQuarter == QStringList{QStringLiteral("Volume"), QStringLiteral("25 %")} &&
                   speedTexts == QStringList{QStringLiteral("Speed"), QStringLiteral("0.5×"), QStringLiteral("1×"), QStringLiteral("2×")},
               QStringLiteral("S15.482: the mute row reads [%1], the volume row [%2] at 1 and [%3] at 0.25, the speed row [%4] (edits taken %5)")
                   .arg(muteTexts.join(u", "), atOne.join(u", "), atQuarter.join(u", "), speedTexts.join(u", ")).arg(edited));
        // GOAL: P4.241 -- a slider's number shows the decimals of the value held, not of its step: 0.004
        //       as "0.004", 0.1 + 0.2 (binary noise) as "0.3", 2.5 as "2.5" with its whole-number digit.
        // WHY-THIS-SHAPE: read off the shown Label, since the label is computed in QML; the three values
        //       each fail a different simpler label (fixed decimals, precision digits, raw String()).
        // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-21, each alone, reverted, in the number's text:
        //       `row.shown(held, row.decimalsOf(held))` made `row.shown(held, 2)` -> red, "0 at 0.004"; the text made
        //       `String(held)` -> red, "0.30000000000000004 at 0.1+0.2"; made `held.toPrecision(1)` -> red, "S15.482: the zoom row
        //       reads [Zoom, 1] at 1.25".
        const auto zoomAt = [&](double v) {
            const bool taken = library.setPropertyValue(QStringLiteral("zoom"), v);
            settleEvents(window);
            return taken ? textsOf(zoomRow).value(1) : QStringLiteral("(refused)");
        };
        const QString small = zoomAt(0.004);
        const QString noisy = zoomAt(0.1 + 0.2);
        const QString whole = zoomAt(2.5);
        library.resetPropertyValues();
        settleEvents(window);
        expect(zoomDefault == QStringList{QStringLiteral("Zoom"), QStringLiteral("1.25")} &&
                   zoomHalf == QStringList{QStringLiteral("Zoom"), QStringLiteral("0.5")} && small == u"0.004" && noisy == u"0.3" && whole == u"2.5",
               QStringLiteral("S15.482: the zoom row reads [%1] at 1.25, [%2] at 0.5, %3 at 0.004, %4 at 0.1+0.2, %5 at 2.5")
                   .arg(zoomDefault.join(u", "), zoomHalf.join(u", "), small, noisy, whole));
    }
    const auto speed = [&] { return library.propertyValues().value(QStringLiteral("speed")).toDouble(); };
    QList<QQuickItem*> choices;
    for (QQuickItem* button : allInheriting(speedRow, "QQuickAbstractButton")) {
        if (button->isVisible()) {
            choices.append(button);
        }
    }
    std::ranges::sort(choices, {}, [](const QQuickItem* item) { return item->mapToScene(QPointF(0, 0)).x(); });
    // The texts of the checked choice buttons, left to right: exactly one when the control is right.
    const auto checkedChoices = [&] {
        QStringList on;
        for (const QQuickItem* button : choices) {
            if (button->property("checked").toBool()) {
                on.append(button->property("text").toString());
            }
        }
        return on.join(u',');
    };
    // GOAL: S15.46 -- speed is chosen with one checkable button per playback speed, 0.5×, 1× and 2×,
    //       and no slider; the default's button (1×) starts checked, alone.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: `isChoice` made `false` (the slider back) ->
    //       red, "S15.46: the speed row shows a slider 1 and buttons [] with [] checked".
    const bool sliderShown = speedSlider && speedSlider->isVisible();
    QStringList choiceTexts;
    for (const QQuickItem* button : choices) {
        choiceTexts.append(button->property("text").toString() + (button->property("checkable").toBool() ? QString() : QStringLiteral("(not checkable)")));
    }
    expect(!sliderShown && choiceTexts == QStringList{QStringLiteral("0.5×"), QStringLiteral("1×"), QStringLiteral("2×")} && checkedChoices() == u"1×",
           QStringLiteral("S15.46: the speed row shows a slider %1 and buttons [%2] with [%3] checked")
               .arg(sliderShown).arg(choiceTexts.join(u", "), checkedChoices()));
    if (choices.size() != 3) {
        return;
    }

    // GOAL: S15.46 -- the speed buttons show the library's value: an edit made in C++ checks its button.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: the speeds' `current:` made
    //       `Number(row.modelData.defaultValue)` -> red, "S15.46: after speed was set to 2 in the library the checked speed is
    //       [1×]".
    library.setPropertyValue(QStringLiteral("speed"), 2.0);
    settleEvents(window);
    expect(checkedChoices() == u"2×", QStringLiteral("S15.46: after speed was set to 2 in the library the checked speed is [%1]").arg(checkedChoices()));

    // GOAL: S15.46 -- a click on a speed button writes the library and checks that button alone; a
    //       second click on it leaves it checked; "Reset to defaults" afterwards checks the default's
    //       button again, and a C++ edit after that still moves it: user input does not cut the buttons
    //       loose from the library.
    // WHY-THIS-SHAPE: real clicks, since only user input can break a `checked` binding; resetting
    //       without a click first would pass buttons whose binding breaks on click. The second click is
    //       the one a plain checkable button would turn off.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/WallpaperPanel.qml, the speeds' onChosen made `{}` ->
    //       red, "S15.46: after a click on 0.5× the library holds speed 2"; app/qml/style/SegmentedChoice.qml, the re-binding of
    //       `checked` after a click taken out -> red, "S15.46: after a second click on 0.5× the library holds speed 0.5 and []
    //       is checked"; it made `segment.checked = true` -> red, "S15.46: after a reset [0.5×,1×] is checked".
    click(window, choices[0]);
    expect(speed() == 0.5 && checkedChoices() == u"0.5×",
           QStringLiteral("S15.46: after a click on 0.5× the library holds speed %1 and [%2] is checked").arg(speed()).arg(checkedChoices()));
    click(window, choices[0]);
    expect(speed() == 0.5 && checkedChoices() == u"0.5×",
           QStringLiteral("S15.46: after a second click on 0.5× the library holds speed %1 and [%2] is checked").arg(speed()).arg(checkedChoices()));
    library.resetPropertyValues();
    settleEvents(window);
    expect(checkedChoices() == u"1×", QStringLiteral("S15.46: after a reset [%1] is checked, not 1×").arg(checkedChoices()));
    library.setPropertyValue(QStringLiteral("speed"), 2.0);
    settleEvents(window);
    expect(checkedChoices() == u"2×", QStringLiteral("S15.46: after a click, a reset and a C++ edit to 2, [%1] is checked").arg(checkedChoices()));
    library.resetPropertyValues();
    settleEvents(window);

    // GOAL: S15.46 and S15.481 -- the mute setting shows as a "Sound" switch that is on when the
    //       wallpaper is not muted: muted by default, it starts off; a click turns it on and the library's
    //       mute off; a reset afterwards turns the switch back off.
    // WHY-THIS-SHAPE: a declared default of mute true, so on/off and muted/unmuted differ at every step
    //       and a switch showing mute itself reads the opposite.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: the Switch's `checked` without
    //       `!== row.isMute` -> red, "S15.481: a muted wallpaper's Sound switch started on"; its onToggled without the inversion
    //       -> red, "after a click the library holds mute true"; onToggled given `checked = checked;` after the write (the
    //       binding cut) -> red, "S15.46: after a click and a reset the Sound switch is on".
    const bool startsOff = !toggle->property("checked").toBool();
    click(window, toggle);
    const QVariant muted = library.propertyValues().value(QStringLiteral("mute"));
    expect(startsOff && muted == QVariant(false) && toggle->property("checked").toBool(),
           QStringLiteral("S15.481: a muted wallpaper's Sound switch started %1; after a click the library holds mute %2 and the switch is %3")
               .arg(startsOff ? QStringLiteral("off") : QStringLiteral("on"), muted.toString(),
                    toggle->property("checked").toBool() ? QStringLiteral("on") : QStringLiteral("off")));
    library.resetPropertyValues();
    settleEvents(window);
    expect(!toggle->property("checked").toBool(), QStringLiteral("S15.46: after a click and a reset the Sound switch is on"));

    // GOAL: S15.1080 (D12-i) -- on a video the Paused switch is shown, enabled, and a click sets the library's
    //       paused to true; a second click sets it back to false.
    // WHY-THIS-SHAPE: found by its row's name, since the switch has no key of its own; both
    //       clicks are graded, so a switch stuck on either value is red. "Only for videos" is S15.1134, in
    //       positionControls, which opens a still.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: the Switch given `enabled: false`
    //       -> red, "S15.1080: the Paused switch is shown 1, enabled 0"; its onToggled made `{}` -> red, "library paused 0 then
    //       0".
    QQuickItem* pausedRow = rowNamed(view.get(), QStringLiteral("Paused"));
    QQuickItem* pausedSwitch = pausedRow ? firstInheriting(pausedRow, "QQuickSwitch") : nullptr;
    if (!pausedSwitch) {
        expect(false, QStringLiteral("S15.1080: no switch named Paused in Ocean's panel"));
        return;
    }
    const bool pausedShown = pausedSwitch->isVisible();
    const bool pausedEnabled = pausedSwitch->isEnabled();
    const auto pausedValue = [&] { return library.propertyValues().value(QStringLiteral("paused")).toBool(); };
    click(window, pausedSwitch);
    const bool firstClick = pausedValue();
    click(window, pausedSwitch);
    const bool secondClick = pausedValue();
    expect(pausedShown && pausedEnabled && firstClick && !secondClick,
           QStringLiteral("S15.1080: the Paused switch is shown %1, enabled %2, library paused %3 then %4 after two clicks; "
                          "expected shown, enabled, true then false").arg(pausedShown).arg(pausedEnabled).arg(firstClick).arg(secondClick));
    library.resetPropertyValues();
    settleEvents(window);

    // GOAL: S15.1260 -- a colour setting's swatch opens the colour picker at the colour it has; a press on the picker's square
    //       changes the setting at once; Escape closes it and puts back the colour it opened with; opening another wallpaper
    //       closes it, so none of its colours can reach the wrong wallpaper.
    // WHY-THIS-SHAPE: read off the picker's hex field, which the user reads too, and off the library, which is what is sent.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/WallpaperPanel.qml, `colorPicker.show(swatch,
    //       Qt.color(row.current))` given "black" -> red, "S15.1260: the picker opened (1) at #000000"; its onPicked made `{}` ->
    //       red, "a press in it left #ffffff"; its Connections' onSelectionChanged made `{}` and the picker shown under the panel
    //       rather than the swatch -> red, "with another wallpaper open the picker is open 1" (the first alone stays green: the
    //       swatch goes with its page, and the picker with it); app/qml/style/ColorPicker.qml, Escape without its
    //       chooseColor() -> red, "Escape left".
    QObject* colours = nullptr;
    for (QObject* child : view->findChildren<QObject*>()) {
        if (QLatin1String(child->metaObject()->className()).startsWith(QLatin1String("ColorPicker"))) colours = child;
    }
    if (swatch == nullptr || colours == nullptr) {
        expect(false, QStringLiteral("S15.1260: the tint row has no swatch, or the panel no colour picker"));
        return;
    }
    const auto open = [&] { return colours->property("opened").toBool(); };
    const auto tint = [&] { return library.propertyValues().value(QStringLiteral("tint")).toString(); };
    QQuickItem* inside = colours->property("contentItem").value<QQuickItem*>();
    click(window, swatch);
    const bool opened = waitUntil(open, kWaitMs) && settleEvents(window);
    QQuickItem* hex = inside ? firstInheriting(inside, "QQuickTextField") : nullptr;
    QQuickItem* square = inside ? firstInheriting(inside, "QQuickMouseArea") : nullptr;
    const QString openedAt = hex ? hex->property("text").toString() : QString();
    if (opened && square) {
        QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(square));
        settleEvents(window);
    }
    const QString picked = tint();
    QTest::keyClick(&window, Qt::Key_Escape);
    const bool closed = waitUntil([&] { return !colours->property("visible").toBool(); }, kWaitMs);
    const QString afterEscape = tint();
    expect(opened && openedAt == u"#ffffff" && picked != u"#ffffff" && !picked.isEmpty() && closed && afterEscape == u"#ffffff",
           QStringLiteral("S15.1260: the picker opened (%1) at %2, a press in it left %3, and Escape left %4 (closed %5); it was #ffffff")
               .arg(opened).arg(openedAt, picked, afterEscape).arg(closed));
    click(window, swatch);
    const bool again = waitUntil(open, kWaitMs);
    library.clearSelection();
    settleEvents(window);
    const bool left = !waitUntil([&] { return !colours->property("visible").toBool(); }, 1000);
    expect(again && !left, QStringLiteral("S15.1260: with another wallpaper open the picker is open %1 (it opened again %2)").arg(left).arg(again));
}

// Forty wallpapers of one kind in a folder of their own, written once; the folder, or "" where they could not be.
constexpr int kPackages = 40;
QString longLibrary(const QString& root) {
    const QString dir = root + QStringLiteral("/busy");
    for (int i = 0; i < kPackages; ++i) {
        const QString folder = dir + QStringLiteral("/tile%1").arg(i, 2, 10, QLatin1Char('0'));
        OrderedJson json = planManifest();
        json["title"] = QStringLiteral("Tile %1").arg(i, 2, 10, QLatin1Char('0')).toStdString();
        const Entries entries{{QStringLiteral("wallpaper.json"), jsonBytes(json)},
                              {QStringLiteral("preview.png"), pngBytes(64, 36)},
                              {QStringLiteral("assets/video.mp4"), QByteArrayLiteral("not really a video")}};
        if (!QDir(folder).exists() && !writeFolder(folder, entries).isEmpty()) {
            return {};
        }
    }
    return dir;
}

// S15.52, S15.55: a library too long to fit, scrolled to its end.
void busyGrid(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    const QString dir = longLibrary(root);
    const QString badName = QStringLiteral("bad %2 %1");
    bool built = !dir.isEmpty() && writeFolder(dir + QLatin1Char('/') + badName, {{QStringLiteral("wallpaper.json"), "hello"}}).isEmpty();
    // A broken row that has a title: a Wallpaper Engine web item, which WallpaperX lists but cannot show.
    const QString steam = root + QStringLiteral("/busy-steam");
    const QString webTitle = QStringLiteral("Web %2 %1");
    const QString webPath = steamItemFolder(steam) + QStringLiteral("/2002");
    built = built && writeSteamRoot(steam, {steam}).isEmpty() && writeItem(steam, QStringLiteral("2002"), webItem(webTitle)).isEmpty();
    if (!built) {
        harnessFailure("S15.52: the library of forty wallpapers could not be built");
        return;
    }
    LibraryManager library(dir, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    Importer importer(root + QStringLiteral("/busy-drop"), dir, 30);
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == kPackages + 2; }, kWaitMs)) {
        expect(false, QStringLiteral("S15.52: the library of forty wallpapers never settled; state %1").arg(int(library.state())));
        return;
    }
    const auto view = loadLibrary(engine, window, library, importer);
    if (!view) {
        return;
    }
    QQuickItem* gridView = firstInheriting(view.get(), "QQuickGridView");
    if (!gridView || !settleEvents(window) || !QMetaObject::invokeMethod(gridView, "positionViewAtEnd") || !settleEvents(window)) {
        notVerified("S15.52 (the grid keeps its place)", "the grid could not be found, laid out, or scrolled to its end");
        return;
    }
    const auto delegates = [&] {
        QList<QQuickItem*> tiles;
        collect<Wallpaper>(view.get(), tiles);
        return tiles;
    };
    const auto pathOf = [](const QQuickItem* tile) { return tile->property("modelData").value<Wallpaper>().filePath; };
    QList<QPointer<QQuickItem>> kept;
    QStringList keptPaths;
    QQuickItem* broken = nullptr;
    QQuickItem* titled = nullptr;
    for (QQuickItem* tile : delegates()) {
        kept.append(tile);
        keptPaths.append(pathOf(tile));
        if (tile->property("modelData").value<Wallpaper>().fileName == badName) {
            broken = tile;
        }
        if (pathOf(tile) == webPath) {
            titled = tile;
        }
    }
    const double scrolled = gridView->property("contentY").toDouble();
    // The first row with no tile; row 0 does not qualify, a GridView keeps its current item alive.
    qsizetype changed = -1;
    for (qsizetype row = 0; row < kPackages && changed < 0; ++row) {
        if (!keptPaths.contains(library.wallpapers().value(row).filePath)) {
            changed = row;
        }
    }

    // GOAL: S15.55 -- a broken tile's accessible name quotes the wallpaper's display title (its title, or
    //       its folder name when it has none) as it is, "%1" and "%2" included, and then the reason.
    // WHY-THIS-SHAPE: read through a QML expression on the tile, since the attached Accessible
    //       object has no public C++ accessor; the folder name and the title hold both markers, so a
    //       chained substitution changes them whichever order it runs in. An untitled and a titled broken
    //       row are both checked, since for the untitled one the folder name and display title agree.
    //       The whole name is compared with the reason the tile's row carries, since the reason
    //       holds a byte offset; that reason is then matched on its own against the literal text
    //       for the fixture's "hello", so a wrong or empty reason in the row cannot pass by being
    //       compared with itself.
    // CONTROL: control_batch.sh, re-run 2026-12-20, each alone, reverted: app/qml/LibraryView.qml, the one-pass
    //       `.replace(/%[12]/g, ...)` made `.arg(tile.modelData.displayTitle).arg(tile.modelData.problem)` -> red,
    //       "S15.55: the broken tile's accessible name is "bad %2 wallpaper.json is not valid JSON"; its
    //       `displayTitle` made `fileName` -> red, "S15.55: the titled broken tile's accessible name is "2002, cannot be used".
    //       shared/wallpaper_manifest.cpp, parse()'s invalid-JSON reason "wallpaper.json is not valid JSON (at
    //       byte {})." made "... is not valid (at byte {})." (control_batch 2026-11-10, reverted) -> red, "S15.55:
    //       ... the row's reason is "wallpaper.json is not valid (at byte 1)."".
    if (!titled) {
        expect(false, QStringLiteral("S15.55: the titled broken tile is not among the delegates at the grid's end: [%1]").arg(keptPaths.join(u", ")));
    } else {
        QQmlExpression name(qmlContext(titled), titled, QStringLiteral("Accessible.name"));
        const QString got = name.evaluate().toString();
        const QString problem = titled->property("modelData").value<Wallpaper>().problem;
        const QString want = webTitle + QStringLiteral(", cannot be used: ") + problem;
        expect(!name.hasError() && got == want && problem == u"It is a web wallpaper, which WallpaperX cannot show yet.",
               QStringLiteral("S15.55: the titled broken tile's accessible name is \"%1\"%2, not \"%3\"")
                   .arg(got, name.hasError() ? QStringLiteral(" (") + name.error().toString() + u')' : QString(), want));
    }
    if (!broken) {
        expect(false, QStringLiteral("S15.55: the broken tile is not among the delegates at the grid's end: [%1]").arg(keptPaths.join(u", ")));
    } else {
        QQmlExpression name(qmlContext(broken), broken, QStringLiteral("Accessible.name"));
        const QString got = name.evaluate().toString();
        const QString problem = broken->property("modelData").value<Wallpaper>().problem;
        const QString want = badName + QStringLiteral(", cannot be used: ") + problem;
        const bool reasonIsJson = QRegularExpression(QStringLiteral("^wallpaper\\.json is not valid JSON \\(at byte \\d+\\)\\.$")).match(problem).hasMatch();
        expect(!name.hasError() && got == want && reasonIsJson,
               QStringLiteral("S15.55: the broken tile's accessible name is \"%1\"%2, not \"%3\"; the row's reason is \"%4\"")
                   .arg(got, name.hasError() ? QStringLiteral(" (") + name.error().toString() + u')' : QString(), want, problem));
    }

    // GOAL: S15.52 -- when a wallpaper far above the visible rows changes, the grid stays where the
    //       user scrolled it and every tile it holds is kept, not rebuilt.
    // WHY-THIS-SHAPE: the changed wallpaper is one whose tile is not instantiated at the grid's
    //       end, so nothing held has a reason to change; each held tile is kept by a QPointer, so
    //       a rebuilt one reads as destroyed even if a new one took its place.
    // CONTROL: control_batch.sh, re-run 2026-12-20 on the filtered grid, each alone, reverted: app/library/library_manager.cpp,
    //       WallpaperListModel::assign() made a reset (`beginResetModel(); m_rows = std::move(wallpapers);
    //       endResetModel(); return;` first) -> red, "S15.52: after tile01 changed (reread 1) the grid's contentY went";
    //       app/qml/LibraryView.qml, the shown model's `model: root.shelf.model` made
    //       `root.library.wallpapers` (re-run 2026-12-22) -> red, the same line; IN_CLOSE_WRITE, IN_MODIFY and IN_ATTRIB deleted from
    //       app/library/folder_watcher.cpp's kInsideEvents, so the rewrite is never re-read -> red, "(reread 0)". (Without
    //       IN_CLOSE_WRITE alone the two others still report it, and this stays green.)
    // COVERAGE-ASSERT: the grid was scrolled away from the top, a wallpaper with no tile was found,
    //       and at least a screenful of tiles was held.
    expect(scrolled > 0 && changed >= 0 && kept.size() >= 8,
           QStringLiteral("S15.52: the grid was not scrolled away from its top (contentY %1, %2 tiles held, a row with no tile %3)")
               .arg(scrolled).arg(kept.size()).arg(changed));
    if (changed < 0) {
        return;
    }
    // The same bytes, so the new stamp must come from the modification time: set two seconds on,
    // before the close, rather than hoped for from the clock. A file system that keeps the old one
    // leaves nothing the library could see, so that is not verified rather than graded.
    // CONTROL: test-side, by hand 2026-09-28, the time set to `target.stamp.modifiedNs` itself -> "NOT VERIFIED
    //       -- S15.52 (the grid keeps its place) ... kept the modification time"; restored.
    const Wallpaper target = library.wallpapers().value(changed);
    const QString manifest = target.filePath + QStringLiteral("/wallpaper.json");
    const auto bytes = readBytes(manifest);
    const auto modified = bytes ? rewriteWithTime(manifest, *bytes, target.stamp.modifiedNs + 2'000'000'000) : std::nullopt;
    if (!modified) {
        harnessFailure("S15.52: " + target.fileName.toStdString() + " could not be rewritten");
        return;
    }
    if (*modified == target.stamp.modifiedNs) {
        notVerified("S15.52 (the grid keeps its place)",
                    "the file system kept the modification time of " + target.fileName.toStdString() + ", so its rewrite is not a change");
        return;
    }
    const bool reread = waitUntil([&] { return library.wallpapers().value(changed).stamp != target.stamp; }, kWaitMs);
    settleEvents(window);
    int survived = 0;
    for (qsizetype i = 0; i < kept.size(); ++i) {
        survived += kept[i] && pathOf(kept[i]) == keptPaths[i];
    }
    const double now = gridView->property("contentY").toDouble();
    expect(reread && std::abs(now - scrolled) < 0.5 && survived == kept.size(),
           QStringLiteral("S15.52: after %1 changed (reread %2) the grid's contentY went %3 -> %4 and %5 of %6 tiles survived")
               .arg(target.fileName).arg(reread).arg(scrolled).arg(now).arg(survived).arg(kept.size()));
}

// Five wallpapers, of every kind, in the folder `dir` and in Steam at `steam`; false where they could not be written.
bool writeKinds(const QString& dir, const QString& steam) {
    OrderedJson painting = planManifest();
    painting["type"] = "static";
    painting["title"] = "Rain Painting";
    painting.erase("properties");
    return writeFolder(dir + QStringLiteral("/a"), planEntries(titled("Rain on Glass"))).isEmpty() &&
           writeFolder(dir + QStringLiteral("/b"), planEntries(titled("Harbour"))).isEmpty() &&
           writeFolder(dir + QStringLiteral("/c"), planEntries(jsonBytes(painting))).isEmpty() && writeSteamRoot(steam, {steam}).isEmpty() &&
           writeItem(steam, QStringLiteral("5001"), sceneItem(QStringLiteral("Rain Scene"))).isEmpty() &&
           writeItem(steam, QStringLiteral("5002"), webItem(QStringLiteral("Web Rain"))).isEmpty();
}

// S15.1273: the tab row with less room than its tabs take.
void narrowTabs(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    const QString dir = root + QStringLiteral("/narrow");
    const QString steam = root + QStringLiteral("/narrow-steam");
    if (!writeKinds(dir, steam)) {
        harnessFailure("S15.1273: the wallpapers of each kind could not be written");
        return;
    }
    LibraryManager library(dir, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    Importer importer(root + QStringLiteral("/narrow-drop"), dir, 30);
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 5; }, kWaitMs)) {
        harnessFailure("S15.1273: the five wallpapers were never listed");
        return;
    }
    const auto view = loadLibrary(engine, window, library, importer);
    window.requestActivate();
    if (!view || !settleEvents(window) || !QTest::qWaitForWindowActive(&window)) {
        notVerified("S15.1273", "the library view did not load, was never laid out or never had the keyboard");
        return;
    }
    const QStringList names{QStringLiteral("All"), QStringLiteral("Scenes"), QStringLiteral("Videos"), QStringLiteral("Pictures"), QStringLiteral("Favourites")};
    const QStringList kinds{QStringLiteral("all"), QStringLiteral("scene"), QStringLiteral("video"), QStringLiteral("static"), QStringLiteral("favourite")};
    QList<QQuickItem*> tabs;
    for (const QString& name : names) tabs.append(buttonNamed(view.get(), name));
    QQuickItem* const search = firstInheriting(view.get(), "QQuickTextField");
    QQuickItem* const sort = firstInheriting(view.get(), "QQuickComboBox");
    QQuickItem* const plus = buttonNamed(view.get(), QStringLiteral("Import wallpapers"));
    QQuickItem* const gear = buttonNamed(view.get(), QStringLiteral("Settings"));
    if (tabs.contains(nullptr) || search == nullptr || sort == nullptr || plus == nullptr || gear == nullptr) {
        harnessFailure("S15.1273: the tabs, the sort list, the search, Import or Settings could not be found in the view");
        return;
    }
    // The part of a tab the user sees: within the view, whatever clips it, and left of the sort list.
    const auto seen = [&](const QQuickItem* tab) {
        QRectF part = rectOf(tab) & QRectF(0, 0, rectOf(sort).left(), view->height());
        for (const QQuickItem* above = tab->parentItem(); above != nullptr; above = above->parentItem()) {
            if (above->clip()) part &= rectOf(above);
        }
        return part;
    };
    // In reach: whole, or, where the row has not the room for that, all the row shows; enough to click.
    double row = 0;
    const auto inReach = [&](const QQuickItem* tab) { return seen(tab).width() >= std::min(tab->width(), row) - 1 && seen(tab).width() >= 24; };
    const auto kind = [&] { return view->property("kind").toString(); };

    // GOAL: S15.1273 -- in a view too narrow for all five tabs, down to the narrowest the window allows, the chosen one stays in view as the view
    //       narrows, each can be brought into view with the Tab key and by dragging the row, and then chosen with Space or a click; a drag
    //       chooses none. The sort list, the search, Import and Settings are whole beside the tabs, each taking its click.
    // WHY-THIS-SHAPE: keys and drags as the user gives them, never the row's own scroll; what is seen of a tab is what everything over it leaves, since one
    //       scrolled out still counts as shown. A tab the narrowest row cannot hold whole must fill it.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: the row's onWidthChanged deleted -> red, "S15.1273: in a
    //       library 400 px wide 0 px of the chosen tab, Favourites, are in view"; the tab's onVisualFocusChanged deleted -> red, "S15.1273: in a
    //       library 400 px wide Tab reached and Space chose ["; the row given `interactive: false` -> red, "S15.1273: in a library 400 px wide
    //       dragging reached and a click chose ["; a tab chosen as it is pressed -> red, "the drag chose 1"; the search's resting width made
    //       200 px -> red, "the sort list is at"; the sort list never drawn as its icon -> red, the same.
    // COVERAGE-ASSERT: at both widths some tab is out of view at first, and all five are chosen in each of the two ways.
    QSignalSpy toImport(view.get(), SIGNAL(importRequested()));
    QSignalSpy toSettings(view.get(), SIGNAL(settingsRequested()));
    const double least = view->property("leastWidth").toDouble();
    if (least <= 0 || least >= 400) {
        expect(false, QStringLiteral("S15.1273: the least width of the library is %1").arg(least));
        return;
    }
    int chosen = 0;
    for (const double width : {400.0, std::ceil(least)}) {
        const QString at = QStringLiteral("S15.1273: in a library %1 px wide ").arg(width);
        view->setWidth(window.width());
        settleEvents(window);
        click(window, tabs[4]);
        view->setWidth(width);
        settleEvents(window);
        row = 0;
        for (const QQuickItem* tab : std::as_const(tabs)) row += std::max(0.0, seen(tab).width());
        if (kind() != u"favourite" || std::ranges::all_of(tabs, inReach)) {
            expect(false, at + QStringLiteral("nothing can be graded: the kind chosen is \"%1\", and the row shows %2 px of its tabs").arg(kind()).arg(row));
            return;
        }
        expect(inReach(tabs[4]), at + QStringLiteral("%1 px of the chosen tab, Favourites, are in view, of a row of %2").arg(seen(tabs[4]).width()).arg(row));

        const QList<QRectF> beside{rectOf(sort), rectOf(search), rectOf(plus), rectOf(gear)};
        const bool whole = beside[0].left() >= 0 && beside[0].right() <= beside[1].left() + 0.5 && beside[1].right() <= beside[2].left() + 0.5 &&
                           beside[2].right() <= beside[3].left() + 0.5 && beside[3].right() <= width + 0.5;
        QObject* const list = sort->property("popup").value<QObject*>();
        click(window, sort);
        const bool sorts = list && waitUntil([&] { return list->property("opened").toBool(); }, kWaitMs);
        QTest::keyClick(&window, Qt::Key_Escape);
        const bool closed = sorts && waitUntil([&] { return !list->property("visible").toBool(); }, kWaitMs) && settleEvents(window);
        toImport.clear();
        toSettings.clear();
        click(window, plus);
        click(window, gear);
        click(window, search);
        expect(whole && closed && toImport.size() == 1 && toSettings.size() == 1 && search->hasActiveFocus(),
               at + QStringLiteral("the sort list is at %1 to %2, the search to %3, Import to %4 and Settings to %5; clicked, the list opened %6, Import asked %7 time(s), "
                                   "Settings %8 and the search took the keyboard %9")
                        .arg(beside[0].left()).arg(beside[0].right()).arg(beside[1].right()).arg(beside[2].right()).arg(beside[3].right()).arg(sorts)
                        .arg(toImport.size()).arg(toSettings.size()).arg(search->hasActiveFocus()));

        // Round with Tab from the search, twice at most.
        QStringList byKeys;
        for (int i = 0; i < 24 && byKeys.size() < names.size(); ++i) {
            QTest::keyClick(&window, Qt::Key_Tab);
            settleEvents(window);
            const qsizetype on = tabs.indexOf(window.activeFocusItem());
            if (on < 0) continue;
            const bool reached = inReach(tabs[on]);
            QTest::keyClick(&window, Qt::Key_Space);
            settleEvents(window);
            byKeys.append(reached && kind() == kinds[on] ? names[on] : QStringLiteral("%1 (in view %2, chose \"%3\")").arg(names[on]).arg(reached).arg(kind()));
        }
        expect(byKeys == names, at + QStringLiteral("Tab reached and Space chose [%1]").arg(byKeys.join(u", ")));

        // A drag of the row that far, from the middle of what it shows of its tabs, and what it scrolls on by itself.
        const auto drag = [&](int by) {
            QRectF shown;
            for (const QQuickItem* tab : std::as_const(tabs)) {
                if (!seen(tab).isEmpty()) shown |= seen(tab);
            }
            const QPoint from = shown.center().toPoint();
            QTest::mousePress(&window, Qt::LeftButton, {}, from);
            for (int i = 1; i <= 10; ++i) QTest::mouseMove(&window, from + QPoint(by * i / 10, 0), 5);
            QTest::mouseRelease(&window, Qt::LeftButton, {}, from + QPoint(by, 0), 100);
            const QQuickItem* const strip = scrolledBy(tabs[0]);
            return waitUntil([&] { return strip == nullptr || !strip->property("moving").toBool(); }, kWaitMs) && settleEvents(window);
        };
        QStringList byDrag;
        // To the left end first, then each in turn.
        for (int i = 0; i < 12 && !inReach(tabs[0]); ++i) drag(40);
        for (qsizetype i = 0; i < tabs.size(); ++i) {
            const QString before = kind();
            bool rested = true;
            for (int tries = 0; tries < 24 && !inReach(tabs[i]); ++tries) rested = drag(-20) && rested;
            const bool reached = inReach(tabs[i]);
            const bool untouched = kind() == before;
            if (reached) QTest::mouseClick(&window, Qt::LeftButton, {}, seen(tabs[i]).center().toPoint());
            settleEvents(window);
            byDrag.append(reached && rested && untouched && kind() == kinds[i]
                              ? names[i] : QStringLiteral("%1 (in view %2, the drag chose %3, a click \"%4\")").arg(names[i]).arg(reached).arg(!untouched).arg(kind()));
        }
        expect(byDrag == names, at + QStringLiteral("dragging reached and a click chose [%1]").arg(byDrag.join(u", ")));
        chosen += int(byKeys.size() + byDrag.size());
    }
    expect(chosen == 20, QStringLiteral("S15.1273: %1 of 20 choices were graded").arg(chosen));
}

// S15.1254: the tabs and the search.
void tabsAndSearch(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    const QString dir = root + QStringLiteral("/kinds");
    const QString steam = root + QStringLiteral("/kinds-steam");
    if (!writeKinds(dir, steam)) {
        harnessFailure("S15.1254: the wallpapers of each kind could not be written");
        return;
    }
    LibraryManager library(dir, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    Importer importer(root + QStringLiteral("/kinds-drop"), dir, 30);
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 5; }, kWaitMs)) {
        harnessFailure("S15.1254: the five wallpapers were never listed");
        return;
    }
    const auto view = loadLibrary(engine, window, library, importer);
    if (!view || !settleEvents(window)) {
        notVerified("S15.1254", "the library view did not load or was never laid out");
        return;
    }
    // The titles shown, by name.
    const auto titles = [&] {
        settleEvents(window);
        QList<QQuickItem*> tiles;
        collect<Wallpaper>(view.get(), tiles);
        QStringList out;
        for (const QQuickItem* tile : tiles) {
            if (tile->isVisible()) out.append(tile->property("modelData").value<Wallpaper>().displayTitle());
        }
        out.sort();
        return out.join(u", ");
    };
    const auto tab = [&](const char* name) { return buttonNamed(view.get(), QString::fromLatin1(name)); };
    const auto tabs = [&] {
        QStringList out;
        for (const char* name : {"All", "Scenes", "Videos", "Pictures", "Favourites"}) out.append(tabReads(view.get(), name));
        return out.join(u", ");
    };

    // GOAL: S15.1254 -- the tabs say how many wallpapers of each kind there are and show those alone; All shows every one, what
    //       WallpaperX cannot show included.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: matches() without its kind test -> red,
    //       "S15.1254: the tabs show"; `listed.counts` counting usable ones alone -> red, "S15.1254: the tabs read"; the tab's onClicked
    //       made `{}` -> red, "S15.1254: the tabs show".
    const QString counted = tabs();
    expect(counted == u"All 5, Scenes 1, Videos 2, Pictures 1, Favourites 0", QStringLiteral("S15.1254: the tabs read [%1]").arg(counted));
    QStringList perTab;
    for (const char* name : {"Scenes", "Videos", "Pictures", "All"}) {
        click(window, tab(name));
        perTab.append(QString::fromLatin1(name) + QStringLiteral(": ") + titles());
    }
    const QStringList wanted{QStringLiteral("Scenes: Rain Scene"), QStringLiteral("Videos: Harbour, Rain on Glass"), QStringLiteral("Pictures: Rain Painting"),
                             QStringLiteral("All: Harbour, Rain Painting, Rain Scene, Rain on Glass, Web Rain")};
    expect(perTab == wanted, QStringLiteral("S15.1254: the tabs show [%1]").arg(perTab.join(u" | ")));

    // GOAL: S15.1254 -- the search shows the titles holding what is typed, whatever its case and the blanks around it, within the
    //       tab; one that matches nothing says so.
    // WHY-THIS-SHAPE: typed into the field with keys, after a click in it, as the user does.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: matches() without `toLowerCase()` on the
    //       title -> red, "S15.1254: a search for "; the search read untrimmed -> red, the same; the "Nothing matches." label
    //       given `visible: false` -> red, "S15.1254: a search nothing matches shows".
    QQuickItem* field = firstInheriting(view.get(), "QQuickTextField");
    click(window, field);
    type(window, QStringLiteral(" rAin "));
    const QString found = titles();
    click(window, tab("Videos"));
    const QString foundVideos = titles();
    expect(field && found == u"Rain Painting, Rain Scene, Rain on Glass, Web Rain" && foundVideos == u"Rain on Glass",
           QStringLiteral("S15.1254: a search for \" rAin \" shows [%1], and among the videos [%2]").arg(found, foundVideos));
    click(window, field);
    type(window, QStringLiteral("zz"));
    const QString none = titles();
    expect(none.isEmpty() && textReading(view.get(), QStringLiteral("Nothing matches.")),
           QStringLiteral("S15.1254: a search nothing matches shows [%1] and says so %2").arg(none).arg(textReading(view.get(), QStringLiteral("Nothing matches.")) != nullptr));
}

// S15.1254: wallpapers that come while only some are shown.
void comeWhileFiltered(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    const QString dir = root + QStringLiteral("/coming");
    const QString steam = root + QStringLiteral("/coming-steam");
    if (!writeKinds(dir, steam)) {
        harnessFailure("S15.1254: the wallpapers of each kind could not be written");
        return;
    }
    LibraryManager library(dir, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    Importer importer(root + QStringLiteral("/coming-drop"), dir, 30);
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 5; }, kWaitMs)) {
        harnessFailure("S15.1254: the five wallpapers were never listed");
        return;
    }
    const auto view = loadLibrary(engine, window, library, importer);
    if (!view || !settleEvents(window)) {
        notVerified("S15.1254 (wallpapers that come)", "the library view did not load or was never laid out");
        return;
    }

    // GOAL: S15.1254 -- a wallpaper that comes while a search is typed shows only if it matches that; one that comes while the
    //       Favourites tab is open does not show there; the tabs' counts follow.
    // WHY-THIS-SHAPE: the two that come during the search are both videos, so only the search can tell them apart, and the count is
    //       waited for first, so the page has provably taken the new list; the one that matches nothing comes last, so nothing read
    //       after it puts it right.
    // CONTROL: 2026-12-22: seen red on the code as it stands, "S15.1254: with two more videos (counted 1) the search shows [Late
    //       Harbour, Late Rain, Rain on Glass]" and "S15.1254: with a third come (counted 1) the
    //       Favourites tab shows [Harbour, Late Fog]": app/qml/LibraryView.qml's onWallpapersChanged runs before app/library_shelf.cpp has
    //       given the grid the new rows. Green in a control_batch.sh slot with the shelf saying when it has, and the view judging then.
    click(window, firstInheriting(view.get(), "QQuickTextField"));
    type(window, QStringLiteral("rain"));
    click(window, buttonNamed(view.get(), QStringLiteral("Videos")));
    // Whole at once, as an import does.
    const auto come = [&](const char* folder, const char* title) {
        return moveInFolder(root + QStringLiteral("/coming-staged"), dir, QLatin1String(folder), planEntries(titled(title))).isEmpty();
    };
    if (!come("d", "Late Rain") || !come("e", "Late Harbour")) {
        harnessFailure("S15.1254: two more videos could not be written");
        return;
    }
    library.rescan();
    const bool came = waitUntil([&] { return tabReads(view.get(), "Videos") == u"Videos 4"; }, kWaitMs);
    settleEvents(window);
    const QString withMore = titlesOf(view.get());
    expect(came && withMore == u"Late Rain, Rain on Glass", QStringLiteral("S15.1254: with two more videos (counted %1) the search shows [%2]").arg(came).arg(withMore));

    click(window, buttonNamed(view.get(), QStringLiteral("Clear search")));
    shelfOf(view).setFavourite(dir + QStringLiteral("/b"), true);
    click(window, buttonNamed(view.get(), QStringLiteral("Favourites")));
    const QString before = titlesOf(view.get());
    if (!come("f", "Late Fog")) {
        harnessFailure("S15.1254: a third video could not be written");
        return;
    }
    library.rescan();
    const bool third = waitUntil([&] { return tabReads(view.get(), "Videos") == u"Videos 5"; }, kWaitMs);
    settleEvents(window);
    const QString after = titlesOf(view.get());
    expect(before == u"Harbour" && third && after == u"Harbour" && tabReads(view.get(), "Favourites") == u"Favourites 1",
           QStringLiteral("S15.1254: with a third come (counted %1) the Favourites tab shows [%2], where it showed [%3]").arg(third).arg(after, before));
}

// S15.1310-S15.1313: the hearts, the Favourites tab and the sort list.
void favouritesAndOrder(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    constexpr const char* goals = "S15.1310-S15.1313 (the hearts and the sort list)";
    const QString dir = root + QStringLiteral("/hearts");
    const QString steam = root + QStringLiteral("/hearts-steam");
    if (!writeKinds(dir, steam)) {
        harnessFailure(std::string(goals) + ": the wallpapers of each kind could not be written");
        return;
    }
    LibraryManager library(dir, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    Importer importer(root + QStringLiteral("/hearts-drop"), dir, 30);
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 5; }, kWaitMs)) {
        harnessFailure(std::string(goals) + ": the five wallpapers were never listed");
        return;
    }
    const QPoint away(window.width() - 2, window.height() - 2);
    QTest::mouseMove(&window, away);
    const auto view = loadLibrary(engine, window, library, importer);
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the library view did not load or was never laid out");
        return;
    }
    LibraryShelf& shelf = shelfOf(view);
    const QString harbour = dir + QStringLiteral("/b");
    const auto tile = [&](const char* title) { return tileTitled(view.get(), title); };
    const auto openTab = [&](const char* name) { return click(window, buttonNamed(view.get(), QString::fromLatin1(name))); };
    const auto shownHeart = [&](const char* title) {
        const QQuickItem* heart = heartOf(tile(title));
        return heart && heart->isVisible();
    };
    const auto pointAt = [&](const QPoint& where) {
        QTest::mouseMove(&window, where);
        settleEvents(window);
    };
    // The names of the favourites' folders.
    const auto marked = [&] {
        QStringList names;
        for (const QString& path : shelf.favourites()) names.append(path.section(u'/', -1));
        return names.join(u", ");
    };

    // GOAL: S15.1310 -- a tile's heart shows under the pointer; a click on it marks the wallpaper as a favourite and opens nothing, a
    //       second click unmarks it. A marked one's heart shows without the pointer too.
    // WHY-THIS-SHAPE: the heart lies over the click that opens the tile, so what the view asks for is counted.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: the heart's onClicked made `{}` -> red,
    //       "S15.1310: a click on Harbour's heart marked []"; onClicked always marking -> red, "a second click left [b]"; the heart shown
    //       only while hovered -> red, "with the pointer away it shows 0"; shown always -> red, "S15.1310: before the pointer came"; the
    //       heart put under the tile's MouseArea -> red, "S15.1310: a click on Harbour's heart marked [], opening 1".
    QSignalSpy opened(view.get(), SIGNAL(opened(QString)));
    QSignalSpy setAsked(view.get(), SIGNAL(setRequested()));
    if (!tile("Harbour") || rectOf(tile("Harbour")).contains(QPointF(away))) {
        harnessFailure(std::string(goals) + ": Harbour has no tile, or the \"away\" corner lies on it");
        return;
    }
    const bool before = shownHeart("Harbour");
    pointAt(centreOf(tile("Harbour")));
    const bool under = shownHeart("Harbour");
    expect(!before && under, QStringLiteral("S15.1310: before the pointer came Harbour's heart was shown %1, under it %2").arg(before).arg(under));
    click(window, heartOf(tile("Harbour")));
    const QString once = marked();
    pointAt(away);
    const bool stays = shownHeart("Harbour");
    click(window, heartOf(tile("Harbour")));
    const QString twice = marked();
    pointAt(away);
    expect(once == u"b" && stays && twice.isEmpty() && !shownHeart("Harbour") && opened.isEmpty() && setAsked.isEmpty(),
           QStringLiteral("S15.1310: a click on Harbour's heart marked [%1], opening %2 and setting %3 time(s); with the pointer away it shows %4, and a second click left [%5]")
               .arg(once).arg(opened.size()).arg(setAsked.size()).arg(stays).arg(twice));

    // GOAL: S15.1311 -- the Favourites tab says how many favourites the library has, one that is gone from it not counted, and shows
    //       those alone; with none it says how to mark one.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: matches() without its favourite test -> red,
    //       "S15.1311: with no favourites"; favouriteCount made the shelf's own count -> red, "the tab reads [Favourites 3"; the sentence
    //       for no favourites made "Nothing matches." -> red, "S15.1311: with no favourites".
    openTab("Favourites");
    const QString none = titlesOf(view.get());
    const bool told = textReading(view.get(), QStringLiteral("No favourites yet. Mark one with its heart.")) != nullptr;
    expect(none.isEmpty() && told && tabReads(view.get(), "Favourites") == u"Favourites 0",
           QStringLiteral("S15.1311: with no favourites the tab reads [%1], shows [%2] and says how to mark one %3").arg(tabReads(view.get(), "Favourites"), none).arg(told));
    openTab("All");
    shelf.setFavourite(dir + QStringLiteral("/no-longer-here"), true);
    shelf.setFavourite(harbour, true);
    shelf.setFavourite(dir + QStringLiteral("/c"), true);
    settleEvents(window);
    openTab("Favourites");
    const QString two = titlesOf(view.get());
    expect(two == u"Harbour, Rain Painting" && tabReads(view.get(), "Favourites") == u"Favourites 2",
           QStringLiteral("S15.1311: with two favourites the tab reads [%1] and shows [%2]").arg(tabReads(view.get(), "Favourites"), two));

    // GOAL: S15.1312 -- among the favourites a second click where the first one was unmarks nothing else: the wallpaper just unmarked
    //       stays under the pointer, so a double click marks it again. Unmarked, it is gone once the tab is opened again.
    // WHY-THIS-SHAPE: two clicks at one point with the view laid out between them, as a double click a person makes has it; sent in one
    //       go, nothing would have moved yet.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: onFavouredChanged calling refilter() -> red,
    //       "S15.1312: two clicks on the first heart of [Harbour, Rain Painting, Rain on Glass] left"; `favoured`
    //       keeping whatever was once marked -> red, "S15.1312: one click left".
    shelf.setFavourite(dir + QStringLiteral("/no-longer-here"), false);
    shelf.setFavourite(dir + QStringLiteral("/a"), true);
    settleEvents(window);
    const QList<QQuickItem*> all = tilesOf(view.get());
    if (all.size() != 3 || heartOf(all.front()) == nullptr) {
        expect(false, QStringLiteral("S15.1312: the third favourite did not come: the tab shows [%1]").arg(titlesOf(view.get())));
        return;
    }
    const QString three = titlesOf(view.get());
    const QPoint heart = centreOf(heartOf(all.front()));
    const auto press = [&] {
        QTest::mouseClick(&window, Qt::LeftButton, {}, heart);
        settleEvents(window);
    };
    press();
    const QString one = marked();
    press();
    const QString back = marked();
    expect(!one.contains(u'b') && one.size() < back.size() && back == u"a, b, c",
           QStringLiteral("S15.1312: two clicks on the first heart of [%1] left [%2] and then [%3]").arg(three, one, back));
    press();
    const QString still = titlesOf(view.get());
    openTab("All");
    openTab("Favourites");
    const QString reopened = titlesOf(view.get());
    expect(still == three && reopened == three.section(QStringLiteral(", "), 1),
           QStringLiteral("S15.1312: one click left [%1] shown, and the tab opened again [%2]").arg(still, reopened));

    // GOAL: S15.1313 -- the sort list offers Name, Recently added, Recently set and Kind, says the one chosen, and a click on one puts
    //       the wallpapers in that order. (What each order is, app_library_shelf grades.)
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: the list's onActivated made `{}` -> red,
    //       "S15.1313: Kind chosen"; the second and third entries' orders swapped -> red, "S15.1313: Recently set chosen";
    //       the grid's model made `root.library.wallpapers` -> red, "S15.1313: Kind chosen".
    // COVERAGE-ASSERT: each of the four was chosen by a click, and they gave at least two different lists.
    openTab("All");
    QQuickItem* const box = firstInheriting(view.get(), "QQuickComboBox");
    QObject* const popup = box ? box->property("popup").value<QObject*>() : nullptr;
    if (popup == nullptr) {
        harnessFailure(std::string(goals) + ": the sort list could not be found");
        return;
    }
    const std::pair<const char*, LibraryShelf::Order> choices[] = {{"Kind", LibraryShelf::Order::Kind},
                                                                   {"Recently set", LibraryShelf::Order::RecentlySet},
                                                                   {"Recently added", LibraryShelf::Order::RecentlyAdded},
                                                                   {"Name", LibraryShelf::Order::Name}};
    QSet<QString> lists;
    for (const auto& [name, order] : choices) {
        click(window, box);
        const bool came = waitUntil([&] { return popup->property("opened").toBool(); }, kWaitMs) && settleEvents(window);
        QQuickItem* const inside = popup->property("contentItem").value<QQuickItem*>();
        QStringList offered;
        QList<QQuickItem*> entries = came && inside ? allInheriting(inside, "QQuickItemDelegate") : QList<QQuickItem*>();
        std::ranges::sort(entries, {}, topOf);
        for (const QQuickItem* entry : std::as_const(entries)) offered.append(entry->property("text").toString());
        const qsizetype at = offered.indexOf(QLatin1String(name));
        if (at < 0) {
            expect(false, QStringLiteral("S15.1313: the sort list (opened %1) offers [%2], and no %3").arg(came).arg(offered.join(u", "), QLatin1String(name)));
            return;
        }
        QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(entries[at]));
        const bool closed = waitUntil([&] { return !popup->property("visible").toBool(); }, kWaitMs) && settleEvents(window);
        QStringList wanted;
        for (int row = 0; row < shelf.model()->rowCount(); ++row) {
            wanted.append(shelf.model()->data(shelf.model()->index(row, 0), shelf.model()->roleNames().key("modelData")).value<Wallpaper>().displayTitle());
        }
        const QString shows = titlesOf(view.get());
        lists.insert(shows);
        expect(offered == QStringList{QStringLiteral("Name"), QStringLiteral("Recently added"), QStringLiteral("Recently set"), QStringLiteral("Kind")} && closed &&
                   shelf.order() == order && box->property("displayText").toString() == QLatin1String(name) && wanted.size() == 5 && shows == wanted.join(u", "),
               QStringLiteral("S15.1313: %1 chosen of [%2] (closed %3), the order is %4, the box says %5 and the library shows [%6], not [%7]")
                   .arg(QLatin1String(name), offered.join(u", ")).arg(closed).arg(int(shelf.order())).arg(box->property("displayText").toString(), shows, wanted.join(u", ")));
    }
    expect(lists.size() >= 2, QStringLiteral("S15.1313: the four orders all showed one list"));
}

// S15.1318-S15.1320: the search box, used.
void searchBox(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    constexpr const char* goals = "S15.1318-S15.1320 (the search box)";
    const QString dir = root + QStringLiteral("/searched");
    const QString steam = root + QStringLiteral("/searched-steam");
    if (!writeKinds(dir, steam)) {
        harnessFailure(std::string(goals) + ": the wallpapers of each kind could not be written");
        return;
    }
    LibraryManager library(dir, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    Importer importer(root + QStringLiteral("/searched-drop"), dir, 30);
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 5; }, kWaitMs)) {
        harnessFailure(std::string(goals) + ": the five wallpapers were never listed");
        return;
    }
    const auto view = loadLibrary(engine, window, library, importer);
    window.requestActivate();
    if (!view || !settleEvents(window) || !QTest::qWaitForWindowActive(&window)) {
        notVerified(goals, "the library view did not load, was never laid out or never had the keyboard");
        return;
    }
    QQuickItem* const field = firstInheriting(view.get(), "QQuickTextField");
    QQuickItem* const clear = buttonNamed(view.get(), QStringLiteral("Clear search"));
    QQuickItem* const sort = firstInheriting(view.get(), "QQuickComboBox");
    QQuickItem* const gear = buttonNamed(view.get(), QStringLiteral("Settings"));
    if (field == nullptr || clear == nullptr || sort == nullptr || gear == nullptr || !tileTitled(view.get(), "Rain Scene")) {
        harnessFailure(std::string(goals) + ": the search, its clear button, the sort list, Settings or a tile could not be found");
        return;
    }
    const auto text = [&] { return field->property("text").toString(); };
    // Once its width has been the same for longer than its animation takes; false where it never is.
    const auto stopped = [&] {
        double last = -1;
        QElapsedTimer same;
        same.start();
        return waitUntil([&] {
            if (field->width() != last) {
                last = field->width();
                same.restart();
            }
            return same.elapsed() > 300;
        }, kWaitMs) && settleEvents(window);
    };

    // GOAL: S15.1320 -- clicked, the search box grows to its left, over the sort list alone; no tab, nor Import or Settings, moves, and
    //       the sort list keeps its icon and opens. It stays grown while it holds text, and goes back once it is empty and left.
    // WHY-THIS-SHAPE: every place is compared with the one at rest, taken before the first click; growing is waited for by the box
    //       passing its resting width and then standing still, so a box that never grows fails there and is not measured as grown.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: onInUseChanged made `{}` -> red, "S15.1320:
    //       clicked, the search box never grew"; the search's width given twice `bar.grownBy` -> red, "S15.1320: grown, the search box";
    //       inUse without `searchField.length > 0` -> red, "S15.1320: left with text in it"; `growing.to` always 1 -> red, "S15.1320:
    //       emptied and left".
    const auto places = [&] {
        QStringList out;
        for (const char* name : {"All", "Scenes", "Videos", "Pictures", "Favourites", "Import wallpapers", "Settings"}) {
            const QRectF at = rectOf(buttonNamed(view.get(), QString::fromLatin1(name)));
            out.append(QStringLiteral("%1 %2-%3").arg(QLatin1String(name)).arg(at.left()).arg(at.right()));
        }
        return out.join(u", ");
    };
    const double rest = field->width();
    const double right = rectOf(field).right();
    const QString atRest = places();
    click(window, field);
    if (!waitUntil([&] { return field->width() > rest + 20; }, kWaitMs) || !stopped()) {
        expect(false, QStringLiteral("S15.1320: clicked, the search box never grew, or never stopped: it is %1 px wide, and was %2").arg(field->width()).arg(rest));
        return;
    }
    const double grown = field->width();
    const QRectF beside = rectOf(sort);
    const QRectF lastTab = rectOf(buttonNamed(view.get(), QStringLiteral("Favourites")));
    expect(places() == atRest && std::abs(rectOf(field).right() - right) < 0.5 && beside.width() >= 34 && beside.right() <= rectOf(field).left() && beside.left() >= lastTab.right() - 0.5,
           QStringLiteral("S15.1320: grown, the search box is at %1 to %2 (it ended at %3), the sort list at %4 to %5, and the rest at [%6], not [%7]")
               .arg(rectOf(field).left()).arg(rectOf(field).right()).arg(right).arg(beside.left()).arg(beside.right()).arg(places(), atRest));

    // GOAL: S15.1318 -- a press anywhere outside the search box takes the keyboard from it and still does what it would: a wallpaper is
    //       opened, Settings asked for, by that one click. What was typed stays.
    // CONTROL: app/qml/style/TextField.qml, control_batch.sh 2026-12-22, each alone, reverted: the press handler's `control.focus = false`
    //       made `{}` -> red, "S15.1318: a click on a wallpaper"; the handler made a MouseArea that takes the press -> red, "S15.1318: a
    //       click on a wallpaper opened []".
    QSignalSpy opened(view.get(), SIGNAL(opened(QString)));
    QSignalSpy toSettings(view.get(), SIGNAL(settingsRequested()));
    type(window, QStringLiteral("rain"));
    const bool typing = field->hasActiveFocus() && text() == u"rain";
    click(window, tileTitled(view.get(), "Rain Scene"));
    const QString opens = opened.value(0).value(0).toString().section(u'/', -1);
    expect(typing && opened.size() == 1 && opens == u"5001" && !field->hasActiveFocus() && text() == u"rain",
           QStringLiteral("S15.1318: a click on a wallpaper opened [%1], %2 time(s), and left the box with the keyboard %3 and \"%4\" (typed %5)")
               .arg(opens).arg(opened.size()).arg(field->hasActiveFocus()).arg(text()).arg(typing));
    const bool stoppedFull = stopped();
    expect(stoppedFull && field->width() == grown, QStringLiteral("S15.1320: left with text in it the search box is %1 px wide, not %2").arg(field->width()).arg(grown));
    click(window, field);
    const bool backIn = field->hasActiveFocus();
    click(window, gear);
    expect(backIn && toSettings.size() == 1 && !field->hasActiveFocus(),
           QStringLiteral("S15.1318: a click on Settings asked for them %1 time(s) and left the box with the keyboard %2 (it had it before %3)")
               .arg(toSettings.size()).arg(field->hasActiveFocus()).arg(backIn));

    // GOAL: S15.1319 -- while the search holds text a button at its end empties it, and so does Escape, both leaving the keyboard in
    //       it and the tab as chosen; Escape in an empty box leaves it. An empty box has no such button.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: the button's onClicked without its
    //       forceActiveFocus() -> red, "S15.1319: the clear button left"; without its clear() -> red, the same; the button always
    //       visible -> red, "S15.1319: the clear button left"; Escape without clear() -> red, "S15.1319: Escape left"; Escape in an empty
    //       box made `{}` -> red, "a second one the keyboard 1".
    click(window, buttonNamed(view.get(), QStringLiteral("Videos")));
    const QString found = titlesOf(view.get());
    const bool offered = clear->isVisible();
    click(window, clear);
    const QString cleared = titlesOf(view.get());
    expect(offered && found == u"Rain on Glass" && text().isEmpty() && field->hasActiveFocus() && !clear->isVisible() && cleared == u"Harbour, Rain on Glass",
           QStringLiteral("S15.1319: the clear button left \"%1\", the keyboard in the box %2, itself shown %3, and the videos [%4], which were [%5] (offered %6)")
               .arg(text()).arg(field->hasActiveFocus()).arg(clear->isVisible()).arg(cleared, found).arg(offered));
    type(window, QStringLiteral("zz"));
    const QString typed = text();
    QTest::keyClick(&window, Qt::Key_Escape);
    settleEvents(window);
    const QString escaped = text();
    const bool kept = field->hasActiveFocus();
    QTest::keyClick(&window, Qt::Key_Escape);
    settleEvents(window);
    expect(typed == u"zz" && escaped.isEmpty() && kept && !field->hasActiveFocus() && titlesOf(view.get()) == u"Harbour, Rain on Glass",
           QStringLiteral("S15.1319: Escape left \"%1\" of \"%2\" and the keyboard in the box %3, a second one the keyboard %4, and the videos [%5]")
               .arg(escaped, typed).arg(kept).arg(field->hasActiveFocus()).arg(titlesOf(view.get())));
    expect(waitUntil([&] { return std::abs(field->width() - rest) < 0.5; }, kWaitMs) && settleEvents(window) && places() == atRest,
           QStringLiteral("S15.1320: emptied and left, the search box is %1 px wide, not %2, and the rest at [%3], not [%4]").arg(field->width()).arg(rest).arg(places(), atRest));
}

// S15.1255: the page, scrolled as a whole.
void pageScrolls(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    const QString dir = longLibrary(root);
    if (dir.isEmpty()) {
        harnessFailure("S15.1255: the library of forty wallpapers could not be built");
        return;
    }
    LibraryManager library(dir, 30);
    Importer importer(root + QStringLiteral("/busy-drop"), dir, 30);
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() >= kPackages; }, kWaitMs)) {
        harnessFailure("S15.1255: the library of forty wallpapers was never listed");
        return;
    }
    QQmlComponent stage(&engine);
    stage.setData(QByteArrayLiteral("import QtQuick\nRectangle { objectName: 'the screens' }"), QUrl(QStringLiteral("stage.qml")));
    const auto view = loadLibrary(engine, window, library, importer,
                                  {{QStringLiteral("stage"), QVariant::fromValue(&stage)}, {QStringLiteral("stageHeight"), 200.0}});
    if (!view || !settleEvents(window)) {
        notVerified("S15.1255", "the library view did not load or was never laid out");
        return;
    }
    QQuickItem* screens = nullptr;
    for (QQuickItem* item : allInheriting(view.get(), "QQuickRectangle")) {
        if (item->objectName() == u"the screens") screens = item;
    }
    QQuickItem* tab = buttonNamed(view.get(), QStringLiteral("Videos"));
    QQuickItem* search = firstInheriting(view.get(), "QQuickTextField");
    QQuickItem* gridView = firstInheriting(view.get(), "QQuickGridView");
    if (!screens || !tab || !search || !gridView) {
        harnessFailure("S15.1255: the screens, the tabs or the grid could not be found in the view");
        return;
    }
    const auto wheel = [&](int notches) {
        for (int i = 0; i < notches; ++i) wheelOver(window, view.get(), QPoint(0, -120));
        settleEvents(window);
    };
    // Tops of the screens and of the tab row, in the view.
    const auto places = [&] { return QStringLiteral("%1/%2").arg(std::round(topOf(screens))).arg(std::round(topOf(tab))); };

    // GOAL: S15.1255 -- the screens scroll away with the page, and the tab row goes up with them only as far as the top of the
    //       view, where it stays however far the wallpapers scroll on.
    // WHY-THIS-SHAPE: real wheel notches, 60 px each; read half way through the screens as well as past them, so a row pinned from
    //       the start is told from one that follows.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-20, each alone, reverted: the tab row's y made
    //       `root.stageHeight - (grid.contentY - (grid.headerItem?.y ?? 0))` (no stop at the top) -> red, "past them -720/-520"; made
    //       `0` -> red, "S15.1255: the screens' and the tab row's tops were 0/0"; made `root.stageHeight` -> red, "after two notches
    //       -120/200".
    const int lines = QGuiApplication::styleHints()->wheelScrollLines();
    QGuiApplication::styleHints()->setWheelScrollLines(3);
    const QString start = places();
    wheel(2);
    const QString half = places();
    wheel(10);
    const QString past = places();
    expect(start == u"0/200" && half == u"-120/80" && past == u"-720/0",
           QStringLiteral("S15.1255: the screens' and the tab row's tops were %1, after two notches %2, and past them %3; expected 0/200, -120/80 and -720/0")
               .arg(start, half, past));

    // GOAL: S15.1255 -- with wallpapers scrolled under the tab row, a press on its empty part opens none of them, and its tabs
    //       still work.
    // WHY-THIS-SHAPE: a wallpaper is first shown to lie under the very point pressed, or a press there would open none whatever the
    //       row does.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-21, each alone, reverted: the WindowHandle under the row's
    //       controls removed -> red, "S15.1255: a press on the tab row opened 1 wallpaper(s) lying under it"; the row's `z: 1` made
    //       `-1` -> red, the same. Given `enabled: false` it stays green: a disabled handle still keeps the press from the tile.
    //       The tab's onClicked made `{}` -> red, "S15.1255: a click on Videos, scrolled up, shows the kind "all"" (2026-12-20).
    QSignalSpy opened(view.get(), SIGNAL(opened(QString)));
    const double gap = (tab->mapToScene(QPointF(tab->width(), 0)).x() + 120 + search->mapToScene(QPointF(0, 0)).x()) / 2;
    const auto tileAt = [&](QPointF at) {
        QList<QQuickItem*> tiles;
        collect<Wallpaper>(view.get(), tiles);
        return std::ranges::any_of(tiles, [&](QQuickItem* tile) { return tile->mapRectToScene(QRectF(0, 0, tile->width(), tile->height())).contains(at); });
    };
    QPointF on(gap, tab->height() / 2);
    bool under = tileAt(on);
    // Tiles and the gaps between them pass under it as the page scrolls.
    for (int i = 0; i < 12 && !under; ++i) {
        on.setX(on.x() + 10);
        under = tileAt(on);
        if (!under && i % 3 == 2) {
            wheel(1);
            under = tileAt(on);
        }
    }
    QTest::mouseClick(&window, Qt::LeftButton, {}, on.toPoint());
    const qsizetype fromRow = opened.size();
    if (!under) {
        notVerified("S15.1255 (a press on the tab row)", "no wallpaper could be scrolled under its empty part");
    } else {
        expect(fromRow == 0, QStringLiteral("S15.1255: a press on the tab row opened %1 wallpaper(s) lying under it").arg(fromRow));
    }
    click(window, tab);
    expect(view->property("kind").toString() == u"video", QStringLiteral("S15.1255: a click on Videos, scrolled up, shows the kind \"%1\"").arg(view->property("kind").toString()));

    // GOAL: S15.1255 -- as the window grows the screens' part grows in view: a page scrolled a little into it keeps that little
    //       scrolled away and no more. Scrolled past it, the wallpapers in view stay where they are.
    // WHY-THIS-SHAPE: a touchpad leaves a page a few pixels in, which is how the screens once grew out of view, their top cut off;
    //       a page exactly at its top would not show it.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-21, each alone, reverted: the grid's onShapeChanged deleted -> red,
    //       "S15.1255: 3 px into the screens, growing them to 500 left their top at -303"; putBack() given all of the stage in place of
    //       what was scrolled away -> red, "growing them to 500 left their top at -500"; notePlace() taking every place for one in the
    //       stage (`into < root.stageHeight` made `true`) -> red, "S15.1255: past the screens, shrinking them moved".
    const auto header = [&] { return gridView->property("headerItem").value<QQuickItem*>(); };
    gridView->setProperty("contentY", header()->y() + 3);
    settleEvents(window);
    view->setProperty("stageHeight", 500.0);
    settleEvents(window);
    const double grown = topOf(screens);
    expect(std::abs(grown + 3) < 1, QStringLiteral("S15.1255: 3 px into the screens, growing them to 500 left their top at %1").arg(grown));
    wheel(12);
    QList<QQuickItem*> tiles;
    collect<Wallpaper>(view.get(), tiles);
    const auto inView = std::ranges::find_if(tiles, [&](const QQuickItem* tile) { return topOf(tile) > 100 && topOf(tile) < 500; });
    if (inView == tiles.end()) {
        notVerified("S15.1255 (the wallpapers stay)", "no wallpaper was in view past the screens");
    } else {
        const QPointer<QQuickItem> watched = *inView;
        const double before = topOf(watched);
        view->setProperty("stageHeight", 200.0);
        settleEvents(window);
        const double after = watched ? topOf(watched) : -1;
        expect(watched && std::abs(after - before) < 1, QStringLiteral("S15.1255: past the screens, shrinking them moved a wallpaper in view from %1 to %2").arg(before).arg(after));
    }
    QGuiApplication::styleHints()->setWheelScrollLines(lines);
}

// What the page of an empty library says, top to bottom, the buttons between the last two.
QStringList emptyPageSays(const Importer& importer) {
    return {QStringLiteral("No wallpapers yet"),
            QStringLiteral("Wallpapers you subscribe to in Wallpaper Engine on Steam show up here by themselves. You can also import a video, a picture, "
                           "a Wallpaper Engine wallpaper or a .wpx file, or drop it on this window."),
            QStringLiteral("A .wpx put in %1 is imported by itself.").arg(importer.dropDirectory())};
}

// Where the page draws a rectangle as wide and high as a tile's picture, outside every tile.
QList<QRectF> placeholderPictures(QQuickItem* view) {
    QList<QRectF> out;
    const QList<QQuickItem*> tiles = tilesOf(view);
    for (const QQuickItem* item : allInheriting(view, "QQuickRectangle")) {
        const QRectF r = rectOf(item);
        const bool inTile = std::ranges::any_of(tiles, [&](const QQuickItem* tile) { return tile->isAncestorOf(item); });
        if (item->isVisible() && !inTile && r.width() > 100 && std::abs(r.width() * 9 / 16 - r.height()) < 1 &&
            item->property("color").value<QColor>().alpha() > 0) {
            out.append(r);
        }
    }
    return out;
}

void whileReading(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    const QString dir = longLibrary(root);
    const QString none = root + QStringLiteral("/nothing-yet");
    if (dir.isEmpty() || !QDir().mkpath(none)) {
        harnessFailure("S15.1387: the libraries could not be built");
        return;
    }
    // GOAL: S15.1387 -- until the library has been read its page has a placeholder where each picture will be, over all of the view, and says
    //       it is looking for wallpapers; not that there are none. The wallpapers then come exactly there.
    // GOAL: S15.1388 -- the page of an empty library comes only once the library was read and is empty.
    // WHY-THIS-SHAPE: a library nobody has asked to scan is still being read, for as long as the check looks. Each placeholder is compared
    //       with a picture of a tile, so one a few pixels off, which would jump, is seen.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: the placeholders 4 px lower -> red, "S15.1387: once
    //       read (1), 0 of 16 placeholders"; one row of them -> red, "has 4 placeholders"; the "Looking for wallpapers…" line hidden -> red, "says
    //       it is looking 0"; the empty page without its test of Loading -> red, "S15.1388: an empty library being read (1) shows 1 of 5 parts";
    //       never shown -> red, "read (1), 0, with 0 placeholders".
    // COVERAGE-ASSERT: the placeholders reach the bottom of the view, at least two rows of them, and as many were compared.
    const QString looking = QStringLiteral("Looking for wallpapers…");
    for (const QString& folder : {dir, none}) {
        const bool empty = folder == none;
        LibraryManager library(folder, 30);
        Importer importer(root + QStringLiteral("/reading-drop"), folder, 30);
        const auto view = loadLibrary(engine, window, library, importer);
        if (!view || !settleEvents(window)) {
            notVerified("S15.1387", "the library view did not load or was never laid out");
            return;
        }
        // How many of the empty page's three texts and two buttons are shown.
        const auto saysEmpty = [&] {
            const auto texts = std::ranges::count_if(emptyPageSays(importer), [&](const QString& text) { return textReading(view.get(), text) != nullptr; });
            return int(texts + std::ranges::count_if(QStringList{QStringLiteral("Import a wallpaper"), QStringLiteral("Open the library folder")}, [&](const QString& name) {
                const QQuickItem* const button = buttonNamed(view.get(), name);
                return button != nullptr && button->isVisible();
            }));
        };
        const bool reading = library.state() == LibraryManager::State::Loading;
        const QList<QRectF> places = placeholderPictures(view.get());
        const bool looks = textReading(view.get(), looking) != nullptr;
        const int emptyEarly = saysEmpty();
        double lowest = 0;
        double highest = 1e9;
        for (const QRectF& r : places) {
            lowest = std::max(lowest, r.bottom());
            highest = std::min(highest, r.top());
        }
        library.rescan();
        const bool read = waitUntil([&] { return library.state() == LibraryManager::State::Ready && (empty ? library.wallpapers().isEmpty() : library.wallpapers().size() >= kPackages); }, kWaitMs) &&
                          settleEvents(window);
        const qsizetype left = placeholderPictures(view.get()).size();
        const bool stillLooks = textReading(view.get(), looking) != nullptr;
        if (empty) {
            expect(reading && emptyEarly == 0 && read && saysEmpty() == 5 && left == 0 && !stillLooks,
                   QStringLiteral("S15.1388: an empty library being read (%1) shows %2 of 5 parts of the empty page; read (%3), %4, with %5 placeholders, still looking %6")
                       .arg(reading).arg(emptyEarly).arg(read).arg(saysEmpty()).arg(left).arg(stillLooks));
            continue;
        }
        QList<QRectF> pictures;
        for (QQuickItem* tile : tilesOf(view.get())) {
            for (const QQuickItem* item : allInheriting(tile, "QQuickItem")) pictures.append(rectOf(item));
        }
        const auto same = [](const QRectF& a, const QRectF& b) {
            return std::abs(a.left() - b.left()) < 1 && std::abs(a.top() - b.top()) < 1 && std::abs(a.width() - b.width()) < 1 && std::abs(a.height() - b.height()) < 1;
        };
        const auto kept = std::ranges::count_if(places, [&](const QRectF& place) { return std::ranges::any_of(pictures, [&](const QRectF& r) { return same(place, r); }); });
        const bool filled = lowest >= view->height() - 100 && highest < lowest - 200;
        expect(reading && looks && emptyEarly == 0 && filled, QStringLiteral("S15.1387: being read (%1) the page says it is looking %2, shows %3 parts of the empty page, and has %4 placeholders from %5 to %6 of %7")
                                                              .arg(reading).arg(looks).arg(emptyEarly).arg(places.size()).arg(highest).arg(lowest).arg(view->height()));
        expect(read && !places.isEmpty() && kept == places.size() && left == 0 && !stillLooks,
               QStringLiteral("S15.1387: once read (%1), %2 of %3 placeholders have a wallpaper's picture in their place; %4 are left, still looking %5")
                   .arg(read).arg(kept).arg(places.size()).arg(left).arg(stillLooks));
    }
}

void emptyPageInReach(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    // Long, so the note naming it makes the page longer than the window even with the screens scrolled away.
    const QString folder = root + QStringLiteral("/empty page #1") + QStringLiteral("/a folder with a long name").repeated(30);
    const QString wallpapers = folder + QStringLiteral("/wallpapers");
    QQmlComponent given(&engine);
    given.setData(QByteArrayLiteral("import QtQuick\nimport WallpaperXStyle\nItem { readonly property real least: Theme.leastStageHeight\n signal openedByDesktop(url where) }"),
                  QUrl(QStringLiteral("given.qml")));
    const std::unique_ptr<QObject> desktop(given.create());
    if (!QDir().mkpath(wallpapers) || !desktop) {
        harnessFailure("S15.1389: the empty library, or what reads the style's least height, could not be made: " + given.errorString().toStdString());
        return;
    }
    LibraryManager library(wallpapers, 30);
    Importer importer(folder, wallpapers, 30);
    library.rescan();
    const double stage = desktop->property("least").toDouble();
    const auto view = loadLibrary(engine, window, library, importer, {{QStringLiteral("stageHeight"), stage}});
    if (!view || !waitUntil([&] { return library.state() == LibraryManager::State::Ready; }, kWaitMs)) {
        expect(!view, QStringLiteral("S15.1389: the empty library was never read"));
        return;
    }
    view->setSize(QSizeF(view->property("leastWidth").toDouble(), stage + view->property("leastHeight").toDouble()));
    settleEvents(window);
    // GOAL: S15.1389 -- at the window's least size the wheel brings every line and both buttons of an empty library's page into view, between
    //       the tab row and the bottom; "Import a wallpaper" asks to import, "Open the library folder" shows it in the file manager, once.
    // WHY-THIS-SHAPE: the view at the sizes Main.qml's minimumWidth and minimumHeight are made of, where the page has more than its room even past the
    //       screens, which is checked. A line can be higher than that room, so its top and its bottom are each looked for; a button must be whole, and is
    //       clicked where it is seen. The folder's name holds what a hand-made file: link gets wrong.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/LibraryView.qml, the page's head without the empty page's height, or
    //       the empty page staying in its place past the screens (`y: 0`) -> red, "notches of the wheel show 5 of 8" and "7 of 8"; either button's
    //       onClicked made `{}` -> red, "asked to import 0" and "opened 0 folder(s)"; app/library/importer.cpp, the folder's address written as
    //       "file://" and the path -> red, "empty page #1" unescaped.
    // COVERAGE-ASSERT: five parts, together higher than the view under its tab row.
    QList<std::pair<QString, QQuickItem*>> parts;
    for (const QString& text : emptyPageSays(importer)) parts.append({text.left(24), textReading(view.get(), text)});
    parts.insert(2, {QStringLiteral("Import a wallpaper"), buttonNamed(view.get(), QStringLiteral("Import a wallpaper"))});
    parts.insert(3, {QStringLiteral("Open the library folder"), buttonNamed(view.get(), QStringLiteral("Open the library folder"))});
    QQuickItem* const gear = buttonNamed(view.get(), QStringLiteral("Settings"));
    QQuickItem* const gridView = firstInheriting(view.get(), "QQuickGridView");
    if (gear == nullptr || gridView == nullptr || std::ranges::any_of(parts, [](const auto& part) { return part.second == nullptr; })) {
        expect(false, QStringLiteral("S15.1389: the empty library's page lacks a part: it reads [%1]").arg(textsUnder(view.get())));
        return;
    }
    QSignalSpy toImport(view.get(), SIGNAL(importRequested()));
    QSignalSpy opened(desktop.get(), SIGNAL(openedByDesktop(QUrl)));
    QDesktopServices::setUrlHandler(QStringLiteral("file"), desktop.get(), "openedByDesktop");
    const double bottom = rectOf(view.get()).bottom();
    const bool beyond = rectOf(parts.last().second).bottom() - rectOf(parts.first().second).top() > view->height() - gear->height();
    QSet<QString> seen;
    double last = -1e9;
    int notches = 0;
    for (; notches < 100 && gridView->property("contentY").toDouble() > last; ++notches) {
        last = gridView->property("contentY").toDouble();
        const double top = rectOf(gear).bottom();
        const auto inView = [&](double y) { return y >= top - 1 && y <= bottom + 1; };
        for (const auto& [name, item] : parts) {
            const QRectF r = rectOf(item);
            const bool whole = inView(r.top()) && inView(r.bottom());
            if (item->inherits("QQuickAbstractButton")) {
                if (whole && !seen.contains(name)) {
                    seen.insert(name);
                    click(window, item);
                }
                continue;
            }
            if (inView(r.top())) seen.insert(name + QStringLiteral(" (top)"));
            if (inView(r.bottom())) seen.insert(name + QStringLiteral(" (bottom)"));
        }
        wheelOver(window, view.get(), QPoint(0, -120));
        settleEvents(window);
    }
    QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    const QUrl where = opened.isEmpty() ? QUrl() : opened.first().value(0).toUrl();
    QStringList inReach(seen.begin(), seen.end());
    inReach.sort();
    expect(beyond && seen.size() == 8,
           QStringLiteral("S15.1389: at %1x%2 (its page longer than that %3), %4 notches of the wheel show %5 of 8: %6")
               .arg(view->width()).arg(view->height()).arg(beyond).arg(notches).arg(seen.size()).arg(inReach.join(u", ")));
    expect(toImport.size() == 1 && opened.size() == 1 && where == QUrl::fromLocalFile(wallpapers) && importer.problems().isEmpty(),
           QStringLiteral("S15.1389: the buttons asked to import %1 time(s) and opened %2 folder(s), \"%3\"; problems [%4]")
               .arg(toImport.size()).arg(opened.size()).arg(where.toString(), importer.problems().join(u'|')));
}

// S15.82: importing, as the library view offers it.
void importerViews(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    const QString drop = root + QStringLiteral("/view-drop");
    const QString wallpapers = drop + QStringLiteral("/wallpapers");
    if (!QDir().mkpath(wallpapers)) {
        harnessFailure("S15.82: the empty library could not be made");
        return;
    }
    LibraryManager library(wallpapers, 30);
    Importer importer(drop, wallpapers, 30);
    library.rescan();
    const auto view = loadLibrary(engine, window, library, importer);
    const bool ready = view && waitUntil([&] { return library.state() == LibraryManager::State::Ready; }, kWaitMs) && settleEvents(window);
    if (!ready) {
        expect(!view, QStringLiteral("S15.82: the empty library never settled, or the view was never laid out"));
        return;
    }

    // GOAL: S15.82 -- an empty library says what can be imported and where a .wpx can be put, the importer's drop folder, and offers
    //       to import there and at the end of the tab row; Settings is there too. Each button asks for what it says, once a press.
    // WHY-THIS-SHAPE: pressed with real clicks, which also shows each is visible and enabled, and every request counted. The bars that
    //       tell how an import went, and Rescan, are Main.qml's and SettingsView.qml's.
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-22, each alone, reverted: the last note's
    //       `.arg(root.importer.dropDirectory)` made `.arg(root.library.directory)` -> red, "S15.82: the empty library reads"; the
    //       plus given `visible: root.listing` -> red, "S15.82: the empty library's buttons asked to import [1, 0]"; the gear's
    //       onClicked calling importRequested() -> red, "and for the settings 0".
    const bool says = std::ranges::all_of(emptyPageSays(importer), [&](const QString& text) { return textReading(view.get(), text) != nullptr; });
    expect(says, QStringLiteral("S15.82: the empty library reads [%1], not \"%2\"").arg(textsUnder(view.get()), emptyPageSays(importer).join(u'|')));
    QSignalSpy toImport(view.get(), SIGNAL(importRequested()));
    QSignalSpy toSettings(view.get(), SIGNAL(settingsRequested()));
    click(window, buttonNamed(view.get(), QStringLiteral("Import a wallpaper")));
    const qsizetype big = toImport.size();
    click(window, buttonNamed(view.get(), QStringLiteral("Import wallpapers")));
    const qsizetype plus = toImport.size() - big;
    click(window, buttonNamed(view.get(), QStringLiteral("Settings")));
    expect(big == 1 && plus == 1 && toImport.size() == 2 && toSettings.size() == 1,
           QStringLiteral("S15.82: the empty library's buttons asked to import [%1, %2] and for the settings %3 time(s), %4 import request(s) in all")
               .arg(big).arg(plus).arg(toSettings.size()).arg(toImport.size()));
}

// S15.727-S15.731: the panel's position controls, on a still and a video of their own.
void positionControls(QQmlEngine& engine, QQuickWindow& window, const QString& scratchPath) {
    constexpr const char* goals = "S15.727-S15.731";
    const QString dir = scratchPath + QStringLiteral("/positions");
    OrderedJson still = planManifest();
    still["type"] = "static";
    still.erase("properties");
    if (!writeFolder(dir + QStringLiteral("/art"), planEntries(jsonBytes(still))).isEmpty() ||
        !writeFolder(dir + QStringLiteral("/clip"), planEntries(QByteArray(kPlanManifest))).isEmpty()) {
        harnessFailure(std::string(goals) + ": the wallpaper folders could not be written");
        return;
    }
    LibraryManager library(dir, 30);
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 2; }, kWaitMs) ||
        !library.select(dir + QStringLiteral("/art"))) {
        harnessFailure(std::string(goals) + ": the still was never listed and opened");
        return;
    }
    Unserved unserved(library, scratchPath + QStringLiteral("/position-settings.json"));
    const auto view = loadPanel(engine, window, library, unserved.kscreen, unserved.daemon, unserved.applier);
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the panel did not load or was never laid out");
        return;
    }
    // The Paused switch, found by its row: -1 if none, else whether it is shown.
    const auto pausedShown = [&] {
        QQuickItem* row = rowNamed(view.get(), QStringLiteral("Paused"));
        const QQuickItem* paused = row ? firstInheriting(row, "QQuickSwitch") : nullptr;
        return paused ? int(paused->isVisible()) : -1;
    };
    // GOAL: S15.1134 (D12-i, "only for videos") -- the Paused switch is hidden on a still and shown on a video.
    // WHY-THIS-SHAPE: the switch must be found (not -1) on the still too, so a missing switch cannot pass as hidden;
    //       the video half is graded at the end of this phase, where the video is opened.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: the Paused row's `visible: root.pausable` made
    //       `visible: true` -> red, "S15.1134: on the still the Paused switch is 1".
    const int pausedOnStill = pausedShown();
    expect(pausedOnStill == 0, QStringLiteral("S15.1134: on the still the Paused switch is %1; expected 0 (hidden; -1 is not found)").arg(pausedOnStill));
    const auto buttonText = [&](const QString& text) { return buttonNamed(view.get(), text); };
    const auto shown = [&](const QString& text) { QQuickItem* b = buttonText(text); return b && b->isVisible(); };
    const auto press = [&](const QString& text) { return click(window, buttonText(text)); };
    // A still declaring nothing has no other slider, so the visible ones are the free rows: zoom, x, y.
    const auto sliders = [&] {
        QList<QQuickItem*> out;
        for (QQuickItem* s : allInheriting(view.get(), "QQuickSlider")) {
            if (s->isVisible()) {
                out.append(s);
            }
        }
        std::ranges::sort(out, {}, [](const QQuickItem* s) { return s->mapToScene(QPointF(0, 0)).y(); });
        return out;
    };
    // As a drag ends: the value set, then the moved() signal the slider emits for a user's change.
    const auto drag = [&](QQuickItem* slider, double value) {
        slider->setProperty("value", value);
        QMetaObject::invokeMethod(slider, "moved");
        settleEvents(window);
    };
    const auto value = [&](const char* key) { return library.propertyValues().value(QString::fromLatin1(key)); };
    const auto framing = [&] {
        return QStringLiteral("%1 zoom %2 x %3 y %4").arg(value("position").toString()).arg(value("position.zoom").toDouble()).arg(value("position.x").toDouble()).arg(value("position.y").toDouble());
    };
    const QStringList modes{QStringLiteral("Cover"), QStringLiteral("Fit"), QStringLiteral("Center"), QStringLiteral("Tile"), QStringLiteral("Stretch"), QStringLiteral("Free")};
    const auto shownModes = [&] {
        QStringList out;
        for (const QString& mode : modes) {
            if (shown(mode)) {
                out.append(mode);
            }
        }
        return out.join(u',');
    };

    // GOAL: S15.727 -- the panel offers one button per mode the wallpaper takes (all six for a still,
    //       no Tile for a video), clicking one sets "position", and the zoom and offset rows and Frame as
    //       Cover are shown only in Free.
    // WHY-THIS-SHAPE: clicked through the window, so a button that is drawn but sets nothing is red; the
    //       free rows are counted as visible sliders, which a still declaring nothing has no others of.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: the position choice's onChosen made
    //       `{}` -> red, "S15.727: the still shows [Cover,Fit,Center,Tile,Stretch,Free], free rows hidden in cover 1, Tile took 0";
    //       Frame as Cover's row shown always -> red, "free rows hidden in cover 0".
    const bool coverHidden = sliders().isEmpty() && !shown(QStringLiteral("Frame as Cover"));
    const QString stillModes = shownModes();
    const bool tiled = press(QStringLiteral("Tile")) && value("position") == QVariant(QStringLiteral("tile")) && sliders().isEmpty();
    const bool freed = press(QStringLiteral("Free")) && value("position") == QVariant(QStringLiteral("free"));
    const QList<QQuickItem*> freeSliders = sliders();
    expect(coverHidden && stillModes == modes.join(u',') && tiled && freed && freeSliders.size() == 3 && shown(QStringLiteral("Frame as Cover")),
           QStringLiteral("S15.727: the still shows [%1], free rows hidden in cover %2, Tile took %3, Free took %4 and shows %5 slider(s)")
               .arg(stillModes).arg(coverHidden).arg(tiled).arg(freed).arg(freeSliders.size()));
    if (freeSliders.size() != 3) {
        return;
    }
    QQuickItem* zoomSlider = freeSliders[0];
    QQuickItem* xSlider = freeSliders[1];

    // GOAL: S15.728 -- the zoom slider runs on a log scale from 0.1 to 10: at zoom 1 it sits halfway, and
    //       dragging it to three quarters sets zoom to the square root of 10.
    // WHY-THIS-SHAPE: the drag goes through the slider's own moved() handler, so a linear mapping (0.5 ->
    //       zoom 0.5) is red, and reading the slider's position at zoom 1 catches a wrong value binding.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: the zoom slider's `onMoved:
    //       root.setZoom(Math.pow(10, value))` made `root.setZoom(value)` -> red, "S15.728: the zoom slider sat at 0.5 of its
    //       track at zoom 1, and three quarters set free zoom 0.5 x 0 y 0".
    const double from = zoomSlider->property("from").toDouble();
    const double to = zoomSlider->property("to").toDouble();
    const double atOne = zoomSlider->property("position").toDouble();
    drag(zoomSlider, from + (to - from) * 0.75);
    expect(std::abs(atOne - 0.5) < 1e-9 && std::abs(value("position.zoom").toDouble() - std::sqrt(10.0)) < 1e-9 &&
               value("position.zoom").typeId() == QMetaType::Double,
           QStringLiteral("S15.728: the zoom slider sat at %1 of its track at zoom 1, and three quarters set %2").arg(atOne).arg(framing()));

    // GOAL: S15.729 -- the offset sliders reach min(10, zoom/2 + 0.4) each way, and lowering the zoom with
    //       its slider pulls an offset beyond the new reach back to it, keeping its sign.
    // WHY-THIS-SHAPE: offsets of 2 and -3 are set first (both legal at zoom 10), then zoom is dragged to 0.5,
    //       whose reach is 0.65, so a page that only bounded the sliders and not the stored values is red.
    //       The drag that pulls both offsets in is one change notice (S15.787).
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: setZoom()'s
    //       `if (Math.abs(offset) > reach)` made `if (false)` -> red, "after the drag it reads free zoom 0.5 x 2 y -3"; the
    //       offset slider's `from: -root.offsetReach(root.zoom)` made `-Positioning.maximumOffset` -> red, "-10 to 0.65 at zoom
    //       0.5"; setZoom()'s one `setPropertyValues(values)` made one setPropertyValue per key -> red, "in 3 notice(s)".
    const bool spread = library.setPropertyValue(QStringLiteral("position.zoom"), 10.0) && library.setPropertyValue(QStringLiteral("position.x"), 2.0) &&
                        library.setPropertyValue(QStringLiteral("position.y"), -3.0) && settleEvents(window);
    const double reachAtTen = xSlider->property("to").toDouble();
    int notices = 0;
    const auto noticeCount = QObject::connect(&library, &LibraryManager::propertyValuesChanged, [&notices] { ++notices; });
    drag(zoomSlider, std::log10(0.5));
    const int dragNotices = notices;
    const double reachAtHalf = xSlider->property("to").toDouble();
    const double fromAtHalf = xSlider->property("from").toDouble();
    expect(spread && std::abs(reachAtTen - 5.4) < 1e-9 && std::abs(reachAtHalf - 0.65) < 1e-9 && std::abs(fromAtHalf + 0.65) < 1e-9 &&
               std::abs(value("position.zoom").toDouble() - 0.5) < 1e-9 && std::abs(value("position.x").toDouble() - 0.65) < 1e-9 &&
               std::abs(value("position.y").toDouble() + 0.65) < 1e-9 && dragNotices == 1,
           QStringLiteral("S15.729: the offset reach was %1 at zoom 10 and %2 to %3 at zoom 0.5; after the drag it reads %4, in %5 notice(s)")
               .arg(reachAtTen).arg(fromAtHalf).arg(reachAtHalf).arg(framing()).arg(dragNotices));

    // GOAL: S15.731 -- choosing another mode and coming back to Free keeps the zoom and offsets.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: the position choice's onChosen also setting
    //       zoom to 1 -> red, "back in Free it reads "free zoom 1 x 0.3 y -0.65"".
    drag(xSlider, 0.3);
    const QString before = framing();
    const bool fit = press(QStringLiteral("Fit")) && value("position") == QVariant(QStringLiteral("fit"));
    const bool back = press(QStringLiteral("Free"));
    expect(fit && back && framing() == before && std::abs(value("position.x").toDouble() - 0.3) < 1e-9,
           QStringLiteral("S15.731: framed as \"%1\", Fit took %2, and back in Free it reads \"%3\"").arg(before).arg(fit).arg(framing()));

    // GOAL: S15.730 -- Frame as Cover puts zoom back to 1 and both offsets to 0, as doubles, and stays in Free;
    //       S15.787 -- in one change notice.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: the `[Positioning.zoomKey]: 1.0`
    //       entry deleted from Frame as Cover's map -> red, "S15.730: after Frame as Cover it reads "free zoom 0.5 x 0 y 0"";
    //       its one setPropertyValues call made three setPropertyValue calls -> red, "in 3 notice(s)".
    notices = 0;
    const bool reframed = press(QStringLiteral("Frame as Cover"));
    const int coverNotices = notices;
    QObject::disconnect(noticeCount);
    expect(reframed && framing() == u"free zoom 1 x 0 y 0" && value("position.zoom").typeId() == QMetaType::Double &&
               value("position.x").typeId() == QMetaType::Double && value("position.y").typeId() == QMetaType::Double &&
               coverNotices == 1,
           QStringLiteral("S15.730: after Frame as Cover it reads \"%1\" (%2, %3, %4), in %5 notice(s)")
               .arg(framing(), QLatin1StringView(value("position.zoom").typeName()), QLatin1StringView(value("position.x").typeName()),
                    QLatin1StringView(value("position.y").typeName()))
               .arg(coverNotices));

    // GOAL: S15.1000 -- a wheel notch over the settings scrolls them 60 px at once, and a click on Frame as Cover
    //       sent as soon as the wheel has brought it on screen resets the framing on that first click.
    // WHY-THIS-SHAPE: the panel is shortened so the settings overflow and Frame as Cover is reached by wheeling, as on
    //       the desktop. The click goes the moment the button is on screen, with no settle, which is when a gliding
    //       view swallowed it. Real QWheelEvent and mouse events through the window, not contentY set by the test.
    // CONTROL: app/qml/ViewWheel.qml, control_batch.sh 2026-12-20, each alone, reverted: the WheelHandler disabled -> red,
    //       "S15.1000: a notch scrolled 0 px"; its `* 20` made `* 10` -> red, "S15.1000: a notch scrolled 30 px". LIMIT: offscreen,
    //       the view without the handler does not move on these wheel events at all, so the glide that swallowed a click is not
    //       reproduced here; the click half is graded only as "the wheel brings the button on screen and one click takes".
    {
        const QSizeF fullSize = view->size();
        // Pinned: the step is this desktop setting times 20 px, so 60 px below holds by construction.
        const int wheelLines = QGuiApplication::styleHints()->wheelScrollLines();
        QGuiApplication::styleHints()->setWheelScrollLines(3);
        view->setHeight(160);
        const bool framed = library.setPropertyValue(QStringLiteral("position.zoom"), 2.0) &&
                            library.setPropertyValue(QStringLiteral("position.x"), 0.3) && settleEvents(window);
        QQuickItem* cover = buttonText(QStringLiteral("Frame as Cover"));
        QQuickItem* flick = cover;
        while (flick && !flick->inherits("QQuickFlickable")) {
            flick = flick->parentItem();
        }
        const double room = flick ? flick->property("contentHeight").toDouble() - flick->height() : 0;
        if (!framed || !cover || !flick || room < 60) {
            notVerified(goals, QStringLiteral("S15.1000: the settings did not overflow a 160 px page (room %1 px), so no wheel reaches Frame as Cover").arg(room).toStdString());
        } else {
            flick->setProperty("contentY", 0.0);
            settleEvents(window);
            const QPointF over = flick->mapToScene(QPointF(flick->width() / 2, flick->height() / 2));
            const auto notch = [&] {
                QWheelEvent wheel(over, window.mapToGlobal(over), QPoint(), QPoint(0, -120), Qt::NoButton, Qt::NoModifier,
                                  Qt::NoScrollPhase, false);
                QCoreApplication::sendEvent(&window, &wheel);
            };
            notch();
            const double firstStep = flick->property("contentY").toDouble();
            const auto coverAt = [&] { return cover->mapToScene(QPointF(cover->width() / 2, cover->height() / 2)); };
            // The Flickable's own clip in the scene: a centre inside it is what a click there reaches.
            const QRectF shown = flick->mapRectToScene(QRectF(0, 0, flick->width(), flick->height()));
            const auto visibleNow = [&] { return shown.contains(coverAt()); };
            for (int i = 0; i < 40 && !visibleNow() && flick->property("contentY").toDouble() < room - 0.5; ++i) {
                notch();
            }
            // A gliding view brings it on screen later; the wait has its own failure: onScreen false below.
            for (int waited = 0; waited < 2000 && !visibleNow(); waited += 5) {
                QTest::qWait(5);
            }
            const bool onScreen = visibleNow();
            const bool moving = flick->property("moving").toBool();
            QTest::mouseClick(&window, Qt::LeftButton, {}, coverAt().toPoint());
            settleEvents(window);
            expect(std::abs(firstStep - 60) < 0.5,
                   QStringLiteral("S15.1000: a notch scrolled %1 px; expected 60").arg(firstStep));
            expect(onScreen && framing() == u"free zoom 1 x 0 y 0",
                   QStringLiteral("S15.1000: Frame as Cover clicked as soon as the wheel showed it (on screen %1, view moving %2) reads \"%3\" after one click")
                       .arg(onScreen).arg(moving).arg(framing()));
        }
        // GOAL: P4.436 -- the wheel over a slider of the wallpaper's settings scrolls them and leaves its value, and sideways
        //       it changes nothing.
        // WHY-THIS-SHAPE: a slider takes the wheel only where it is told to, so it is told, and is given the
        //       same event itself first: the zoom must change then.
        // CONTROL: app/qml/WheelScroll.qml, control_batch.sh 2026-12-20, reverted: the wheel's area put under the controls ->
        //       red, "P4.436: a notch over the zoom slider" and "P4.436: the sideways wheel over the zoom slider".
        const auto zoom = [&] { return value("position.zoom").toDouble(); };
        if (!flick || room < 130 || !bringIntoView(flick, zoomSlider)) {
            notVerified("P4.436 on the wallpaper page", "the zoom slider could not be scrolled to");
        } else {
            zoomSlider->setProperty("wheelEnabled", true);
            wheelInto(zoomSlider, QPoint(0, 120));
            const double upright = zoom();
            wheelInto(zoomSlider, QPoint(120, 0));
            const double sideways = zoom();
            library.setPropertyValue(QStringLiteral("position.zoom"), 2.0);
            settleEvents(window);
            bringIntoView(flick, zoomSlider);
            const double start = flick->property("contentY").toDouble();
            const bool down = room - start > 70;
            wheelOver(window, zoomSlider, QPoint(0, down ? -120 : 120));
            const double moved = std::abs(flick->property("contentY").toDouble() - start);
            const double kept = zoom();
            // Whatever the first wheel did to it, from the same value again.
            library.setPropertyValue(QStringLiteral("position.zoom"), 2.0);
            settleEvents(window);
            bringIntoView(flick, zoomSlider);
            const double still = flick->property("contentY").toDouble();
            wheelOver(window, zoomSlider, QPoint(120, 0));
            settleEvents(window);
            const bool unmoved = flick->property("contentY").toDouble() == still;
            zoomSlider->setProperty("wheelEnabled", false);
            if (upright == 1.0 || sideways == upright) {
                harnessFailure("P4.436: the zoom slider does not take the wheel given to it, so nothing was graded");
            } else {
                expect(std::abs(moved - 60) < 0.5 && kept == 2.0,
                       QStringLiteral("P4.436: a notch over the zoom slider scrolled %1 px and left the zoom at %2; expected 60 and 2").arg(moved).arg(kept));
                expect(unmoved && zoom() == 2.0, QStringLiteral("P4.436: the sideways wheel over the zoom slider left the zoom at %1; expected 2").arg(zoom()));
            }
        }
        QGuiApplication::styleHints()->setWheelScrollLines(wheelLines);
        view->setSize(fullSize);
        settleEvents(window);
    }

    // GOAL: S15.727 for a video -- no Tile button, the other five shown.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: the position choice's options made from a literal
    //       list of all six -> red, "S15.727: the video (opened 1) shows [Cover,Fit,Center,Tile,Stretch,Free]".
    const bool video = library.select(dir + QStringLiteral("/clip")) && settleEvents(window);
    expect(video && shownModes() == u"Cover,Fit,Center,Stretch,Free", QStringLiteral("S15.727: the video (opened %1) shows [%2]").arg(video).arg(shownModes()));
    // GOAL: S15.1134, video half. CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: the Paused row's
    //       `visible:` made `false` -> red, "S15.1134: on the video (opened 1) the Paused switch is 0".
    expect(video && pausedShown() == 1, QStringLiteral("S15.1134: on the video (opened %1) the Paused switch is %2; expected 1 (shown)").arg(video).arg(pausedShown()));
}

// P4.18, P4.30: a library that could not be listed, or only in part.
void sourceProblems(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    const QString top = root + QStringLiteral("/sources-view");
    const QString wpx = top + QStringLiteral("/wallpapers");
    const QString steam = top + QStringLiteral("/steam");
    if (!QDir().mkpath(top) || !writeBytes(wpx, "a file")) {
        harnessFailure("P4.18: the failing library could not be written");
        return;
    }
    LibraryManager library(wpx, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    Importer importer(top + QStringLiteral("/drop"), wpx, 30);
    library.rescan();
    const auto view = loadLibrary(engine, window, library, importer);
    const bool failed = view && waitUntil([&] { return library.state() == LibraryManager::State::Unavailable; }, kWaitMs) && settleEvents(window);
    if (!failed) {
        expect(!view, QStringLiteral("P4.18: a library whose folder is a file never read as unavailable"));
        return;
    }
    // GOAL: P4.18 -- with nothing listed the view says why in the middle, and Import and Settings can still be reached. (That a
    //       library listed in part says so in a bar is Main.qml's.)
    // CONTROL: app/qml/LibraryView.qml, control_batch.sh 2026-12-20, each alone, reverted: the Unavailable sentence's reason made ""
    //       -> red, "P4.18: with nothing listed the view reads"; the gear given `visible: root.listing` -> red, "Settings shown 0".
    const QString centred = QStringLiteral("Wallpapers could not be listed. %1 is not a folder.").arg(wpx);
    const QQuickItem* import = buttonNamed(view.get(), QStringLiteral("Import wallpapers"));
    const QQuickItem* settings = buttonNamed(view.get(), QStringLiteral("Settings"));
    expect(textReading(view.get(), centred) && import && import->isVisible() && settings && settings->isVisible(),
           QStringLiteral("P4.18: with nothing listed the view reads [%1], Import shown %2, Settings shown %3")
               .arg(textsUnder(view.get())).arg(import && import->isVisible()).arg(settings && settings->isVisible()));

    // GOAL: P4.30 -- an empty library whose only problem is a Steam one still shows the import instructions.
    // CONTROL: control_batch.sh 2026-12-22, each alone, reverted: app/qml/LibraryView.qml, the "No wallpapers yet" sentence emptied
    //       while there are problems -> red, "P4.30: an empty library with only a Steam problem (reached 1) reads";
    //       app/library/library_manager.cpp, state() Unavailable with only Steam problems -> red, "(reached 0)".
    if (!QFile::remove(wpx) || !QDir().mkpath(wpx) || !writeSteamRoot(steam, {steam}).isEmpty() ||
        !writeBytes(steam + QStringLiteral("/steamapps/libraryfolders.vdf"), "\"libraryfolders\" {")) {
        harnessFailure("P4.30: the library could not be emptied, or Steam's list cut off");
        return;
    }
    library.rescan();
    const bool steamOnly = waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().isEmpty() && library.problems().size() == 1; }, kWaitMs) &&
                           settleEvents(window);
    const bool says = std::ranges::all_of(emptyPageSays(importer), [&](const QString& text) { return textReading(view.get(), text) != nullptr; });
    expect(steamOnly && says,
           QStringLiteral("P4.30: an empty library with only a Steam problem (reached %1) reads [%2]").arg(steamOnly).arg(textsUnder(view.get())));
}

// Two 1x1 frames, red then green, a tenth of a second each, looping: the GIF format written by hand
// (GIF89a, a two-colour table, the NETSCAPE loop block, each frame's delay block and 3-bit LZW codes
// clear, index, end).
QByteArray twoFrameGif() {
    static const unsigned char bytes[] = {
        'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0, 0x80, 0, 0, 0xff, 0, 0, 0, 0xff, 0,
        0x21, 0xff, 11, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, 0, 0, 0,
        0x21, 0xf9, 4, 0, 10, 0, 0, 0, 0x2c, 0, 0, 0, 0, 1, 0, 1, 0, 0, 2, 2, 0x44, 0x01, 0,
        0x21, 0xf9, 4, 0, 10, 0, 0, 0, 0x2c, 0, 0, 0, 0, 1, 0, 1, 0, 0, 2, 2, 0x4c, 0x01, 0,
        0x3b};
    return QByteArray(reinterpret_cast<const char*>(bytes), sizeof bytes);
}

// The opacity an item is drawn with: its own times every ancestor's.
qreal drawnOpacity(const QQuickItem* item) {
    qreal opacity = 1;
    for (; item != nullptr; item = item->parentItem()) opacity *= item->opacity();
    return opacity;
}

// A tile's GIF preview plays only under the pointer; it is not there otherwise. Not checked here: the pixels updatePaintNode()
// draws, so a player that is "shown" but draws nothing or draws wrongly passes (panelPreview grabs them for the panel).
// GOAL: AnimatedPreview (app/library/animated_preview.cpp, app/qml/PreviewPicture.qml, app/qml/LibraryView.qml) exists on a tile
//       only while the pointer is over it, plays there (`shown`, set when the first frame decodes),
//       hides the still under it while playing and gives it back after, and keeps an unusable tile's
//       faded look while playing.
// WHY-THIS-SHAPE: the pointer is moved to the "away" corner before the grid loads, and that corner is
//       checked to be on no tile, since Qt Quick re-delivers hover to new items under a pointer left
//       by earlier tests. Two tiles, one usable and one faded (a Steam web item with a GIF preview),
//       since the fade lives on an item the GIF shares and a usable tile cannot show it is lost.
// CONTROL: control_batch.sh 2026-12-21, each alone, reverted. app/qml/LibraryView.qml: the tile's `playing: hover.hovered` made
//       `true` -> red, "P4-9A: a tile not pointed at has a GIF player"; the tile's fade (`opacity:` on its PreviewPicture)
//       removed -> red, "P4-9A: the faded tile's GIF plays unfaded (1)"; `playing` made `false` and set true by the HoverHandler
//       once the pointer came -> red, "P4-9A: the GIF player outlives the pointer leaving its tile (usable)".
//       app/qml/PreviewPicture.qml: the Loader's `active` made `false` -> red, "P4-9A: the tile under the pointer does not play
//       its GIF (usable)"; the still's `visible` line removed -> red, "P4-9A: the still preview shows under the playing GIF
//       (usable)"; made `false` -> red, "P4-9A: the still preview stays hidden after the GIF stops (usable)".
void animatedPreviews(QQmlEngine& engine, QQuickWindow& window, const QString& scratchPath) {
    constexpr const char* goals = "P4-9A (animated previews)";
    const QString dir = scratchPath + QStringLiteral("/gifs");
    OrderedJson manifest = planManifest();
    manifest["preview"] = "preview.gif";
    Entries entries = planEntries(jsonBytes(manifest));
    entries.append({QStringLiteral("preview.gif"), twoFrameGif()});
    const QString steam = scratchPath + QStringLiteral("/gif-steam");
    const Entries web = {{QStringLiteral("project.json"),
                          projectBytes("web", QStringLiteral("Faded"), QStringLiteral("index.html"), QStringLiteral("preview.gif"))},
                         {QStringLiteral("preview.gif"), twoFrameGif()},
                         {QStringLiteral("index.html"), QByteArray("<html></html>")}};
    if (!writeFolder(dir + QStringLiteral("/moving"), entries).isEmpty() || !writeSteamRoot(steam, {steam}).isEmpty() ||
        !writeItem(steam, QStringLiteral("3003"), web).isEmpty()) {
        harnessFailure(std::string(goals) + ": the wallpaper folders could not be written");
        return;
    }
    LibraryManager library(dir, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 2; }, kWaitMs)) {
        harnessFailure(std::string(goals) + ": the two GIF wallpapers were never listed");
        return;
    }
    const auto players = [](QQuickItem* view) { return allInheriting(view, "wallpaperx::AnimatedPreview"); };
    const auto playing = [&](QQuickItem* view) {
        return waitUntil([&] { const auto found = players(view); return found.size() == 1 && found.front()->property("shown").toBool(); },
                         kWaitMs);
    };
    const QPoint away(window.width() - 2, window.height() - 2);
    {
        QTest::mouseMove(&window, away);
        settleEvents(window);
        Importer importer(scratchPath + QStringLiteral("/gif-drop"), dir, 30);
        const auto view = loadLibrary(engine, window, library, importer);
        if (!view || !settleEvents(window)) {
            notVerified(goals, "the grid did not load or was never laid out");
            return;
        }
        QList<QQuickItem*> tiles;
        collect<Wallpaper>(view.get(), tiles);
        // Usable first, then faded.
        std::ranges::sort(tiles, std::greater{}, [](QQuickItem* tile) { return tile->property("modelData").value<Wallpaper>().usable(); });
        const bool shapes = tiles.size() == 2 && tiles[0]->property("modelData").value<Wallpaper>().usable() &&
                            !tiles[1]->property("modelData").value<Wallpaper>().usable();
        QList<QQuickItem*> stills;
        for (QQuickItem* tile : tiles) stills.append(firstInheriting(tile, "QQuickImage"));
        const bool loaded = shapes && !stills.contains(nullptr) && waitUntil([&] {
            return std::ranges::all_of(stills, [](QQuickItem* image) { return image->property("status").toInt() == 1; });
        }, kWaitMs);
        if (!loaded) {
            harnessFailure(std::string(goals) + ": the grid did not show one usable and one faded tile with loaded stills");
            return;
        }
        if (std::ranges::any_of(tiles, [&](QQuickItem* tile) {
                return tile->mapRectToScene(QRectF(0, 0, tile->width(), tile->height())).contains(QPointF(away));
            })) {
            harnessFailure(std::string(goals) + ": the window corner used as \"away\" lies on a tile");
            return;
        }
        expect(players(view.get()).isEmpty(), QStringLiteral("P4-9A: a tile not pointed at has a GIF player"));
        for (qsizetype i = 0; i < tiles.size(); ++i) {
            const QString which = i == 0 ? QStringLiteral("usable") : QStringLiteral("faded");
            QTest::mouseMove(&window, centreOf(tiles[i]));
            const bool plays = playing(view.get());
            expect(plays, QStringLiteral("P4-9A: the tile under the pointer does not play its GIF (%1)").arg(which));
            if (plays) {
                expect(!stills[i]->isVisible(), QStringLiteral("P4-9A: the still preview shows under the playing GIF (%1)").arg(which));
                const qreal opacity = drawnOpacity(players(view.get()).front());
                if (i == 0) {
                    expect(opacity > 0.99, QStringLiteral("P4-9A: the usable tile's GIF plays faded (%1)").arg(opacity));
                } else {
                    expect(opacity < 0.5, QStringLiteral("P4-9A: the faded tile's GIF plays unfaded (%1)").arg(opacity));
                }
            }
            QTest::mouseMove(&window, away);
            settleEvents(window);
            expect(waitUntil([&] { return players(view.get()).isEmpty(); }, kWaitMs),
                   QStringLiteral("P4-9A: the GIF player outlives the pointer leaving its tile (%1)").arg(which));
            expect(waitUntil([&] { return stills[i]->isVisible(); }, kWaitMs),
                   QStringLiteral("P4-9A: the still preview stays hidden after the GIF stops (%1)").arg(which));
        }
    }
}

// The GIF colour table of the black-led fixtures; an index is its colour.
struct NamedColour {
    const char* name;
    QRgb rgb;
};
constexpr NamedColour kGifColours[] = {
    {"black", qRgb(0, 0, 0)},        {"white", qRgb(255, 255, 255)}, {"dark grey", qRgb(40, 40, 40)},
    {"bright grey", qRgb(200, 200, 200)}, {"red", qRgb(200, 0, 0)}, {"green", qRgb(0, 200, 0)},
    {"blue", qRgb(0, 0, 200)},       {"yellow", qRgb(200, 200, 0)},
};
enum GifColour : int { kBlack, kWhite, kDark, kBright, kRed, kGreen, kBlue, kYellow };
constexpr QRgb kCyan = qRgb(0, 200, 200);
// The hover window's own colour: what shows where the player draws nothing, or a clear frame.
constexpr QRgb kNothing = qRgb(255, 0, 255);

bool sameColour(QRgb a, QRgb b) {
    return qAlpha(a) >= 128 && qAlpha(b) >= 128 && std::abs(qRed(a) - qRed(b)) <= 16 && std::abs(qGreen(a) - qGreen(b)) <= 16 &&
           std::abs(qBlue(a) - qBlue(b)) <= 16;
}

QString colourName(QRgb rgb) {
    if (qAlpha(rgb) < 128) return QStringLiteral("clear");
    if (sameColour(rgb, kNothing)) return QStringLiteral("nothing");
    if (sameColour(rgb, kCyan)) return QStringLiteral("cyan");
    for (const NamedColour& colour : kGifColours) {
        if (sameColour(rgb, colour.rgb)) return QString::fromLatin1(colour.name);
    }
    return QStringLiteral("rgb(%1,%2,%3)").arg(qRed(rgb)).arg(qGreen(rgb)).arg(qBlue(rgb));
}

QString colourNames(const QList<QRgb>& colours) {
    QStringList names;
    for (QRgb colour : colours) names.append(colourName(colour));
    return names.join(u", ");
}

// One 16x16 frame of one colour; `clear` makes it see-through; `mark` puts one white pixel in its corner.
struct GifFrame {
    GifColour colour;
    bool clear = false;
    bool mark = false;
};

// A looping GIF, each frame shown for 150 ms. The image data is LZW with a clear code before every four
// pixels, so its codes stay 4 bits wide and no table has to be built.
QByteArray gifOf(const std::vector<GifFrame>& frames) {
    constexpr int kSide = 16;
    QByteArray out("GIF89a");
    const auto le16 = [&](int value) {
        out.append(char(value & 0xff));
        out.append(char(value >> 8));
    };
    le16(kSide);
    le16(kSide);
    out.append(char(0xf2)).append('\0').append('\0');
    for (const NamedColour& colour : kGifColours) out.append(char(qRed(colour.rgb))).append(char(qGreen(colour.rgb))).append(char(qBlue(colour.rgb)));
    out.append(QByteArray("\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00", 19));
    for (const GifFrame& frame : frames) {
        out.append("\x21\xf9\x04", 3).append(char(1 << 2 | (frame.clear ? 1 : 0)));
        le16(15);
        out.append(char(frame.colour)).append('\0');
        out.append('\x2c');
        le16(0);
        le16(0);
        le16(kSide);
        le16(kSide);
        out.append('\0').append('\x03');
        QByteArray codes;
        quint32 bits = 0;
        int held = 0;
        const auto put = [&](int code) {
            bits |= quint32(code) << held;
            for (held += 4; held >= 8; held -= 8, bits >>= 8) codes.append(char(bits & 0xff));
        };
        for (int i = 0; i < kSide * kSide; ++i) {
            if (i % 4 == 0) put(8);
            put(i == 0 && frame.mark ? kWhite : frame.colour);
        }
        put(9);
        if (held > 0) codes.append(char(bits & 0xff));
        for (qsizetype at = 0; at < codes.size(); at += 255) {
            const qsizetype size = std::min<qsizetype>(255, codes.size() - at);
            out.append(char(size)).append(codes.mid(at, size));
        }
        out.append('\0');
    }
    return out.append('\x3b');
}

// P4.479, P4.480: previews whose animation starts black, read by the provider as a tile's still is and
// played by AnimatedPreview as a hovered tile's is.
void blackLedPreviews(const QString& scratchPath) {
    constexpr const char* goals = "P4.479, P4.480 (previews that start black)";
    struct Fixture {
        const char* name;
        QString entry;
        QByteArray bytes;
        QRgb still;
        // What the hover draws through one loop, from its first frame, repeats merged; empty: not played.
        QList<QRgb> loop;
    };
    const auto rgb = [](GifColour colour) { return kGifColours[colour].rgb; };
    QImage cyan(16, 16, QImage::Format_RGB32);
    cyan.fill(kCyan);
    QByteArray png;
    QBuffer pngBuffer(&png);
    const bool pngWritten = pngBuffer.open(QIODevice::WriteOnly) && cyan.save(&pngBuffer, "PNG");
    const std::vector<Fixture> fixtures = {
        {"black with a mark, then a fade in", QStringLiteral("preview.gif"),
         gifOf({{kBlack, false, true}, {kDark}, {kBright}, {kRed}}), rgb(kBright), {rgb(kBright), rgb(kRed)}},
        {"clear, then black", QStringLiteral("preview.gif"), gifOf({{kBlack, true}, {kBlack}, {kGreen}, {kBlue}}), rgb(kGreen),
         {rgb(kGreen), rgb(kBlue)}},
        {"a dark picture first", QStringLiteral("preview.gif"), gifOf({{kDark}, {kBlack}, {kYellow}}), rgb(kDark),
         {rgb(kDark), rgb(kBlack), rgb(kYellow)}},
        {"black throughout", QStringLiteral("preview.gif"), gifOf({{kBlack}, {kBlack}, {kBlack}}), rgb(kBlack), {rgb(kBlack)}},
        {"a still picture", QStringLiteral("preview.png"), png, kCyan, {}},
    };
    QStringList ids;
    for (const Fixture& fixture : fixtures) {
        const QString folder = scratchPath + QStringLiteral("/black-led/") + QString::number(ids.size());
        const QString why = writeFolder(folder, {{fixture.entry, fixture.bytes}});
        const auto stamp = stampOf(folder + u'/' + fixture.entry);
        if (!pngWritten || !why.isEmpty() || !stamp) {
            harnessFailure(std::string(goals) + ": the preview of \"" + fixture.name + "\" could not be written: " + why.toStdString());
            return;
        }
        ids.append(previewImageId(folder, fixture.entry, *stamp));
    }
    {
        QBuffer buffer;
        buffer.setData(fixtures[1].bytes);
        QImageReader reader(&buffer, "gif");
        const QImage first = reader.read();
        if (first.isNull() || qAlpha(first.pixel(8, 8)) != 0) {
            harnessFailure(std::string(goals) + ": the fixture's clear first frame does not decode as see-through");
            return;
        }
    }

    // GOAL: P4.479 -- a tile's still (previewStill(), app/library/preview_image_provider.cpp,
    //       at a tile's smaller size) is the picture of an animation that starts black, clear or black with a
    //       mark -- the first frame of its fade near the brightest -- and is the first frame of one that starts
    //       with a dark picture, or is black throughout; a still picture is itself.
    // WHY-THIS-SHAPE: the provider is asked first, as a tile asks before anyone hovers, so the hover below reads
    //       the start the still remembered, as in the app. The fade has a dark frame before its bright one, so a
    //       still taken at the first frame that is not black is told from the right one.
    // CONTROL: control_batch.sh, app_library_view, re-run 2026-12-22, each alone, restored. app/library/preview_image_provider.cpp:
    //       previewStill()'s `if (reader.supportsAnimation())` made false -> "FAIL: P4.479: the still of "black with a mark, then a fade
    //       in" shows black, not bright grey". shared/preview_start.h, whose rule the daemon's still for Plasma's settings follows too:
    //       lookOf()'s lit mask 0x00E0E0E0 made 0x00C0C0C0 -> "FAIL: P4.479: the still of "a dark picture first" shows yellow, not dark
    //       grey"; startOfAnimation() keeping the frames of a fade darker than kNearBrightest -> "... "black with a mark, then a fade in"
    //       shows dark grey, not bright grey". The still picture's row has no break of its own: no change here alters it.
    for (qsizetype i = 0; i < qsizetype(fixtures.size()); ++i) {
        QSize size;
        const QImage still = previewStill(ids[i], QSize(8, 8), &size);
        const QRgb shown = still.isNull() ? kNothing : still.pixel(still.width() / 2, still.height() / 2);
        expect(!still.isNull() && sameColour(shown, fixtures[i].still),
               QStringLiteral("P4.479: the still of \"%1\" shows %2, not %3")
                   .arg(QLatin1String(fixtures[i].name), still.isNull() ? QStringLiteral("no image") : colourName(shown),
                        colourName(fixtures[i].still)));
    }

    QQuickWindow window;
    window.resize(32, 32);
    window.setColor(QColor::fromRgb(kNothing));
    window.show();
    if (!QTest::qWaitForWindowExposed(&window)) {
        notVerified(goals, "the hover's window was never exposed");
        return;
    }
    // GOAL: P4.480 -- hovering plays from the frame the still shows and never draws a frame before it, at the
    //       start or on any loop; an animation that starts with a picture plays from its first frame, and one
    //       black throughout plays, black.
    // WHY-THIS-SHAPE: the window is grabbed after every pass of the event loop, and at the moment the first frame
    //       arrives, since a frame passed over at speed is held for 0 ms: waiting on a timer and grabbing would
    //       miss one wrongly drawn. Grabs are compared against the colours the loop may draw, not an exact
    //       sequence, since a slow pass may miss a 150 ms frame; the window's own magenta shows a clear frame.
    // CONTROL: control_batch.sh, app_library_view, re-run 2026-12-22, each alone, restored. In
    //       app/library/animated_preview.cpp: Playing's `first(start.frame), looking(start.unfinished)` made
    //       `first(0), looking(true)` -> "FAIL: P4.480: hovering "black with a mark, then a fade in" starts on dark
    //       grey, not on bright grey"; `bool drawn = frame >= current.first` made `true`, or given `|| !current.frame.isNull()` (loops only)
    //       -> "... "clear, then black" draws a frame before its start". The end of the file missed, by shared/preview_start.h's
    //       startOfAnimation() calling every search without a start unfinished (`ended` not asked) and
    //       app/library/preview_image_provider.cpp's previewStartOf() asking `start.frame > reader.imageCount()` for `>=` -> "FAIL: P4.480:
    //       hovering "black throughout" draws nothing in 8 s".
    // COVERAGE-ASSERT: two loops are seen wrapping back to the start for each animation of several colours, so
    //       the "every loop" half is graded, and a player stuck before its start fails rather than passes.
    for (qsizetype i = 0; i < qsizetype(fixtures.size()); ++i) {
        const Fixture& fixture = fixtures[i];
        if (fixture.loop.isEmpty()) continue;
        const QString name = QLatin1String(fixture.name);
        AnimatedPreview player;
        player.setParentItem(window.contentItem());
        player.setSize(QSizeF(window.width(), window.height()));
        player.setCrop(true);
        QList<QRgb> drawn;
        bool grabbed = true;
        int loops = 0;
        const auto record = [&] {
            const QImage grab = window.grabWindow();
            if (grab.isNull()) {
                grabbed = false;
                return;
            }
            const QRgb centre = grab.pixel(grab.width() / 2, grab.height() / 2);
            if (drawn.isEmpty() || !sameColour(drawn.back(), centre)) {
                drawn.append(centre);
                loops += drawn.size() > 1 && sameColour(centre, fixture.loop.front()) ? 1 : 0;
            }
        };
        QObject::connect(&player, &AnimatedPreview::shownChanged, &player, [&] {
            if (player.shown()) record();
        });
        player.setSource(QUrl(QStringLiteral("image://%1/%2").arg(QLatin1String(kPreviewProviderId), ids[i])));
        QElapsedTimer clock;
        clock.start();
        qint64 shownAt = -1;
        while (grabbed && clock.elapsed() < 8000) {
            QCoreApplication::processEvents();
            if (!player.shown()) continue;
            shownAt = shownAt < 0 ? clock.elapsed() : shownAt;
            record();
            if (fixture.loop.size() > 1 ? loops >= 2 : clock.elapsed() - shownAt >= 1000) break;
        }
        if (!grabbed) {
            harnessFailure(std::string(goals) + ": the hover's window could not be grabbed");
            return;
        }
        if (drawn.isEmpty()) {
            expect(false, QStringLiteral("P4.480: hovering \"%1\" draws nothing in 8 s").arg(name));
            continue;
        }
        expect(sameColour(drawn.front(), fixture.loop.front()),
               QStringLiteral("P4.480: hovering \"%1\" starts on %2, not on %3 (drawn: %4)")
                   .arg(name, colourName(drawn.front()), colourName(fixture.loop.front()), colourNames(drawn)));
        const bool onlyItsLoop = std::ranges::all_of(drawn, [&](QRgb colour) {
            return std::ranges::any_of(fixture.loop, [&](QRgb allowed) { return sameColour(colour, allowed); });
        });
        expect(onlyItsLoop, QStringLiteral("P4.480: hovering \"%1\" draws a frame before its start (drawn: %2)").arg(name, colourNames(drawn)));
        expect(fixture.loop.size() == 1 || loops >= 2,
               QStringLiteral("P4.480: hovering \"%1\" was seen through %2 of 2 loops in 8 s (drawn: %3)").arg(name).arg(loops).arg(colourNames(drawn)));
    }
}

QRectF sceneBox(const QQuickItem* item) {
    return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
}

QString boxText(const QRectF& r) {
    return QStringLiteral("(%1,%2 %3x%4)").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height());
}

// GOAL: P4.760 -- the same preview is right in a second window, made after the first texture is gone, its clear parts too.
// WHY-THIS-SHAPE: app/library/preview_image_provider.cpp gives its picture away with the first texture and makes the later
//       ones from a compressed copy. Drawn in software, all windows share one texture while any is open, so two side by side
//       would grade the first alone: this runs with no other window, and the first one goes before the second comes, while an
//       Image in no window keeps the one answer QML had from the provider. An opaque preview's copy is a JPEG; through the
//       clear half of the other one the window's own colour must show.
// CONTROL: control_batch.sh 2027-01-01 (T90a), --phase previewAgain, each alone, restored green;
//       app/library/preview_image_provider.cpp: PreviewTexture::picture() without reading its copy -> "FAIL: P4.760: the preview
//       opaque shows black and black in a second window, not red and blue"; compressed() making every copy a JPEG -> "FAIL:
//       P4.760: the preview with a clear half shows green and black in a second window".
void previewAgain(const QString& scratchPath) {
    constexpr const char* goals = "P4.760 (a preview shown again)";
    constexpr int kSide = 64;
    struct Kind {
        const char* name;
        QRgb left, right;
    };
    const Kind kinds[] = {{"opaque", kGifColours[kRed].rgb, kGifColours[kBlue].rgb},
                          {"with a clear half", kGifColours[kGreen].rgb, qRgba(0, 0, 0, 0)}};
    QQmlEngine engine;
    engine.addImageProvider(QString::fromLatin1(kPreviewProviderId), new PreviewImageProvider);
    for (const Kind& kind : kinds) {
        QImage picture(kSide, kSide, QImage::Format_ARGB32);
        for (int y = 0; y < kSide; ++y) {
            for (int x = 0; x < kSide; ++x) picture.setPixel(x, y, x < kSide / 2 ? kind.left : kind.right);
        }
        QByteArray png;
        QBuffer buffer(&png);
        const QString folder = scratchPath + QStringLiteral("/again-") + QString::number(&kind - kinds);
        const QString entry = QStringLiteral("preview.png");
        const bool written = buffer.open(QIODevice::WriteOnly) && picture.save(&buffer, "PNG") && writeFolder(folder, {{entry, png}}).isEmpty();
        const auto stamp = stampOf(folder + u'/' + entry);
        if (!written || !stamp) return harnessFailure(std::string(goals) + ": the preview could not be written");

        QQmlComponent component(&engine);
        component.setData("import QtQuick\nImage {}", QUrl());
        const QUrl source(QStringLiteral("image://%1/").arg(QString::fromLatin1(kPreviewProviderId)) + previewImageId(folder, entry, *stamp));
        const QVariantMap given{{QStringLiteral("source"), source}};
        const std::unique_ptr<QObject> keeper(component.createWithInitialProperties(given));
        // In a window of its own, gone again after; the middle of each half is compared.
        // `at` differs between the windows: one that draws nothing is grabbed with the pixels of the one before in it.
        const auto show = [&](const char* where, int at) {
            auto window = std::make_unique<QQuickWindow>();
            window->resize(at + kSide, at + kSide);
            window->setColor(QColor::fromRgb(kNothing));
            auto* image = qobject_cast<QQuickItem*>(component.createWithInitialProperties(given));
            if (image == nullptr) {
                harnessFailure(std::string(goals) + ": the Image could not be made");
                return;
            }
            image->setParent(window.get());
            image->setParentItem(window->contentItem());
            image->setPosition(QPointF(at, at));
            window->show();
            if (!QTest::qWaitForWindowExposed(window.get())) {
                notVerified(goals, "a window was never exposed");
                return;
            }
            const bool ready = waitUntil([&] { return image->property("status").toInt() == 1; }, kWaitMs);
            const QImage grab = window->grabWindow();
            if (!ready || grab.size() != window->size()) {
                expect(false, QStringLiteral("P4.760: the preview %1 was not loaded in %2").arg(QLatin1String(kind.name), QLatin1String(where)));
                return;
            }
            const QRgb left = grab.pixel(at + kSide / 4, at + kSide / 2), right = grab.pixel(at + kSide * 3 / 4, at + kSide / 2);
            const QRgb behind = qAlpha(kind.right) == 0 ? kNothing : kind.right;
            std::printf("library_view: the preview %s in %s: %s and %s\n", kind.name, where, qUtf8Printable(colourName(left)),
                        qUtf8Printable(colourName(right)));
            expect(sameColour(left, kind.left) && sameColour(right, behind),
                   QStringLiteral("P4.760: the preview %1 shows %2 and %3 in %4, not %5 and %6")
                       .arg(QLatin1String(kind.name), colourName(left), colourName(right), QLatin1String(where), colourName(kind.left),
                            colourName(behind)));
        };
        show("the first window", 0);
        show("a second window", 2 * kSide);
    }
}

// P4.250: the panel's moving preview, a GIF of six colours, 150 ms each, read off the window.
// GOAL: P4.250 -- the panel's preview (app/qml/WallpaperPanel.qml, app/qml/PreviewPicture.qml, app/library/animated_preview.cpp)
//       plays with the pointer away, opened or the chosen screen's; while another program is in use it stands on its frame,
//       goes on from there under the pointer, stands again when the pointer leaves, and goes on from where it stood once
//       WallpaperX is in use again.
// WHY-THIS-SHAPE: the colour at the preview's middle is grabbed after every pass of the event loop: "stands" is no new colour
//       for a second (six frame times), "goes on" is the next colour one to three frames ahead and never the first, which is
//       what a restart draws. The pause is set in the same pass that saw the frame, so the frame it stands on is known.
//       `shown` alone would pass a player that kept its picture but went on decoding.
// CONTROL: control_batch.sh 2026-12-21, each alone, reverted. app/qml/WallpaperPanel.qml: the preview's `playing: true` made
//       `root.opened` -> red, "P4.250: with nothing opened, with the pointer away, the panel's preview drew [] in 3 s"; `paused:
//       !root.inUse && !previewHover.hovered` made `false` -> red, "P4.250: while another program is in use, the panel's preview
//       drew [2, 3, 4, 5, 0, ..."; made `!root.inUse` -> red, "...with another program in use and the pointer on it, the panel's
//       preview drew [2]". app/library/animated_preview.cpp: setPaused() calling letGo() when paused -> red, "...while another
//       program is in use, the panel's preview drew [0] in 1 s from frame 2 (its picture dropped 1)"; follow() jumping to frame 0
//       as it goes on -> red, "...and the pointer on it, the panel's preview drew [0, 1] from frame 2".
// COVERAGE-ASSERT: playing is graded as at least four frames drawn, so a preview drawing its first frame and stopping fails.
void panelPreview(QQmlEngine& engine, QQuickWindow& window, const QString& scratchPath) {
    constexpr const char* goals = "P4.250 (the panel's moving preview)";
    const std::vector<GifColour> colours{kRed, kGreen, kBlue, kYellow, kWhite, kBright};
    std::vector<GifFrame> frames;
    for (GifColour c : colours) frames.push_back({c});
    const QString dir = scratchPath + QStringLiteral("/panel-gif");
    OrderedJson manifest = planManifest();
    manifest["preview"] = "preview.gif";
    Entries entries = planEntries(jsonBytes(manifest));
    entries.append({QStringLiteral("preview.gif"), gifOf(frames)});
    if (!writeFolder(dir + QStringLiteral("/moving"), entries).isEmpty()) {
        harnessFailure(std::string(goals) + ": the wallpaper folder could not be written");
        return;
    }
    LibraryManager library(dir, 30);
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 1; }, kWaitMs) ||
        !library.select(dir + QStringLiteral("/moving"))) {
        harnessFailure(std::string(goals) + ": the GIF wallpaper was never listed and opened");
        return;
    }
    const QPoint away(window.width() - 2, window.height() - 2);
    QTest::mouseMove(&window, away);
    Unserved unserved(library, scratchPath + QStringLiteral("/panel-gif-settings.json"));
    const auto view = loadPanel(engine, window, library, unserved.kscreen, unserved.daemon, unserved.applier, false);
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the panel did not load or was never laid out");
        return;
    }
    QQuickItem* preview = nullptr;
    for (QQuickItem* item : allInheriting(view.get(), "QQuickItem")) {
        if (QLatin1String(item->metaObject()->className()).startsWith(QLatin1String("PreviewPicture"))) preview = item;
    }
    QQuickItem* still = preview ? firstInheriting(preview, "QQuickImage") : nullptr;
    if (still == nullptr || !waitUntil([&] { return still->property("status").toInt() == 1; }, kWaitMs) ||
        sceneBox(preview).contains(QPointF(away))) {
        harnessFailure(std::string(goals) + ": the panel shows no loaded preview, or the \"away\" corner lies on it");
        return;
    }
    const auto player = [&]() -> AnimatedPreview* {
        const auto found = allInheriting(view.get(), "wallpaperx::AnimatedPreview");
        return found.size() == 1 ? qobject_cast<AnimatedPreview*>(found.front()) : nullptr;
    };
    const auto shown = [&] { AnimatedPreview* p = player(); return p != nullptr && p->shown(); };
    // The frame drawn at the preview's middle; -1 for none of them, -2 when the window cannot be grabbed.
    const auto frameNow = [&]() -> int {
        const QImage grab = window.grabWindow();
        if (grab.isNull()) return -2;
        const QPointF at = preview->mapToScene(QPointF(preview->width() / 2, preview->height() / 2)) * (double(grab.width()) / window.width());
        const QRgb drawn = grab.pixel(at.toPoint());
        for (size_t i = 0; i < colours.size(); ++i) {
            if (sameColour(drawn, kGifColours[colours[i]].rgb)) return int(i);
        }
        return -1;
    };
    // Steps the event loop for up to `ms`, asking `done` after each step; whether it said yes.
    const auto within = [&](int ms, const auto& done) {
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < ms) {
            QTest::qWait(5);
            if (done()) return true;
        }
        return false;
    };
    // The frames drawn, repeats merged, over `ms` or until `enough` of them.
    const auto drawnFor = [&](int ms, qsizetype enough = 100) {
        QList<int> seen;
        within(ms, [&] {
            const int now = frameNow();
            if (now >= 0 && (seen.isEmpty() || seen.back() != now)) seen.append(now);
            return seen.size() >= enough;
        });
        return seen;
    };
    const auto listed = [](const QList<int>& drawn) {
        QStringList out;
        for (int f : drawn) out.append(QString::number(f));
        return out.join(u", ");
    };
    // One to three frames on from `from`, and not the first: going on, not starting over.
    const auto onFrom = [&](int from, int to) {
        const int ahead = (to - from + int(colours.size())) % int(colours.size());
        return ahead >= 1 && ahead <= 3 && to != 0;
    };
    const auto waitFrame = [&](int frame) { return within(3000, [&] { return frameNow() == frame; }); };

    for (const bool opened : {false, true}) {
        view->setProperty("opened", opened);
        settleEvents(window);
        const QString which = opened ? QStringLiteral("opened") : QStringLiteral("with nothing opened");
        const bool plays = waitUntil(shown, kWaitMs);
        const QList<int> drawn = plays ? drawnFor(3000, 4) : QList<int>{};
        expect(plays && drawn.size() >= 4 && !still->isVisible(),
               QStringLiteral("P4.250: %1, with the pointer away, the panel's preview drew [%2] in 3 s (playing %3, still shown %4)")
                   .arg(which, listed(drawn)).arg(plays).arg(still->isVisible()));
    }
    if (!waitFrame(2)) {
        expect(false, QStringLiteral("P4.250: the panel's preview never drew its third frame in 3 s"));
        return;
    }
    view->setProperty("inUse", false);
    const QPointer<AnimatedPreview> kept = player();
    bool dropped = false;
    const auto holds = [&] { dropped = dropped || kept.isNull() || player() != kept || !shown() || still->isVisible(); };
    QList<int> standing = drawnFor(1000);
    holds();
    expect(!dropped && standing == QList<int>{2},
           QStringLiteral("P4.250: while another program is in use, the panel's preview drew [%1] in 1 s from frame 2 (its picture dropped %2)")
               .arg(listed(standing)).arg(dropped));
    QTest::mouseMove(&window, centreOf(preview));
    const QList<int> pointed = drawnFor(2000, 2);
    holds();
    expect(!dropped && pointed.size() == 2 && onFrom(2, pointed[1]),
           QStringLiteral("P4.250: with another program in use and the pointer on it, the panel's preview drew [%1] from frame 2 (its "
                          "picture dropped %2)").arg(listed(pointed)).arg(dropped));
    const bool atGreen = waitFrame(1);
    QTest::mouseMove(&window, away);
    settleEvents(window);
    const int left = frameNow();
    standing = drawnFor(1000);
    holds();
    expect(atGreen && !dropped && standing == QList<int>{left},
           QStringLiteral("P4.250: the pointer gone, with another program in use, the panel's preview drew [%1] in 1 s from frame %2 "
                          "(its picture dropped %3)").arg(listed(standing)).arg(left).arg(dropped));
    view->setProperty("inUse", true);
    const QList<int> back = drawnFor(2000, 2);
    holds();
    expect(!dropped && back.size() == 2 && back[0] == left && onFrom(left, back[1]),
           QStringLiteral("P4.250: WallpaperX in use again, the panel's preview drew [%1] from frame %2 (its picture dropped %3)")
               .arg(listed(back)).arg(left).arg(dropped));

    // GOAL: P4.250 -- out of sight (the panel hidden, or its preview scrolled away) the preview stands on its frame and goes on
    //       from there when seen again within a moment, as after a stall of the desktop; out of sight for seconds it lets go of
    //       its picture, and begins again at its first frame once seen.
    // WHY-THIS-SHAPE: the short absence is half a second and is graded only if it lasted under 2.9 s by the wall clock, since
    //       the let-go waits three; a slower run is reported as not verified, never as the code's fault. The long one waits up
    //       to 10 s for `shown` to drop, its absence the failure. The frame after coming back is grabbed as `shown` rises, as
    //       a later grab could be past it. Only `shown` is seen of the let-go: that the file's bytes are freed is not.
    // CONTROL: control_batch.sh 2026-12-21, each alone, reverted. app/library/animated_preview.cpp: kLetGoAfterMs 3000 made 0 ->
    //       red, "P4.250: hidden for 502 ms, the panel's preview kept its picture 0 and then drew [0, ..."; the timer's letGo()
    //       removed -> red, "P4.250: hidden for seconds, the panel's preview still held its picture after 10 s"; follow()'s `seen`
    //       without `isVisible() &&` -> red, the same line; the timer clearing the frame and keeping the movie in place of letGo()
    //       -> red, "P4.250: hidden for seconds and seen again, the panel's preview began on frame 2, not 0".
    //       app/qml/WallpaperPanel.qml: the preview's `visible: picture.inView` made `true` -> red, "P4.250: scrolled out of view
    //       for seconds, the panel's preview still held its picture after 10 s".
    if (!waitFrame(2)) {
        expect(false, QStringLiteral("P4.250: the panel's preview never drew its third frame again in 3 s"));
        return;
    }
    QElapsedTimer clock;
    clock.start();
    view->setVisible(false);
    within(500, [] { return false; });
    const bool heldHidden = player() == kept && shown();
    view->setVisible(true);
    const qint64 absent = clock.elapsed();
    settleEvents(window);
    const QList<int> again = drawnFor(2000, 2);
    if (absent >= 2900) {
        notVerified(goals, "the half-second absence took " + std::to_string(absent) + " ms, past the 3 s the preview waits to let go");
    } else {
        expect(heldHidden && player() == kept && again.size() == 2 && (again[0] == 2 || onFrom(2, again[0])),
               QStringLiteral("P4.250: hidden for %1 ms, the panel's preview kept its picture %2 and then drew [%3] from frame 2")
                   .arg(absent).arg(heldHidden).arg(listed(again)));
    }
    const auto letGoAndBack = [&](const QString& how, const std::function<void(bool)>& hide) {
        if (player() == nullptr || !waitFrame(2)) {
            expect(false, QStringLiteral("P4.250: %1, the panel's preview was not playing to begin with").arg(how));
            return;
        }
        hide(true);
        const bool letGo = waitUntil([&] { AnimatedPreview* now = player(); return now != nullptr && !now->shown(); }, 10000);
        expect(letGo, QStringLiteral("P4.250: %1, the panel's preview still held its picture after 10 s").arg(how));
        AnimatedPreview* now = player();
        if (!letGo || now == nullptr) {
            hide(false);
            return;
        }
        int first = -3;
        const QMetaObject::Connection watch = QObject::connect(now, &AnimatedPreview::shownChanged, now, [&] {
            if (now->shown() && first == -3) first = frameNow();
        });
        hide(false);
        within(kWaitMs, [&] { return first != -3; });
        QObject::disconnect(watch);
        expect(first == 0, QStringLiteral("P4.250: %1 and seen again, the panel's preview began on frame %2, not 0").arg(how).arg(first));
    };
    letGoAndBack(QStringLiteral("hidden for seconds"), [&](bool hidden) {
        view->setVisible(!hidden);
        settleEvents(window);
    });
    QQuickItem* flick = scrolledBy(preview);
    if (flick == nullptr) {
        harnessFailure(std::string(goals) + ": the panel's preview is in no scrolling view");
        return;
    }
    view->setHeight(260);
    settleEvents(window);
    bool scrolledAway = true;
    letGoAndBack(QStringLiteral("scrolled out of view for seconds"), [&](bool hidden) {
        const double most = std::max(0.0, flick->property("contentHeight").toDouble() - flick->height());
        flick->setProperty("contentY", hidden ? most : 0.0);
        settleEvents(window);
        if (hidden) scrolledAway = sceneBox(preview).bottom() <= sceneBox(flick).top() + 0.5;
    });
    if (!scrolledAway) {
        harnessFailure(std::string(goals) + ": the panel could not be scrolled until its preview was out of view");
    }
    view->setHeight(window.height());
}

// A slider row of the panel, by its name: its boxes in the window, and whether its controls are beside the name.
struct SliderRow {
    QString label;
    QRectF row;
    QRectF slider;
    QRectF value;
    bool beside = false;
};

// Every shown PanelRow holding a shown slider, top to bottom, its boxes in the scrolled page's own coordinates, so a scroll
// is not taken for a row moving.
QList<SliderRow> sliderRowsOf(QQuickItem* view) {
    QList<SliderRow> out;
    for (QQuickItem* row : allInheriting(view, "QQuickColumnLayout")) {
        if (!row->isVisible() || !row->property("beside").isValid()) continue;
        QQuickItem* slider = nullptr;
        QQuickItem* value = nullptr;
        for (QQuickItem* item : allInheriting(row, "QQuickItem")) {
            if (!item->isVisible()) continue;
            if (item->inherits("QQuickSlider")) slider = item;
            if (item->property("widest").isValid()) value = item;
        }
        if (slider == nullptr || value == nullptr) continue;
        QQuickItem* flick = scrolledBy(row);
        QQuickItem* page = flick ? flick->property("contentItem").value<QQuickItem*>() : nullptr;
        const auto box = [&](const QQuickItem* item) {
            return page ? item->mapRectToItem(page, QRectF(0, 0, item->width(), item->height())) : sceneBox(item);
        };
        out.append({row->property("label").toString(), box(row), box(slider), box(value), row->property("beside").toBool()});
    }
    std::ranges::sort(out, {}, [](const SliderRow& r) { return r.row.top(); });
    return out;
}

// "" when every row is where it was, else the first that moved and how.
QString movedRow(const QList<SliderRow>& before, const QList<SliderRow>& now) {
    const auto same = [](const QRectF& a, const QRectF& b) {
        return std::abs(a.left() - b.left()) < 0.5 && std::abs(a.top() - b.top()) < 0.5 && std::abs(a.right() - b.right()) < 0.5 &&
               std::abs(a.bottom() - b.bottom()) < 0.5;
    };
    if (before.size() != now.size()) return QStringLiteral("%1 slider rows became %2").arg(before.size()).arg(now.size());
    for (qsizetype i = 0; i < before.size(); ++i) {
        const SliderRow& a = before[i];
        const SliderRow& b = now[i];
        if (a.label != b.label || a.beside != b.beside || !same(a.row, b.row) || !same(a.slider, b.slider) || !same(a.value, b.value)) {
            return QStringLiteral("%1 (beside its name %2, row %3, slider %4, number %5) became %6 (%7, %8, %9, %10)")
                .arg(a.label).arg(a.beside).arg(boxText(a.row), boxText(a.slider), boxText(a.value))
                .arg(b.label).arg(b.beside).arg(boxText(b.row), boxText(b.slider), boxText(b.value));
        }
    }
    return {};
}

// GOAL: S15.1281 -- dragging a slider moves nothing in the panel: no slider row changes place or size, the dragged one's
//       number included, also when the value held before was written wider than any the slider gives (1234.56789 on a
//       slider of tenths, -1000 % on an offset). The rows of a wallpaper do not depend on the one opened before.
// WHY-THIS-SHAPE: a real mouse drag on the handle, every row's slider, number and box compared after each step, since the
//       number shrinks at the first step and a check only at the end could see the row back in place. The steps must change
//       the number at least three times, or the drag graded nothing. Copper is read first and again after Amber, with
//       Amber's wide values dragged, so room kept from Amber would show in Copper's rows.
// CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-21, each alone, reverted: the scene slider's `valueShown.roomKept =
//       room;` removed -> red, "S15.1281: dragging Level of the light in the far window moved Level of the light in the far window
//       (beside its name ..."; the offset's `offsetShown.roomKept = room;` removed -> red, "S15.1281: dragging Horizontal moved
//       Horizontal"; SliderValue's `onTextChanged: sliderValue.roomKept = 0` removed -> red, "S15.1281: Copper opened after Amber
//       has Level of the light in the far window (beside its name 1, ...) became ... (0, ...".
// COVERAGE-ASSERT: each drag changed the dragged number at least three times.
void sliderRows(QQmlEngine& engine, QQuickWindow& window, const QString& scratchPath) {
    constexpr const char* goals = "S15.1281, S15.1282 (the panel's slider rows)";
    const QString steam = scratchPath + QStringLiteral("/rows-steam");
    const QString dir = scratchPath + QStringLiteral("/rows-library");
    const char* properties = R"({
        "level":{"order":1,"text":"Level of the light in the far window","type":"slider","value":1000,"min":0,"max":2000,"step":0.1},
        "rate":{"order":2,"text":"Rate","type":"slider","value":100,"min":0,"max":200,"step":1},
        "glow":{"order":3,"text":"Glow","type":"bool","value":true}})";
    OrderedJson still = planManifest();
    still["type"] = "static";
    still.erase("properties");
    if (!writeSteamRoot(steam, {steam}).isEmpty() ||
        !writeItem(steam, QStringLiteral("8001"), sceneItemWith(QStringLiteral("Amber"), properties)).isEmpty() ||
        !writeItem(steam, QStringLiteral("8002"), sceneItemWith(QStringLiteral("Copper"), properties)).isEmpty() ||
        !writeFolder(dir + QStringLiteral("/art"), planEntries(jsonBytes(still))).isEmpty()) {
        harnessFailure(std::string(goals) + ": the wallpapers could not be written");
        return;
    }
    LibraryManager library(dir, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    library.rescan();
    const QString amber = steamItemFolder(steam) + QStringLiteral("/8001");
    const QString copper = steamItemFolder(steam) + QStringLiteral("/8002");
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 3; }, kWaitMs) ||
        !library.select(copper)) {
        harnessFailure(std::string(goals) + ": the wallpapers were never listed, or Copper could not be opened");
        return;
    }
    Unserved unserved(library, scratchPath + QStringLiteral("/rows-settings.json"));
    const auto view = loadPanel(engine, window, library, unserved.kscreen, unserved.daemon, unserved.applier);
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the panel did not load or was never laid out");
        return;
    }
    const auto rows = [&] {
        settleEvents(window);
        return sliderRowsOf(view.get());
    };
    // Long enough to need the least room PanelRow keeps for a name, so a wider number puts its slider under it.
    const QString level = QStringLiteral("Level of the light in the far window");
    // The number shown in `label`'s row.
    const auto numberOf = [&](const QString& label) {
        QQuickItem* row = rowNamed(view.get(), label);
        for (QQuickItem* item : row ? allInheriting(row, "QQuickItem") : QList<QQuickItem*>{}) {
            if (item->isVisible() && item->property("widest").isValid()) return item->property("text").toString();
        }
        return QString();
    };
    // Drags `label`'s slider by `step` px at a time, comparing every row after each step with how they were before the drag.
    const auto drag = [&](const QString& label, int step) {
        QQuickItem* row = rowNamed(view.get(), label);
        QQuickItem* slider = row ? firstInheriting(row, "QQuickSlider") : nullptr;
        QQuickItem* handle = slider ? slider->property("handle").value<QQuickItem*>() : nullptr;
        QQuickItem* scroll = slider ? scrolledBy(slider) : nullptr;
        if (handle == nullptr || (scroll != nullptr && !bringIntoView(scroll, slider)) || !settleEvents(window)) {
            harnessFailure(std::string(goals) + ": no slider with a handle in view for " + label.toStdString());
            return;
        }
        const QList<SliderRow> before = rows();
        const QPoint from = centreOf(handle);
        QStringList numbers{numberOf(label)};
        QString moved;
        QTest::mousePress(&window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 12 && moved.isEmpty(); ++i) {
            QTest::mouseMove(&window, from + QPoint(i * step, 0));
            moved = movedRow(before, rows());
            if (numbers.back() != numberOf(label)) numbers.append(numberOf(label));
        }
        QTest::mouseRelease(&window, Qt::LeftButton, {}, from + QPoint(12 * step, 0));
        if (moved.isEmpty()) moved = movedRow(before, rows());
        expect(moved.isEmpty() && numbers.size() >= 4,
               QStringLiteral("S15.1281: dragging %1 moved %2 (it showed %3)")
                   .arg(label, moved.isEmpty() ? QStringLiteral("nothing") : moved, numbers.join(u", ")));
    };

    const QList<SliderRow> copperFirst = rows();
    if (copperFirst.size() != 2 || !library.select(amber) || !library.setPropertyValue(QStringLiteral("scene.level"), 1234.56789) ||
        !library.setPropertyValue(QStringLiteral("scene.rate"), 123.4567)) {
        harnessFailure(std::string(goals) + ": Copper did not show two slider rows, or Amber could not be opened and given its values");
        return;
    }
    settleEvents(window);
    if (numberOf(level) != u"1234.56789") {
        harnessFailure(std::string(goals) + ": Amber's Level shows " + numberOf(level).toStdString() + ", not 1234.56789");
        return;
    }
    drag(level, 4);
    drag(QStringLiteral("Rate"), -4);
    if (!library.select(copper)) {
        harnessFailure(std::string(goals) + ": Copper could not be opened again");
        return;
    }
    const QString copperChanged = movedRow(copperFirst, rows());
    expect(copperChanged.isEmpty(), QStringLiteral("S15.1281: Copper opened after Amber has %1").arg(copperChanged));

    if (!library.select(dir + QStringLiteral("/art")) || !library.setPropertyValue(QStringLiteral("position"), QStringLiteral("free")) ||
        !library.setPropertyValue(QStringLiteral("position.x"), -10.0)) {
        harnessFailure(std::string(goals) + ": the picture could not be opened and given a free position 10 screens to the left");
        return;
    }
    settleEvents(window);
    drag(QStringLiteral("Horizontal"), 4);

    // GOAL: S15.1282 -- a slider under its name fills the row: the slider starts at the row's left edge and its number ends
    //       at the right edge.
    // WHY-THIS-SHAPE: Amber's wide number in a 318 px panel puts its row under its name; at least one row must be, or nothing
    //       was graded, which fails as the harness's fault. Rows beside their names are not graded here.
    // CONTROL: control_batch.sh 2026-12-21, reverted: app/qml/PanelRow.qml, the controls' `Layout.fillWidth: !root.beside` made
    //       `false` -> red, "S15.1282: under its name, Level of the light in the far window's slider (67,653 130x22) and number".
    if (!library.select(amber) || !library.setPropertyValue(QStringLiteral("scene.level"), 1234.56789)) {
        harnessFailure(std::string(goals) + ": Amber could not be opened again");
        return;
    }
    view->setWidth(318);
    int under = 0;
    for (const SliderRow& r : rows()) {
        if (r.beside) continue;
        ++under;
        expect(std::abs(r.slider.left() - r.row.left()) < 0.5 && std::abs(r.value.right() - r.row.right()) < 0.5,
               QStringLiteral("S15.1282: under its name, %1's slider %2 and number %3 do not fill its row %4")
                   .arg(r.label, boxText(r.slider), boxText(r.value), boxText(r.row)));
    }
    if (under == 0) {
        harnessFailure(std::string(goals) + ": in a 318 px panel no slider row of Amber went under its name");
    }
    view->setWidth(kPanelWidth);
}

// GOAL: S15.1283 -- the screens are drawn clear of the logo in the window's corner, at every size the library gives them and
//       for layouts that fill the room across or down.
// WHY-THIS-SHAPE: ScreenStage (app/qml/ScreenStage.qml) is loaded whole, so its real logo is what the screens must miss, and
//       the logo is checked to be drawn before anything is graded. Many heights at each width, since whether a layout reaches
//       the corner depends on how its shape matches the room's.
// CONTROL: control_batch.sh 2026-12-21, each alone, reverted: app/qml/ScreenStage.qml, the picker's `corner:` line removed -> red,
//       "S15.1283: at 360x254, one screen's screen (24,38 312x176) covers the logo at (24,21 125x22)"; app/qml/MonitorPicker.qml,
//       layoutScale's `scaleIn(width, ground - corner.height)` made `scaleIn(width, ground)` -> red, "S15.1283: at 520x254".
// COVERAGE-ASSERT: every layout was measured at every size.
void stageClearOfLogo(QQmlEngine& engine, QQuickWindow& window) {
    constexpr const char* goals = "S15.1283 (the screens and the logo)";
    FakeKScreen screens(QStringLiteral("io.wallpaperx.test.KScreen.stage"));
    if (const QString fault = screens.start(); !fault.isEmpty()) {
        notVerified(goals, "the stand-in KScreen could not stand up: " + fault.toStdString());
        return;
    }
    KScreenClient kscreen(dbusSource(screens.service()));
    const auto view = load(engine, window, "ScreenStage",
                           {{QStringLiteral("kscreen"), QVariant::fromValue(&kscreen)}, {QStringLiteral("shown"), QVariantMap{}},
                            {QStringLiteral("shownKnown"), false}});
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the screens' stage did not load or was never laid out");
        return;
    }
    QQuickItem* logo = nullptr;
    for (QQuickItem* child : view->childItems()) {
        if (child->inherits("QQuickImage")) logo = child;
    }
    if (logo == nullptr || !waitUntil([&] { return logo->property("status").toInt() == 1 && logo->width() > 0; }, kWaitMs)) {
        notVerified(goals, "the logo was not drawn (Qt's SVG image plugin missing?), so nothing can be measured against it");
        return;
    }
    struct Layout {
        const char* name;
        QVariantList outputs;
    };
    const auto at = [](const char* name, qlonglong id, qlonglong x, qlonglong y, qlonglong w = 1920, qlonglong h = 1080) {
        return output({.name = QString::fromLatin1(name), .id = id, .x = x, .y = y, .width = w, .height = h});
    };
    const Layout layouts[] = {
        {"one screen", {at("DP-1", 1, 0, 0)}},
        {"two in a row", {at("DP-1", 1, 0, 0), at("DP-2", 2, 1920, 0)}},
        {"three in a row", {at("DP-1", 1, 0, 0), at("DP-2", 2, 1920, 0), at("DP-3", 3, 3840, 0)}},
        {"a portrait beside a lower one", {at("DP-3", 1, 0, 0, 1440, 2560), at("DP-4", 2, 1440, 761, 2560, 1440)}},
        {"two stacked", {at("DP-1", 1, 0, 0), at("DP-2", 2, 0, 1080)}},
    };
    const QList<int> widths{360, 520, 700, 1000, 1400};
    int measured = 0;
    for (const Layout& layout : layouts) {
        screens.config = configOf(layout.outputs);
        kscreen.refresh();
        if (!waitUntil([&] { return kscreen.state() == KScreenClient::State::Ready && kscreen.monitors().size() == layout.outputs.size(); },
                       kWaitMs)) {
            harnessFailure(std::string(goals) + ": the stand-in's screens for " + layout.name + " never came");
            continue;
        }
        settleEvents(window);
        for (const int width : widths) {
            for (int height = 254; height <= 700; height += 6) {
                view->setSize(QSizeF(width, height));
                settleEvents(window);
                QList<QQuickItem*> tiles;
                collect<Monitor>(view.get(), tiles);
                if (tiles.size() != layout.outputs.size()) {
                    expect(false, QStringLiteral("S15.1283: %1 at %2x%3 shows %4 screens")
                                      .arg(QLatin1String(layout.name)).arg(width).arg(height).arg(tiles.size()));
                    continue;
                }
                ++measured;
                const QRectF mark = sceneBox(logo);
                for (QQuickItem* tile : tiles) {
                    const QRectF both = sceneBox(tile).intersected(mark);
                    expect(both.width() * both.height() < 0.5,
                           QStringLiteral("S15.1283: at %1x%2, %3's screen %4 covers the logo at %5")
                               .arg(width).arg(height).arg(QLatin1String(layout.name), boxText(sceneBox(tile)), boxText(mark)));
                }
            }
        }
    }
    const int sizes = int(widths.size()) * ((700 - 254) / 6 + 1);
    expect(measured == sizes * int(std::size(layouts)),
           QStringLiteral("S15.1283: %1 of %2 layouts and sizes were measured").arg(measured).arg(sizes * int(std::size(layouts))));
}

// GOAL: P4-10A, P4.259 -- the panel (app/qml/WallpaperPanel.qml) lays out a scene's settings as its author did:
//       group headings (a nameless one reading "Settings"), a label with a rule, settings in order; an
//       entry whose condition is false appears as soon as the value it reads is changed (not applied); a
//       click on a heading hides what it owns and a second shows it again, its sign saying which; a slider with a
//       `precision` shows that many decimals, trailing zeros kept; author text that decodes to markup is shown as
//       those characters, never as rich text. S15.1261 -- a web address in an author's note is not shown.
// WHY-THIS-SHAPE: the entries are collected afresh on every read, since a rescan rebuilds the Repeater;
//       the markup arrives as entities so it survives noteLines() and reaches QML as "<b>" text -- a
//       fixture whose tags are stripped in C++ could not tell a plain Label from a rich one. Values
//       are changed through the library, as the panel's own controls do. How addresses are found is
//       app_wallpaper_engine's; one note shows that the panel reads its notes through it.
// CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/WallpaperPanel.qml, `qsTr("Settings")` made "" -> red,
//       "P4-10A: the page opens as"; the note's `visible` made true -> red, "note [WallpaperX cannot offer"; shownEntries read
//       from {} -> red, "P4-10A: with Seconds on (taken 1) the page reads [Clock <i> − | Seconds | ---"; the author's decimals
//       through String(Number(..)) -> red, "| Size 0.5 |"; the heading's onClicked emptied -> red, "P4-10A: closing Clock reads
//       [Clock <i> −"; its sign's `heading.open ?` made `true ?` -> red, the same; shared/we_settings_page.cpp, the notes read
//       through labelLines() -> red, "Follow https://e.invalid/me for more".
void scenePage(QQmlEngine& engine, QQuickWindow& window, const QString& scratchPath) {
    constexpr const char* goals = "P4-10A (the scene settings page)";
    const QString steam = scratchPath + QStringLiteral("/page-steam");
    const char* properties = R"({
        "head":{"order":1,"text":"Clock &lt;i&gt;","type":"group","value":""},
        "show":{"order":2,"text":"Seconds","type":"bool","value":false},
        "size":{"order":3,"text":"Size","type":"slider","value":0.5,"min":0,"max":1,"precision":2,"condition":"show.value"},
        "note":{"order":4,"text":"<hr><b>Note</b> <a href='https://e.invalid/'>site</a><img src='https://e.invalid/a.png'> &lt;img src='http://e.invalid/b.png'&gt;&lt;b&gt;x&lt;/b&gt;","type":"text","value":false},
        "site":{"order":5,"text":"Follow https://e.invalid/me for more","type":"text","value":false},
        "other":{"order":6,"text":"Other","type":"group","value":""},
        "glow":{"order":7,"text":"Glow","type":"bool","value":true},
        "mode":{"order":8,"text":"Mode","type":"combo","value":"a","options":[{"label":"&lt;img src='http://e.invalid/c.png'&gt;A","value":"a"},{"label":"&lt;b&gt;B&lt;/b&gt;","value":"b"}]},
        "‎":{"order":9,"text":"<img src='https://e.invalid/a.png'>","type":"group","value":""},
        "late":{"order":10,"text":"Late","type":"bool","value":true}})";
    const QString solo = R"({"solo":{"order":1,"text":"Solo","type":"group","value":""},"one":{"order":2,"text":"One","type":"bool","value":true}})";
    if (!writeSteamRoot(steam, {steam}).isEmpty() ||
        !writeItem(steam, QStringLiteral("7001"), sceneItemWith(QStringLiteral("Page"), properties)).isEmpty() ||
        !writeItem(steam, QStringLiteral("7002"), sceneItemWith(QStringLiteral("Solo"), solo.toUtf8().constData())).isEmpty() ||
        !writeItem(steam, QStringLiteral("7003"), sceneItemWith(QStringLiteral("Words"), R"({"words":{"order":1,"text":"Only words"}})")).isEmpty() ||
        !writeItem(steam, QStringLiteral("7004"), sceneItemWith(QStringLiteral("Empty"), R"({"flat":{"order":1,"text":"Flat","type":"slider","value":1,"min":1,"max":1}})")).isEmpty()) {
        harnessFailure(std::string(goals) + ": the scene items could not be written");
        return;
    }
    LibraryManager library(scratchPath + QStringLiteral("/page-library"), 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    library.rescan();
    const QString item = steamItemFolder(steam) + QStringLiteral("/7001");
    const auto other = [&](const char* id) { return steamItemFolder(steam) + u'/' + QString::fromLatin1(id); };
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 4; }, kWaitMs) ||
        !library.select(item)) {
        harnessFailure(std::string(goals) + ": the scenes were never listed or could not be opened");
        return;
    }
    Unserved unserved(library, scratchPath + QStringLiteral("/page-screen-settings.json"));
    const auto view = loadPanel(engine, window, library, unserved.kscreen, unserved.daemon, unserved.applier);
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the panel did not load or was never laid out");
        return;
    }
    const auto entries = [&] {
        QList<QQuickItem*> out;
        collect<SettingsEntry>(view.get(), out);
        std::ranges::sort(out, {}, [](const QQuickItem* entry) { return entry->property("index").toInt(); });
        return out;
    };
    // Author text drawn as anything but plain text, by the text it holds.
    QStringList notPlain;
    // What each shown entry shows, top to bottom: its visible texts, an author's rule as "---".
    const auto page = [&] {
        settleEvents(window);
        QStringList out;
        for (QQuickItem* entry : entries()) {
            if (!entry->isVisible()) continue;
            QStringList parts;
            const bool label = entry->property("modelData").value<SettingsEntry>().kind == u"label";
            for (QQuickItem* child : allInheriting(entry, "QQuickItem")) {
                if (!child->isVisible()) continue;
                const QVariant text = child->property("text");
                if (child->inherits("QQuickText") && !text.toString().isEmpty()) {
                    parts.append(text.toString());
                    if (child->property("textFormat").toInt() != Qt::PlainText) notPlain.append(text.toString());
                } else if (label && child->inherits("QQuickRectangle") && child->height() == 1) {
                    parts.append(QStringLiteral("---"));
                }
            }
            out.append(parts.join(u' '));
        }
        return out.join(u" | ");
    };
    // The page's own note above the entries, or "" when none is shown.
    const auto note = [&] {
        settleEvents(window);
        for (QQuickItem* text : allInheriting(view.get(), "QQuickText")) {
            const QString said = text->property("text").toString();
            if (text->isVisible() && (said.startsWith(u"WallpaperX cannot offer") || said.startsWith(u"This wallpaper has no settings"))) return said;
        }
        return QString();
    };
    const auto clickHeading = [&] {
        for (QQuickItem* entry : entries()) {
            if (entry->property("modelData").value<SettingsEntry>().kind == u"group") {
                if (QQuickItem* heading = firstInheriting(entry, "QQuickAbstractButton")) {
                    return click(window, heading);
                }
            }
        }
        return false;
    };
    const QString start = page();
    const QString noteOnPage = note();
    const bool shownOn = library.setPropertyValue(QStringLiteral("scene.show"), true);
    const QString withSize = page();
    const QString body = QStringLiteral("--- Note site <img src='http://e.invalid/b.png'><b>x</b> | Follow for more | ");
    const QString rest = QStringLiteral("Other − | Glow | Mode <img src='http://e.invalid/c.png'>A | Settings − | Late");
    expect(start == QStringLiteral("Clock <i> − | Seconds | ") + body + rest && noteOnPage.isEmpty(),
           QStringLiteral("P4-10A: the page opens as [%1], note [%2]").arg(start, noteOnPage));
    expect(shownOn && withSize == QStringLiteral("Clock <i> − | Seconds | Size 0.50 | ") + body + rest,
           QStringLiteral("P4-10A: with Seconds on (taken %1) the page reads [%2]").arg(shownOn).arg(withSize));

    // GOAL: P4.259 -- a drop-down's entries show the author's option labels as plain text, markup
    //       decoded from entities shown as those characters, and the current option bold.
    // WHY-THIS-SHAPE: the popup is opened so its delegates exist; an entry's label is read for its
    //       textFormat as well as its text, since the text alone is the same plain or rich.
    // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/style/ItemDelegate.qml, its text's `textFormat:
    //       Text.PlainText` deleted -> red, "P4.259: the drop-down's entries read [<img src='http://e.invalid/c.png'>A/format 2";
    //       app/qml/style/ComboBox.qml, the entry's `font.weight` line deleted -> red, "A/format 0 |".
    QQuickItem* combo = nullptr;
    for (QQuickItem* entry : entries()) {
        for (QQuickItem* c : allInheriting(entry, "QQuickComboBox")) {
            if (c->isVisible()) combo = c;
        }
    }
    QObject* popup = combo ? combo->property("popup").value<QObject*>() : nullptr;
    QStringList options;
    if (popup == nullptr || !QMetaObject::invokeMethod(popup, "open")) {
        expect(false, QStringLiteral("P4.259: the page has no drop-down whose list can be opened"));
    } else {
        QQuickItem* list = popup->property("contentItem").value<QQuickItem*>();
        const auto optionTexts = [&] {
            QList<QQuickItem*> out;
            for (QQuickItem* delegate : list ? allInheriting(list, "QQuickItemDelegate") : QList<QQuickItem*>{}) {
                if (QQuickItem* label = delegate->property("contentItem").value<QQuickItem*>(); label && label->inherits("QQuickText")) out.append(label);
            }
            return out;
        };
        if (!waitUntil([&] { return settleEvents(window) && optionTexts().size() == 2; }, kWaitMs)) {
            expect(false, QStringLiteral("P4.259: the open drop-down never showed its two entries (%1 found, %2 options, popup visible %3)")
                              .arg(optionTexts().size()).arg(combo->property("count").toInt()).arg(popup->property("visible").toBool()));
        } else {
            for (QQuickItem* label : optionTexts()) {
                options.append(label->property("text").toString() + QStringLiteral("/format %1").arg(label->property("textFormat").toInt()) +
                               (label->property("font").value<QFont>().bold() ? QStringLiteral("/bold") : QString()));
            }
        }
        QMetaObject::invokeMethod(popup, "close");
        settleEvents(window);
    }
    expect(options == QStringList{QStringLiteral("<img src='http://e.invalid/c.png'>A/format 0/bold"), QStringLiteral("<b>B</b>/format 0")},
           QStringLiteral("P4.259: the drop-down's entries read [%1]").arg(options.join(u" | ")));

    const bool clicked = clickHeading();
    const QString closed = page();
    clickHeading();
    const QString reopened = page();
    expect(clicked && closed == QStringLiteral("Clock <i> + | ") + rest && reopened == withSize,
           QStringLiteral("P4-10A: closing Clock reads [%1], opening it again [%2]").arg(closed, reopened));

    // GOAL: P4.260 -- a closed group stays closed across a rescan that changes the same item, and is open
    //       again once another wallpaper has been chosen and this one chosen back.
    // WHY-THIS-SHAPE: the rescan changes the item's title and waits for the chosen wallpaper to carry it,
    //       so the page has provably been handed a new wallpaper; a rescan of identical files might
    //       change nothing the page sees. A wait that never sees the title fails rather than passing.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: `onGroupsKeyChanged` made
    //       `onChosenChanged` -> red, "P4.260: after a rescan (seen 1) the closed page reads [Clock <i> −"; the reset line
    //       deleted -> red, "P4.260: another wallpaper reads [Solo +".
    clickHeading();
    const QString closedAgain = page();
    const bool rewritten = writeItem(steam, QStringLiteral("7001"), sceneItemWith(QStringLiteral("Page 2"), properties)).isEmpty();
    library.rescan();
    const bool rescanned = rewritten && waitUntil([&] { return library.selectedWallpaper().title == u"Page 2"; }, kWaitMs);
    const QString afterRescan = page();
    const bool away = library.select(other("7002"));
    const QString soloPage = page();
    const bool back = library.select(item);
    const QString afterReturn = page();
    expect(rescanned && closedAgain == closed && afterRescan == closedAgain,
           QStringLiteral("P4.260: after a rescan (seen %1) the closed page reads [%2], was [%3]").arg(rescanned).arg(afterRescan, closedAgain));
    expect(away && back && soloPage == u"Solo − | One" && afterReturn.startsWith(u"Clock <i> − | Seconds"),
           QStringLiteral("P4.260: another wallpaper reads [%1], and this one chosen back [%2]").arg(soloPage, afterReturn));

    // GOAL: P4.261 -- with no setting entry on its page, a scene that declares no setting says it has
    //       none of its own, one whose declared settings are all left out says they cannot be offered.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, reverted: `declaresSettings ?` negated -> red, "P4.261: a
    //       scene of labels notes [WallpaperX cannot offer".
    const bool words = library.select(other("7003"));
    const QString wordsNote = note();
    const bool empty = library.select(other("7004"));
    const QString emptyNote = note();
    expect(words && wordsNote == u"This wallpaper has no settings of its own." && empty && emptyNote == u"WallpaperX cannot offer this wallpaper's settings.",
           QStringLiteral("P4.261: a scene of labels notes [%1], one with its settings left out [%2]").arg(wordsNote, emptyNote));
    library.select(item);
    library.resetPropertyValues();

    // GOAL: P4.259 -- no author text on the page (heading, label line) is drawn as anything but plain text.
    // CONTROL: app/qml/style/Label.qml, control_batch.sh 2026-12-20, reverted: its `textFormat: Text.PlainText` deleted -> red,
    //       "P4.259: author text drawn other than as plain text: [Clock <i>".
    expect(notPlain.isEmpty(), QStringLiteral("P4.259: author text drawn other than as plain text: [%1]").arg(notPlain.join(u" | ")));
}

// S15.1260: each kind of control of a scene's settings, used as the user does.
void controlsWrite(QQmlEngine& engine, QQuickWindow& window, const QString& scratchPath) {
    const QString steam = scratchPath + QStringLiteral("/controls-steam");
    const char* properties = R"({
        "size":{"order":1,"text":"Size","type":"slider","value":0.5,"min":0,"max":1,"step":0.01},
        "glow":{"order":2,"text":"Glow","type":"bool","value":true},
        "mode":{"order":3,"text":"Mode","type":"combo","value":"a","options":[{"label":"Alpha","value":"a"},{"label":"Beta","value":"b"}]},
        "words":{"order":4,"text":"Words","type":"textinput","value":"Hi"}})";
    if (!writeSteamRoot(steam, {steam}).isEmpty() ||
        !writeItem(steam, QStringLiteral("8001"), sceneItemWith(QStringLiteral("Controls"), properties)).isEmpty()) {
        harnessFailure("S15.1260: the scene item could not be written");
        return;
    }
    LibraryManager library(scratchPath + QStringLiteral("/controls-library"), 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 1; }, kWaitMs) ||
        !library.select(steamItemFolder(steam) + QStringLiteral("/8001"))) {
        harnessFailure("S15.1260: the scene was never listed or could not be opened");
        return;
    }
    Unserved unserved(library, scratchPath + QStringLiteral("/controls-screen-settings.json"));
    const auto view = loadPanel(engine, window, library, unserved.kscreen, unserved.daemon, unserved.applier);
    if (!view || !settleEvents(window)) {
        notVerified("S15.1260", "the panel did not load or was never laid out");
        return;
    }
    const auto value = [&](const char* key) { return library.propertyValues().value(QStringLiteral("scene.") + QString::fromLatin1(key)); };
    // The shown control of `className` in the row named `row`.
    const auto control = [&](const char* row, const char* className) -> QQuickItem* {
        QQuickItem* in = rowNamed(view.get(), QString::fromLatin1(row));
        for (QQuickItem* item : in ? allInheriting(in, className) : QList<QQuickItem*>{}) {
            if (item->isVisible()) return item;
        }
        return nullptr;
    };

    // GOAL: S15.1260 -- a slider, a switch, a choice and a text field each change the wallpaper's setting as they are used, the text
    //       with every letter typed; Reset puts all of them back, in the panel as in the library.
    // WHY-THIS-SHAPE: real presses and keys, the choice taken from its opened list, so a control that is drawn but not wired is red.
    //       The text is read before the field loses the focus, since one sent only then was lost when the panel moved on.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: the slider's onMoved made `{}` -> red,
    //       "S15.1260: used, they hold size 0.5"; the switch's onToggled made `{}` -> red, "glow true"; the choice's onActivated made
    //       `{}` -> red, "mode a"; the text's onTextEdited made onEditingFinished -> red, "words Hi,"; the button's onClicked made
    //       `{}` -> red, "S15.1260: after Reset they hold size 0.8".
    QQuickItem* size = control("Size", "QQuickSlider");
    QQuickItem* glow = control("Glow", "QQuickSwitch");
    QQuickItem* mode = control("Mode", "QQuickComboBox");
    QQuickItem* words = control("Words", "QQuickTextField");
    if (!size || !glow || !mode || !words) {
        expect(false, QStringLiteral("S15.1260: the page shows a slider %1, a switch %2, a choice %3 and a text field %4").arg(size != nullptr).arg(glow != nullptr).arg(mode != nullptr).arg(words != nullptr));
        return;
    }
    click(window, size);
    QTest::mouseClick(&window, Qt::LeftButton, {}, size->mapToScene(QPointF(size->width() * 0.75, size->height() / 2)).toPoint());
    settleEvents(window);
    click(window, glow);
    click(window, mode);
    QObject* popup = mode->property("popup").value<QObject*>();
    QQuickItem* list = popup ? popup->property("contentItem").value<QQuickItem*>() : nullptr;
    const auto beta = [&]() -> QQuickItem* { return list ? buttonNamed(list, QStringLiteral("Beta")) : nullptr; };
    const bool listed = waitUntil([&] { return popup && popup->property("opened").toBool() && beta() && settleEvents(window); }, kWaitMs);
    if (listed) {
        QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(beta()));
        settleEvents(window);
    }
    click(window, words);
    QTest::keyClick(&window, Qt::Key_End);
    type(window, QStringLiteral("!"));
    const QVariant afterOne = value("words");
    type(window, QStringLiteral("?"));
    const auto held = [&] {
        return QStringLiteral("size %1, glow %2, mode %3, words %4").arg(std::round(value("size").toDouble() * 10) / 10).arg(value("glow").toBool() ? QStringLiteral("true") : QStringLiteral("false"), value("mode").toString(), value("words").toString());
    };
    const QString used = held();
    expect(used.startsWith(u"size 0.") && value("size").toDouble() > 0.6 && used.endsWith(u"glow false, mode b, words Hi!?") && afterOne == QVariant(QStringLiteral("Hi!")),
           QStringLiteral("S15.1260: used, they hold %1, and after the first letter words %2").arg(used, afterOne.toString()));
    click(window, buttonNamed(view.get(), QStringLiteral("Reset to defaults")));
    const QString after = held();
    const QString seen = QStringLiteral("%1 %2 %3 %4").arg(size->property("value").toDouble()).arg(glow->property("checked").toBool()).arg(mode->property("displayText").toString(), words->property("text").toString());
    expect(after == u"size 0.5, glow true, mode a, words Hi" && seen == u"0.5 1 Alpha Hi",
           QStringLiteral("S15.1260: after Reset they hold %1, and the panel shows [%2]").arg(after, seen));
}

// S15.1251, S15.1252, S15.1253: the panel with screens, a daemon and a desktop to set them on.
void panelOnScreens(QQmlEngine& engine, QQuickWindow& window, const QString& scratchPath) {
    constexpr const char* goals = "S15.1251-S15.1253 (the panel with a screen chosen)";
    const QString dir = scratchPath + QStringLiteral("/on-screens");
    const QString ocean = dir + QStringLiteral("/ocean");
    const QString river = dir + QStringLiteral("/river");
    if (!writeFolder(ocean, planEntriesWith(QByteArray(kPlanManifest), soundVideo())).isEmpty() ||
        !writeFolder(river, planEntriesWith(titled("River"), soundVideo())).isEmpty() ||
        !writeFolder(dir + QStringLiteral("/fort"), {{QStringLiteral("wallpaper.json"), "hello"}}).isEmpty()) {
        harnessFailure(std::string(goals) + ": the wallpaper folders could not be written");
        return;
    }
    FakeKScreen screens(QStringLiteral("io.wallpaperx.test.KScreen.panel"));
    screens.config = configOf({output({.name = QStringLiteral("DP-1"), .id = 1}), output({.name = QStringLiteral("DP-2"), .id = 2, .x = qlonglong(1920)}),
                               output({.name = QStringLiteral("DP-3"), .id = 3, .x = qlonglong(3840)})});
    screens.edids = {{1, edidNamed("M27Q P")}, {2, edidNamed("M27Q P")}, {3, edidNamed("Studio %2")}};
    CallLog log;
    FakeDaemon daemonFake(QStringLiteral("io.wallpaperx.test.Daemon.panel"), &log);
    daemonFake.outputs = {{QStringLiteral("DP-1"), 0}, {QStringLiteral("DP-2"), 1}};
    FakeShell shellFake(QStringLiteral("io.wallpaperx.test.PlasmaShell.panel"), &log);
    shellFake.state.order = {QStringLiteral("DP-1"), QStringLiteral("DP-2")};
    shellFake.state.desktops = QJsonArray{plasmaDesktop(0, 0, "A"), plasmaDesktop(1, 1, "A")};
    if (const QString fault = screens.start() + daemonFake.start() + shellFake.start(); !fault.isEmpty()) {
        notVerified(goals, "the stand-ins could not stand up: " + fault.toStdString());
        return;
    }
    LibraryManager library(dir, 30);
    KScreenClient kscreen(dbusSource(screens.service()));
    DaemonClient daemon(QDBusConnection::sessionBus(), daemonFake.service(), DaemonTimeouts{2000, 1500});
    PlasmaController plasma(QDBusConnection::sessionBus(), shellFake.service(), 2000);
    ApplyController applier(kscreen, library, daemon, plasma, scratchPath + QStringLiteral("/on-screens-settings.json"));
    daemon.refresh();
    kscreen.refresh();
    if (!waitUntil([&] { return daemon.state() == DaemonClient::State::Ready && kscreen.screenName(QStringLiteral("DP-2")) == u"M27Q P (2)" &&
                                  kscreen.screenName(QStringLiteral("DP-3")) == u"Studio %2"; }, kWaitMs) ||
        !kscreen.select(QStringLiteral("DP-1"))) {
        harnessFailure(std::string(goals) + ": the three screens and the daemon's status never came");
        return;
    }
    const auto view = loadPanel(engine, window, library, kscreen, daemon, applier, false);
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the panel did not load or was never laid out");
        return;
    }
    // Every text the panel showed at a state asked about, for the connectors looked for at the end.
    QStringList everShown;
    const auto texts = [&] {
        settleEvents(window);
        everShown.append(textsUnder(view.get()));
        return everShown.back();
    };
    const auto shows = [&](const QString& text) { return texts().split(u'|').contains(text); };

    // GOAL: S15.1252 -- with nothing opened, the panel says what the chosen screen has, by the screen's name: not known yet, nothing of
    //       WallpaperX's, a file the library does not have (only named while the library is still being read), or a wallpaper that
    //       can no longer be set. A "%2" in a screen's name and a "%1" in a title stay. The screen's own settings are there in each case, and no Set button.
    // WHY-THIS-SHAPE: `shown` is given as Main.qml gives it, one case after another in one panel, so each sentence is also seen to
    //       leave; the library is read only after the first of them, which is what tells the "only named" case.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: the `root.library.state ===
    //       LibraryManager.Ready` test taken out -> red, "S15.1252: a file, the library not read yet: the panel"; `root.shownKnown ?`
    //       made `true ?` -> red, "S15.1252: not known yet: the panel"; the one-pass replace made
    //       `.arg(root.screenName).arg(onScreen.title)` -> red, "S15.1252: a screen named with a marker: the panel"; the usable test
    //       taken out -> red, "S15.1252: one that can no longer be set: the panel"; the screen's settings shown only for a usable
    //       wallpaper -> red, "its settings 0".
    const auto states = [&](const char* what, const QVariantMap& onScreen, bool known, const QString& sentence) {
        const QString name = kscreen.screenName(kscreen.selectedOutput());
        view->setProperty("shown", onScreen.isEmpty() ? QVariantMap{} : QVariantMap{{kscreen.selectedOutput(), onScreen}});
        view->setProperty("shownKnown", known);
        const bool said = shows(sentence);
        const bool heading = shows(QStringLiteral("On ") + name);
        const QQuickItem* pause = rowNamed(view.get(), QStringLiteral("Pause"));
        const QQuickItem* set = buttonNamed(view.get(), QStringLiteral("Set on ") + name);
        expect(said && heading && pause && pause->isVisible() && !(set && set->isVisible()),
               QStringLiteral("S15.1252: %1: the panel says it %2, under the screen's name %3, its settings %4, a Set button %5; it reads [%6]")
                   .arg(QLatin1String(what)).arg(said).arg(heading).arg(pause && pause->isVisible()).arg(set && set->isVisible()).arg(texts()));
    };
    const QVariantMap file{{QStringLiteral("title"), QStringLiteral("Harbour %1.mp4")}};
    states("not known yet", {}, false, QStringLiteral("What M27Q P (1) shows is not known yet."));
    states("a file, the library not read yet", file, true, QStringLiteral("M27Q P (1) shows Harbour %1.mp4."));
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 3; }, kWaitMs)) {
        harnessFailure(std::string(goals) + ": the three wallpapers were never listed");
        return;
    }
    Wallpaper fort;
    for (const Wallpaper& w : library.wallpapers()) {
        if (!w.usable()) fort = w;
    }
    states("nothing of WallpaperX's", {}, true, QStringLiteral("M27Q P (1) shows nothing set by WallpaperX."));
    states("a file the library has not", file, true, QStringLiteral("M27Q P (1) shows Harbour %1.mp4, which is not in the library."));
    states("one that can no longer be set", {{QStringLiteral("title"), QStringLiteral("Old Fort")}, {QStringLiteral("listed"), QVariant::fromValue(fort)}}, true,
           QStringLiteral("M27Q P (1) still shows Old Fort, which WallpaperX can no longer set."));
    kscreen.select(QStringLiteral("DP-3"));
    states("a screen named with a marker", file, true, QStringLiteral("Studio %2 shows Harbour %1.mp4, which is not in the library."));
    kscreen.select(QStringLiteral("DP-1"));

    // GOAL: S15.1252 -- a wallpaper the panel took from the chosen screen is under "Showing now"; one opened from the library is not, and
    //       its preview is in the same place. One that cannot be used says so and why, with no Set button and no settings of its own.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-22, each alone, reverted: the heading's `root.opened ?` made
    //       `true ?` -> red, "S15.1252: taken from the screen the panel reads"; made `false ?` -> red, "S15.1252: opened, the panel
    //       says Showing now 1"; the heading hidden while opened -> red, "S15.1252: opened, the panel says Showing now 0 and its
    //       preview is at"; the reason's `root.chosen.problem` made "" -> red, "S15.1252: opened though it cannot be used".
    library.follow(ocean);
    view->setProperty("shown", QVariantMap{});
    const auto previewTop = [&] {
        for (const QQuickItem* item : allInheriting(view.get(), "QQuickItem")) {
            if (QLatin1String(item->metaObject()->className()).startsWith(QLatin1String("PreviewPicture")) && item->isVisible()) return topOf(item);
        }
        return -1.0;
    };
    const bool showing = shows(QStringLiteral("Showing now")) && shows(QStringLiteral("Ocean Waves"));
    const double taken = previewTop();
    expect(showing && taken >= 0, QStringLiteral("S15.1252: taken from the screen the panel reads [%1], its preview at %2").arg(texts()).arg(taken));
    library.clearSelection();
    view->setProperty("chosen", QVariant::fromValue(fort));
    view->setProperty("opened", true);
    const QString unusable = texts();
    expect(unusable.contains(QStringLiteral("WallpaperX cannot show this one|") + fort.problem) && !unusable.contains(QStringLiteral("Set on")) &&
               !unusable.contains(QStringLiteral("This wallpaper")) && unusable.contains(QStringLiteral("On M27Q P (1)")) && !fort.problem.isEmpty(),
           QStringLiteral("S15.1252: opened though it cannot be used, the panel reads [%1]").arg(unusable));
    if (!library.select(ocean) || !settleEvents(window)) {
        harnessFailure(std::string(goals) + ": ocean could not be opened");
        return;
    }
    const bool now = shows(QStringLiteral("Showing now"));
    expect(!now && shows(QStringLiteral("Ocean Waves")) && std::abs(previewTop() - taken) < 0.5,
           QStringLiteral("S15.1252: opened, the panel says Showing now %1 and its preview is at %2, not %3").arg(now).arg(previewTop()).arg(taken));

    // GOAL: S15.1253 -- top to bottom the panel has the Set button and "Set on every screen"; then the chosen screen's section, with how
    //       the wallpaper shows there and that screen's own settings; then "This wallpaper", its Reset at the right of that very line, and its settings.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-22, each alone, reverted: the screen's settings moved under the
    //       wallpaper's -> red, "S15.1253: from the top the panel has Set on M27Q P (1), Set on every screen, On M27Q P (1), Paused,
    //       Position, This wallpaper"; "Set on every screen" moved over the other -> red, "has Set on every screen, Set on M27Q P (1)"; and
    //       2026-12-20: Reset moved to a line under its heading -> red, "S15.1253: Reset is not on the line of".
    struct Part {
        const char* name;
        QQuickItem* item;
    };
    QQuickItem* set = buttonNamed(view.get(), QStringLiteral("Set on M27Q P (1)"));
    QQuickItem* own = textReading(view.get(), QStringLiteral("This wallpaper"));
    QQuickItem* reset = buttonNamed(view.get(), QStringLiteral("Reset to defaults"));
    const std::vector<Part> order{{"Set on M27Q P (1)", set},
                                  {"Set on every screen", buttonNamed(view.get(), QStringLiteral("Set on every screen"))},
                                  {"On M27Q P (1)", textReading(view.get(), QStringLiteral("On M27Q P (1)"))},
                                  {"Paused", rowNamed(view.get(), QStringLiteral("Paused"))},
                                  {"Position", rowNamed(view.get(), QStringLiteral("Position"))},
                                  {"Pause", rowNamed(view.get(), QStringLiteral("Pause"))},
                                  {"Frame rate", rowNamed(view.get(), QStringLiteral("Frame rate"))},
                                  {"Sound on this screen", rowNamed(view.get(), QStringLiteral("Sound on this screen"))},
                                  {"This wallpaper", own},
                                  {"Speed", rowNamed(view.get(), QStringLiteral("Speed"))}};
    if (std::ranges::any_of(order, [](const Part& part) { return part.item == nullptr || !part.item->isVisible(); }) || !reset) {
        expect(false, QStringLiteral("S15.1253: a part of the panel is missing; it reads [%1]").arg(texts()));
        return;
    }
    std::vector<Part> found = order;
    std::ranges::stable_sort(found, {}, [](const Part& part) { return topOf(part.item); });
    QStringList foundNames;
    QStringList wantedNames;
    for (const Part& part : found) foundNames.append(QString::fromLatin1(part.name));
    for (const Part& part : order) wantedNames.append(QString::fromLatin1(part.name));
    expect(foundNames == wantedNames, QStringLiteral("S15.1253: from the top the panel has %1").arg(foundNames.join(u", ")));
    const QRectF line = own->mapRectToScene(QRectF(0, 0, own->width(), own->height()));
    const QRectF button = reset->mapRectToScene(QRectF(0, 0, reset->width(), reset->height()));
    expect(button.top() <= line.center().y() && button.bottom() >= line.center().y() && button.left() >= line.left() && button.right() > line.center().x(),
           QStringLiteral("S15.1253: Reset is not on the line of \"This wallpaper\": it is at %1 to %2, the line at %3").arg(button.top()).arg(button.bottom()).arg(line.center().y()));

    // What the daemon was sent since `from`, but for its status: read once no Apply runs, whose later calls go only as its
    // earlier ones are answered, and after a status read sent last, which the bus brings it last.
    const auto sentSince = [&](qsizetype from) {
        settleEvents(window);
        if (!waitUntil([&] { return applier.applyState() != ApplyController::Progress::Working; }, kWaitMs)) {
            return QStringLiteral("(an Apply never ended)");
        }
        const qsizetype reads = daemonFake.named(QStringLiteral("GetStatus")).size();
        daemon.refresh();
        if (!waitUntil([&] { return daemonFake.named(QStringLiteral("GetStatus")).size() > reads; }, kWaitMs)) {
            return QStringLiteral("(its status was never read)");
        }
        QStringList out;
        for (const FakeCall& call : daemonFake.calls.mid(from)) {
            if (call.member == u"SetWallpaperWithProperties") {
                out.append(QStringLiteral("%1 on %2").arg(call.args.value(1).toString().section(u'/', -3, -3)).arg(call.args.value(2).toInt()));
            } else if (call.member == u"SetWallpaperProperties") {
                out.append(QStringLiteral("muted %1 on %2").arg(call.args.value(1).toMap().value(QStringLiteral("mute")).toBool()).arg(call.args.value(0).toInt()));
            } else if (call.member != u"GetStatus") {
                out.append(call.member);
            }
        }
        return out.join(u", ");
    };
    const auto settledApply = [&] { return waitUntil([&] { return applier.applyState() != ApplyController::Progress::Working; }, kWaitMs) && settleEvents(window); };
    const auto sound = [&] {
        QQuickItem* row = rowNamed(view.get(), QStringLiteral("Sound"));
        return row ? firstInheriting(row, "QQuickSwitch") : nullptr;
    };

    // GOAL: S15.1251 -- until it is set, an open wallpaper and any change to its settings reach no screen, and the panel says the
    //       screen keeps what it has. "Set on <screen>" sets it there; the button then reads "Set on <screen> again" and does send
    //       again. From then on a changed setting reaches that screen as it is made, and Reset sends the defaults. Another
    //       wallpaper opened after that reaches it no more than the first did.
    // WHY-THIS-SHAPE: graded by what the daemon stand-in was sent, whole and in order, not by the button's text; "nothing" is read once
    //       no Apply runs and after a status read made last, not after a pause: an Apply's own call goes out only after others
    //       are answered, and a status read alone overtook it.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: the button's onClicked made `{}` ->
    //       red, "S15.1251: Set sent []"; its `enabled` also asking for `!root.here` -> red, "S15.1251: Set again sent []"; its text
    //       without the "again" -> red, "S15.1251: Set sent [ocean on 0], and the button reads "Set on M27Q P (1)""; Reset's
    //       onClicked made `{}` -> red, "S15.1251: on the screen, Sound on sent [muted 0 on 0] and Reset []";
    //       the wallpaper's switches also calling `root.applier.apply()` -> red, "S15.1251: opened and changed but not set, the
    //       daemon was sent [ocean on 0" and "S15.1251: with River opened (1) and changed the daemon was sent [river on 0"; the
    //       line that a screen keeps its wallpaper worded otherwise -> red, "the panel says the screen keeps its own 0";
    //       app/daemon/apply_controller.cpp, sendLive() not called from propertyValuesChanged -> red, "S15.1251: on the screen,
    //       Sound on sent []".
    qsizetype from = daemonFake.calls.size();
    click(window, sound());
    const QString before = sentSince(from);
    const bool keeps = shows(QStringLiteral("M27Q P (1) keeps its wallpaper until you set this one."));
    expect(before.isEmpty() && keeps && library.propertyValues().value(QStringLiteral("mute")) == QVariant(false),
           QStringLiteral("S15.1251: opened and changed but not set, the daemon was sent [%1]; the panel says the screen keeps its own %2").arg(before).arg(keeps));
    library.resetPropertyValues();
    from = daemonFake.calls.size();
    click(window, set);
    const bool done = settledApply();
    const QString first = sentSince(from);
    expect(done && first == u"ocean on 0" && applier.applyState() == ApplyController::Progress::Done && set->property("text").toString() == u"Set on M27Q P (1) again",
           QStringLiteral("S15.1251: Set sent [%1], and the button reads \"%2\" (%3)").arg(first, set->property("text").toString(), applier.applyMessage()));
    const bool told = shows(QStringLiteral("Ocean Waves is on M27Q P (1).")) && shows(QStringLiteral("Changes to these settings reach M27Q P (1) as you make them."));
    from = daemonFake.calls.size();
    click(window, set);
    settledApply();
    const QString again = sentSince(from);
    expect(again == u"ocean on 0" && told, QStringLiteral("S15.1251: Set again sent [%1]; the panel had said it is there and followed %2").arg(again).arg(told));
    from = daemonFake.calls.size();
    click(window, sound());
    const auto sentProperties = [&](qsizetype count) {
        return waitUntil([&] { return daemonFake.calls.mid(from).size() >= count; }, 1000);
    };
    sentProperties(1);
    const QString live = sentSince(from);
    from = daemonFake.calls.size();
    click(window, reset);
    sentProperties(1);
    const QString back = sentSince(from);
    expect(live == u"muted 0 on 0" && back == u"muted 1 on 0", QStringLiteral("S15.1251: on the screen, Sound on sent [%1] and Reset [%2]").arg(live, back));
    from = daemonFake.calls.size();
    const bool openedRiver = library.select(river) && settleEvents(window);
    click(window, sound());
    const QString other = sentSince(from);
    expect(openedRiver && other.isEmpty() && set->property("text").toString() == u"Set on M27Q P (1)",
           QStringLiteral("S15.1251: with River opened (%1) and changed the daemon was sent [%2], and the button reads \"%3\"").arg(openedRiver).arg(other, set->property("text").toString()));

    // GOAL: S15.1253 -- the panel calls a screen by the name the rest of the window does, in every sentence and button, and by the one
    //       chosen now; its connector never shows.
    // CONTROL: app/qml/WallpaperPanel.qml, control_batch.sh 2026-12-20, each alone, reverted: `screenName` read once, as the panel is
    //       made -> red, "S15.1253: with the other screen chosen the button reads "Set on M27Q P (1)""; the line that changes reach
    //       the screen given `root.output` -> red, "S15.1253: the panel showed a connector".
    // COVERAGE-ASSERT: the texts of at least 20 states were read, Set, its progress and its result among them.
    const bool otherScreen = kscreen.select(QStringLiteral("DP-2")) && settleEvents(window);
    texts();
    expect(otherScreen && set->property("text").toString() == u"Set on M27Q P (2)" && shows(QStringLiteral("On M27Q P (2)")),
           QStringLiteral("S15.1253: with the other screen chosen the button reads \"%1\" and the panel [%2]").arg(set->property("text").toString(), texts()));
    QStringList connectors;
    for (const QString& state : std::as_const(everShown)) {
        if (state.contains(QStringLiteral("DP-"))) connectors.append(state);
    }
    expect(connectors.isEmpty() && everShown.size() >= 20,
           QStringLiteral("S15.1253: the panel showed a connector in %1 of %2 states: [%3]").arg(connectors.size()).arg(everShown.size()).arg(connectors.value(0)));
}

} // namespace

int main(int argc, char* argv[]) {
    wallpaperx::testing::g_testName = "library_view";
    // Before the QGuiApplication, whose platform theme may connect to the session bus.
    if (const auto refused = refuseUnlessUnderDbusRunSession()) {
        return *refused;
    }
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        notVerified(kGoals, "no temporary folder could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    isolateXdg(scratch.path());
    // Set here, not only by ctest: a run by hand must never open a window on the desktop.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    g_qtHandler = qInstallMessageHandler(skipWithoutPlatform);
    QGuiApplication app(argc, argv);
    qInstallMessageHandler(g_qtHandler);
    if (const auto refused = refuseUnlessPrivateBus()) {
        return *refused;
    }

    const QString dir = scratch.path() + QStringLiteral("/lib #?% é");
    const QString ocean = dir + QStringLiteral("/ocean");
    // A video with sound, so the panel offers its sound controls (S15.473), and a float other
    // than speed and volume, shown as a number (S15.482).
    OrderedJson oceanManifest = planManifest();
    oceanManifest["properties"]["zoom"] = OrderedJson::parse(R"({"type": "float", "default": 1.25, "min": 0.0, "max": 4.0, "label": "Zoom"})");
    if (!writeFolder(ocean, planEntriesWith(jsonBytes(oceanManifest), soundVideo())).isEmpty() ||
        !writeFolder(dir + QStringLiteral("/broken"), {{QStringLiteral("wallpaper.json"), "hello"}}).isEmpty()) {
        harnessFailure("the library folder could not be built");
        static_cast<void>(wallpaperx::testing::reportHarnessFaults("in this test file's fixtures, not in the app"));
        return 1;
    }
    auto library = std::make_unique<LibraryManager>(dir, 30);
    auto importer = std::make_unique<Importer>(scratch.path() + QStringLiteral("/drop"), dir, 30);
    library->rescan();
    if (!waitUntil([&] { return library->state() == LibraryManager::State::Ready && library->wallpapers().size() == 2; }, kWaitMs)) {
        expect(false, QStringLiteral("the library never listed its two wallpapers; state %1").arg(int(library->state())));
    } else {
        QQuickWindow window;
        window.resize(1000, 700);
        QQmlEngine engine;
        engine.addImageProvider(QString::fromLatin1(kPreviewProviderId), new PreviewImageProvider);
        window.show();
        if (!QTest::qWaitForWindowExposed(&window)) {
            notVerified(kGoals, "the offscreen window was never exposed, so no click can reach it");
        } else {
            runPhase("grid", [&] { grid(engine, window, *library, *importer, ocean); });
            runPhase("detail", [&] { detail(engine, window, *library, ocean, scratch.path()); });
            runPhase("busyGrid", [&] { busyGrid(engine, window, scratch.path()); });
            runPhase("tabsAndSearch", [&] { tabsAndSearch(engine, window, scratch.path()); });
            runPhase("comeWhileFiltered", [&] { comeWhileFiltered(engine, window, scratch.path()); });
            runPhase("favouritesAndOrder", [&] { favouritesAndOrder(engine, window, scratch.path()); });
            runPhase("searchBox", [&] { searchBox(engine, window, scratch.path()); });
            runPhase("narrowTabs", [&] { narrowTabs(engine, window, scratch.path()); });
            runPhase("pageScrolls", [&] { pageScrolls(engine, window, scratch.path()); });
            runPhase("whileReading", [&] { whileReading(engine, window, scratch.path()); });
            runPhase("emptyPageInReach", [&] { emptyPageInReach(engine, window, scratch.path()); });
            runPhase("importerViews", [&] { importerViews(engine, window, scratch.path()); });
            runPhase("positionControls", [&] { positionControls(engine, window, scratch.path()); });
            runPhase("sourceProblems", [&] { sourceProblems(engine, window, scratch.path()); });
            runPhase("animatedPreviews", [&] { animatedPreviews(engine, window, scratch.path()); });
            runPhase("blackLedPreviews", [&] { blackLedPreviews(scratch.path()); });
            runPhase("panelPreview", [&] { panelPreview(engine, window, scratch.path()); });
            runPhase("sliderRows", [&] { sliderRows(engine, window, scratch.path()); });
            runPhase("stageClearOfLogo", [&] { stageClearOfLogo(engine, window); });
            runPhase("scenePage", [&] { scenePage(engine, window, scratch.path()); });
            runPhase("controlsWrite", [&] { controlsWrite(engine, window, scratch.path()); });
            runPhase("panelOnScreens", [&] { panelOnScreens(engine, window, scratch.path()); });
        }
    }
    runPhase("previewAgain", [&] { previewAgain(scratch.path()); });
    importer.reset();
    library.reset();
    // No import may still be writing into the scratch folder when it is removed.
    static_cast<void>(QThreadPool::globalInstance()->waitForDone(30000));

    const bool failed = wallpaperx::testing::reportCheckFailures();
    const bool faulted = wallpaperx::testing::reportHarnessFaults("in this test file or its fixtures, not in the app");
    if (failed || faulted) {
        return 1;
    }
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
