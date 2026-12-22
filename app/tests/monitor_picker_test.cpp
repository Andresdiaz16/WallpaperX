// SPDX-License-Identifier: GPL-3.0-or-later

// app/qml/MonitorPicker.qml, driven offscreen by a real KScreenClient reading a fake KScreen on a
// private bus. Goals S15.13, S15.17, S15.24, S15.26, S15.55 and S15.1257-S15.1259 in GOALS.md. The screens clear of the logo
// beside them are app_library_view's (stageClearOfLogo), where the logo is.
//
// Layout on the offscreen platform is the same arithmetic as on a display: item geometry is
// computed by QML bindings, not by the window system. Pictures are grabbed as Qt's software renderer draws
// them: the rounded corners, the shadow and the glow are effects it leaves out, so they are not graded here.

#include "fake_kscreen.h"
#include "kscreen_client.h"
#include "kscreen_config.h"
#include "kscreen_fixtures.h"
#include "qml_load.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <QGuiApplication>
#include <QImage>
#include <QQmlComponent>
#include <QJSValue>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::check;
using wallpaperx::testing::notVerified;

namespace {

constexpr const char* kGoals = "S15.13, S15.17, S15.24, S15.26, S15.55, S15.1257-S15.1259";
constexpr int kWaitMs = 5000;

void expect(bool cond, const QString& msg) {
    check(cond, msg.toStdString().c_str());
}

// Qt answers a platform plugin it cannot load with qFatal, which aborts before this file can
// report anything. That is a property of the Qt install, so it becomes a skip naming it.
// CONTROL: by hand, test-side: the binary run under ctest's own command line with `-platform
//       nonexistent` appended (the argument overrides the QT_QPA_PLATFORM this file sets) ->
//       "NOT VERIFIED -- ... Qt could not load the offscreen platform plugin", exit 77.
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

// The picker's tiles, by connector name: `screens` for the ones that select, `mirrors` for the
// replicas drawn with their source. Found by the Monitor each delegate is bound to.
struct Tiles {
    QMap<QString, QQuickItem*> screens;
    QMap<QString, QQuickItem*> mirrors;
    int duplicates = 0;
};

void collectTiles(QQuickItem* item, Tiles& tiles) {
    for (QQuickItem* child : item->childItems()) {
        const QVariant data = child->property("modelData");
        if (data.metaType() == QMetaType::fromType<Monitor>()) {
            const Monitor m = data.value<Monitor>();
            auto& into = m.mirrorOf.isEmpty() ? tiles.screens : tiles.mirrors;
            if (into.contains(m.outputName)) {
                ++tiles.duplicates;
            }
            into.insert(m.outputName, child);
        }
        collectTiles(child, tiles);
    }
}

QString textsUnder(QQuickItem* item) {
    QString out;
    for (QQuickItem* child : item->childItems()) {
        const QVariant text = child->property("text");
        if (child->isVisible() && text.metaType().id() == QMetaType::QString) {
            out += text.toString() + QLatin1Char('\n');
        }
        out += textsUnder(child);
    }
    return out;
}

QRectF sceneRect(const QQuickItem* t) {
    return QRectF(t->mapToScene(QPointF(0, 0)), QSizeF(t->width(), t->height()));
}

QString rectOf(const QQuickItem* t) {
    const QRectF r = sceneRect(t);
    return QStringLiteral("(%1,%2 %3x%4)").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height());
}

QString keys(const QMap<QString, QQuickItem*>& map) {
    return QLatin1Char('[') + map.keys().join(QStringLiteral(", ")) + QLatin1Char(']');
}

struct Picker {
    QQuickWindow& window;
    QQuickItem* root;
    KScreenClient& client;
    FakeKScreen& fake;

    Tiles tiles() const {
        Tiles found;
        collectTiles(root, found);
        return found;
    }

    void resize(QSize size) {
        window.resize(size);
        root->setSize(QSizeF(size));
        QCoreApplication::processEvents();
    }

    // Serves `config`, waits until the client holds exactly that answer, and returns the tiles.
    // Compared with the parser's reading of the same map, since two scenarios can list the same
    // names; getEdid is held throughout, so no display name differs from it.
    std::optional<Tiles> show(const char* scenario, const QVariantMap& config, const QStringList& names) {
        const auto want = parseKScreenConfig(config);
        if (!want || want->size() != names.size()) {
            expect(false, QStringLiteral("%1: the scenario's reply does not parse to [%2]").arg(QLatin1String(scenario), names.join(u',')));
            return std::nullopt;
        }
        fake.config = config;
        client.refresh();
        if (!waitFor([&] { return client.state() == KScreenClient::State::Ready && client.monitors() == *want; }, kWaitMs)) {
            QStringList listed;
            for (const Monitor& m : client.monitors()) {
                listed.append(m.outputName);
            }
            expect(false, QStringLiteral("%1: the client never took the answer listing [%2]; it is %3 with [%4]: %5")
                              .arg(QLatin1String(scenario), names.join(u','))
                              .arg(int(client.state()))
                              .arg(listed.join(u','), client.unavailableReason()));
            return std::nullopt;
        }
        // Delegates of the previous model go through deleteLater; they must be gone before the
        // tiles are collected, or they count as duplicates.
        QCoreApplication::processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        return tiles();
    }

    void click(QQuickItem* tile) {
        const QPoint centre = tile->mapToScene(QPointF(tile->width() / 2, tile->height() / 2)).toPoint();
        QTest::mouseClick(&window, Qt::LeftButton, {}, centre);
        QCoreApplication::processEvents();
    }

    // Each named tile, clicked at its centre while another screen is selected, selects itself.
    void expectEachClickSelectsItself(const char* scenario, const Tiles& tiles, const QStringList& names) {
        int clicked = 0;
        for (qsizetype i = 0; i < names.size(); ++i) {
            QQuickItem* tile = tiles.screens.value(names[i]);
            const QString other = names[(i + 1) % names.size()];
            if (!tile || !client.select(other)) {
                expect(false, QStringLiteral("%1: no tile for %2, or %3 could not be selected first").arg(QLatin1String(scenario), names[i], other));
                continue;
            }
            click(tile);
            ++clicked;
            expect(client.selectedOutput() == names[i],
                   QStringLiteral("%1: clicking %2 at %3 selected \"%4\"").arg(QLatin1String(scenario), names[i], rectOf(tile), client.selectedOutput()));
        }
        // COVERAGE-ASSERT: every named tile was clicked, each from a different selection.
        expect(clicked == names.size() && names.size() >= 2,
               QStringLiteral("%1: %2 of %3 tiles were clicked").arg(QLatin1String(scenario)).arg(clicked).arg(names.size()));
    }

    // No two tiles cover one point, so no click can land on a tile other than the one drawn there.
    void expectNoOverlap(const char* scenario, const Tiles& tiles) {
        const QList<QQuickItem*> all = tiles.screens.values() + tiles.mirrors.values();
        for (qsizetype i = 0; i < all.size(); ++i) {
            for (qsizetype j = i + 1; j < all.size(); ++j) {
                const QRectF both = sceneRect(all[i]).intersected(sceneRect(all[j]));
                expect(both.width() * both.height() < 1,
                       QStringLiteral("%1: tiles %2 and %3 overlap").arg(QLatin1String(scenario), rectOf(all[i]), rectOf(all[j])));
            }
        }
    }
};

// S15.13: the real two-screen reply, with a disabled screen listed first.
void realLayout(Picker& p) {
    const QVariantMap hdmiOff = output({.name = QStringLiteral("HDMI-A-1"), .id = 3, .enabled = false, .withPos = false, .withSize = false});
    const QVariantMap real = *realFixture();
    const auto tiles = p.show("S15.13", withOutputs(real, QVariantList{hdmiOff} + real.value(QStringLiteral("outputs")).toList()),
                              {QStringLiteral("HDMI-A-1"), QStringLiteral("DP-4"), QStringLiteral("DP-3")});
    if (!tiles) {
        return;
    }

    // GOAL: S15.13 -- the picker draws one tile per selectable screen and none for a screen
    //       showing no desktop, which it lists by name instead.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, each alone, reverted: the first Repeater's model
    //       made `root.kscreen.monitors` -> red, "got tiles [DP-3, DP-4, HDMI-A-1]"; the footer's visible made false ->
    //       red, "the disabled HDMI-A-1 is not listed".
    expect(tiles->screens.size() == 2 && tiles->mirrors.isEmpty() && tiles->duplicates == 0 &&
               tiles->screens.contains(QStringLiteral("DP-3")) && tiles->screens.contains(QStringLiteral("DP-4")),
           QStringLiteral("S15.13: expected tiles for DP-3 and DP-4 only, got tiles %1 and mirror tiles %2")
               .arg(keys(tiles->screens), keys(tiles->mirrors)));
    expect(textsUnder(p.root).contains(QStringLiteral("Not showing a desktop: HDMI-A-1")),
           QStringLiteral("S15.13: the disabled HDMI-A-1 is not listed under the picker"));

    QQuickItem* dp3 = tiles->screens.value(QStringLiteral("DP-3"));
    QQuickItem* dp4 = tiles->screens.value(QStringLiteral("DP-4"));
    if (!dp3 || !dp4) {
        expect(false, QStringLiteral("S15.13: no DP-3 and DP-4 tiles to measure"));
        return;
    }
    // GOAL: S15.13 -- tiles sit where KScreen places the screens, at one common scale: DP-3
    //       portrait at the left edge, DP-4 landscape to its right and 761 logical pixels lower,
    //       both sized in proportion.
    // WHY-THIS-SHAPE: relative positions and sizes, measured in the tiles' own scale (DP-3's
    //       height over 2560), so the check survives any window size or margin; the 2 px tolerance absorbs
    //       the rounding of each edge only.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-21, each alone, reverted: the tile's `y: tile.at.y` made
    //       `tile.at.y / 2` -> red, "S15.13: DP-4 should sit 761 lower than DP-3"; its height made `tile.at.width` -> red, "S15.13:
    //       DP-3 should be portrait"; its x made `tile.at.x * 1.1` -> red, "S15.13: DP-4 should sit 1440 right of DP-3".
    const double s = dp3->height() / 2560.0;
    expect(s > 0.05, QStringLiteral("S15.13: the tiles are drawn at scale %1, too small to measure").arg(s));
    expect(dp3->height() > dp3->width() && std::abs(dp3->width() - 1440 * s) < 2,
           QStringLiteral("S15.13: DP-3 should be portrait, 1440x2560 at scale %1; its tile is %2").arg(s).arg(rectOf(dp3)));
    expect(std::abs(dp4->width() - 2560 * s) < 2 && std::abs(dp4->height() - 1440 * s) < 2,
           QStringLiteral("S15.13: DP-4 should be 2560x1440 at scale %1; its tile is %2").arg(s).arg(rectOf(dp4)));
    expect(std::abs((dp4->x() - dp3->x()) - 1440 * s) < 2,
           QStringLiteral("S15.13: DP-4 should sit 1440 right of DP-3; tiles %1 and %2").arg(rectOf(dp3), rectOf(dp4)));
    expect(std::abs((dp4->y() - dp3->y()) - 761 * s) < 2,
           QStringLiteral("S15.13: DP-4 should sit 761 lower than DP-3; tiles %1 and %2").arg(rectOf(dp3), rectOf(dp4)));

    // GOAL: S15.13 -- clicking a tile selects that tile's screen, by connector name.
    // WHY-THIS-SHAPE: a real click at each tile's centre, so the tile's own handler is what is
    //       graded; KScreen lists HDMI-A-1, DP-4, DP-3 while the tiles are DP-4, DP-3, so
    //       a tile selecting by its index into the client's list goes red.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, reverted: the tile delegate given `required
    //       property int index` and onClicked selecting `root.kscreen.monitors[tile.index].outputName` -> red,
    //       "S15.13: clicking DP-3 ... selected "DP-4"".
    p.expectEachClickSelectsItself("S15.13", *tiles, {QStringLiteral("DP-3"), QStringLiteral("DP-4")});

    // GOAL: S15.1321 -- a click on the screen already chosen says so, once, and leaves it chosen; a click on another only chooses that.
    // WHY-THIS-SHAPE: the window goes back to what the screen shows on it (app_main_window), which a click that merely chose must not do.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-22, each alone, reverted: the tile's onClicked without
    //       `root.selectedAgain()` -> red, "S15.1321: a click on the chosen screen said so 0"; `again` read after select() -> red, "a click
    //       on another 1".
    QSignalSpy again(p.root, SIGNAL(selectedAgain()));
    if (!p.client.select(QStringLiteral("DP-4"))) {
        expect(false, QStringLiteral("S15.1321: DP-4 could not be chosen"));
        return;
    }
    p.click(dp3);
    const qsizetype onOther = again.size();
    p.click(dp3);
    expect(onOther == 0 && again.size() == 1 && p.client.selectedOutput() == u"DP-3",
           QStringLiteral("S15.1321: a click on the chosen screen said so %1 time(s), a click on another %2, and %3 is chosen")
               .arg(again.size() - onOther).arg(onOther).arg(p.client.selectedOutput()));
}

// S15.17: screens whose areas overlap, none of them a replica.
void overlappingScreens(Picker& p) {
    const auto at = [](const char* name, qlonglong id, qlonglong x, qlonglong y) {
        return output({.name = QString::fromLatin1(name), .id = id, .x = x, .y = y});
    };

    // GOAL: S15.17 -- screens that overlap, identically, partly, or in a chain where only
    //       neighbours overlap, each get a tile of their own: no two tiles cover one point, and a
    //       click at each tile's centre selects that screen.
    // WHY-THIS-SHAPE: the no-overlap test is what makes "each click selects itself" meaningful
    //       for every point of a tile, not only its centre; the chain's first and last screens
    //       overlap nothing, so only merging the grown group again catches the last one.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, each alone, reverted: `overlaps` returning false
    //       (no grouping) -> red, "S15.17 identical: tiles ... overlap"; the grouping test made on each group's first
    //       member instead of its grown box -> red, "S15.17 chain: tiles ... overlap".
    struct Case {
        const char* scenario;
        QVariantList outputs;
        QStringList clickable;
    };
    const Case cases[] = {
        {"S15.17 identical",
         {at("DP-3", 2, 0, 0), at("HDMI-A-1", 3, 0, 0), at("DP-4", 1, 1920, 0)},
         {QStringLiteral("DP-3"), QStringLiteral("HDMI-A-1"), QStringLiteral("DP-4")}},
        {"S15.17 partial", {at("DP-1", 1, 0, 0), at("DP-2", 2, 960, 540)}, {QStringLiteral("DP-1"), QStringLiteral("DP-2")}},
        {"S15.17 chain",
         {at("DP-1", 1, 0, 0), at("DP-2", 2, 1800, 0), at("DP-3", 3, 3600, 0)},
         {QStringLiteral("DP-1"), QStringLiteral("DP-2"), QStringLiteral("DP-3")}},
    };
    for (const Case& c : cases) {
        const auto tiles = p.show(c.scenario, configOf(c.outputs), c.clickable);
        if (!tiles) {
            continue;
        }
        expect(tiles->screens.size() == c.clickable.size() && tiles->duplicates == 0,
               QStringLiteral("%1: expected one tile each for [%2], got %3").arg(QLatin1String(c.scenario), c.clickable.join(u','), keys(tiles->screens)));
        p.expectNoOverlap(c.scenario, *tiles);
        p.expectEachClickSelectsItself(c.scenario, *tiles, c.clickable);
    }

    // GOAL: S15.17 -- screens drawn side by side because they overlap each show their whole name, inside their own tile.
    // WHY-THIS-SHAPE: Qt's own `truncated` on the name, and the name's box inside both the tile and the words' clipping
    //       column, since a name can be cut by the elide, by the column's clip or by the tile's edge. Two portraits and
    //       four identical screens added to the three cases above, the four giving the narrowest strips.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-21, each alone, reverted: the words' `width: tile.width -
    //       2 * words.inset` made `30` -> red, "S15.17 four: HDMI-A-1's name is cut: truncated 1" (`tile.width / 4` stays green:
    //       the strips are wide enough); the words' `height: Math.min(implicitHeight, tile.height - 2)` made `4` -> red, "S15.17
    //       identical: DP-3's name is cut: truncated 0, at (12,466 226x18) in the tile (0,198 250x282) and its words (12,466 226x4)".
    // COVERAGE-ASSERT: every tile of all five cases was read, 14 names.
    const Case readable[] = {
        cases[0], cases[1], cases[2],
        {"S15.17 portraits",
         {output({.name = QStringLiteral("DP-1"), .id = 1, .width = qlonglong(1440), .height = qlonglong(2560)}),
          output({.name = QStringLiteral("HDMI-A-1"), .id = 2, .width = qlonglong(1440), .height = qlonglong(2560)})},
         {QStringLiteral("DP-1"), QStringLiteral("HDMI-A-1")}},
        {"S15.17 four",
         {at("DP-1", 1, 0, 0), at("DP-2", 2, 0, 0), at("HDMI-A-1", 3, 0, 0), at("HDMI-A-2", 4, 0, 0)},
         {QStringLiteral("DP-1"), QStringLiteral("DP-2"), QStringLiteral("HDMI-A-1"), QStringLiteral("HDMI-A-2")}},
    };
    int names = 0;
    for (const Case& c : readable) {
        const auto tiles = p.show(c.scenario, configOf(c.outputs), c.clickable);
        if (!tiles) {
            continue;
        }
        p.expectNoOverlap(c.scenario, *tiles);
        for (const QString& name : c.clickable) {
            QQuickItem* tile = tiles->screens.value(name);
            QQuickItem* label = nullptr;
            for (QQuickItem* text : tile ? allInheriting(tile, "QQuickText") : QList<QQuickItem*>{}) {
                if (text->isVisible() && text->property("text").toString() == name) label = text;
            }
            if (label == nullptr) {
                expect(false, QStringLiteral("%1: %2's tile shows no name").arg(QLatin1String(c.scenario), name));
                continue;
            }
            ++names;
            const QRectF box = sceneRect(label).adjusted(0.5, 0.5, -0.5, -0.5);
            const bool whole = !label->property("truncated").toBool() && sceneRect(tile).contains(box) &&
                               sceneRect(label->parentItem()).contains(box);
            expect(whole, QStringLiteral("%1: %2's name is cut: truncated %3, at %4 in the tile %5 and its words %6")
                              .arg(QLatin1String(c.scenario), name)
                              .arg(label->property("truncated").toBool())
                              .arg(rectOf(label), rectOf(tile), rectOf(label->parentItem())));
        }
    }
    expect(names == 14, QStringLiteral("S15.17: %1 of 14 names of overlapping screens were read").arg(names));

    // GOAL: S15.17 -- a tile sharing its area says so: "same area as" the other screen's name.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, reverted: the tile's sharedLabel given `visible:
    //       false` -> red, "DP-3's tile does not say it shares its area".
    if (const auto tiles = p.show("S15.17 identical label", configOf(cases[0].outputs), cases[0].clickable)) {
        QQuickItem* dp3 = tiles->screens.value(QStringLiteral("DP-3"));
        expect(dp3 && textsUnder(dp3).contains(QStringLiteral("same area as HDMI-A-1")),
               QStringLiteral("S15.17: DP-3's tile does not say it shares its area with HDMI-A-1: %1")
                   .arg(dp3 ? textsUnder(dp3).replace(u'\n', u'|') : QStringLiteral("(no tile)")));
    }

    // GOAL: S15.17 -- neighbours at a fractional scale, whose logical edges miss by rounding (a
    //       2560-pixel panel at 1.5 is 1706.67 wide, its neighbour starts at 1706), are not
    //       merged: each keeps its own position and size.
    // WHY-THIS-SHAPE: sizes and offsets measured against the scale of the unscaled screen's
    //       tile, so a merge into two equal strips (1813 each) is a 28 px error, well past the
    //       2 px rounding tolerance.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, reverted: `overlaps` counting anything over 0 px
    //       instead of 1 px -> red, "DP-1 should be 1706.67 wide".
    const QVariantMap scaled = output({.name = QStringLiteral("DP-1"), .id = 1, .width = qlonglong(2560),
                                       .height = qlonglong(1440), .scale = 1.5});
    if (const auto tiles = p.show("S15.17 fractional", configOf({scaled, at("DP-2", 2, 1706, 0)}),
                                  {QStringLiteral("DP-1"), QStringLiteral("DP-2")})) {
        QQuickItem* dp1 = tiles->screens.value(QStringLiteral("DP-1"));
        QQuickItem* dp2 = tiles->screens.value(QStringLiteral("DP-2"));
        if (!dp1 || !dp2) {
            expect(false, QStringLiteral("S15.17 fractional: no DP-1 and DP-2 tiles; got %1").arg(keys(tiles->screens)));
        } else {
            const double s = dp2->height() / 1080.0;
            expect(std::abs(dp1->width() - (2560 / 1.5) * s) < 2 && std::abs(dp2->width() - 1920 * s) < 2,
                   QStringLiteral("S15.17 fractional: DP-1 should be 1706.67 wide and DP-2 1920 at scale %1; tiles %2 and %3")
                       .arg(s)
                       .arg(rectOf(dp1), rectOf(dp2)));
            expect(std::abs((dp2->x() - dp1->x()) - 1706 * s) < 2,
                   QStringLiteral("S15.17 fractional: DP-2 should sit 1706 right of DP-1; tiles %1 and %2").arg(rectOf(dp1), rectOf(dp2)));
        }
    }
}

QString sizeText(QSize size) {
    return QStringLiteral("%1x%2").arg(size.width()).arg(size.height());
}

// Screens that touch on the desktop.
void touchingScreens(Picker& p) {
    struct Touch {
        const char* first;
        const char* second;
        bool across;  // `second` to the right of `first`; otherwise under it
    };
    struct Case {
        const char* scenario;
        QVariantList outputs;
        QStringList names;
        QList<Touch> touches;
    };
    const auto at = [](const char* name, qlonglong id, qlonglong x, qlonglong y, qlonglong w = 1920, qlonglong h = 1080) {
        return output({.name = QString::fromLatin1(name), .id = id, .x = x, .y = y, .width = w, .height = h});
    };
    const Case cases[] = {
        {"S15.13 touching in a row", {at("DP-1", 1, 0, 0), at("DP-2", 2, 1920, 0)}, {QStringLiteral("DP-1"), QStringLiteral("DP-2")},
         {{"DP-1", "DP-2", true}}},
        {"S15.13 touching in a column", {at("DP-1", 1, 0, 0), at("DP-2", 2, 0, 1080)}, {QStringLiteral("DP-1"), QStringLiteral("DP-2")},
         {{"DP-1", "DP-2", false}}},
        {"S15.13 touching, a portrait beside a lower one", {at("DP-3", 1, 0, 0, 1440, 2560), at("DP-4", 2, 1440, 761, 2560, 1440)},
         {QStringLiteral("DP-3"), QStringLiteral("DP-4")}, {{"DP-3", "DP-4", true}}},
        {"S15.13 touching in an L",
         {at("DP-1", 1, 0, 0, 2560, 1440), at("DP-2", 2, 2560, 0, 1440, 2560), at("DP-3", 3, 0, 1440)},
         {QStringLiteral("DP-1"), QStringLiteral("DP-2"), QStringLiteral("DP-3")}, {{"DP-1", "DP-2", true}, {"DP-1", "DP-3", false}}},
    };
    // GOAL: S15.13 -- screens that touch on the desktop are drawn touching, at any size of the drawing: no gap and no overlap
    //       between their tiles.
    // WHY-THIS-SHAPE: the shared edge of each touching pair, compared within half a pixel, at sizes whose scales round each
    //       edge differently (777x333 is no round fraction of any of them); tiles rounded by size rather than by edge would
    //       open or close a pixel at some of them. The no-overlap check alone would pass tiles kept apart.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-21, each alone, reverted: drawn() giving each tile 3 px
    //       less on every side -> red, "S15.13 touching in a row: at 1000x700 DP-1 ends at 497 and DP-2 starts at 503"; drawn()
    //       rounding the width and height rather than the far edges -> red, "S15.13 touching, a portrait beside a lower one: at
    //       777x333 DP-3 ends at 321 and DP-4 starts at 320".
    // COVERAGE-ASSERT: 5 pairs at 5 sizes, 25 shared edges, were measured.
    int edges = 0;
    for (const Case& c : cases) {
        if (!p.show(c.scenario, configOf(c.outputs), c.names)) {
            continue;
        }
        for (const QSize size : {QSize(1000, 700), QSize(1232, 166), QSize(300, 700), QSize(2100, 520), QSize(777, 333)}) {
            p.resize(size);
            const Tiles tiles = p.tiles();
            for (const Touch& t : c.touches) {
                QQuickItem* a = tiles.screens.value(QString::fromLatin1(t.first));
                QQuickItem* b = tiles.screens.value(QString::fromLatin1(t.second));
                if (!a || !b) {
                    expect(false, QStringLiteral("%1: at %2 no tile for %3 or %4").arg(QLatin1String(c.scenario), sizeText(size), QLatin1String(t.first), QLatin1String(t.second)));
                    continue;
                }
                ++edges;
                const QRectF ra = sceneRect(a);
                const QRectF rb = sceneRect(b);
                const double end = t.across ? ra.right() : ra.bottom();
                const double start = t.across ? rb.left() : rb.top();
                expect(std::abs(end - start) < 0.5,
                       QStringLiteral("%1: at %2 %3 ends at %4 and %5 starts at %6; they touch on the desktop (tiles %7 and %8)")
                           .arg(QLatin1String(c.scenario), sizeText(size), QLatin1String(t.first)).arg(end)
                           .arg(QLatin1String(t.second)).arg(start).arg(rectOf(a), rectOf(b)));
            }
        }
    }
    p.resize(QSize(1000, 700));
    expect(edges == 25, QStringLiteral("S15.13: %1 of 25 shared edges were measured").arg(edges));
}

// S15.24: replicas.
void mirroredScreens(Picker& p) {
    // DP-4 at the origin, DP-3 copying it at its position, DP-1 beside them.
    const QVariantMap dp4 = output({.name = QStringLiteral("DP-4"), .id = 1, .width = qlonglong(2560), .height = qlonglong(1440)});
    const QVariantMap dp3 = output({.name = QStringLiteral("DP-3"), .id = 2, .width = qlonglong(2560), .height = qlonglong(1440),
                                    .replicationSource = qlonglong(1)});
    const QVariantMap dp1 = output({.name = QStringLiteral("DP-1"), .id = 3, .x = qlonglong(2560)});
    const auto tiles = p.show("S15.24", configOf({dp4, dp3, dp1}), {QStringLiteral("DP-4"), QStringLiteral("DP-3"), QStringLiteral("DP-1")});
    if (!tiles) {
        return;
    }

    // GOAL: S15.24 -- a replica is drawn as a tile of its own that is not a selectable one, and
    //       says what it copies: its name, then "mirrors DP-4".
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, each alone, reverted: `placed` filtering on
    //       `m.enabled && m.connected` instead of `m.selectable` -> red, "expected screen tiles [DP-1, DP-4] and mirror
    //       tile [DP-3]"; the replica's second line naming `copy.modelData.outputName` -> red, "does not say it
    //       mirrors DP-4".
    expect(keys(tiles->screens) == QStringLiteral("[DP-1, DP-4]") && keys(tiles->mirrors) == QStringLiteral("[DP-3]") &&
               tiles->duplicates == 0,
           QStringLiteral("S15.24: expected screen tiles [DP-1, DP-4] and mirror tile [DP-3], got %1 and %2 (%3 duplicate(s))")
               .arg(keys(tiles->screens), keys(tiles->mirrors))
               .arg(tiles->duplicates));
    QQuickItem* copy = tiles->mirrors.value(QStringLiteral("DP-3"));
    QQuickItem* source = tiles->screens.value(QStringLiteral("DP-4"));
    if (!copy || !source) {
        return;
    }
    expect(textsUnder(copy) == QStringLiteral("DP-3\nmirrors DP-4\n"),
           QStringLiteral("S15.24: DP-3's tile does not say it mirrors DP-4: %1").arg(textsUnder(copy).replace(u'\n', u'|')));

    // GOAL: S15.24 -- the replica sits in a band under its source, inside the source's area: below
    //       the source's tile and within its width.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, reverted: the band's y made `a.y` (the top of the
    //       source's area) -> red, "should sit under DP-4".
    const QRectF c = sceneRect(copy);
    const QRectF s = sceneRect(source);
    expect(c.top() >= s.bottom() - 0.5 && c.left() >= s.left() - 0.5 && c.right() <= s.right() + 0.5 && c.height() > 1,
           QStringLiteral("S15.24: DP-3's tile %1 should sit under DP-4's %2, within its width").arg(rectOf(copy), rectOf(source)));

    // GOAL: S15.24 -- a click on the replica selects nothing: not the replica, and not its source
    //       drawn beside it.
    // WHY-THIS-SHAPE: DP-1 is selected first, so a click that reached the source's tile would
    //       change the selection to DP-4; a click on the replica itself is refused by select()
    //       whatever the QML does, so the source is what can go wrong here.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, reverted: the source keeping its whole area (the
    //       line shrinking `result[source.outputName].area` deleted), so its tile lies under the band -> red,
    //       "clicking DP-3's band selected "DP-4"".
    if (!p.client.select(QStringLiteral("DP-1"))) {
        expect(false, QStringLiteral("S15.24: DP-1 could not be selected before the click"));
    } else {
        p.click(copy);
        expect(p.client.selectedOutput() == QStringLiteral("DP-1"),
               QStringLiteral("S15.24: clicking DP-3's band selected \"%1\"; DP-1 should have stayed selected").arg(p.client.selectedOutput()));
    }
    p.expectNoOverlap("S15.24", *tiles);

    // GOAL: S15.24 -- a replica whose source has no tile (the source is disabled) gets no tile
    //       and is listed under the picker as "DP-5 (mirrors DP-6)".
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, each alone, reverted: the footer naming each screen
    //       by `root.nameOf(m.outputName)` alone -> red, "the footer does not list "DP-5 (mirrors DP-6)""; `mirrors`
    //       without its `placed.some(...)` condition -> red, "got screen tiles [DP-4] and mirror tiles [DP-5]".
    const QVariantMap dp6Off = output({.name = QStringLiteral("DP-6"), .id = 2, .enabled = false, .withPos = false, .withSize = false});
    const QVariantMap dp5 = output({.name = QStringLiteral("DP-5"), .id = 3, .x = qlonglong(1920), .replicationSource = qlonglong(2)});
    const auto orphan = p.show("S15.24 no source", configOf({output({.name = QStringLiteral("DP-4"), .id = 1}), dp6Off, dp5}),
                               {QStringLiteral("DP-4"), QStringLiteral("DP-6"), QStringLiteral("DP-5")});
    if (orphan) {
        expect(keys(orphan->screens) == QStringLiteral("[DP-4]") && orphan->mirrors.isEmpty(),
               QStringLiteral("S15.24: a replica of a disabled screen should have no tile; got screen tiles %1 and mirror tiles %2")
                   .arg(keys(orphan->screens), keys(orphan->mirrors)));
        expect(textsUnder(p.root).contains(QStringLiteral("DP-5 (mirrors DP-6)")),
               QStringLiteral("S15.24: the footer does not list \"DP-5 (mirrors DP-6)\": %1").arg(textsUnder(p.root).replace(u'\n', u'|')));
    }
}

// The connector names in one of the picker's `var` arrays of monitors.
QStringList outputNamesIn(const QVariant& value) {
    const QVariantList list = value.metaType() == QMetaType::fromType<QJSValue>() ? value.value<QJSValue>().toVariant().toList()
                                                                                  : value.toList();
    QStringList out;
    for (const QVariant& entry : list) {
        out.append(entry.value<Monitor>().outputName);
    }
    return out;
}

// S15.26: an empty connector is not a monitor.
void emptyConnector(Picker& p) {
    const QVariantMap dp1 = output({.name = QStringLiteral("DP-1"), .id = 1});
    const QVariantMap empty = output({.name = QStringLiteral("HDMI-A-1"), .id = 2, .enabled = false, .connected = false,
                                      .withPos = false, .withSize = false});
    const QVariantMap off = output({.name = QStringLiteral("DP-3"), .id = 3, .enabled = false, .withPos = false, .withSize = false});
    const auto tiles = p.show("S15.26", configOf({dp1, empty, off}), {QStringLiteral("DP-1"), QStringLiteral("HDMI-A-1"), QStringLiteral("DP-3")});
    if (!tiles) {
        return;
    }

    // GOAL: S15.26 -- an output that is not connected is neither in `unplaced` nor in the footer,
    //       while a connected but disabled monitor still is: "Not showing a desktop: DP-3".
    // WHY-THIS-SHAPE: both sit beside one selectable screen and neither has geometry, so
    //       `connected` is the only field separating them; the footer is matched as a whole line,
    //       so a stray name anywhere in it goes red.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, reverted: `unplaced`'s `m.connected &&` removed ->
    //       red, "unplaced is [HDMI-A-1, DP-3]".
    const QStringList unplaced = outputNamesIn(p.root->property("unplaced"));
    const QStringList lines = textsUnder(p.root).split(u'\n');
    expect(unplaced == QStringList{QStringLiteral("DP-3")} && tiles->screens.size() == 1,
           QStringLiteral("S15.26: unplaced is [%1] with %2 tile(s); expected [DP-3] beside DP-1's tile")
               .arg(unplaced.join(QStringLiteral(", ")))
               .arg(tiles->screens.size()));
    expect(lines.contains(QStringLiteral("Not showing a desktop: DP-3")),
           QStringLiteral("S15.26: the footer should read \"Not showing a desktop: DP-3\"; the picker shows: %1").arg(lines.join(u'|')));
}

// S15.55: monitor names that hold "%1" and "%2".
void percentInNames(Picker& p) {
    const QString dell = QStringLiteral("Dell %2");
    const QString hdmi = QStringLiteral("HDMI %1");
    const QString edp = QStringLiteral("eDP %2");
    const QString vga = QStringLiteral("VGA %1");
    const auto tiles = p.show("S15.55", configOf({output({.name = dell, .id = 1}),
                                                  output({.name = hdmi, .id = 2, .replicationSource = qlonglong(1)}),
                                                  output({.name = edp, .id = 3, .enabled = false, .withPos = false, .withSize = false}),
                                                  output({.name = vga, .id = 4, .x = qlonglong(1920), .replicationSource = qlonglong(3)})}),
                              {dell, hdmi, edp, vga});
    if (!tiles) {
        return;
    }
    QQuickItem* band = tiles->mirrors.value(hdmi);
    // GOAL: S15.55 -- a monitor name holding "%1" or "%2" is shown as it is in the mirror band's
    //       accessible name and in the footer, both as a plain entry and inside "(mirrors ...)",
    //       never filled in by the next value.
    // WHY-THIS-SHAPE: every name holds a marker, so a chained substitution goes wrong whichever
    //       value comes first; the band's name is read through a QML expression on the band, since
    //       the attached Accessible object has no public C++ accessor. The footer is matched as a
    //       whole line: "eDP %2" also occurs inside the mirror entry, so a substring test for the
    //       plain entry could never fail on its own. The order is KScreen's (eDP id 3, VGA id 4).
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, each alone, reverted: the band's `root.fill(qsTr("%1,
    //       mirrors %2"), [a, b])` made `qsTr("%1, mirrors %2").arg(a).arg(b)` -> red, "the mirror band's accessible name
    //       is "HDMI Dell %2, mirrors %2""; the footer's `root.fill(qsTr("%1 (mirrors %2)"), [a, b])` made
    //       `qsTr("%1 (mirrors %2)").arg(a).arg(b)` -> red, "the footer reads "Not showing a desktop: eDP %2, VGA eDP %2
    //       (mirrors %2)""; the plain entry `root.nameOf(m.outputName)` made
    //       `qsTr("%1").arg(root.nameOf(m.outputName)).arg(m.mirrorOf)` -> red, "the footer reads "Not showing a desktop: eDP ,".
    if (!band) {
        expect(false, QStringLiteral("S15.55: no mirror band for %1; mirror tiles %2").arg(hdmi, keys(tiles->mirrors)));
    } else {
        QQmlExpression name(qmlContext(band), band, QStringLiteral("Accessible.name"));
        const QString got = name.evaluate().toString();
        expect(!name.hasError() && got == QStringLiteral("HDMI %1, mirrors Dell %2"),
               QStringLiteral("S15.55: the mirror band's accessible name is \"%1\"%2").arg(got, name.hasError() ? name.error().toString() : QString()));
    }
    const QStringList lines = textsUnder(p.root).split(u'\n');
    const auto footer = std::ranges::find_if(lines, [](const QString& l) { return l.startsWith(QLatin1String("Not showing a desktop: ")); });
    expect(footer != lines.end() && *footer == QStringLiteral("Not showing a desktop: eDP %2, VGA %1 (mirrors eDP %2)"),
           QStringLiteral("S15.55: the footer reads \"%1\"").arg(footer != lines.end() ? *footer : QStringLiteral("(no footer)")));
}

// The picker's mark, the accent line drawn under the chosen screen, shown or not; null when it has none.
QQuickItem* markIn(QQuickItem* root) {
    for (QQuickItem* item : allInheriting(root, "QQuickItem")) {
        if (QLatin1String(item->metaObject()->className()).startsWith(QLatin1String("AccentMark"))) {
            return item;
        }
    }
    return nullptr;
}

// Whether `mark` is shown under `tile`: across its middle, its lower edge at most a few pixels from the tile's.
bool markUnder(const QQuickItem* mark, const QQuickItem* tile) {
    if (mark == nullptr || !mark->isVisible() || mark->width() < 1) {
        return false;
    }
    const QRectF m = sceneRect(mark);
    const QRectF t = sceneRect(tile);
    return m.center().x() > t.left() && m.center().x() < t.right() && m.bottom() >= t.bottom() - 4 && m.bottom() <= t.bottom() + 12;
}

// S15.1257: the drawing at the sizes the app's window gives it.
void wholeAtAnySize(Picker& p) {
    const QStringList names{QStringLiteral("DP-1"), QStringLiteral("DP-2"), QStringLiteral("DP-3")};
    const auto shown = p.show("S15.1257", configOf({output({.name = names[0], .id = 1, .width = qlonglong(2560), .height = qlonglong(1440)}),
                                                    output({.name = names[1], .id = 2, .x = qlonglong(2560), .width = qlonglong(1440), .height = qlonglong(2560)}),
                                                    output({.name = names[2], .id = 3, .y = qlonglong(1440)})}),
                              names);
    if (!shown || !p.client.select(names[2])) {
        expect(false, QStringLiteral("S15.1257: the three screens were never shown, or DP-3 could not be chosen"));
        return;
    }
    // GOAL: S15.1257 -- however small or large the window makes the drawing, every screen, the chosen one's mark included,
    //       is whole inside it, says its name, and the drawing as a whole reaches across or down most of the room given.
    // WHY-THIS-SHAPE: one screen beside a portrait one with a third under the first, so width binds at one size and
    //       height at another; the lowest screen is the chosen one, since its mark hangs lowest. Sizes are the ones the
    //       window gives: its least height and width, a tall narrow one and a large one. The share is a floor and not a
    //       size: a drawing that never grew would fit every time.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-21, each alone, reverted: layoutScale made `width /
    //       bounds.width` -> red, "S15.1257: at 1232x166 DP-1's tile (0,-644 788x443) is not whole"; made `ground / bounds.height`
    //       -> red, "S15.1257: at 300x700 DP-1's tile"; made `0.03` -> red, "at 1232x166 the drawing takes 120x81"; the name
    //       label shown only from 200 px of tile height on -> red, "at 1232x166 DP-1's tile does not say its name"; the mark's
    //       `visible` made `false` -> red, "at 1232x166 the chosen DP-3 has no mark under it".
    int graded = 0;
    for (const QSize size : {QSize(1232, 166), QSize(300, 700), QSize(2100, 520), QSize(1000, 700)}) {
        p.resize(size);
        const Tiles tiles = p.tiles();
        const QRectF room(QPointF(0, 0), QSizeF(size));
        QRectF drawn;
        for (const QString& name : names) {
            QQuickItem* tile = tiles.screens.value(name);
            if (!tile) {
                expect(false, QStringLiteral("S15.1257: at %1 there is no tile for %2").arg(sizeText(size), name));
                continue;
            }
            QRectF whole = sceneRect(tile);
            if (name == p.client.selectedOutput()) {
                const QQuickItem* mark = markIn(p.root);
                expect(markUnder(mark, tile), QStringLiteral("S15.1257: at %1 the chosen %2 has no mark under it").arg(sizeText(size), name));
                if (mark != nullptr) whole |= sceneRect(mark);
            }
            drawn |= whole;
            expect(room.adjusted(-0.5, -0.5, 0.5, 0.5).contains(whole),
                   QStringLiteral("S15.1257: at %1 %2's tile %3 is not whole in the drawing").arg(sizeText(size), name, rectOf(tile)));
            expect(textsUnder(tile).contains(name), QStringLiteral("S15.1257: at %1 %2's tile does not say its name").arg(sizeText(size), name));
            ++graded;
        }
        expect(drawn.width() > 0.7 * size.width() || drawn.height() > 0.7 * size.height(),
               QStringLiteral("S15.1257: at %1 the drawing takes %2x%3 of the room").arg(sizeText(size)).arg(drawn.width()).arg(drawn.height()));
    }
    // COVERAGE-ASSERT: three screens at four sizes were measured.
    expect(graded == 12, QStringLiteral("S15.1257: %1 tiles were measured, not 12").arg(graded));
    p.resize(QSize(1000, 700));
}

// S15.1258, S15.1259: two screens of one model and one of another, two of them showing a wallpaper.
void screensAndWallpapers(Picker& p) {
    QTemporaryDir folder;
    const auto picture = [&](const char* file, QRgb colour) {
        QImage image(64, 36, QImage::Format_RGB32);
        image.fill(colour);
        const QString path = folder.filePath(QString::fromLatin1(file));
        return image.save(path) ? QUrl::fromLocalFile(path) : QUrl();
    };
    const QUrl red = picture("red.png", qRgb(200, 0, 0));
    const QUrl green = picture("green.png", qRgb(0, 200, 0));
    if (red.isEmpty() || green.isEmpty()) {
        wallpaperx::testing::harnessFailure("S15.1258: the two pictures could not be written");
        return;
    }
    p.fake.config = configOf({output({.name = QStringLiteral("DP-7"), .id = 7}), output({.name = QStringLiteral("DP-8"), .id = 8, .x = qlonglong(1920)}),
                              output({.name = QStringLiteral("DP-9"), .id = 9, .x = qlonglong(3840)})});
    p.fake.edids = {{7, edidNamed("M27Q P")}, {8, edidNamed("M27Q P")}, {9, edidNamed("Studio %2")}};
    p.fake.edidMode = FakeKScreen::Mode::Answer;
    p.client.refresh();
    const QVariantMap names{{QStringLiteral("DP-7"), QStringLiteral("M27Q P (1)")}, {QStringLiteral("DP-8"), QStringLiteral("M27Q P (2)")},
                            {QStringLiteral("DP-9"), QStringLiteral("Studio %2")}};
    const bool named = waitFor([&] { return p.client.screenNames() == names; }, kWaitMs);
    p.fake.edidMode = FakeKScreen::Mode::Hold;
    if (!named || !p.client.select(QStringLiteral("DP-7"))) {
        expect(false, QStringLiteral("S15.1258: the three screens never got their names, or DP-7 could not be chosen"));
        return;
    }
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    p.root->setProperty("shown", QVariantMap{{QStringLiteral("DP-7"), QVariantMap{{QStringLiteral("title"), QStringLiteral("Rain %1")}, {QStringLiteral("preview"), red}}},
                                             {QStringLiteral("DP-8"), QVariantMap{{QStringLiteral("title"), QStringLiteral("Harbour")}, {QStringLiteral("preview"), green}}}});
    p.root->setProperty("shownKnown", true);
    const Tiles tiles = p.tiles();
    QQuickItem* first = tiles.screens.value(QStringLiteral("DP-7"));
    QQuickItem* second = tiles.screens.value(QStringLiteral("DP-8"));
    QQuickItem* third = tiles.screens.value(QStringLiteral("DP-9"));
    if (!first || !second || !third) {
        expect(false, QStringLiteral("S15.1258: no tile for each of the three screens; got %1").arg(keys(tiles.screens)));
        return;
    }
    const auto said = [](QQuickItem* tile) {
        QStringList lines = textsUnder(tile).split(u'\n');
        lines.removeAll(QString());
        return lines.join(u'|');
    };

    // GOAL: S15.1258 -- each screen says its name as KScreenClient.screenNames gives it, never its connector, and the title
    //       of what it shows; a screen showing nothing of WallpaperX's says so once that is known, and nothing about it
    //       before. A "%1" in a title or a name stays.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, each alone, reverted: nameOf() giving `output` -> red,
    //       "S15.1258: the screens say [DP-7|Rain %1]"; the title label's `tile.showing?.title` made
    //       `root.shown[root.kscreen.selectedOutput]?.title` -> red, "[M27Q P (2)|Rain %1]"; its `root.shownKnown ?` made
    //       `true ?` -> red, "while what they show is not known the third says [Studio %2|Not set by WallpaperX]".
    const QString all = QStringLiteral("[%1] [%2] [%3]").arg(said(first), said(second), said(third));
    expect(all == u"[M27Q P (1)|Rain %1] [M27Q P (2)|Harbour] [Studio %2|Not set by WallpaperX]", QStringLiteral("S15.1258: the screens say %1").arg(all));
    p.root->setProperty("shownKnown", false);
    expect(said(third) == u"Studio %2", QStringLiteral("S15.1258: while what they show is not known the third says [%1]").arg(said(third)));
    p.root->setProperty("shownKnown", true);

    // The pointer off every screen, since one under it is brighter.
    QTest::mouseMove(&p.window, QPoint(2, 2));
    const auto opacities = [&] { return QList<double>{first->opacity(), second->opacity(), third->opacity()}; };
    const auto settled = [&](int chosen) {
        return waitFor([&] {
            const QList<double> now = opacities();
            for (int i = 0; i < 3; ++i) {
                if (i == chosen ? now[i] < 1 : now[i] > 0.75) return false;
            }
            return true;
        }, kWaitMs);
    };
    const auto marks = [&] {
        QString out;
        const QQuickItem* mark = markIn(p.root);
        for (QQuickItem* tile : {first, second, third}) {
            out += mark == nullptr ? u'?' : markUnder(mark, tile) ? u'1' : u'0';
        }
        return out;
    };
    const auto pixels = [&]() -> QString {
        QStringList out;
        const QImage grab = p.window.grabWindow();
        const double scale = grab.isNull() ? 1 : double(grab.width()) / p.window.width();
        // High in the picture, above the fade under the words.
        for (QQuickItem* tile : {first, second}) {
            const QPointF at = tile->mapToScene(QPointF(tile->width() / 2, tile->height() * 0.2)) * scale;
            const QRgb c = grab.isNull() ? 0 : grab.pixel(at.toPoint());
            const int most = std::max(qRed(c), qGreen(c));
            const bool one = std::abs(qRed(c) - qGreen(c)) > 60 && qBlue(c) < 40;
            out.append(!one ? QStringLiteral("neither (%1,%2,%3)").arg(qRed(c)).arg(qGreen(c)).arg(qBlue(c))
                            : (most > 160 ? QStringLiteral("bright ") : QStringLiteral("dim ")) +
                                  (most == qRed(c) ? QStringLiteral("red") : QStringLiteral("green")));
        }
        return out.join(u", ");
    };

    // GOAL: S15.1258 -- each screen's picture is the preview of what that screen shows; S15.1259 -- the chosen screen is at
    //       full brightness with the accent's mark under it, and the others are dimmed and have none; a click on another moves
    //       both, and leaves every picture where it was.
    // WHY-THIS-SHAPE: the window is grabbed, so what is graded is the picture drawn at the place of its screen, bright for the
    //       chosen one and dark for the other; the previews' status alone would pass two screens with swapped pictures. The
    //       opacities are waited for because they fade; a fade that never ends fails.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-21, each alone, reverted: the tile's opacity made 1 -> red,
    //       "S15.1259: with the first chosen it is bright and the others dimmed 0"; the mark placed under the first screen whatever
    //       is chosen (`root.tiles[root.placed[0].outputName]`) -> red, "S15.1259: after a click on the second ... marks 100"; the
    //       picture taken from `root.shown[root.kscreen.selectedOutput]` -> red, "S15.1258: with the first chosen the pictures are
    //       bright red, dim red".
    // COVERAGE-ASSERT: both pictures were loaded before the first grab.
    const auto loaded = [&] {
        int ready = 0;
        for (QQuickItem* tile : {first, second}) {
            for (QQuickItem* image : allInheriting(tile, "QQuickImage")) ready += image->property("status").toInt() == 1;
        }
        return ready == 2;
    };
    const bool pictures = waitFor(loaded, kWaitMs);
    const bool one = settled(0);
    const QString marksOne = marks();
    const QString pixelsOne = pixels();
    p.click(second);
    QTest::mouseMove(&p.window, QPoint(2, 2));
    const bool two = settled(1);
    const QString marksTwo = marks();
    const QString pixelsTwo = pixels();
    const auto shares = [&] {
        QStringList out;
        for (double value : opacities()) out.append(QString::number(value));
        return out.join(u' ');
    };
    expect(one && marksOne == u"100", QStringLiteral("S15.1259: with the first chosen it is bright and the others dimmed %1, marks %2").arg(one).arg(marksOne));
    expect(two && marksTwo == u"010" && p.client.selectedOutput() == u"DP-8",
           QStringLiteral("S15.1259: after a click on the second (chosen: %1) it is bright and the others dimmed %2 (%3), marks %4")
               .arg(p.client.selectedOutput()).arg(two).arg(shares(), marksTwo));
    expect(pictures && pixelsOne == u"bright red, dim green", QStringLiteral("S15.1258: with the first chosen the pictures are %1 (loaded %2)").arg(pixelsOne).arg(pictures));
    expect(pictures && pixelsTwo == u"dim red, bright green", QStringLiteral("S15.1258: with the second chosen the pictures are %1 (loaded %2)").arg(pixelsTwo).arg(pictures));

    // GOAL: S15.1259 -- the keyboard chooses a screen too: Tab reaches one, and Space chooses it.
    // WHY-THIS-SHAPE: Tab from wherever the focus is, a few times at most, until a screen that is not the chosen one has it, so
    //       the Space must change the choice.
    // CONTROL: app/qml/MonitorPicker.qml, control_batch.sh 2026-12-20, each alone, reverted: the tile given `focusPolicy:
    //       Qt.NoFocus` -> red, "S15.1259: Tab reached no screen but the chosen one"; given a `Keys.onSpacePressed` that does
    //       nothing -> red, "S15.1259: Space on".
    QString reached;
    for (int i = 0; i < 8 && reached.isEmpty(); ++i) {
        QTest::keyClick(&p.window, Qt::Key_Tab);
        const QString at = tiles.screens.key(p.window.activeFocusItem());
        reached = at == p.client.selectedOutput() ? QString() : at;
    }
    if (reached.isEmpty()) {
        expect(false, QStringLiteral("S15.1259: Tab reached no screen but the chosen one"));
    } else {
        QTest::keyClick(&p.window, Qt::Key_Space);
        expect(p.client.selectedOutput() == reached,
               QStringLiteral("S15.1259: Space on %1 left %2 chosen").arg(reached, p.client.selectedOutput()));
    }
    p.root->setProperty("shown", QVariantMap{});
    p.root->setProperty("shownKnown", false);
}

} // namespace

int main(int argc, char* argv[]) {
    wallpaperx::testing::g_testName = "monitor_picker";
    // Before the QGuiApplication, whose platform theme may connect to the session bus.
    if (const auto refused = refuseUnlessUnderDbusRunSession()) {
        return *refused;
    }
    // Set here, not only by ctest: a run by hand must never open a window on the desktop.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    g_qtHandler = qInstallMessageHandler(skipWithoutPlatform);
    QGuiApplication app(argc, argv);
    qInstallMessageHandler(g_qtHandler);
    if (const auto refused = refuseUnlessPrivateBus()) {
        return *refused;
    }

    // GOAL (harness): a fixture that cannot be read fails the run as the test's own fault; it is
    //       never a skip, which would stop grading the picker while the suite stays green.
    // CONTROL: by hand, test-side: app/tests/data/kscreen_getconfig.json renamed -> "FAIL
    //       (harness): the KScreen fixture ... could not be read", exit 1, ctest "Failed"; restored.
    if (!realFixture()) {
        wallpaperx::testing::harnessFailure("the KScreen fixture " WALLPAPERX_APP_TEST_DATA "/kscreen_getconfig.json could not be read");
        static_cast<void>(wallpaperx::testing::reportHarnessFaults("in this test file's data, not in the app"));
        return 1;
    }
    auto fake = std::make_unique<FakeKScreen>(QStringLiteral("io.wallpaperx.test.FakeKScreen.picker"));
    if (const QString fault = fake->start(); !fault.isEmpty()) {
        notVerified(kGoals, "the fake KScreen could not stand up: " + fault.toStdString());
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    // Every getEdid is held, so each screen keeps its connector name as its display name.
    fake->edidMode = FakeKScreen::Mode::Hold;
    auto client = std::make_unique<KScreenClient>(dbusSource(fake->service()));

    QQuickWindow window;
    window.resize(1000, 700);
    // The app's window is dark behind the screens; a dimmed screen is drawn over it.
    window.setColor(Qt::black);
    QQmlEngine engine;
    QQmlComponent component(&engine);
    component.loadFromModule("WallpaperX", "MonitorPicker");
    const QVariantMap given{{QStringLiteral("kscreen"), QVariant::fromValue(client.get())},
                            {QStringLiteral("shown"), QVariantMap{}},
                            {QStringLiteral("shownKnown"), false}};
    std::unique_ptr<QObject> root(component.createWithInitialProperties(given));
    auto* picker = qobject_cast<QQuickItem*>(root.get());
    if (picker == nullptr) {
        // GOAL (harness): a picker that cannot be made is blamed on its owner -- the file, the test's
        //       own initial property, or a Qt module this install lacks (qml_load.h).
        // CONTROL: control_batch.sh 2026-12-20, each alone, reverted: app/qml/MonitorPicker.qml given `required property int
        //       neverGiven` -> red, "FAIL: app/qml/MonitorPicker.qml did not load: ...Required property neverGiven was not
        //       initialized"; its `import QtQuick.Layouts` made `import QtQuick.NoSuchModule` -> "FAIL (harness):
        //       app/qml/MonitorPicker.qml needs QtQuick.NoSuchModule"; here, the key "kscreen" misspelt "kscreenx" -> "FAIL
        //       (harness): the test passed kscreenx, which app/qml/MonitorPicker.qml does not have".
        reportLoadFailure(component, given, QStringLiteral("app/qml/MonitorPicker.qml"));
        static_cast<void>(wallpaperx::testing::reportCheckFailures());
        static_cast<void>(wallpaperx::testing::reportHarnessFaults("in this test file or its Qt install, not in the app"));
        return 1;
    }
    picker->setParentItem(window.contentItem());
    picker->setSize(QSizeF(1000, 700));
    window.show();
    if (!QTest::qWaitForWindowExposed(&window)) {
        notVerified(kGoals, "the offscreen window was never exposed, so no click can reach it");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }

    Picker p{window, picker, *client, *fake};
    const std::pair<const char*, void (*)(Picker&)> phases[] = {
        {"realLayout", realLayout},         {"overlappingScreens", overlappingScreens}, {"mirroredScreens", mirroredScreens},
        {"emptyConnector", emptyConnector}, {"percentInNames", percentInNames},         {"wholeAtAnySize", wholeAtAnySize},
        {"screensAndWallpapers", screensAndWallpapers}, {"touchingScreens", touchingScreens},
    };
    for (const auto& [name, phase] : phases) {
        if (wallpaperx::testing::phaseSelected(name)) wallpaperx::testing::guardedPhase(name, [&] { phase(p); });
    }

    root.reset();
    client.reset();
    fake.reset();
    const bool failed = wallpaperx::testing::reportCheckFailures();
    const bool faulted = wallpaperx::testing::reportHarnessFaults("in this test file or its fake KScreen, not in the app");
    if (failed || faulted) {
        return 1;
    }
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
