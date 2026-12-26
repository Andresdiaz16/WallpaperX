// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A video that stands in a scene for a texture: decoded as a video wallpaper is, on the graphics card where that can do it, and
// drawn picture by picture into one image the scene samples like any other. The scene's clock says where in the file it stands
// (bringTo()), so nothing here paces anything, and a renderer built again finds its place by that clock alone. Its sound is
// not played.
//
// It is decoded on a thread of its own from its first picture on, where the device lets one, and no call here waits longer for that than it
// is told or says. mpv and ffplay are the measure for the rest: a picture whose successor is due too is passed over, and one with a long
// gap after it stands. Sent elsewhere it shows nothing until it is there; sent elsewhere again meanwhile, it shows that place first and
// goes to the latest then, so one sent on at every frame shows its progress.
//
// GPU thread only, destruction included; must be destroyed before the Device.

#include "video/picture_source.h"
#include "video/video_file.h"
#include "video/video_pipeline.h"
#include "vulkan/device.h"
#include "vulkan/offscreen.h"

#include "resource_shortage.h"
#include "wallpaper_position.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace wallpaperx::we {

// What a scene is lent to play the videos in it.
struct SceneVideoMeans {
    // The renderer's own shaders, as VideoPipeline takes them. Empty: a scene plays no videos.
    std::string shaderDir;
    // `ready` as VideoPipeline's: the renderer's videoWaited() may have become true.
    VideoPipeline::DecodeHooks hooks;
    // No video holds a decoder while the scene is built, and want of memory for one is not thrown: it is left out, or stands still for now.
    bool withoutRoom = false;
    // Set as the scene that is built turns out to have one.
    bool* met = nullptr;
};

class SceneVideo {
public:
    using Clock = std::chrono::steady_clock;

    // Opens it and decodes its first picture, without which it is refused: WallpaperContentError, also for one that does not
    // say how long it is, or gives no picture within ten seconds. `placement`: how a picture lies in the image. `meanwhile` is called again
    // and again until that picture is there.
    SceneVideo(Device& device, VideoFile file, const SceneVideoMeans& means, const Placement& placement, const std::function<void()>& meanwhile = {});
    ~SceneVideo();
    SceneVideo(const SceneVideo&) = delete;
    SceneVideo& operator=(const SceneVideo&) = delete;

    // Of a picture as it is shown, turned as the file says.
    std::uint32_t width() const { return m_extent.width; }
    std::uint32_t height() const { return m_extent.height; }
    // Of one pass, in seconds; above 0.
    double length() const { return m_length; }

    // Draws its first picture into the image, of OffscreenTargetManager::kFormat, which stays the caller's and is drawn into from
    // here on. Once, before the first bringTo(). Opens it again where it rests, `meanwhile` as above; where that cannot be, the image is
    // clear until a bringTo() can, or it is failed(). Want of memory is thrown, unless `withoutRoom`.
    void drawOnto(const AllocatedImage& image, VkImageView view, std::uint32_t width, std::uint32_t height, bool withoutRoom,
                  const std::function<void()>& meanwhile = {});

    // Has it show the picture at `place`, in seconds from its beginning, or the last one ready before. True where that is another than
    // before. `rate`: how fast it plays from here on, 0 for one that stands; `seconds`: the scene's time, which with it tells a place that
    // playing came to from one it is sent to. The file is opened again where it rests, for a place far from there, and now and then where it
    // is far behind. For the picture of one just opened it waits until `patience`, else for a few milliseconds at most, and opens
    // none after that: nextIn() then says when to ask again. Never throws for the file or for want of memory: it is failed(), or tries later.
    bool bringTo(double place, double rate, double seconds, Clock::time_point patience);
    // Nothing is to be done for `place`: it shows what stands there, and is not to play on. One at rest needs a decoder where this is false.
    bool stands(double place, double rate) const;
    // When bringTo() is wanted again, in seconds of real time from now, `place` and `rate` being those of the last: for the next picture where
    // it plays, and playing or not for one it still owes. Nothing where only waited() or a call for somewhere else brings one.
    std::optional<double> nextIn(double place, double rate) const;
    // A picture that was due at the last bringTo(), and not decoded yet, is now. By another thread's doing: whoever goes by a change
    // of this looks at it before nextIn(), which answers 0 while it is so.
    bool waited() const { return m_owes == Owes::Picture && m_ready->load(std::memory_order_acquire); }

    // Holds a decoder and its pictures. rest() gives them up; the picture shown stays, and the next bringTo() opens it again.
    bool decoding() const { return m_pipeline.has_value(); }
    void rest() noexcept;
    // It cannot be played on, and stands still for good.
    bool failed() const { return m_failed; }

    // What a decoder holds of the graphics memory for pictures of this size, about.
    static std::uint64_t decoderBytes(std::uint32_t width, std::uint32_t height);

private:
    struct Picture {
        double start = 0;
        // How long it stands: as the file says, until the one after it is known.
        double length = 0;
        // The first of a pass; and of one after another.
        bool starts = false;
        bool next = false;
    };
    // Where it stands at the scene's time `seconds`, and how fast it plays.
    struct Course {
        double place = 0;
        double rate = 0;
        double seconds = 0;
    };
    // Beyond: one there is no place for, the file having pictures after the end it states; FarBeyond: long after it.
    enum class Taken { Picture, Beyond, FarBeyond, NotYet, Failed };
    // Why the last bringTo() came to no end: the picture is not decoded yet; or it is to be called again at m_again.
    enum class Owes { Nothing, Picture, Another };

    void open(std::optional<double> at);
    // False where there is none within ten seconds.
    bool takeFirst(const std::function<void()>& meanwhile);
    // `behind`: how much later, in seconds, a picture is wanted than the one that comes next.
    Taken take(Clock::time_point until, bool wait, double behind = 0);
    // The one after the picture held, which stays the next to take.
    Taken look(Picture& after, Clock::time_point until, double behind);
    Picture pictureOf(const PictureTiming& timing) const;
    bool beyond(const Picture& picture) const;
    bool play(double asked, bool sent, Clock::time_point patience);
    // Within the pictures it has.
    double within(double place) const;
    // Moves m_course on to `now`; whether that is somewhere else than playing brings it.
    bool sentElsewhere(const Course& now);
    // How long ago, in seconds of play, what stands after the newest picture it has was due at `place`; below 0 where that picture stands there.
    double behind(double place) const;
    double usualSlack() const;
    // Whether it may be opened now; if not, it is owed.
    bool mayOpen(Clock::time_point patience);
    void again(Clock::time_point at);
    // The picture shown is the one at `place`, whatever the file says of how long it stands.
    void settled(double place);
    // Opened at a place it has no picture for, as the one that stands there began long before: at an earlier one.
    void openFurtherBack(double place);
    // From one place to another the way it plays, past the end if need be; below 0 for one within m_slack before it.
    double onward(double from, double to) const;
    // How long ago, in seconds of play, the picture held was due at `place`; below 0 for one still to come.
    double late(double place) const;
    void show();
    // What `work` returns; false where it cannot be done, the video standing still from there on or for a while. `passesShortage`: want of
    // memory is thrown on.
    bool guarded(const std::function<bool()>& work, bool passesShortage = false);

    Device& m_device;
    VideoFile m_file;
    std::string m_shaderDir;
    VideoPipeline::DecodeHooks m_hooks;
    Placement m_placement;
    VkExtent2D m_extent{};
    double m_length = 0;
    // Up to where it was found to have pictures: what is longer than those is its sound.
    double m_end = 0;
    // How long the file says a picture is shown, which two places are told apart by.
    double m_usual = 0;
    std::chrono::nanoseconds m_origin{};
    StreamClock m_clock;

    // The decode thread's too, which may outlive this.
    std::shared_ptr<std::atomic<bool>> m_ready = std::make_shared<std::atomic<bool>>(false);
    std::optional<VideoPipeline> m_pipeline;
    // Decoded last, and not drawn yet.
    std::optional<Picture> m_held;
    // The picture drawn or passed over before that; nothing since the file was opened.
    std::optional<Picture> m_last;
    // What the image shows.
    Picture m_shown;
    // The place it is on its way to, before which it shows nothing: one the file was opened for, or it was sent to.
    std::optional<double> m_goingTo;
    // How much before that it was opened, by openFurtherBack().
    double m_back = 0;
    // Opened at the beginning in the middle of a pass, whose end is all beyond().
    bool m_anew = false;
    // The place it last set out for or showed the picture of, moved on since as playing moves it.
    Course m_course;
    // How far before a picture its place may lie for it to stand there: one opened at a place may begin a little after it.
    double m_slack = 0;
    // It is not opened before then.
    Clock::time_point m_opensAt{};
    Owes m_owes = Owes::Nothing;
    Clock::time_point m_again{};
    bool m_failed = false;
    // Want of memory is said, and no picture has been drawn since.
    bool m_shortSaid = false;

    OffscreenTarget m_target;
    VkRenderPass m_pass = VK_NULL_HANDLE;
};

} // namespace wallpaperx::we
