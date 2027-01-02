// SPDX-License-Identifier: GPL-3.0-or-later

#include "media_file.h"

#include "frame_look.h"
#include "picture_limits.h"

#include "../../renderer/video/accepted_video.h"
#include "../../renderer/video/ffmpeg_fd_io.h"
#include "../../renderer/video/video_orientation.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <QBuffer>
#include <QFile>
#include <QImageReader>
#include <QTransform>

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>

namespace wallpaperx {

namespace {

constexpr MediaFormat kFormats[] = {
    {"mp4", "an MP4 video", MediaFormat::Holds::Mp4},
    {"webm", "a WebM video", MediaFormat::Holds::Matroska},
    {"mkv", "a Matroska video", MediaFormat::Holds::Matroska},
    {"mov", "a QuickTime video", MediaFormat::Holds::Mp4},
    {"png", "a PNG picture", MediaFormat::Holds::Png},
    {"jpg", "a JPEG picture", MediaFormat::Holds::Jpeg},
    {"jpeg", "a JPEG picture", MediaFormat::Holds::Jpeg},
    {"webp", "a WebP picture", MediaFormat::Holds::WebP},
};

// The preview's longest side: the library and the panel show none larger.
constexpr int kPreviewSide = 1280;
constexpr int kIoBufferBytes = 256 * 1024;

QString notAsNamed(const MediaFormat& format)
{
    return QStringLiteral("Its name says it is %1, but it is not.").arg(QLatin1StringView(format.name));
}

QString tooLarge(QSize size)
{
    return QStringLiteral("At %1 by %2 pixels it is larger than WallpaperX can show.").arg(size.width()).arg(size.height());
}

QString notEnoughMemory()
{
    return QStringLiteral("There is not enough memory to read it.");
}

// `size`, made to fit a square of `side` when it does not, its shape kept.
QSize fitting(QSize size, int side)
{
    return std::max(size.width(), size.height()) > side ? size.scaled(side, side, Qt::KeepAspectRatio).expandedTo({1, 1}) : size;
}

// ---- pictures

// A file's bytes in order, read in blocks.
class ByteReader {
public:
    ByteReader(int fd, const std::atomic<bool>& cancelled) : m_fd(fd), m_cancelled(cancelled) {}

    // -1 at the end, at an error, or once stopped.
    int next()
    {
        if (m_at == m_held) {
            m_from += m_held;
            m_at = 0;
            m_held = m_cancelled ? 0 : std::max<ssize_t>(::pread(m_fd, m_block, sizeof m_block, m_from), 0);
            if (m_held == 0) {
                return -1;
            }
        }
        return m_block[m_at++];
    }
    // Big-endian; -1 as next().
    int next16()
    {
        const int high = next();
        const int low = next();
        return high < 0 || low < 0 ? -1 : high << 8 | low;
    }
    bool skip(int count)
    {
        while (count > 0 && next() >= 0) {
            --count;
        }
        return count == 0;
    }

private:
    int m_fd;
    const std::atomic<bool>& m_cancelled;
    off_t m_from = 0;
    ssize_t m_held = 0;
    ssize_t m_at = 0;
    unsigned char m_block[64 * 1024];
};

// Whether the daemon's reader (stb_image) shows the JPEG whole: a frame it knows, and nothing but markers it knows from
// there to the end marker. Without one it leaves a progressive picture's memory as it was allocated, and says it was read.
// No answer about the coded data itself; false only costs a copy as PNG.
bool jpegReadsAsItStands(int fd, const std::atomic<bool>& cancelled)
{
    const auto bytes = std::make_unique<ByteReader>(fd, cancelled);
    if (bytes->next16() != 0xffd8) {
        return false;
    }
    bool framed = false;
    int marker = -1;
    for (;;) {
        if (marker < 0) {
            if (bytes->next() != 0xff) {
                return false;
            }
            do {
                marker = bytes->next();
            } while (marker == 0xff);
        }
        if (marker == 0xd9) {
            return framed;
        }
        const bool frame = marker >= 0xc0 && marker <= 0xc2;
        const bool scan = marker == 0xda;
        const bool known = marker == 0xc4 || marker == 0xdb || marker == 0xdd || marker == 0xfe || (marker >= 0xe0 && marker <= 0xef);
        const int left = bytes->next16() - 2;
        if ((frame && framed) || (scan && !framed) || !(frame || scan || known) || left < 0 || !bytes->skip(left)) {
            return false;
        }
        framed = framed || frame;
        marker = -1;
        // The coded data runs to the next marker that is neither a zero, which stands for a plain 0xff, nor a restart.
        while (scan && marker < 0) {
            int byte = bytes->next();
            while (byte == 0xff) {
                byte = bytes->next();
                if (byte > 0 && byte != 0xff && !(byte >= 0xd0 && byte <= 0xd7)) {
                    marker = byte;
                }
            }
            if (byte < 0) {
                return false;
            }
        }
    }
}

// Blends `picture` over black where any of it is see-through, which the daemon does not do: it draws the colours stored
// there. Whether any was; nothing, `picture` lost, when there is not enough memory.
std::optional<bool> flattened(QImage& picture)
{
    if (!picture.hasAlphaChannel()) {
        return false;
    }
    // Premultiplied is blended over black already, once its alpha is dropped. In place where the two are stored alike,
    // as most pictures with alpha are read: a second copy of a large one may not fit.
    picture.convertTo(QImage::Format_ARGB32_Premultiplied);
    if (picture.isNull()) {
        return std::nullopt;
    }
    bool seeThrough = false;
    for (int y = 0; y < picture.height(); ++y) {
        const std::span line(reinterpret_cast<QRgb*>(picture.scanLine(y)), std::size_t(picture.width()));
        for (QRgb& pixel : line) {
            seeThrough = seeThrough || qAlpha(pixel) != 255;
            pixel |= 0xff000000u;
        }
    }
    picture.reinterpretAsFormat(QImage::Format_RGB32);
    return seeThrough;
}

std::expected<MediaRead, QString> readPicture(int fd, const MediaFormat& format, const std::atomic<bool>& cancelled)
{
    unsigned char head[26] = {};
    const ssize_t got = ::pread(fd, head, sizeof head, 0);
    const auto startsWith = [&head, got](std::string_view bytes, std::size_t at = 0) {
        return got >= ssize_t(at + bytes.size()) && std::memcmp(head + at, bytes.data(), bytes.size()) == 0;
    };
    const char* reads = nullptr;
    switch (format.holds) {
    case MediaFormat::Holds::Png:
        reads = startsWith("\x89PNG\r\n\x1a\n") ? "png" : nullptr;
        break;
    case MediaFormat::Holds::Jpeg:
        reads = startsWith("\xff\xd8\xff") ? "jpeg" : nullptr;
        break;
    case MediaFormat::Holds::WebP:
        reads = startsWith("RIFF") && startsWith("WEBP", 8) ? "webp" : nullptr;
        break;
    case MediaFormat::Holds::Mp4:
    case MediaFormat::Holds::Matroska:
        break;
    }
    if (reads == nullptr) {
        return std::unexpected(notAsNamed(format));
    }
    if (!QImageReader::supportedImageFormats().contains(reads)) {
        return std::unexpected(QStringLiteral("This computer's Qt has no reader for %1 pictures installed.")
                                   .arg(QString::fromLatin1(reads).toUpper()));
    }
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::DontCloseHandle) || !file.seek(0)) {
        return std::unexpected(QStringLiteral("It cannot be read: %1.").arg(file.errorString()));
    }
    QImageReader reader(&file, reads);
    reader.setAutoTransform(true);
    // Before it is decoded: the daemon would refuse it, and it could take any amount of memory.
    const QSize size = reader.size();
    const bool sixteenBit = format.holds == MediaFormat::Holds::Png && head[24] == 16;
    if (!size.isEmpty() && peakDecodeBytes(std::uint32_t(size.width()), std::uint32_t(size.height()), sixteenBit) > kMaxPeakDecodeBytes) {
        return std::unexpected(tooLarge(size));
    }
    // Only WebP says so: an animated PNG reads as its still.
    if (reader.supportsAnimation() && reader.imageCount() > 1) {
        return std::unexpected(QStringLiteral("It is an animated picture, and WallpaperX shows only still ones."));
    }
    const bool turned = reader.transformation() != QImageIOHandler::TransformationNone;
    QImage picture = reader.read();
    if (cancelled) {
        return std::unexpected(importStopped());
    }
    if (picture.isNull()) {
        return std::unexpected(QStringLiteral("It is damaged, or stored in a way WallpaperX cannot read."));
    }
    const auto seeThrough = flattened(picture);
    if (!seeThrough) {
        return std::unexpected(notEnoughMemory());
    }
    const QSize kept = fitting(picture.size(), kMaxPictureSide);
    const bool tooLong = kept != picture.size();
    if (tooLong) {
        picture = picture.scaled(kept, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    MediaRead read;
    const QSize small = fitting(picture.size(), kPreviewSide);
    read.preview = (small == picture.size() ? picture : picture.scaled(small, Qt::IgnoreAspectRatio, Qt::SmoothTransformation))
                       .convertToFormat(QImage::Format_RGB32);
    if (read.preview.isNull()) {
        return std::unexpected(notEnoughMemory());
    }
    const bool asItStands = !turned && !*seeThrough && !tooLong && format.holds != MediaFormat::Holds::WebP
                            && (format.holds != MediaFormat::Holds::Jpeg || jpegReadsAsItStands(fd, cancelled));
    if (cancelled) {
        return std::unexpected(importStopped());
    }
    if (!asItStands) {
        read.redrawn = std::move(picture);
    }
    return read;
}

// ---- videos

// How far into the video a frame for the preview is looked for, best first: past an intro, not at the end, and the start
// last. At each, the first of a few frames that is not blank; from the start, the first at all, of the first kFramesPassed
// and then of one in kFramesBetweenLooks.
constexpr double kPlaces[] = {0.1, 0.3, 0.5, 0.7, 0.0};
constexpr int kFramesLookedAt = 12;
constexpr int kFramesBetweenLooks = 30;
// Passed over unseen on the way to a place from the frame decoding can start at. Where the way is longer, the frames
// there are looked at instead. From the start each of as many is looked at, so a clip no longer than this has none unseen.
constexpr int kFramesPassed = 300;
// What the whole search has decoded at most, in packets, one a frame: a file is not trusted, so neither its length nor
// where it says it can be started from may set the work. Over a minute and a half of a blank start at 30 frames a second.
constexpr int kPacketsDecoded = 3600;

// readFd() that fails once `cancelled`, so a stop ends whatever FFmpeg is doing: its own interrupt_callback is not asked
// while it reads through an I/O context it did not open.
struct StoppableFd {
    int fd;
    const std::atomic<bool>& cancelled;

    static int read(void* opaque, uint8_t* buffer, int size)
    {
        auto* self = static_cast<StoppableFd*>(opaque);
        return self->cancelled ? AVERROR_EXIT : ffmpeg_fd::readFd(&self->fd, buffer, size);
    }
    static int64_t seek(void* opaque, int64_t offset, int whence)
    {
        return ffmpeg_fd::seekFd(&static_cast<StoppableFd*>(opaque)->fd, offset, whence);
    }
};

// avformat_find_stream_info() that decodes no frame larger than kMaxVideoPixels to learn what a stream holds.
int findStreamInfo(AVFormatContext* format)
{
    // It reads one per stream it was given, however many it finds.
    std::vector<AVDictionary*> options(format->nb_streams);
    for (AVDictionary*& stream : options) {
        av_dict_set_int(&stream, "max_pixels", kMaxVideoPixels, 0);
    }
    const int found = avformat_find_stream_info(format, options.data());
    for (AVDictionary*& stream : options) {
        av_dict_free(&stream);
    }
    return found;
}

struct OpenVideo {
    AVIOContext* io = nullptr;
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    int stream = -1;
    int decoded = 0;
    bool draining = false;

    ~OpenVideo()
    {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        // The format context before the I/O context it reads through, which FFmpeg never frees for us.
        avformat_close_input(&format);
        ffmpeg_fd::closeReader(io);
    }

    // The next frame, in `frame`. False at the end, at an error, after kPacketsDecoded in all, or once stopped.
    bool next(const std::atomic<bool>& cancelled)
    {
        while (!cancelled) {
            av_frame_unref(frame);
            const int received = avcodec_receive_frame(codec, frame);
            if (received == 0) {
                // As the daemon guesses it, from the size as coded; the frame's own has the cropped edges left out.
                frame->colorspace = accepted_video::matrixOf(frame->colorspace, std::uint32_t(std::max(codec->coded_width, frame->width)),
                                                             std::uint32_t(std::max(codec->coded_height, frame->height)));
                return true;
            }
            // A damaged packet costs its own frame, whether this says so or avcodec_send_packet() does.
            if (received == AVERROR_INVALIDDATA) {
                continue;
            }
            if (received != AVERROR(EAGAIN) || draining || decoded == kPacketsDecoded) {
                return false;
            }
            if (av_read_frame(format, packet) < 0) {
                draining = true;
                avcodec_send_packet(codec, nullptr);
                continue;
            }
            if (packet->stream_index == stream) {
                avcodec_send_packet(codec, packet);
                ++decoded;
            }
            av_packet_unref(packet);
        }
        return false;
    }
};

// Why the daemon would refuse to draw `frame`; empty when it would not.
QString refusalOf(const AVFrame& frame)
{
    const auto* layout = av_pix_fmt_desc_get(AVPixelFormat(frame.format));
    if (!accepted_video::planarYcbcr(layout)) {
        return QStringLiteral("Its pictures are stored in a form WallpaperX cannot show (%1).")
            .arg(QString::fromLatin1(layout != nullptr ? layout->name : "unknown"));
    }
    if (accepted_video::coloursWithoutConversion(frame.color_trc, frame.color_primaries, frame.colorspace)) {
        return {};
    }
    return frame.color_trc == AVCOL_TRC_SMPTE2084 || frame.color_trc == AVCOL_TRC_ARIB_STD_B67
               ? QStringLiteral("It is an HDR video, which WallpaperX cannot show.")
               : QStringLiteral("Its colours are of a kind WallpaperX cannot show, such as those made for HDR.");
}

// As the daemon shows it: turned as the file says.
QImage smallPictureOf(const AVFrame& frame, const AVCodecParameters& stream)
{
    const QSize size = fitting({frame.width, frame.height}, kPreviewSide);
    QImage image(size, QImage::Format_RGB32);
    const std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scaler(
        sws_getContext(frame.width, frame.height, AVPixelFormat(frame.format), size.width(), size.height(),
                       Q_BYTE_ORDER == Q_LITTLE_ENDIAN ? AV_PIX_FMT_BGR0 : AV_PIX_FMT_0RGB,
                       SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, nullptr, nullptr, nullptr),
        &sws_freeContext);
    if (!scaler || image.isNull()) {
        return {};
    }
    // Those refusalOf() accepts have the same number there.
    sws_setColorspaceDetails(scaler.get(), sws_getCoefficients(frame.colorspace),
                             accepted_video::fullRange(frame.color_range, AVPixelFormat(frame.format)),
                             sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    uint8_t* const planes[4] = {image.bits(), nullptr, nullptr, nullptr};
    const int strides[4] = {int(image.bytesPerLine()), 0, 0, 0};
    if (sws_scale(scaler.get(), frame.data, frame.linesize, 0, frame.height, planes, strides) <= 0) {
        return {};
    }
    // The scaler writes a see-through video's alpha into the byte RGB32 needs full; the daemon draws such a video opaque.
    for (int y = 0; y < image.height(); ++y) {
        for (QRgb& pixel : std::span(reinterpret_cast<QRgb*>(image.scanLine(y)), std::size_t(image.width()))) {
            pixel |= 0xff000000u;
        }
    }
    const Orientation turned = orientationOf(stream);
    return turned == Orientation{} ? image : image.transformed(QTransform(turned.a, turned.b, turned.c, turned.d, 0, 0));
}

std::expected<MediaRead, QString> readVideo(int fd, const MediaFormat& format, const std::atomic<bool>& cancelled)
{
    // A stop makes FFmpeg fail as damage does, so it is asked about before any other reason is given.
    const auto refusal = [&cancelled](QString why) { return std::unexpected(cancelled ? importStopped() : std::move(why)); };
    const QString damaged = QStringLiteral("It is damaged: no picture can be read from it.");
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        return refusal(damaged);
    }
    StoppableFd source{fd, cancelled};
    OpenVideo video;
    video.io = ffmpeg_fd::openReader(&source, kIoBufferBytes, &StoppableFd::read, &StoppableFd::seek);
    video.format = video.io != nullptr ? avformat_alloc_context() : nullptr;
    video.packet = av_packet_alloc();
    video.frame = av_frame_alloc();
    if (video.format == nullptr || video.packet == nullptr || video.frame == nullptr
        || !ffmpeg_fd::readOnlyThrough(video.format, video.io)) {
        return refusal(notEnoughMemory());
    }
    AVDictionary* options = nullptr;
    // One name of FFmpeg's reader for the family; the name's ending does not tell apart those in it.
    av_dict_set(&options, "format_whitelist", format.holds == MediaFormat::Holds::Mp4 ? "mp4" : "matroska", 0);
    // Frees the format context on failure, never the I/O context.
    const int opened = avformat_open_input(&video.format, "", nullptr, &options);
    av_dict_free(&options);
    if (opened < 0) {
        return refusal(notAsNamed(format));
    }
    // What the file says itself: a stream too large to look into is left without a size.
    QList<QSize> said;
    for (unsigned i = 0; i < video.format->nb_streams; ++i) {
        said.append({video.format->streams[i]->codecpar->width, video.format->streams[i]->codecpar->height});
    }
    if (findStreamInfo(video.format) < 0) {
        return refusal(damaged);
    }
    // As the daemon picks it.
    video.stream = av_find_best_stream(video.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video.stream < 0 || (video.format->streams[video.stream]->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
        return refusal(QStringLiteral("It holds no video, only sound."));
    }
    for (unsigned i = 0; i < video.format->nb_streams; ++i) {
        if (int(i) != video.stream) {
            video.format->streams[i]->discard = AVDISCARD_ALL;
        }
    }
    AVStream& stream = *video.format->streams[video.stream];
    for (const QSize size : {said.value(video.stream), QSize(stream.codecpar->width, stream.codecpar->height)}) {
        if (int64_t(size.width()) * size.height() > kMaxVideoPixels) {
            return refusal(tooLarge(size));
        }
    }
    const AVCodec* decoder = avcodec_find_decoder(stream.codecpar->codec_id);
    if (decoder == nullptr) {
        return refusal(QStringLiteral("It is coded as %1, which this computer cannot play.")
                           .arg(QString::fromLatin1(avcodec_get_name(stream.codecpar->codec_id))));
    }
    video.codec = avcodec_alloc_context3(decoder);
    if (video.codec == nullptr) {
        return refusal(notEnoughMemory());
    }
    video.codec->thread_count = 4;
    // The coded pictures may be larger than the file says above.
    video.codec->max_pixels = kMaxVideoPixels;
    if (avcodec_parameters_to_context(video.codec, stream.codecpar) < 0 || avcodec_open2(video.codec, decoder, nullptr) < 0) {
        return refusal(damaged);
    }
    video.codec->pkt_timebase = stream.time_base;

    const int64_t start = video.format->start_time != AV_NOPTS_VALUE ? video.format->start_time : 0;
    const int64_t duration = std::max<int64_t>(video.format->duration, 0);
    QImage brightest;
    double brightness = -1;
    int64_t startedAt = AV_NOPTS_VALUE;
    for (const double place : kPlaces) {
        const bool fromStart = place == 0;
        if (duration == 0 && !fromStart) {
            continue;
        }
        const int64_t at = start + int64_t(double(duration) * place);
        const int64_t wanted = av_rescale_q(at, AV_TIME_BASE_Q, stream.time_base);
        // A file that cannot seek is read on from where it is.
        av_seek_frame(video.format, -1, at, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(video.codec);
        video.draining = false;
        int seen = 0;
        int looked = 0;
        while ((fromStart || looked < kFramesLookedAt) && video.next(cancelled)) {
            const int64_t shownAt = video.frame->best_effort_timestamp;
            const bool timed = shownAt != AV_NOPTS_VALUE;
            if (++seen == 1 && !fromStart && timed) {
                // Decoding starts where it did for the place before: what lies past there is left to reading on from the
                // start. Told by where it landed, as the file's index may not hold every frame it can be started from.
                if (shownAt == startedAt) {
                    break;
                }
                startedAt = shownAt;
            }
            const bool onTheWay = !fromStart && timed && shownAt < wanted && seen <= kFramesPassed;
            const bool betweenLooks = fromStart && seen > kFramesPassed && seen % kFramesBetweenLooks != 0;
            if (onTheWay || betweenLooks) {
                continue;
            }
            ++looked;
            if (const QString why = refusalOf(*video.frame); !why.isEmpty()) {
                return refusal(why);
            }
            QImage picture = smallPictureOf(*video.frame, *stream.codecpar);
            if (picture.isNull()) {
                continue;
            }
            const FrameLook look = frameLook(picture);
            if (!look.blank && !oneColour(picture)) {
                return MediaRead{std::move(picture), {}};
            }
            if (look.brightness > brightness) {
                brightness = look.brightness;
                brightest = std::move(picture);
            }
        }
        if (cancelled) {
            return std::unexpected(importStopped());
        }
    }
    if (brightest.isNull()) {
        return refusal(damaged);
    }
    // Blank wherever it was looked at.
    return MediaRead{std::move(brightest), {}};
}

} // namespace

QString importStopped()
{
    return QStringLiteral("The import was stopped.");
}

std::span<const MediaFormat> mediaFormats()
{
    return kFormats;
}

const MediaFormat* mediaFormatOf(QByteArrayView fileName)
{
    const qsizetype dot = fileName.lastIndexOf('.');
    if (dot < 0) {
        return nullptr;
    }
    const QByteArrayView suffix = fileName.sliced(dot + 1);
    const auto* found = std::ranges::find_if(kFormats, [suffix](const MediaFormat& format) {
        return suffix.compare(format.suffix, Qt::CaseInsensitive) == 0;
    });
    return found == std::end(kFormats) ? nullptr : found;
}

std::expected<MediaRead, QString> readMedia(int fd, const MediaFormat& format, const std::atomic<bool>& cancelled)
{
    return format.isVideo() ? readVideo(fd, format, cancelled) : readPicture(fd, format, cancelled);
}

QByteArray encoded(const QImage& picture, const char* format, int quality)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    return picture.save(&buffer, format, quality) ? bytes : QByteArray();
}

} // namespace wallpaperx
