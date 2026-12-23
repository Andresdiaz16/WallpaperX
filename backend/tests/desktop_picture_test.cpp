// SPDX-License-Identifier: GPL-3.0-or-later

// The picture Plasma's settings page takes of the desktop (kde/desktop_picture.*, goals S15.1510 to S15.1514), through the
// assembled package's DesktopPicture.qml and the plugin in it. The desktop's item and the page are in two QML engines and two
// windows, as in Plasma's own dialog, each window drawn by a thread of its own, on the processor.
//
// Each scenario is a process of its own, so that a crash is that scenario's failure and the others still run.

#include "tests/client/scratch_dir.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <QEventLoop>
#include <QGuiApplication>
#include <QImage>
#include <QObject>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRenderNode>
#include <QScreen>
#include <QThread>
#include <QTimer>
#include <QUrl>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <regex>
#include <semaphore>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

// Qt's own places for a debugger to follow every QObject (its private qhooks_p.h): [0] the version, [3] and [4] the calls at
// the making and the end of one.
QT_BEGIN_NAMESPACE
extern quintptr Q_CORE_EXPORT qtHookData[];
QT_END_NAMESPACE

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
namespace fs = std::filesystem;
using Steady = std::chrono::steady_clock;

namespace {

void check(bool ok, const std::string& what) { wallpaperx::testing::check(ok, what.c_str()); }

// ---- what is alive -----------------------------------------------------------------------------------------------

namespace alive {
std::mutex g_mutex;
std::set<QObject*>& all() {
    static auto* const objects = new std::set<QObject*>;  // outlives every static QObject
    return *objects;
}
void added(QObject* object) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    all().insert(object);
}
void removed(QObject* object) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    all().erase(object);
}
int of(const char* type) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    int n = 0;
    for (const QObject* object : all()) n += object->inherits(type) ? 1 : 0;
    return n;
}
// A picture asked for or taken, and what the window draws one into.
int pictures() { return of("QQuickItemGrabResult"); }
int layers() { return of("QSGLayer"); }
}  // namespace alive

// ---- holding the render thread in the middle of a picture --------------------------------------------------------

// When something happens to a picture: it waits for the window's next frame; that frame has taken it on, and it is drawn after
// it; it is being drawn. From Begun on the render thread has a part in it.
enum class Moment { Waiting, Begun, Drawing };

struct Gate {
    // The moment to hold the render thread at, once; Waiting for none.
    std::atomic<Moment> armed{Moment::Waiting};
    std::binary_semaphore reached{0};
    std::binary_semaphore go{0};
    std::atomic<bool> onGuiThread{false};
    void at(Moment moment) {
        if (Moment expected = moment; !armed.compare_exchange_strong(expected, Moment::Waiting)) return;
        onGuiThread = QThread::currentThread() == QCoreApplication::instance()->thread();
        reached.release();
        if (!onGuiThread) (void)go.try_acquire_for(10s);
    }
} g_gate;

// Between a window's own frame being drawn and its next: where Qt draws the pictures taken of it.
thread_local bool t_afterFrame = false;

// In the desktop's item, so drawn with every picture of it.
class GateNode : public QSGRenderNode {
public:
    explicit GateNode(QRectF rect) : m_rect(rect) {}
    void render(const RenderState*) override {
        if (t_afterFrame) g_gate.at(Moment::Drawing);
    }
    RenderingFlags flags() const override { return BoundedRectRendering; }
    QRectF rect() const override { return m_rect; }

private:
    const QRectF m_rect;
};

class GateItem : public QQuickItem {
public:
    explicit GateItem(QQuickItem* parent) : QQuickItem(parent) {
        setFlag(ItemHasContents);
        setSize(parent->size());
    }

protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override { return old != nullptr ? old : new GateNode(boundingRect()); }
};

// ---- the two engines ---------------------------------------------------------------------------------------------

void pump(int ms) {
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}
bool pumpUntil(const std::function<bool()>& done, int ms = 5000) {
    for (const auto end = Steady::now() + std::chrono::milliseconds(ms); !done(); pump(5)) {
        if (Steady::now() > end) return false;
    }
    return true;
}

constexpr int kWidth = 240, kHeight = 160;
constexpr int kAskedWidth = 120, kAskedHeight = 80;

struct Window : QQuickWindow {
    std::atomic<int> frames{0};
    // The most pictures seen being drawn from it at the end of a frame.
    std::atomic<int> layersSeen{0};
    explicit Window(const char* screenName) {
        for (QScreen* screen : QGuiApplication::screens()) {
            if (screen->name() == QLatin1String(screenName)) setScreen(screen);
        }
        setGeometry(QRect(screen()->geometry().topLeft(), QSize(400, 300)));
        // Connected before any picture is asked for, so called before Qt's own part in one.
        connect(this, &QQuickWindow::beforeSynchronizing, this, [] { t_afterFrame = false; }, Qt::DirectConnection);
        connect(this, &QQuickWindow::beforeRendering, this,
                [] {
                    if (alive::layers() > 0) g_gate.at(Moment::Begun);
                },
                Qt::DirectConnection);
        connect(this, &QQuickWindow::afterRendering, this,
                [this] {
                    t_afterFrame = true;
                    layersSeen = std::max(layersSeen.load(), alive::layers());
                    ++frames;
                },
                Qt::DirectConnection);
        show();
    }
    // Draws one frame more, begun after this call.
    bool drawAnother() {
        const int before = frames;
        update();
        return pumpUntil([&] { return frames > before; });
    }
};

// As config.qml uses it: a child of the page made by the page's own engine, its picture in an Image of the page.
constexpr const char* kPage = R"(
import QtQuick
Item {
    id: root
    width: 300
    height: 200
    property int told: 0
    property var picture: null
    property url camera
    property string broken: ""
    function take(item, width, height) {
        const camera = Qt.createComponent(root.camera);
        if (camera.status !== Component.Ready) {
            root.broken = "not ready: " + camera.errorString();
            return false;
        }
        const picture = camera.createObject(root);
        picture.ended.connect(function () { root.told += 1; });
        root.picture = picture;
        return picture.take(item, Qt.size(width, height));
    }
    function takeAgain(item) { return root.picture.take(item, Qt.size(20, 20)); }
    function url() { return root.picture === null ? "" : root.picture.url.toString(); }
    function drop() {
        root.picture?.destroy();
        root.picture = null;
    }
    Image {
        objectName: "shown"
        anchors.fill: parent
        source: root.picture === null ? "" : root.picture.url
    }
})";

constexpr const char* kDesktop = R"(
import QtQuick
Item {
    width: 240
    height: 160
    Rectangle { width: 120; height: 160; color: "#ff0000" }
    Rectangle { x: 120; width: 120; height: 160; color: "#0000ff" }
})";

template <class T>
std::unique_ptr<T> made(QQmlEngine& engine, const char* qml) {
    QQmlComponent component(&engine);
    component.setData(qml, QUrl(QStringLiteral("file:///wpx-test/made.qml")));
    std::unique_ptr<QObject> object(component.create());
    T* const right = qobject_cast<T*>(object.get());
    if (right == nullptr) throw std::runtime_error("the test's own QML did not load: " + component.errorString().toStdString());
    (void)object.release();
    return std::unique_ptr<T>(right);
}

struct Both {
    explicit Both(const char* deskScreen = "DESK")
        : desk(std::make_unique<Window>(deskScreen)),
          pageWindow(std::make_unique<Window>("PAGE")),
          deskEngine(std::make_unique<QQmlEngine>()),
          pageEngine(std::make_unique<QQmlEngine>()),
          item(made<QQuickItem>(*deskEngine, kDesktop)),
          page(made<QQuickItem>(*pageEngine, kPage)) {
        new GateItem(item.get());
        item->setParentItem(desk->contentItem());
        page->setProperty("camera", QUrl::fromLocalFile(QStringLiteral(WALLPAPERX_PACKAGE_BUILD_DIR "/contents/ui/DesktopPicture.qml")));
        page->setParentItem(pageWindow->contentItem());
        if (!pumpUntil([&] { return desk->frames > 0 && pageWindow->frames > 0; })) throw std::runtime_error("the two windows drew nothing");
    }
    bool take(QQuickItem* of, const char* method = "take") {
        QVariant answer;
        const QVariant what = QVariant::fromValue<QObject*>(of);
        const bool called = std::strcmp(method, "take") == 0
                                ? QMetaObject::invokeMethod(page.get(), "take", Q_RETURN_ARG(QVariant, answer), Q_ARG(QVariant, what),
                                                            Q_ARG(QVariant, kAskedWidth), Q_ARG(QVariant, kAskedHeight))
                                : QMetaObject::invokeMethod(page.get(), method, Q_RETURN_ARG(QVariant, answer), Q_ARG(QVariant, what));
        if (!called) throw std::runtime_error(std::string("the page has no ") + method);
        const std::string broken = page->property("broken").toString().toStdString();
        if (!broken.empty()) {
            check(false, "the package's DesktopPicture.qml loads (" + broken + ")");
            throw std::runtime_error("no picture could be asked for");
        }
        return answer.toBool();
    }
    std::string url() const {
        QVariant answer;
        QMetaObject::invokeMethod(page.get(), "url", Q_RETURN_ARG(QVariant, answer));
        return answer.toString().toStdString();
    }
    int told() const { return page->property("told").toInt(); }
    void drop() { QMetaObject::invokeMethod(page.get(), "drop"); }

    // The size in pixels of what the page's Image holds.
    QSize shownSize() const {
        const QQuickItem* const image = page->findChild<QQuickItem*>(QStringLiteral("shown"));
        return QSize(int(image->implicitWidth()), int(image->implicitHeight()));
    }
    // The page as drawn has the desktop's red on the left and its blue on the right.
    bool shownRight() {
        return pumpUntil([&] {
            const QImage seen = pageWindow->grabWindow();
            return seen.pixelColor(100, 100) == QColor(255, 0, 0) && seen.pixelColor(200, 100) == QColor(0, 0, 255);
        }, 3000);
    }

    // The page last, so that it is what is left when the desktop goes.
    std::unique_ptr<Window> desk, pageWindow;
    std::unique_ptr<QQmlEngine> deskEngine, pageEngine;
    std::unique_ptr<QQuickItem> item, page;
};

// Asks for a picture, and goes on once it is at `moment`, where the render thread is held until the end of this.
struct Asked {
    const bool holds;
    std::jthread soon;
    Asked(Both& both, Moment moment) : holds(moment != Moment::Waiting) {
        g_gate.armed = moment;
        if (!both.take(both.item.get())) {
            check(false, "a picture of the desktop's item is begun");
            throw std::runtime_error("no picture was begun");
        }
        if (!holds) return;
        if (!pumpUntil([] { return g_gate.reached.try_acquire(); })) throw std::runtime_error("the render thread never came to that moment");
        if (g_gate.onGuiThread) throw std::runtime_error("the windows are not drawn by a thread of their own");
    }
    // Lets it on a moment after what follows has begun: ending a window, or its next frame, waits for that thread.
    void letOnSoon() {
        if (!holds) return;
        soon = std::jthread([] {
            std::this_thread::sleep_for(100ms);
            g_gate.go.release();
        });
    }
    // As Plasma does meanwhile, events are handled first: Qt ends a picture let go of in one of them.
    ~Asked() {
        if (!holds || soon.joinable()) return;
        pump(20);
        g_gate.go.release();
    }
};

void nothingLeft(const std::string& what) {
    const bool gone = pumpUntil([] { return alive::pictures() == 0 && alive::layers() == 0; }, 3000);
    check(gone, std::format("{}: no picture is left alive ({} left, {} half drawn)", what, alive::pictures(), alive::layers()));
}

// ---- the scenarios -----------------------------------------------------------------------------------------------

// GOAL: S15.1510 -- the page gets the picture of the desktop's item, as that looks, in the size it asked for, though the two
//       are in different QML engines; on a desktop of scale 2 with twice as many pixels each way.
// WHY-THIS-SHAPE: read off the page as drawn, and the size off its Image: an address alone may lead to nothing. The size asked
//       for is half the item's, so a picture at the item's own size is seen.
// CONTROL: control_batch.sh 2026-12-23, each alone, restored green, backend/kde/desktop_picture.cpp take(): the size not handed
//       on (a_size) -> "it has the size asked for, 120x80 ..."; divided by the window's scale (a_scale) -> "... 240x160 ..." at
//       scale 2; `ready` not listened to (a_told) -> "the picture arrives (0 times told ..." and "the page shows the desktop as
//       it looks".
void arrives(int scale) {
    Both both(scale == 2 ? "DESK2" : "DESK");
    if (both.desk->effectiveDevicePixelRatio() != scale) throw std::runtime_error("the desktop's window has not that scale");
    const Asked asked(both, Moment::Waiting);
    const bool told = pumpUntil([&] { return both.told() > 0; });
    check(told && both.told() == 1 && !both.url().empty(), std::format("the picture arrives ({} times told, address \"{}\")", both.told(), both.url()));
    const QSize want(kAskedWidth * scale, kAskedHeight * scale);
    pumpUntil([&] { return both.shownSize() == want; }, 2000);
    check(both.shownSize() == want, std::format("it has the size asked for, {}x{} ({}x{})", want.width(), want.height(), both.shownSize().width(), both.shownSize().height()));
    check(both.shownRight(), "the page shows the desktop as it looks");
    check(alive::pictures() == 1, std::format("one picture is held ({})", alive::pictures()));
    both.drop();
    nothingLeft("dropped by the page");
}

// GOAL: S15.1511 -- a picture that cannot be taken is refused at once, with no address and no word later; and one object takes
//       one picture: asked again, waiting or done, it refuses and keeps the first.
// WHY-THIS-SHAPE: the page does its part of a refusal as take() returns; a word later as well would count one try twice.
// CONTROL: control_batch.sh 2026-12-23, each alone, restored green, backend/kde/desktop_picture.cpp take(): true without a
//       result (f_said) -> "a picture from a hidden window is refused at once"; ended() queued with the refusal (f_later) -> "a
//       picture of an item in no window ..."; the stage not looked at (f_again) -> "a second picture is refused after the
//       first".
void refused() {
    Both both;
    const auto no = [&](QQuickItem* of, const std::string& what) {
        const bool begun = both.take(of);
        pump(100);
        check(!begun && both.told() == 0 && both.url().empty(),
              std::format("{} is refused at once ({}, {} times told, address \"{}\")", what, begun ? "begun" : "refused", both.told(), both.url()));
        both.drop();
    };
    no(nullptr, "a picture of nothing");
    both.item->setParentItem(nullptr);
    no(both.item.get(), "a picture of an item in no window");
    both.item->setParentItem(both.desk->contentItem());
    both.desk->hide();
    pump(50);
    no(both.item.get(), "a picture from a hidden window");
    both.desk->show();
    if (!both.desk->drawAnother()) throw std::runtime_error("the desktop's window did not come back");

    const Asked asked(both, Moment::Waiting);
    check(!both.take(both.item.get(), "takeAgain"), "a second picture is refused while the first waits");
    pumpUntil([&] { return both.told() > 0; });
    const std::string first = both.url();
    check(!both.take(both.item.get(), "takeAgain"), "a second picture is refused after the first");
    pump(100);
    check(both.told() == 1 && !first.empty() && both.url() == first && both.shownSize() == QSize(kAskedWidth, kAskedHeight),
          std::format("the first picture stays ({} times told, \"{}\" then \"{}\")", both.told(), first, both.url()));
}

// GOAL: S15.1512 -- what the picture needs goes away while it waits for the desktop's next frame, once that frame has taken it
//       on, and while it is being drawn: the page, its engine, the item, its window, the desktop's engine, or the page and the
//       window together. Plasma goes on, no picture stays in memory once the page is done with it, and a page that is still
//       there is told.
// WHY-THIS-SHAPE: the render thread is held at the moment meant, in the frame that has the picture or, by an item of this test
//       in it, inside the picture's own drawing, so the end always falls there; by timing alone it would mostly fall before or
//       after. It is let on once events have been handled, in one of which Qt ends a picture let go of; for a window, whose end
//       waits for it, 100 ms after that began. Memory let go of is overwritten (main()), or its use after that goes unseen.
//       Pictures are counted by Qt's own list of its objects: one left alive shows nowhere else.
// CONTROL: control_batch.sh 2026-12-23, each with one scenario, restored green, backend/kde/desktop_picture.cpp:
//       ~DesktopPicture() letting go of one that a frame has taken on (g_finish*) -> "no picture is left alive (0 left, 1 half
//       drawn)", the page, its engine, and page and window gone, begun; UnfinishedPicture never deleted (g_never) -> "... (1
//       left, 0 half drawn)", page gone, being drawn; one that only waits kept for good (g_leak*) -> the same, the page and its
//       engine gone, waiting. callOff() telling nobody (g_silent_*) -> "the page is told, once (0 times)", the item, window and
//       engine gone, waiting; neither `ready` nor the window's end listened to (g_ready_*) -> the same, those three gone, begun
//       and being drawn. The window's end alone left out stayed green, window gone, being drawn: the frame is finished first.
enum class Goes { Page, PageEngine, Item, Window, DesktopEngine, PageAndWindow };
void gone(Goes what, Moment moment) {
    Both both;
    {
        Asked asked(both, moment);
        if (alive::pictures() != 1) throw std::runtime_error("the picture asked for is not among Qt's objects");
        switch (what) {
        case Goes::Page: both.page.reset(); break;
        case Goes::PageEngine: both.pageEngine.reset(), both.page.reset(); break;
        case Goes::Item: asked.letOnSoon(), both.item.reset(); break;
        case Goes::Window: asked.letOnSoon(), both.desk.reset(), both.item.reset(); break;
        case Goes::DesktopEngine: asked.letOnSoon(), both.deskEngine.reset(), both.item.reset(), both.desk.reset(); break;
        case Goes::PageAndWindow: asked.letOnSoon(), both.page.reset(), both.desk.reset(); break;
        }
    }
    if (both.desk && !both.desk->drawAnother()) check(false, "the desktop's window still draws");
    if (both.page) {
        pumpUntil([&] { return both.told() > 0; }, 3000);
        check(both.told() == 1, std::format("the page is told, once ({} times)", both.told()));
        both.drop();
    }
    nothingLeft("afterwards");
}

// GOAL: S15.1513 -- the item is moved to another window while its picture waits: the old window draws no picture of it, and the
//       page is told, without a picture, after the move and not inside it. Moved while it is being drawn, it is finished and
//       shown.
// WHY-THIS-SHAPE: what the old window draws is looked for at the end of each of its frames, where it would be half done, not in
//       what arrives: a picture drawn there and thrown away is the fault too. Whether the page was told inside the move is read
//       as the move returns, before any event.
// CONTROL: control_batch.sh 2026-12-23, each alone, restored green, backend/kde/desktop_picture.cpp: windowChanged not listened
//       to (m_drawn) -> "the old window draws no picture of what has left it"; ended() emitted in callOff() itself (m_inside)
//       -> "the page is not told inside the move"; callOff() also of one a frame has taken on (m_abandon*) -> "a picture being
//       drawn at the move is finished and shown".
// COVERAGE-ASSERT: the old window has to draw another frame after the move, or the scenario stops there.
void moved(Moment moment) {
    Both both;
    Window other("DESK");
    if (!pumpUntil([&] { return other.frames > 0; })) throw std::runtime_error("the other window drew nothing");
    int inside = 0;
    {
        Asked asked(both, moment);
        asked.letOnSoon();
        both.item->setParentItem(other.contentItem());
        inside = both.told();
    }
    if (moment == Moment::Waiting) {
        check(inside == 0, "the page is not told inside the move");
        if (!both.desk->drawAnother()) throw std::runtime_error("the old window drew no more");
        pumpUntil([&] { return both.told() > 0; }, 3000);
        check(both.desk->layersSeen == 0, "the old window draws no picture of what has left it");
        check(both.told() == 1 && both.url().empty(), std::format("the page is told that there is none ({} times, address \"{}\")", both.told(), both.url()));
        both.drop();
        check(both.take(both.item.get()), "a picture from the new window is begun");
        pumpUntil([&] { return both.told() > 1; }, 3000);
    } else {
        pumpUntil([&] { return both.told() > 0; }, 3000);
        check(both.told() == 1, std::format("the page is told once ({} times)", both.told()));
    }
    check(!both.url().empty() && both.shownRight(), moment == Moment::Waiting ? "the new window's picture is shown" : "a picture being drawn at the move is finished and shown");
    both.drop();
    nothingLeft("dropped by the page");
}

struct Scenario {
    const char* name;
    std::function<void()> run;
};
const std::vector<Scenario>& scenarios() {
    static const std::vector<Scenario> all{
        {"arrives", [] { arrives(1); }},
        {"arrives at scale 2", [] { arrives(2); }},
        {"refused", [] { refused(); }},
        {"page gone, waiting", [] { gone(Goes::Page, Moment::Waiting); }},
        {"page gone, begun", [] { gone(Goes::Page, Moment::Begun); }},
        {"page gone, being drawn", [] { gone(Goes::Page, Moment::Drawing); }},
        {"page engine gone, waiting", [] { gone(Goes::PageEngine, Moment::Waiting); }},
        {"page engine gone, begun", [] { gone(Goes::PageEngine, Moment::Begun); }},
        {"page engine gone, being drawn", [] { gone(Goes::PageEngine, Moment::Drawing); }},
        {"item gone, waiting", [] { gone(Goes::Item, Moment::Waiting); }},
        {"item gone, begun", [] { gone(Goes::Item, Moment::Begun); }},
        {"item gone, being drawn", [] { gone(Goes::Item, Moment::Drawing); }},
        {"window gone, waiting", [] { gone(Goes::Window, Moment::Waiting); }},
        {"window gone, begun", [] { gone(Goes::Window, Moment::Begun); }},
        {"window gone, being drawn", [] { gone(Goes::Window, Moment::Drawing); }},
        {"desktop engine gone, waiting", [] { gone(Goes::DesktopEngine, Moment::Waiting); }},
        {"desktop engine gone, begun", [] { gone(Goes::DesktopEngine, Moment::Begun); }},
        {"desktop engine gone, being drawn", [] { gone(Goes::DesktopEngine, Moment::Drawing); }},
        {"page and window gone, waiting", [] { gone(Goes::PageAndWindow, Moment::Waiting); }},
        {"page and window gone, begun", [] { gone(Goes::PageAndWindow, Moment::Begun); }},
        {"page and window gone, being drawn", [] { gone(Goes::PageAndWindow, Moment::Drawing); }},
        {"moved, waiting", [] { moved(Moment::Waiting); }},
        {"moved, begun", [] { moved(Moment::Begun); }},
        {"moved, being drawn", [] { moved(Moment::Drawing); }},
    };
    return all;
}

// Exit codes of a scenario's process.
constexpr int kRed = 1, kHarness = 2;

int runScenario(int argc, char** argv, const char* name) {
    if (qtHookData[0] < 1) {
        std::printf("harness: this Qt does not say which objects are alive\n");
        return kHarness;
    }
    qtHookData[3] = reinterpret_cast<quintptr>(&alive::added);
    qtHookData[4] = reinterpret_cast<quintptr>(&alive::removed);
    int status = kHarness;
    {
        QGuiApplication app(argc, argv);
        for (const Scenario& scenario : scenarios()) {
            if (std::strcmp(scenario.name, name) != 0) continue;
            try {
                scenario.run();
                status = 0;
            } catch (const std::exception& e) {
                std::printf("harness: %s: %s\n", name, e.what());
            }
        }
    }
    return g_failures > 0 ? kRed : status;
}

void inItsOwnProcess(const char* name) {
    std::string program = "/proc/self/exe", flag = "--scenario", which = name;
    char* const argv[] = {program.data(), flag.data(), which.data(), nullptr};
    std::fflush(stdout);
    pid_t child = -1;
    if (::posix_spawn(&child, program.c_str(), nullptr, nullptr, argv, environ) != 0) return harnessFailure(std::string("could not start ") + name);
    int status = 0;
    const auto end = Steady::now() + 30s;
    pid_t ended = 0;
    while ((ended = ::waitpid(child, &status, WNOHANG)) == 0 && Steady::now() < end) std::this_thread::sleep_for(10ms);
    if (ended == 0) {
        ::kill(child, SIGKILL);
        ::waitpid(child, &status, 0);
        return check(false, std::string(name) + ": did not end within 30 s");
    }
    if (WIFSIGNALED(status)) return check(false, std::format("{}: crashed ({})", name, ::strsignal(WTERMSIG(status))));
    if (WEXITSTATUS(status) == kHarness) return harnessFailure(std::string("the scenario \"") + name + "\" could not be staged, see above");
    check(WEXITSTATUS(status) == 0, std::string(name) + ": see above");
}

// GOAL: S15.1514 -- the package holds every QML file its own files load by name, DesktopPicture.qml included.
// WHY-THIS-SHAPE: the names are read from the package's files, not listed here, so a file added later is asked about too. This
//       is the assembled package, which the app installs whole.
// CONTROL: control_batch.sh 2026-12-23, restored green: backend/packaging/assemble_package.cmake leaving the file out (k_lost)
//       -> "the package holds DesktopPicture.qml, which it loads".
// COVERAGE-ASSERT: at least the four names loaded today have to be found.
void packageFiles() {
    const fs::path ui = fs::path(WALLPAPERX_PACKAGE_BUILD_DIR) / "contents/ui";
    std::set<std::string> named;
    const std::regex quoted("\"([A-Za-z0-9_/]+\\.qml)\"");
    for (const auto& entry : fs::directory_iterator(ui)) {
        if (entry.path().extension() != ".qml") continue;
        std::ifstream in(entry.path());
        for (std::string line; std::getline(in, line);) {
            line = line.substr(0, line.find("//"));
            for (std::sregex_iterator it(line.begin(), line.end(), quoted), last; it != last; ++it) named.insert((*it)[1]);
        }
    }
    if (named.size() < 4 || !named.contains("DesktopPicture.qml")) {
        return harnessFailure(std::format("only {} files were found to be loaded by name", named.size()));
    }
    for (const std::string& name : named) check(fs::is_regular_file(ui / name), "the package holds " + name + ", which it loads");
}

}  // namespace

int main(int argc, char** argv) {
    g_testName = "desktop_picture_test";
    if (argc == 3 && std::strcmp(argv[1], "--scenario") == 0) return runScenario(argc, argv, argv[2]);

    const ScratchDir scratch("deskpicture");
    const fs::path monitors = scratch.path() / "monitors.json";
    std::ofstream(monitors) << R"({"screens": [
        {"name": "PAGE", "x": 0, "y": 0, "width": 800, "height": 600, "logicalDpi": 96, "logicalBaseDpi": 96},
        {"name": "DESK", "x": 800, "y": 0, "width": 800, "height": 600, "logicalDpi": 96, "logicalBaseDpi": 96},
        {"name": "DESK2", "x": 1600, "y": 0, "width": 800, "height": 600, "logicalDpi": 96, "logicalBaseDpi": 96}]})";
    if (!scratch.ok() || !fs::is_regular_file(monitors)) {
        harnessFailure("no scratch directory could be made; no scenario was run");
    } else {
        ::setenv("QT_QPA_PLATFORM", ("offscreen:configfile=" + monitors.string()).c_str(), 1);
        ::setenv("QT_SCREEN_SCALE_FACTORS", "PAGE=1;DESK=1;DESK2=2", 1);
        ::setenv("QT_QUICK_BACKEND", "software", 1);
        ::setenv("QSG_RENDER_LOOP", "threaded", 1);
        // What is let go of is overwritten at once: one used after its end is a crash, and not the luck of what still lies there.
        ::setenv("GLIBC_TUNABLES", "glibc.malloc.perturb=165:glibc.malloc.tcache_count=0", 1);
        if (phaseSelected("package files")) guardedPhase("package files", [] { packageFiles(); });
        for (const Scenario& scenario : scenarios()) {
            if (phaseSelected(scenario.name)) inItsOwnProcess(scenario.name);
        }
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in desktop_picture_test's own staging or the host, not in the plugin")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
