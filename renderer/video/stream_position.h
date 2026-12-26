// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstdint>

namespace wallpaperx {

class VideoDecoder;

// Where one decoded picture lies in its file, for a decoder opened later on the same file to start
// there. Only a VideoDecoder makes one, and only for a picture it can find again. Apart from
// video_decoder.h so state that outlives a decoder can hold one without ffmpeg's headers.
class StreamPosition {
public:
    bool operator==(const StreamPosition&) const = default;

    // For a record that outlives the process, so the next one opens the same file there. A value read
    // back is only as good as the file being unchanged, which the record's keeper checks.
    int64_t stored() const { return m_timestamp; }
    static StreamPosition fromStored(int64_t stored) { return StreamPosition(stored); }

private:
    friend class VideoDecoder;
    explicit StreamPosition(int64_t timestamp) : m_timestamp(timestamp) {}
    // The picture's timestamp, in its stream's time base.
    int64_t m_timestamp;
};

// One stream's time base, in which its positions count: `num` / `den` seconds.
struct StreamClock {
    int num = 0;
    int den = 1;
    // Of the first picture at or after `time` on the stream's own timeline. As a decoder opened there goes: past the
    // stream's end it is the first picture.
    StreamPosition at(std::chrono::nanoseconds time) const {
        if (num <= 0 || den <= 0) return StreamPosition::fromStored(0);
        const __int128 unit = static_cast<__int128>(num) * 1'000'000'000;
        return StreamPosition::fromStored(static_cast<int64_t>(static_cast<__int128>(time.count()) * den / unit));
    }
};

}
