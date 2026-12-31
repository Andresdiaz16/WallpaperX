// SPDX-License-Identifier: GPL-3.0-or-later

// What scenes sound like (goals P4.695 to P4.702), judged by the samples a private sound server's output plays.
//
// In process, as other_app_audio_test: the manager and its worker, a PipeWire server of each phase's own, and a
// recording of its output. Every sound file is made here: its left channel stands at one level and its right rises from 0
// to that level over the file, so each recorded sample tells how loud it is and, at any volume, which place of the file it
// is. Time is counted in the recording's own samples.

#include "daemon/wallpaper_manager.h"
#include "daemon/wallpaper_properties.h"
#include "tests/client/scratch_dir.h"
#include "tests/other_app_rig.h"
#include "tests/other_programs.h"
#include "tests/private_sound_server.h"
#include "tests/scene_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <dlfcn.h>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using namespace wallpaperx::testing::other_app;
using wallpaperx::MonitorStatus;
using wallpaperx::RenderWorker;
using wallpaperx::ScreenFocus;
using wallpaperx::WallpaperManager;
using wallpaperx::WallpaperProperties;

constexpr uint32_t kPictureSide = 256;
// The scene's picture on the card, whole or halved.
int pictures() { return imagesOf({kPictureSide, kPictureSide}) + imagesOf({kPictureSide / 2, kPictureSide / 2}); }

// Reads of the picture in one wallpaper's package held while the test says, once the card has it no more: its scene was given back
// then and is being built. Those of its sounds, which play on meanwhile, are not.
namespace reads {

std::mutex g_mutex;
std::condition_variable g_changed;
off_t g_breaksAt = 0;  // from here on a scene.pkg cannot be read; 0 for none
std::string g_hold;  // an item's folder; empty holds none
off_t g_from = 0, g_to = 0;  // where its picture begins, and its sounds after it
int g_held = 0;      // now

void hold(const std::string& item, off_t from = 0, off_t to = 0) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_hold = item;
    g_from = from;
    g_to = to;
    g_changed.notify_all();
}
int held() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_held;
}
// Lets go however the phase ends, or the daemon's threads would never join.
struct Holding {
    explicit Holding(const std::string& item) {
        std::ifstream in(item + "/scene.pkg", std::ios::binary);
        const std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::size_t picture = all.find("TEXV0005"), sound = all.find("WAVEfmt ");
        if (picture == std::string::npos || sound == std::string::npos || sound < picture) {
            wallpaperx::testing::harnessFailure("no picture with a sound after it was found in " + item);
        } else {
            hold(item, static_cast<off_t>(picture), static_cast<off_t>(sound - 8));
        }
    }
    ~Holding() { hold({}); }
};

}  // namespace reads

extern "C" ssize_t pread(int fd, void* buffer, size_t count, off_t offset) {
    static const auto real = reinterpret_cast<ssize_t (*)(int, void*, size_t, off_t)>(::dlsym(RTLD_NEXT, "pread"));
    {
        std::unique_lock<std::mutex> lock(reads::g_mutex);
        if (reads::g_breaksAt != 0 && offset + static_cast<off_t>(count) > reads::g_breaksAt) {
            char link[64], target[4096] = {};
            std::snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
            if (::readlink(link, target, sizeof target - 1) > 0 && std::string(target).ends_with("/scene.pkg")) {
                errno = EIO;
                return -1;
            }
        }
        if (!reads::g_hold.empty() && offset < reads::g_to && offset + static_cast<off_t>(count) > reads::g_from) {
            char link[64], target[4096] = {};
            std::snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
            const std::string file = ::readlink(link, target, sizeof target - 1) > 0 ? target : "";
            const auto wanted = [&] { return !reads::g_hold.empty() && file == reads::g_hold + "/scene.pkg" && pictures() == 0; };
            if (wanted()) {
                ++reads::g_held;
                reads::g_changed.wait(lock, [&] { return !wanted(); });
                --reads::g_held;
            }
        }
    }
    return real(fd, buffer, count, offset);
}

namespace {

constexpr std::size_t kRate = 48000;
constexpr const char* kOurs = "wallpaperx";  // what PipeWire calls a wallpaper's stream
constexpr const char* kScreens[] = {"SND-0", "SND-1"};
constexpr float kLevel = 0.5f;
// Below this nothing sounds.
constexpr float kFaint = 1e-3f;

constexpr std::size_t frames(double seconds) { return static_cast<std::size_t>(seconds * kRate + 0.5); }
double secondsOf(std::size_t n) { return double(n) / kRate; }

// ---- sounds and scenes ----------------------------------------------------------------------------------------

std::string sound(double seconds, float level = kLevel) {
    const std::size_t n = frames(seconds);
    std::string out = "RIFF";
    const auto u16 = [&out](std::uint16_t v) { out += {char(v & 0xff), char(v >> 8)}; };
    we_item::u32(out, uint32_t(36 + n * 8));
    out += "WAVEfmt ";
    we_item::u32(out, 16);
    u16(3);  // floating point
    u16(2);
    we_item::u32(out, kRate);
    we_item::u32(out, kRate * 8);
    u16(8);
    u16(32);
    out += "data";
    we_item::u32(out, uint32_t(n * 8));
    for (std::size_t i = 0; i < n; ++i) {
        we_item::u32(out, std::bit_cast<std::uint32_t>(level));
        we_item::u32(out, std::bit_cast<std::uint32_t>(float(double(level) * double(i) / double(n))));
    }
    return out;
}

// `rest`: members besides, each with a comma before it.
std::string soundLayer(int id, const std::string& name, const char* mode, const std::string& rest = "") {
    return std::format(R"(, {{"id": {}, "name": "{}", "sound": ["sounds/{}.wav"], "playbackmode": "{}"{}}})", id, name, name, mode, rest);
}

struct Scenes {
    explicit Scenes(const fs::path& root) : library(root / "library") {
        ok = library.addAsset("shaders/genericimage2.vert", we_item::kVertex) && library.addAsset("shaders/genericimage2.frag", we_item::kPlain);
    }
    // A scene all over red that grows with its clock, one picture that takes less at a lower texture resolution, and
    // `layers`. `alpha`: that picture's, a script's where one is given. `settings`: as project.json has them.
    std::string write(const std::string& id, const std::string& layers, const we_item::Files& sounds, const std::string& alpha = "1",
                      const std::string& settings = "") const {
        we_item::Files files = {{"shaders/clock.vert", we_item::kVertex},
                                {"shaders/clock.frag", we_item::kClock},
                                {"shaders/plain.vert", we_item::kVertex},
                                {"shaders/plain.frag", we_item::kPlain}};
        we_item::addLayerKind(files, "clock", R"("shader": "clock", "blending": "normal")");
        we_item::addLayerKind(files, "picture", R"("shader": "plain", "blending": "normal", "textures": ["picture"])");
        // In this order, which reads::Holding counts on.
        files.emplace_back("materials/picture.tex", we_item::texture({255, 255, 255, 255}, kPictureSide));
        for (const auto& [name, bytes] : sounds) files.emplace_back("sounds/" + name + ".wav", bytes);
        const std::string objects = R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "100 50"},
            {"id": 2, "image": "models/picture.json", "origin": "10 25 0", "size": "10 10", "alpha": )" + alpha + "}" + layers;
        const std::string project = R"({"type": "scene", "file": "scene.json", "title": "Sounds", "general": {"properties": {)" + settings + "}}}";
        if (library.addItem(id, project, files, we_item::sceneJson(objects))) return library.item(id).string();
        harnessFailure("the scene " + id + " could not be written");
        return {};
    }
    we_item::Library library;
    bool ok = false;
};

std::string script(const char* text) { return nlohmann::json{{"script", text}, {"value", 1}}.dump(); }

// ---- the recording --------------------------------------------------------------------------------------------

// Frames as recorded, `from` the first one's number in the whole recording.
struct Heard {
    std::size_t from = 0;
    std::vector<float> both;
    std::size_t size() const { return both.size() / 2; }
    float level(std::size_t i) const { return both[i * 2]; }
    bool sounds(std::size_t i) const { return std::abs(level(i)) > kFaint; }
    // Which frame of a file of `length` frames this is.
    double place(std::size_t i, std::size_t length) const { return double(both[i * 2 + 1]) / both[i * 2] * double(length); }
    std::size_t longestQuiet() const {
        std::size_t longest = 0, run = 0;
        for (std::size_t i = 0; i < size(); ++i) longest = std::max(longest, run = sounds(i) ? 0 : run + 1);
        return longest;
    }
};

class Tape {
public:
    explicit Tape(OtherPrograms& programs) : m_programs(programs) {}
    bool start() {
        if (!m_programs.start("tape", OtherPrograms::Kind::Records)) return false;
        const std::size_t before = now();
        if (waitFor(10s, [&] { return now() > before; })) return true;
        harnessFailure("the server's output could not be recorded");
        return false;
    }
    std::size_t now() const { return m_programs.recordedFrames(); }
    Heard since(std::size_t from, std::size_t to = SIZE_MAX) const {
        Heard out{from, m_programs.recorded(from)};
        if (to != SIZE_MAX && to - from < out.size()) out.both.resize((to - from) * 2);
        return out;
    }
    // Goes on until the recording has frame `to`; false, as a harness fault, when it does not come to it.
    bool runs(std::size_t to) const {
        if (waitFor(30s + std::chrono::seconds(to / kRate), [&] { return now() >= to; })) return true;
        harnessFailure("the recording stopped");
        return false;
    }
    // The first frame from `from` on that `holds` for `run` frames together.
    template <class Holds>
    std::optional<std::size_t> first(std::size_t from, Holds&& holds, std::size_t run, Millis limit) const {
        std::size_t next = from, so = 0;
        std::optional<std::size_t> found;
        const auto look = [&] {
            const Heard heard = since(next);
            for (std::size_t i = 0; i < heard.size(); ++i) {
                so = holds(heard, i) ? so + 1 : 0;
                if (so >= run) {
                    found = next + i + 1 - run;
                    return true;
                }
            }
            next += heard.size();
            return false;
        };
        const auto deadline = Clock::now() + limit;
        while (!look()) {
            if (Clock::now() >= deadline) return std::nullopt;
            std::this_thread::sleep_for(20ms);
        }
        return found;
    }
    std::optional<std::size_t> sound(std::size_t from, Millis limit = 20s) const {
        return first(from, [](const Heard& h, std::size_t i) { return h.sounds(i); }, 1, limit);
    }
    std::optional<std::size_t> quiet(std::size_t from, Millis limit = 10s, std::size_t run = frames(0.2)) const {
        return first(from, [](const Heard& h, std::size_t i) { return !h.sounds(i); }, run, limit);
    }
    // Settled at `level`.
    std::optional<std::size_t> at(float level, std::size_t from, Millis limit = 10s) const {
        return first(from, [level](const Heard& h, std::size_t i) { return std::abs(h.level(i) - level) < level * 0.02f; }, 480, limit);
    }

private:
    OtherPrograms& m_programs;
};

// `a` - `b` in a file that comes round after `length`, the short way.
double apart(double a, double b, std::size_t length) { return std::remainder(a - b, double(length)); }

// ---- the daemon -----------------------------------------------------------------------------------------------

// A server, what is recorded of it, and a manager with two screens, the first having the focus.
struct Stage {
    explicit Stage(const char* goals) : server(std::in_place, goals) {
        if (!server->ready || !programs.connect() || !tape.start()) return;
        WallpaperManager::Config c = config();
        c.sceneScripts = WALLPAPERX_SCENE_SCRIPTS_PATH;
        c.otherAudioSettle = 300ms;
        desk.emplace(std::move(c));
        desk->screen(0, kScreens[0], kSizes[0]);
        desk->screen(1, kScreens[1], kSizes[1]);
        desk->focus(kScreens[0], ScreenFocus::Desktop);
    }
    explicit operator bool() const { return desk.has_value(); }

    void set(const std::string& scene, int monitor = 0, const WallpaperProperties& properties = {}) {
        desk->manager.requestWallpaper("scene", scene, monitor, properties);
        desk->worker.post(monitor);
    }
    void give(const WallpaperProperties& properties, int monitor = 0) {
        if (desk->manager.setWallpaperProperties(monitor, properties)) desk->worker.post(monitor);
        desk->worker.wake();
    }
    void soundOn(bool on) {
        desk->manager.setSound(on);
        desk->worker.wake();
    }
    MonitorStatus status(int monitor = 0) const {
        const auto monitors = desk->manager.snapshot().monitors;
        const auto it = monitors.find(monitor);
        return it == monitors.end() ? MonitorStatus{} : it->second;
    }

    // In the order they are taken down from last to first.
    std::optional<SoundServer> server;
    OtherPrograms programs;
    Tape tape{programs};
    std::optional<Desk> desk;
};

// SetTextureResolution as DbusService::setTextureResolution() runs it; true once done.
std::future<bool> resolution(Desk& d, const char* action) {
    const auto done = std::make_shared<std::promise<bool>>();
    std::future<bool> answer = done->get_future();
    d.worker.postTask(
        [&d, done, action](RenderWorker::TaskState state) {
            bool ok = state == RenderWorker::TaskState::Run;
            std::vector<int> redraw;
            try {
                if (ok) d.manager.setTextureResolution(action, redraw, d.worker.otherWork());
            } catch (const std::exception& e) {
                std::fprintf(stderr, "  %s: %s\n", action, e.what());
                ok = false;
            }
            for (const int id : redraw) d.worker.post(id);
            done->set_value(ok);
        },
        RenderWorker::kEveryScreen);
    return answer;
}
// Whether the scene was built anew, with its picture's sides `side`.
bool builtAnew(std::future<bool> answer, uint32_t side) {
    if (answer.wait_for(60s) == std::future_status::ready && answer.get() && waitFor(10s, [&] { return imagesOf({side, side}) == 1; })) return true;
    harnessFailure("the change of texture resolution did not build the scene anew");
    return false;
}

// ---- the goals ------------------------------------------------------------------------------------------------

// GOAL (P4.695, P4.701): a sound that loops does so without a gap, one that plays once is whole and then silent, one at random comes
//       again after its least time and before its most, one that starts silent is not heard; and each begins with its file's
//       first sample at full strength.
// WHY-THIS-SHAPE: the frames just before and after each end of the loop are looked at, not the whole for gaps: a cycle this
//       host misses leaves a hole anywhere, and is not what is asked. The silent one is as loud as the other, so it would show
//       in the level. The random sound's pauses are held to 0.6 s past the most, as the round that begins it may be late.
// CONTROL: control_batch.sh 2026-12-26 (T82b), software driver, each alone, restored green, --phase kinds:
//       backend/daemon/we_render/scene_sounds.cpp step() never giving a loop to the decoder (k_seam) -> "FAIL: a looping sound
//       goes from its last sample to its first without a gap"; the constructor starting a silent one too (k_silent) -> "...
//       that starts silent is not heard"; step() taking single as loop (k_once) -> "... is heard whole, and then no more"; the
//       least pause a fifth (k_least), or three times the most (k_most) -> "... is silent for its least to its most time in
//       between". renderer/audio/audio_output.cpp begin() fading every start in (k_fade) -> "... is heard from its first
//       sample, at full strength" for all three.
// COVERAGE-ASSERT: at least two ends of the loop and four pauses are looked at.
void kinds(const Scenes& w) {
    const char* kGoals = "P4.695, P4.701 (how a scene's sounds play)";
    constexpr std::size_t kLoop = frames(1), kOnce = frames(0.5), kShort = frames(0.2);
    Stage s(kGoals);
    if (!s) return;
    const auto fromStart = [&](const Heard& h, std::size_t length, const char* what) {
        const double place = h.place(0, length);
        std::printf("  %s: first sample %.4f loud, place %.2f\n", what, h.level(0), place);
        check(std::abs(place) < 0.5 && std::abs(h.level(0) - kLevel) < 0.005f, std::string(what) + " is heard from its first sample, at full strength");
    };

    s.set(w.write("701", soundLayer(10, "loop", "loop") + soundLayer(11, "silent", "loop", R"(, "startsilent": true)"),
                  {{"loop", sound(1)}, {"silent", sound(1)}}));
    if (!drawn(*s.desk, {0}, kGoals)) return;
    auto began = s.tape.sound(0);
    if (!began || !s.tape.runs(*began + frames(3.2))) return check(false, "a looping sound is heard");
    Heard h = s.tape.since(*began, *began + frames(3.2));
    fromStart(h, kLoop, "a looping sound");
    int ends = 0, seamless = 0;
    bool others = false;
    for (std::size_t i = 1; i < h.size(); ++i) {
        if (h.sounds(i) && std::abs(h.level(i) - kLevel) > 0.005f) others = true;
        if (!h.sounds(i) || h.place(i, kLoop) > double(kLoop) / 2) continue;
        // The last frame heard before this one was near the end.
        std::size_t last = i - 1;
        while (last > 0 && !h.sounds(last)) --last;
        if (h.place(last, kLoop) < double(kLoop) / 2) continue;
        ++ends;
        std::printf("  the loop's end: %.2f, then after %zu frames %.2f\n", h.place(last, kLoop), i - last - 1, h.place(i, kLoop));
        seamless += i - last == 1 && std::abs(h.place(last, kLoop) - double(kLoop - 1)) < 0.5 && std::abs(h.place(i, kLoop)) < 0.5 ? 1 : 0;
    }
    check(ends >= 2 && seamless == ends, "a looping sound goes from its last sample to its first without a gap");
    check(!others, "a sound that starts silent is not heard");

    // Each scene after one without sound, whose end would else lie over the beginning looked at.
    const std::string still = w.write("700", "", {});
    const auto cleared = [&]() -> std::optional<std::size_t> {
        const std::size_t mark = s.tape.now();
        s.set(still);
        return s.tape.quiet(mark);
    };
    if (!cleared()) return check(false, "a scene without sounds is silent");
    std::size_t mark = s.tape.now();
    s.set(w.write("702", soundLayer(10, "once", "single"), {{"once", sound(0.5)}}));
    began = s.tape.sound(mark);
    if (!began || !s.tape.runs(*began + frames(2.5))) return check(false, "a sound that plays once is heard");
    h = s.tape.since(*began, *began + frames(2.5));
    fromStart(h, kOnce, "a sound that plays once");
    std::size_t last = h.size() - 1, count = 0;
    while (last > 0 && !h.sounds(last)) --last;
    for (std::size_t i = 0; i < h.size(); ++i) count += h.sounds(i) ? 1 : 0;
    std::printf("  once: %zu of %zu frames heard, the last at %.2f\n", count, kOnce, h.place(last, kOnce));
    check(count == kOnce && std::abs(h.place(last, kOnce) - double(kOnce - 1)) < 0.5, "a sound that plays once is heard whole, and then no more");

    if (!cleared()) return check(false, "a scene without sounds is silent");
    mark = s.tape.now();
    s.set(w.write("703", soundLayer(10, "random", "random", R"(, "mintime": 0.5, "maxtime": 0.8)"), {{"random", sound(0.2)}}));
    std::vector<double> pauses;
    std::optional<std::size_t> ended;
    for (int i = 0; i < 5; ++i) {
        const auto next = s.tape.sound(ended.value_or(mark));
        if (!next) return check(false, "a sound that plays at random is heard again and again");
        if (ended) pauses.push_back(secondsOf(*next - *ended));
        if (!s.tape.runs(*next + kShort)) return;
        if (i == 0) fromStart(s.tape.since(*next, *next + kShort), kShort, "a sound that plays at random");
        ended = s.tape.quiet(*next, 10s, frames(0.05));
        if (!ended) return check(false, "a sound that plays at random ends");
    }
    for (const double pause : pauses) std::printf("  silent for %.3f s\n", pause);
    check(pauses.size() == 4 && std::ranges::all_of(pauses, [](double p) { return p > 0.44 && p < 1.4; }),
          "a sound that plays at random is silent for its least to its most time in between");
}

// GOAL (P4.696, P4.715): a scene's sound goes on where it stood after a pause, as far on as the time that passed after a mute, and unmoved
//       while its scene is built anew; set anew, or after a Reset of one that saves something, it begins at its beginning.
// WHY-THIS-SHAPE: places are read off the samples to either side of each silence, and the time between them off the recording. Within
//       0.25 s: every wrong place there is lies a second or more away.
// CONTROL: control_batch.sh 2026-12-26 (T82b), software driver, each alone, restored green, --phase goesOn:
//       backend/daemon/we_render/scene_sounds.cpp sound() beginning at 0 (g_pause) -> "FAIL: a paused scene's sound goes on
//       where it stood"; advance() holding what plays while nobody hears it (g_mute) -> "... is as far on as the time that
//       passed" alone. backend/daemon/wallpaper_manager_scenes.cpp changeTexturesLocked() leaving the sounds behind (g_built, again 2026-12-30, T89b)
//       -> "... goes on where it is to be while its scene is built anew"; startSoundsOverLocked() keeping them (g_anew, again 2026-12-27,
//       T85b, as g_pause, g_mute and g_built) -> "a scene set anew begins its sound at its beginning"; restartForgottenScenesLocked() there leaving the
//       sounds (g_reset, T85b) -> "after a Reset a scene that saves something begins its sound at its beginning".
void goesOn(const Scenes& w) {
    const char* kGoals = "P4.696 (where a scene's sound goes on)";
    constexpr double kSong = 15;
    constexpr std::size_t kLength = frames(kSong);
    constexpr double kNear = 0.25 * kRate;
    Stage s(kGoals);
    if (!s) return;
    const std::string scene = w.write("710", soundLayer(10, "song", "loop"), {{"song", sound(kSong)}},
                                      script("export function update(value) { localStorage.set('a', 1); return value; }"));
    s.set(scene);
    if (!drawn(*s.desk, {0}, kGoals)) return;
    const auto began = s.tape.sound(0);
    if (!began || !s.tape.runs(*began + frames(1.5))) return check(false, "the scene's sound is heard");

    // The frame a silence begins and the next one heard after `end`, with their places.
    struct Silence {
        std::size_t from, to;
        double before, after;
    };
    const auto silence = [&](const std::string& what, const std::function<void()>& begin, const std::function<void()>& end) -> std::optional<Silence> {
        const std::size_t mark = s.tape.now();
        begin();
        const auto from = s.tape.quiet(mark);
        if (!from) return check(false, what + ": the sound falls silent"), std::nullopt;
        if (!s.tape.runs(*from + frames(1.5))) return std::nullopt;
        const std::size_t asked = s.tape.now();
        if (s.tape.since(*from, asked).longestQuiet() < asked - *from) return check(false, what + ": the sound stays silent"), std::nullopt;
        end();
        const auto to = s.tape.sound(asked);
        if (!to || !s.tape.runs(*to + 1)) return check(false, what + ": the sound is heard again"), std::nullopt;
        const Silence out{*from, *to, s.tape.since(*from - 1).place(0, kLength), s.tape.since(*to).place(0, kLength)};
        std::printf("  %s: at %.3f s, silent for %.3f s, then at %.3f s\n", what.c_str(), out.before / kRate, secondsOf(out.to - out.from), out.after / kRate);
        return out;
    };
    const auto paused = silence("paused", [&] { s.give({{"paused", true}}); }, [&] { s.give({}); });
    if (paused) check(std::abs(apart(paused->after, paused->before, kLength)) < kNear, "a paused scene's sound goes on where it stood");
    const auto muted = silence("muted", [&] { s.soundOn(false); }, [&] { s.soundOn(true); });
    if (muted) {
        check(std::abs(apart(muted->after, muted->before + double(muted->to - muted->from), kLength)) < kNear,
              "a scene muted and heard again is as far on as the time that passed");
    }

    const auto steady = s.tape.at(kLevel, s.tape.now());
    if (!steady || !builtAnew(resolution(*s.desk, "high_performance"), kPictureSide / 2)) return check(steady.has_value(), "the sound is heard before the change");
    const auto after = s.tape.at(kLevel, s.tape.now() + frames(0.3));
    if (!after) return check(false, "the sound is heard once the scene was built anew");
    const double then = s.tape.since(*steady).place(0, kLength), now = s.tape.since(*after).place(0, kLength);
    std::printf("  built anew: from %.3f s to %.3f s in %.3f s\n", then / kRate, now / kRate, secondsOf(*after - *steady));
    check(std::abs(apart(now, then + double(*after - *steady), kLength)) < kNear, "the sound goes on where it is to be while its scene is built anew");

    // Each finds a place before the one of the frame heard before it: the new beginning.
    const auto beginsAnew = [&](double had, const std::function<void()>& how, const char* what) -> std::optional<std::size_t> {
        const std::size_t mark = s.tape.now();
        if (had + double(3 * kRate) > double(kLength)) return harnessFailure("the song is too near its end to tell a new beginning from it"), std::nullopt;
        how();
        const auto anew = s.tape.first(mark, [&](const Heard& h, std::size_t i) { return h.sounds(i) && h.place(i, kLength) < had - kRate; }, 1, 10s);
        const double at = anew ? s.tape.since(*anew).place(0, kLength) : double(kLength);
        std::printf("  %s: at %.3f s\n", what, at / kRate);
        check(at < 0.05 * kRate, what);
        return anew;
    };
    const auto anew = beginsAnew(now, [&] { s.set(scene); }, "a scene set anew begins its sound at its beginning");
    if (!anew || !s.tape.runs(*anew + frames(2.5))) return;
    beginsAnew(2.5 * kRate, [&] {
        std::vector<int> redraw;
        s.desk->manager.forgetSceneData(scene, kScreens[0], redraw);
        for (const int id : redraw) s.desk->worker.post(id);
    }, "after a Reset a scene that saves something begins its sound at its beginning");
}

// GOAL (P4.697): two screens show one item, each in a session of its own and at a volume of its own: moving the focus between them, the
//       sound goes on in the same place, without quiet, at the volume of the screen it moves to.
// WHY-THIS-SHAPE: another setting of the scene gives the second screen a session of its own, begun 1.5 s later: that its picture is
//       as much behind shows its clock is its own. Set with the same settings, both would start over together. As a desktop
//       reports it, one screen has lost the focus a moment before the other has it. Quiet at a move is let pass for two of the
//       eight, as a cycle this host misses is quiet too; a sound that ends with its screen's focus is quiet at each.
// CONTROL: control_batch.sh 2026-12-26 (T82b), software driver, each alone, restored green, --phase focusMoves:
//       backend/daemon/wallpaper_manager_scenes.cpp takeSoundsLocked() not going on from the other session (f_place) -> "FAIL:
//       the focus moved, the sound goes on in the same place"; settleHeardSceneLocked() hearing no screen between the two
//       reports (f_quiet) -> "... goes on without quiet"; every volume 1 (f_volume) -> "... is as loud as the other screen has
//       it". A new stream begun in the old one's place while that fades is not red: it is not heard.
// COVERAGE-ASSERT: eight moves, and more than 2 s of samples whose place is looked at.
void focusMoves(const Scenes& w) {
    const char* kGoals = "P4.697 (the focus moves between two screens of one item)";
    constexpr double kSong = 20;
    constexpr std::size_t kLength = frames(kSong);
    constexpr int kMoves = 8;
    Stage s(kGoals);
    if (!s) return;
    const std::string scene = w.write("720", soundLayer(10, "song", "loop"), {{"song", sound(kSong)}}, "1",
                                      R"("other": {"type": "bool", "value": false})");
    const WallpaperProperties half = {{"volume", 0.5}, {"scene.other", true}};
    const float gains[] = {1, wallpaperx::wallpaperVolume(half)};
    s.set(scene);
    if (!drawn(*s.desk, {0}, kGoals)) return;
    const auto began = s.tape.sound(0);
    if (!began || !s.tape.runs(*began + frames(1.5))) return check(false, "the first screen's sound is heard");
    s.set(scene, 1, half);
    if (!drawn(*s.desk, {1}, kGoals)) return;
    const auto one = s.desk->hand(0, ":1.301", true).centre, other = s.desk->hand(1, ":1.302", true).centre;
    if (!one || !other) return notVerified(kGoals, "the pictures handed out cannot be read here");
    std::printf("  the screens' pictures: red %d and %d\n", int(one->r), int(other->r));
    if (int(one->r) - int(other->r) < 20) return harnessFailure("the two screens share one session, which this phase is not about");

    const auto start = s.tape.at(kLevel, s.tape.now());
    if (!start) return check(false, "the first screen's sound is heard beside the second");
    int unbroken = 0;
    bool loud = true;
    for (int i = 1; i <= kMoves; ++i) {
        const std::size_t mark = s.tape.now();
        s.desk->focus(kScreens[1 - i % 2], ScreenFocus::None);
        std::this_thread::sleep_for(60ms);
        s.desk->focus(kScreens[i % 2], ScreenFocus::Desktop);
        const auto settled = s.tape.at(kLevel * gains[i % 2], mark);
        if (!settled) {
            loud = false;
            break;
        }
        if (!s.tape.runs(*settled + frames(0.3))) return;
        const std::size_t quiet = s.tape.since(mark, *settled + frames(0.3)).longestQuiet();
        std::printf("  move %d: loud as it should be after %.0f ms, %zu frames of quiet\n", i, secondsOf(*settled - mark) * 1000, quiet);
        unbroken += quiet <= 48 ? 1 : 0;
    }
    check(loud, "the focus moved, the sound is as loud as the other screen has it");
    check(!loud || unbroken >= kMoves - 2, "the focus moved, the sound goes on without quiet");
    const Heard h = s.tape.since(*start);
    double most = 0;
    std::size_t looked = 0;
    for (std::size_t i = 0; i < h.size(); ++i) {
        if (!h.sounds(i)) continue;
        ++looked;
        const double off = std::abs(apart(h.place(i, kLength), h.place(0, kLength) + double(i), kLength));
        if (off >= 0.1 * kRate && most < 0.1 * kRate) std::printf("  at frame %zu the place is %.0f, %.0f before\n", i, h.place(i, kLength), h.place(i - 1, kLength));
        most = std::max(most, off);
    }
    std::printf("  %zu frames looked at, at most %.1f ms from where they are to be\n", looked, most / kRate * 1000);
    check(looked > frames(2) && most < 0.1 * kRate, "the focus moved, the sound goes on in the same place");
}

// GOAL (P4.698): sound off, a volume of zero, a maximized window and another application's sound each silence a scene, with no stream of
//       ours running on the server, also where that comes while the scene is being built anew, and once it is; and it is heard
//       again when they end.
// WHY-THIS-SHAPE: the build is held at its read of the picture, the scene before it given back, until the silence was judged, so that is
//       known to have come in the middle, however fast the host is. Only a smaller resolution gives the scene back first. The recording alone would not show a stream that sends silence, nor the server alone what is heard.
// CONTROL: control_batch.sh 2026-12-26 (T82b), software driver, each alone, restored green, --phase silences:
//       backend/daemon/wallpaper_manager_scenes.cpp settleHeardSceneLocked() taking every scene as heard (s_heard) -> red for
//       sound off, the window and the other application, a volume never 0 (s_volume) -> for that one, each at rest, "... while
//       it is being built anew, and nothing is sent" and "... keeps a scene silent once it was built anew"; not seeing to the
//       sounds only a build holds (s_built) -> all four, only from the build on. backend/daemon/we_render/scene_sounds.cpp
//       advance() turning a stream down to 0 instead of stopping it (s_sent) -> all twelve, quiet but with a stream running;
//       never hearing a scene again (s_back) -> "FAIL: sound off over, the scene is heard again".
void silences(const Scenes& w) {
    const char* kGoals = "P4.698 (what silences a scene)";
    Stage s(kGoals);
    if (!s) return;
    Desk& d = *s.desk;
    const std::string scene = w.write("730", soundLayer(10, "song", "loop"), {{"song", sound(4)}});
    d.manager.setOtherAppAudio("mute");
    d.worker.wake();
    s.set(scene);
    if (!drawn(d, {0}, kGoals)) return;
    if (!s.tape.sound(0)) return check(false, "the scene's sound is heard before anything silences it");
    struct Way {
        const char* name;
        std::function<void()> begins, ends;
    };
    const Way ways[] = {
        {"sound off", [&] { s.soundOn(false); }, [&] { s.soundOn(true); }},
        {"a volume of zero", [&] { s.give({{"volume", 0.0}}); }, [&] { s.give({}); }},
        {"a maximized window", [&] { d.focus(kScreens[0], ScreenFocus::Window, true); }, [&] { d.focus(kScreens[0], ScreenFocus::Desktop); }},
        {"another application's sound", [&] { s.programs.start("player"); }, [&] { s.programs.end("player"); }},
    };
    const auto silent = [&](std::size_t from) {
        const bool quiet = s.tape.quiet(from).has_value(), none = waitFor(5s, [&] { return s.programs.running(kOurs) == 0; });
        if (!quiet || !none) std::fprintf(stderr, "  %s, %d streams of ours run\n", quiet ? "quiet" : "it sounds", s.programs.running(kOurs));
        return quiet && none;
    };
    for (const Way& way : ways) {
        const std::string name = way.name;
        std::size_t mark = s.tape.now();
        way.begins();
        check(silent(mark), name + " silences a scene, and nothing is sent");
        mark = s.tape.now();
        way.ends();
        if (!s.tape.sound(mark)) return check(false, name + " over, the scene is heard again");

        std::future<bool> built;
        {
            const reads::Holding slow(scene);
            built = resolution(d, "high_performance");
            if (!waitFor(20s, [] { return reads::held() > 0; })) return harnessFailure("the scene was not given back and built from its item again");
            mark = s.tape.now();
            way.begins();
            check(silent(mark), name + " silences a scene while it is being built anew, and nothing is sent");
            if (reads::held() == 0) return harnessFailure("the build was not held while the silence was judged");
        }
        if (!builtAnew(std::move(built), kPictureSide / 2)) return;
        mark = s.tape.now();
        if (!d.moves(0) || !s.tape.runs(mark + frames(0.4))) return;
        check(s.tape.since(mark).longestQuiet() == s.tape.since(mark).size() && s.programs.running(kOurs) == 0,
              name + " keeps a scene silent once it was built anew");
        mark = s.tape.now();
        way.ends();
        if (!s.tape.sound(mark)) return check(false, name + " over, the scene built anew is heard again");
        // Whole again, for the next.
        if (!builtAnew(resolution(d, "high_quality"), kPictureSide)) return;
    }
}

// GOAL (P4.699): a sound file that is missing, empty or damaged, or that breaks while it plays, is told; the scene is drawn and its other sounds play.
// WHY-THIS-SHAPE: each kind also in a scene of its own, as what is told of three is one sentence. The good sound has another level in
//       every scene, so that it is that scene's. That sentence is what the user reads.
// CONTROL: control_batch.sh 2026-12-26 (T82b), software driver, each alone, restored green, --phase badFiles:
//       backend/daemon/we_render/scene_sounds.cpp openFiles() not telling (b_told) -> "FAIL: a scene with one missing [,
//       empty, damaged, with all three] says that a sound cannot be played"; passing the fault on (b_drawn) -> "... is drawn"
//       and "the good sound of a scene with ... plays"; sound() not telling one that fails later (b_later) -> "... is told
//       from then on"; giving up every sound then (b_others) -> "... ends, and the good one plays on".
void badFiles(const Scenes& w) {
    const char* kGoals = "P4.699 (sound files that cannot be played)";
    Stage s(kGoals);
    if (!s) return;
    const char* const kTold = "some of its sounds cannot be played";
    std::string damaged = sound(0.5);
    std::fill(damaged.begin() + 12, damaged.end(), char(0x5a));
    const std::string layers[] = {soundLayer(10, "missing", "loop"), soundLayer(11, "empty", "loop"), soundLayer(12, "damaged", "loop")};
    const we_item::Files files = {{"empty", ""}, {"damaged", damaged}};
    const char* kinds[] = {"missing", "empty", "damaged"};
    for (int i = 0; i <= 3; ++i) {
        const std::string what = i == 3 ? "with all three" : std::string("with one ") + kinds[i];
        const float level = 0.5f - 0.1f * float(i);
        we_item::Files all = files;
        all.emplace_back("good", sound(0.5, level));
        const std::string bad = i == 3 ? layers[0] + layers[1] + layers[2] : layers[i];
        const std::string scene = w.write(std::to_string(740 + i), bad + soundLayer(20, "good", "loop"), all);
        const std::size_t mark = s.tape.now();
        s.set(scene);
        if (i == 0 && !drawn(*s.desk, {0}, kGoals)) return;
        check(s.tape.at(level, mark, 20s).has_value(), "the good sound of a scene " + what + " plays");
        const bool shown = waitFor(10s, [&] { return s.status().path == scene && s.status().scene; });
        check(shown && s.desk->moves(0) && s.status().lastError.empty(), "a scene " + what + " is drawn");
        const std::string told = shown ? s.status().scene->partlySupported : "(no scene)";
        std::printf("  %s: \"%s\"\n", what.c_str(), told.c_str());
        check(told.find(kTold) != std::string::npos, "a scene " + what + " says that a sound cannot be played");
    }

    // One that breaks while it plays: from its middle on the disk gives no more of it. It lies last in the package but for scene.json.
    const std::string scene = w.write("744", soundLayer(10, "good", "loop") + soundLayer(11, "long", "loop"),
                                      {{"good", sound(0.5, 0.25f)}, {"long", sound(8, 0.35f)}});
    const std::size_t mark = s.tape.now();
    s.set(scene);
    const auto both = s.tape.at(0.6f, mark, 20s);
    if (!both) return check(false, "the good sound and the long one play together");
    const bool before = s.status().scene && s.status().scene->partlySupported.empty();
    struct Breaking {
        explicit Breaking(off_t at) {
            std::lock_guard<std::mutex> lock(reads::g_mutex);
            reads::g_breaksAt = at;
        }
        ~Breaking() {
            std::lock_guard<std::mutex> lock(reads::g_mutex);
            reads::g_breaksAt = 0;
        }
    };
    const Breaking breaking(static_cast<off_t>(fs::file_size(fs::path(scene) / "scene.pkg") - frames(4) * 8));
    const auto alone = s.tape.at(0.25f, *both, 20s);
    check(alone.has_value() && s.tape.runs(*alone + frames(1.2)) && s.tape.since(*alone, *alone + frames(1.2)).longestQuiet() < frames(0.1),
          "a sound broken while it plays ends, and the good one plays on");
    check(before && waitFor(10s, [&] { return s.status().scene && s.status().scene->partlySupported.find(kTold) != std::string::npos; }),
          "a sound broken while it plays is told from then on");
    check(s.desk->moves(0), "the scene of a sound broken while it plays goes on");
}

// GOAL (P4.700): a scene's script starts a sound, pauses it, goes on with it where it stood, sees when it is over and stops it, and sets
//       its volume; a setting of the wallpaper sets one too.
// WHY-THIS-SHAPE: the settings are the buttons the script is worked by. That it sees the end is heard: it starts the next sound then,
//       and not at the pause or the stop, which it leaves out itself. The pause comes a second into the sound.
// CONTROL: control_batch.sh 2026-12-26 (T82b), software driver, each alone, restored green, --phase scripts:
//       backend/daemon/we_scripts/script_library.js class Sound: play() starting nothing (p_start) -> "FAIL: a script starts a
//       sound"; pause() (p_pause) and stop() (p_stop) doing nothing -> "a script pauses a sound", "a script stops a sound";
//       play() after a pause starting over (p_goon) -> "... goes on with a sound where it paused it".
//       backend/daemon/we_render/scene_sounds.cpp sound() beginning a second in (p_begin) -> "a sound a script starts begins
//       at its beginning"; tell() never saying Ended (p_end) -> "a script sees when a sound is over, and starts the next";
//       step() ending a sound at 2 s (p_early) -> "... no sooner than it is over"; the volume not followed from scripts
//       (p_volume) -> "a script sets a sound's volume"; apply() taking no setting (p_setting) -> "a setting sets a sound's
//       volume".
void scripts(const Scenes& w) {
    const char* kGoals = "P4.700 (a script and its sounds)";
    constexpr std::size_t kSong = frames(4), kNext = frames(0.5);
    constexpr float kNextLevel = 0.4f;
    Stage s(kGoals);
    if (!s) return;
    const std::string scene = w.write("750", soundLayer(10, "song", "single", R"(, "startsilent": true)") +
                                                 soundLayer(11, "next", "single", R"(, "startsilent": true, "volume": {"user": "loud", "value": 1})"),
                                      {{"song", sound(4)}, {"next", sound(0.5, kNextLevel)}}, script(R"(
let idle = true, played = false;
export function applyUserProperties(changed) {
    const song = thisScene.getLayer('song');
    if (changed.play || changed.again) { song.play(); idle = false; }
    if (changed.half) song.volume = 0.5;
    if (changed.hold) { song.pause(); idle = true; }
    if (changed.goon) { song.play(); idle = false; }
    if (changed.stop) { song.stop(); idle = true; }
}
export function update(value) {
    const plays = thisScene.getLayer('song').isPlaying();
    if (played && !plays && !idle) { idle = true; thisScene.getLayer('next').play(); }
    played = plays;
    return value;
}
)"), R"("play": {"type": "bool", "value": false}, "again": {"type": "bool", "value": false}, "half": {"type": "bool", "value": false}, "hold": {"type": "bool", "value": false},
     "goon": {"type": "bool", "value": false}, "stop": {"type": "bool", "value": false}, "loud": {"type": "slider", "value": 1, "min": 0, "max": 1})");
    WallpaperProperties given;
    const auto press = [&](const char* button, wallpaperx::PropertyValue value = true) {
        given[std::string("scene.") + button] = value;
        s.give(given);
    };
    s.set(scene);
    if (!drawn(*s.desk, {0}, kGoals)) return;
    std::size_t mark = s.tape.now();
    if (!s.tape.runs(mark + frames(0.4))) return;
    if (s.tape.since(0).longestQuiet() != s.tape.since(0).size() && s.tape.sound(0, 0ms)) return check(false, "nothing sounds before the script starts it");

    press("play");
    const auto began = s.tape.sound(mark, 10s);
    if (!began) return check(false, "a script starts a sound");
    check(std::abs(s.tape.since(*began).place(0, kSong)) < 0.5, "a sound a script starts begins at its beginning");
    press("half");
    check(s.tape.at(kLevel / 2, *began).has_value(), "a script sets a sound's volume");
    // Far enough on that its beginning is another place.
    if (!s.tape.runs(*began + frames(1))) return;
    mark = s.tape.now();
    press("hold");
    const auto held = s.tape.quiet(mark, 3s);
    if (!held || *held - *began > kSong - frames(0.5)) return check(false, "a script pauses a sound");
    if (!s.tape.runs(*held + frames(0.6))) return;
    mark = s.tape.now();
    press("goon");
    const auto on = s.tape.sound(mark, 10s);
    if (!on || !s.tape.runs(*on + 1)) return check(false, "a script goes on with a sound it paused");
    const double before = s.tape.since(*held - 1).place(0, kSong), after = s.tape.since(*on).place(0, kSong);
    std::printf("  paused at %.3f s, went on at %.3f s\n", before / kRate, after / kRate);
    check(std::abs(after - before) < 0.25 * kRate, "a script goes on with a sound where it paused it");
    press("loud", 0.5);

    // The next sound: half as loud as its file, which nothing else here is.
    const auto next = s.tape.at(kNextLevel / 2, *on);
    if (!next) {
        const bool heard = s.tape.first(*on, [&](const Heard& h, std::size_t i) { return std::abs(h.level(i) - kNextLevel) < 0.005f; }, 480, 0ms).has_value();
        return check(false, heard ? "a setting sets a sound's volume" : "a script sees when a sound is over, and starts the next");
    }
    std::printf("  the next one began %.3f s after the first went on at %.3f s of 4\n", secondsOf(*next - *on), after / kRate);
    check(std::abs(s.tape.since(*next).place(0, kNext)) < 480 && secondsOf(*next - *on) > 4 - after / kRate - 0.1, "a script sees a sound's end no sooner than it is over");

    const auto over = s.tape.quiet(*next);
    if (!over) return check(false, "the next sound ends");
    mark = s.tape.now();
    press("again");
    const auto again = s.tape.sound(mark, 10s);
    if (!again) return check(false, "a script starts a sound again");
    press("stop");
    const auto stopped = s.tape.quiet(*again, 10s);
    if (!stopped || !s.tape.runs(*stopped + frames(1))) return check(false, "a script stops a sound");
    const Heard rest = s.tape.since(*stopped, *stopped + frames(1));
    check(*stopped - *again < kSong - frames(0.5) && rest.longestQuiet() == rest.size(), "a script stops a sound");
}

// GOAL (P4.702): the sound server gone and another in its place, a scene's sound is heard again, and goes on where it was.
// WHY-THIS-SHAPE: "where it was" is anywhere between where it was last heard and that plus the time that passed, as the scene goes on
//       meanwhile: 2.5 s and more from the beginning, where a daemon that starts over is.
// CONTROL: control_batch.sh 2026-12-26 (T82b), software driver, each alone, restored green, --phase serverBack:
//       renderer/audio/audio_output.cpp begin() going on from where the sound was last begun (v_place) -> "FAIL: ..., a
//       scene's sound goes on where it was"; service() never trying a lost stream again (v_back) -> "..., a scene's sound is
//       heard again".
void serverBack(const Scenes& w) {
    const char* kGoals = "P4.702 (the sound server started again)";
    constexpr double kSong = 40;
    constexpr std::size_t kLength = frames(kSong);
    Stage s(kGoals);
    if (!s) return;
    s.set(w.write("760", soundLayer(10, "song", "loop"), {{"song", sound(kSong)}}));
    if (!drawn(*s.desk, {0}, kGoals)) return;
    const auto began = s.tape.sound(0);
    if (!began || !s.tape.runs(*began + frames(2.5))) return check(false, "the scene's sound is heard");
    const auto from = Clock::now();
    const std::size_t before = s.tape.now();
    const double was = s.tape.since(before - 1).place(0, kLength) / kRate;
    s.programs.disconnect();
    s.server.reset();
    std::this_thread::sleep_for(500ms);
    s.server.emplace(kGoals);
    if (!s.server->ready || !s.programs.connect() || !s.tape.start()) return;
    // What the old server played last may still have come after `before`.
    const std::size_t mark = s.tape.now();
    const auto back = s.tape.sound(mark, 30s);
    if (!back) return check(false, "the sound server started again, a scene's sound is heard again");
    const double passed = std::chrono::duration<double>(Clock::now() - from).count();
    const double at = s.tape.since(*back).place(0, kLength) / kRate;
    std::printf("  at %.3f s before, at %.3f s once heard again, %.3f s later\n", was, at, passed);
    check(at > was - 0.25 && at < was + passed + 0.25, "the sound server started again, a scene's sound goes on where it was");
}

}  // namespace

int main() {
    g_testName = "scene_sound_test";
    if (!listingPhasesOnly()) {
        if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    }
    ScratchDir scratch("scene-sound");
    const ScratchStateHome stateHome;
    const Scenes w(scratch.path());
    if (!scratch.ok() || !stateHome.ok() || !w.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else {
        if (phaseSelected("kinds")) guardedPhase("kinds", [&] { kinds(w); });
        if (phaseSelected("goesOn")) guardedPhase("goesOn", [&] { goesOn(w); });
        if (phaseSelected("focusMoves")) guardedPhase("focusMoves", [&] { focusMoves(w); });
        if (phaseSelected("silences")) guardedPhase("silences", [&] { silences(w); });
        if (phaseSelected("badFiles")) guardedPhase("badFiles", [&] { badFiles(w); });
        if (phaseSelected("scripts")) guardedPhase("scripts", [&] { scripts(w); });
        if (phaseSelected("serverBack")) guardedPhase("serverBack", [&] { serverBack(w); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in scene_sound_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
