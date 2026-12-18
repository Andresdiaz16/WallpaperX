// SPDX-License-Identifier: GPL-3.0-or-later

// app/qml/LibraryView.qml and app/qml/WallpaperDetail.qml, offscreen, driven by a real
// LibraryManager over a scratch library of wallpaper folders and a real Importer, and served
// previews by the real PreviewImageProvider. Goals S15.45, S15.46, S15.52, S15.55 and S15.82 in
// GOALS.md.

#include "animated_preview.h"
#include "apply_controller.h"
#include "daemon_client.h"
#include "fake_kscreen.h"
#include "importer.h"
#include "kscreen_client.h"
#include "library_manager.h"
#include "plasma_controller.h"
#include "preview_image_provider.h"
#include "qml_load.h"
#include "we_fixtures.h"
#include "wpx_fixtures.h"
#include "wpx_package.h"

#include <QBuffer>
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
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QtQuickTest/quicktest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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

constexpr const char* kGoals = "S15.45, S15.46, S15.52, S15.55, S15.82";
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
// module (qml_load.h). LibraryView takes the importer too; WallpaperDetail does not.
// CONTROL: app/qml/LibraryView.qml given `required property int neverGiven` -> red, "FAIL:
//       app/qml/LibraryView.qml did not load: ...Required property neverGiven was not initialized"; restored.
std::unique_ptr<QQuickItem> load(QQmlEngine& engine, QQuickWindow& window, const char* type, LibraryManager& library, Importer* importer = nullptr,
                                 ApplyController* applier = nullptr) {
    QQmlComponent component(&engine);
    component.loadFromModule("WallpaperX", type);
    QVariantMap given{{QStringLiteral("library"), QVariant::fromValue(&library)}};
    if (importer != nullptr) {
        given.insert(QStringLiteral("importer"), QVariant::fromValue(importer));
    }
    if (applier != nullptr) {
        given.insert(QStringLiteral("applier"), QVariant::fromValue(applier));
    }
    std::unique_ptr<QObject> object(component.createWithInitialProperties(given));
    auto* item = qobject_cast<QQuickItem*>(object.get());
    if (item == nullptr) {
        reportLoadFailure(component, given, QStringLiteral("app/qml/%1.qml").arg(QLatin1String(type)));
        return nullptr;
    }
    object.release();
    item->setParentItem(window.contentItem());
    item->setSize(QSizeF(window.width(), window.height()));
    return std::unique_ptr<QQuickItem>(item);
}

// S15.45, S15.46: the grid.
void grid(QQmlEngine& engine, QQuickWindow& window, LibraryManager& library, Importer& importer, const QString& ocean) {
    const auto view = load(engine, window, "LibraryView", library, &importer);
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
    QQuickItem* usableArea = firstInheriting(usable, "QQuickMouseArea");
    QQuickItem* brokenArea = firstInheriting(broken, "QQuickMouseArea");

    // GOAL: S15.46 -- a broken wallpaper's tile shows its reason and offers no click; a usable one does.
    // WHY-THIS-SHAPE: the MouseArea's `enabled` is read directly because a click on a broken tile
    //       is also refused by LibraryManager::select(), so the click check below cannot see the
    //       QML gate alone; the usable tile's area being enabled shows the lookup found the right item.
    // CONTROL: app/qml/LibraryView.qml, the MouseArea's `enabled: tile.modelData.usable` made
    //       `enabled: true` -> red, "S15.46: the broken tile's click area is enabled"; the reason
    //       label's `tile.modelData.problem` made `qsTr("Broken")` -> red, "the broken tile does not
    //       show its reason; it shows Broken|broken|"; restored.
    expect(textsUnder(broken).contains(QStringLiteral("wallpaper.json is not valid JSON")),
           QStringLiteral("S15.46: the broken tile does not show its reason; it shows %1").arg(textsUnder(broken)));
    // Read as a property: QQuickMouseArea's `enabled` is its own, and QQuickItem::isEnabled() is not it.
    const auto enabled = [](const QQuickItem* area) { return area && area->property("enabled").toBool(); };
    expect(brokenArea && usableArea && !enabled(brokenArea) && enabled(usableArea),
           QStringLiteral("S15.46: the broken tile's click area is %1 and the usable one's %2")
               .arg(enabled(brokenArea) ? QStringLiteral("enabled") : QStringLiteral("disabled or missing"),
                    enabled(usableArea) ? QStringLiteral("enabled") : QStringLiteral("disabled or missing")));

    // GOAL: S15.46 -- clicking a broken tile opens nothing; clicking a usable one opens it.
    // WHY-THIS-SHAPE: the usable click comes second and must select, which proves clicks reach
    //       the tiles at all, so the broken click selecting nothing is not a click that went nowhere.
    // CONTROL: app/qml/LibraryView.qml `enabled: true` together with app/library/library_manager.cpp
    //       select()'s `|| !it->usable()` deleted, in one patch (either alone still refuses) -> red,
    //       "S15.46: clicking the broken tile opened "…/broken""; restored.
    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(broken));
    settleEvents(window);
    expect(library.selectedPath().isEmpty(), QStringLiteral("S15.46: clicking the broken tile opened \"%1\"").arg(library.selectedPath()));
    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(usable));
    settleEvents(window);
    expect(library.selectedPath() == ocean, QStringLiteral("S15.46: clicking the usable tile opened \"%1\", not %2").arg(library.selectedPath(), ocean));
    library.clearSelection();

    // GOAL: S15.45 -- a usable tile's preview loads through QML's own image loader from a wallpaper
    //       folder whose path holds a space, '#', '?', '%' and a non-ASCII letter.
    // WHY-THIS-SHAPE: this is the only check that runs the real URL-to-provider path; the package
    //       test's round trip imitates how Qt splits the URL, this one does not have to.
    // CONTROL: app/library/wpx_package.cpp, previewImageId's folder part made the raw `folderPath` instead of its
    //       base64 (control_batch 2026-11-10, each alone, reverted) -> red, "S15.45: the usable tile's preview ended
    //       with status 3".
    QQuickItem* image = firstInheriting(usable, "QQuickImage");
    // Image.Ready is 1 and Image.Error 3; Null (0) and Loading (2) are not an outcome yet.
    const bool loaded = image && waitUntil([&] { const int s = image->property("status").toInt(); return s == 1 || s == 3; }, kWaitMs);
    expect(loaded && image->property("status").toInt() == 1,
           QStringLiteral("S15.45: the usable tile's preview ended with status %1 (1 is Ready) for %2")
               .arg(image ? image->property("status").toInt() : -1)
               .arg(image ? image->property("source").toUrl().toString() : QString()));
}

// S15.46: the detail view.
void detail(QQmlEngine& engine, QQuickWindow& window, LibraryManager& library, ApplyController& applier, const QString& ocean) {
    if (!library.select(ocean)) {
        expect(false, QStringLiteral("S15.46: ocean could not be opened for the detail view"));
        return;
    }
    const auto view = load(engine, window, "WallpaperDetail", library, nullptr, &applier);
    if (!view) {
        return;
    }
    if (!settleEvents(window)) {
        notVerified("S15.46 (the detail view)", "the offscreen window never finished laying the detail view out");
        return;
    }

    // GOAL: S15.46 -- with no monitor chosen, Apply is shown and cannot be pressed, and the view
    //       says why.
    // WHY-THIS-SHAPE: "Reset to defaults" is found by the same search and must be enabled, so a
    //       lookup that returned some disabled button is not mistaken for Apply. No KScreen answers
    //       here, so nothing is selected; Apply's enabled side is graded in app_main_window.
    // CONTROL: app/qml/WallpaperDetail.qml, Apply's `enabled: root.applier.blockedReason === "" && ...`
    //       made `enabled: root.applier.applyState !== ApplyController.Working` (control_batch) ->
    //       red, "S15.46: Apply is enabled, Reset is enabled, the reason shown is ...".
    QQuickItem* apply = nullptr;
    QQuickItem* reset = nullptr;
    for (QQuickItem* button : allInheriting(view.get(), "QQuickAbstractButton")) {
        const QString text = button->property("text").toString();
        (text == u"Apply" ? apply : (text == u"Reset to defaults" ? reset : button)) = button;
    }
    const QString reason = QStringLiteral("Choose a monitor above to apply it to.");
    QQuickItem* reasonLabel = nullptr;
    for (QQuickItem* item : allInheriting(view.get(), "QQuickText")) {
        if (item->isVisible() && item->property("text").toString() == reason) {
            reasonLabel = item;
        }
    }
    expect(apply && reset && apply->isVisible() && !apply->isEnabled() && reset->isEnabled() && reasonLabel != nullptr,
           QStringLiteral("S15.46: Apply is %1, Reset is %2, the reason shown is %3")
               .arg(apply ? (apply->isEnabled() ? QStringLiteral("enabled") : QStringLiteral("disabled")) : QStringLiteral("missing"),
                    reset ? (reset->isEnabled() ? QStringLiteral("enabled") : QStringLiteral("disabled")) : QStringLiteral("missing"),
                    reasonLabel ? reason : QStringLiteral("none")));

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
    for (QQuickItem* row : rows) {
        const QString key = row->property("modelData").value<WallpaperProperty>().key;
        order.append(key);
        if (key == u"speed") {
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
    // GOAL: S15.46 -- the detail view lists the settings top to bottom in wallpaper.json's order, the
    //       volume the library adds for a video with sound after them.
    // CONTROL: app/qml/WallpaperDetail.qml, the Repeater's `model: root.page` made
    //       `root.page.slice().sort((a, b) => a.setting.key.localeCompare(b.setting.key))` (control_batch,
    //       re-run T35a 2026-12-10) -> red, "S15.46: the settings are shown as mute,speed,tint,volume,zoom, not
    //       speed,mute,tint,zoom,volume"; restored.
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
    // CONTROL: via control_batch.sh, each alone, reverted, in app/qml/WallpaperDetail.qml, both re-run T35a
    //       2026-12-10 (row.current now from root.values): the volume's percentage made
    //       `Number(row.current).toFixed(2)` -> "FAIL: S15.482: ... the volume row [Volume, 1.00] at 1 and [Volume,
    //       0.25] at 0.25 ..."; the label made `row.modelData.label` -> "... the mute row reads [Mute], the volume
    //       row [volume, 100 %] ...". The speed row,
    //       control_batch 2026-10-15: the choice button's `text: qsTr("%1×").arg(modelData)` made
    //       `qsTr("%1").arg(modelData)` -> red, "... the speed row [Speed, 0.5, 1, 2] (edits taken 1)".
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
        // CONTROL: app/qml/WallpaperDetail.qml, 2026-12-09, control_batch, each alone, reverted: `decimals` made 2
        //       (re-run T35a 2026-12-10 as `: row.decimalsOf(...)` made `: 2`) -> red, "S15.482: the zoom row reads [Zoom, 1.25] at 1.25, [Zoom, 0.5] at 0.5, 0 at 0.004, ...";
        //       the label made `String(Number(row.current))` -> red, "..., 0.30000000000000004 at 0.1+0.2, ...";
        //       made `toPrecision(1)` -> red, "[Zoom, 1] at 1.25, ..., 3 at 2.5".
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
    // CONTROL: app/qml/WallpaperDetail.qml, control_batch 2026-10-14: `isChoice` made `false` (the
    //       slider back) -> red, "S15.46: the speed row shows a slider 1 and buttons [] with [] checked".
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
    // CONTROL: app/qml/WallpaperDetail.qml, control_batch 2026-10-15: the button's `checked:` binding
    //       made `modelData === row.modelData.defaultValue` -> red, "S15.46: after speed was set to 2 in
    //       the library the checked speed is [1×]".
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
    // CONTROL: app/qml/WallpaperDetail.qml, control_batch 2026-10-14: onClicked deleted -> red, "S15.46:
    //       after a click on 0.5× the library holds speed 2 and [0.5×] is checked"; 2026-10-15:
    //       `autoExclusive: true` made `false` -> red, "S15.46: after a second click on 0.5× the library
    //       holds speed 0.5 and [] is checked". Not red: onClicked given `checked = checked;` after the write (the clicked
    //       button's binding cut) stays green, since at the reset the 1× button's binding checks it and
    //       autoExclusive unchecks the rest; the reset line went red under the `checked:` break above
    //       ("S15.46: after a reset [0.5×] is checked, not 1×", 2026-10-15).
    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(choices[0]));
    settleEvents(window);
    expect(speed() == 0.5 && checkedChoices() == u"0.5×",
           QStringLiteral("S15.46: after a click on 0.5× the library holds speed %1 and [%2] is checked").arg(speed()).arg(checkedChoices()));
    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(choices[0]));
    settleEvents(window);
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
    // CONTROL: via control_batch.sh, 2026-10-11, each alone, reverted, in app/qml/WallpaperDetail.qml: the
    //       Switch's `checked` without `!== row.isMute` -> "FAIL: S15.481: a muted wallpaper's Sound switch
    //       started on; after a click the library holds mute true and the switch is off"; its onToggled without
    //       the inversion -> "... started off; after a click the library holds mute true and the switch is on"
    //       and the reset line; onToggled given `checked = checked;` after the write (the binding cut) ->
    //       "FAIL: S15.46: after a click and a reset the Sound switch is on", alone.
    const bool startsOff = !toggle->property("checked").toBool();
    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(toggle));
    settleEvents(window);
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
    // WHY-THIS-SHAPE: found by its "Paused" label in the same row, since the switch has no key of its own; both
    //       clicks are graded, so a switch stuck on either value is red. "Only for videos" is S15.1134, in
    //       positionControls, which opens a still.
    // CONTROL: app/qml/WallpaperDetail.qml, control_batch T6a, each reverted: the Switch given `enabled: false` ->
    //       red, "S15.1080: the Paused switch is shown 1, enabled 0 ..."; its onToggled made `{}` -> red, the same line
    //       with "library paused false then false".
    QQuickItem* pausedSwitch = nullptr;
    for (QQuickItem* candidate : allInheriting(view.get(), "QQuickSwitch")) {
        for (QQuickItem* text : allInheriting(candidate->parentItem(), "QQuickText")) {
            if (text->parentItem() == candidate->parentItem() && text->property("text").toString() == u"Paused") {
                pausedSwitch = candidate;
            }
        }
    }
    if (!pausedSwitch) {
        expect(false, QStringLiteral("S15.1080: no switch labelled Paused in Ocean's detail view"));
        return;
    }
    const bool pausedShown = pausedSwitch->isVisible();
    const bool pausedEnabled = pausedSwitch->isEnabled();
    const auto pausedValue = [&] { return library.propertyValues().value(QStringLiteral("paused")).toBool(); };
    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(pausedSwitch));
    settleEvents(window);
    const bool firstClick = pausedValue();
    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(pausedSwitch));
    settleEvents(window);
    const bool secondClick = pausedValue();
    expect(pausedShown && pausedEnabled && firstClick && !secondClick,
           QStringLiteral("S15.1080: the Paused switch is shown %1, enabled %2, library paused %3 then %4 after two clicks; "
                          "expected shown, enabled, true then false").arg(pausedShown).arg(pausedEnabled).arg(firstClick).arg(secondClick));
    library.resetPropertyValues();
    settleEvents(window);
}

// S15.52, S15.55: a library too long to fit, scrolled to its end.
void busyGrid(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    constexpr int kPackages = 40;
    const QString dir = root + QStringLiteral("/busy");
    const QString badName = QStringLiteral("bad %2 %1");
    bool built = writeFolder(dir + QLatin1Char('/') + badName, {{QStringLiteral("wallpaper.json"), "hello"}}).isEmpty();
    for (int i = 0; i < kPackages && built; ++i) {
        OrderedJson json = planManifest();
        json["title"] = QStringLiteral("Tile %1").arg(i, 2, 10, QLatin1Char('0')).toStdString();
        const Entries entries{{QStringLiteral("wallpaper.json"), jsonBytes(json)},
                              {QStringLiteral("preview.png"), pngBytes(64, 36)},
                              {QStringLiteral("assets/video.mp4"), QByteArrayLiteral("not really a video")}};
        built = writeFolder(dir + QStringLiteral("/tile%1").arg(i, 2, 10, QLatin1Char('0')), entries).isEmpty();
    }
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
    const auto view = load(engine, window, "LibraryView", library, &importer);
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
    // CONTROL: app/qml/LibraryView.qml, 2026-11-11, control_batch, each alone, reverted: the one-pass
    //       `.replace(/%[12]/g, ...)` made `.arg(tile.modelData.displayTitle).arg(tile.modelData.problem)` -> red,
    //       "S15.55: the broken tile's accessible name is "bad %2 wallpaper.json is not valid JSON ..."; its
    //       `displayTitle` made `fileName` (re-run 2026-12-09 with the web-item fixture) -> red, "S15.55: the titled
    //       broken tile's accessible name is "2002, cannot be used: Wallpaper Engine web wallpapers are not supported."".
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
        expect(!name.hasError() && got == want && problem == u"Wallpaper Engine web wallpapers are not supported.",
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
    // CONTROL: app/library/library_manager.cpp, WallpaperListModel::assign() made a reset
    //       (`beginResetModel(); m_rows = std::move(wallpapers); endResetModel(); return;` first)
    //       -> red, "S15.52: after tile01 changed (reread 1) the grid's contentY went 1350 -> 0 and
    //       0 of 17 tiles survived"; app/qml/LibraryView.qml's `model: root.library.wallpaperModel`
    //       made `root.library.wallpapers` -> red, the same line; IN_CLOSE_WRITE deleted from
    //       app/library/folder_watcher.cpp's kInsideEvents, so the rewrite is never re-read -> red,
    //       "(reread 0)"; restored.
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
    // CONTROL: by hand, test-side, the time set to `target.stamp.modifiedNs` itself -> "NOT VERIFIED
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

QQuickItem* buttonNamed(QQuickItem* view, const QString& text) {
    for (QQuickItem* button : allInheriting(view, "QQuickAbstractButton")) {
        if (button->property("text").toString() == text) {
            return button;
        }
    }
    return nullptr;
}

// The banner (a Frame) whose label starts with `prefix`, shown or not.
QQuickItem* bannerStarting(QQuickItem* view, const QString& prefix) {
    for (QQuickItem* frame : allInheriting(view, "QQuickFrame")) {
        for (QQuickItem* label : allInheriting(frame, "QQuickLabel")) {
            if (label->property("text").toString().startsWith(prefix)) {
                return frame;
            }
        }
    }
    return nullptr;
}

bool click(QQuickWindow& window, QQuickItem* item) {
    if (item == nullptr || !item->isVisible() || !settleEvents(window)) {
        return false;
    }
    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(item));
    return settleEvents(window);
}

// S15.82: the importer as the library view shows it.
void importerViews(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    if (::geteuid() == 0) {
        notVerified("S15.82", "running as root, which can write into a read-only folder");
        return;
    }
    const QString drop = root + QStringLiteral("/view-drop");
    const QString wallpapers = drop + QStringLiteral("/wallpapers");
    const auto package = zipBytes(root + QStringLiteral("/view.scratch"), planEntries(titled("Dropped")));
    if (!package || !QDir().mkpath(wallpapers) || !setMode(wallpapers, 0555)) {
        harnessFailure("S15.82: the drop folder with a read-only wallpapers/ could not be built");
        return;
    }
    LibraryManager library(wallpapers, 30);
    Importer importer(drop, wallpapers, 30);
    library.rescan();
    importer.rescan();
    const auto view = load(engine, window, "LibraryView", library, &importer);
    const bool ready = view && waitUntil([&] { return library.state() == LibraryManager::State::Ready && !importer.busy(); }, kWaitMs) &&
                       settleEvents(window);
    if (!ready) {
        static_cast<void>(setMode(wallpapers, 0755));
        expect(!view, QStringLiteral("S15.82: the empty library never settled, or the view was never laid out"));
        return;
    }

    // GOAL: S15.82 -- an empty library says where a .wpx can be put -- the importer's drop
    //       folder -- and the header offers Import… and Rescan.
    // CONTROL: app/qml/LibraryView.qml, the empty sentence's `.arg(root.importer.dropDirectory)` made
    //       `.arg(root.library.directory)` -> red, "S15.82: the empty library reads [...…/view-drop/wallpapers.|...]";
    //       the Import button given `visible: false` -> red, "S15.82: the header's Import… button is
    //       missing or hidden"; restored.
    const QString sentence = QStringLiteral("No wallpapers yet. Import a .wpx file, or put one in %1.").arg(importer.dropDirectory());
    expect(textsUnder(view.get()).contains(sentence), QStringLiteral("S15.82: the empty library reads [%1], not \"%2\"").arg(textsUnder(view.get()), sentence));
    QQuickItem* importButton = buttonNamed(view.get(), QStringLiteral("Import…"));
    QQuickItem* rescanButton = buttonNamed(view.get(), QStringLiteral("Rescan"));
    expect(importButton && importButton->isVisible(), QStringLiteral("S15.82: the header's Import… button is missing or hidden"));

    // GOAL: S15.82 -- an import that fails is shown as its sentence in a banner with a Dismiss
    //       button, and Dismiss clears it; Rescan then re-reads the drop folder, so a file whose
    //       import failed is imported once the reason is gone, and the success is shown as its
    //       own banner, "Imported <title>.", whose Dismiss clears it too.
    // WHY-THIS-SHAPE: the file is dropped while wallpapers/ is read-only, so its import fails and
    //       is not recorded; the folder is made writable with no event the drop folder's watch
    //       reports, so only the Rescan button can bring the retry. Buttons are pressed with real
    //       clicks, which also shows each is visible and enabled; each banner is found by its
    //       label, shown or not, so a hidden banner is told apart from a missing one.
    // CONTROL: app/qml/LibraryView.qml, one per run: the problems Banner given `visible: false` ->
    //       red, "the problems banner is hidden" (and its Dismiss line, as a hidden button cannot be
    //       clicked); its `onDismissed: root.importer.dismissProblems()` made `onDismissed: {}` ->
    //       red, "after Dismiss the problems are [x.wpx could not be imported. ...]" only; Rescan's
    //       `root.importer.rescan();` deleted -> red, "after Rescan the notices are [] and the
    //       library lists []"; the notices Banner given `visible: false` -> red, "the notices banner
    //       is hidden" (and its Dismiss line); its `onDismissed: root.importer.dismissNotices()` made
    //       `onDismissed: {}` -> red, "after Dismiss the notices are [Imported Dropped.]" only; the
    //       shared Banner's `visible: banner.text.length > 0` made `visible: false` -> red, all four
    //       banner lines; restored. Re-run 2026-11-11 (control_batch) after the Banner gained `dismissible`:
    //       that last break and the problems `onDismissed: {}` break each red as described.
    const QString staged = drop + QStringLiteral("/.x.wpx");
    if (!writeBytes(staged, *package) || ::rename(QFile::encodeName(staged).constData(), QFile::encodeName(drop + QStringLiteral("/x.wpx")).constData()) != 0) {
        static_cast<void>(setMode(wallpapers, 0755));
        harnessFailure("S15.82: x.wpx could not be dropped in");
        return;
    }
    const bool failed = waitUntil([&] { return !importer.problems().isEmpty() && !importer.busy(); }, kWaitMs) && settleEvents(window);
    if (!setMode(wallpapers, 0755)) {
        harnessFailure("S15.82: wallpapers/ could not be made writable again");
        return;
    }
    if (!failed || !importer.problems().constFirst().startsWith(QStringLiteral("x.wpx could not be imported."))) {
        expect(false, QStringLiteral("S15.82: the import into a read-only wallpapers/ reported [%1]").arg(importer.problems().join(QStringLiteral(" | "))));
        return;
    }
    QQuickItem* problems = bannerStarting(view.get(), QStringLiteral("x.wpx could not be imported."));
    expect(problems && problems->isVisible(), QStringLiteral("S15.82: the problems banner is %1").arg(problems ? QStringLiteral("hidden") : QStringLiteral("missing")));
    const bool dismissedProblems = problems && click(window, buttonNamed(problems, QStringLiteral("Dismiss")));
    expect(dismissedProblems && importer.problems().isEmpty() && !problems->isVisible(),
           QStringLiteral("S15.82: after Dismiss the problems are [%1]").arg(importer.problems().join(QStringLiteral(" | "))));

    const bool rescanned = click(window, rescanButton);
    const bool imported = rescanned && waitUntil([&] { return !importer.notices().isEmpty() && library.wallpapers().size() == 1; }, kWaitMs) &&
                          settleEvents(window);
    QStringList listed;
    for (const Wallpaper& w : library.wallpapers()) {
        listed.append(w.displayTitle());
    }
    expect(imported && importer.notices() == QStringList{QStringLiteral("Imported Dropped.")},
           QStringLiteral("S15.82: after Rescan the notices are [%1] and the library lists [%2]").arg(importer.notices().join(QStringLiteral(" | ")), listed.join(u", ")));
    if (!imported) {
        return;
    }
    QQuickItem* notices = bannerStarting(view.get(), QStringLiteral("Imported Dropped."));
    expect(notices && notices->isVisible(), QStringLiteral("S15.82: the notices banner is %1").arg(notices ? QStringLiteral("hidden") : QStringLiteral("missing")));
    const bool dismissedNotices = notices && click(window, buttonNamed(notices, QStringLiteral("Dismiss")));
    expect(dismissedNotices && importer.notices().isEmpty() && !notices->isVisible(),
           QStringLiteral("S15.82: after Dismiss the notices are [%1]").arg(importer.notices().join(QStringLiteral(" | "))));
}

// S15.727-S15.731: the detail view's position controls, on a still and a video of their own.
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
    KScreenClient kscreen(dbusSource(QStringLiteral("io.wallpaperx.test.KScreen.unowned")));
    DaemonClient daemon(QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.Daemon.unowned"));
    PlasmaController plasma(QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.PlasmaShell.unowned"), 2000);
    ApplyController applier(kscreen, library, daemon, plasma, scratchPath + QStringLiteral("/screen-settings.json"));
    library.rescan();
    if (!waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 2; }, kWaitMs) ||
        !library.select(dir + QStringLiteral("/art"))) {
        harnessFailure(std::string(goals) + ": the still was never listed and opened");
        return;
    }
    const auto view = load(engine, window, "WallpaperDetail", library, nullptr, &applier);
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the detail view did not load or was never laid out");
        return;
    }
    // The Paused switch, found by its "Paused" label in the same row: -1 if none, else whether it is shown.
    const auto pausedShown = [&] {
        for (QQuickItem* candidate : allInheriting(view.get(), "QQuickSwitch")) {
            for (QQuickItem* text : allInheriting(candidate->parentItem(), "QQuickText")) {
                if (text->parentItem() == candidate->parentItem() && text->property("text").toString() == u"Paused") {
                    return int(candidate->isVisible());
                }
            }
        }
        return -1;
    };
    // GOAL: S15.1134 (D12-i, "only for videos") -- the Paused switch is hidden on a still and shown on a video.
    // WHY-THIS-SHAPE: the switch must be found (not -1) on the still too, so a missing switch cannot pass as hidden;
    //       the video half is graded at the end of this phase, where the video is opened.
    // CONTROL: app/qml/WallpaperDetail.qml the Paused row's `visible: root.chosen.type === "video"` made `visible: true`
    //       (control_batch T7a, reverted) -> red, "S15.1134: on the still the Paused switch is 1 ...".
    const int pausedOnStill = pausedShown();
    expect(pausedOnStill == 0, QStringLiteral("S15.1134: on the still the Paused switch is %1; expected 0 (hidden; -1 is not found)").arg(pausedOnStill));
    const auto buttonText = [&](const QString& text) -> QQuickItem* {
        for (QQuickItem* b : allInheriting(view.get(), "QQuickAbstractButton")) {
            if (b->property("text").toString() == text) {
                return b;
            }
        }
        return nullptr;
    };
    const auto shown = [&](const QString& text) { QQuickItem* b = buttonText(text); return b && b->isVisible(); };
    const auto press = [&](const QString& text) {
        QQuickItem* b = buttonText(text);
        if (!b || !b->isVisible()) {
            return false;
        }
        QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(b));
        return settleEvents(window);
    };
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

    // GOAL: S15.727 -- the detail view offers one button per mode the wallpaper takes (all six for a still,
    //       no Tile for a video), clicking one sets "position", and the zoom and offset rows and Frame as
    //       Cover are shown only in Free.
    // WHY-THIS-SHAPE: clicked through the window, so a button that is drawn but sets nothing is red; the
    //       free rows are counted as visible sliders, which a still declaring nothing has no others of.
    // CONTROL: app/qml/WallpaperDetail.qml, control_batch 2026-10-18, each reverted: the mode button's onClicked
    //       made `{}` -> red, "S15.727: the still shows [Cover,...,Free], free rows hidden in cover 1, Tile took 0,
    //       Free took 0 and shows 0 slider(s)"; Frame as Cover's `visible:` made `true` -> red, "... free rows
    //       hidden in cover 0, ...".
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
    // CONTROL: app/qml/WallpaperDetail.qml the zoom slider's `onMoved: root.setZoom(Math.pow(10, value))` made
    //       `root.setZoom(value)` (control_batch 2026-10-18, re-run T35a 2026-12-10, reverted) -> red, "S15.728: the zoom slider sat at 0.5
    //       of its track at zoom 1, and three quarters set free zoom 0.5 x 0 y 0".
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
    // CONTROL: app/qml/WallpaperDetail.qml, control_batch 2026-10-18, each reverted: setZoom()'s
    //       `if (Math.abs(offset) > reach)` made `if (false)` (re-run T35a 2026-12-10, setZoom reads root.values) -> red, "S15.729: ... after the drag it reads free
    //       zoom 0.5 x 2 y -3"; the offset slider's `from: -root.offsetReach(root.zoom)` made
    //       `-Positioning.maximumOffset` -> red, "... -10 to 0.65 at zoom 0.5 ..."; setZoom()'s
    //       `root.library.setPropertyValues(values);` made one setPropertyValue per key -> red, "... in 3 notice(s)".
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
    // CONTROL: app/qml/WallpaperDetail.qml the mode button's onClicked also setting zoom to 1 (control_batch
    //       2026-10-18, reverted) -> red, "S15.731: framed as "free zoom 0.5 x 0.3 y -0.65", Fit took 1, and back
    //       in Free it reads "free zoom 1 x 0.3 y -0.65"".
    drag(xSlider, 0.3);
    const QString before = framing();
    const bool fit = press(QStringLiteral("Fit")) && value("position") == QVariant(QStringLiteral("fit"));
    const bool back = press(QStringLiteral("Free"));
    expect(fit && back && framing() == before && std::abs(value("position.x").toDouble() - 0.3) < 1e-9,
           QStringLiteral("S15.731: framed as \"%1\", Fit took %2, and back in Free it reads \"%3\"").arg(before).arg(fit).arg(framing()));

    // GOAL: S15.730 -- Frame as Cover puts zoom back to 1 and both offsets to 0, as doubles, and stays in Free;
    //       S15.787 -- in one change notice.
    // CONTROL: app/qml/WallpaperDetail.qml, control_batch 2026-10-18, each reverted: the `[Positioning.zoomKey]: 1.0`
    //       entry deleted from Frame as Cover's map -> red, "S15.730: after Frame as Cover it reads "free zoom 0.5
    //       x 0 y 0" ..."; its one setPropertyValues call made three setPropertyValue calls -> red, "... in 3 notice(s)".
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
    // WHY-THIS-SHAPE: the page is shortened so the settings overflow and Frame as Cover is reached by wheeling, as on
    //       the desktop. The click goes the moment the button is on screen, with no settle, which is when a gliding
    //       view swallowed it. Real QWheelEvent and mouse events through the window, not contentY set by the test.
    // CONTROL: control_batch.sh 2026-12-14 (T50b), each alone, reverted, app/qml/WheelScroll.qml: the first WheelHandler
    //       disabled -> "S15.1000: a notch scrolled 0 px" and
    //       "... (on screen 0, view moving 0) reads "free zoom 2 x 0.3 y 0""; its `* 20` made `* 10` -> "S15.1000: a notch scrolled 30 px". LIMIT: offscreen, the view without the
    //       handler did not move on these wheel events at all, so the glide that swallowed a click is not reproduced
    //       here; the click half is graded only as "the wheel brings the button on screen and one click takes".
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
            for (int i = 0; i < 40 && flick->property("contentY").toDouble() < room - 0.5; ++i) {
                notch();
            }
            const auto coverAt = [&] { return cover->mapToScene(QPointF(cover->width() / 2, cover->height() / 2)); };
            // The Flickable's own clip in the scene: a centre inside it is what a click there reaches.
            const QRectF shown = flick->mapRectToScene(QRectF(0, 0, flick->width(), flick->height()));
            const auto visibleNow = [&] { return shown.contains(coverAt()); };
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
        // WHY-THIS-SHAPE: a slider of this style takes the wheel only where it is told to, so it is told, and is given the
        //       same event itself first: the zoom must change then. LIMIT: Qt's own handling, not the KDE style's.
        // CONTROL: control_batch.sh 2026-12-14 (T50b), each alone, reverted, in app/qml/WheelScroll.qml: the wheel's area put
        //       under the controls -> "P4.436: a notch over the zoom slider ..." and "P4.436: the sideways wheel over the zoom
        //       slider ...". LIMIT: its second WheelHandler taken away alone stays green, as main_window_test says.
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
    // CONTROL: app/qml/WallpaperDetail.qml the mode Repeater's `model: root.chosen.positionModes` made a
    //       literal list of all six (control_batch 2026-10-18, reverted) -> red, "S15.727: the video (opened 1)
    //       shows [Cover,Fit,Center,Tile,Stretch,Free]".
    const bool video = library.select(dir + QStringLiteral("/clip")) && settleEvents(window);
    expect(video && shownModes() == u"Cover,Fit,Center,Stretch,Free", QStringLiteral("S15.727: the video (opened %1) shows [%2]").arg(video).arg(shownModes()));
    // GOAL: S15.1134, video half. CONTROL: the Paused row's `visible:` made `false` (control_batch T7a, reverted)
    //       -> red, "S15.1134: on the video ... the Paused switch is 0".
    expect(video && pausedShown() == 1, QStringLiteral("S15.1134: on the video (opened %1) the Paused switch is %2; expected 1 (shown)").arg(video).arg(pausedShown()));
}

// P4.18
void sourceProblemsBanner(QQmlEngine& engine, QQuickWindow& window, const QString& root) {
    const QString top = root + QStringLiteral("/sources-view");
    const QString wpx = top + QStringLiteral("/wallpapers");
    const QString steam = top + QStringLiteral("/steam");
    const QString item = steamItemFolder(steam) + QStringLiteral("/1001");
    if (!QDir().mkpath(top) || !writeBytes(wpx, "a file") || !writeSteamRoot(steam, {steam}).isEmpty() ||
        !writeItem(steam, QStringLiteral("1001"), videoItem(QStringLiteral("Rain"))).isEmpty()) {
        harnessFailure("P4.18: the failing library and the fake Steam could not be written");
        return;
    }
    LibraryManager library(wpx, 30, 200, LibraryManager::Watching::Inotify, 2000, {steam});
    // Never asked to scan: the view requires one, and its banners stay empty.
    Importer importer(top + QStringLiteral("/drop"), wpx, 30);
    library.rescan();
    const auto view = load(engine, window, "LibraryView", library, &importer);
    const QString heading = QStringLiteral("Some wallpapers could not be listed.");
    const QString reason = wpx + QStringLiteral(" is not a folder.");
    const bool listed = view && waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().size() == 1; }, kWaitMs) &&
                        settleEvents(window);
    if (!listed) {
        expect(!view, QStringLiteral("P4.18: the Wallpaper Engine video beside a failing library never listed"));
        return;
    }
    // GOAL: P4.18 -- while the library is Ready and `problems` is not empty, a banner reads "Some
    //       wallpapers could not be listed." and each problem, with no Dismiss button; when it is
    //       Unavailable the banner is gone and the centred message says why; with no problems it is gone.
    // WHY-THIS-SHAPE: the banner is found by its label whether shown or not, so hidden is told apart from
    //       missing; the Dismiss button is looked for inside that banner only, beside the import banners'.
    // CONTROL: app/qml/LibraryView.qml, 2026-11-11, control_batch, each alone, reverted: the banner's
    //       `dismissible: false` deleted -> red, "P4.18: ... Dismiss shown 1"; `root.library.state ===
    //       LibraryManager.Ready &&` deleted -> red, "P4.18: with nothing listed the view reads [...]";
    //       `root.library.problems.length > 0` made `true` -> red, "P4.18: with no problems the view reads [...]".
    QQuickItem* banner = bannerStarting(view.get(), heading);
    QQuickItem* dismiss = banner ? buttonNamed(banner, QStringLiteral("Dismiss")) : nullptr;
    expect(banner && banner->isVisible() && textsUnder(view.get()).contains(heading + u'\n' + reason) && !(dismiss && dismiss->isVisible()),
           QStringLiteral("P4.18: beside a listed item the problems banner is %1, Dismiss shown %2; the view reads [%3]")
               .arg(banner ? (banner->isVisible() ? QStringLiteral("shown") : QStringLiteral("hidden")) : QStringLiteral("missing"))
               .arg(dismiss && dismiss->isVisible()).arg(textsUnder(view.get())));

    QDir(item).removeRecursively();
    const bool empty = waitUntil([&] { return library.state() == LibraryManager::State::Unavailable; }, kWaitMs) && settleEvents(window);
    const QString centred = QStringLiteral("Wallpapers could not be listed. %1").arg(reason);
    expect(empty && !textsUnder(view.get()).contains(heading) && textsUnder(view.get()).contains(centred),
           QStringLiteral("P4.18: with nothing listed the view reads [%1]").arg(textsUnder(view.get())));

    if (!QFile::remove(wpx) || !writeFolder(wpx + QStringLiteral("/ocean"), planEntries(QByteArray(kPlanManifest))).isEmpty()) {
        harnessFailure("P4.18: the library folder could not be put back");
        return;
    }
    library.rescan();
    const bool clean = waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.problems().isEmpty() && library.wallpapers().size() == 1; }, kWaitMs) &&
                       settleEvents(window);
    expect(clean && !textsUnder(view.get()).contains(heading),
           QStringLiteral("P4.18: with no problems the view reads [%1]").arg(textsUnder(view.get())));

    // GOAL: P4.30, P4.18 -- an empty library whose only problem is a Steam one shows the import
    //       instructions and the problems banner together.
    // WHY-THIS-SHAPE: the banner is found and must be visible, and the instructions are compared whole, so
    //       a view that shows either alone fails.
    // CONTROL: app/qml/LibraryView.qml, 2026-11-11, control_batch, each alone, reverted, each red with "P4.30: an
    //       empty library with only a Steam problem ...": the banner's text needing `grid.count > 0` -> "shows banner
    //       0"; the "No wallpapers yet" sentence emptied while there are problems -> "shows banner 1 and reads [...]"
    //       without it; app/library/library_manager.cpp state() Unavailable with only Steam problems -> "(reached 0)".
    if (!QDir(wpx + QStringLiteral("/ocean")).removeRecursively() ||
        !writeBytes(steam + QStringLiteral("/steamapps/libraryfolders.vdf"), "\"libraryfolders\" {")) {
        harnessFailure("P4.30: the library could not be emptied, or the list cut off");
        return;
    }
    library.rescan();
    const bool steamOnly = waitUntil([&] { return library.state() == LibraryManager::State::Ready && library.wallpapers().isEmpty() && library.problems().size() == 1; }, kWaitMs) &&
                           settleEvents(window);
    const QString none = QStringLiteral("No wallpapers yet. Import a .wpx file, or put one in %1.").arg(importer.dropDirectory());
    QQuickItem* steamBanner = bannerStarting(view.get(), heading);
    expect(steamOnly && textsUnder(view.get()).contains(none) && steamBanner && steamBanner->isVisible() &&
               textsUnder(view.get()).contains(heading + u'\n' + library.problems().value(0)),
           QStringLiteral("P4.30: an empty library with only a Steam problem (reached %1) shows banner %2 and reads [%3]")
               .arg(steamOnly).arg(steamBanner && steamBanner->isVisible()).arg(textsUnder(view.get())));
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

// A GIF preview plays only while looked at: on a tile while the pointer is over it, and on the open
// item's page; it is not there otherwise. Not checked: the pixels updatePaintNode() draws (nothing
// here grabs the window), so a player that is "shown" but draws nothing or draws wrongly passes.
// GOAL: AnimatedPreview (app/library/animated_preview.cpp, app/qml/LibraryView.qml) exists on a tile
//       only while the pointer is over it, plays there (`shown`, set when the first frame decodes),
//       hides the still under it while playing and gives it back after, and keeps an unusable tile's
//       faded look while playing.
// WHY-THIS-SHAPE: the pointer is moved to the "away" corner before the grid loads, and that corner is
//       checked to be on no tile, since Qt Quick re-delivers hover to new items under a pointer left
//       by earlier tests. Two tiles, one usable and one faded (a Steam web item with a GIF preview),
//       since the fade lives on an item the GIF shares and a usable tile cannot show it is lost.
// CONTROL: control_batch.sh, app_library_view (T34a, 2026-12-10), each in
//       app/qml/LibraryView.qml unless named: the Loader's `active` without `hover.hovered` -> "FAIL:
//       P4-9A: a tile not pointed at has a GIF player"; `active: false` -> "FAIL: P4-9A: the tile under
//       the pointer does not play its GIF (usable)"; the Image's `visible` line removed -> "FAIL: P4-9A:
//       the still preview shows under the playing GIF (usable)"; the fade moved from the wrapping Item
//       to the Image -> "FAIL: P4-9A: the faded tile's GIF plays unfaded (1)"; the Image's `visible` made
//       `false` -> "FAIL: P4-9A: the still preview stays hidden after the GIF stops (usable)";
//       app/library/animated_preview.cpp never setting `painted` on the first frame -> "FAIL: P4-9A: the
//       tile under the pointer does not play its GIF (usable)". The entry has no phases; each ran whole.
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
        const auto view = load(engine, window, "LibraryView", library, &importer);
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
    KScreenClient kscreen(dbusSource(QStringLiteral("io.wallpaperx.test.KScreen.unowned")));
    DaemonClient daemon(QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.Daemon.unowned"));
    PlasmaController plasma(QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.PlasmaShell.unowned"), 2000);
    ApplyController applier(kscreen, library, daemon, plasma, scratchPath + QStringLiteral("/gif-screen-settings.json"));
    if (!library.select(dir + QStringLiteral("/moving"))) {
        harnessFailure(std::string(goals) + ": the GIF wallpaper could not be opened");
        return;
    }
    const auto view = load(engine, window, "WallpaperDetail", library, nullptr, &applier);
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the detail view did not load or was never laid out");
        return;
    }
    // GOAL: the detail page (app/qml/WallpaperDetail.qml) plays the GIF with its still hidden, and the
    //       player is gone while the page is hidden or the window minimised.
    // WHY-THIS-SHAPE: the page is shown again before minimising, so the minimise check starts from a
    //       playing player rather than from one the hiding already removed.
    // CONTROL: control_batch.sh, app_library_view (T34a, 2026-12-10), in
    //       app/qml/WallpaperDetail.qml: `root.visible &&` dropped from the Loader -> "FAIL: P4-9A: the
    //       page's GIF player outlives the page being hidden"; the Window.Minimized term dropped -> "FAIL:
    //       P4-9A: the page's GIF player outlives the window being minimised"; the Image's `visible` line
    //       removed -> "FAIL: P4-9A: the page's still preview shows under the playing GIF".
    const QUrl previewUrl = library.selectedWallpaper().previewSource();
    QQuickItem* still = nullptr;
    for (QQuickItem* image : allInheriting(view.get(), "QQuickImage")) {
        if (image->property("source").toUrl() == previewUrl) still = image;
    }
    const bool pagePlays = playing(view.get());
    expect(pagePlays, QStringLiteral("P4-9A: the open item's page does not play its GIF"));
    if (still == nullptr) {
        harnessFailure(std::string(goals) + ": the page shows no Image of the selected preview");
    } else if (pagePlays) {
        expect(!still->isVisible(), QStringLiteral("P4-9A: the page's still preview shows under the playing GIF"));
    }
    view->setVisible(false);
    expect(waitUntil([&] { return players(view.get()).isEmpty(); }, kWaitMs),
           QStringLiteral("P4-9A: the page's GIF player outlives the page being hidden"));
    view->setVisible(true);
    if (!playing(view.get())) {
        expect(false, QStringLiteral("P4-9A: the page does not play its GIF again once shown"));
        return;
    }
    window.showMinimized();
    if (!waitUntil([&] { return window.visibility() == QWindow::Minimized; }, kWaitMs)) {
        notVerified(goals, "the offscreen platform never reported the window minimised");
    } else {
        expect(waitUntil([&] { return players(view.get()).isEmpty(); }, kWaitMs),
               QStringLiteral("P4-9A: the page's GIF player outlives the window being minimised"));
    }
    window.showNormal();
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

    // GOAL: P4.479 -- a tile's still (PreviewImageProvider::requestImage, app/library/preview_image_provider.cpp,
    //       at a tile's smaller size) is the picture of an animation that starts black, clear or black with a
    //       mark -- the first frame of its fade near the brightest -- and is the first frame of one that starts
    //       with a dark picture, or is black throughout; a still picture is itself.
    // WHY-THIS-SHAPE: the provider is asked first, as a tile asks before anyone hovers, so the hover below reads
    //       the start the still remembered, as in the app. The fade has a dark frame before its bright one, so a
    //       still taken at the first frame that is not black is told from the right one.
    // CONTROL: control_batch.sh, app_library_view, T61a 2026-12-17, each alone, restored, in
    //       app/library/preview_image_provider.cpp: requestImage()'s `if (reader.supportsAnimation())` made false
    //       -> "FAIL: P4.479: the still of "black with a mark, then a fade in" shows black, not bright grey"; lookOf()'s
    //       lit mask 0x00E0E0E0 made 0x00C0C0C0 -> "FAIL: P4.479: the still of "a dark picture first" shows yellow,
    //       not dark grey". The still picture's row has no break of its own: no change here alters it.
    PreviewImageProvider provider;
    for (qsizetype i = 0; i < qsizetype(fixtures.size()); ++i) {
        QSize size;
        const QImage still = provider.requestImage(ids[i], &size, QSize(8, 8));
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
    // CONTROL: control_batch.sh, app_library_view, T61a 2026-12-17, each alone, restored. In
    //       app/library/animated_preview.cpp: Playing's `first(start.frame), looking(start.unfinished)` made
    //       `first(0), looking(true)` -> "FAIL: P4.480: hovering "black with a mark, then a fade in" starts on dark
    //       grey, not on bright grey"; `bool drawn = frame >= current.first` made `true` -> "... "clear, then black"
    //       draws a frame before its start (drawn: green, blue, nothing, black, green, ...)", the frames before the
    //       start seen on each loop; made `|| !current.frame.isNull()` (loops only) -> the same line for both. In
    //       app/library/preview_image_provider.cpp: previewStartOf()'s `!ended &&` dropped and `<` made `<=` ->
    //       "FAIL: P4.480: hovering "black throughout" draws nothing in 8 s".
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

// GOAL: P4-10A, P4.259 -- a scene's detail page (app/qml/WallpaperDetail.qml) lays out the author's page:
//       group headings (a nameless one reading "Settings"), a label with a rule, settings in order; an
//       entry whose condition is false appears as soon as the value it reads is changed (not applied); a
//       click on a heading hides what it owns and a second shows it again; a slider with a `precision`
//       shows that many decimals, trailing zeros kept; author text that decodes to markup is shown as
//       those characters, never as rich text.
// WHY-THIS-SHAPE: the entries are collected afresh on every read, since a rescan rebuilds the Repeater;
//       the markup arrives as entities so it survives labelLines() and reaches QML as "<b>" text -- a
//       fixture whose tags are stripped in C++ could not tell a PlainText Label from a rich one. Values
//       are changed through the library, as the page's own controls do.
// CONTROL: app/qml/WallpaperDetail.qml, T35a 2026-12-10, control_batch (whole entry), each alone, restored:
//       `qsTr("Settings")` made "" -> red, "the page opens as [... | ▾ | Late]"; the note's `visible` made true ->
//       red, "..., note [WallpaperX cannot offer ...]"; shownEntries read from {} -> red, "with Seconds on (taken
//       1) the page reads [▾ Clock <i> | Seconds | --- ...]"; the author's decimals through String(Number(..)) ->
//       red, "... | Size 0.5 | ..."; the heading's onClicked emptied -> red, "closing Clock reads [▾ Clock ...".
void scenePage(QQmlEngine& engine, QQuickWindow& window, const QString& scratchPath) {
    constexpr const char* goals = "P4-10A (the scene settings page)";
    const QString steam = scratchPath + QStringLiteral("/page-steam");
    const char* properties = R"({
        "head":{"order":1,"text":"Clock &lt;i&gt;","type":"group","value":""},
        "show":{"order":2,"text":"Seconds","type":"bool","value":false},
        "size":{"order":3,"text":"Size","type":"slider","value":0.5,"min":0,"max":1,"precision":2,"condition":"show.value"},
        "note":{"order":4,"text":"<hr><b>Note</b> <a href='https://e.invalid/'>site</a><img src='https://e.invalid/a.png'> &lt;img src='http://e.invalid/b.png'&gt;&lt;b&gt;x&lt;/b&gt;","type":"text","value":false},
        "other":{"order":5,"text":"Other","type":"group","value":""},
        "glow":{"order":6,"text":"Glow","type":"bool","value":true},
        "mode":{"order":7,"text":"Mode","type":"combo","value":"a","options":[{"label":"&lt;img src='http://e.invalid/c.png'&gt;A","value":"a"},{"label":"&lt;b&gt;B&lt;/b&gt;","value":"b"}]},
        "‎":{"order":8,"text":"<img src='https://e.invalid/a.png'>","type":"group","value":""},
        "late":{"order":9,"text":"Late","type":"bool","value":true}})";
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
    KScreenClient kscreen(dbusSource(QStringLiteral("io.wallpaperx.test.KScreen.unowned")));
    DaemonClient daemon(QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.Daemon.unowned"));
    PlasmaController plasma(QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.PlasmaShell.unowned"), 2000);
    ApplyController applier(kscreen, library, daemon, plasma, scratchPath + QStringLiteral("/page-screen-settings.json"));
    const auto view = load(engine, window, "WallpaperDetail", library, nullptr, &applier);
    if (!view || !settleEvents(window)) {
        notVerified(goals, "the detail view did not load or was never laid out");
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
    // What each shown entry shows, top to bottom: its visible texts, a rule as "---".
    const auto page = [&] {
        settleEvents(window);
        QStringList out;
        for (QQuickItem* entry : entries()) {
            if (!entry->isVisible()) continue;
            QStringList parts;
            for (QQuickItem* child : allInheriting(entry, "QQuickItem")) {
                if (!child->isVisible()) continue;
                const QVariant text = child->property("text");
                if (child->inherits("QQuickText") && !text.toString().isEmpty()) {
                    parts.append(text.toString());
                    if (child->property("textFormat").toInt() != Qt::PlainText) notPlain.append(text.toString());
                } else if (child->inherits("QQuickRectangle") && child->height() == 1) {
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
                    QTest::mouseClick(&window, Qt::LeftButton, {}, centreOf(heading));
                    return true;
                }
            }
        }
        return false;
    };
    const QString start = page();
    const QString noteOnPage = note();
    const bool shownOn = library.setPropertyValue(QStringLiteral("scene.show"), true);
    const QString withSize = page();
    const QString kStart = QStringLiteral("▾ Clock <i> | Seconds | --- Note site <img src='http://e.invalid/b.png'><b>x</b> | ▾ Other | Glow | Mode | ▾ Settings | Late");
    expect(start == kStart && noteOnPage.isEmpty(), QStringLiteral("P4-10A: the page opens as [%1], note [%2]").arg(start, noteOnPage));
    expect(shownOn && withSize == u"▾ Clock <i> | Seconds | Size 0.50 | --- Note site <img src='http://e.invalid/b.png'><b>x</b> | ▾ Other | Glow | Mode | ▾ Settings | Late",
           QStringLiteral("P4-10A: with Seconds on (taken %1) the page reads [%2]").arg(shownOn).arg(withSize));

    // GOAL: P4.259 -- a drop-down's entries show the author's option labels as plain text, markup
    //       decoded from entities shown as those characters, and the current option bold.
    // WHY-THIS-SHAPE: the popup is opened so its delegates exist; an entry's label is read for its
    //       textFormat as well as its text, since the text alone is the same plain or rich.
    // CONTROL: app/qml/WallpaperDetail.qml, T35a 2026-12-10, control_batch, each alone, restored: the entry
    //       Label's `textFormat: Text.PlainText` deleted -> red, "the drop-down's entries read [<img
    //       src='http://e.invalid/c.png'>A/format 2/bold | <b>B</b>/format 2]"; its `font.bold` deleted -> red,
    //       "[<img src='http://e.invalid/c.png'>A/format 0 | <b>B</b>/format 0]".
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
    expect(clicked && closed == u"▸ Clock <i> | ▾ Other | Glow | Mode | ▾ Settings | Late" && reopened == withSize,
           QStringLiteral("P4-10A: closing Clock reads [%1], opening it again [%2]").arg(closed, reopened));

    // GOAL: P4.260 -- a closed group stays closed across a rescan that changes the same item, and is open
    //       again once another wallpaper has been chosen and this one chosen back.
    // WHY-THIS-SHAPE: the rescan changes the item's title and waits for the chosen wallpaper to carry it,
    //       so the page has provably been handed a new wallpaper; a rescan of identical files might
    //       change nothing the page sees. A wait that never sees the title fails rather than passing.
    // CONTROL: app/qml/WallpaperDetail.qml, T35a 2026-12-10, control_batch, each alone, restored:
    //       `onGroupsKeyChanged` made `onChosenChanged` -> red, "P4.260: after a rescan (seen 1) the closed page
    //       reads [▾ Clock <i> | Seconds | ...]"; the reset line deleted -> red, "another wallpaper reads [▸ Solo],
    //       and this one chosen back [▸ Clock <i> | ...]".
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
    expect(rescanned && closedAgain == u"▸ Clock <i> | ▾ Other | Glow | Mode | ▾ Settings | Late" && afterRescan == closedAgain,
           QStringLiteral("P4.260: after a rescan (seen %1) the closed page reads [%2], was [%3]").arg(rescanned).arg(afterRescan, closedAgain));
    expect(away && back && soloPage == u"▾ Solo | One" && afterReturn.startsWith(u"▾ Clock <i> | Seconds"),
           QStringLiteral("P4.260: another wallpaper reads [%1], and this one chosen back [%2]").arg(soloPage, afterReturn));

    // GOAL: P4.261 -- with no setting entry on its page, a scene that declares no setting says it has
    //       none of its own, one whose declared settings are all left out says they cannot be offered.
    // CONTROL: app/qml/WallpaperDetail.qml, T35a 2026-12-10, control_batch, restored: `declaresSettings ?`
    //       negated -> red, "a scene of labels notes [WallpaperX cannot offer ...], one with its settings left out
    //       [This wallpaper has no settings of its own.]".
    const bool words = library.select(other("7003"));
    const QString wordsNote = note();
    const bool empty = library.select(other("7004"));
    const QString emptyNote = note();
    expect(words && wordsNote == u"This wallpaper has no settings of its own." && empty && emptyNote == u"WallpaperX cannot offer this wallpaper's settings.",
           QStringLiteral("P4.261: a scene of labels notes [%1], one with its settings left out [%2]").arg(wordsNote, emptyNote));
    library.select(item);
    library.resetPropertyValues();

    // GOAL: P4.259 -- no author text on the page (heading, label line) is drawn as anything but plain text.
    // CONTROL: app/qml/WallpaperDetail.qml, T35a 2026-12-10, control_batch, each alone, restored: the label line's
    //       `textFormat: Text.PlainText` deleted -> red, "author text drawn other than as plain text: [Note site
    //       <img src='http://e.invalid/b.png'><b>x</b> | ...]"; the heading's deleted -> red, "[▾ Clock <i> | ▾ Other
    //       | ▾ Settings | ...]".
    expect(notPlain.isEmpty(), QStringLiteral("P4.259: author text drawn other than as plain text: [%1]").arg(notPlain.join(u" | ")));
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
    // A video with sound, so the detail view offers its sound controls (S15.473), and a float other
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
    // WallpaperDetail requires an ApplyController. Its clients name services nobody owns on this
    // bus and are never asked, so no monitor is selected and Apply stays blocked.
    KScreenClient kscreen(dbusSource(QStringLiteral("io.wallpaperx.test.KScreen.unowned")));
    DaemonClient daemon(QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.Daemon.unowned"));
    PlasmaController plasma(QDBusConnection::sessionBus(), QStringLiteral("io.wallpaperx.test.PlasmaShell.unowned"), 2000);
    auto applier = std::make_unique<ApplyController>(kscreen, *library, daemon, plasma,
                                                     scratch.path() + QStringLiteral("/screen-settings.json"));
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
            grid(engine, window, *library, *importer, ocean);
            detail(engine, window, *library, *applier, ocean);
            busyGrid(engine, window, scratch.path());
            importerViews(engine, window, scratch.path());
            positionControls(engine, window, scratch.path());
            sourceProblemsBanner(engine, window, scratch.path());
            animatedPreviews(engine, window, scratch.path());
            blackLedPreviews(scratch.path());
            scenePage(engine, window, scratch.path());
        }
    }
    applier.reset();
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
