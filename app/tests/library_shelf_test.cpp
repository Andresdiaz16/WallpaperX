// SPDX-License-Identifier: GPL-3.0-or-later

// app/library_shelf.cpp over a real library folder and a stand-in for the daemon on the private bus: the four orders,
// and what is kept in library.json between starts. The heart, the tab and the sort list are app_library_view's.
// Goals S15.1314-S15.1317 and S15.1373 in GOALS.md.

#include "daemon_client.h"
#include "fake_kscreen.h"
#include "fake_wallpaperx.h"
#include "library_manager.h"
#include "library_shelf.h"
#include "we_fixtures.h"
#include "wpx_fixtures.h"

#include <QCoreApplication>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>

#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::notVerified;

namespace {

constexpr const char* kGoals = "S15.1314-S15.1317, S15.1373";
constexpr int kWaitMs = 5000;

using Order = LibraryShelf::Order;

// The shelf's wallpapers, in the order a view shows them.
QString shown(LibraryShelf& shelf) {
    QAbstractItemModel* const model = shelf.model();
    const int role = model->roleNames().key("modelData", -1);
    QStringList out;
    for (int row = 0; row < model->rowCount(); ++row) {
        out.append(model->data(model->index(row, 0), role).value<Wallpaper>().displayTitle());
    }
    return out.join(u", ");
}

// When `path` was created, as the file system says; nothing where it does not.
std::optional<qint64> bornNs(const QString& path) {
    struct statx st {};
    if (::statx(AT_FDCWD, QFile::encodeName(path).constData(), 0, STATX_BTIME, &st) != 0 || !(st.stx_mask & STATX_BTIME)) {
        return std::nullopt;
    }
    return qint64(st.stx_btime.tv_sec) * 1'000'000'000 + st.stx_btime.tv_nsec;
}

// A library of a scene, two videos and a picture, and a daemon with two screens showing nothing. Created in the order Birch,
// Aspen, Cedar, Dahlia, and last modified in the opposite one.
struct Setting {
    explicit Setting(const QString& name, const QString& scratch)
        : root(scratch + u'/' + name), dir(root + QStringLiteral("/library")), steam(root + QStringLiteral("/steam")),
          file(root + QStringLiteral("/state/wallpaperx/library.json")), daemonFake(QStringLiteral("io.wallpaperx.test.Shelf.") + name, nullptr) {}

    // Empty, or what the test itself could not do.
    QString start() {
        OrderedJson picture = planManifest();
        picture["type"] = "static";
        picture["title"] = "Birch";
        picture.erase("properties");
        const std::pair<const char*, std::function<QString()>> made[] = {
            {"Birch", [&] { return writeFolder(path("Birch"), planEntries(jsonBytes(picture))); }},
            {"Aspen", [&] { return writeFolder(path("Aspen"), planEntries(titled("Aspen"))); }},
            {"Cedar", [&] { return writeItem(steam, QStringLiteral("Cedar"), sceneItem(QStringLiteral("Cedar"))); }},
            {"Dahlia", [&] { return writeFolder(path("Dahlia"), planEntries(titled("Dahlia"))); }},
        };
        if (const QString why = writeSteamRoot(steam, {steam}); !why.isEmpty()) return why;
        for (const auto& [name, make] : made) {
            // Past the tick of the file system's clock; that they did differ is checked where it matters.
            QThread::msleep(20);
            if (const QString why = make(); !why.isEmpty()) return why;
        }
        time_t modified = 2'000'000'000;
        for (const auto& [name, make] : made) {
            const timeval times[2] = {{modified, 0}, {modified, 0}};
            if (::utimes(QFile::encodeName(path(name)).constData(), times) != 0) return QStringLiteral("a folder's time could not be set");
            modified -= 1000;
        }
        daemonFake.outputs = {{QStringLiteral("DP-1"), 0}, {QStringLiteral("DP-2"), 1}};
        if (const QString why = daemonFake.start(); !why.isEmpty()) return why;
        library = std::make_unique<LibraryManager>(dir, 30, 200, LibraryManager::Watching::Inotify, 2000, QStringList{steam});
        library->rescan();
        if (!waitUntil([&] { return library->state() == LibraryManager::State::Ready && library->wallpapers().size() == 4; }, kWaitMs)) {
            return QStringLiteral("the four wallpapers were never listed");
        }
        daemon = std::make_unique<DaemonClient>(QDBusConnection::sessionBus(), daemonFake.service(), DaemonTimeouts{2000, 1500});
        return read() ? QString() : QStringLiteral("the stand-in's status was never read");
    }
    QString path(const char* name) const {
        const QString title = QString::fromLatin1(name);
        return title == u"Cedar" ? steamItemFolder(steam) + u'/' + title : dir + u'/' + title;
    }
    // The app's own copy of the daemon's status, as it stands now.
    bool read() {
        const qsizetype asked = daemonFake.named(QStringLiteral("GetStatus")).size();
        daemon->refresh();
        const auto want = [&] {
            const QVariantMap has = daemon->screenWallpapers();
            for (const auto& [connector, id] : daemonFake.outputs.asKeyValueRange()) {
                if (has.value(connector).toMap().value(QStringLiteral("path")).toString() != daemonFake.screens.value(id).path) return false;
            }
            return true;
        };
        return waitUntil([&] { return daemonFake.named(QStringLiteral("GetStatus")).size() > asked && daemon->state() == DaemonClient::State::Ready && want(); }, kWaitMs);
    }
    // The daemon shows `name` on `screen` from now on, and the app has read that. A later millisecond than all before it.
    bool put(int screen, const char* name) {
        pump(3);
        daemonFake.wallpapers.insert(screen);
        const QString folder = path(name);
        const bool scene = folder.startsWith(steam);
        daemonFake.screens.insert(screen, FakeDaemon::Shown{scene ? QStringLiteral("scene") : QStringLiteral("video"),
                                                           scene ? folder : folder + QStringLiteral("/assets/video.mp4"), {}});
        return read();
    }
    std::unique_ptr<LibraryShelf> shelf(const DaemonClient& of) { return std::make_unique<LibraryShelf>(*library, of, file); }

    QString root;
    QString dir;
    QString steam;
    QString file;
    FakeDaemon daemonFake;
    std::unique_ptr<LibraryManager> library;
    std::unique_ptr<DaemonClient> daemon;
    // A daemon that is not running.
    DaemonClient away{QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.Daemon.unowned")};
};

void orders(const QString& scratch) {
    Setting s(QStringLiteral("orders"), scratch);
    if (const QString why = s.start(); !why.isEmpty()) {
        fault("S15.1314, S15.1315", why);
        return;
    }
    const auto shelf = s.shelf(*s.daemon);

    // GOAL: S15.1314 -- by Name the library is in the order of the titles; by Recently added the folder created last comes first,
    //       whenever it was last changed; by Kind scenes come first, then videos, then pictures, each by name.
    // WHY-THIS-SHAPE: created and last modified in opposite orders, since folders written one after another by a test agree in
    //       both, and a list by the modification time would pass.
    // CONTROL: app/library_shelf.cpp, control_batch.sh 2026-12-22, each alone, reverted: arrange()'s RecentlyAdded sorted by
    //       std::ranges::less -> red, "S15.1314: by Recently added"; kindRank() giving a video 0 and a scene 1 -> red, "S15.1314: by
    //       Kind"; app/library/wpx_package.cpp, createdNs() always giving `stampFrom(st).modifiedNs` -> red, "S15.1314: by Recently
    //       added".
    const QString byName = shown(*shelf);
    expect(byName == u"Aspen, Birch, Cedar, Dahlia", QStringLiteral("S15.1314: by Name the library is [%1]").arg(byName));
    const auto birch = bornNs(s.path("Birch")), aspen = bornNs(s.path("Aspen")), cedar = bornNs(s.path("Cedar")), dahlia = bornNs(s.path("Dahlia"));
    if (!birch || !aspen || !cedar || !dahlia) {
        notVerified("S15.1314 (Recently added)", "this file system does not say when a folder was created");
    } else if (!(*birch < *aspen && *aspen < *cedar && *cedar < *dahlia)) {
        harnessFailure("S15.1314: the four folders were not created one after another");
    } else {
        shelf->setOrder(Order::RecentlyAdded);
        const QString byAdded = shown(*shelf);
        expect(byAdded == u"Dahlia, Cedar, Aspen, Birch", QStringLiteral("S15.1314: by Recently added the library is [%1]").arg(byAdded));
    }
    shelf->setOrder(Order::Kind);
    const QString byKind = shown(*shelf);
    expect(byKind == u"Cedar, Aspen, Dahlia, Birch", QStringLiteral("S15.1314: by Kind the library is [%1]").arg(byKind));

    // GOAL: S15.1315 -- by Recently set the wallpapers on the screens come first, then the others, each the one set last first, then
    //       those never set, by name. One set moves to the top at once, one set again where it already shows included.
    // WHY-THIS-SHAPE: one step after another on one shelf, whoever set it, read off the daemon's status; in the last step a wallpaper
    //       off the screens was set later than one on them, which only "on a screen first" puts in that order.
    // CONTROL: app/library_shelf.cpp, control_batch.sh 2026-12-22, each alone, reverted: the sort key without
    //       `m_onScreens.contains(...)` -> red, "S15.1315: with Birch in Dahlia's place"; statusChanged's arrange() not called ->
    //       red, "S15.1315: with Cedar on a screen"; follow() not dating what comes to a screen -> red, "S15.1315: with Dahlia in
    //       Cedar's place"; noteSet() made to do nothing -> red, "S15.1315: with Dahlia set again".
    shelf->setOrder(Order::RecentlySet);
    const auto step = [&](const char* what, bool done, const char* wanted) {
        const QString is = shown(*shelf);
        expect(done && is == QLatin1String(wanted), QStringLiteral("S15.1315: %1 (done %2) the library is [%3], not [%4]").arg(QLatin1String(what)).arg(done).arg(is, QLatin1String(wanted)));
    };
    step("with nothing ever set", true, "Aspen, Birch, Cedar, Dahlia");
    step("with Cedar on a screen", s.put(0, "Cedar"), "Cedar, Aspen, Birch, Dahlia");
    step("with Dahlia in Cedar's place", s.put(0, "Dahlia"), "Dahlia, Cedar, Aspen, Birch");
    step("with Aspen on the other screen", s.put(1, "Aspen"), "Aspen, Dahlia, Cedar, Birch");
    pump(3);
    shelf->noteSet(s.path("Dahlia"), QStringLiteral("DP-1"));
    step("with Dahlia set again", true, "Dahlia, Aspen, Cedar, Birch");
    step("with Birch in Dahlia's place", s.put(0, "Birch"), "Birch, Aspen, Dahlia, Cedar");

    // GOAL: S15.1373 -- a wallpaper set on every screen is listed once by Recently set, first, and kept as set once.
    // WHY-THIS-SHAPE: noted for each screen, as ApplyController::wallpaperSet is said for each, once the daemon shows it on both;
    //       the file is read too, as an entry of it for each screen would show in no list and grow with every Set.
    // CONTROL: test7b-kit, control_batch.sh 2026-12-22, app/library_shelf.cpp noteSet() also dating `filePath + connector`, reverted
    //       -> red here alone, "S15.1373: with Cedar set on both screens".
    const bool everywhere = s.put(0, "Cedar") && s.put(1, "Cedar");
    pump(3);
    shelf->noteSet(s.path("Cedar"), QStringLiteral("DP-1"));
    shelf->noteSet(s.path("Cedar"), QStringLiteral("DP-2"));
    const QString is = shown(*shelf);
    QStringList kept = QJsonDocument::fromJson(readBytes(s.file).value_or(QByteArray())).object().value(QStringLiteral("set")).toObject().keys();
    QStringList want{s.path("Aspen"), s.path("Birch"), s.path("Cedar"), s.path("Dahlia")};
    kept.sort();
    want.sort();
    expect(everywhere && is == u"Cedar, Birch, Dahlia, Aspen" && kept == want,
           QStringLiteral("S15.1373: with Cedar set on both screens (done %1) the library is [%2], and library.json dates [%3]")
               .arg(everywhere).arg(is, kept.join(u", ")));
}

void kept(const QString& scratch) {
    Setting s(QStringLiteral("kept"), scratch);
    if (const QString why = s.start(); !why.isEmpty()) {
        fault("S15.1316", why);
        return;
    }
    const QString gone = s.dir + QStringLiteral("/Unplugged");
    QStringList marked{s.path("Aspen"), s.path("Cedar"), gone};
    marked.sort();

    // GOAL: S15.1316 -- the favourites, the order chosen and when each wallpaper was set are as the user left them at the next start:
    //       with the daemon not running, and with it still showing the same, which is no new setting. A favourite that is not in
    //       the library now is kept for when it comes back.
    // WHY-THIS-SHAPE: a second and a third shelf on the first one's file, once that is destroyed. Aspen was set first and Birch
    //       last, both still on the screens: dated anew at a start they would tie, and fall into the order of their names.
    // CONTROL: app/library_shelf.cpp, control_batch.sh 2026-12-22, each alone, reverted: setFavourite() without its save() -> red,
    //       "S15.1316: at the next start, no daemon running"; save() without kOrder -> red, "the order 0"; without kSet -> red, the first line again; without
    //       kSeen -> red, "S15.1316: at the next start, the same on the screens".
    {
        const auto first = s.shelf(*s.daemon);
        const bool set = s.put(1, "Aspen") && s.put(0, "Dahlia") && s.put(0, "Birch");
        first->setFavourite(s.path("Aspen"), true);
        first->setFavourite(s.path("Dahlia"), true);
        first->setFavourite(gone, true);
        first->setFavourite(s.path("Dahlia"), false);
        first->setOrder(Order::RecentlySet);
        first->setFavourite(s.path("Cedar"), true);
        const QString is = shown(*first);
        if (!set || is != u"Birch, Aspen, Dahlia, Cedar") {
            expect(false, QStringLiteral("S15.1316: before the restart the library is [%1] (set %2)").arg(is).arg(set));
            return;
        }
    }
    pump(3);
    const auto after = [&](const char* what, const DaemonClient& daemon, const char* wanted) {
        const auto next = s.shelf(daemon);
        const QString is = shown(*next);
        expect(next->favourites() == marked && next->order() == Order::RecentlySet && is == QLatin1String(wanted),
               QStringLiteral("S15.1316: at the next start, %1, the favourites are [%2], the order %3 and the library [%4], not [%5]")
                   .arg(QLatin1String(what), next->favourites().join(u", ")).arg(int(next->order())).arg(is, QLatin1String(wanted)));
    };
    after("no daemon running", s.away, "Birch, Dahlia, Aspen, Cedar");
    after("the same on the screens", *s.daemon, "Birch, Aspen, Dahlia, Cedar");
}

void damaged(const QString& scratch) {
    Setting s(QStringLiteral("damaged"), scratch);
    if (const QString why = s.start(); !why.isEmpty()) {
        fault("S15.1317", why);
        return;
    }
    const QByteArray cut("{\"favourites\":[\"/one\",\"/tw");
    const QByteArray list("[\"/three\"]");
    const auto start = [&](const QByteArray& bytes) {
        QDir().mkpath(QFileInfo(s.file).path());
        return writeBytes(s.file, bytes) ? s.shelf(s.away) : nullptr;
    };
    const auto held = [&](const char* ending) { return readBytes(s.file + QLatin1String(ending)).value_or(QByteArrayLiteral("(no such file)")); };

    // GOAL: S15.1317 -- a library.json that cannot be read is moved aside, byte for byte, and never written over, nor is one moved aside
    //       before it; the app starts with no favourites, by Name, with every wallpaper, and keeps what is marked from then on.
    // WHY-THIS-SHAPE: damaged twice, in two ways (cut off, and JSON of another shape), and after each something is marked, since it is
    //       the next write that would replace the file.
    // CONTROL: app/state_file.cpp, control_batch.sh 2026-12-22, each alone, reverted: readStateFile() not calling setAside() for what is
    //       no JSON object -> red, "S15.1317: after a damaged file"; setAside()'s search for a free name taken out -> red, "S15.1317:
    //       after a second one"; writeStateFile() writing nothing -> red, "S15.1317: after a damaged file".
    const auto once = start(cut);
    if (!once) {
        harnessFailure("S15.1317: the damaged file could not be written");
        return;
    }
    const bool blank = once->favourites().isEmpty() && once->order() == Order::Name && shown(*once) == u"Aspen, Birch, Cedar, Dahlia";
    once->setFavourite(s.path("Aspen"), true);
    const QStringList again = s.shelf(s.away)->favourites();
    expect(blank && held(".unreadable") == cut && again == QStringList{s.path("Aspen")},
           QStringLiteral("S15.1317: after a damaged file the app started blank %1, it was kept as \"%2\", and the favourites are then [%3]")
               .arg(blank).arg(QString::fromUtf8(held(".unreadable")), again.join(u", ")));
    const auto twice = start(list);
    if (!twice) {
        harnessFailure("S15.1317: the second damaged file could not be written");
        return;
    }
    twice->setFavourite(s.path("Birch"), true);
    expect(held(".unreadable") == cut && held(".unreadable-2") == list,
           QStringLiteral("S15.1317: after a second one the first is \"%1\" and the second \"%2\"").arg(QString::fromUtf8(held(".unreadable")), QString::fromUtf8(held(".unreadable-2"))));
}

} // namespace

int main(int argc, char* argv[]) {
    wallpaperx::testing::g_testName = "library_shelf";
    if (const auto refused = refuseUnlessUnderDbusRunSession()) return *refused;
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        notVerified(kGoals, "no temporary folder could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    isolateXdg(scratch.path());
    QCoreApplication app(argc, argv);
    if (const auto refused = refuseUnlessPrivateBus()) return *refused;
    runPhase("orders", [&] { orders(scratch.path()); });
    runPhase("kept", [&] { kept(scratch.path()); });
    runPhase("damaged", [&] { damaged(scratch.path()); });
    // No scan may still be reading the scratch folder when it is removed.
    static_cast<void>(QThreadPool::globalInstance()->waitForDone(30000));
    const bool failed = wallpaperx::testing::reportCheckFailures();
    const bool faulted = wallpaperx::testing::reportHarnessFaults("in this test file or its stand-in daemon, not in the app");
    if (failed || faulted) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
