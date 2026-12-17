// SPDX-License-Identifier: GPL-3.0-or-later

// app/qml/Main.qml offscreen, as the app loads it, with a real KScreenClient reading a fake KScreen
// on a private bus, a real LibraryManager and Importer over scratch folders, and the real
// DaemonClient and ApplyController talking to stand-ins for the daemon and plasmashell. Goals
// S15.54, S15.55, S15.82, S15.243, S15.245, S15.248-S15.250, S15.913 and P4.382-P4.384 in GOALS.md.

#include "apply_controller.h"
#include "daemon_client.h"
#include "daemon_rules.h"
#include "fake_kscreen.h"
#include "fake_wallpaperx.h"
#include "importer.h"
#include "plasma_controller.h"
#include "plasma_update.h"
#include "kscreen_client.h"
#include "kscreen_config.h"
#include "kscreen_fixtures.h"
#include "library_manager.h"
#include "qml_load.h"
#include "we_fixtures.h"
#include "wpx_fixtures.h"

#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QTest>
#include <QtQuickTest/quicktest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <utility>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::check;
using wallpaperx::testing::notVerified;

namespace {

constexpr const char* kGoals = "S15.54, S15.55, S15.82, S15.243, S15.245, S15.248-S15.250, S15.913, P4.382-P4.384, P4.400, P4.419, P4.420, P4.435, P4.436";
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

QQuickItem* pickerIn(QQuickItem* item) {
    for (QQuickItem* child : item->childItems()) {
        if (QLatin1String(child->metaObject()->className()).startsWith(QLatin1String("MonitorPicker"))) {
            return child;
        }
        if (QQuickItem* found = pickerIn(child)) {
            return found;
        }
    }
    return nullptr;
}

void tilesIn(QQuickItem* item, QList<QQuickItem*>& out) {
    for (QQuickItem* child : item->childItems()) {
        if (child->property("modelData").metaType() == QMetaType::fromType<Monitor>()) {
            out.append(child);
        }
        tilesIn(child, out);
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

// Layouts place their children only when the window is polished.
bool settle(QQuickWindow& window) {
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCoreApplication::processEvents();
    return !QQuickTest::qIsPolishScheduled(&window) || QQuickTest::qWaitForPolish(&window, kWaitMs);
}

struct Screen {
    const char* name;
    qlonglong id;
    qlonglong x, y, width, height;
    QVariant mirrorOf = {};
};

QVariantMap layoutOf(const QList<Screen>& screens) {
    QVariantList outputs;
    for (const Screen& s : screens) {
        outputs.append(output({.name = QString::fromUtf8(s.name), .id = s.id, .x = s.x, .y = s.y, .width = s.width, .height = s.height,
                               .replicationSource = s.mirrorOf}));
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
        QQuickItem* picker = pickerIn(window.contentItem());
        if (!picker) {
            expect(false, QStringLiteral("%1: Main.qml holds no MonitorPicker").arg(QLatin1String(scenario)));
        }
        return picker;
    }
};

// Each tile's labels fit inside it, and it clips; the count of tiles measured.
int expectLabelsFit(const char* scenario, QQuickItem* picker) {
    QList<QQuickItem*> tiles;
    tilesIn(picker, tiles);
    for (QQuickItem* tile : tiles) {
        QQuickItem* labels = nullptr;
        for (QQuickItem* child : tile->childItems()) {
            if (child->inherits("QQuickColumnLayout")) {
                labels = child;
            }
        }
        const QString name = tile->property("modelData").value<Monitor>().outputName;
        expect(labels && labels->implicitHeight() <= tile->height() + 0.5 && tile->clip(),
               QStringLiteral("%1: %2's tile is %3x%4 (clip %5) and its labels need %6")
                   .arg(QLatin1String(scenario), name).arg(tile->width()).arg(tile->height()).arg(tile->clip())
                   .arg(labels ? labels->implicitHeight() : -1));
    }
    return int(tiles.size());
}

void pickerHeight(Window& w) {
    // GOAL: S15.54 -- in the app's window, the monitor picker takes the height its layout asks
    //       for, capped at 45% of the window and never below 220 px: a landscape screen beside a
    //       portrait one in a 1280x800 window gets 360 px (its own ask, 816, is over the cap);
    //       in a 2000 px tall window it gets exactly its ask; four screens side by side, which ask
    //       for 217, get 220.
    // WHY-THIS-SHAPE: the real Main.qml is loaded, since the rule lives in its layout binding;
    //       each case lands in a different branch of max(220, min(ask, 45%)), so dropping any
    //       term changes one of them. Heights are compared to 0.5 px.
    // CONTROL: app/qml/Main.qml, `Layout.preferredHeight: Math.max(220, Math.min(picker.implicitHeight, window.height * 0.45))`
    //       made `Layout.preferredHeight: 220` -> red, "S15.54: landscape beside portrait in 1280x800:
    //       the picker is 220 px tall"; `window.height * 0.45` made `window.height` -> red, the
    //       same case, "... 800 px"; `Math.max(220, Math.min(...))` without the max -> red, "four
    //       side by side in 1280x800: the picker is 216.75 px"; app/qml/MonitorPicker.qml's
    //       `implicitHeight:` line deleted -> red, "landscape beside portrait ... 220 px"; restored.
    struct Case {
        const char* scenario;
        QList<Screen> screens;
        QSize window;
        double want;
    };
    const Case cases[] = {
        {"landscape beside portrait in 1280x800", {{"DP-1", 1, 0, 0, 2560, 1440}, {"DP-2", 2, 2560, 0, 1440, 2560}}, QSize(1280, 800), 360},
        {"landscape beside portrait in 1280x2000", {{"DP-1", 1, 0, 0, 2560, 1440}, {"DP-2", 2, 2560, 0, 1440, 2560}}, QSize(1280, 2000), 816},
        {"four side by side in 1280x800",
         {{"DP-1", 1, 0, 0, 1920, 1080}, {"DP-2", 2, 1920, 0, 1920, 1080}, {"DP-3", 3, 3840, 0, 1920, 1080}, {"DP-4", 4, 5760, 0, 1920, 1080}},
         QSize(1280, 800), 220},
    };
    for (const Case& c : cases) {
        QQuickItem* picker = w.show(c.scenario, layoutOf(c.screens), c.window);
        if (!picker) {
            continue;
        }
        expect(std::abs(picker->height() - c.want) < 0.5,
               QStringLiteral("S15.54: %1: the picker is %2 px tall (it asks for %3), not %4")
                   .arg(QLatin1String(c.scenario)).arg(picker->height()).arg(picker->implicitHeight()).arg(c.want));
    }

    // GOAL: S15.54 -- every tile's labels fit inside the tile, and the tile clips, including a
    //       replica's band under its source in a stacked layout.
    // WHY-THIS-SHAPE: a stacked pair with the lower screen mirrored is the tallest-but-narrowest
    //       case, where a fixed 220 px left the band 25 px tall for labels needing 34.
    // CONTROL: app/qml/Main.qml's preferred height made `220`, as above -> red, "S15.54: stacked,
    //       the lower mirrored: HDMI-A-1's tile is 148.889x24.6667 (clip 1) and its labels need 34";
    //       app/qml/MonitorPicker.qml,
    //       the tile's `clip: true` made `clip: false` -> red, "... DP-1's tile is ... (clip 0)"; restored.
    // COVERAGE-ASSERT: all three tiles, the band among them, were measured.
    if (QQuickItem* picker = w.show("S15.54 stacked, the lower mirrored",
                                    layoutOf({{"DP-1", 1, 0, 0, 1920, 1080}, {"DP-2", 2, 0, 1080, 1920, 1080},
                                              {"HDMI-A-1", 3, 0, 1080, 1920, 1080, qlonglong(2)}}),
                                    QSize(1280, 800))) {
        const int measured = expectLabelsFit("S15.54: stacked, the lower mirrored", picker);
        expect(measured == 3, QStringLiteral("S15.54: %1 tile(s) were measured in the stacked layout, not 3").arg(measured));
    }
}

void selectedLabel(Window& w, QQuickItem* root) {
    const QString dell = QStringLiteral("Dell %2");
    if (!w.show("S15.55", configOf({output({.name = dell, .id = 1})}), QSize(1280, 800))) {
        return;
    }
    if (!w.client.select(dell) || !settle(w.window)) {
        expect(false, QStringLiteral("S15.55: %1 could not be selected").arg(dell));
        return;
    }
    // GOAL: S15.55 -- Main's "Selected" line shows a monitor name holding "%2" as it is.
    // CONTROL: app/qml/Main.qml, `picker.fill(qsTr("Selected: %1 (%2)"), [...])` made
    //       `qsTr("Selected: %1 (%2)").arg(window.kscreen.selectedMonitor.displayName).arg(window.kscreen.selectedOutput)`
    //       -> red, "S15.55: Main's selected line reads "Selected: Dell Dell %2 (Dell %2)""; restored.
    const QQuickItem* line = labelStarting(root, QStringLiteral("Selected: "));
    const QString got = line ? line->property("text").toString() : QStringLiteral("(no line)");
    expect(got == u"Selected: Dell %2 (Dell %2)", QStringLiteral("S15.55: Main's selected line reads \"%1\"").arg(got));
}

void importerWired(Window& w, QQuickItem* root, LibraryManager& library, Importer& importer) {
    library.rescan();
    if (!waitFor([&] { return library.state() == LibraryManager::State::Ready; }, kWaitMs) || !settle(w.window)) {
        expect(false, QStringLiteral("S15.82: Main's empty library never settled Ready"));
        return;
    }
    // GOAL: S15.82 -- the app's window shows the library view, wired to the importer, while no
    //       wallpaper is open (its empty library names the importer's drop folder), and the detail
    //       view once one is opened.
    // WHY-THIS-SHAPE: Main.qml's own StackLayout decides which view shows, so the real Main.qml is
    //       loaded; each state is recognised by text only that view shows while it is current.
    // CONTROL: app/qml/Main.qml, `currentIndex: window.library.selectedPath === "" ? 0 : 1` made
    //       `currentIndex: 1` -> red, "S15.82: with nothing open Main shows no "No wallpapers yet.
    //       ..." line"; made `currentIndex: 0` -> red, "S15.82: with ocean open Main shows no Apply
    //       button"; restored.
    const QString sentence = QStringLiteral("No wallpapers yet. Import a .wpx file, or put one in %1.").arg(importer.dropDirectory());
    const QQuickItem* empty = labelStarting(root, sentence);
    expect(empty != nullptr, QStringLiteral("S15.82: with nothing open Main shows no \"%1\" line").arg(sentence));
    const QString ocean = library.directory() + QStringLiteral("/ocean");
    if (!writeFolder(ocean, planEntries(QByteArray(kPlanManifest))).isEmpty()) {
        testing::harnessFailure("S15.82: the ocean wallpaper could not be written");
        return;
    }
    library.rescan();
    if (!waitFor([&] { return library.wallpapers().size() == 1; }, kWaitMs) || !library.select(ocean) || !settle(w.window)) {
        expect(false, QStringLiteral("S15.82: ocean was never listed and opened"));
        return;
    }
    const QQuickItem* apply = labelStarting(root, QStringLiteral("Apply"));
    expect(apply != nullptr && labelStarting(root, sentence) == nullptr, QStringLiteral("S15.82: with ocean open Main shows no Apply button"));
    library.clearSelection();
}

// The shown selector whose values are pause modes; the window holds frame-rate selectors too.
QQuickItem* pauseSelector(QQuickItem* root) {
    for (QQuickItem* item : allInheriting(root, "QQuickComboBox")) {
        if (item->isVisible() && item->property("valueRole").toString() == u"mode") {
            return item;
        }
    }
    return nullptr;
}

QQuickItem* buttonNamed(QQuickItem* root, const QString& text) {
    for (QQuickItem* button : allInheriting(root, "QQuickAbstractButton")) {
        if (button->isVisible() && button->property("text").toString() == text) {
            return button;
        }
    }
    return nullptr;
}

// The settings for every screen, opened with the button as the user does, or closed; reported where they do not.
void everyScreenSettings(QQuickWindow& window, bool open) {
    QObject* dialog = nullptr;
    for (QObject* child : window.findChildren<QObject*>()) {
        if (child->inherits("QQuickDialog") && child->property("title").toString() == u"Settings for every screen") {
            dialog = child;
        }
    }
    if (dialog == nullptr) {
        expect(false, QStringLiteral("the window has no \"Settings for every screen\" dialog"));
        return;
    }
    if (dialog->property("visible").toBool() != open) {
        if (!open) {
            QMetaObject::invokeMethod(dialog, "close");
        } else if (QQuickItem* button = buttonNamed(window.contentItem(), QStringLiteral("Settings"))) {
            QMetaObject::invokeMethod(button, "clicked");
        }
    }
    const bool done =
        waitFor([&] { return dialog->property(open ? "opened" : "visible").toBool() == open; }, kWaitMs) && settle(window);
    expect(done, open ? QStringLiteral("the \"Settings for every screen\" dialog did not open from the \"Settings\" button")
                      : QStringLiteral("the \"Settings for every screen\" dialog did not close"));
}

struct Services {
    FakeDaemon& daemonFake;
    DaemonClient& daemon;
    ApplyController& applier;
};

// Chooses entry `index` of the pause selector as the ComboBox does (see S15.245).
void choosePause(QQuickItem* combo, int index) {
    combo->setProperty("currentIndex", index);
    QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, index));
}

void applyAndPause(Window& w, QQuickItem* root, LibraryManager& library, Services& s) {
    const QString ocean = library.directory() + QStringLiteral("/ocean");
    const QString glow = library.directory() + QStringLiteral("/glow");
    if (!writeFolder(glow, planEntries(shaderManifest())).isEmpty()) {
        testing::harnessFailure("S15.243: the shader wallpaper could not be written");
        return;
    }
    library.rescan();
    if (!w.show("S15.243", layoutOf({{"DP-1", 1, 0, 0, 1920, 1080}, {"HDMI-A-1", 2, 1920, 0, 1920, 1080}}), QSize(1280, 800)) ||
        !waitFor([&] { return library.wallpapers().size() == 2 && s.daemon.state() == DaemonClient::State::Ready; }, kWaitMs) ||
        !w.client.select(QStringLiteral("DP-1"))) {
        expect(false, QStringLiteral("S15.243: DP-1, the two wallpapers and the daemon's status never all became ready"));
        return;
    }

    // GOAL: S15.243 -- in the app's window, Apply can be pressed for a video on a chosen monitor,
    //       and pressing it applies; for a shader it cannot be pressed and the window says why.
    // WHY-THIS-SHAPE: the real Main.qml, so the binding that decides is the one the app runs; the
    //       press is a click on the button, graded by the daemon stand-in receiving the wallpaper.
    // CONTROL: app/daemon/apply_controller.cpp, blockedReason()'s shader branch deleted -> red,
    //       "S15.243: with the shader open Apply is enabled and the reason shown is none";
    //       app/qml/WallpaperDetail.qml Apply's `onClicked: root.applier.apply()` deleted -> red,
    //       "S15.243: Apply for ocean on DP-1 is enabled; clicking it sent 0 SetWallpaperWithProperties"
    //       (both control_batch, 2026-10-02; both re-run T7a against the stand-in that reports what was applied,
    //       red with the same lines, reverted).
    const QString shaderReason = QStringLiteral("WallpaperX cannot draw shader wallpapers yet, so this one cannot be applied.");
    if (!library.select(ocean) || !settle(w.window)) {
        expect(false, QStringLiteral("S15.243: ocean could not be opened"));
        return;
    }
    QQuickItem* apply = buttonNamed(root, QStringLiteral("Apply"));
    const bool enabledForVideo = apply && apply->isEnabled();
    if (apply && enabledForVideo) {
        QTest::mouseClick(&w.window, Qt::LeftButton, {}, apply->mapToScene(QPointF(apply->width() / 2, apply->height() / 2)).toPoint());
    }
    const bool applied = waitFor([&] { return !s.daemonFake.named(QStringLiteral("SetWallpaperWithProperties")).isEmpty() &&
                                              s.applier.applyState() != ApplyController::Progress::Working; }, kWaitMs);
    expect(enabledForVideo && applied && s.applier.applyState() == ApplyController::Progress::Done,
           QStringLiteral("S15.243: Apply for ocean on DP-1 is %1; clicking it sent %2 SetWallpaperWithProperties (%3)")
               .arg(enabledForVideo ? QStringLiteral("enabled") : QStringLiteral("disabled"))
               .arg(s.daemonFake.named(QStringLiteral("SetWallpaperWithProperties")).size())
               .arg(s.applier.applyMessage()));
    if (!library.select(glow) || !settle(w.window)) {
        expect(false, QStringLiteral("S15.243: the shader could not be opened"));
        return;
    }
    apply = buttonNamed(root, QStringLiteral("Apply"));
    const QQuickItem* reason = labelStarting(root, shaderReason);
    expect(apply && !apply->isEnabled() && reason != nullptr,
           QStringLiteral("S15.243: with the shader open Apply is %1 and the reason shown is %2")
               .arg(apply ? (apply->isEnabled() ? QStringLiteral("enabled") : QStringLiteral("disabled")) : QStringLiteral("missing"),
                    reason ? shaderReason : QStringLiteral("none")));
    library.clearSelection();
    settle(w.window);

    // GOAL: S15.245 -- the window's pause selector offers exactly the daemon's four modes, by the
    //       daemon's names (backend/daemon/pause_mode.h); choosing each sends it for the selected
    //       screen and the selector then shows it; a mode the daemon reports that this app does not
    //       know shows "Set by a newer WallpaperX".
    // WHY-THIS-SHAPE: a choice is made as the ComboBox makes it -- currentIndex set, then its
    //       `activated` signal -- rather than through the popup, whose offscreen geometry is not
    //       what is graded here; what is graded is the name each entry sends and what is shown.
    // CONTROL: app/qml/ScreenSettings.qml, the model's `mode: "paused_while_focused"` made `mode:
    //       "paused_while_focus"` (control_batch 2026-11-10, each alone, reverted) -> red, "S15.245: the selector
    //       offers [play,always_paused,paused_while_focus,paused_while_maximized], the daemon takes [...]";
    //       app/daemon/daemon_client.cpp pauseModes()'s `value_or(QString())` made `value_or(QStringLiteral("play"))`
    //       -> red, "S15.245: with a mode the daemon does not name the selector reads "Never"" (control_batch,
    //       2026-10-02).
    // COVERAGE-ASSERT: the daemon's table is pinned at four modes, so a table that shrank on both sides at once cannot
    //       pass "offered == daemon" with fewer choices graded. Controlled with PauseMode::WhileWindowMaximized
    //       removed whole (enum value, row and isPauseMode() case in backend/daemon/pause_mode.h, its case in
    //       backend/daemon/wallpaper_manager.cpp -- a shorter table alone no longer builds) and ScreenSettings.qml's
    //       model cut to the other three (control_batch 2026-11-10, reverted) -> red, "S15.245: the daemon names
    //       3 mode(s), not 4".
    QQuickItem* combo = pauseSelector(root);
    if (combo == nullptr) {
        expect(false, QStringLiteral("S15.245: Main shows no pause selector with DP-1 selected"));
        return;
    }
    QStringList offered;
    for (const QVariant& entry : combo->property("model").toList()) {
        offered.append(entry.toMap().value(QStringLiteral("mode")).toString());
    }
    QStringList daemonNames;
    for (const std::string& n : daemonPauseModeNames()) {
        daemonNames.append(QString::fromStdString(n));
    }
    expect(offered == daemonNames, QStringLiteral("S15.245: the selector offers [%1], the daemon takes [%2]").arg(offered.join(u','), daemonNames.join(u',')));
    expect(daemonNames.size() == 4, QStringLiteral("S15.245: the daemon names %1 mode(s), not 4").arg(daemonNames.size()));
    for (int i = 0; i < offered.size(); ++i) {
        const qsizetype before = s.daemonFake.named(QStringLiteral("SetMonitorPause")).size();
        choosePause(combo, i);
        const bool sent = waitFor([&] {
            return s.daemonFake.named(QStringLiteral("SetMonitorPause")).size() > before && s.applier.pauseState() != ApplyController::Progress::Working;
        }, kWaitMs) && settle(w.window);
        const auto calls = s.daemonFake.named(QStringLiteral("SetMonitorPause"));
        const QString got = calls.isEmpty() ? QString() : calls.back().args.value(1).toString();
        expect(sent && got == daemonNames.value(i) && combo->property("currentValue").toString() == daemonNames.value(i),
               QStringLiteral("S15.245: choosing entry %1 sent \"%2\" and the selector shows \"%3\"; the daemon's name is \"%4\"")
                   .arg(i).arg(got, combo->property("currentValue").toString(), daemonNames.value(i)));
    }
    const int id = s.daemonFake.outputs.value(QStringLiteral("DP-1"), -1);
    s.daemonFake.pause.insert(id, QJsonValue::Null);
    s.daemon.refresh();
    const bool unknown = waitFor([&] { return combo->property("displayText").toString() == u"Set by a newer WallpaperX"; }, kWaitMs);
    expect(unknown && id >= 0,
           QStringLiteral("S15.245: with a mode the daemon does not name the selector reads \"%1\"").arg(combo->property("displayText").toString()));
}

void scopedMessages(Window& w, QQuickItem* root, LibraryManager& library, Services& s) {
    const QString ocean = library.directory() + QStringLiteral("/ocean");
    const QString river = library.directory() + QStringLiteral("/river");
    if (!writeFolder(river, planEntries(titled("River"))).isEmpty()) {
        testing::harnessFailure("S15.248-S15.250: the River wallpaper could not be written");
        return;
    }
    library.rescan();
    if (!waitFor([&] { return library.wallpapers().size() == 3; }, kWaitMs) || !w.client.select(QStringLiteral("DP-1")) ||
        !library.select(ocean) || !settle(w.window)) {
        expect(false, QStringLiteral("S15.250: River was never listed, or DP-1 and Ocean could not be selected"));
        return;
    }
    const auto step = [&](bool selected) { return selected && settle(w.window); };

    // GOAL: S15.250 -- in the window, the detail page shows a finished Apply's sentence only while
    //       the wallpaper and screen it was for are selected.
    // WHY-THIS-SHAPE: the label is found by its text among shown items, so a sentence left on the
    //       page under River or HDMI-A-1 is caught as the user would see it.
    // CONTROL: app/daemon/apply_controller.cpp, applyMessage()'s `selected` made `true`
    //       (control_batch, 2026-10-04) -> red, "S15.250: in the window, "Ocean Waves is on DP-1." shows
    //       there 1, with River 1, back 1, on HDMI-A-1 1, back 1". Deleting `emit applyChanged();` from
    //       either selection handler stays green: the same handler emits blockedReasonChanged, and
    //       the label's binding reads applyMessage again on that.
    s.applier.apply();
    const bool done = waitFor([&] { return s.applier.applyState() != ApplyController::Progress::Working; }, kWaitMs) && settle(w.window);
    const auto shown = [&] { return labelStarting(root, QStringLiteral("Ocean Waves is on DP-1.")) != nullptr; };
    const bool there = shown();
    const bool onRiver = step(library.select(river)) && shown();
    const bool backOcean = step(library.select(ocean)) && shown();
    const bool onHdmi = step(w.client.select(QStringLiteral("HDMI-A-1"))) && shown();
    const bool backDp1 = step(w.client.select(QStringLiteral("DP-1"))) && shown();
    expect(done && there && !onRiver && backOcean && !onHdmi && backDp1,
           QStringLiteral("S15.250: in the window, \"Ocean Waves is on DP-1.\" shows there %1, with River %2, back %3, on HDMI-A-1 %4, back %5")
               .arg(there).arg(onRiver).arg(backOcean).arg(onHdmi).arg(backDp1));

    QQuickItem* combo = pauseSelector(root);
    if (combo == nullptr) {
        expect(false, QStringLiteral("S15.248: Main shows no pause selector with DP-1 selected"));
        return;
    }
    // GOAL: S15.248 -- in the window, a pause change still running shows its mode in DP-1's
    //       selector only; HDMI-A-1's shows what the daemon has for it.
    // CONTROL: app/daemon/apply_controller.cpp, forSelected() -- which pendingPauseMode() reads -- made
    //       `return true` (control_batch, re-run 2026-10-11) -> red, "S15.248: with DP-1's change held the
    //       selector shows "always_paused" on DP-1, "always_paused" on HDMI-A-1, "always_paused" back on DP-1
    //       (held 1)"; `emit pauseChanged();` deleted from the KScreen selectionChanged handler (2026-10-04)
    //       -> red, the same line.
    s.daemonFake.hold.insert(QStringLiteral("SetMonitorPause"));
    choosePause(combo, 1);
    const bool held = waitFor([&] { return !s.daemonFake.held.isEmpty(); }, kWaitMs) && settle(w.window);
    const QString pendingDp1 = combo->property("currentValue").toString();
    const QString pendingHdmi = step(w.client.select(QStringLiteral("HDMI-A-1"))) ? combo->property("currentValue").toString() : QString();
    const QString pendingBack = step(w.client.select(QStringLiteral("DP-1"))) ? combo->property("currentValue").toString() : QString();
    expect(held && pendingDp1 == u"always_paused" && pendingHdmi == u"play" && pendingBack == u"always_paused",
           QStringLiteral("S15.248: with DP-1's change held the selector shows \"%1\" on DP-1, \"%2\" on HDMI-A-1, \"%3\" back on DP-1 (held %4)")
               .arg(pendingDp1, pendingHdmi, pendingBack).arg(held));
    s.daemonFake.hold.clear();
    s.daemonFake.release();
    if (!waitFor([&] { return s.applier.pauseState() != ApplyController::Progress::Working; }, kWaitMs) || !settle(w.window)) {
        testing::harnessFailure("S15.249: the held pause change never finished, so the failure case cannot start");
        return;
    }

    // GOAL: S15.249 -- in the window, a refused pause change's sentence shows under DP-1, the screen
    //       it was for, not under HDMI-A-1, and again on returning to DP-1.
    // WHY-THIS-SHAPE: the window, not only the getter: ScreenSettings' message label is bound to
    //       the pause properties alone, so it changes on a new selection only if the controller
    //       says those changed then.
    // CONTROL: app/daemon/apply_controller.h, control_batch, re-run 2026-10-11: pauseMessage() returning
    //       `m_pause.message` whatever is selected -> red, "S15.249: in the window the refusal shows on
    //       DP-1 1, on HDMI-A-1 1, back on DP-1 1 (failed 1)"; (2026-10-04) `emit pauseChanged();` deleted from the
    //       KScreen selectionChanged handler -> red, the same line (the getters were right, the label
    //       stale).
    s.daemonFake.refuse.insert(QStringLiteral("SetMonitorPause"), {QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"), QStringLiteral("no")});
    choosePause(combo, 2);
    const bool failed = waitFor([&] { return s.applier.pauseState() == ApplyController::Progress::Failed; }, kWaitMs) && settle(w.window);
    const auto refusal = [&] { return labelStarting(root, QStringLiteral("The pause setting for DP-1 was not changed.")) != nullptr; };
    const bool onDp1 = refusal();
    const bool onOther = step(w.client.select(QStringLiteral("HDMI-A-1"))) && refusal();
    const bool returned = step(w.client.select(QStringLiteral("DP-1"))) && refusal();
    expect(failed && onDp1 && !onOther && returned,
           QStringLiteral("S15.249: in the window the refusal shows on DP-1 %1, on HDMI-A-1 %2, back on DP-1 %3 (failed %4)")
               .arg(onDp1).arg(onOther).arg(returned).arg(failed));
    s.daemonFake.refuse.clear();
}

// A click in the middle of `item`, as the user makes one.
void clickOn(QQuickWindow& window, QQuickItem* item) {
    QTest::mouseClick(&window, Qt::LeftButton, {}, item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint());
}

void soundSwitches(Window& w, QQuickItem* root, Services& s) {
    const auto step = [&](bool selected) { return selected && settle(w.window); };
    if (!step(w.client.select(QStringLiteral("DP-1")))) {
        expect(false, QStringLiteral("S15.483: DP-1 could not be selected"));
        return;
    }
    everyScreenSettings(w.window, true);
    QQuickItem* global = buttonNamed(root, QStringLiteral("Sound on every screen"));
    QQuickItem* screen = buttonNamed(root, QStringLiteral("Sound on this screen"));
    if (global == nullptr || screen == nullptr) {
        expect(false, QStringLiteral("S15.483: the window shows %1 switch for every screen and %2 for the screen")
                          .arg(global ? QStringLiteral("a") : QStringLiteral("no"), screen ? QStringLiteral("a") : QStringLiteral("no")));
        return;
    }
    const auto checked = [](const QQuickItem* item) { return item->property("checked").toBool(); };

    // GOAL: S15.483 -- the "Sound on every screen" switch shows the daemon's setting; a click sends
    //       SetSound with the new value; while the change is held the switch shows that value and
    //       cannot be clicked; once it is done the switch still shows it; afterwards it follows the
    //       daemon again, a value a newer build wrote shown as on.
    // WHY-THIS-SHAPE: the daemon's own value is changed behind the window after the click, so a
    //       switch the click cut loose from its binding is caught; the held reply makes the pending
    //       value the only source the switch can be showing.
    // CONTROL: via control_batch.sh, 2026-12-16 (T60a), each alone, reverted, in app/qml/EveryScreenSettings.qml: the row's `shown`
    //       made `root.daemon.sound` alone -> "FAIL: S15.483: ... held 1, it was checked 1 (enabled 0) ..."; the
    //       SwitchRow's `enabled` without the Working test -> "... it was checked 0 (enabled 1) ..."; the
    //       onToggled re-binding replaced by `box.checked = box.checked;` -> "... it followed the daemon on
    //       0, off 1, and a newer build's value as on 0 ...". Deleting the re-binding line instead stays green:
    //       in this Qt a click does not break the `checked` binding, so the line guards an assignment.
    {
        const bool startsOn = checked(global);
        s.daemonFake.hold.insert(QStringLiteral("SetSound"));
        clickOn(w.window, global);
        const bool held = waitFor([&] { return !s.daemonFake.held.isEmpty(); }, kWaitMs) && settle(w.window);
        const bool heldChecked = checked(global);
        const bool heldEnabled = global->isEnabled();
        const bool pendingShown = !heldChecked && !heldEnabled;
        s.daemonFake.hold.clear();
        s.daemonFake.release();
        const bool done = waitFor([&] { return s.applier.soundState() != ApplyController::Progress::Working; }, kWaitMs) && settle(w.window);
        const auto sent = s.daemonFake.named(QStringLiteral("SetSound"));
        const bool doneChecked = checked(global);
        const bool offAfter = !doneChecked && global->isEnabled();
        s.daemonFake.sound = true;
        s.daemon.refresh();
        const bool follows = waitFor([&] { return checked(global); }, kWaitMs);
        s.daemonFake.sound = false;
        s.daemon.refresh();
        const bool followsOff = waitFor([&] { return !checked(global); }, kWaitMs);
        s.daemonFake.sound = QJsonValue::Null;
        s.daemon.refresh();
        const bool newerOn = waitFor([&] { return checked(global); }, kWaitMs);
        expect(startsOn && held && pendingShown && done && sent.size() == 1 && sent[0].args == QVariantList{false} && offAfter && follows &&
                   followsOff && newerOn,
               QStringLiteral("S15.483: the every-screen switch started checked %1; held %2, it was checked %3 (enabled %4); done %5 it "
                              "is checked %6; it followed the daemon on %7, off %8, and a newer build's value as on %9; sent %10 SetSound")
                   .arg(startsOn).arg(held).arg(heldChecked).arg(heldEnabled).arg(done).arg(doneChecked).arg(follows)
                   .arg(followsOff).arg(newerOn).arg(sent.size()));
        s.daemonFake.sound = true;
        s.daemon.refresh();
        waitFor([&] { return checked(global); }, kWaitMs);
    }

    // GOAL: S15.484 -- the "Sound on this screen" switch shows the selected screen's setting; a click on
    //       DP-1 sends SetMonitorSound(DP-1's id, false); while held, DP-1's switch shows off and
    //       HDMI-A-1's shows its own on; once done DP-1 still shows off and HDMI-A-1 on, and the switch
    //       follows the daemon again afterwards.
    // CONTROL: via control_batch.sh, 2026-10-11, each alone, reverted: ScreenSettings.qml's shownSound
    //       ignoring the pending value (app/qml/ScreenSettings.qml) -> "FAIL: S15.484: ... held 1: DP-1 off 0,
    //       HDMI-A-1 on 1, back off 0 ..."; ApplyController::forSelected() made `return true`
    //       (app/daemon/apply_controller.cpp) -> "... HDMI-A-1 on 0 ..."; its onToggled re-binding replaced by
    //       `screenSound.checked = screenSound.checked;` -> "... followed the daemon 0 ...". Deleting the
    //       re-binding line instead stays green, as for S15.483. The client reading a listed monitor's
    //       `heard` in place of `enabled` (app/daemon/daemon_client.cpp) -> "... started 0 ...; followed the
    //       daemon 0 ...": DP-1 holds a wallpaper, so the stand-in daemon lists it as the real one does.
    everyScreenSettings(w.window, false);
    {
        const bool startsOn = checked(screen);
        s.daemonFake.hold.insert(QStringLiteral("SetMonitorSound"));
        clickOn(w.window, screen);
        const bool held = waitFor([&] { return !s.daemonFake.held.isEmpty(); }, kWaitMs) && settle(w.window);
        const bool pendingDp1 = !checked(screen);
        const bool hdmiOwn = step(w.client.select(QStringLiteral("HDMI-A-1"))) && checked(screen);
        const bool pendingBack = step(w.client.select(QStringLiteral("DP-1"))) && !checked(screen);
        s.daemonFake.hold.clear();
        s.daemonFake.release();
        const bool done = waitFor([&] { return s.applier.screenSoundState() != ApplyController::Progress::Working; }, kWaitMs) &&
                          settle(w.window);
        const int dp1 = s.daemonFake.outputs.value(QStringLiteral("DP-1"), -1);
        const auto sent = s.daemonFake.named(QStringLiteral("SetMonitorSound"));
        const bool offAfter = !checked(screen);
        const bool hdmiAfter = step(w.client.select(QStringLiteral("HDMI-A-1"))) && checked(screen);
        const bool back = step(w.client.select(QStringLiteral("DP-1")));
        s.daemonFake.screenSound.remove(dp1);
        s.daemon.refresh();
        // DP-1 holds the wallpaper applyAndPause applied, so GetStatus still lists it, now {enabled: true}:
        // following the daemon is reading that entry, not the default for a missing one.
        if (!s.daemonFake.wallpapers.contains(dp1)) {
            notVerified("S15.484's follow-the-daemon half", "DP-1 holds no wallpaper in the stand-in daemon, so GetStatus does not list it");
        }
        const bool follows = back && waitFor([&] { return checked(screen); }, kWaitMs);
        expect(startsOn && held && pendingDp1 && hdmiOwn && pendingBack && done && dp1 >= 0 && sent.size() == 1 &&
                   sent[0].args == QVariantList{dp1, false} && offAfter && hdmiAfter && follows,
               QStringLiteral("S15.484: the screen switch started %1; held %2: DP-1 off %3, HDMI-A-1 on %4, back off %5; done %6: DP-1 off "
                              "%7, HDMI-A-1 on %8; followed the daemon %9; sent %10 SetMonitorSound")
                   .arg(startsOn).arg(held).arg(pendingDp1).arg(hdmiOwn).arg(pendingBack).arg(done).arg(offAfter).arg(hdmiAfter)
                   .arg(follows).arg(sent.size()));
    }

    // GOAL: S15.485 -- once the daemon has answered, both switches show the new value before the
    //       status read that follows comes back.
    // WHY-THIS-SHAPE: the setters are held first, so DP-1's bind is over before GetStatus is held; the
    //       switch can then only be showing what the reply recorded.
    // CONTROL: via control_batch.sh, re-run 2026-12-09, `record();` deleted from DaemonClient::sendSetting's Ready branch
    //       (app/daemon/daemon_client.cpp) -> "FAIL: S15.485: with the status read held (1), the switches show
    //       every screen 0 and DP-1 1 once the daemon answered (done 1)". Reverted.
    {
        s.daemonFake.hold = {QStringLiteral("SetSound"), QStringLiteral("SetMonitorSound")};
        clickOn(w.window, screen);
        everyScreenSettings(w.window, true);
        clickOn(w.window, global);
        const bool settersHeld = waitFor([&] { return s.daemonFake.held.size() == 2; }, kWaitMs);
        s.daemonFake.hold = {QStringLiteral("GetStatus")};
        s.daemonFake.release();
        const bool done = waitFor([&] {
            return s.applier.soundState() == ApplyController::Progress::Done && s.applier.screenSoundState() == ApplyController::Progress::Done;
        }, kWaitMs) && settle(w.window);
        const bool globalOn = checked(global);
        const bool screenOn = checked(screen);
        // The status read crosses the bus after the replies are handled, so its arrival is waited for.
        const bool statusHeld = settersHeld && waitFor([&] {
            return std::ranges::any_of(s.daemonFake.held, [](const QDBusMessage& m) { return m.member() == u"GetStatus"; });
        }, kWaitMs);
        expect(settersHeld && done && statusHeld && !globalOn && !screenOn,
               QStringLiteral("S15.485: with the status read held (%1), the switches show every screen %2 and DP-1 %3 once the daemon "
                              "answered (done %4)")
                   .arg(statusHeld).arg(globalOn).arg(screenOn).arg(done));
        s.daemonFake.hold.clear();
        s.daemonFake.release();
        everyScreenSettings(w.window, false);
    }

    // GOAL: S15.486 -- a refused sound change says so under its switch: the every-screen sentence
    //       whichever screen is selected, the screen's only under DP-1.
    // CONTROL: via control_batch.sh, 2026-10-11, each alone, reverted: screenSoundMessage() returning the
    //       message whatever is selected (app/daemon/apply_controller.h) -> "FAIL: S15.486: the refusals show
    //       both on DP-1 1, only every screen's on HDMI-A-1 0"; the message label of every setting given
    //       `text: ""` (app/qml/SettingRow.qml, 2026-12-14, T50b) -> "... both on DP-1 0, only every screen's on HDMI-A-1 0".
    {
        s.daemonFake.refuse.insert(QStringLiteral("SetSound"), {QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("disk full")});
        s.daemonFake.refuse.insert(QStringLiteral("SetMonitorSound"), {QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"), QStringLiteral("no")});
        clickOn(w.window, screen);
        everyScreenSettings(w.window, true);
        clickOn(w.window, global);
        const bool failed = waitFor([&] {
            return s.applier.soundState() == ApplyController::Progress::Failed && s.applier.screenSoundState() == ApplyController::Progress::Failed;
        }, kWaitMs) && settle(w.window);
        const auto shown = [&](const char* prefix) { return labelStarting(root, QString::fromLatin1(prefix)) != nullptr; };
        const char* everyScreen = "Sound was not changed for every screen.";
        const char* thisScreen = "The sound setting for DP-1 was not changed.";
        const bool onDp1 = shown(everyScreen) && shown(thisScreen);
        const bool onHdmi = step(w.client.select(QStringLiteral("HDMI-A-1"))) && shown(everyScreen) && !shown(thisScreen);
        expect(failed && onDp1 && onHdmi,
               QStringLiteral("S15.486: the refusals show both on DP-1 %1, only every screen's on HDMI-A-1 %2 (failed %3)")
                   .arg(onDp1).arg(onHdmi).arg(failed));
        s.daemonFake.refuse.clear();
        everyScreenSettings(w.window, false);
    }
}

// The shown frame-rate selector with `entries` entries: 6 for every screen, 7 for this screen.
QQuickItem* rateSelector(QQuickItem* root, int entries) {
    for (QQuickItem* item : allInheriting(root, "QQuickComboBox")) {
        if (item->isVisible() && item->property("valueRole").toString() == u"rate" && item->property("count").toInt() == entries) {
            return item;
        }
    }
    return nullptr;
}

void frameRateControls(Window& w, QQuickItem* root, Services& s) {
    FakeDaemon& fake = s.daemonFake;
    const int dp1 = fake.outputs.value(QStringLiteral("DP-1"), -1);
    if (!w.client.select(QStringLiteral("DP-1")) || !settle(w.window) || dp1 < 0) {
        testing::harnessFailure("S15.913: the stand-in daemon has no monitor for DP-1, or it could not be selected");
        return;
    }
    fake.frameRate = 120;
    fake.screenFrameRate.remove(dp1);
    s.daemon.refresh();
    if (!waitFor([&] { return s.daemon.frameRate() == 120; }, kWaitMs) || !settle(w.window)) {
        testing::harnessFailure("S15.913: the stand-in's 120 never reached the window");
        return;
    }
    everyScreenSettings(w.window, true);
    QQuickItem* global = rateSelector(root, 6);
    QQuickItem* screen = rateSelector(root, 7);
    if (global == nullptr || screen == nullptr) {
        expect(false, QStringLiteral("S15.913: the window shows the every-screen selector %1, this screen's %2")
                          .arg(global != nullptr).arg(screen != nullptr));
        return;
    }

    // GOAL: S15.913 -- with no daemon the two frame-rate selectors are greyed out, and they are usable
    //       again once it is back.
    // WHY-THIS-SHAPE: read before, during and after, so a control that is always disabled fails the
    //       "before" half rather than passing.
    // CONTROL: control_batch.sh, 2026-12-13, each alone, reverted (bytes restored, green again): the daemon-state
    //       test deleted from the `enabled:` of the every-screen selector (app/qml/EveryScreenSettings.qml, again 2026-12-14, T50b) -> "FAIL: S15.913: the
    //       frame-rate controls were usable 1; with no daemon (gone 1) greyed 0 (every screen 1, this screen 0); back
    //       1 usable 1"; of app/qml/ScreenSettings.qml's selector -> "... greyed 0 (every screen 0, this screen 1)
    //       ...".
    {
        const bool before = global->isEnabled() && screen->isEnabled();
        fake.stop();
        const bool gone = waitFor([&] { return s.daemon.state() == DaemonClient::State::Unavailable; }, kWaitMs) && settle(w.window);
        const bool globalOn = global->isEnabled();
        const bool screenOn = screen->isEnabled();
        const bool greyed = !globalOn && !screenOn;
        const QString why = fake.start();
        const bool back = why.isEmpty() && waitFor([&] { return s.daemon.state() == DaemonClient::State::Ready; }, kWaitMs) && settle(w.window);
        const bool after = global->isEnabled() && screen->isEnabled();
        expect(before && gone && greyed && back && after,
               QStringLiteral("S15.913: the frame-rate controls were usable %1; with no daemon (gone %2) greyed %3 (every screen %4, this "
                              "screen %5); back %6 usable %7")
                   .arg(before).arg(gone).arg(greyed).arg(globalOn).arg(screenOn).arg(back).arg(after));
    }

    // GOAL: S15.913 -- a refused frame-rate change shows its sentence under its control in the window,
    //       as the sound and pause refusals do: every screen's whichever screen is selected, this
    //       screen's only under DP-1.
    // CONTROL: control_batch.sh, 2026-12-13, each alone, reverted (bytes restored, green again): the message
    //       made "" -- every screen's (app/qml/EveryScreenSettings.qml, 2026-12-14, T50b) -> "FAIL: S15.913: the frame-rate refusals (failed
    //       1) show both on DP-1 0, only every screen's on HDMI-A-1 0"; this screen's (app/qml/ScreenSettings.qml) ->
    //       "... on DP-1 0, only every screen's on HDMI-A-1 1"; screenFrameRateMessage() returning the message
    //       whatever is selected (app/daemon/apply_controller.h) -> "... on DP-1 1, only every screen's on HDMI-A-1
    //       0".
    {
        fake.refuse.insert(QStringLiteral("SetFrameRate"), {QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("disk full")});
        fake.refuse.insert(QStringLiteral("SetMonitorFrameRate"), {QStringLiteral("org.freedesktop.DBus.Error.InvalidArgs"), QStringLiteral("no")});
        global->setProperty("currentIndex", 0);
        QMetaObject::invokeMethod(global, "activated", Q_ARG(int, 0));
        screen->setProperty("currentIndex", 2);
        QMetaObject::invokeMethod(screen, "activated", Q_ARG(int, 2));
        const bool failed = waitFor([&] {
            return s.applier.frameRateState() == ApplyController::Progress::Failed &&
                   s.applier.screenFrameRateState() == ApplyController::Progress::Failed;
        }, kWaitMs) && settle(w.window);
        const auto shown = [&](const char* prefix) {
            const QQuickItem* label = labelStarting(root, QString::fromUtf8(prefix));
            return label != nullptr && label->isVisible();
        };
        const char* everyScreen = "The frame rate was not changed for every screen.";
        const char* thisScreen = "The frame rate for DP-1 was not changed.";
        const bool onDp1 = shown(everyScreen) && shown(thisScreen);
        const bool onHdmi = w.client.select(QStringLiteral("HDMI-A-1")) && settle(w.window) && shown(everyScreen) && !shown(thisScreen);
        expect(failed && onDp1 && onHdmi,
               QStringLiteral("S15.913: the frame-rate refusals (failed %1) show both on DP-1 %2, only every screen's on HDMI-A-1 %3")
                   .arg(failed).arg(onDp1).arg(onHdmi));
        fake.refuse.clear();
        w.client.select(QStringLiteral("DP-1"));
    }
}

// The two frame-rate selectors, the question each asks, and what the stand-in daemon was sent.
struct RateBoxes {
    Window& w;
    Services& s;
    QQuickItem* every = nullptr;
    QQuickItem* own = nullptr;
    qsizetype mark = 0;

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

    // The entry for `rate`, as a user picks it. The order is the selectors' own, written out.
    void choose(QQuickItem* box, int rate) {
        const int at = int(QList<int>{15, 25, 30, 60, 120, -1}.indexOf(rate));
        choosePause(box, rate == 0 ? 0 : box == own ? at + 1 : at);
    }
    // Waits for the question to be open; false when it does not open.
    bool asked(QQuickItem* box) {
        return waitFor([&] { return questionOf(box)->property("opened").toBool(); }, kWaitMs) && settle(w.window);
    }
    bool closed(QQuickItem* box) { return waitFor([&] { return !asking(box); }, kWaitMs) && settle(w.window); }
    // Clicks the open question's button and waits for it to close.
    bool answer(QQuickItem* box, const char* text) {
        auto* footer = questionOf(box)->property("footer").value<QQuickItem*>();
        QQuickItem* button = footer != nullptr ? buttonNamed(footer, QString::fromLatin1(text)) : nullptr;
        if (button == nullptr) {
            return false;
        }
        clickOn(w.window, button);
        return closed(box);
    }
    // Two status reads sent and landed after every change so far ended: a setter sent before this is in `sent`,
    // and what the selectors show comes from the daemon.
    bool landed() {
        using Progress = ApplyController::Progress;
        const auto idle = [&] {
            return s.applier.frameRateState() != Progress::Working && s.applier.screenFrameRateState() != Progress::Working;
        };
        bool ok = true;
        for (int i = 0; ok && i < 2; ++i) {
            bool read = false;
            const auto c = QObject::connect(&s.daemon, &DaemonClient::statusRead, [&] { read = true; });
            ok = waitFor(idle, kWaitMs);
            s.daemon.refresh();
            ok = ok && waitFor([&] { return read; }, kWaitMs);
            QObject::disconnect(c);
        }
        return ok && settle(w.window);
    }
    // The frame-rate setters that arrived since `mark`.
    QString sent() const {
        QStringList out;
        for (const FakeCall& c : s.daemonFake.calls.mid(mark)) {
            if (c.member == u"SetFrameRate" || c.member == u"SetMonitorFrameRate") {
                out.append(c.member + u' ' + c.args.value(0).toString() + (c.args.size() > 1 ? u' ' + c.args.value(1).toString() : QString()));
            }
        }
        return out.join(QStringLiteral(", "));
    }
    // `output` selected, with the given settings in force: JSON as GetStatus carries them, undefined for a
    // screen with none of its own.
    bool begin(const QString& output, const QJsonValue& everyScreen, const QJsonValue& ownRate) {
        const int id = s.daemonFake.outputs.value(output, -1);
        s.daemonFake.frameRate = everyScreen;
        if (ownRate.isUndefined()) {
            s.daemonFake.screenFrameRate.remove(id);
        } else {
            s.daemonFake.screenFrameRate.insert(id, ownRate);
        }
        const bool ready = id >= 0 && w.client.select(output) && landed() && !asking(every) && !asking(own) && every->isEnabled() &&
                           own->isEnabled();
        mark = s.daemonFake.calls.size();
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

// Run before anything has set a frame rate or selected a screen.
void frameRatesFromStart(Window& w, QQuickItem* root, Services& s) {
    // GOAL: P4.384 -- from the app's start, with no frame rate ever chosen, the every-screen selector shows 25
    //       and a screen's own "Same as all screens".
    // WHY-THIS-SHAPE: first in the file and with no setting touched: any change of the rate makes a selector
    //       that came up blank look right from then on.
    // CONTROL: control_batch.sh, 2026-12-13, each alone, reverted (bytes restored, green again), in
    //       app/qml/FrameRateChoice.qml: `currentIndex: root.shownIndex()` made `root.indexOfValue(root.shown)` ->
    //       "FAIL: P4.384: at the start the every-screen selector shows "Set by a newer WallpaperX""; made one too
    //       many for one screen -> "... at the start DP-1's selector shows "15 frames a second"". The first break
    //       leaves DP-1's green: a blank box falls back to its first entry.
    if (!waitFor([&] { return s.daemon.state() == DaemonClient::State::Ready; }, kWaitMs) || !settle(w.window)) {
        testing::harnessFailure("P4.384: the stand-in daemon's first status never reached the window");
        return;
    }
    everyScreenSettings(w.window, true);
    const QQuickItem* every = rateSelector(root, 6);
    const QString everyShows = every != nullptr ? every->property("displayText").toString() : QStringLiteral("(no selector)");
    expect(everyShows == u"25 frames a second", QStringLiteral("P4.384: at the start the every-screen selector shows \"%1\"").arg(everyShows));
    everyScreenSettings(w.window, false);
    if (!w.show("P4.384", layoutOf({{"DP-1", 1, 0, 0, 1920, 1080}, {"HDMI-A-1", 2, 1920, 0, 1920, 1080}}), QSize(1280, 800)) ||
        !w.client.select(QStringLiteral("DP-1")) || !settle(w.window)) {
        testing::harnessFailure("P4.384: DP-1 could not be selected");
        return;
    }
    const QQuickItem* own = rateSelector(root, 7);
    const QString ownShows = own != nullptr ? own->property("displayText").toString() : QStringLiteral("(no selector)");
    expect(ownShows == u"Same as all screens", QStringLiteral("P4.384: at the start DP-1's selector shows \"%1\"").arg(ownShows));
}

void frameRateQuestion(Window& w, QQuickItem* root, Services& s) {
    FakeDaemon& fake = s.daemonFake;
    const QString dp1 = QStringLiteral("DP-1");
    const QString hdmi = QStringLiteral("HDMI-A-1");
    fake.outputs.insert(hdmi, fake.outputs.value(hdmi, fake.outputs.value(dp1, 0) + 1));
    everyScreenSettings(w.window, true);
    RateBoxes r{w, s};
    r.every = rateSelector(root, 6);
    r.own = rateSelector(root, 7);
    if (r.every == nullptr || r.own == nullptr || RateBoxes::questionOf(r.every) == nullptr || RateBoxes::questionOf(r.own) == nullptr) {
        expect(false, QStringLiteral("P4.382: the window shows no two frame-rate selectors that can ask"));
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
    // CONTROL: control_batch.sh, 2026-12-13, each alone, reverted (bytes restored, green again), in
    //       app/qml/FrameRateChoice.qml: never asking -> "FAIL: P4.382: every screen with 25 in force ..., 60 chosen:
    //       asked 0 ..."; asking for every heavier choice, up or down -> "... 120 in force ..., 60 chosen: asked 1
    //       and sent []"; asking for every step up -> "... 15 in force ..., 25 chosen: asked 1"; place() not taking 0
    //       and an unknown setting as every screen's -> "DP-1 with none of its own in force and 60 for every screen,
    //       60 chosen: asked 1"; `onAccepted` deleted -> "accepted 1, sent []"; `onRejected` also sending ->
    //       "cancelled 1, after which it was sent [SetFrameRate 60]"; the choice sent as the question opens ->
    //       "nothing sent before the answer 0"; onAccepted sending `question.applied` -> "... 60 for every screen, 0
    //       chosen: accepted 1, sent [SetMonitorFrameRate 0 60]"; `applied` set to the choice itself -> "FAIL:
    //       P4.383: ... the question reads "Drawing moving wallpapers at 0 frames a second ..."".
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
        if (!r.begin(row.output, row.every, row.own)) {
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
    // CONTROL: control_batch.sh, 2026-12-13, each alone, reverted (bytes restored, green again), in
    //       app/qml/FrameRateChoice.qml: `onOutputChanged` deleted -> "FAIL: P4.383: the question was DP-1's,
    //       HDMI-A-1 selected: it was open 1 and closed by itself 0", made to accept instead -> "... closed by itself
    //       1; the daemon (there 1) was sent [SetMonitorFrameRate 1 60]"; `onEveryScreenChanged` deleted -> both
    //       every-screen lines "closed by itself 0"; the close in `onEnabledChanged` deleted -> both daemon-gone
    //       lines "closed by itself 0".
    // COVERAGE-ASSERT: all five cases were graded.
    struct Closing {
        const char* what;
        bool onOwn;
        std::function<void()> act;
    };
    const auto change = [&] {
        fake.frameRate = 15;
        s.daemon.refresh();
    };
    const Closing closings[] = {
        {"DP-1's, HDMI-A-1 selected", true, [&] { w.client.select(hdmi); }},
        {"DP-1's, the every-screen setting changed", true, change},
        {"every screen's, the every-screen setting changed", false, change},
        {"DP-1's, the daemon gone", true, [&] { fake.stop(); }},
        {"every screen's, the daemon gone", false, [&] { fake.stop(); }},
    };
    int closingsGraded = 0;
    for (const Closing& c : closings) {
        QQuickItem* box = c.onOwn ? r.own : r.every;
        if (!r.begin(dp1, 25, none)) {
            testing::harnessFailure(std::string("P4.383: ") + c.what + ": the settings to start from never reached the window");
            return;
        }
        r.choose(box, 60);
        const bool open = r.asked(box);
        c.act();
        const bool gone = r.closed(box);
        r.dismiss();
        const QString fault = fake.start();
        const bool back = fault.isEmpty() && waitFor([&] { return s.daemon.state() == DaemonClient::State::Ready; }, kWaitMs) && r.landed();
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
    // CONTROL: control_batch.sh, 2026-12-13, each alone, reverted (bytes restored, green again), in
    //       app/daemon/daemon_client.cpp: setFrameRate()'s record emptied -> "FAIL: P4.384: SetFrameRate 30 accepted,
    //       the next status not yet read (1): the selector shows "25 frames a second" ..."; setScreenFrameRate()'s
    //       insert deleted -> "SetMonitorFrameRate 15 accepted ...: the selector shows "Same as all screens""; its
    //       remove deleted -> "SetMonitorFrameRate 0 accepted ...: the selector shows "15 frames a second"".
    if (!r.begin(dp1, 25, none)) {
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
        fake.hold = {QString::fromLatin1(c.member)};
        r.choose(c.box, c.rate);
        const bool held = waitFor([&] { return fake.held.size() == 1; }, kWaitMs);
        fake.hold = {QStringLiteral("GetStatus")};
        fake.release();
        const bool taken = held && waitFor([&] {
            return (c.box == r.own ? s.applier.screenFrameRateState() : s.applier.frameRateState()) == ApplyController::Progress::Done &&
                   std::ranges::any_of(fake.held, [](const QDBusMessage& m) { return m.member() == u"GetStatus"; });
        }, kWaitMs) && settle(w.window);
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
    // CONTROL: control_batch.sh, 2026-12-13, each alone, reverted (bytes restored, green again): frameRateOf()'s
    //       "screen" test deleted (app/daemon/daemon_client.cpp) -> "FAIL: P4.384: with the daemon reporting "screen"
    //       for both, the selectors show "Set by a newer WallpaperX" and "Set by a newer WallpaperX"".
    if (!r.begin(dp1, screen, screen)) {
        testing::harnessFailure("P4.384: \"screen\" for both selectors was never read by the app");
        return;
    }
    expect(RateBoxes::shows(r.every) == QLatin1StringView(kAsFast) && RateBoxes::shows(r.own) == QLatin1StringView(kAsFast),
           QStringLiteral("P4.384: with the daemon reporting \"screen\" for both, the selectors show \"%1\" and \"%2\"")
               .arg(RateBoxes::shows(r.every), RateBoxes::shows(r.own)));
}

// One of the settings of every screen that are a few choices: its row in the window, its method, where the stand-in
// daemon holds it, and its choices.
struct OtherAppSetting {
    struct Choice {
        const char* action;
        const char* words;
    };
    const char* goal;
    const char* title;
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

// The selector of the setting `title` names, with that title on screen: the two settings' differ in nothing else.
QQuickItem* otherAppSelector(QQuickItem* root, const char* title) {
    const QString name = QString::fromLatin1(title);
    for (QQuickItem* setting : allInheriting(root, "QQuickColumnLayout")) {
        if (!setting->isVisible() || setting->property("title").toString() != name || labelStarting(setting, name) == nullptr) {
            continue;
        }
        for (QQuickItem* box : allInheriting(setting, "QQuickComboBox")) {
            if (box->isVisible()) {
                return box;
            }
        }
    }
    return nullptr;
}

void otherAppChoice(Window& w, QQuickItem* root, Services& s, const OtherAppSetting& setting) {
    using Progress = ApplyController::Progress;
    FakeDaemon& fake = s.daemonFake;
    const QString goal = QLatin1StringView(setting.goal) + QStringLiteral(": ");
    const QString method = QString::fromLatin1(setting.method);
    const auto state = [&] { return (s.applier.*setting.state)(); };
    everyScreenSettings(w.window, true);
    QQuickItem* box = otherAppSelector(root, setting.title);
    if (box == nullptr) {
        expect(false, goal + QStringLiteral("the settings for every screen show no selector under \"%1\"").arg(QLatin1StringView(setting.title)));
        return;
    }
    const auto shows = [&] { return box->property("displayText").toString(); };
    // The daemon's setting changed by somebody else, and read by the app.
    const auto inForce = [&](const QJsonValue& action, bool reported) {
        fake.*setting.held = action;
        fake.*setting.reported = reported;
        bool read = false;
        const auto c = QObject::connect(&s.daemon, &DaemonClient::statusRead, [&] { read = true; });
        s.daemon.refresh();
        const bool ok = waitFor([&] { return read; }, kWaitMs) && settle(w.window);
        QObject::disconnect(c);
        return ok;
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

    // GOAL: P4.400, P4.416, P4.435, P4.443 -- the selector offers the choices of its shared list, in its order, in these words,
    //       and shows the one in force, by whoever it was set.
    // WHY-THIS-SHAPE: names and words are written out, and the names are compared with the shared table too, so
    //       neither a choice missing from the selector nor one added to the table alone passes. Each choice is
    //       put in force at the daemon, so what the selector shows cannot be its own last choice.
    // CONTROL: control_batch.sh, 2026-12-13 (T48b), again 2026-12-14 (T50b) but for actionNames(), each alone, reverted: the words of
    //       "mute" and "pause" exchanged for audio (app/qml/EveryScreenSettings.qml) -> "P4.416: entry 1 is mute ..." red; the
    //       audio selector given the other's list (the same file) -> "P4.416: 3 choices graded, the selector has 5"
    //       red; in app/daemon/daemon_client.cpp, actionNames() without its last name -> "P4.400: 5 choices graded,
    //       the selector has 4" red, and readAction() reading every known choice as "mute" -> "P4.400: entry 0 is
    //       keep_running ..." red.
    //       For the two settings of scenes (2026-12-14, T50b, each alone, reverted, app/qml/EveryScreenSettings.qml): "disabled"
    //       worded "Enabled" -> "P4.435: entry 0 is disabled ..."; the textures' selector setting the post-processing ->
    //       "P4.435: picking high_quality sent [] ...", from the check of what a pick sends.
    //       For the battery (2026-12-14, T51b, alone, reverted, app/qml/EveryScreenSettings.qml): its two words exchanged ->
    //       "P4.443: entry 0 is keep_running "Pause" ...".
    // COVERAGE-ASSERT: the choices put in force are as many as the shared table has.
    const QList<OtherAppSetting::Choice>& choices = setting.choices;
    const QString another = QString::fromLatin1(choices[1].action);
    int graded = 0;
    for (qsizetype i = 0; i < choices.size(); ++i) {
        const QString action = QString::fromLatin1(choices[i].action);
        QVariant value;
        QVariant words;
        QMetaObject::invokeMethod(box, "valueAt", Q_RETURN_ARG(QVariant, value), Q_ARG(int, int(i)));
        QString text;
        QMetaObject::invokeMethod(box, "textAt", Q_RETURN_ARG(QString, text), Q_ARG(int, int(i)));
        const bool read = inForce(action, true);
        const bool inTable = setting.sharedNames.value(i) == action;
        expect(read && inTable && value.toString() == action && text == QLatin1StringView(choices[i].words) && shows() == text,
               goal + QStringLiteral("entry %1 is %2 \"%3\" (shared list agrees %4); with %5 in force (read %6) the selector shows \"%7\"")
                   .arg(i).arg(value.toString(), text).arg(inTable).arg(action).arg(read).arg(shows()));
        ++graded;
    }
    expect(graded == setting.sharedNames.size() && box->property("count").toInt() == graded,
           goal + QStringLiteral("%1 choices graded, the selector has %2").arg(graded).arg(box->property("count").toInt()));

    // GOAL: P4.400, P4.416, P4.435, P4.443 -- picking a choice sends it once, the selector shows it while the daemon has not answered
    //       and is greyed out meanwhile, and shows it once the daemon has it.
    // WHY-THIS-SHAPE: the setter is held, so "while" is a state and not a race; one pick per choice, each from
    //       another one in force, so a pick that sent a fixed name is seen.
    // CONTROL: control_batch.sh, 2026-12-13, each alone, reverted (bytes restored, green again):
    //       setOtherAppFullscreen() sending "stop" (app/daemon/daemon_client.cpp, T50b) -> "P4.400: picking
    //       keep_running sent [stop] ..." red; for T50b, the first selector not showing the pending choice
    //       (app/qml/EveryScreenSettings.qml) -> the same line red; none greyed while a choice is sent (app/qml/SettingChoice.qml, T48b)
    //       -> the same with "greyed 0"; the audio selector setting the other setting (app/qml/EveryScreenSettings.qml, T50b) ->
    //       "P4.416: picking keep_running sent [] ..." red; the battery selector calling setOtherAppAudio (the same file,
    //       2026-12-14, T51b) -> "P4.443: picking keep_running sent [] (held 0) ..." red.
    for (int i = 0; i < int(choices.size()); ++i) {
        const QString action = QString::fromLatin1(choices[i].action);
        if (!inForce(QString::fromLatin1(choices[(i + 1) % choices.size()].action), true)) {
            testing::harnessFailure((goal + QStringLiteral("the stand-in's setting never reached the window")).toStdString());
            return;
        }
        const qsizetype mark = fake.calls.size();
        fake.hold = {method};
        choosePause(box, i);
        const bool held = waitFor([&] { return fake.held.size() == 1; }, kWaitMs) && settle(w.window);
        const QString during = shows();
        const bool greyed = !box->isEnabled();
        fake.hold.clear();
        fake.release();
        const bool done = waitFor([&] { return state() == Progress::Done; }, kWaitMs) && settle(w.window);
        expect(held && sent(mark) == action && during == QLatin1StringView(choices[i].words) && greyed && done && box->isEnabled() &&
                   shows() == during && fake.*setting.held == QJsonValue(action),
               goal + QStringLiteral("picking %1 sent [%2] (held %3), showed \"%4\" greyed %5 meanwhile; done %6, then \"%7\" usable %8")
                   .arg(action, sent(mark)).arg(held).arg(during).arg(greyed).arg(done).arg(shows()).arg(box->isEnabled()));
    }

    // GOAL: P4.400, P4.416, P4.435, P4.443 -- the selector is greyed out without a daemon, and with one that has no such setting, where
    //       it shows nothing; a choice this app does not know is said to be a newer one's, and can be replaced.
    // WHY-THIS-SHAPE: usable before and after each, so a selector that is always greyed fails.
    // CONTROL: control_batch.sh, 2026-12-13 (T48b), each alone, reverted (bytes restored, green again): in
    //       app/qml/SettingChoice.qml, `root.known` dropped from `enabled:` -> "an older daemon (read 1): greyed 0"
    //       and "no daemon (gone 1): greyed 0" in the one red line; "Set by a newer WallpaperX" made empty -> "usable
    //       1 showing """ red; the audio selector asking whether the other setting is known
    //       (app/qml/EveryScreenSettings.qml, 2026-12-14, T50b) ->
    //       the "P4.416: usable ..." line red; the battery selector asking whether the audio setting is known (the same file,
    //       2026-12-14, T51b) -> "P4.443: usable 1; an older daemon (read 1): greyed 0 ..." red.
    {
        const bool before = inForce(another, true) && box->isEnabled();
        const bool older = inForce(another, false);
        const bool olderGreyed = !box->isEnabled();
        const QString olderShows = shows();
        const bool newer = inForce(QJsonValue::Null, true);
        const bool newerUsable = box->isEnabled();
        const QString newerShows = shows();
        fake.stop();
        const bool gone = waitFor([&] { return s.daemon.state() == DaemonClient::State::Unavailable; }, kWaitMs) && settle(w.window);
        const bool goneGreyed = !box->isEnabled();
        const QString why = fake.start();
        const bool back = why.isEmpty() && waitFor([&] { return s.daemon.state() == DaemonClient::State::Ready; }, kWaitMs) &&
                          inForce(another, true) && box->isEnabled();
        expect(before && older && olderGreyed && olderShows.isEmpty() && newer && newerUsable &&
                   newerShows == u"Set by a newer WallpaperX" && gone && goneGreyed && back,
               goal + QStringLiteral("usable %1; an older daemon (read %2): greyed %3 showing \"%4\"; a newer choice (read %5): usable %6 "
                              "showing \"%7\"; no daemon (gone %8): greyed %9; back and usable %10")
                   .arg(before).arg(older).arg(olderGreyed).arg(olderShows).arg(newer).arg(newerUsable).arg(newerShows)
                   .arg(gone).arg(goneGreyed).arg(back));
    }

    // GOAL: P4.400, P4.416, P4.435, P4.443 -- a refused change says so in the window, and the selector goes back to the choice in force.
    // CONTROL: control_batch.sh, 2026-12-13, each alone, reverted (bytes restored, green again): the message label
    //       given `text: ""` (app/qml/SettingRow.qml, T50b) -> "a refused choice (failed 1) says """ red; the
    //       audio selector given the other's message (app/qml/EveryScreenSettings.qml, T50b) -> the same for P4.416; ApplyController
    //       keeping the refused choice as the pending one (app/daemon/apply_controller.h, T47a) -> "leaves the
    //       selector on "Stop (free memory)"" red; the battery selector given the audio one's message
    //       (app/qml/EveryScreenSettings.qml, 2026-12-14, T51b) -> "P4.443: a refused choice (failed 1) says """ red. onActivated not restoring the binding stays green: the pending
    //       choice coming and going moves the selector anyway.
    fake.refuse.insert(method,
                       {QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("disk full")});
    choosePause(box, int(choices.size()) - 1);
    const bool failed = waitFor([&] { return state() == Progress::Failed; }, kWaitMs) && settle(w.window);
    const QQuickItem* label = labelStarting(root, QString::fromLatin1(setting.notChanged));
    const QString said = label != nullptr ? label->property("text").toString() : QString();
    expect(failed && said.endsWith(u"disk full") && shows() == QLatin1StringView(choices[1].words) && box->isEnabled(),
           goal + QStringLiteral("a refused choice (failed %1) says \"%2\" and leaves the selector on \"%3\", usable %4")
               .arg(failed).arg(said, shows()).arg(box->isEnabled()));
    fake.refuse.clear();
}

// GOAL: P4.443 -- "While on battery" comes straight after "Other application playing audio", and before the settings
//       for scenes.
// WHY-THIS-SHAPE: the two selectors' places in the window, not their order in the file, which a layout could show in
//       another order; "straight after" is no visible selector between the two.
// CONTROL: control_batch.sh 2026-12-14 (T51b), each alone, reverted: the battery setting moved before the audio one
//       (app/qml/EveryScreenSettings.qml) -> "P4.443: "While on battery:" is shown straight after ... (at 432, after
//       526, 0 selectors between)" red.
void batteryAfterAudio(Window& w, QQuickItem* root) {
    everyScreenSettings(w.window, true);
    QQuickItem* audio = otherAppSelector(root, "Other application playing audio:");
    QQuickItem* battery = otherAppSelector(root, "While on battery:");
    if (audio == nullptr || battery == nullptr) {
        expect(false, QStringLiteral("P4.443: the audio selector (%1) or the battery one (%2) is not shown").arg(audio != nullptr).arg(battery != nullptr));
        return;
    }
    const qreal from = audio->mapToScene({0, 0}).y();
    const qreal to = battery->mapToScene({0, 0}).y();
    // The settings' own layout: combo boxes of the main window lie at the same heights behind the dialog.
    QQuickItem* setting = audio;
    while (setting != nullptr && setting->property("title").toString() != u"Other application playing audio:") {
        setting = setting->parentItem();
    }
    QQuickItem* settings = setting != nullptr ? setting->parentItem() : nullptr;
    if (settings == nullptr) {
        testing::harnessFailure("P4.443: the audio selector's setting has no layout around it");
        return;
    }
    int between = 0;
    for (QQuickItem* box : allInheriting(settings, "QQuickComboBox")) {
        const qreal y = box->mapToScene({0, 0}).y();
        between += box->isVisible() && box != audio && box != battery && y > from && y < to ? 1 : 0;
    }
    expect(to > from && between == 0,
           QStringLiteral("P4.443: \"While on battery:\" is shown straight after \"Other application playing audio:\" (at %1, after %2, "
                          "%3 selectors between)").arg(to).arg(from).arg(between));
}

// A switch for every scene: what it is called, what it sends, and where the stand-in daemon and the app keep it.
struct SceneSwitch {
    QString goal, text, method;
    QJsonValue FakeDaemon::* value;
    bool FakeDaemon::* reported;
    ApplyController::Progress (ApplyController::*state)() const;
};
// The daemon's status read anew and shown.
bool readAnew(Window& w, Services& s) {
    bool done = false;
    const auto c = QObject::connect(&s.daemon, &DaemonClient::statusRead, [&] { done = true; });
    s.daemon.refresh();
    const bool ok = waitFor([&] { return done; }, kWaitMs) && settle(w.window);
    QObject::disconnect(c);
    return ok;
}
// The switch as it is seen with that at the daemon: its value, and whether it can be used.
QString switchShows(Window& w, Services& s, const SceneSwitch& of, const QQuickItem* box, const QJsonValue& value, bool reported) {
    s.daemonFake.*of.value = value;
    s.daemonFake.*of.reported = reported;
    return readAnew(w, s) ? QStringLiteral("%1%2").arg(box->property("checked").toBool() ? u"on" : u"off", box->isEnabled() ? u"" : u" greyed")
                          : QStringLiteral("(not read)");
}
// The switch, in sight in the settings for every screen; null, said, for none.
QQuickItem* sceneSwitch(Window& w, QQuickItem* root, Services& s, const SceneSwitch& of) {
    using Progress = ApplyController::Progress;
    FakeDaemon& fake = s.daemonFake;
    const auto& [goal, text, method, valueAt, reportedAt, state] = of;
    everyScreenSettings(w.window, true);
    QQuickItem* const box = buttonNamed(root, text);
    if (box == nullptr || scrolledBy(box) == nullptr || !bringIntoView(scrolledBy(box), box)) {
        expect(false, QStringLiteral("%1: the settings for every screen show no \"%2\" switch").arg(goal, text));
        return nullptr;
    }
    const auto shows = [&](const QJsonValue& value, bool reported) { return switchShows(w, s, of, box, value, reported); };
    const auto ended = [&](Progress want) { return waitFor([&] { return (s.applier.*of.state)() == want; }, kWaitMs) && settle(w.window); };

    // GOAL: P4.452, P4.475 -- the switch shows what the daemon has, whoever set it, and cannot be used with a daemon that has no such setting.
    // CONTROL: control_batch.sh 2026-12-16 (T60a), each alone, reverted: either row not asking whether the setting is known
    //       (app/qml/EveryScreenSettings.qml) -> "<goal>: with off, on, no such setting and on in force ..." red.
    const QStringList seen{shows(QStringLiteral("off"), true), shows(QStringLiteral("on"), true), shows({}, false), shows(QStringLiteral("on"), true)};
    expect(seen == QStringList{QStringLiteral("off"), QStringLiteral("on"), QStringLiteral("off greyed"), QStringLiteral("on")},
           QStringLiteral("%1: with off, on, no such setting and on in force the switch shows [%2]").arg(goal, seen.join(u',')));

    // GOAL: P4.452, P4.475 -- a click sends the other value once; until the daemon answers the switch shows it and cannot be used, and after
    //       it shows what the daemon has.
    // WHY-THIS-SHAPE: the setter is held, so "until" is a state and not a race; from each value, so a fixed one is seen.
    // CONTROL: control_batch.sh 2026-12-15 (T52c), reverted: "on" always sent (app/daemon/daemon_client.cpp, q_fixed); 2026-12-16
    //       (T60a), each alone, reverted: either row not showing the pending value (app/qml/EveryScreenSettings.qml) -> "<goal>: a
    //       click with on in force ...".
    for (const bool on : {true, false}) {
        static_cast<void>(shows(on ? QStringLiteral("on") : QStringLiteral("off"), true));
        const qsizetype mark = fake.calls.size();
        fake.hold = {method};
        clickOn(w.window, box);
        const bool held = waitFor([&] { return fake.held.size() == 1; }, kWaitMs) && settle(w.window);
        const bool during = box->property("checked").toBool() == !on && !box->isEnabled();
        fake.hold.clear();
        fake.release();
        const bool done = ended(Progress::Done) && box->isEnabled() && box->property("checked").toBool() == !on;
        QStringList sent;
        for (const FakeCall& c : fake.calls.mid(mark)) {
            if (c.member == method) sent.append(c.args.value(0).toString());
        }
        expect(held && during && done && sent == QStringList{on ? QStringLiteral("off") : QStringLiteral("on")},
               QStringLiteral("%6: a click with %1 in force sent [%2] (held %3), shown and greyed meanwhile %4, kept after %5")
                   .arg(on ? u"on" : u"off", sent.join(u',')).arg(held).arg(during).arg(done).arg(goal));
    }
    return box;
}

// P4.451, P4.452: the "Compress pictures" switch, and the note at the wallpaper of a screen. `scene` is listed and usable.
void pictureCompression(Window& w, QQuickItem* root, LibraryManager& library, Services& s, const QString& scene) {
    using Progress = ApplyController::Progress;
    FakeDaemon& fake = s.daemonFake;
    const SceneSwitch compress{QStringLiteral("P4.452"), QStringLiteral("Compress pictures"), QStringLiteral("SetPictureCompression"),
                               &FakeDaemon::pictureCompression, &FakeDaemon::reportsPictureCompression, &ApplyController::pictureCompressionState};
    const QString method = compress.method;
    QQuickItem* const box = sceneSwitch(w, root, s, compress);
    if (box == nullptr) {
        return;
    }
    const auto read = [&] { return readAnew(w, s); };
    const auto shows = [&](const QJsonValue& value, bool reported) { return switchShows(w, s, compress, box, value, reported); };
    const auto ended = [&](Progress want) {
        return waitFor([&] { return s.applier.pictureCompressionState() == want; }, kWaitMs) && settle(w.window);
    };

    // GOAL: P4.452 -- a change refused says why at the switch, which shows the daemon's value again; one refused after the settings were
    //       closed says so in the main window.
    // CONTROL: control_batch.sh 2026-12-15 (T52c), each alone, reverted: the row given no message (app/qml/EveryScreenSettings.qml,
    //       q_untold, again 2026-12-16, T60a) -> "P4.452: a refused change ..."; the main window's label without this one (app/qml/Main.qml, q_late) ->
    //       "P4.452: a change refused (1) with the settings closed says "" ...".
    const auto told = [&] {
        const QQuickItem* label = labelStarting(root, QStringLiteral("Picture compression was not changed."));
        return label != nullptr ? label->property("text").toString() : QString();
    };
    static_cast<void>(shows(QStringLiteral("on"), true));
    const auto refusal = QPair{QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("disk full")};
    fake.refuse.insert(method, refusal);
    clickOn(w.window, box);
    const bool failed = ended(Progress::Failed);
    expect(failed && told().endsWith(u"disk full") && box->property("checked").toBool() && box->isEnabled(),
           QStringLiteral("P4.452: a refused change (failed %1) says \"%2\", the switch on %3").arg(failed).arg(told()).arg(box->property("checked").toBool()));
    fake.refuse.clear();
    fake.hold = {method};
    clickOn(w.window, box);
    const bool late = waitFor([&] { return fake.held.size() == 1; }, kWaitMs);
    everyScreenSettings(w.window, false);
    const QString before = told();
    fake.refuseAt(0, refusal.first, refusal.second);
    fake.hold.clear();
    const bool failedLate = late && ended(Progress::Failed);
    expect(failedLate && before.isEmpty() && told().endsWith(u"disk full"),
           QStringLiteral("P4.452: a change refused (%1) with the settings closed says \"%2\", before it \"%3\"").arg(failedLate).arg(told(), before));

    // GOAL: P4.451 -- the note why a scene's pictures are not compressed stands at that scene, open in the library, while the selected
    //       screen shows it and the daemon gives one; not once it gives none.
    // CONTROL: control_batch.sh 2026-12-15 (T52c), reverted: the label given no text (app/qml/WallpaperDetail.qml, n_atscene) ->
    //       "P4.451: at the scene the note reads [] ...".
    const int dp1 = fake.outputs.value(QStringLiteral("DP-1"), -1);
    if (dp1 < 0 || !w.client.select(QStringLiteral("DP-1")) || !library.select(scene)) {
        testing::harnessFailure("P4.451: the scene could not be opened with DP-1 selected");
        return;
    }
    const auto wallpapers = fake.wallpapers;
    const auto screens = fake.screens;
    fake.wallpapers.insert(dp1);
    fake.screens.insert(dp1, FakeDaemon::Shown{QStringLiteral("scene"), library.selectedWallpaper().assetPath, {}});
    const auto noted = [&](const QJsonObject& says) {
        fake.wallpaperExtras.insert(dp1, QJsonObject{{QStringLiteral("scene"), says}});
        const QQuickItem* label = read() ? labelStarting(root, QStringLiteral("This screen shows the scene's pictures uncompressed")) : nullptr;
        return label != nullptr ? label->property("text").toString() : QString();
    };
    const QString given = noted({{QStringLiteral("pictures_not_compressed"), QStringLiteral("no memory")}});
    const QString gone = noted({});
    expect(given.endsWith(u"no memory") && gone.isEmpty(), QStringLiteral("P4.451: at the scene the note reads [%1], and after [%2]").arg(given, gone));
    fake.wallpaperExtras.remove(dp1);
    fake.wallpapers = wallpapers;
    fake.screens = screens;
    static_cast<void>(read());
    library.clearSelection();
}

// P4.435, P4.436: the settings for scenes, why a change failed, and the wheel over them. `steam` holds no item yet.
void sceneSettings(Window& w, QQuickItem* root, LibraryManager& library, Services& s, const QString& steam) {
    using Progress = ApplyController::Progress;
    FakeDaemon& fake = s.daemonFake;
    const auto shown = [&](const char* text) {
        qsizetype n = 0;
        for (QQuickItem* item : allInheriting(root, "QQuickItem")) {
            n += item->isVisible() && item->property("text").toString().contains(QString::fromUtf8(text)) ? 1 : 0;
        }
        return int(n);
    };

    // GOAL: P4.435 -- the settings for scenes are shown only while the library lists a scene, one that cannot be used too.
    // WHY-THIS-SHAPE: one item, first without its package and then with it, so only whether it can be used differs.
    // CONTROL: control_batch.sh 2026-12-14 (T50b), each alone, reverted: holdsScenes() asking for a usable one
    //       (app/library/library_manager.cpp, app-usable-only) -> "... shown with an unusable one 0, ..."; the section's `visible`
    //       made true (app/qml/EveryScreenSettings.qml, app-always-there) -> "P4.435: the scenes' settings are hidden with no scene
    //       0, ..."; the Settings button's onClicked emptied (app/qml/Main.qml, app-no-button) -> "the "Settings for every screen"
    //       dialog did not open from the "Settings" button".
    everyScreenSettings(w.window, true);
    const bool none = !library.holdsScenes() && shown("Wallpaper Engine scenes") == 0 && otherAppSelector(root, "Preset:") == nullptr;
    Entries item = sceneItem(QStringLiteral("Night"));
    const auto package = item.takeLast();
    const auto listed = [&](bool usable) {
        library.rescan();
        return waitFor([&] {
            return std::ranges::any_of(library.wallpapers(), [&](const Wallpaper& found) { return found.title == u"Night" && found.usable() == usable; });
        }, kWaitMs) && settle(w.window);
    };
    const auto offered = [&] { return shown("Wallpaper Engine scenes") == 1 && otherAppSelector(root, "Preset:") != nullptr; };
    if (!writeItem(steam, QStringLiteral("3001"), item).isEmpty() || !listed(false)) {
        testing::harnessFailure("P4.435: the scene with no package was not listed as one that cannot be used");
        return;
    }
    const bool unusable = offered();
    if (!writeBytes(steamItemFolder(steam) + QStringLiteral("/3001/") + package.first, package.second) || !listed(true)) {
        testing::harnessFailure("P4.435: the scene was not listed as usable");
        return;
    }
    const bool usable = offered();
    expect(none && unusable && usable,
           QStringLiteral("P4.435: the scenes' settings are hidden with no scene %1, shown with an unusable one %2, with a usable one %3")
               .arg(none).arg(unusable).arg(usable));
    if (!usable) {
        return;
    }

    otherAppChoice(w, root, s,
                   {"P4.435", "Post-processing:", "SetPostProcessing", "Post-processing was not changed.", &FakeDaemon::postProcessing,
                    &FakeDaemon::reportsSceneQuality, &ApplyController::postProcessingState,
                    {{"disabled", "Disabled"}, {"enabled", "Enabled"}, {"ultra", "Ultra"}}, namesIn(kPostProcessing)});
    otherAppChoice(w, root, s,
                   {"P4.435", "Texture resolution:", "SetTextureResolution", "The texture resolution was not changed.",
                    &FakeDaemon::textureResolution, &FakeDaemon::reportsSceneQuality, &ApplyController::textureResolutionState,
                    {{"high_quality", "High Quality"}, {"high_performance", "High Performance"}, {"automatic", "Automatic"}},
                    namesIn(kTextureResolutions)});
    pictureCompression(w, root, library, s, steamItemFolder(steam) + QStringLiteral("/3001"));
    sceneSwitch(w, root, s,
                {QStringLiteral("P4.475"), QStringLiteral("Show the music playing"), QStringLiteral("SetMediaIntegration"),
                 &FakeDaemon::mediaIntegration, &FakeDaemon::reportsMediaIntegration, &ApplyController::mediaIntegrationState});
    everyScreenSettings(w.window, true);

    // GOAL: P4.432, P4.435 -- the preset shown is the one the frame rate and the post-processing in force come to, "None of
    //       these" for any other pair; picking one sends its name.
    // WHY-THIS-SHAPE: the pairs are put in force at the daemon and written out here. Two of them differ from a preset in the
    //       rate alone and two in the post-processing alone.
    // CONTROL: control_batch.sh 2026-12-14 (T50b), each alone, reverted: presetOf() comparing the rate alone
    //       (shared/scene_quality_setting.h, app-preset-by-rate) -> "P4.432: the presets shown are [...]"; setPreset() always
    //       sending low (app/daemon/daemon_client.cpp, app-preset-sent) -> "P4.432: picking Medium ... sent [SetPreset low] ...".
    const auto inForce = [&](int rate, const char* postProcessing) {
        fake.frameRate = rate;
        fake.postProcessing = QString::fromLatin1(postProcessing);
        bool read = false;
        const auto c = QObject::connect(&s.daemon, &DaemonClient::statusRead, [&] { read = true; });
        s.daemon.refresh();
        const bool ok = waitFor([&] { return read; }, kWaitMs) && settle(w.window);
        QObject::disconnect(c);
        return ok;
    };
    QQuickItem* const presets = otherAppSelector(root, "Preset:");
    const auto shows = [](QQuickItem* box) { return box->property("displayText").toString(); };
    QStringList got;
    for (const auto& [rate, glow] : {std::pair{15, "disabled"}, {15, "enabled"}, {25, "enabled"}, {30, "ultra"}, {25, "ultra"}, {15, "ultra"},
                                     {30, "enabled"}, {60, "ultra"}}) {
        got.append(inForce(rate, glow) ? shows(presets) : QStringLiteral("(not read)"));
    }
    expect(got == QStringList{QStringLiteral("Low"), QStringLiteral("Medium"), QStringLiteral("High"), QStringLiteral("Ultra"),
                              QStringLiteral("None of these"), QStringLiteral("None of these"), QStringLiteral("None of these"),
                              QStringLiteral("None of these")},
           QStringLiteral("P4.432: the presets shown are [%1]").arg(got.join(u',')));
    const qsizetype mark = fake.calls.size();
    choosePause(presets, 1);
    const bool set = waitFor([&] { return s.applier.presetState() == Progress::Done; }, kWaitMs) && settle(w.window);
    QStringList sent;
    for (const FakeCall& c : fake.calls.mid(mark)) {
        if (c.member.startsWith(u"Set")) {
            sent.append(c.member + u' ' + c.args.value(0).toString());
        }
    }
    expect(set && sent == QStringList{QStringLiteral("SetPreset medium")} && shows(presets) == u"Medium",
           QStringLiteral("P4.432: picking Medium (done %1) sent [%2] and shows \"%3\"").arg(set).arg(sent.join(u','), shows(presets)));

    // GOAL: P4.435 -- a change that fails while the settings are open says so there, once, and no more after they are closed;
    //       one answered after they were closed says so in the main window, and once only when they are opened again.
    // WHY-THIS-SHAPE: every shown text holding the reason is counted over the whole window, so the same sentence in both
    //       places at once, or left behind, shows. The late answer is held until the settings are closed.
    // CONTROL: control_batch.sh 2026-12-14 (T50b), each alone, reverted: in app/qml/EveryScreenSettings.qml, onAboutToHide
    //       dropped (app-not-forgotten) -> "... after closing them 1", and the message given to another setting's row
    //       (app-other-row) -> "... at its setting 0, ..."; in app/qml/Main.qml, the label shown with the settings open too
    //       (app-told-twice) -> "... with the settings open is shown 2 time(s) ...", and without this setting's message
    //       (app-late-untold) -> "... that came with the settings closed is shown 0 time(s) ...".
    QQuickItem* const glow = otherAppSelector(root, "Post-processing:");
    const auto failed = [&] { return waitFor([&] { return s.applier.postProcessingState() == Progress::Failed; }, kWaitMs) && settle(w.window); };
    fake.refuse.insert(QStringLiteral("SetPostProcessing"), {QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("first reason")});
    choosePause(glow, 0);
    const bool failedOpen = failed();
    const int whileOpen = shown("first reason");
    // Up to the row of the setting, which has its title.
    QQuickItem* row = glow;
    while (row != nullptr && row->property("title").toString() != u"Post-processing:") {
        row = row->parentItem();
    }
    const bool atItsSetting = row != nullptr && labelStarting(row, QStringLiteral("Post-processing was not changed.")) != nullptr;
    everyScreenSettings(w.window, false);
    const int onceClosed = shown("first reason");
    fake.refuse.clear();
    fake.hold = {QStringLiteral("SetPostProcessing")};
    everyScreenSettings(w.window, true);
    choosePause(glow, 0);
    const bool held = waitFor([&] { return fake.held.size() == 1; }, kWaitMs);
    everyScreenSettings(w.window, false);
    fake.refuseAt(0, QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("second reason"));
    fake.hold.clear();
    const bool failedLate = held && failed();
    const int inWindow = shown("second reason");
    everyScreenSettings(w.window, true);
    const int openedAgain = shown("second reason");
    everyScreenSettings(w.window, false);
    const int inTheEnd = shown("second reason");
    expect(failedOpen && whileOpen == 1 && atItsSetting && onceClosed == 0,
           QStringLiteral("P4.435: a failure (%1) with the settings open is shown %2 time(s), at its setting %3, after closing them %4")
               .arg(failedOpen).arg(whileOpen).arg(atItsSetting).arg(onceClosed));
    expect(failedLate && inWindow == 1 && openedAgain == 1 && inTheEnd == 0,
           QStringLiteral("P4.435: a failure (%1) that came with the settings closed is shown %2 time(s), once opened %3, closed again %4")
               .arg(failedLate).arg(inWindow).arg(openedAgain).arg(inTheEnd));

    // GOAL: P4.435 -- a texture change not answered in time says so without saying it was not changed, and the selector can
    //       be used and shows the daemon's value; the answer, when it comes, replaces that: the new value, or the reason.
    // WHY-THIS-SHAPE: the app's wait is its own setting (DaemonTimeouts::texturesMs), longer here than the usual answer takes
    //       and shorter than a test's patience. Nothing reads the daemon's status while the answer is out.
    // CONTROL: control_batch.sh 2026-12-14 (T50b), each alone, reverted, in app/daemon/apply_controller.cpp: the timer never
    //       started (app-no-limit) -> "P4.435: a texture change unanswered in time (0) ..."; its sentence "was not changed"
    //       (app-late-says-not) -> "... in time (1) says so 0 ..."; an answer after it passed over (app-late-ignored) -> "P4.435: a
    //       late yes (0) ...".
    everyScreenSettings(w.window, true);
    QQuickItem* const textures = otherAppSelector(root, "Texture resolution:");
    const char* const kLate = "The WallpaperX service has not finished changing the texture resolution: it is still at it, or it does not answer.";
    const auto late = [&](int choice) {
        fake.hold = {QStringLiteral("SetTextureResolution")};
        choosePause(textures, choice);
        return waitFor([&] { return fake.held.size() == 1 && s.applier.textureResolutionState() == Progress::Failed; }, kWaitMs) && settle(w.window);
    };
    fake.textureResolution = QStringLiteral("automatic");
    if (!inForce(25, "ultra") || shows(textures) != u"Automatic") {
        testing::harnessFailure("P4.435: automatic never reached the window");
        return;
    }
    const bool late1 = late(1);
    const bool said = shown(kLate) == 1 && shown("The texture resolution was not changed") == 0;
    const bool usableAgain = textures->isEnabled() && shows(textures) == u"Automatic";
    fake.hold.clear();
    fake.release();
    const bool yes = waitFor([&] { return s.applier.textureResolutionState() == Progress::Done; }, kWaitMs) && settle(w.window);
    const bool replaced = shown(kLate) == 0 && shows(textures) == u"High Performance";
    const bool late2 = late(0);
    fake.refuseAt(0, QStringLiteral("io.wallpaperx.Daemon.Error.RenderFailed"), QStringLiteral("monitor 1 has no room"));
    fake.hold.clear();
    const bool no = waitFor([&] { return shown("monitor 1 has no room") == 1; }, kWaitMs);
    const bool reason = shown("The texture resolution was not changed.") == 1 && shown(kLate) == 0;
    expect(late1 && said && usableAgain,
           QStringLiteral("P4.435: a texture change unanswered in time (%1) says so %2; the selector is usable and shows the old value %3")
               .arg(late1).arg(said).arg(usableAgain));
    expect(yes && replaced && late2 && no && reason,
           QStringLiteral("P4.435: a late yes (%1) replaces the sentence with the new value %2; a late no (%3, %4) with its reason %5")
               .arg(yes).arg(replaced).arg(late2).arg(no).arg(reason));
    fake.textureResolution = QStringLiteral("automatic");
    static_cast<void>(inForce(25, "ultra"));

    // GOAL: P4.436 -- the wheel over a selector of these settings scrolls them and changes nothing, and sideways neither.
    // WHY-THIS-SHAPE: a selector of this style takes the wheel only where it is told to, so it is told, and is given the same
    //       event itself first: it must change then, or its keeping still under the page's says nothing. LIMIT: this is Qt's
    //       own handling of the wheel, not that of KDE's style, whose selectors and sliders take it unasked.
    // CONTROL: control_batch.sh 2026-12-14 (T50b), each alone, reverted, in app/qml/WheelScroll.qml: the wheel's area put under the
    //       controls -> "P4.436: the wheel over a selector ..." and "P4.436: the sideways wheel over a selector ...". LIMIT: its
    //       second WheelHandler, for the sideways wheel, taken away alone stays green: offscreen that wheel ends at the area above
    //       the controls with or without it, so what it is for is seen only in KDE's own style.
    w.window.resize(800, 420);
    const bool small = waitFor([&] { return w.window.height() == 420; }, kWaitMs) && settle(w.window);
    QQuickItem* const view = scrolledBy(textures);
    const double room = view != nullptr ? view->property("contentHeight").toDouble() - view->height() : 0;
    if (!small || room < 130 || !bringIntoView(view, textures)) {
        notVerified("P4.436 in the settings", QStringLiteral("the settings do not scroll in a small window (room %1)").arg(room).toStdString());
    } else {
        const auto scrolled = [&] { return view->property("contentY").toDouble(); };
        const auto index = [&] { return textures->property("currentIndex").toInt(); };
        const auto landed = [&] {
            return waitFor([&] { return s.applier.textureResolutionState() != Progress::Working; }, kWaitMs) && settle(w.window);
        };
        textures->setProperty("wheelEnabled", true);
        wheelInto(textures, QPoint(0, 120));
        const bool takes = landed() && index() == 1;
        wheelInto(textures, QPoint(120, 0));
        const bool takesSideways = landed() && index() != 1;
        choosePause(textures, 1);
        landed();
        // From the end of the settings or near it, so the page is wheeled up.
        const qsizetype before = fake.calls.size();
        const double from = scrolled();
        wheelOver(w.window, textures, QPoint(0, 120));
        const double moved = from - scrolled();
        const bool kept = landed() && index() == 1;
        const bool nothing = std::ranges::none_of(fake.calls.mid(before), [](const FakeCall& c) { return c.member.startsWith(u"Set"); });
        // Whatever the first wheel did to it, from the same value again.
        choosePause(textures, 1);
        const bool back = landed() && bringIntoView(view, textures) && index() == 1;
        const double still = scrolled();
        wheelOver(w.window, textures, QPoint(120, 0));
        const bool keptSideways = landed() && back && index() == 1 && scrolled() == still;
        textures->setProperty("wheelEnabled", false);
        if (!takes || !takesSideways) {
            testing::harnessFailure("P4.436: the selector does not take the wheel given to it, so nothing was graded");
        } else {
            expect(moved > 20 && kept && nothing,
                   QStringLiteral("P4.436: the wheel over a selector scrolls the settings %1 px, keeps its value %2 and sends nothing %3").arg(moved).arg(kept).arg(nothing));
            expect(keptSideways, QStringLiteral("P4.436: the sideways wheel over a selector changes nothing %1").arg(keptSideways));
        }
    }
    everyScreenSettings(w.window, false);
    library.clearSelection();

    // GOAL: P4.436 -- at 1280x800 with two monitors, one selected, the wallpaper list is at least one whole row high.
    // WHY-THIS-SHAPE: the pair whose shape asks for the most room, and the row height is the list's own.
    // CONTROL: app/qml/Main.qml's `window.height * 0.45` made `* 0.6` (control_batch.sh 2026-12-14, T50b, app-list-low, reverted)
    //       -> "P4.436: the list is ... px high and a row of it 183".
    if (w.show("P4.436", layoutOf({{"DP-1", 1, 0, 0, 2560, 1440}, {"DP-2", 2, 2560, 0, 1440, 2560}}), QSize(1280, 800)) &&
        w.client.select(QStringLiteral("DP-1")) && settle(w.window)) {
        const QList<QQuickItem*> grids = allInheriting(root, "QQuickGridView");
        const double high = grids.size() == 1 && grids[0]->isVisible() ? grids[0]->height() : -1;
        const double row = grids.size() == 1 ? grids[0]->property("cellHeight").toDouble() : 0;
        expect(row > 0 && high >= row, QStringLiteral("P4.436: the list is %1 px high and a row of it %2").arg(high).arg(row));
    } else {
        testing::harnessFailure("P4.436: the two monitors were not shown with one selected");
    }
}

// P4.419, P4.420: the line that asks to restart Plasma. No systemd is on this bus, so a restart fails at once.
void plasmaNotice(Window& w, QQuickItem* root, FakeDaemon& fake, PlasmaUpdate& update) {
    const QString ask = QStringLiteral("Restart Plasma to finish the update. The panels and the desktop disappear for a few seconds, then come back.");
    const auto shown = [&] {
        static_cast<void>(settle(w.window));
        return QStringLiteral("%1%2").arg(labelStarting(root, ask) != nullptr ? u"message " : u"")
            .arg(buttonNamed(root, QStringLiteral("Restart Plasma")) != nullptr ? u"button" : u"");
    };
    const auto after = [&](const char* answer, PlasmaUpdate::State state) {
        fake.plasmaPlugin = QString::fromLatin1(answer);
        update.check();
        return waitFor([&] { return update.state() == state; }, kWaitMs) ? shown() : QStringLiteral("(state never came)");
    };
    // GOAL: P4.419 -- the window shows the message and the button while the plugin loaded is outdated, and neither
    //       before nor once it is current.
    // CONTROL: control_batch.sh 2026-12-14, reverted: the line's `visible` dropped (app/qml/Main.qml) -> "P4.419: the window
    //       shows [message button], ...".
    const QString before = shown();
    const QString outdated = after("outdated", PlasmaUpdate::State::OutOfDate);
    const QString current = after("current", PlasmaUpdate::State::UpToDate);
    expect(before.isEmpty() && outdated == u"message button" && current.isEmpty(),
           QStringLiteral("P4.419: the window shows [%1], outdated [%2], current [%3]").arg(before, outdated, current));

    // GOAL: P4.419, P4.420 -- a click on the button starts the restart, and one that fails shows why, the command to run by
    //       hand and "Try again".
    // CONTROL: control_batch.sh 2026-12-14, reverted: the button's onClicked dropped (app/qml/Main.qml) -> "P4.420: the click
    //       led to a failure 0, ...".
    static_cast<void>(after("outdated", PlasmaUpdate::State::OutOfDate));
    QQuickItem* const button = buttonNamed(root, QStringLiteral("Restart Plasma"));
    if (button != nullptr) QMetaObject::invokeMethod(button, "clicked");
    const bool failed = waitFor([&] { return update.state() == PlasmaUpdate::State::Failed; }, kWaitMs);
    static_cast<void>(settle(w.window));
    const bool why = !update.message().isEmpty() && labelStarting(root, update.message()) != nullptr;
    const bool again = buttonNamed(root, QStringLiteral("Try again")) != nullptr;
    QString command;
    for (QQuickItem* field : allInheriting(root, "QQuickTextField")) {
        if (field->isVisible() && field->property("readOnly").toBool()) command = field->property("text").toString();
    }
    expect(failed && why && again && command == u"systemctl --user restart plasma-plasmashell.service",
           QStringLiteral("P4.420: the click led to a failure %1, its reason shown %2, \"Try again\" %3, the command \"%4\"")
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

    auto fake = std::make_unique<FakeKScreen>(QStringLiteral("io.wallpaperx.test.FakeKScreen.main"));
    if (const QString fault = fake->start(); !fault.isEmpty()) {
        notVerified(kGoals, "the fake KScreen could not stand up: " + fault.toStdString());
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    // Every getEdid is held, so each screen keeps its connector name as its display name.
    fake->edidMode = FakeKScreen::Mode::Hold;
    auto client = std::make_unique<KScreenClient>(dbusSource(fake->service()));
    const QString libraryDirectory = scratch.path() + QStringLiteral("/wallpaperx");
    const QString steam = scratch.path() + QStringLiteral("/steam");
    if (!QDir().mkpath(steamItemFolder(steam)) || !writeSteamRoot(steam, {steam}).isEmpty()) {
        notVerified(kGoals, "the fake Steam folder could not be written");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    auto library = std::make_unique<LibraryManager>(wallpapersDirectory(libraryDirectory), 30, 200, LibraryManager::Watching::Inotify, 2000,
                                                    QStringList{steam});
    auto importer = std::make_unique<Importer>(libraryDirectory, wallpapersDirectory(libraryDirectory), 30);
    // Stand-ins for the daemon and plasmashell under test-only names (fake_wallpaperx.h).
    CallLog log;
    auto daemonFake = std::make_unique<FakeDaemon>(QStringLiteral("io.wallpaperx.test.Daemon.main"), &log);
    auto shellFake = std::make_unique<FakeShell>(QStringLiteral("io.wallpaperx.test.PlasmaShell.main"), &log);
    shellFake->state.order = {QStringLiteral("DP-1"), QStringLiteral("HDMI-A-1")};
    shellFake->state.desktops = QJsonArray{plasmaDesktop(0, 0, "A"), plasmaDesktop(1, 1, "A")};
    if (const QString fault = daemonFake->start() + shellFake->start(); !fault.isEmpty()) {
        notVerified(kGoals, "the daemon and plasmashell stand-ins could not stand up: " + fault.toStdString());
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    auto daemon = std::make_unique<DaemonClient>(QDBusConnection::sessionBus(), daemonFake->service(), DaemonTimeouts{2000, 1500});
    auto plasma = std::make_unique<PlasmaController>(QDBusConnection::sessionBus(), shellFake->service(), 2000);
    auto applier = std::make_unique<ApplyController>(*client, *library, *daemon, *plasma,
                                                     scratch.path() + QStringLiteral("/screen-settings.json"));
    auto plasmaUpdate = std::make_unique<PlasmaUpdate>(QDBusConnection::sessionBus(), *daemon);
    daemon->refresh();

    QQmlEngine engine;
    QQmlComponent component(&engine);
    component.loadFromModule("WallpaperX", "Main");
    const QVariantMap given{{QStringLiteral("kscreen"), QVariant::fromValue(client.get())},
                            {QStringLiteral("library"), QVariant::fromValue(library.get())},
                            {QStringLiteral("importer"), QVariant::fromValue(importer.get())},
                            {QStringLiteral("daemon"), QVariant::fromValue(daemon.get())},
                            {QStringLiteral("applier"), QVariant::fromValue(applier.get())},
                            {QStringLiteral("plasmaUpdate"), QVariant::fromValue(plasmaUpdate.get())}};
    std::unique_ptr<QObject> root(component.createWithInitialProperties(given));
    auto* window = qobject_cast<QQuickWindow*>(root.get());
    if (window == nullptr) {
        // Blamed on the file, the test's own initial properties, or a missing Qt module (qml_load.h).
        // CONTROL: app/qml/Main.qml given `required property int neverGiven` -> red, "FAIL:
        //       app/qml/Main.qml did not load: ...Required property neverGiven was not initialized"; restored.
        reportLoadFailure(component, given, QStringLiteral("app/qml/Main.qml"));
    } else if (!QTest::qWaitForWindowExposed(window)) {
        notVerified(kGoals, "the offscreen window was never exposed");
    } else {
        Window w{*window, *client, *fake};
        Services services{*daemonFake, *daemon, *applier};
        frameRatesFromStart(w, window->contentItem(), services);
        plasmaNotice(w, window->contentItem(), *daemonFake, *plasmaUpdate);
        pickerHeight(w);
        selectedLabel(w, window->contentItem());
        importerWired(w, window->contentItem(), *library, *importer);
        applyAndPause(w, window->contentItem(), *library, services);
        scopedMessages(w, window->contentItem(), *library, services);
        soundSwitches(w, window->contentItem(), services);
        frameRateControls(w, window->contentItem(), services);
        frameRateQuestion(w, window->contentItem(), services);
        otherAppChoice(w, window->contentItem(), services,
                       {"P4.400", "Other application fullscreen:", "SetOtherAppFullscreen",
                        "What a fullscreen application does was not changed.", &FakeDaemon::otherApp, &FakeDaemon::reportsOtherApp,
                        &ApplyController::otherAppFullscreenState,
                        {{"keep_running", "Keep running"}, {"mute", "Mute"}, {"pause_per_monitor", "Pause per monitor"},
                         {"pause_all", "Pause all"}, {"stop", "Stop (free memory)"}},
                        namesIn(kOtherAppActions)});
        otherAppChoice(w, window->contentItem(), services,
                       {"P4.416", "Other application playing audio:", "SetOtherAppAudio",
                        "What another application's audio does was not changed.", &FakeDaemon::otherAudio, &FakeDaemon::reportsOtherAudio,
                        &ApplyController::otherAppAudioState,
                        {{"keep_running", "Keep running"}, {"mute", "Mute"}, {"pause", "Pause"}}, namesIn(kOtherAudioActions)});
        otherAppChoice(w, window->contentItem(), services,
                       {"P4.443", "While on battery:", "SetOnBattery", "What the wallpapers do on battery was not changed.",
                        &FakeDaemon::onBattery, &FakeDaemon::reportsOnBattery, &ApplyController::onBatteryState,
                        {{"keep_running", "Keep running"}, {"pause", "Pause"}}, namesIn(kBatteryActions)});
        batteryAfterAudio(w, window->contentItem());
        // GOAL: P4.471 -- "Display asleep" as the settings above it: offered, sent once, shown, and a refusal said.
        // CONTROL: control_batch.sh 2026-12-16 (T56a), each alone, each restored green, in app/qml/EveryScreenSettings.qml:
        //       Stop worded "Pause" -> "P4.471: entry 1 is stop ..."; the selector calling setOtherAppAudio -> "P4.471:
        //       picking pause sent [] ..."; it asking whether the battery setting is known -> "P4.471: usable 1; an older
        //       daemon ..."; it given the battery one's message -> "P4.471: a refused choice ...".
        otherAppChoice(w, window->contentItem(), services,
                       {"P4.471", "Display asleep:", "SetDisplayAsleep", "What the wallpapers do while a display is asleep was not changed.",
                        &FakeDaemon::displayAsleep, &FakeDaemon::reportsDisplayAsleep, &ApplyController::displayAsleepState,
                        {{"pause", "Pause"}, {"stop", "Stop (free memory)"}}, namesIn(kDisplayAsleepActions)});
        sceneSettings(w, window->contentItem(), *library, services, steam);
    }

    root.reset();
    applier.reset();
    plasma.reset();
    daemon.reset();
    shellFake.reset();
    daemonFake.reset();
    importer.reset();
    library.reset();
    client.reset();
    fake.reset();
    const bool failed = wallpaperx::testing::reportCheckFailures();
    const bool faulted = wallpaperx::testing::reportHarnessFaults("in this test file or its fake KScreen, not in the app");
    if (failed || faulted) {
        return 1;
    }
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
