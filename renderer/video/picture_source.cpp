// SPDX-License-Identifier: GPL-3.0-or-later

#include "picture_source.h"

#include <utility>

namespace wallpaperx {

PictureSource::PictureSource(Device& device, const VideoFile& file, Playback playback,
                             std::optional<StreamPosition> startAt)
    : m_decoder(device, file, startAt), m_playback(playback) {}

std::variant<std::optional<DecodedFrame>, VideoDecoder::Dropping> PictureSource::decode(
    std::optional<uint32_t> dropLimit, PictureSkip skip) {
    if (dropLimit) return m_decoder.next(*dropLimit, skip);
    return m_decoder.next(skip);
}

void PictureSource::askDeviceThrough(std::function<bool()> ask) {
    if (!ask) {
        m_decoder.askDeviceThrough({});
        return;
    }
    m_decoder.askDeviceThrough([this, ask = std::move(ask)] {
        const auto asked = std::chrono::steady_clock::now();
        const bool healthy = ask();
        m_asking += std::chrono::steady_clock::now() - asked;
        return healthy;
    });
}

PictureSource::Step PictureSource::next(std::optional<uint32_t> dropLimit, PictureSkip skip) {
    const auto started = std::chrono::steady_clock::now();
    m_asking = {};
    const auto spend = [&] { m_spent += std::chrono::steady_clock::now() - started - m_asking; };
    auto step = decode(dropLimit, skip);
    const auto ended = [&] {
        const auto* const frame = std::get_if<std::optional<DecodedFrame>>(&step);
        return frame != nullptr && !*frame;
    };
    // Nothing returned yet, or in the whole of this pass, means a stream with nothing to show, which must not spin here.
    if (ended() && m_playback == Playback::Loop && m_returnedAny && !m_restarted) {
        m_restarted = Restarted{m_decoder.readThrough()};
        m_decoder.restart();
        step = decode(dropLimit, skip);
    }
    spend();
    if (std::holds_alternative<VideoDecoder::Dropping>(step)) return Dropping{};
    if (ended()) return End{};
    std::optional<DecodedFrame> frame = std::move(std::get<std::optional<DecodedFrame>>(step));
    const std::optional<Restarted> restarted = std::exchange(m_restarted, std::nullopt);
    const bool startsPass = restarted.has_value() || (!m_returnedAny && !m_decoder.startedMidStream());

    m_returnedAny = true;
    PictureTiming timing{frame->presentationTime(), frame->duration(), startsPass, frame->skip(),
                         restarted ? restarted->passEnded : std::nullopt, frame->keptThrough(), frame->readSince(),
                         std::exchange(m_spent, {}), frame->thinnedUnder()};
    return Picture{std::move(*frame), timing, m_decoder.deepestSkip(), m_decoder.softwareFromSetup()};
}

}
