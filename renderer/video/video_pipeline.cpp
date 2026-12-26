// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_pipeline.h"

#include "../vulkan/device.h"
#include "../vulkan/offscreen.h"

#include <exception>
#include <new>
#include <stdexcept>
#include <utility>
#include <variant>

namespace wallpaperx {

VideoPipeline::VideoPipeline(Device& device, const VideoFile& file, const std::string& shaderDir,
                             Playback playback, std::optional<StreamPosition> startAt, DecodeHooks hooks)
    : m_device(device),
      m_shaderDir(shaderDir),
      m_hooks(std::move(hooks)),
      m_decoding(std::make_unique<PictureSource>(device, file, playback, startAt)),
      m_deepest(std::get<std::unique_ptr<PictureSource>>(m_decoding)->decoder().deepestSkip()),
      m_origin(std::get<std::unique_ptr<PictureSource>>(m_decoding)->decoder().timelineStart()),
      m_declaredEnd(std::get<std::unique_ptr<PictureSource>>(m_decoding)->decoder().declaredEnd()),
      m_clock(std::get<std::unique_ptr<PictureSource>>(m_decoding)->decoder().clock()) {
    decodeAheadIfSafe();
}

bool VideoPipeline::renderNext(OffscreenTargetManager& targets, const OffscreenTarget& target) {
    // Asserted here as well as in the two halves: the abort has to name the entry point the
    // caller used, not the one it delegates to.
    m_device.assertGpuThread("VideoPipeline::renderNext");
    if (!decodeNext()) return false;
    draw(targets, target, Placement{});
    return true;
}

bool VideoPipeline::decodeNext() {
    m_device.assertGpuThread("VideoPipeline::decodeNext");
    if (decode(std::nullopt, std::nullopt, Waiting::ForPicture) != Decode::Decoded) return false;
    convert();
    return true;
}

VideoPipeline::Decode VideoPipeline::decodeWithin(uint32_t dropLimit, PictureSkip skip, Until until) {
    m_device.assertGpuThread("VideoPipeline::decodeWithin");
    return decode(dropLimit, skip, Waiting::ForPicture, until);
}

VideoPipeline::Decode VideoPipeline::takeReady(PictureSkip skip, Until until) {
    m_device.assertGpuThread("VideoPipeline::takeReady");
    return decode(1, skip, Waiting::Never, until);
}

VideoPipeline::Decode VideoPipeline::look(std::optional<PictureTiming>& next, PictureSkip skip, Until until) {
    m_device.assertGpuThread("VideoPipeline::look");
    if (auto* ahead = std::get_if<std::unique_ptr<DecodeAhead>>(&m_decoding); ahead != nullptr && !m_looked) {
        const std::optional<std::optional<PictureTiming>> there = (*ahead)->look(skip, until);
        if (!there) return Decode::Pending;
        next = *there;
        return next ? Decode::Decoded : Decode::Exhausted;
    }
    if (!m_looked) {
        PictureSource::Step step = decodeHere(1, skip, until);
        if (std::holds_alternative<PictureSource::Dropping>(step)) return Decode::Dropping;
        if (std::holds_alternative<PictureSource::End>(step)) return Decode::Exhausted;
        m_looked = std::move(std::get<PictureSource::Picture>(step));
    }
    next = m_looked->timing;
    return Decode::Decoded;
}

void VideoPipeline::convert() {
    m_device.assertGpuThread("VideoPipeline::convert");
    if (!m_unconverted) return;
    const std::optional<StreamPosition> position = m_unconverted->position();
    // The new renderer is complete before the old one is freed, so a picture it refuses leaves the
    // old renderer, the picture and the target as they were. The old renderer's destructor waits
    // for the draws still reading the picture it holds.
    if (!m_renderer || YcbcrRenderer::shapeOf(*m_unconverted) != m_renderer->shape()) {
        m_renderer = std::make_unique<YcbcrRenderer>(m_device, std::move(*m_unconverted), m_shaderDir);
    } else {
        m_renderer->show(std::move(*m_unconverted));
    }
    m_convertedPosition = position;
    m_unconverted.reset();
}

VideoPipeline::Decode VideoPipeline::decode(std::optional<uint32_t> dropLimit, std::optional<PictureSkip> skip,
                                            Waiting waiting, Until until) {
    if (m_looked) {
        hold(std::move(*std::exchange(m_looked, std::nullopt)));
        return Decode::Decoded;
    }
    if (auto* ahead = std::get_if<std::unique_ptr<DecodeAhead>>(&m_decoding)) {
        std::optional<DecodeAhead::Item> item = waiting == Waiting::ForPicture
                                                    ? (*ahead)->wait(skip, until)
                                                    : (*ahead)->take(skip.value_or(PictureSkip::Nothing));
        return item ? accept(std::move(*item)) : Decode::Pending;
    }
    PictureSource::Step step = decodeHere(dropLimit, skip, until);
    if (std::holds_alternative<PictureSource::Dropping>(step)) return Decode::Dropping;
    if (std::holds_alternative<PictureSource::End>(step)) return Decode::Exhausted;
    hold(std::move(std::get<PictureSource::Picture>(step)));
    return Decode::Decoded;
}

// What this thread decodes, handed on to a decode thread once that can be.
PictureSource::Step VideoPipeline::decodeHere(std::optional<uint32_t> dropLimit, std::optional<PictureSkip> skip, Until until) {
    PictureSource& source = *std::get<std::unique_ptr<PictureSource>>(m_decoding);
    source.decoder().giveUpAt(until);
    PictureSource::Step step = source.next(dropLimit, skip.value_or(PictureSkip::Nothing));
    source.decoder().giveUpAt(Until::max());
    if (std::holds_alternative<PictureSource::Picture>(step)) decodeAheadIfSafe();
    return step;
}

VideoPipeline::Decode VideoPipeline::accept(DecodeAhead::Item item) {
    if (auto* picture = std::get_if<PictureSource::Picture>(&item)) {
        hold(std::move(*picture));
        return Decode::Decoded;
    }
    if (std::holds_alternative<PictureSource::End>(item)) return Decode::Exhausted;
    std::rethrow_exception(std::get<std::exception_ptr>(item));
}

void VideoPipeline::hold(PictureSource::Picture picture) {
    m_timing = picture.timing;
    m_deepest = picture.deepest;
    m_softwareFromSetup = picture.softwareFromSetup;
    m_unconverted = std::move(picture.frame);
}

// After a picture, which settles whether the device decodes the stream; or before the first, when the
// decoder has a start to make that reads the file up to its position, or the caller asks for it, whatever its path. Any
// other stream decoded in software from its first picture stays on this thread; one the decode thread already holds keeps
// decoding there if it settles in software, which touches no queue. So does a stream on a system that had
// no thread to give, which is told once. Out of memory leaves the source on this thread, to try again
// after the next picture.
void VideoPipeline::decodeAheadIfSafe() {
    std::unique_ptr<PictureSource>& source = std::get<std::unique_ptr<PictureSource>>(m_decoding);
    const VideoDecoder& decoder = source->decoder();
    const bool eligible = decoder.path() == VideoDecoder::Path::Hardware || decoder.startPending() || m_hooks.fromStart;
    if (m_noDecodeThread || !eligible || !m_device.queuesInternallySynchronized()) return;
    std::unique_ptr<DecodeAhead> ahead;
    try {
        ahead = DecodeAhead::start(m_device, source, m_hooks.around, m_hooks.ready);
    } catch (const std::bad_alloc&) {
        return;
    }
    if (ahead) {
        m_decoding = std::move(ahead);
    } else {
        m_noDecodeThread = true;
    }
}

void VideoPipeline::leaveUnshown(std::span<const std::chrono::nanoseconds> spacings, uint8_t number) {
    m_device.assertGpuThread("VideoPipeline::leaveUnshown");
    const std::optional<NumberedGrids> grids =
        spacings.empty() ? std::nullopt : std::optional(NumberedGrids{ShowGrids(m_origin, spacings), number});
    if (auto* ahead = std::get_if<std::unique_ptr<DecodeAhead>>(&m_decoding)) {
        (*ahead)->leaveUnshown(grids);
    } else {
        std::get<std::unique_ptr<PictureSource>>(m_decoding)->decoder().leaveUnshown(grids);
    }
}

bool VideoPipeline::shows(std::span<const std::chrono::nanoseconds> spacings) const {
    const PictureTiming& picture = timing();
    if (!picture.presentation || !picture.duration || spacings.empty()) return true;
    return ShowGrids(m_origin, spacings).shows(*picture.presentation, *picture.duration);
}

bool VideoPipeline::shownFromSoftware() const {
    // The renderer is the one the last picture drawn was converted into: draw() converts before it shows.
    if (!m_renderer) throw std::logic_error("VideoPipeline::shownFromSoftware: no picture has been drawn");
    return m_renderer->shape().storage == DecodedFrame::Storage::HostPlanes;
}

VideoPipeline::PictureTiming VideoPipeline::timing() const {
    if (!m_timing) throw std::logic_error("VideoPipeline::timing: no picture has been decoded");
    return *m_timing;
}

VkExtent2D VideoPipeline::pictureExtent() const {
    if (!m_unconverted && !m_renderer) throw std::logic_error("VideoPipeline::pictureExtent: no picture has been decoded");
    const YcbcrRenderer::Shape shape = m_unconverted ? YcbcrRenderer::shapeOf(*m_unconverted) : m_renderer->shape();
    const VkExtent2D stored = shape.visible.extent;
    return shape.orientation.swapsAxes() ? VkExtent2D{stored.height, stored.width} : stored;
}

void VideoPipeline::draw(OffscreenTargetManager& targets, const OffscreenTarget& target, const Placement& placement) {
    m_device.assertGpuThread("VideoPipeline::draw");
    convert();
    // A renderer exists exactly once a picture has been converted into it, so this is the one
    // state that has nothing to show.
    if (!m_renderer) throw std::logic_error("VideoPipeline::draw: no picture has been decoded");
    m_renderer->place(placement);
    targets.render(*m_renderer, target);
    m_shownPosition = m_convertedPosition;
}

void VideoPipeline::drawInto(const OffscreenTarget& picture, const Placement& placement) {
    m_device.assertGpuThread("VideoPipeline::drawInto");
    convert();
    if (!m_renderer) throw std::logic_error("VideoPipeline::drawInto: no picture has been decoded");
    m_renderer->place(placement);
    m_renderer->submit(m_device, [&](VkCommandBuffer cmd) { static_cast<void>(m_renderer->record(cmd, picture)); });
    m_shownPosition = m_convertedPosition;
}

}
