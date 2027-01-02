// SPDX-License-Identifier: GPL-3.0-or-later

// A second program reading a screen (goals P4.756 to P4.758): three finished pictures for one reader, five for two,
// three again once one has left; what each of them gets where the card has no room for five; and a stop that ends then.
//
// In process, against the manager and its render worker. A reader is a name that asks at each picture announced and
// holds two at a time, the most one may: two such readers need five pictures, so a screen with three refuses one of them.
// A screen's pictures are counted at vkCreateImage and vkDestroyImage, and a full card is the refusal of one more.

#include "daemon/render_worker.h"
#include "daemon/wallpaper_manager.h"
#include "tests/client/scratch_dir.h"
#include "tests/other_app_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using wallpaperx::ClockRound;
using wallpaperx::NoFrameReason;
using wallpaperx::WallpaperManager;

using namespace wallpaperx::testing::other_app;

namespace {

// Written out, not read from backend/daemon/ring_depth.h, which would move both sides of a comparison.
constexpr int kForOne = 3, kForTwo = 5;
// What one reader has alone for before the two pictures more go; backend/daemon/wallpaper_manager.cpp kAloneFor.
constexpr Millis kAlone = 10s;
constexpr Millis kLimit = 30s;

// How many images of a screen the card has room for.
struct Room {
    explicit Room(Size size, int room) : images(room) {
        gate([this, size](const VkImageCreateInfo& info) {
            if (info.extent.width != size.width || info.extent.height != size.height || imagesOf(size) < images) return true;
            ++refused;
            return false;
        });
    }
    ~Room() { gate(nullptr); }
    void comesBack() { images = 1000; }

    std::atomic<int> images;
    std::atomic<int> refused{0};
};

class Reader {
public:
    Reader(Desk& desk, int monitor, std::string name) : m_desk(desk), m_monitor(monitor), m_name(std::move(name)) {}

    // As the plugin does: the older of two pictures is given back before the next is asked for.
    bool ask() {
        bool got = false;
        m_desk.onWorker([&] {
            if (m_held.size() == 2) {
                const auto [image, number] = m_held.front();
                m_held.pop_front();
                for (const int id : m_desk.manager.releaseBuffer(m_name, m_monitor, image, number)) m_desk.worker.post(id);
            }
            const wallpaperx::FrameExport exported = exportDelivered(m_desk.manager, m_monitor, m_name);
            reason = exported.reason;
            if (!exported.handle) return;
            got = true;
            image = exported.handle->frame.bufferId;
            generation = exported.handle->generation;
            std::erase_if(m_held, [this](const auto& held) { return held.first == image; });
            m_held.emplace_back(image, handoverOf(*exported.handle));
            if (exported.handle->frame.fd >= 0) ::close(exported.handle->frame.fd);
            if (exported.handle->acquireFd >= 0) ::close(exported.handle->acquireFd);
        });
        ++(got ? served : refused);
        if (got) images.insert(image);
        return got;
    }
    void askIfNew() {
        const std::size_t announced = m_desk.pictures(m_monitor);
        if (announced == m_seen) return;
        m_seen = announced;
        ask();
    }
    void leaves() {
        for (const int id : m_desk.manager.forgetHeldBuffers(m_name)) m_desk.worker.post(id);
        m_held.clear();
    }

    int served = 0, refused = 0;
    // Of the last answer.
    NoFrameReason reason = NoFrameReason::NeverRequested;
    uint64_t image = 0, generation = 0;
    std::set<uint64_t> images;

private:
    Desk& m_desk;
    const int m_monitor;
    const std::string m_name;
    std::deque<std::pair<uint64_t, uint64_t>> m_held;  // image and hand-over
    std::size_t m_seen = 0;
};

// The readers asking at every picture until 'done'; false when that took over 'limit'.
bool read(std::initializer_list<Reader*> readers, const std::function<bool()>& done, Millis limit = kLimit) {
    return waitFor(limit, [&] {
        for (Reader* reader : readers) reader->askIfNew();
        return done();
    });
}

std::string counts(const Reader& reader) { return std::to_string(reader.served) + " served, " + std::to_string(reader.refused) + " refused"; }

// GOAL (P4.756): a screen one program reads has three pictures; a second is handed its first at once, with five made for
//       the two, which are then both served every time; ten seconds after it has left it is three again, without the one
//       left being refused or the pictures being made anew. The same where the wallpaper stands still.
// WHY-THIS-SHAPE: "every time" is no refusal of a reader that holds two, not pictures a second, which the host decides. In
//       'still' nothing but the leaving wakes the clock. The ten seconds are waited: moving the clock would hide that.
// CONTROL: control_batch.sh 2027-01-01 (T90a), software driver, each alone, restored green; backend/daemon/wallpaper_manager.cpp.
//       --phase moving: deepenRingLocked() never making more -> "FAIL: two readers of a video are both served every time";
//       ensureTargets() making five from the start -> "FAIL: a video one program reads has three pictures"; settleRingsLocked()
//       without its shrink() -> "FAIL: a video has three pictures again"; with the images released instead
//       -> also "FAIL: the reader left goes on with the pictures it had"; kAloneFor of 1 s -> "FAIL: the pictures of a reader that
//       left are kept for ten seconds". --phase still: clockOwed() only once nobody is left -> "FAIL: a still wallpaper has
//       three pictures again".
void moving() {
    const char* kGoals = "P4.756 (a video)";
    Desk d(config());
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    if (!drawn(d, {0}, kGoals)) return;
    Reader one(d, 0, ":1.50"), two(d, 0, ":1.51");
    if (!read({&one}, [&] { return one.served >= 20; })) return check(false, "one reader of a video is served its pictures");
    check(imagesOf(kSizes[0]) == kForOne && one.refused == 0, "a video one program reads has three pictures, and it is never refused");
    check(two.ask() && imagesOf(kSizes[0]) == kForTwo, "a second reader of a video is served at once, with five pictures for the two");
    const int from = one.served;
    const bool both = read({&one, &two}, [&] { return one.served >= from + 40 && two.served >= 40; });
    check(both && one.refused == 0 && two.refused == 0, "two readers of a video are both served every time");

    const auto left = Clock::now();
    two.leaves();
    const std::set<uint64_t> before = one.images;
    one.images.clear();
    const bool fewer = read({&one}, [&] { return imagesOf(kSizes[0]) != kForTwo; });
    const auto after = std::chrono::duration_cast<Millis>(Clock::now() - left);
    const int then = one.served;
    const bool goesOn = read({&one}, [&] { return one.served >= then + 20; });
    std::printf("second_reader_test: %d pictures %lld ms after a reader left; the first had %s, the second %s\n", imagesOf(kSizes[0]),
                static_cast<long long>(after.count()), counts(one).c_str(), counts(two).c_str());
    check(fewer && imagesOf(kSizes[0]) == kForOne, "a video has three pictures again once one of two readers has left");
    check(after >= kAlone - 500ms, "the pictures of a reader that left are kept for ten seconds");
    check(goesOn && one.refused == 0 && std::ranges::includes(before, one.images), "the reader left goes on with the pictures it had");
}

void still(const Wallpapers& w) {
    const char* kGoals = "P4.756 (a still picture)";
    Desk d(config());
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "static", w.still("green"));
    if (!drawn(d, {0}, kGoals)) return;
    Reader one(d, 0, ":1.50"), two(d, 0, ":1.51");
    check(one.ask() && imagesOf(kSizes[0]) == kForOne, "a still wallpaper one program reads has three pictures");
    check(two.ask() && two.image == one.image && imagesOf(kSizes[0]) == kForTwo,
          "a second reader of a still wallpaper is handed its picture at once, with five for the two");
    const uint64_t shown = one.image;
    const auto left = Clock::now();
    two.leaves();
    const bool fewer = waitFor(kLimit, [&] { return imagesOf(kSizes[0]) != kForTwo; });
    const auto after = std::chrono::duration_cast<Millis>(Clock::now() - left);
    check(fewer && imagesOf(kSizes[0]) == kForOne, "a still wallpaper has three pictures again once one of two readers has left");
    check(after >= kAlone - 500ms, "the pictures of a reader that left a still wallpaper are kept for ten seconds");
    check(one.ask() && one.image == shown, "the picture of a still wallpaper stays up when there are fewer");
    const uint64_t generation = one.generation;
    d.wallpaper(0, "static", w.still("red"));
    check(read({&one}, [&] { return one.generation > generation; }), "the next still wallpaper is drawn and handed out");
}

// GOAL (P4.757): with no room for five pictures the second program is refused and the first goes on; once there is room
//       the second is told and served, where the picture moves and where it stands still.
// WHY-THIS-SHAPE: the still wallpaper's second reader asks once and then only when told, as a program does; that it was told
//       is read from the announcements, of which a still wallpaper has no other. The first reader is graded by never being refused.
// CONTROL: control_batch.sh 2027-01-01 (T90a), software driver, --phase fullCard, each alone, restored green;
//       backend/daemon/wallpaper_manager.cpp: deepenRingLocked() refusing everyone while the ring is short -> "FAIL: the first reader of a
//       video goes on beside one that is refused"; exportCurrentFrame() not asking it -> "FAIL: a second reader of a video is refused
//       on a full card"; settleRingsLocked() never trying again -> "FAIL: a refused reader of a video is served once the card has
//       room"; not telling after a try that succeeds -> "FAIL: a refused reader of a still wallpaper is told".
// COVERAGE-ASSERT: the card refused a picture on each screen before anything is read from it.
void fullCard(const Wallpapers& w) {
    const char* kGoals = "P4.757 (a full card)";
    Desk d(config());
    Room room(kSizes[0], kForOne);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    if (!drawn(d, {0}, kGoals)) return;
    Reader one(d, 0, ":1.50"), two(d, 0, ":1.51");
    if (!one.ask()) return check(false, "one reader fits on a full card");
    check(!two.ask() && two.reason == NoFrameReason::NoFreeImage, "a second reader of a video is refused on a full card");
    if (room.refused == 0) return harnessFailure("the card was never asked for more pictures, so nothing was short");
    const int from = one.served;
    check(read({&one, &two}, [&] { return one.served >= from + 40; }) && one.refused == 0 && two.served == 0 && imagesOf(kSizes[0]) == kForOne,
          "the first reader of a video goes on beside one that is refused");
    room.comesBack();
    const bool served = read({&one, &two}, [&] { return two.served >= 20; });
    check(served && one.refused == 0 && imagesOf(kSizes[0]) == kForTwo, "a refused reader of a video is served once the card has room");
    std::printf("second_reader_test: the first had %s, the second %s\n", counts(one).c_str(), counts(two).c_str());

    // The same, asked for once.
    Room small(kSizes[1], kForOne);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(1, "static", w.still("green"));
    if (!drawn(d, {1}, kGoals)) return;
    Reader first(d, 1, ":1.60"), second(d, 1, ":1.61");
    check(first.ask() && !second.ask() && small.refused > 0, "a second reader of a still wallpaper is refused on a full card");
    const std::size_t announced = d.pictures(1);
    small.comesBack();
    check(waitFor(kLimit, [&] { return d.pictures(1) > announced; }), "a refused reader of a still wallpaper is told once the card has room");
    check(second.ask() && second.image == first.image, "a refused reader of a still wallpaper is served when told");
}

// GOAL (P4.757): a reader refused on a full card is told and served once a stop has left one picture, which is anyone's.
// WHY-THIS-SHAPE: the card stays full, so only the stop can be what told it.
// CONTROL: control_batch.sh 2027-01-01 (T90a), software driver, --phase fullCardStopped, each alone, restored green;
//       backend/daemon/wallpaper_manager.cpp: settleRingsLocked() not telling of a ring of one -> "FAIL: a refused reader is told once a
//       stop has left one picture"; deepenRingLocked() without its `if (depth < 2) return true;` -> "FAIL: a refused reader is
//       served the one picture a stop left".
void fullCardStopped(const Wallpapers& w) {
    const char* kGoals = "P4.757 (a stop on a full card)";
    WallpaperManager::Config c = config();
    c.stopSettle = 200ms;
    Desk d(c);
    Room room(kSizes[0], kForOne);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "static", w.still("green"));
    if (!drawn(d, {0}, kGoals)) return;
    d.choose("stop");
    Reader one(d, 0, ":1.50"), two(d, 0, ":1.51");
    if (!one.ask() || two.ask()) return check(false, "the second reader of a still wallpaper is refused before the stop");
    const std::size_t announced = d.pictures(0);
    d.fullscreen("DP-1", true);
    if (!d.awaitStopped(true)) return check(false, "a fullscreen window puts the stop in force");
    check(waitFor(5s, [&] { return d.pictures(0) > announced; }), "a refused reader is told once a stop has left one picture");
    check(two.ask() && two.image == one.image && imagesOf(kSizes[0]) == 1, "a refused reader is served the one picture a stop left");
}

// GOAL (P4.757): a refused reader that stops asking ends the tries to make room for it, and is served at once if it asks later.
// WHY-THIS-SHAPE: the clock's rounds are given a time past the longest wait each, so one try falls due in every round for as
//       long as there are tries; waiting for them would take a minute, and "none since" would then be a matter of time.
// CONTROL: control_batch.sh 2027-01-01 (T90a), software driver, --phase stopsAsking, restored green: settleRingsLocked()
//       (backend/daemon/wallpaper_manager.cpp) without its end after the last call -> "FAIL: the tries for a reader that stopped asking end".
// COVERAGE-ASSERT: the first round made a try.
void stopsAsking(const Wallpapers& w) {
    const char* kGoals = "P4.757 (a reader that stops asking)";
    Desk d(config());
    Room room(kSizes[0], kForOne);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "static", w.still("green"));
    if (!drawn(d, {0}, kGoals)) return;
    Reader one(d, 0, ":1.50"), two(d, 0, ":1.51");
    if (!one.ask() || two.ask()) return check(false, "the second reader is refused on a full card");
    constexpr int kRounds = 12;
    std::vector<int> tries;
    bool busy = true;
    for (int i = 0; i < kRounds; ++i) {
        const int before = room.refused;
        if (!d.onWorker([&] {
                const ClockRound round = d.manager.advanceVideo(Clock::now() + 20s);
                busy = round.nextDue.has_value();
            })) return;
        tries.push_back(room.refused - before);
    }
    std::string seen;
    for (const int n : tries) seen += " " + std::to_string(n);
    std::printf("second_reader_test: tries in each round:%s\n", seen.c_str());
    if (tries.front() == 0) return check(false, "a refused reader is tried for again");
    check(std::all_of(tries.end() - 4, tries.end(), [](int n) { return n == 0; }) && !busy, "the tries for a reader that stopped asking end");
    room.comesBack();
    check(two.ask() && imagesOf(kSizes[0]) == kForTwo, "a reader that asks again later is served at once where there is room");
}

// GOAL (P4.758): a video two programs read goes on after a fullscreen stop that ends with no room for five pictures, and
//       both are served once there is room.
// WHY-THIS-SHAPE: both hold the one picture the stop left, so the screen needs five; the card has room for that one and three
//       more, which replace it. Which of the two is served meanwhile is whoever asks first, so the pictures served to
//       both are counted together.
// CONTROL: control_batch.sh 2027-01-01 (T90a), software driver, --phase stopEndsFull, each alone, restored green;
//       backend/daemon/wallpaper_manager.cpp: renderPassLocked() deciding that it keeps the frame before ensureImages(), the fault this
//       is for (on the card too), and ensureTargets() not making new images after the five could not be had -> both "FAIL: a video
//       two programs read goes on after a stop that ends on a full card".
// COVERAGE-ASSERT: a picture was refused as the stop ended, and both readers had the one picture.
void stopEndsFull() {
    const char* kGoals = "P4.758";
    WallpaperManager::Config c = config();
    c.stopSettle = 200ms;
    Desk d(c);
    Room room(kSizes[0], 1000);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    if (!drawn(d, {0}, kGoals)) return;
    d.choose("stop");
    Reader one(d, 0, ":1.50"), two(d, 0, ":1.51");
    if (!read({&one, &two}, [&] { return one.served >= 10 && two.served >= 10; })) return check(false, "two readers of a video are served before a stop");
    d.fullscreen("DP-1", true);
    if (!d.awaitStopped(true) || !d.settle()) return check(false, "a fullscreen window puts the stop in force");
    if (!one.ask() || !two.ask() || one.image != two.image || imagesOf(kSizes[0]) != 1) {
        return harnessFailure("the two readers do not both hold the one picture of the stop");
    }
    room.images = 1 + kForOne;
    const int served = one.served + two.served;
    d.fullscreen("DP-1", false);
    const bool goesOn = read({&one, &two}, [&] { return one.served + two.served >= served + 20; }, 15s);
    std::printf("second_reader_test: after the stop the first had %s, the second %s; %d refused by the card, %d pictures\n", counts(one).c_str(),
                counts(two).c_str(), room.refused.load(), imagesOf(kSizes[0]));
    if (room.refused == 0) return harnessFailure("nothing was short as the stop ended");
    check(goesOn, "a video two programs read goes on after a stop that ends on a full card");
    if (!goesOn) return;
    room.comesBack();
    const int first = one.served, second = two.served;
    check(read({&one, &two}, [&] { return one.served >= first + 20 && two.served >= second + 20; }),
          "both readers of the video are served after the stop once the card has room");
}

}  // namespace

int main() {
    g_testName = "second_reader_test";
    if (!listingPhasesOnly()) {
        if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    }
    ScratchDir scratch("second-reader");
    const ScratchStateHome stateHome;
    const Wallpapers w(scratch.path());
    if (!scratch.ok() || !stateHome.ok() || !w.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else if (!fs::exists(asset("wallpaper_tone.mp4"))) {
        notVerified("P4.756 to P4.758", "the video fixture was not generated");
    } else {
        if (phaseSelected("moving")) guardedPhase("moving", [&] { moving(); });
        if (phaseSelected("still")) guardedPhase("still", [&] { still(w); });
        if (phaseSelected("fullCard")) guardedPhase("fullCard", [&] { fullCard(w); });
        if (phaseSelected("fullCardStopped")) guardedPhase("fullCardStopped", [&] { fullCardStopped(w); });
        if (phaseSelected("stopsAsking")) guardedPhase("stopsAsking", [&] { stopsAsking(w); });
        if (phaseSelected("stopEndsFull")) guardedPhase("stopEndsFull", [&] { stopEndsFull(); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in second_reader_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
