// SPDX-License-Identifier: GPL-3.0-or-later

// What Plasma's settings page is told of a screen's wallpaper (goals S15.1410 to S15.1418, S15.1500 to S15.1502):
// /wallpaper?output=NAME, its title, its picture, what a bad, slow or changed preview does to it, and from which picture of the
// desktop's on it is this wallpaper's. Then the pictures and titles of songs, which the same picture helper and the same
// cleaning give.
//
// In process: the manager and its HTTP server, with the real picture helper. Nothing is drawn but the one unreadable
// wallpaper of `kinds` and the few of `drawnFrom`. A preview that takes long is a helper of this test's own started in its place, see spawns.
// stopDuringPreview drives a copy of the real daemon, beside a helper that never answers.

#include "daemon/http_server.h"
#include "daemon/media_watch.h"
#include "daemon/wallpaper_manager.h"
#include "tests/client/daemon_client.h"
#include "tests/client/http_probe.h"
#include "tests/client/scratch_dir.h"
#include "tests/manager_output.h"
#include "tests/private_test_bus.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <nlohmann/json.hpp>
#include <sdbus-c++/sdbus-c++.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include <stb_image_write.h>
#pragma GCC diagnostic pop

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using wallpaperx::HttpServer;
using wallpaperx::MediaWatch;
using wallpaperx::WallpaperManager;
namespace fs = std::filesystem;
using Steady = std::chrono::steady_clock;

// The picture helpers this process starts: counted, replaced by a program that does nothing for ten minutes while `hold`
// is on, or followed by `after`, once.
namespace spawns {
std::atomic<int> g_started{0};
std::atomic<bool> g_hold{false};
std::mutex g_mutex;
std::function<void()> g_after;
}  // namespace spawns

extern "C" int posix_spawn(pid_t* pid, const char* path, const posix_spawn_file_actions_t* actions,
                           const posix_spawnattr_t* attributes, char* const argv[], char* const envp[]) {
    using Fn = decltype(&::posix_spawn);
    static const Fn real = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "posix_spawn"));
    if (std::string_view(path).ends_with("/wallpaperx-album-picture")) {
        spawns::g_started.fetch_add(1);
        if (spawns::g_hold.load()) {
            char name[] = "sleep", time[] = "600";
            char* const sleeps[] = {name, time, nullptr};
            return real(pid, "/usr/bin/sleep", actions, attributes, sleeps, envp);
        }
        const int status = real(pid, path, actions, attributes, argv, envp);
        const std::function<void()> after = [] {
            const std::lock_guard<std::mutex> lock(spawns::g_mutex);
            return std::exchange(spawns::g_after, nullptr);
        }();
        if (after) after();
        return status;
    }
    return real(pid, path, actions, attributes, argv, envp);
}

// Seconds the steady clock is ahead, so that a wait of the daemon's is over without being waited for.
std::atomic<int> g_clockAhead{0};
extern "C" int clock_gettime(clockid_t clock, struct timespec* at) noexcept {
    using Fn = int (*)(clockid_t, struct timespec*);
    static const Fn real = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "clock_gettime"));
    const int status = real(clock, at);
    if (status == 0 && clock == CLOCK_MONOTONIC) at->tv_sec += g_clockAhead.load(std::memory_order_relaxed);
    return status;
}

namespace {

void check(bool ok, const std::string& what) { wallpaperx::testing::check(ok, what.c_str()); }

// As the page draws it (config.qml), so written out here and not taken from the daemon.
constexpr int kSide = 512;
constexpr int kBackdropSide = 48;

struct Colour {
    int r = 0, g = 0, b = 0;
};
constexpr Colour kRed{255, 0, 0}, kGreen{0, 255, 0}, kBlue{0, 0, 255}, kWhite{255, 255, 255}, kBlack{0, 0, 0}, kOrange{255, 128, 0};
bool close(Colour a, Colour b) { return std::abs(a.r - b.r) < 24 && std::abs(a.g - b.g) < 24 && std::abs(a.b - b.b) < 24; }
std::string text(Colour c) { return std::format("{},{},{}", c.r, c.g, c.b); }

// ---- files --------------------------------------------------------------------------------------------------

void write(const fs::path& file, std::string_view bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), std::streamsize(bytes.size()));
    if (!out.flush()) throw std::runtime_error("could not write " + file.string());
}

using Painter = std::function<Colour(int x, int y)>;
std::vector<unsigned char> painted(int width, int height, const Painter& at) {
    std::vector<unsigned char> rgb;
    rgb.reserve(std::size_t(width) * std::size_t(height) * 3);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const Colour c = at(x, y);
            for (const int v : {c.r, c.g, c.b}) rgb.push_back(static_cast<unsigned char>(v));
        }
    }
    return rgb;
}
void append(void* out, void* bytes, int n) { static_cast<std::string*>(out)->append(static_cast<const char*>(bytes), std::size_t(n)); }
std::string png(int width, int height, const Painter& at) {
    std::string out;
    stbi_write_png_to_func(&append, &out, width, height, 3, painted(width, height, at).data(), width * 3);
    return out;
}
std::string png(Colour c) {
    return png(64, 36, [c](int, int) { return c; });
}
// With an Exif orientation tag, big-endian.
std::string jpeg(int width, int height, int orientation, const Painter& at) {
    std::string out;
    stbi_write_jpg_to_func(&append, &out, width, height, 3, painted(width, height, at).data(), 95);
    std::string exif("\xFF\xE1\x00\x22" "Exif\0\0" "MM\0\x2A\0\0\0\x08" "\0\x01" "\x01\x12\0\x03\0\0\0\x01\0", 29);
    exif += static_cast<char>(orientation);
    exif.append("\0\0\0\0\0\0", 6);
    exif[3] = static_cast<char>(exif.size() - 2);
    return out.insert(2, exif);
}
// Its four quarters: red, green over blue, white.
Painter quarters(int width, int height) {
    return [=](int x, int y) { return y < height / 2 ? (x < width / 2 ? kRed : kGreen) : (x < width / 2 ? kBlue : kWhite); };
}

struct GifFrame {
    int width;        // from the left edge, of the file's whole height
    int color;        // in the table
    int clear = -1;   // the table's transparent colour, none
};
std::string gif(int width, int height, const std::array<Colour, 4>& table, int background, const std::vector<GifFrame>& frames) {
    std::string out = "GIF89a";
    const auto byte = [&](int v) { out += static_cast<char>(v); };
    const auto two = [&](int v) { byte(v & 0xFF), byte(v >> 8); };
    two(width), two(height), byte(0x91), byte(background), byte(0);
    for (const Colour& c : table) byte(c.r), byte(c.g), byte(c.b);
    for (const GifFrame& frame : frames) {
        byte(0x21), byte(0xF9), byte(4), byte(4 | (frame.clear >= 0 ? 1 : 0)), two(10), byte(std::max(frame.clear, 0)), byte(0);
        byte(0x2C), two(0), two(0), two(frame.width), two(height), byte(0), byte(2);
        // Codes of 3 bits throughout: the table is emptied (4) before it asks for 4, after every two pixels.
        std::string data;
        std::uint32_t bits = 0;
        int held = 0;
        const auto code = [&](int c) {
            bits |= std::uint32_t(c) << held;
            for (held += 3; held >= 8; held -= 8, bits >>= 8) data += static_cast<char>(bits & 0xFF);
        };
        for (int i = 0; i < frame.width * height; ++i) {
            if (i % 2 == 0) code(4);
            code(frame.color);
        }
        code(5);
        if (held > 0) data += static_cast<char>(bits & 0xFF);
        for (std::size_t i = 0; i < data.size(); i += 255) {
            const std::string part = data.substr(i, 255);
            byte(int(part.size()));
            out += part;
        }
        byte(0);
    }
    byte(0x3B);
    return out;
}

// ---- the server ---------------------------------------------------------------------------------------------

// One of the squares sent, unpacked.
struct Square {
    int side = 0;
    std::string bgr;
    // Counted from the top left, as it is seen; what is sent has its bottom row first.
    Colour at(int x, int y) const {
        const std::size_t i = (std::size_t(side - 1 - y) * std::size_t(side) + std::size_t(x)) * 3;
        const auto byte = [&](std::size_t k) { return int(static_cast<unsigned char>(bgr[i + k])); };
        return {byte(2), byte(1), byte(0)};
    }
};
// Nothing unless it is text of the one length a square of that side has.
std::optional<Square> unpacked(const nlohmann::json& answer, const char* field, int side) {
    if (!answer.contains(field) || !answer[field].is_string()) return std::nullopt;
    const std::string& base64 = answer[field].get_ref<const std::string&>();
    if (base64.size() != std::size_t(side) * std::size_t(side) * 4) return std::nullopt;
    constexpr std::string_view kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    Square out{side, {}};
    out.bgr.reserve(base64.size() / 4 * 3);
    for (std::size_t i = 0; i < base64.size(); i += 4) {
        std::uint32_t three = 0;
        for (std::size_t k = 0; k < 4; ++k) {
            const std::size_t digit = kDigits.find(base64[i + k]);
            if (digit == std::string_view::npos) return std::nullopt;
            three = three << 6 | std::uint32_t(digit);
        }
        for (const int shift : {16, 8, 0}) out.bgr += static_cast<char>(three >> shift & 0xFF);
    }
    return out;
}

struct Picture {
    // How much of `square`, from its top left corner, is the preview.
    Square square, backdrop;
    int width = 0;
    int height = 0;
    Colour at(int x, int y) const { return square.at(x, y); }
    // The colour every pixel has, nothing when they differ.
    std::optional<Colour> all() const {
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                if (!close(at(x, y), at(0, 0))) return std::nullopt;
            }
        }
        return at(0, 0);
    }
    // The middles of its quarters: top left, top right, bottom left, bottom right.
    std::array<Colour, 4> corners() const {
        return {at(width / 4, height / 4), at(width * 3 / 4, height / 4), at(width / 4, height * 3 / 4), at(width * 3 / 4, height * 3 / 4)};
    }
};
std::optional<Picture> decoded(const nlohmann::json& answer) {
    auto square = unpacked(answer, "picture", kSide);
    auto backdrop = unpacked(answer, "backdrop", kBackdropSide);
    if (!square || !backdrop) return std::nullopt;
    Picture out{std::move(*square), std::move(*backdrop), answer.value("picture_width", 0), answer.value("picture_height", 0)};
    if (out.width < 1 || out.width > kSide || out.height < 1 || out.height > kSide) return std::nullopt;
    return out;
}

struct Answer {
    HttpReply reply;
    bool set() const { return reply.ok() && reply.json.value("set", false); }
    std::string title() const { return reply.ok() ? reply.json.value("title", std::string("(no title)")) : std::format("(status {})", reply.status); }
    std::optional<bool> failed() const {
        return set() && reply.json.contains("failed") && reply.json["failed"].is_boolean() ? std::optional(reply.json["failed"].get<bool>()) : std::nullopt;
    }
    std::optional<Picture> picture() const { return set() && reply.json.contains("picture") ? decoded(reply.json) : std::nullopt; }
    // Told that there is none, as "" or null; not merely no answer.
    bool saysNoPicture() const {
        return set() && reply.json.contains("picture") && (reply.json["picture"].is_null() || reply.json["picture"] == std::string());
    }
    std::string of() const { return set() ? reply.json.value("picture_of", std::string()) : std::string(); }
    std::string words() const {
        const auto seen = picture();
        const auto one = seen ? seen->all() : std::nullopt;
        return std::format(" (title \"{}\", picture {})", title(), !seen ? "none of that size" : one ? text(*one) : "of several colours");
    }
};

struct Service {
    // Its wallpapers are kept in `configFile`, or nowhere.
    explicit Service(const fs::path& configFile = {}) : manager(config(configFile)) {
        for (int attempt = 0; attempt < 8 && !server; ++attempt) {
            HeldPort held;
            if (!held.open(INADDR_LOOPBACK)) continue;
            port = held.port();
            held.release();
            server = std::make_unique<HttpServer>(manager, port);
            httplib::Client cli = makeClient(port);
            if (!get(cli, "/health").reached) server.reset();
        }
        if (!server) throw std::runtime_error("no config server could be started");
    }
    static WallpaperManager::Config config(const fs::path& configFile) {
        WallpaperManager::Config c;
        c.configFile = configFile;
        c.width = 64;
        c.height = 36;
        return c;
    }
    void screen(int id, const char* name) { nameScreen(manager, id, name); }
    void set(int id, const char* type, const fs::path& path) { manager.requestWallpaper(type, path.string(), id); }
    // `held` as it stands in the address, so already encoded.
    Answer ask(const std::string& name, const std::string& held = {}) const {
        httplib::Client cli = makeClient(port);
        return {get(cli, "/wallpaper?output=" + name + (held.empty() ? "" : "&held=" + held))};
    }

    WallpaperManager manager;
    int port = 0;
    std::unique_ptr<HttpServer> server;
};

// A wallpaper.json folder with its picture file and its preview.
fs::path pictureFolder(const fs::path& folder, const std::string& title, std::string_view preview, const std::string& name = "preview.png") {
    write(folder / "picture.png", png(kWhite));
    write(folder / "wallpaper.json", nlohmann::json{{"schema_version", "1"}, {"type", "static"}, {"title", title}, {"preview", name}, {"file", "picture.png"}}.dump());
    if (!preview.empty()) write(folder / name, preview);
    return folder / "picture.png";
}

// GOAL: S15.1410 -- a screen's title and picture are its own wallpaper's, for a picture, a video in a folder of its folder
//       and a scene. S15.1411 -- a screen without a wallpaper is told to have none; one whose wallpaper could not be drawn, or
//       is of a kind that cannot be, is told so, and no other. S15.1412 -- a title is its author's words, quotes and all, as
//       one line without what controls a line or turns it.
// WHY-THIS-SHAPE: each wallpaper has a preview of its own colour, so another's would be seen; the stray wallpaper.json lies in
//       a folder above, names a file that is not this one, and has a preview, so believing it changes title and picture. "Not
//       failed" is asked beside "failed", of a wallpaper alike but for its bytes: a field that always says so passes one.
// CONTROL: control_batch.sh 2026-12-22, each alone, restored green, --phase kinds: backend/daemon/http_server.cpp /wallpaper answering for the first
//       screen (k_first) -> "FAIL: A clip on DP-2 ..."; "set" true from the start (k_unset) -> "... is told to have none";
//       "failed" without the last error (k_never), without the kind (k_kind) -> the check of each; turned round (k_always) ->
//       "... is not said to have failed". backend/daemon/wallpaper_label.cpp: the title escaped as for the log (k_escaped) -> "FAIL:
//       a title is its author's words ..."; no name of the file (k_nameless) -> "a title of nothing to be seen ..."; a
//       wallpaper.json believed whatever it names (k_stray); only the file's own folder looked in (k_deep) -> "A clip on DP-2".
//       shared/display_text.h oneLine() keeping the direction marks (k_marks) -> "a title is its author's words ...".
void kinds(const fs::path& dir) {
    Service s;
    const Answer unknown = s.ask("DP-1");
    s.screen(0, "DP-1");
    const Answer none = s.ask("DP-1");
    check(unknown.reply.ok() && !unknown.reply.json.value("set", true), "a screen the service was never told of has no wallpaper");
    check(none.reply.ok() && !none.reply.json.value("set", true), "a screen with no wallpaper is told to have none");

    s.set(0, "static", pictureFolder(dir / "still", "A still", png(kRed)));
    const fs::path video = dir / "clip";
    write(video / "media/clip.mp4", "no video, which is not asked");
    write(video / "poster.png", png(kGreen));
    write(video / "project.json", R"({"type": "video", "title": "A clip", "file": "media/clip.mp4", "preview": "poster.png"})");
    s.screen(1, "DP-2");
    s.set(1, "video", video / "media/clip.mp4");
    const fs::path scene = dir / "scene";
    write(scene / "cover.png", png(kBlue));
    write(scene / "project.json", R"({"type": "scene", "title": "A scene", "file": "scene.json", "preview": "cover.png"})");
    s.screen(2, "HDMI-A-1");
    s.set(2, "scene", scene);
    const struct {
        const char *screen, *title;
        Colour colour;
    } want[] = {{"DP-1", "A still", kRed}, {"DP-2", "A clip", kGreen}, {"HDMI-A-1", "A scene", kBlue}, {"DP-1", "A still", kRed}};
    for (const auto& w : want) {
        const Answer got = s.ask(w.screen);
        const auto seen = got.picture();
        const auto colour = seen ? seen->all() : std::nullopt;
        check(got.title() == w.title && colour && close(*colour, w.colour),
              std::format("{} on {} is told by its own title and picture{}", w.title, w.screen, got.words()));
    }

    // Raw strings and escapes apart, so that no escape runs on into the letters after it.
    const std::string written = std::string(R"(Say "hi" \ <b>é 日本</b> &amp;)") + "\n\t" + "two\x1b" + "three" + "\xE2\x80\xAE" + "four" +
                                "\xE2\x80\x8E" + "five" + "\xE2\x81\xA6" + "six" + "\xD8\x9C" + "seven";
    const std::string shown = std::string(R"(Say "hi" \ <b>é 日本</b> &amp;)") + " two threefourfivesixseven";
    s.set(0, "static", pictureFolder(dir / "title", written, png(kRed)));
    Answer got = s.ask("DP-1");
    check(got.title() == shown, "a title is its author's words without what controls or turns a line (\"" + got.title() + "\")");
    s.set(0, "static", pictureFolder(dir / "nameless", "\xE2\x80\xAE\n", png(kRed)));
    got = s.ask("DP-1");
    check(got.title() == "picture.png", "a title of nothing to be seen gives way to the file's name (\"" + got.title() + "\")");

    pictureFolder(dir / "stray", "Another's", png(kRed));
    write(dir / "stray/inside/alone.png", png(kWhite));
    s.set(0, "static", dir / "stray/inside/alone.png");
    got = s.ask("DP-1");
    check(got.title() == "alone.png" && got.saysNoPicture(), "a wallpaper.json that names another file is not believed" + got.words());

    s.set(0, "static", pictureFolder(dir / "good", "Good", png(kRed)));
    check(s.ask("DP-1").failed() == false, "a wallpaper nothing is wrong with is not said to have failed");
    const fs::path broken = pictureFolder(dir / "broken", "Broken", png(kRed));
    write(broken, "this is no picture");
    s.set(0, "static", broken);
    (void)s.manager.renderPending(0);
    if (s.manager.snapshot().monitors.at(0).lastError.empty()) {
        harnessFailure("drawing a file that is no picture was not reported as failed");
    } else {
        got = s.ask("DP-1");
        check(got.failed() == true && got.title() == "Broken", "a wallpaper that could not be drawn is said to have failed, by its title" + got.words());
    }
    write(dir / "kind/effect.frag", "void main() {}");
    s.set(0, "shader", dir / "kind/effect.frag");
    got = s.ask("DP-1");
    check(got.failed() == true && got.title() == "effect.frag", "a wallpaper of a kind that cannot be drawn is said to have failed" + got.words());
}

// GOAL: S15.1413 and S15.1500 -- whatever its file's shape and kind the picture is the whole preview, neither side over 512, never
//       enlarged, in the corner of a square that is black around it, with its width and height; behind it goes a blur of the whole
//       preview; and both texts are always as long. A GIF starts at its first frame that is not black, with its background where no
//       frame is; a JPEG is upright, its width and height those it is seen in.
// WHY-THIS-SHAPE: a wide or a tall preview has another colour at each end, so one cropped or squeezed shows it, and the blur is
//       asked at its ends too. The one length is asked of every answer here, in unpacked(). The background is asked with a colour
//       whose red and blue differ, as the table's first and not, and with a transparent colour: each is a case of its own in the
//       reader. All eight turns are asked, on four colours.
// CONTROL: control_batch.sh 2026-12-23, each alone, restored green, --phase pictures: backend/daemon/wallpaper_label.cpp: as high as wide
//       (p_squeezed), the start of it alone (p_cropped), only the preview's rows sent (p_length) -> "a very wide preview is all there";
//       fitted whatever its size (p_enlarged) -> "a small preview is not enlarged"; white outside it (p_around) -> "... with black around it"; no blur (p_sharp) -> "what lies behind is a blur"; the blur
//       in the preview's shape (p_behind) -> "... and all of it behind". backend/daemon/album_picture_main.cpp: no side of at least 1 (p_row) ->
//       "a preview of one row keeps it"; no JPEG turned (p_turn) -> "orientation 6"; number 8 not mirrored (p_eight) -> "orientation 8". 2026-12-22: shared/preview_start.h taking the first frame
//       always (p_black) -> "a GIF that begins black ..."; backend/daemon/album_picture_main.cpp: no background (p_clear), its red and
//       blue swapped (p_swapped), none when it is the table's first (p_tablefirst), one in spite of a transparent colour
//       (p_transparent) -> the check of each.
void pictures(const fs::path& dir) {
    Service s;
    s.screen(0, "DP-1");
    int n = 0;
    const auto of = [&](std::string_view preview, const char* name) {
        s.set(0, "static", pictureFolder(dir / std::to_string(n++), "Any", preview, name));
        return s.ask("DP-1");
    };
    const auto oneColour = [&](std::string_view preview, const char* name, Colour want, const std::string& what) {
        const Answer got = of(preview, name);
        const auto seen = got.picture();
        const auto colour = seen ? seen->all() : std::nullopt;
        check(colour && close(*colour, want), what + got.words());
    };
    const auto whole = [&](std::string_view preview, int width, int height, std::array<Colour, 3> along, const std::string& what) {
        const Answer got = of(preview, "p.png");
        const auto seen = got.picture();
        bool right = seen && seen->width == width && seen->height == height;
        for (int i = 0; right && i < 3; ++i) right = close(seen->at(width * (2 * i + 1) / 6, height * (2 * i + 1) / 6), along[std::size_t(i)]);
        check(right, std::format("{} (seen {}x{}){}", what, seen ? seen->width : 0, seen ? seen->height : 0, got.words()));
        if (!seen) return;
        // One step outside it, and the square's far corner.
        bool black = true;
        if (width < kSide) black = black && close(seen->at(width, 0), kBlack);
        if (height < kSide) black = black && close(seen->at(0, height), kBlack);
        if (width < kSide || height < kSide) black = black && close(seen->at(kSide - 1, kSide - 1), kBlack);
        check(black, what + ", with black around it");
        // At its two ends, where the middle colour does not reach, along the diagonal.
        const Colour first = seen->backdrop.at(0, 0), last = seen->backdrop.at(kBackdropSide - 1, kBackdropSide - 1);
        check(close(first, along[0]) && close(last, along[2]), std::format("{}, and all of it behind (from {} to {})", what, text(first), text(last)));
    };
    whole(png(3000, 300, [](int x, int) { return x < 1000 ? kRed : x < 2000 ? kGreen : kBlue; }), 512, 51, {kRed, kGreen, kBlue}, "a very wide preview is all there");
    whole(png(300, 3000, [](int, int y) { return y < 1000 ? kRed : y < 2000 ? kGreen : kBlue; }), 51, 512, {kRed, kGreen, kBlue}, "a very tall preview is all there");
    whole(png(90, 60, [](int x, int) { return x < 30 ? kRed : x < 60 ? kGreen : kBlue; }), 90, 60, {kRed, kGreen, kBlue}, "a small preview is not enlarged");
    whole(png(1, 1, [](int, int) { return kOrange; }), 1, 1, {kOrange, kOrange, kOrange}, "a preview of one pixel stays one");
    whole(png(3000, 1, [](int, int) { return kOrange; }), 512, 1, {kOrange, kOrange, kOrange}, "a preview of one row keeps it");
    {
        // Hard stripes two pixels of the small square wide, which its blur must not show, but near an edge, whose colour goes on.
        const Answer got = of(png(480, 480, [](int x, int) { return x / 20 % 2 == 0 ? kWhite : kBlack; }), "p.png");
        const auto seen = got.picture();
        int least = 255, most = 0;
        for (int x = 12; seen && x < 36; ++x) least = std::min(least, seen->backdrop.at(x, 24).g), most = std::max(most, seen->backdrop.at(x, 24).g);
        check(seen && least > 90 && most < 165, std::format("what lies behind is a blur (from {} to {})", least, most));
    }

    const std::array<Colour, 4> table{kBlack, kRed, kGreen, kBlue};
    oneColour(gif(64, 36, table, 0, {{64, 0}, {64, 0}, {64, 1}, {64, 1}}), "p.gif", kRed, "a GIF that begins black starts at its first frame that is not");
    const auto halves = [&](const std::string& bytes, Colour right, const std::string& what) {
        const Answer got = of(bytes, "p.gif");
        const auto seen = got.picture();
        const auto c = seen ? seen->corners() : std::array<Colour, 4>{};
        check(seen && close(c[0], kRed) && close(c[2], kRed) && close(c[1], right) && close(c[3], right), std::format("{} (left {}, right {})", what, text(c[0]), text(c[1])));
    };
    halves(gif(64, 36, {kBlack, kRed, kOrange, kBlue}, 2, {{32, 1}}), kOrange, "a GIF's background shows where its frame is not");
    halves(gif(64, 36, {kOrange, kRed, kBlack, kBlue}, 0, {{32, 1}}), kOrange, "a GIF's background shows, also the first colour of its table");
    halves(gif(64, 36, {kBlack, kRed, kOrange, kBlue}, 2, {{32, 1, 3}}), kBlack, "a GIF with a transparent colour has nothing where its frame is not");

    // By the Exif numbers: which quarter of what is stored is seen top left, top right, bottom left, bottom right.
    constexpr Colour R = kRed, G = kGreen, B = kBlue, W = kWhite;
    const std::array<std::array<Colour, 4>, 8> upright{{{R, G, B, W}, {G, R, W, B}, {W, B, G, R}, {B, W, R, G}, {R, B, G, W}, {B, R, W, G}, {W, G, B, R}, {G, W, R, B}}};
    for (int turn = 1; turn <= 8; ++turn) {
        const Answer got = of(jpeg(640, 360, turn, quarters(640, 360)), "p.jpg");
        const auto seen = got.picture();
        const auto c = seen ? seen->corners() : std::array<Colour, 4>{};
        const int width = turn < 5 ? 512 : 288, height = turn < 5 ? 288 : 512;
        bool right = seen && seen->width == width && seen->height == height;
        for (std::size_t i = 0; i < 4; ++i) right = right && close(c[i], upright[std::size_t(turn - 1)][i]);
        check(right, std::format("a JPEG with orientation {} is upright (seen {} {} / {} {}, {}x{})", turn, text(c[0]), text(c[1]), text(c[2]), text(c[3]),
                                 seen ? seen->width : 0, seen ? seen->height : 0));
    }
}

// GOAL: S15.1414 -- a preview that is a pipe, too large or broken gives the title and no picture, and a pipe in place of the
//       wallpaper.json gives the file's name.
// WHY-THIS-SHAPE: each pipe has no writer, so an open that waits never ends, and the client gives up after 10 s with no reply,
//       which is red. The large file is a whole picture followed by nothing up to its size: only its size is wrong with it.
// CONTROL: control_batch.sh 2026-12-22, each alone, restored green, --phase badPreviews: shared/wallpaper_manifest.cpp openRegularBeneath() without
//       O_NONBLOCK (b_pipe, b_pipe2) -> both pipe checks, "(status 0)"; backend/daemon/album_picture_main.cpp without the size
//       limit (b_huge) -> "a preview over 32 MiB ..."; backend/daemon/http_server.cpp answering 500 where no picture could be
//       made (b_broken, again 2026-12-23) -> "a broken preview ...".
void badPreviews(const fs::path& dir) {
    Service s;
    s.screen(0, "DP-1");
    // Lets go of a server that waits in opening the pipe, so that a red run ends.
    const auto release = [](const fs::path& pipe) { ::close(::open(pipe.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC)); };
    const auto titleAlone = [&](const std::string& title, const std::string& what) {
        const Answer got = s.ask("DP-1");
        check(got.title() == title && got.saysNoPicture(), what + got.words());
    };
    fs::path file = pictureFolder(dir / "pipe", "Pipe", "");
    if (::mkfifo((dir / "pipe/preview.png").c_str(), 0600) != 0) return harnessFailure("no pipe could be made");
    s.set(0, "static", file);
    titleAlone("Pipe", "a preview that is a pipe gives the title and no picture");
    release(dir / "pipe/preview.png");

    file = pictureFolder(dir / "huge", "Huge", png(kRed));
    fs::resize_file(dir / "huge/preview.png", (32u << 20) + 1);
    s.set(0, "static", file);
    titleAlone("Huge", "a preview over 32 MiB gives the title and no picture");

    s.set(0, "static", pictureFolder(dir / "broken", "Broken", png(kRed).substr(0, 60)));
    titleAlone("Broken", "a broken preview gives the title and no picture");

    file = pictureFolder(dir / "manifest", "Never read", png(kRed));
    fs::remove(dir / "manifest/wallpaper.json");
    if (::mkfifo((dir / "manifest/wallpaper.json").c_str(), 0600) != 0) return harnessFailure("no pipe could be made");
    s.set(0, "static", file);
    titleAlone("picture.png", "a wallpaper.json that is a pipe gives the file's name");
    release(dir / "manifest/wallpaper.json");
}

// GOAL: S15.1415 -- a preview changed in place shows anew, also with its size and old time kept; one that changed while it was
//       read is not given; and the picture is never that of the wallpaper the screen had before.
// WHY-THIS-SHAPE: the second preview is made to differ in nothing `ls` shows. The change during a read comes from the start of
//       the helper itself, so it is always before the answer; whichever half the helper then reads, no picture is right, as it
//       cannot be told which file it is of. Asked first is that the same preview is not read twice: else each question reads
//       anew, and the rest proves nothing about what is kept.
// CONTROL: control_batch.sh 2026-12-23, each alone, restored green, --phase changed: backend/daemon/wallpaper_label.cpp stillOf() without the time of
//       change (c_time) -> "a preview changed in place shows anew"; nothing kept (c_kept) -> "... is not read again"; the kept
//       one given for any file (c_any) -> "another wallpaper's preview ..."; no second look at the file after the read (c_during)
//       -> "a preview that changed while it was read is not given".
void changed(const fs::path& dir) {
    Service s;
    s.screen(0, "DP-1");
    const auto is = [&](Colour want, const std::string& what) {
        const Answer got = s.ask("DP-1");
        const auto seen = got.picture();
        const auto colour = seen ? seen->all() : std::nullopt;
        check(colour && close(*colour, want), what + got.words());
        return got.of();
    };
    const fs::path preview = dir / "one/preview.png";
    s.set(0, "static", pictureFolder(dir / "one", "One", png(kRed) + std::string(64, '\0')));
    const std::string first = is(kRed, "a preview is shown");
    const int read = spawns::g_started.load();
    is(kRed, "a preview is shown again");
    check(spawns::g_started.load() == read, "a preview that has not changed is not read again");

    std::string blue = png(kBlue);
    struct stat before {};
    if (::stat(preview.c_str(), &before) != 0 || blue.size() > std::size_t(before.st_size)) return harnessFailure("the second preview is larger than the first");
    // What follows a PNG's end is not read.
    blue.resize(std::size_t(before.st_size));
    {
        std::fstream over(preview, std::ios::binary | std::ios::in | std::ios::out);
        over.write(blue.data(), std::streamsize(blue.size()));
    }
    const struct timespec times[] = {before.st_atim, before.st_mtim};
    if (::utimensat(AT_FDCWD, preview.c_str(), times, 0) != 0) return harnessFailure("the preview's time could not be put back");
    const std::string second = is(kBlue, "a preview changed in place shows anew");
    check(!first.empty() && second != first, "a preview changed in place is told to be another");

    s.set(0, "static", pictureFolder(dir / "two", "Two", png(kGreen)));
    is(kGreen, "another wallpaper's preview takes the place of the one before");

    write(dir / "two/preview.png", png(kRed));
    {
        const std::lock_guard<std::mutex> lock(spawns::g_mutex);
        spawns::g_after = [&] { write(dir / "two/preview.png", png(kWhite)); };
    }
    const Answer during = s.ask("DP-1");
    {
        const std::lock_guard<std::mutex> lock(spawns::g_mutex);
        if (spawns::g_after) return harnessFailure("the preview was not read, so it could not change meanwhile");
    }
    check(during.title() == "Two" && during.saysNoPicture(), "a preview that changed while it was read is not given" + during.words());
    is(kWhite, "it is shown at the next question");
}

// GOAL: S15.1501 -- a page that says it holds the very preview gets the title and no pixels, and the file is not read; once the file
//       has changed the same words get the new pixels; and words that are unknown, another preview's, very long or odd get the
//       pixels, and do the service no harm.
// WHY-THIS-SHAPE: the service keeps the last preview it read, which it could give without a read. So another screen's is read in
//       between, and what is then not read is not read for `held` alone.
// CONTROL: control_batch.sh 2026-12-23, each alone, restored green, --phase held, backend/daemon/wallpaper_label.cpp wallpaperStill(): `held` not
//       looked at (h_sent) -> "a page that holds the preview gets no pixels"; its reader started first (h_read) -> "and the preview is
//       not read for it"; any word taken for the preview's (h_any) -> "after a change of the file ..."; one it begins with (h_begun), one
//       that begins with it (h_longer), one over 64 bytes (h_long), one with a zero byte (h_odd) -> the check of each.
// COVERAGE-ASSERT: without `held` the same question has to start a reader.
void held(const fs::path& dir) {
    Service s;
    s.screen(0, "DP-1");
    s.screen(1, "DP-2");
    s.set(0, "static", pictureFolder(dir / "one", "One", png(kRed)));
    s.set(1, "static", pictureFolder(dir / "two", "Two", png(kGreen)));
    const auto is = [](const Answer& got, Colour want) {
        const auto seen = got.picture();
        const auto colour = seen ? seen->all() : std::nullopt;
        return colour && close(*colour, want);
    };
    const std::string one = s.ask("DP-1").of(), two = s.ask("DP-2").of();
    if (one.empty() || two.empty() || one == two) return check(false, "the two previews are told apart (\"" + one + "\", \"" + two + "\")");

    int read = spawns::g_started.load();
    Answer got = s.ask("DP-1", one);
    check(got.title() == "One" && got.saysNoPicture() && got.of() == one, "a page that holds the preview gets no pixels" + got.words());
    check(got.set() && got.reply.body.size() < 1000, std::format("and a short answer ({} bytes)", got.reply.body.size()));
    check(spawns::g_started.load() == read, "and the preview is not read for it");
    read = spawns::g_started.load();
    if (!is(s.ask("DP-1"), kRed) || spawns::g_started.load() == read) return harnessFailure("the preview was still kept, so not reading it says nothing");

    write(dir / "one/preview.png", png(kBlue));
    got = s.ask("DP-1", one);
    check(is(got, kBlue) && got.of() != one, "after a change of the file the page gets the new preview" + got.words());

    const struct {
        const char* what;
        std::string held;
    } odd[] = {{"unknown", "12345"}, {"another preview's", two}, {"one longer than its own", got.of() + "0"}, {"its own begun", got.of().substr(0, 5)},
               {"odd", "%00%22%0A%27..%2F%F0%9F"}, {"very long", std::string(6000, '7')}};
    for (const auto& o : odd) {
        const Answer answer = s.ask("DP-1", o.held);
        check(is(answer, kBlue) && answer.title() == "One", std::format("a word that is {} gets the pixels{}", o.what, answer.words()));
    }
}

// GOAL: S15.1502 -- `drawn_from` is the number of the wallpaper's first picture: known before that is drawn, the same however often
//       it is drawn again, and past every picture of the wallpaper before once another is set, or the same again; also for the
//       wallpaper a restarted service restores, and one set after that.
// WHY-THIS-SHAPE: the page takes the desktop to show this wallpaper from that number on, so it is compared with the numbers of
//       pictures really drawn, before and after each. More than one picture of the earlier wallpaper is drawn, else a number that
//       merely counts wallpapers is right too.
// CONTROL: control_batch.sh 2026-12-23, each alone, restored green, --phase drawnFrom: backend/daemon/wallpaper_manager.cpp: every picture noted as
//       the first (w_each) -> "... the number stays that of its first picture"; the last picture's number until one is drawn (w_before)
//       -> "another wallpaper: no picture before it ..."; the wallpaper before's kept until then (w_kept) -> also "one set after the
//       restart ..."; restoreSaved() not counting the wallpaper (w_restore) -> "a restored wallpaper ...".
//       backend/daemon/http_server.cpp: `wallpaper` always 1 (w_same) -> "... it is told to be another wallpaper".
// COVERAGE-ASSERT: every picture asked for has to be drawn and numbered one higher, or the host cannot say.
void drawnFrom(const fs::path& dir) {
    constexpr const char* kGoal = "S15.1502";
    const auto told = [](const Service& s, const char* field) { return s.ask("DP-1").reply.json.value(field, std::uint64_t(0)); };
    // The number of the picture drawn now; nothing when none was.
    const auto draw = [](Service& s) -> std::optional<std::uint64_t> {
        const std::uint64_t before = s.manager.snapshot().monitors.at(0).generation;
        (void)s.manager.renderPending(0);
        const std::uint64_t after = s.manager.snapshot().monitors.at(0).generation;
        return after == before + 1 ? std::optional(after) : std::nullopt;
    };
    const auto resized = [](Service& s, std::uint32_t width) {
        std::vector<int> redraw;
        s.manager.setOutputSize("DP-1", width, 36, redraw);
    };
    const fs::path settings = dir / "config.json";
    fs::create_directories(dir);
    std::uint64_t shown = 0;
    {
        Service s(settings);
        s.screen(0, "DP-1");
        std::uint64_t wallpaper = 0;
        // One wallpaper's whole life, two pictures long.
        const auto life = [&](const fs::path& file, const std::string& what) {
            s.set(0, "static", file);
            const std::uint64_t from = told(s, "drawn_from"), is = told(s, "wallpaper");
            check(from > shown, std::format("{}: no picture before it counts as its own (from {}, {} shown)", what, from, shown));
            check(is != wallpaper, what + ": it is told to be another wallpaper");
            wallpaper = is;
            const auto first = draw(s);
            const std::uint64_t after = told(s, "drawn_from");
            resized(s, 65 + std::uint32_t(shown));
            const auto second = first ? draw(s) : std::nullopt;
            if (!second) return notVerified(kGoal, what + ": this host did not draw it twice");
            check(from == *first && after == *first && told(s, "drawn_from") == *first,
                  std::format("{}: the number stays that of its first picture ({}; told {}, {}, {})", what, *first, from, after, told(s, "drawn_from")));
            shown = *second;
        };
        const fs::path one = pictureFolder(dir / "one", "One", png(kRed)), two = pictureFolder(dir / "two", "Two", png(kGreen));
        life(one, "a first wallpaper");
        life(two, "another wallpaper");
        life(two, "the same set again");
        if (shown != 6) return;
    }
    Service s(settings);
    if (s.manager.restoreSaved() != std::vector<int>{0}) return harnessFailure("the restarted service restored nothing");
    const std::uint64_t from = told(s, "drawn_from");
    const auto first = draw(s);
    resized(s, 90);
    const auto second = first ? draw(s) : std::nullopt;
    if (!second) return notVerified(kGoal, "this host did not draw the restored wallpaper twice");
    check(from == *first && told(s, "drawn_from") == *first,
          std::format("a restored wallpaper: the number is that of its first picture ({}; told {}, {})", *first, from, told(s, "drawn_from")));
    s.set(0, "static", dir / "one/picture.png");
    check(told(s, "drawn_from") > *second, std::format("one set after the restart: no picture before it counts as its own (from {}, {} shown)", told(s, "drawn_from"), *second));
}

// One question on a connection of its own, which this side can leave.
class Question {
public:
    explicit Question(int port) : m_fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        at.sin_port = htons(static_cast<std::uint16_t>(port));
        // A server with no thread left takes no more connections, and connecting then waits.
        const timeval most{0, 200'000};
        ::setsockopt(m_fd, SOL_SOCKET, SO_SNDTIMEO, &most, sizeof most);
        const std::string_view asks = "GET /wallpaper?output=DP-1 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        m_sent = ::connect(m_fd, reinterpret_cast<sockaddr*>(&at), sizeof at) == 0 &&
                 ::send(m_fd, asks.data(), asks.size(), MSG_NOSIGNAL) == ssize_t(asks.size());
    }
    ~Question() { leave(); }
    Question(const Question&) = delete;
    Question& operator=(const Question&) = delete;
    bool sent() const { return m_sent; }
    void leave() {
        if (m_fd >= 0) ::close(std::exchange(m_fd, -1));
    }
    // The whole answer, its status 0 when it is not there in time.
    Answer answer(int withinMs) {
        std::string all;
        for (;;) {
            pollfd wait{m_fd, POLLIN, 0};
            if (::poll(&wait, 1, withinMs) <= 0) return {};
            char buffer[65536];
            const ssize_t n = ::read(m_fd, buffer, sizeof buffer);
            if (n < 0) return {};
            if (n == 0) break;
            all.append(buffer, std::size_t(n));
        }
        Answer out;
        const std::size_t body = all.find("\r\n\r\n");
        if (body == std::string::npos || all.size() < 12) return out;
        out.reply = {true, std::atoi(all.c_str() + 9), all.substr(body + 4), nlohmann::json::parse(all.substr(body + 4), nullptr, false)};
        return out;
    }

private:
    int m_fd;
    bool m_sent = false;
};
template <class Until>
bool waitFor(std::chrono::milliseconds most, Until until) {
    for (const auto end = Steady::now() + most; !until(); std::this_thread::sleep_for(5ms)) {
        if (Steady::now() > end) return false;
    }
    return true;
}

// GOAL: S15.1416 -- while two previews take long a third question is told the service is busy, and /config answers as ever, also
//       with many asking; one that leaves makes room at once; and a preview that takes too long ends in the title alone.
// WHY-THIS-SHAPE: more ask than the server has threads, so were each let in to wait none would be left for /config. The two slow
//       ones would end by themselves 3 s after they began, and make room too: what is asked after one left is judged only
//       within 2.5 s of the start, on a clock that is not moved until then. The end of the wait itself is reached by moving the
//       daemon's clock on by 3 s, not by waiting; the slow answer is asked for first, to be not there yet.
// CONTROL: control_batch.sh 2026-12-22, each alone, restored green, --phase busy: backend/daemon/http_server.cpp labelTurns of 4096 (y_many) ->
//       "FAIL: /config answers ..."; of 3 (y_third) -> "every question beyond two ..."; backend/daemon/wallpaper_label.cpp
//       wallpaperStill() not asking whether its asker is gone (y_leave) -> "one that leaves ..."; its limit a minute later
//       (y_long) -> "a preview that takes too long ...". The last two again 2026-12-23.
// COVERAGE-ASSERT: two helpers must have been started and held, or the phase is the harness's failure.
void busy(const fs::path& dir) {
    Service s;
    s.screen(0, "DP-1");
    s.set(0, "static", pictureFolder(dir / "slow", "Slow", png(kRed)));
    const int before = spawns::g_started.load();
    struct Hold {
        Hold() { spawns::g_hold = true; }
        ~Hold() { spawns::g_hold = false, g_clockAhead = 0; }
    } hold;
    const auto from = Steady::now();
    Question first(s.port), second(s.port);
    if (!waitFor(2s, [&] { return spawns::g_started.load() == before + 2; })) return harnessFailure("the two slow previews were not both begun");

    std::vector<std::unique_ptr<Question>> more;
    // One after another, as the server lets only a few connections wait to be taken; it makes four threads a core at most.
    const std::size_t many = std::thread::hardware_concurrency() * 5 + 8;
    while (more.size() < many) {
        more.push_back(std::make_unique<Question>(s.port));
        if (!more.back()->sent()) break;
        std::this_thread::sleep_for(2ms);
    }
    httplib::Client cli = makeClient(s.port);
    cli.set_read_timeout(std::chrono::seconds(1));
    const HttpReply config = get(cli, "/config?output=DP-1");
    check(config.ok() && config.json.value("path", std::string()).ends_with("picture.png"), "/config answers while previews take long and many ask");
    int told = 0;
    for (const auto& one : more) told += one->answer(200).reply.status == 503 ? 1 : 0;
    check(told == int(many), std::format("every question beyond two is told the service is busy ({} of {})", told, many));

    first.leave();
    spawns::g_hold = false;
    Answer room;
    const bool came = waitFor(1500ms, [&] { return (room = s.ask("DP-1")).reply.status == 200; });
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Steady::now() - from);
    if (took > 2500ms && came) {
        notVerified("S15.1416", std::format("the question after one that left was answered {} ms after the slow ones began, when they may have ended", took.count()));
    } else {
        check(came && room.picture(), std::format("one that leaves makes room at once (after {} ms){}", took.count(), room.words()));
    }

    // Its answer is never there early: the picture would have to come from a helper that does nothing.
    g_clockAhead = 3;
    const Answer slow = second.answer(1000);
    check(slow.title() == "Slow" && slow.saysNoPicture(), "a preview that takes too long ends in the title alone" + slow.words());
}

// ---- songs --------------------------------------------------------------------------------------------------

constexpr const char* kPlayerInterface = "org.mpris.MediaPlayer2.Player";

// A music player on the private bus, playing one song.
class Player {
public:
    Player(const std::string& title, const std::string& artist, const std::string& cover)
        : m_bus(sdbus::createSessionBusConnection(sdbus::ServiceName{"org.mpris.MediaPlayer2.label"})),
          m_object(sdbus::createObject(*m_bus, sdbus::ObjectPath{"/org/mpris/MediaPlayer2"})),
          m_song{{"mpris:trackid", sdbus::Variant(sdbus::ObjectPath("/track/1"))},
                 {"xesam:title", sdbus::Variant(title)},
                 {"xesam:artist", sdbus::Variant(std::vector<std::string>{artist})},
                 {"mpris:artUrl", sdbus::Variant(cover)}} {
        m_object->addVTable(sdbus::registerProperty("PlaybackStatus").withGetter([] { return std::string("Playing"); }),
                            sdbus::registerProperty("Metadata").withGetter([this] { return m_song; }),
                            sdbus::registerProperty("Position").withGetter([] { return std::int64_t(0); }))
            .forInterface(kPlayerInterface);
        m_bus->enterEventLoopAsync();
    }

private:
    std::unique_ptr<sdbus::IConnection> m_bus;
    std::unique_ptr<sdbus::IObject> m_object;
    std::map<std::string, sdbus::Variant> m_song;
};

// GOAL: S15.1412 for songs, and S15.1417 -- a song's title and artist are cleaned as a wallpaper's title is, and its cover is
//       still read, a PNG and a JPEG, the JPEG upright.
// WHY-THIS-SHAPE: read from what the daemon hands every scene, not from a drawn one: scene_scripts.songs shows that scenes draw it.
// CONTROL: control_batch.sh 2026-12-22, each alone, restored green, --phase songs: shared/display_text.h oneLine() keeping the direction marks
//       (s_marks) -> "a song's title and artist ..."; backend/daemon/album_picture_main.cpp turning no JPEG (s_turn) ->
//       "the cover cover.jpg ..."; reading no PNG (s_png) -> "the cover cover.png ...".
void songs(const fs::path& dir) {
    std::string why;
    if (!onPrivateTestBus(why)) return notVerified("S15.1412 for songs, S15.1417", why);
    write(dir / "cover.jpg", jpeg(640, 360, 6, quarters(640, 360)));
    write(dir / "cover.png", png(kOrange));
    const std::string marked = std::string(R"(Don't "stop" )") + "\xE2\x80\xAE" + "now" + "\n" + "é" + "\xE2\x80\x8F";
    const std::string shown = std::string(R"(Don't "stop" now é)");
    const struct {
        const char* cover;
        std::uint32_t width, height;
        std::array<Colour, 4> corners;
    } covers[] = {{"cover.jpg", 360, 640, {kBlue, kRed, kWhite, kGreen}}, {"cover.png", 64, 36, {kOrange, kOrange, kOrange, kOrange}}};
    for (const auto& cover : covers) {
        const Player player(marked, marked, "file://" + (dir / cover.cover).string());
        const MediaWatch watch([](const std::string& line) { std::printf("  [media] %s\n", line.c_str()); }, [] {});
        std::shared_ptr<const wallpaperx::we::MediaState> state;
        waitFor(5s, [&] { return (state = watch.state()) && state->picture; });
        if (!state) {
            check(false, "the song playing is known");
            continue;
        }
        check(state->song.title == shown && state->song.artist == shown, "a song's title and artist are cleaned as a wallpaper's title is (\"" + state->song.title + "\")");
        const auto& picture = state->picture;
        bool right = picture && picture->width == cover.width && picture->height == cover.height;
        for (std::size_t i = 0; right && i < 4; ++i) {
            const std::size_t x = cover.width * (i % 2 == 0 ? 1 : 3) / 4, y = cover.height * (i < 2 ? 1 : 3) / 4;
            const std::uint8_t* p = picture->levels.data() + (y * cover.width + x) * 4;
            right = close({p[0], p[1], p[2]}, cover.corners[i]);
        }
        check(right, std::format("the cover {} is read, and upright ({})", cover.cover, picture ? std::format("{} by {}", picture->width, picture->height) : "none"));
    }
}

// ---- the daemon --------------------------------------------------------------------------------------------------

struct Child {
    pid_t pid = -1;
    std::optional<int> status;
    bool ended() {
        int s = 0;
        if (!status && ::waitpid(pid, &s, WNOHANG) == pid) status = s;
        return status.has_value();
    }
    ~Child() {
        if (pid < 0 || ended()) return;
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
    }
};

// GOAL: S15.1418 -- the service told to stop while a preview takes long ends at once, with exit code 0, and leaves no helper.
// WHY-THIS-SHAPE: the real daemon, as the exit code is its main()'s. It finds its helper beside itself, so a copy of it is
//       started beside one that never answers. The wait would be over by itself 3 s after it began, so it has to be gone within
//       2 s of that; a slower machine only makes the check stricter, never lets a wait to the end pass.
// CONTROL: control_batch.sh 2026-12-22, each alone, restored green, --phase stopDuringPreview: backend/daemon/http_server.cpp ~HttpServer() without its
//       stop signal (t_signal) -> "... ends at once"; not joining its thread (t_exit) -> "... with exit code 0";
//       backend/daemon/album_picture.cpp end() killing nothing (t_helper) -> "... leaves no helper".
void stopDuringPreview(const fs::path& dir) {
    std::string why;
    if (!onPrivateTestBus(why)) return notVerified("S15.1418", why);
    const fs::path daemon = dir / "bin/wallpaperx-daemon", helper = dir / "bin/wallpaperx-album-picture", mark = dir / "helper-pid";
    fs::create_directories(dir / "bin");
    fs::copy_file(WALLPAPERX_DAEMON_BINARY, daemon);
    write(helper, "#!/bin/sh\necho $$ > '" + mark.string() + "'\nexec /usr/bin/sleep 600\n");
    fs::permissions(helper, fs::perms::owner_all);
    const fs::path picture = pictureFolder(dir / "slow", "Slow", png(kRed));

    // Else looked for beside the copy.
    ::setenv("WALLPAPERX_SHADER_DIR", WALLPAPERX_TEST_SHADER_DIR, 1);
    Child child;
    std::string name = daemon.string();
    char* const argv[] = {name.data(), nullptr};
    if (::posix_spawn(&child.pid, daemon.c_str(), nullptr, nullptr, argv, environ) != 0) return harnessFailure("the daemon could not be started");
    std::unique_ptr<sdbus::IProxy> proxy;
    std::string refused;
    const bool ready = waitFor(20s, [&] {
        if (child.ended()) return true;
        try {
            proxy = sdbus::createProxy(sdbus::ServiceName{wallpaperx::DbusService::kBusName}, sdbus::ObjectPath{wallpaperx::DbusService::kObjectPath});
            setMonitorOutput(*proxy, 0, "DP-1");
            setWallpaper(*proxy, "static", picture.string(), 0);
            return true;
        } catch (const sdbus::Error& e) {
            refused = e.what();
            return false;
        }
    });
    if (!ready || child.ended()) return harnessFailure("the daemon did not take a wallpaper: " + refused);
    constexpr int kPort = 18462;
    // Drawn first, so that the stop waits for no drawing.
    if (!waitFor(20s, [&] {
            httplib::Client cli = makeClient(kPort);
            const HttpReply health = get(cli, "/health");
            return health.ok() && health.json["checks"]["wallpapers"].value("status", std::string()) == "ok";
        })) {
        return notVerified("S15.1418", "the daemon drew nothing on this host");
    }

    const auto from = Steady::now();
    const Question question(kPort);
    long sleeper = 0;
    if (!waitFor(2s, [&] { return bool(std::ifstream(mark) >> sleeper); })) return harnessFailure("the daemon did not start its picture helper");
    ::kill(child.pid, SIGTERM);
    const bool ended = waitFor(20s, [&] { return child.ended(); });
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Steady::now() - from);
    std::printf("wallpaper_label_test: the service was gone %lld ms after the question, told to stop meanwhile\n", static_cast<long long>(took.count()));
    check(ended && took < 2s, std::format("the service told to stop during a slow preview ends at once ({} ms after the question)", took.count()));
    check(ended && WIFEXITED(*child.status) && WEXITSTATUS(*child.status) == 0,
          std::format("the service stopped during a slow preview ends with exit code 0 (wait status {})", child.status.value_or(-1)));
    const bool none = ::kill(pid_t(sleeper), 0) != 0 && errno == ESRCH;
    check(none, "the service stopped during a slow preview leaves no helper");
    if (!none) ::kill(pid_t(sleeper), SIGKILL);
}

}  // namespace

int main() {
    g_testName = "wallpaper_label_test";
    const ScratchStateHome stateHome;
    const ScratchDir scratch("label");
    if (!stateHome.ok() || !scratch.ok()) {
        harnessFailure("no scratch directory could be made; no phase was run");
    } else {
        const fs::path& dir = scratch.path();
        if (phaseSelected("kinds")) guardedPhase("kinds", [&] { kinds(dir / "kinds"); });
        if (phaseSelected("pictures")) guardedPhase("pictures", [&] { pictures(dir / "pictures"); });
        if (phaseSelected("badPreviews")) guardedPhase("badPreviews", [&] { badPreviews(dir / "bad"); });
        if (phaseSelected("changed")) guardedPhase("changed", [&] { changed(dir / "changed"); });
        if (phaseSelected("held")) guardedPhase("held", [&] { held(dir / "held"); });
        if (phaseSelected("drawnFrom")) guardedPhase("drawnFrom", [&] { drawnFrom(dir / "drawn"); });
        if (phaseSelected("busy")) guardedPhase("busy", [&] { busy(dir / "busy"); });
        if (phaseSelected("songs")) guardedPhase("songs", [&] { songs(dir / "songs"); });
        if (phaseSelected("stopDuringPreview")) guardedPhase("stopDuringPreview", [&] { stopDuringPreview(dir / "stop"); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in wallpaper_label_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
