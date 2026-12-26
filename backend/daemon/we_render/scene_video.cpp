// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_video.h"

#include "daemon/log_escape.h"
#include "vulkan/gpu_fault.h"
#include "vulkan/image_barrier.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <new>
#include <utility>

namespace wallpaperx::we {

namespace {

// Further on than this, in seconds, the file is opened again there instead of decoded up to it.
constexpr double kFarOn = 2;
// One that is as far behind by itself, for the pictures come too slowly or it was not seen, is opened no sooner than this after it came to
// the place it was last opened for: it shows pictures meanwhile.
constexpr std::chrono::seconds kBetweenCatchUps{2};
// Scripts that stop one playing say so a frame or two after, at the place it had then.
constexpr double kLateAnswer = 0.1;
// Later than this, those that no other needs are not decoded until it has caught up.
constexpr double kBehind = 0.25;
// Two times worked out in two ways are one within this.
constexpr double kHair = 1e-5;
// A place at the end is taken for one this much before it, where the last picture still stands.
constexpr double kBeforeEnd = 10 * kHair;
// Of a picture that does not say how long it is shown.
constexpr double kPictureLength = 1 / 30.0;
// Pictures after the end the file states are decoded and left out for so many seconds of them, then it is opened at its beginning.
constexpr double kMostBeyond = 0.5;
// How long one call may decode on this thread, or wait for the one that does, where it was not just opened.
constexpr std::chrono::milliseconds kStep{8};
// It is opened no sooner than this after the last time, so what sends it elsewhere at every frame does not have it opened at every one.
constexpr std::chrono::milliseconds kBetweenJumps{250};
// For the first picture of all, and how long at a time.
constexpr std::chrono::seconds kFirst{10};
constexpr std::chrono::milliseconds kFirstStep{10};
// How long it stands still after there was no memory for a decoder.
constexpr std::chrono::seconds kShortWait{1};

double inSeconds(std::chrono::nanoseconds time) { return std::chrono::duration<double>(time).count(); }

} // namespace

// As H.264 takes on an NVIDIA card.
std::uint64_t SceneVideo::decoderBytes(std::uint32_t width, std::uint32_t height) { return (64u << 20) + std::uint64_t(width) * height * 12; }

SceneVideo::SceneVideo(Device& device, VideoFile file, const SceneVideoMeans& means, const Placement& placement, const std::function<void()>& meanwhile)
    : m_device(device), m_file(std::move(file)), m_shaderDir(means.shaderDir), m_hooks(means.hooks), m_placement(placement)
{
    m_hooks.fromStart = true;
    m_hooks.ready = [ready = m_ready, told = means.hooks.ready] {
        ready->store(true, std::memory_order_release);
        if (told) told();
    };
    open(std::nullopt);
    const auto end = m_pipeline->declaredEnd();
    m_length = m_end = end ? inSeconds(*end - m_origin) : 0;
    if (!(m_length > 0)) throw WallpaperContentError("SceneVideo: the video does not say how long it is: " + m_file.path);
    if (!takeFirst(meanwhile)) throw WallpaperContentError("SceneVideo: the video gave no picture within ten seconds: " + m_file.path);
    m_usual = std::min(m_held->length, 1.0);
    m_extent = m_pipeline->pictureExtent();
}

bool SceneVideo::takeFirst(const std::function<void()>& meanwhile)
{
    const Clock::time_point end = Clock::now() + kFirst;
    for (;;) {
        const Taken taken = take(Clock::now() + kFirstStep, true);
        if (taken == Taken::Picture) return true;
        if (taken != Taken::NotYet) throw WallpaperContentError("SceneVideo: the video has no picture: " + m_file.path);
        if (Clock::now() >= end) return false;
        if (meanwhile) meanwhile();
    }
}

SceneVideo::~SceneVideo()
{
    m_pipeline.reset();
    if (!m_pass || !m_device.safeToFree("a scene's video")) return;
    if (m_target.framebuffer) vkDestroyFramebuffer(m_device.device(), m_target.framebuffer, nullptr);
    vkDestroyRenderPass(m_device.device(), m_pass, nullptr);
}

void SceneVideo::drawOnto(const AllocatedImage& image, VkImageView view, std::uint32_t width, std::uint32_t height, bool withoutRoom,
                          const std::function<void()>& meanwhile)
{
    m_pass = createOffscreenRenderPass(m_device.device(), VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, kRenderedLayout, "SceneVideo");
    m_target.image = image;
    m_target.view = view;
    m_target.width = width;
    m_target.height = height;
    VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer.renderPass = m_pass;
    framebuffer.attachmentCount = 1;
    framebuffer.pAttachments = &m_target.view;
    framebuffer.width = width;
    framebuffer.height = height;
    framebuffer.layers = 1;
    if (const VkResult result = vkCreateFramebuffer(m_device.device(), &framebuffer, nullptr, &m_target.framebuffer); result != VK_SUCCESS) {
        throwVkFailure("SceneVideo: vkCreateFramebuffer", result);
    }
    const bool drawn = guarded([&] {
        if (!m_pipeline) {
            open(std::nullopt);
            if (!takeFirst(meanwhile)) {
                rest();
                return false;
            }
        }
        show();
        return true;
    }, !withoutRoom);
    if (drawn) return;
    m_device.immediateSubmit([&](VkCommandBuffer cmd) {
        const VkImage held = m_target.image.image;
        const VkImageMemoryBarrier before = imageLayoutBarrier(held, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &before);
        const VkClearColorValue clear{};
        vkCmdClearColorImage(cmd, held, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &before.subresourceRange);
        const VkImageMemoryBarrier after = imageLayoutBarrier(held, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kRenderedLayout, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &after);
    });
    m_shown = {};
}

void SceneVideo::open(std::optional<double> at)
{
    rest();
    std::optional<StreamPosition> position;
    // The first picture at or after that is the one that is shown there.
    if (at) position = m_clock.at(m_origin + std::chrono::nanoseconds(std::int64_t((*at - m_usual) * 1e9) + 1));
    m_pipeline.emplace(m_device, m_file, m_shaderDir, VideoPipeline::Playback::Loop, position, m_hooks);
    m_origin = m_pipeline->timelineStart();
    m_clock = m_pipeline->clock();
}

void SceneVideo::rest() noexcept
{
    m_pipeline.reset();
    m_held.reset();
    m_last.reset();
    m_goingTo.reset();
    m_anew = false;
    m_owes = Owes::Nothing;
}

void SceneVideo::again(Clock::time_point at)
{
    m_owes = Owes::Another;
    m_again = at;
}

bool SceneVideo::mayOpen(Clock::time_point patience)
{
    const Clock::time_point now = Clock::now();
    if (now < m_opensAt || now >= patience) {
        again(std::max(m_opensAt, now));
        return false;
    }
    m_opensAt = now + kBetweenJumps;
    return true;
}

double SceneVideo::within(double place) const { return std::clamp(place, 0.0, std::max(m_end - kBeforeEnd, 0.0)); }

double SceneVideo::usualSlack() const { return std::min(std::max(2 * m_usual, kLateAnswer), m_length / 4); }

bool SceneVideo::sentElsewhere(const Course& now)
{
    const double before = m_course.rate;
    const double apart = std::max(now.seconds - m_course.seconds, 0.0);
    m_course = {std::fmod(m_course.place + std::min(before, now.rate) * apart, m_length), now.rate, now.seconds};
    // Either way round, whichever is the shorter.
    const double by = std::remainder(now.place - m_course.place, m_length);
    const double about = before > 0 ? kLateAnswer : kHair;
    // Its rate changed somewhere between the two.
    if (by < -about || by > std::abs(now.rate - before) * apart + about) return true;
    // Paused, or at another speed, it goes on from the place given, though the picture there may still be owed.
    if (now.rate != before) m_course.place = now.place;
    return false;
}

void SceneVideo::openFurtherBack(double place)
{
    m_back = m_back == 0 ? std::max(1.0, 4 * m_usual) : 8 * m_back;
    open(place - m_back > m_usual ? std::optional(place - m_back) : std::nullopt);
    m_goingTo = place;
}

SceneVideo::Picture SceneVideo::pictureOf(const PictureTiming& timing) const
{
    const std::optional<Picture>& before = m_held ? m_held : m_last;
    Picture out;
    out.starts = timing.startsPass || m_anew;
    out.next = out.starts && before;
    out.length = timing.duration && timing.duration->count() > 0 ? inSeconds(*timing.duration) : kPictureLength;
    out.start = timing.presentation    ? std::max(inSeconds(*timing.presentation - m_origin), 0.0)
                : before && !out.starts ? before->start + before->length
                                        : 0;
    return out;
}

bool SceneVideo::beyond(const Picture& picture) const { return picture.start >= m_length - kHair; }

SceneVideo::Taken SceneVideo::take(Clock::time_point until, bool wait, double behind)
{
    m_owes = Owes::Nothing;
    const PictureSkip skip = behind > kBehind ? PictureSkip::Unreferenced : PictureSkip::Nothing;
    for (;;) {
        m_ready->store(false, std::memory_order_release);
        auto step = m_pipeline->takeReady(skip, until);
        if (step == VideoPipeline::Decode::Pending && wait && Clock::now() < until) step = m_pipeline->decodeWithin(1, skip, until);
        switch (step) {
        case VideoPipeline::Decode::Decoded: {
            const PictureTiming timing = m_pipeline->timing();
            const Picture picture = pictureOf(timing);
            if (timing.passEnded) m_end = std::clamp(inSeconds(*timing.passEnded - m_origin), kHair, m_end);
            if (beyond(picture)) {
                if (picture.starts) return Taken::Failed;
                return picture.start > m_length + kMostBeyond ? Taken::FarBeyond : Taken::Beyond;
            }
            m_held = picture;
            m_anew = false;
            return Taken::Picture;
        }
        case VideoPipeline::Decode::Exhausted:
            return Taken::Failed;
        case VideoPipeline::Decode::Pending:
            m_owes = Owes::Picture;
            return Taken::NotYet;
        case VideoPipeline::Decode::Dropping:
            if (Clock::now() < until) break;
            again(until);
            return Taken::NotYet;
        }
    }
}

SceneVideo::Taken SceneVideo::look(Picture& after, Clock::time_point until, double behind)
{
    const PictureSkip skip = behind > kBehind ? PictureSkip::Unreferenced : PictureSkip::Nothing;
    for (;;) {
        m_ready->store(false, std::memory_order_release);
        std::optional<PictureTiming> timing;
        switch (m_pipeline->look(timing, skip, until)) {
        case VideoPipeline::Decode::Decoded:
            after = pictureOf(*timing);
            return beyond(after) ? Taken::Beyond : Taken::Picture;
        case VideoPipeline::Decode::Exhausted:
            return Taken::Failed;
        case VideoPipeline::Decode::Pending:
            m_owes = Owes::Picture;
            return Taken::NotYet;
        case VideoPipeline::Decode::Dropping:
            if (Clock::now() < until) break;
            again(until);
            return Taken::NotYet;
        }
    }
}

double SceneVideo::onward(double from, double to) const
{
    const double way = to - from;
    return way < -m_slack - kHair ? way + m_length : way;
}

double SceneVideo::late(double place) const
{
    if (!m_last) return place - m_held->start;
    const double due = m_held->start - m_last->start + (m_held->next ? m_length : 0);
    return onward(m_last->start, place) - due;
}

double SceneVideo::behind(double place) const
{
    if (m_held) return late(place) - m_held->length;
    return m_last ? onward(m_last->start, place) - m_last->length : 0;
}

void SceneVideo::show()
{
    m_pipeline->drawInto(m_target, m_placement);
    m_shown = *m_held;
    m_last = std::exchange(m_held, std::nullopt);
    m_shortSaid = false;
}

bool SceneVideo::guarded(const std::function<bool()>& work, bool passesShortage)
{
    const auto noMemory = [this](const char* what) {
        if (!std::exchange(m_shortSaid, true)) std::fprintf(stderr, "SceneRenderer: a video in the scene stands still for now: %s\n", what);
        rest();
        m_opensAt = Clock::now() + kShortWait;
        again(m_opensAt);
        return false;
    };
    try {
        return work();
    } catch (const WallpaperContentError& e) {
        std::fprintf(stderr, "SceneRenderer: a video in the scene stands still from here on: %s\n", sanitizeForLog(e.what()).c_str());
        rest();
        m_failed = true;
        return false;
    } catch (const ResourceExhausted& e) {
        if (passesShortage) throw;
        return noMemory(e.what());
    } catch (const std::bad_alloc&) {
        if (passesShortage) throw;
        return noMemory("out of memory");
    }
}

bool SceneVideo::stands(double place, double rate) const
{
    if (m_failed) return true;
    place = within(place);
    const bool shown = place >= m_shown.start - kHair && place < m_shown.start + m_shown.length;
    return shown && (m_length <= m_shown.length + kHair || (!m_pipeline && !(rate > 0)));
}

void SceneVideo::settled(double place)
{
    const double way = place - m_shown.start;
    if (way >= m_shown.length) {
        m_shown.length = way + kHair;
    } else if (way < 0 && way >= -m_slack - kHair) {
        m_shown.start = place;
        m_shown.length -= way;
    }
}

bool SceneVideo::bringTo(double place, double rate, double seconds, Clock::time_point patience)
{
    m_owes = Owes::Nothing;
    if (m_failed) return false;
    const Course now{place, rate, seconds};
    const bool sent = sentElsewhere(now);
    bool changed = false;
    if (!stands(place, rate)) {
        changed = guarded([&] { return play(place, sent, patience); });
        if (m_failed || m_owes != Owes::Nothing) return changed;
        settled(within(place));
    }
    m_course = now;
    return changed;
}

bool SceneVideo::play(double asked, bool sent, Clock::time_point patience)
{
    const double place = within(asked);
    const Clock::time_point begun = Clock::now();
    Clock::time_point until = begun + kStep;
    // Where it is on its way already it comes there first, else one sent elsewhere at every frame would never come anywhere.
    const bool elsewhere = sent && m_goingTo;
    const auto setOut = [&](bool opens) {
        if (opens) {
            if (!mayOpen(patience)) return false;
            open(place > m_usual ? std::optional(place) : std::nullopt);
            until = std::max(patience, begun + kStep);
        }
        m_slack = opens ? usualSlack() : 0;
        m_goingTo = place;
        m_course.place = asked;
        m_back = 0;
        return true;
    };
    if (!m_goingTo) m_slack = sent ? 0 : usualSlack();
    if ((!m_pipeline || (sent && !elsewhere)) && !setOut(!m_pipeline || behind(place) > kFarOn)) return false;
    bool changed = false;
    for (;;) {
        const double to = m_goingTo.value_or(place);
        const double past = behind(to);
        if (!m_goingTo && past > kFarOn && begun < patience && Clock::now() >= m_opensAt + kBetweenCatchUps) {
            if (!setOut(true)) return changed;
            continue;
        }
        if (!m_held && !(m_goingTo && m_last && past < -kHair)) {
            const Taken taken = take(until, m_goingTo || past > m_usual, past);
            if (taken == Taken::Failed) throw WallpaperContentError("the video has no more pictures: " + m_file.path);
            if (taken == Taken::NotYet) {
                // Only decoded ahead, and not due.
                if (m_last && past < -kHair) m_owes = Owes::Nothing;
                return changed;
            }
            if (taken == Taken::Beyond || taken == Taken::FarBeyond) {
                if (!m_last) {
                    openFurtherBack(to);
                } else if (taken == Taken::FarBeyond) {
                    if (!mayOpen(Clock::time_point::max())) return changed;
                    const std::optional<Picture> last = m_last;
                    const std::optional<double> goingTo = m_goingTo;
                    open(std::nullopt);
                    m_last = last;
                    m_goingTo = goingTo;
                    m_anew = true;
                }
                if (Clock::now() < until) continue;
                again(until);
                return changed;
            }
        }
        const double by = m_held ? late(to) : past;
        if (!m_goingTo && m_last && by < -kHair) return changed;
        if (m_held && !m_last && !m_held->starts && by < -m_usual - kHair) {
            openFurtherBack(to);
            if (Clock::now() < until) continue;
            again(until);
            return changed;
        }
        if (m_held && by >= m_held->length) {
            // Waited for, or one shown at fewer pictures than it has would fall ever further behind.
            Picture after;
            const Taken there = look(after, until, by);
            if (there == Taken::Picture || (there == Taken::Beyond && m_goingTo)) {
                const double stands = std::min(after.start, m_length) - m_held->start + (after.next ? m_length : 0);
                if (by >= stands - kHair) {
                    m_last = std::exchange(m_held, std::nullopt);
                    continue;
                }
                m_held->length = stands;
            } else if (there == Taken::NotYet && m_goingTo) {
                return changed;
            }
        }
        if (m_goingTo) {
            // It is there. What it is late by now is made up by playing on.
            m_goingTo.reset();
            m_slack = usualSlack();
            m_opensAt = std::max(m_opensAt, Clock::now());
            if (!elsewhere) continue;
            if (m_held && (!m_last || by >= -kHair)) {
                show();
                changed = true;
            }
            again(m_opensAt);
            return changed;
        }
        show();
        changed = true;
        if (m_owes != Owes::Nothing) return changed;
    }
}

std::optional<double> SceneVideo::nextIn(double place, double rate) const
{
    if (m_failed) return std::nullopt;
    if (m_owes == Owes::Another) return std::max(inSeconds(m_again - Clock::now()), 0.0);
    if (m_owes == Owes::Picture) return waited() ? std::optional(0.0) : std::nullopt;
    if (!(rate > 0) || m_length <= m_shown.length + kHair) return std::nullopt;
    place = std::clamp(place, 0.0, std::max(m_length - kBeforeEnd, 0.0));
    double on = m_shown.start + m_shown.length - place;
    if (m_held) on = m_last ? -late(place) : 0;
    // After the last picture nothing comes before the next pass.
    else if (place >= m_end - kBeforeEnd) on = m_length - place;
    // An hour, so that it is a time whatever the rate.
    return std::clamp(on / rate, 0.0, 3600.0);
}

} // namespace wallpaperx::we
