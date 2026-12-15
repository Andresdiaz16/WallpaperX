// SPDX-License-Identifier: GPL-2.0-or-later

// Getting scenes ready in the background (goals P4.445 to P4.448): ScenePreparer in process, each phase over
// folders of its own. Every step of its work ends in a rename (the record of what is worked on, each picture, the
// finished folder, a removal), so this program answers rename() itself: it keeps the order they came in, and can
// hold the preparer at one, or fail one. That order, not a wait, is what shows something was not done.

#include "daemon/record_file.h"
#include "daemon/scene_preparer.h"
#include "daemon/scene_wallpaper.h"
#include "daemon/we_render/scene_renderer.h"
#include "tests/client/scratch_dir.h"
#include "tests/glow_assets.h"
#include "tests/scene_rig.h"
#include "tests/started_compiler.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace wallpaperx;
using namespace wallpaperx::testing;
namespace fs = std::filesystem;

namespace {

enum class Answer { Pass, Hold, Fail };

struct Move {
    fs::path from, to;
    // What the record of the item worked on names.
    std::string text;
    bool failed = false;
};

std::mutex g_mutex;
std::condition_variable g_changed;
std::vector<Move> g_moves;                                              // under g_mutex, in order
std::function<Answer(const fs::path& from, const fs::path& to)> g_rule;  // under g_mutex
bool g_held = false, g_released = false;                                // under g_mutex
// Set in a child to be killed: it tells the parent here that it is held, and stays so.
std::atomic<int>* g_doomed = nullptr;
// Whether the next rename a holdOnce() rule matches is held; set again for each.
std::atomic<bool> g_holdNext{true};

std::string readAll(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

}  // namespace

extern "C" int rename(const char* from, const char* to) noexcept {
    static const auto real = reinterpret_cast<int (*)(const char*, const char*)>(::dlsym(RTLD_NEXT, "rename"));
    std::unique_lock lock(g_mutex);
    Move move{from, to, {}, false};
    if (move.to.filename() == "working") move.text = readAll(from);
    const Answer answer = g_rule ? g_rule(move.from, move.to) : Answer::Pass;
    if (answer == Answer::Hold) {
        if (g_doomed != nullptr) {
            g_doomed->store(1);
            for (;;) ::pause();
        }
        g_held = true;
        g_changed.notify_all();
        if (!g_changed.wait_for(lock, 60s, [] { return g_released; })) harnessFailure("a held rename was never let go");
        g_held = g_released = false;
    }
    int result = -1;
    int error = EACCES;
    if (answer != Answer::Fail) {
        result = real(from, to);
        error = errno;
    }
    move.failed = result != 0;
    g_moves.push_back(std::move(move));
    g_changed.notify_all();
    errno = error;
    return result;
}

namespace {

void rule(std::function<Answer(const fs::path&, const fs::path&)> next) {
    std::lock_guard lock(g_mutex);
    g_rule = std::move(next);
}
std::size_t mark() {
    std::lock_guard lock(g_mutex);
    return g_moves.size();
}
std::vector<Move> since(std::size_t from) {
    std::lock_guard lock(g_mutex);
    return {g_moves.begin() + std::ptrdiff_t(from), g_moves.end()};
}
// Waits for a rename to `to` at or after `from`; nothing, as a failure saying `what`, when none comes.
std::optional<std::size_t> await(const fs::path& to, const std::string& what, std::size_t from = 0) {
    std::unique_lock lock(g_mutex);
    std::size_t found = 0;
    const bool came = g_changed.wait_for(lock, 30s, [&] {
        for (found = from; found < g_moves.size(); ++found) {
            if (g_moves[found].to == to) return true;
        }
        return false;
    });
    if (!came) return check(false, (what + " (it never came in 30 s)").c_str()), std::nullopt;
    return found;
}
bool awaitHeld(const std::string& what) {
    std::unique_lock lock(g_mutex);
    const bool held = g_changed.wait_for(lock, 30s, [] { return g_held && !g_released; });
    if (!held) check(false, (what + " (the preparer never got there in 30 s)").c_str());
    return held;
}
void letGo() {
    std::lock_guard lock(g_mutex);
    g_released = true;
    g_changed.notify_all();
}

// A preparer over `pictures`. The renames seen when copiesChanged was called are kept.
class Run {
public:
    explicit Run(const fs::path& pictures, const fs::path& shaderCache = {}, const fs::path& compiler = {})
        : preparer(ScenePreparer::Config{pictures, compiler, shaderCache, [this] {
              const std::size_t at = mark();
              std::lock_guard lock(g_mutex);
              m_told.push_back(at);
              g_changed.notify_all();
          }}) {}

    Run& begin(bool held = false) {
        preparer.start();
        preparer.hold(held);
        return *this;
    }
    std::size_t told() {
        std::lock_guard lock(g_mutex);
        return m_told.size();
    }
    // Waits until a clean that moved something at or after rename `from` is over: it tells so last.
    bool awaitCleaned(std::size_t from) {
        std::unique_lock lock(g_mutex);
        const bool came = g_changed.wait_for(lock, 30s, [&] { return std::ranges::any_of(m_told, [&](std::size_t at) { return at > from; }); });
        if (!came) check(false, "copiesChanged is called once a removal is settled");
        return came;
    }

private:
    std::vector<std::size_t> m_told;  // under g_mutex

public:
    ScenePreparer preparer;  // last: its thread uses the above
};

// A Steam library of small items and where each phase keeps its pictures.
struct Desk {
    explicit Desk(const fs::path& root) : root(root), library(root / "library") {
        ok = library.addAsset("shaders/unused.frag", we_item::kPlain);
    }
    // An item of `pictures` one-pixel pictures and one layer drawn from them, its shader its own.
    std::string item(const std::string& id, int pictures = 1) {
        we_item::Files files = {{"shaders/s" + id + ".vert", we_item::kVertex},
                                {"shaders/s" + id + ".frag", std::string(we_item::kPlain) + "// " + id + "\n"}};
        for (int i = 0; i < pictures; ++i) {
            files.emplace_back(std::format("materials/p{}.tex", i), we_item::texture({std::uint8_t(40 * i), 100, 200, 255}));
        }
        we_item::addLayerKind(files, "layer", "\"shader\": \"s" + id + "\", \"blending\": \"normal\"" + (pictures > 0 ? ", \"textures\": [\"p0\"]" : ""));
        ok = ok && library.addItem(id, R"({"type": "scene", "file": "scene.json", "title": "Item"})", files,
                                   we_item::sceneJson(R"({"id": 1, "image": "models/layer.json", "origin": "50 25 0", "size": "100 50"})"));
        return library.item(id).string();
    }
    // The name each item has in a pictures folder, as a preparer over a folder of its own records it: in that
    // folder a name is the same for the same package.
    std::map<std::string, std::string> names(const std::vector<std::string>& items) {
        const fs::path probe = root / "names";
        const std::size_t from = mark();
        std::map<std::string, std::string> out;
        {
            Run run(probe);
            run.preparer.setLibrary(items, false);
            run.begin();
            for (std::size_t n = 0; n < items.size(); ++n) {
                std::unique_lock lock(g_mutex);
                g_changed.wait_for(lock, 30s, [&] { return worked(from).size() > n; });
            }
        }
        std::unique_lock lock(g_mutex);
        const std::vector<std::string> order = worked(from);
        for (std::size_t i = 0; i < items.size() && i < order.size(); ++i) out[items[i]] = order[i];
        if (out.size() != items.size()) {
            harnessFailure("the items could not be got ready at all, so their names are not known");
            ok = false;
        }
        std::error_code ec;
        fs::remove_all(probe, ec);
        return out;
    }
    // Caller holds g_mutex.
    static std::vector<std::string> worked(std::size_t from) {
        std::vector<std::string> out;
        for (std::size_t i = from; i < g_moves.size(); ++i) {
            if (g_moves[i].to.filename() == "working") out.push_back(g_moves[i].text);
        }
        return out;
    }

    fs::path root;
    we_item::Library library;
    bool ok = false;
};

// The items worked on in `pictures` since `from`, in order.
std::vector<std::string> workedOn(const fs::path& pictures, std::size_t from) {
    std::vector<std::string> out;
    for (const Move& move : since(from)) {
        if (move.to == pictures / "working") out.push_back(move.text);
    }
    return out;
}
// The pictures saved for item `name` in `pictures` since `from`, by file name; one saved twice is there twice.
std::vector<std::string> saved(const fs::path& pictures, const std::string& name, std::size_t from, std::size_t to = SIZE_MAX) {
    std::vector<std::string> out;
    const std::vector<Move> moves = since(0);
    for (std::size_t i = from; i < std::min(to, moves.size()); ++i) {
        if (moves[i].to.parent_path() == pictures / (name + ".partial")) out.push_back(moves[i].to.filename());
    }
    return out;
}
bool eachOnce(const std::vector<std::string>& files, std::size_t count) {
    return files.size() == count && std::set<std::string>(files.begin(), files.end()).size() == count;
}
bool there(const fs::path& path) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(path, ec));
}
void write(const fs::path& file, const std::string& text) {
    if (!we_item::writeFile(file, text)) harnessFailure("could not write " + file.string());
}
// The link that says which copies an item keeps, or empty.
fs::path linkTo(const fs::path& pictures, const std::string& name) {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(pictures, ec)) {
        std::error_code linkError;
        if (fs::read_symlink(entry.path(), linkError) == name) return entry.path();
    }
    return {};
}
// Whether the item still has its copies, shader marker, refusal and link.
bool keepsAll(const fs::path& pictures, const std::string& name) {
    const bool copies = there(pictures / name), marker = there(pictures / (name + ".shaders")),
               refusal = there(pictures / (name + ".refused")), link = !linkTo(pictures, name).empty();
    if (!(copies && marker && refusal && link)) {
        std::fprintf(stderr, "  copies %d, shader marker %d, refusal %d, link %d\n", copies, marker, refusal, link);
    }
    return copies && marker && refusal && link;
}
bool keepsAnything(const fs::path& pictures, const std::string& name) {
    return there(pictures / name) || there(pictures / (name + ".shaders")) || there(pictures / (name + ".refused")) ||
           there(pictures / (name + ".removing")) || !linkTo(pictures, name).empty();
}
std::optional<fs::path> copiesOf(Run& run, const std::string& item) {
    const auto package = fileIdentityOf(item + "/scene.pkg");
    if (!package) harnessFailure("an item package could not be examined");
    return package ? run.preparer.copiesOf(*package) : std::nullopt;
}
// Waits for the preparer to have put away the record of the item it worked on.
bool awaitIdle(const fs::path& pictures) {
    const auto until = std::chrono::steady_clock::now() + 30s;
    while (there(pictures / "working")) {
        if (std::chrono::steady_clock::now() > until) return check(false, "the record of the item worked on goes with the work"), false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}
// Whether the one thread of `process` beside its first sleeps: the preparer, at work, is running or in a file.
bool asleep(pid_t process) {
    std::error_code ec;
    int others = 0;
    bool sleeps = false;
    for (const auto& task : fs::directory_iterator(std::format("/proc/{}/task", process), ec)) {
        if (task.path().filename() == std::to_string(process)) continue;
        ++others;
        const std::string stat = readAll(task.path() / "stat");
        const std::size_t name = stat.rfind(") ");
        sleeps = name != std::string::npos && stat.compare(name + 2, 1, "S") == 0;
    }
    return others == 1 && sleeps;
}
// Waits for the preparer to have nothing more to do: no item on record (but `midway`), and its thread asleep at three looks running,
// so that a lock it had to wait for is not taken for rest. Only after something showed it was woken.
bool awaitRest(const fs::path& pictures, pid_t process = ::getpid(), bool midway = false) {
    const auto until = std::chrono::steady_clock::now() + 30s;
    for (int looks = 0; looks < 3;) {
        if (std::chrono::steady_clock::now() > until) return check(false, "the preparer comes to rest within 30 s"), false;
        looks = (midway || !there(pictures / "working")) && asleep(process) ? looks + 1 : 0;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// GOAL (P4.445): scenes on screen are got ready first, and a library scene is set aside between two pictures for one
//       put on screen, its pictures so far kept; what is half made is answered to nobody.
// WHY-THIS-SHAPE: the preparer is held inside its first picture, so the scene is put on screen at a known point of the
//       work; with no such hold a small item is finished before the list can change.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase order, each alone held red and restored
//       green; in backend/daemon/scene_preparer.cpp: nextLocked() taking the library first -> "FAIL: a scene on
//       screen is got ready before the library"; compressPictures() filling the finished name -> "FAIL: an item half
//       done"; checkStillWanted() not setting aside -> "FAIL: a library scene is set aside between two pictures";
//       the .partial folder removed on SetAside -> "FAIL: a scene set aside keeps the pictures it had".
void order(Desk& desk) {
    const std::string l1 = desk.item("1", 3), l2 = desk.item("2"), shown = desk.item("3"), later = desk.item("4");
    auto names = desk.names({l1, l2, shown, later});
    if (!desk.ok) return;
    const fs::path pictures = desk.root / "pictures";
    const std::size_t from = mark();
    rule([&](const fs::path&, const fs::path& to) {
        // Not by the folder: wherever the pictures of an item are made.
        return to.extension() == ".bc7" && to.parent_path().filename().string().starts_with(names[l1]) && g_holdNext.exchange(false)
                   ? Answer::Hold
                   : Answer::Pass;
    });
    Run run(pictures);
    run.preparer.setLibrary({l1, l2}, false);
    run.preparer.setOnScreen({shown});
    run.begin();
    if (!await(pictures / "working", "work begins", from)) return;
    // Read before the hold: a library scene begun first would be set aside at once, and never reach it.
    const std::vector<std::string> begun = workedOn(pictures, from);
    check(begun[0] == names[shown], "a scene on screen is got ready before the library");
    if (begun[0] != names[shown] || !awaitHeld("the first library scene is got ready")) return;
    const auto half = copiesOf(run, l1);
    check(half && half->empty(), "an item half done has no copies to draw");
    run.preparer.setOnScreen({shown, later});
    letGo();
    if (!await(pictures / names[l2], "the library is finished")) return;
    const auto laterDone = await(pictures / names[later], "the scene put on screen is got ready");
    const auto firstDone = await(pictures / names[l1], "the scene set aside is finished");
    if (!laterDone || !firstDone) return;
    check(*laterDone < *firstDone && saved(pictures, names[l1], from, *laterDone).size() == 1,
          "a library scene is set aside between two pictures for one put on screen");
    check(eachOnce(saved(pictures, names[l1], from), 3), "a scene set aside keeps the pictures it had");
}

// GOAL (P4.445): while held nothing is worked on, neither begun nor gone on with, and the work carries on after.
// WHY-THIS-SHAPE: a hold makes no event of its own, so the look is taken once the preparer thread sleeps, which it does
//       only with nothing it may do: it is there before a hold it starts under, and a rename shows it woke midway. A wait
//       of a guessed length, or another preparer doing the same work meanwhile, says nothing on a loaded machine.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase held, each alone held red and restored
//       green; in backend/daemon/scene_preparer.cpp: run() waiting without its m_held test -> "FAIL: nothing is
//       begun while held"; waitWhileHeld() returning at once -> "FAIL: an item begun is not gone on with while
//       held"; hold() without its notify_all() -> "FAIL: what waited for the hold is got ready after it (it never
//       came in 30 s)".
void held(Desk& desk) {
    const std::string x = desk.item("1"), y = desk.item("2", 3);
    auto names = desk.names({x, y});
    if (!desk.ok) return;
    const fs::path pictures = desk.root / "pictures";
    rule([&](const fs::path&, const fs::path& to) {
        return to.parent_path() == pictures / (names[y] + ".partial") && g_holdNext.exchange(false) ? Answer::Hold : Answer::Pass;
    });
    const std::size_t from = mark();
    Run run(pictures);
    run.preparer.setLibrary({x, y}, false);
    run.begin(true);
    // Not asked about the record: work wrongly begun comes to rest in the rule above, with its item on it.
    if (!awaitRest(pictures, ::getpid(), true)) return;
    check(linkTo(pictures, names[x]).empty() && workedOn(pictures, from).empty(), "nothing is begun while held");
    run.preparer.hold(false);
    if (!await(pictures / names[x], "what waited for the hold is got ready after it") || !awaitHeld("the second item is begun")) return;
    run.preparer.hold(true);
    letGo();
    const auto until = std::chrono::steady_clock::now() + 30s;
    while (saved(pictures, names[y], from).empty() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(1ms);
    if (!awaitRest(pictures, ::getpid(), true)) return;
    check(saved(pictures, names[y], from).size() == 1 && !there(pictures / names[y]), "an item begun is not gone on with while held");
    run.preparer.hold(false);
    static_cast<void>(await(pictures / names[y], "an item held midway is finished after the hold"));
}

// GOAL (P4.445): listed a second time, an item got ready is not worked on again, one with no picture to compress among
//       them, and nobody is told its copies changed.
// WHY-THIS-SHAPE: the second list ends in a new item, done last, so its end is after anything the others would do.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase secondScan, each alone held red and
//       restored green; in backend/daemon/scene_preparer.cpp: shadersOwed() never matching its marker -> "FAIL: a
//       second scan works only on the new item"; copiesChanged called for a folder with no copy -> "FAIL: only the
//       item with a compressed picture tells of copies"; the marker not written -> "FAIL: both items have their
//       shaders compiled".
void secondScan(Desk& desk) {
    const std::string a = desk.item("1", 2), none = desk.item("2", 0), fresh = desk.item("3");
    auto names = desk.names({a, none, fresh});
    if (!desk.ok) return;
    const fs::path pictures = desk.root / "pictures";
    Run run(pictures, desk.root / "shaders", WALLPAPERX_SHADER_COMPILER_PATH);
    run.preparer.setLibrary({a, none}, false);
    run.begin();
    if (!await(pictures / names[none], "both items are got ready") || !awaitIdle(pictures)) return;
    check(there(pictures / (names[a] + ".shaders")) && there(pictures / (names[none] + ".shaders")), "both items have their shaders compiled");
    check(run.told() == 1, "only the item with a compressed picture tells of copies");
    const std::size_t from = mark();
    run.preparer.setLibrary({a, none, fresh}, false);
    if (!await(pictures / names[fresh], "the new item is got ready", from)) return;
    check(workedOn(pictures, from) == std::vector{names[fresh]}, "a second scan works only on the new item");
}

// GOAL (P4.446): the programs compiled ahead are exactly those a real build of the scene asks for.
// WHY-THIS-SHAPE: read from the cache the two share: what the build had to add was not compiled ahead, and what still
//       has the old time set on it was never looked up by the build. Comparing counts would pass on as many others.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase compiledAhead, each alone held red and
//       restored green; in backend/daemon/we_render/scene_renderer.cpp: build() without glow() where there is no
//       device -> "FAIL: a real build asks for no program that was not compiled ahead"; compile() compiling each
//       program with one more combo there -> "FAIL: nothing is compiled ahead that a real build does not ask for".
// COVERAGE-ASSERT: eight programs or more, from layers, a combo, an effect and the glow.
void compiledAhead(Desk& desk) {
    constexpr const char* kCombo = R"(
// [COMBO] {"material":"shade","combo":"SHADE","type":"options","default":0}
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord);
#if SHADE
    gl_FragColor.rgb *= 0.5;
#endif
}
)";
    we_item::Files files = {{"shaders/tinted.vert", we_item::kVertex}, {"shaders/tinted.frag", we_item::kTinted},
                            {"shaders/clock.vert", we_item::kVertex},  {"shaders/clock.frag", we_item::kClock},
                            {"shaders/combo.vert", we_item::kVertex},  {"shaders/combo.frag", kCombo},
                            {"shaders/effects/half.vert", we_item::kVertex}, {"shaders/effects/half.frag", we_item::kPlain},
                            {"materials/effects/half.json", R"({"passes": [{"shader": "effects/half", "blending": "normal"}]})"},
                            {"effects/half/effect.json", R"({"passes": [{"material": "materials/effects/half.json"}]})"},
                            {"materials/p.tex", we_item::texture({200, 100, 50, 255})}};
    we_item::addLayerKind(files, "tinted", R"("shader": "tinted", "blending": "normal", "textures": ["p"])");
    we_item::addLayerKind(files, "clock", R"("shader": "clock", "blending": "normal")");
    we_item::addLayerKind(files, "off", R"("shader": "combo", "blending": "normal", "textures": ["p"])");
    we_item::addLayerKind(files, "on", R"("shader": "combo", "blending": "normal", "textures": ["p"], "combos": {"SHADE": 1})");
    std::string layers;
    int id = 0;
    for (const char* kind : {"tinted", "clock", "off", "on"}) {
        layers += std::format(R"({}{{"id": {}, "image": "models/{}.json", "origin": "50 25 0", "size": "40 20"{}}})", id > 0 ? "," : "", id + 1, kind,
                              id == 0 ? R"(, "effects": [{"file": "effects/half/effect.json"}])" : "");
        ++id;
    }
    const std::string scene = R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"}, "general": {"bloom": true,
        "clearcolor": "0 0 0", "orthogonalprojection": {"width": 100, "height": 50}}, "objects": [)" + layers + "]}";
    desk.ok = desk.ok && desk.library.addItem("1", R"({"type": "scene", "file": "scene.json", "title": "Many"})", files, scene) &&
              desk.library.addAsset("shaders/genericimage2.vert", we_item::kVertex) && desk.library.addAsset("shaders/genericimage2.frag", we_item::kPlain);
    for (const auto& [name, bytes] : glowAssets()) desk.ok = desk.ok && desk.library.addAsset(name, bytes);
    if (!desk.ok) return;
    const std::string folder = desk.library.item("1").string();
    const fs::path cache = desk.root / "shaders", pictures = desk.root / "pictures";
    {
        Run run(pictures, cache, WALLPAPERX_SHADER_COMPILER_PATH);
        run.preparer.setLibrary({folder}, false);
        run.begin();
        std::unique_lock lock(g_mutex);
        const bool marked = g_changed.wait_for(lock, 60s, [] {
            return std::ranges::any_of(g_moves, [](const Move& m) { return m.to.extension() == ".shaders"; });
        });
        lock.unlock();
        check(marked, "the scene has its shaders compiled ahead, none failing");
        if (!marked) return;
    }
    const auto programs = [&] {
        std::map<std::string, fs::file_time_type> out;
        for (const auto& entry : fs::directory_iterator(cache)) out[entry.path().filename()] = entry.last_write_time();
        return out;
    };
    const auto ahead = programs();
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(24 * 365);
    for (const auto& [name, time] : ahead) fs::last_write_time(cache / name, old);
    check(ahead.size() >= 8, "the scene has programs of every kind compiled ahead");
    try {
        const SceneItem item = openSceneItem(folder);
        const we::Scene read = readSceneOf(item, folder);
        auto compiler = startedCompiler(WALLPAPERX_SHADER_COMPILER_PATH, we::ShaderCache(cache));
        if (!compiler) return harnessFailure("the shader compiler did not start: " + compiler.error());
        std::optional<Device> device;
        try {
            device.emplace(!validationWaived());
        } catch (const std::exception& e) {
            return notVerified("P4.446", std::string("no usable Vulkan device: ") + e.what());
        }
        const we::SceneRenderer built(*device, read, item.files, *compiler, item.declared);
        check(built.notDrawn().empty(), "the scene is drawn whole, so the build asked for every program");
    } catch (const std::exception& e) {
        return check(false, (std::string("the scene is built: ") + e.what()).c_str());
    }
    std::size_t added = 0, unused = 0;
    for (const auto& [name, time] : programs()) {
        added += ahead.contains(name) ? 0 : 1;
        unused += ahead.contains(name) && time < old + 1h ? 1 : 0;
    }
    std::fprintf(stderr, "  %zu programs compiled ahead, %zu more asked for by the build, %zu not asked for\n", ahead.size(), added, unused);
    check(added == 0, "a real build asks for no program that was not compiled ahead");
    check(unused == 0, "nothing is compiled ahead that a real build does not ask for");
}

// GOAL (P4.446): with a shader compiler that does not start, the pictures are still compressed, it is tried once for a
//       whole list, and again with the next one.
// WHY-THIS-SHAPE: counted by the program standing for the compiler. One try may start it more than once, so a list of
//       four is held against a list of one, not against the number 1.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase noCompiler, each alone held red and
//       restored green; in backend/daemon/scene_preparer.cpp: a failed shadersOwed() ending the item -> "FAIL:
//       without a compiler the pictures are still compressed"; shadersOwed() not keeping the failure for the list ->
//       "FAIL: a compiler that does not start is tried once for a whole list"; keeping it for every list -> "FAIL: a
//       compiler that works again is used for the next list".
void noCompiler(Desk& desk) {
    const std::vector<std::string> items = {desk.item("1"), desk.item("2"), desk.item("3"), desk.item("4")};
    auto names = desk.names(items);
    if (!desk.ok) return;
    const fs::path pictures = desk.root / "pictures", starts = desk.root / "starts", program = desk.root / "compiler";
    const auto stand = [&](const std::string& then) {
        const fs::path next = desk.root / "compiler.next";
        write(next, "#!/bin/sh\necho x >> \"" + starts.string() + "\"\n" + then + "\n");
        fs::permissions(next, fs::perms::owner_all);
        fs::rename(next, program);
    };
    stand("exit 1");
    Run run(pictures, desk.root / "shaders", program);
    run.preparer.setLibrary({items[0]}, false);
    run.begin();
    if (!await(pictures / names[items[0]], "without a compiler the pictures are still compressed") || !awaitIdle(pictures)) return;
    const std::size_t one = readAll(starts).size();
    check(one > 0, "the compiler was tried for the first list");
    run.preparer.setLibrary(items, false);
    if (!await(pictures / names[items[3]], "without a compiler every picture of a list is still compressed") || !awaitIdle(pictures)) return;
    const std::size_t four = readAll(starts).size() - one;
    if (four != one) std::fprintf(stderr, "  %zu starts for one item, %zu for four\n", one / 2, four / 2);
    check(four == one, "a compiler that does not start is tried once for a whole list");
    stand(std::string("exec \"") + WALLPAPERX_SHADER_COMPILER_PATH + "\"");
    run.preparer.setLibrary(items, false);
    for (const std::string& item : items) {
        if (!await(pictures / (names[item] + ".shaders"), "a compiler that works again is used for the next list")) return;
    }
}

// GOAL (P4.447): a list that is not whole removes nothing. A whole one leaves exactly what is of a listed or shown item,
//       and copies a scene was handed since the last clean, which go with the next.
// WHY-THIS-SHAPE: a clean not owed makes no event, so the look is taken once the preparer sleeps after the last item, past
//       where it would clean; new items here instead would only put a clean wrongly owed off. What is left is compared whole, so a file nobody thought of is seen as well.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase wholeList, each alone held red and
//       restored green; in backend/daemon/scene_preparer.cpp: setLibrary() owing a clean for every list -> "FAIL: a
//       list that is not whole removes nothing"; for none -> "FAIL: a whole list removes the copies of an item no
//       longer there"; clean() not asking m_handedOut -> "FAIL: copies handed out since the last clean survive it";
//       never clearing it -> "FAIL: copies handed out go with the clean after"; run() not adding the shown folders
//       -> "FAIL: a whole list leaves what is of listed and shown items".
void wholeList(Desk& desk) {
    const std::string a = desk.item("1"), gone = desk.item("2"), handed = desk.item("3"), shown = desk.item("4");
    const std::string fresh = desk.item("5");
    auto names = desk.names({a, gone, handed, shown, fresh});
    if (!desk.ok) return;
    const fs::path pictures = desk.root / "pictures";
    Run run(pictures);
    run.preparer.setOnScreen({shown});
    run.preparer.setLibrary({a, gone, handed}, false);
    run.begin();
    if (!await(pictures / names[handed], "the first list is got ready") || !awaitIdle(pictures)) return;
    write(pictures / (names[gone] + ".shaders"), "marker");
    write(pictures / (names[gone] + ".refused"), names[gone]);
    std::vector<std::string> listed = {a, fresh};
    run.preparer.setLibrary(listed, false);
    if (!await(pictures / names[fresh], "a new item is got ready") || !awaitRest(pictures)) return;
    check(keepsAll(pictures, names[gone]), "a list that is not whole removes nothing");

    // As a scene put on screen asks for them.
    static_cast<void>(copiesOf(run, handed));
    std::size_t from = mark();
    run.preparer.setLibrary(listed, true);
    const auto moved = await(pictures / (names[gone] + ".removing"), "a whole list removes the copies of an item no longer there", from);
    if (!moved || !run.awaitCleaned(*moved)) return;
    const auto left = [&] {
        std::multiset<std::string> out;
        for (const auto& entry : fs::directory_iterator(pictures)) {
            std::error_code ec;
            const fs::path link = fs::read_symlink(entry.path(), ec);
            out.insert(ec ? entry.path().filename().string() : "link to " + link.string());
        }
        return out;
    };
    std::multiset<std::string> want;
    listed.push_back(shown);
    for (const std::string& item : listed) want.insert({names[item], "link to " + names[item]});
    check(there(pictures / names[handed]), "copies handed out since the last clean survive it");
    want.insert(names[handed]);
    const auto got = left();
    check(got == want, "a whole list leaves what is of listed and shown items, and nothing else");
    if (got != want) {
        for (const std::string& name : got) std::fprintf(stderr, "  left: %s\n", name.c_str());
        for (const std::string& name : want) std::fprintf(stderr, "  wanted: %s\n", name.c_str());
    }
    from = mark();
    listed.pop_back();
    run.preparer.setLibrary(listed, true);
    static_cast<void>(await(pictures / (names[handed] + ".removing"), "copies handed out go with the clean after", from));
}

// GOAL (P4.447): an item that cannot be opened, its package unreadable for now or its project.json broken for good, keeps
//       its copies, refusal, shader marker and link, as the first open after a start too, and the others are cleaned up.
//       Once no longer listed it loses them. One whose link cannot be read stops that clean alone.
// WHY-THIS-SHAPE: a new preparer over the folder, so nothing it knew from an open that worked can help it.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase openFails, each alone held red and
//       restored green; in backend/daemon/scene_preparer.cpp: a failed open dropping the clean owed -> "FAIL: items
//       that cannot be opened do not stop the cleanup of others"; a failed open of the package removing the link ->
//       "FAIL: an item unreadable for a moment"; one of project.json doing so -> "FAIL: an item broken for good
//       keeps"; clean() going on past a link it cannot read -> "FAIL: a clean that cannot read what one item keeps";
//       clean() sparing every refusal -> "FAIL: an item broken for good loses"; an open that works removing the
//       refusal -> "FAIL: an item readable again".
void openFails(Desk& desk) {
    const std::string moment = desk.item("1"), good = desk.item("2"), stale = desk.item("3"), fresh = desk.item("4"), later = desk.item("5");
    auto names = desk.names({moment, good, stale, fresh, later});
    if (!desk.ok) return;
    const fs::path pictures = desk.root / "pictures";
    {
        Run run(pictures);
        run.preparer.setLibrary({moment, good, stale}, false);
        run.begin();
        if (!await(pictures / names[stale], "the first list is got ready")) return;
    }
    for (const std::string& item : {moment, good}) {
        write(pictures / (names[item] + ".shaders"), "marker");
        write(pictures / (names[item] + ".refused"), names[item]);
    }
    const fs::path package = moment + "/scene.pkg";
    fs::permissions(package, fs::perms::none);
    if (::access(package.c_str(), R_OK) == 0) return notVerified("P4.447", "this user reads files it has no permission for");
    write(good + "/project.json", "broken");

    Run run(pictures);
    const std::size_t from = mark();
    run.preparer.setLibrary({moment, good, fresh}, true);
    run.begin();
    auto moved = await(pictures / (names[stale] + ".removing"), "items that cannot be opened do not stop the cleanup of others", from);
    if (!moved || !run.awaitCleaned(*moved)) return;
    check(keepsAll(pictures, names[moment]), "an item unreadable for a moment keeps what it had");
    check(keepsAll(pictures, names[good]), "an item broken for good keeps what it had while listed");

    const fs::path link = linkTo(pictures, names[moment]);
    fs::remove(link);
    write(link, "not a link");
    run.preparer.setLibrary({moment, later}, true);
    // It rests only once the clean after the last item is over.
    if (!await(pictures / names[later], "a new item is got ready") || !awaitRest(pictures)) return;
    check(keepsAll(pictures, names[good]) && there(pictures / names[moment]), "a clean that cannot read what one item keeps removes nothing");

    fs::permissions(package, fs::perms::owner_read | fs::perms::owner_write);
    run.preparer.setLibrary({moment, fresh}, true);
    moved = await(pictures / (names[good] + ".removing"), "the next whole list cleans", from);
    if (!moved || !run.awaitCleaned(*moved)) return;
    check(!keepsAnything(pictures, names[good]), "an item broken for good loses what it had once not listed");
    check(keepsAll(pictures, names[moment]), "an item readable again has all it had, its refusal among it");
}

// GOAL (P4.447): a rename that fails loses nothing: copies that could not be moved out of reach are answered again, and
//       pictures that could not be put in place are there for the next try. While a removal is under way the answer is
//       neither the copies nor that there are none.
// WHY-THIS-SHAPE: the removal is held inside its rename, the only time that answer can be seen, and the question asked
//       there must come back with the preparer still held, so it waits for no rename.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase failedRename, each alone held red and
//       restored green; in backend/daemon/scene_preparer.cpp: copiesOf() not asking m_removing -> "FAIL: copies
//       being removed are answered neither"; clean() removing what it could not move -> "FAIL: copies that could not
//       be moved"; a name moved left in m_removing -> "FAIL: copies that were removed are answered as none"; clean()
//       not telling -> "FAIL: copiesChanged is called once a removal is settled"; compressPictures() removing the
//       .partial folder it could not rename -> "FAIL: pictures that could not be put in place are not made again".
void failedRename(Desk& desk) {
    const std::string a = desk.item("1"), kept = desk.item("2", 2), removed = desk.item("3"), unplaced = desk.item("4", 3);
    auto names = desk.names({a, kept, removed, unplaced});
    if (!desk.ok) return;
    const fs::path pictures = desk.root / "pictures";
    Run run(pictures);
    run.preparer.setLibrary({a, kept, removed}, false);
    run.begin();
    if (!await(pictures / names[removed], "the first list is got ready") || !awaitIdle(pictures)) return;
    rule([&](const fs::path& from, const fs::path& to) {
        if (from == pictures / names[kept]) return Answer::Fail;
        return to == pictures / (names[removed] + ".removing") ? Answer::Hold : Answer::Pass;
    });
    run.preparer.setLibrary({a}, true);
    if (!awaitHeld("a whole list removes the copies of an item no longer there")) return;
    check(!copiesOf(run, removed).has_value(), "copies being removed are answered neither as there nor as none");
    letGo();
    const auto failed = await(pictures / (names[kept] + ".removing"), "the other removal is tried");
    const auto moved = await(pictures / (names[removed] + ".removing"), "the held removal is done");
    if (!failed || !moved || !run.awaitCleaned(std::max(*failed, *moved))) return;
    const auto again = copiesOf(run, kept);
    check(again && *again == pictures / names[kept] && std::distance(fs::directory_iterator(*again), {}) == 2,
          "copies that could not be moved are whole and answered again");
    const auto none = copiesOf(run, removed);
    check(none && none->empty(), "copies that were removed are answered as none");

    rule([&](const fs::path&, const fs::path& to) { return to == pictures / names[unplaced] ? Answer::Fail : Answer::Pass; });
    const std::size_t from = mark();
    run.preparer.setLibrary({unplaced}, false);
    if (!await(pictures / names[unplaced], "the finished pictures are put in place", from) || !awaitIdle(pictures)) return;
    rule({});
    const std::size_t second = mark();
    run.preparer.setLibrary({unplaced}, false);
    if (!await(pictures / names[unplaced], "pictures that could not be put in place are, at the next list", second)) return;
    check(eachOnce(saved(pictures, names[unplaced], from), 3), "pictures that could not be put in place are not made again");
}

// A child process that gets `items` ready over `pictures` and is killed: inside the first picture of `victim`, or,
// without one, idle, once `last` is finished. What it leaves is what a daemon killed there leaves.
bool dies(const fs::path& pictures, const std::vector<std::string>& items, const std::string& victim, const std::string& last = {}) {
    void* shared = ::mmap(nullptr, sizeof(std::atomic<int>), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return harnessFailure("no memory to share with a child"), false;
    auto* reached = new (shared) std::atomic<int>(0);
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        g_doomed = reached;
        rule([&](const fs::path&, const fs::path& to) {
            return !victim.empty() && to.parent_path() == pictures / (victim + ".partial") ? Answer::Hold : Answer::Pass;
        });
        Run run(pictures);
        run.preparer.setLibrary(items, false);
        run.begin();
        for (;;) ::pause();
    }
    const auto until = std::chrono::steady_clock::now() + 30s;
    const auto there_ = [&] { return victim.empty() ? there(pictures / last) && !there(pictures / "working") && asleep(child) : reached->load() != 0; };
    bool came = false;
    while (child > 0 && !(came = there_()) && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(1ms);
    if (child > 0) {
        ::kill(child, SIGKILL);
        ::waitpid(child, nullptr, 0);
    }
    ::munmap(shared, sizeof(std::atomic<int>));
    if (!came) check(false, victim.empty() ? "a run gets its items ready before it is killed" : "a run works on the item it is killed over");
    if (came && !victim.empty() && readAll(pictures / "working") != victim) {
        check(false, "a daemon killed over an item leaves that item on record");
        return false;
    }
    return came;
}

// GOAL (P4.448): two deaths over one item with no end as asked between them refuse it, also with a death over another item
//       or a run that finished it between; the other item is not refused.
// WHY-THIS-SHAPE: every death is a real process killed inside a picture, never a record written by hand: no run before the
//       last may end as asked, so none of them can be in this process. A later item got ready shows the refused one was passed over.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase deathsRefuse, each alone held red and
//       restored green; in backend/daemon/scene_preparer.cpp: recoverFromDeath() keeping one record only -> "FAIL:
//       two deaths over one item refuse it, with one over another"; a finished item forgetting its death -> "FAIL:
//       two deaths over one item refuse it, with a run that finished it"; a refusal given to every item in deaths/
//       -> "FAIL: an item one death found worked on".
void deathsRefuse(Desk& desk) {
    const std::string x = desk.item("1"), y = desk.item("2"), after = desk.item("3");
    auto names = desk.names({x, y, after});
    if (!desk.ok) return;
    const auto refused = [&](const fs::path& pictures, const std::string& what) {
        const std::size_t from = mark();
        Run run(pictures);
        run.preparer.setLibrary({x, y, after}, false);
        run.begin();
        if (!await(pictures / names[after], "the items after a refused one are got ready", from)) return;
        const std::vector<std::string> worked = workedOn(pictures, from);
        check(there(pictures / (names[x] + ".refused")) && std::ranges::find(worked, names[x]) == worked.end(), what.c_str());
        check(there(pictures / names[y]) && !there(pictures / (names[y] + ".refused")), "an item one death found worked on is got ready, not refused");
    };
    const fs::path between = desk.root / "between";
    if (dies(between, {x}, names[x]) && dies(between, {y}, names[y]) && dies(between, {x}, names[x])) {
        refused(between, "two deaths over one item refuse it, with one over another between them");
    }
    const fs::path finished = desk.root / "finished";
    if (!dies(finished, {x}, names[x]) || !dies(finished, {x}, {}, names[x])) return;
    // Owed again, as after its copies were discarded.
    fs::remove_all(finished / names[x]);
    if (dies(finished, {x}, names[x])) refused(finished, "two deaths over one item refuse it, with a run that finished it between them");
}

// GOAL (P4.448): nothing else refuses an item: not one death, not two with a daemon that ended as asked between them,
//       though that one was held throughout, not deaths with nothing worked on, not ends as asked in the midst of it.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase deathsForgiven, each alone held red and
//       restored green; in backend/daemon/scene_preparer.cpp: recoverFromDeath() refusing on the first death ->
//       "FAIL: one death does not refuse"; run() not removing deaths/ at its end -> "FAIL: an end as asked forgets
//       the deaths before it" and "FAIL: two deaths with an end as asked between them"; recoverFromDeath() blaming
//       an item where none is on record -> "FAIL: deaths with nothing worked on"; Stopped leaving the record ->
//       "FAIL: an end as asked in the midst of an item".
void deathsForgiven(Desk& desk) {
    const std::string x = desk.item("1", 3);
    auto names = desk.names({x});
    if (!desk.ok) return;
    const auto gotReady = [&](const fs::path& pictures, const std::string& what) {
        const std::size_t from = mark();
        Run run(pictures);
        run.preparer.setLibrary({x}, false);
        run.begin();
        const bool done = await(pictures / names[x], what, from).has_value();
        check(!there(pictures / (names[x] + ".refused")), what.c_str());
        return done;
    };
    const fs::path once = desk.root / "once";
    if (!dies(once, {x}, names[x])) return;
    gotReady(once, "one death does not refuse the item");

    const fs::path idle = desk.root / "idle";
    if (!dies(idle, {x}, {}, names[x]) || !dies(idle, {x}, {}, names[x])) return;
    // Owed again, as after its copies were discarded.
    fs::remove_all(idle / names[x]);
    gotReady(idle, "deaths with nothing worked on count for no item");

    const fs::path asked = desk.root / "asked";
    if (!dies(asked, {x}, names[x])) return;
    Run(asked).begin(true);
    check(!there(asked / "deaths"), "an end as asked forgets the deaths before it, though held throughout");
    if (!dies(asked, {x}, names[x])) return;
    gotReady(asked, "two deaths with an end as asked between them do not refuse the item");

    const fs::path midway = desk.root / "midway";
    rule([&](const fs::path&, const fs::path& to) {
        return to.parent_path() == midway / (names[x] + ".partial") && g_holdNext.exchange(false) ? Answer::Hold : Answer::Pass;
    });
    {
        Run run(midway);
        run.preparer.setLibrary({x}, false);
        run.begin();
        if (!awaitHeld("the item is begun")) return;
        // Held, so that the end finds it with two pictures still to do.
        run.preparer.hold(true);
        letGo();
    }
    check(!there(midway / names[x]) && !there(midway / "working"), "an end as asked in the midst of an item leaves no death on record");
}

// GOAL (P4.448): a daemon that never got the bus name touches no record of deaths; the one that gets it counts them.
// WHY-THIS-SHAPE: the real program, since where it starts the preparer is what can be wrong. The same folder is then given
//       to a daemon that does get the name, or a record left alone could be one in a place no daemon looks.
// CONTROL: control_batch.sh 2026-12-15, NVIDIA, scene_preparer --phase secondDaemon, each alone held red and
//       restored green; in backend/daemon/main.cpp: startPreparing() before requestName() -> "FAIL: a daemon that
//       never got the bus name leaves the record of deaths alone"; not called -> "FAIL: the daemon that gets the
//       name counts the death".
void secondDaemon(Desk& desk) {
    if (const std::optional<int> refused = refuseUnlessPrivateBus()) return;
    const std::string over(40, char(0x61)), before(40, char(0x62));
    const fs::path cache = desk.root / "cache", pictures = cache / "wallpaperx" / "pictures";
    write(pictures / "working", over);
    write(pictures / "deaths" / before, before);
    const std::string env = "XDG_CACHE_HOME=" + cache.string();
    NameWatcher names;
    {
        scene_rig::Rig owner(names);
        if (!owner.up()) return;
        SpawnedDaemon second({env, "WALLPAPERX_VALIDATION=0"});
        const int code = second.waitForExit();
        if (second.timedOut() || code == 0) return check(false, "a second daemon ends by itself with an error");
        check(readAll(pictures / "working") == over && there(pictures / "deaths" / before) && !there(pictures / "deaths" / over),
              "a daemon that never got the bus name leaves the record of deaths alone");
        owner.stop();
    }
    scene_rig::Rig next(names, {env});
    if (!next.up()) return;
    check(next.daemon().waitForOutput("ended while getting a scene ready (pictures " + over, 20s), "the daemon that gets the name counts the death");
    next.stop();
}

}  // namespace

int main() {
    g_testName = "scene_preparer_test";
    ScratchDir scratch("preparer");
    if (!scratch.ok()) {
        harnessFailure("no scratch folder; no phase was run");
        return 1;
    }
    const auto phase = [&](const char* name, void (*run)(Desk&)) {
        if (!phaseSelected(name)) return;
        guardedPhase(name, [&] {
            g_holdNext = true;
            Desk desk(scratch.path() / name);
            run(desk);
            if (!desk.ok) harnessFailure(std::string(name) + ": its items could not be written");
        });
        rule({});
    };
    phase("order", order);
    phase("held", held);
    phase("secondScan", secondScan);
    phase("compiledAhead", compiledAhead);
    phase("noCompiler", noCompiler);
    phase("wholeList", wholeList);
    phase("openFails", openFails);
    phase("failedRename", failedRename);
    phase("deathsRefuse", deathsRefuse);
    phase("deathsForgiven", deathsForgiven);
    phase("secondDaemon", secondDaemon);
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in scene_preparer_test itself or the host, not in the preparer")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
