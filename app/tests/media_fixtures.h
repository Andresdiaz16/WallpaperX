// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Small videos and pictures drawn and coded by the test itself, for the tests of importing them. Videos are MPEG-4
// part 2, or Motion JPEG, whose encoders every FFmpeg build has.

#include "wpx_fixtures.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <QColor>
#include <QImage>
#include <QPainter>
#include <QSize>

#include <array>
#include <functional>
#include <memory>

namespace wallpaperx::apptest {

// A picture nobody would call blank or one colour: `colour`, fading to a third of its light across, with a bright bar.
inline QImage scenePicture(QColor colour, QSize size = {320, 180}) {
    QImage image(size, QImage::Format_RGB32);
    QPainter painter(&image);
    QLinearGradient across(0, 0, size.width(), 0);
    across.setColorAt(0, colour);
    across.setColorAt(1, colour.darker(300));
    painter.fillRect(image.rect(), across);
    painter.fillRect(size.width() / 3, 0, size.width() / 10, size.height(), colour.lighter(150));
    return image;
}

inline QImage plainPicture(QColor colour, QSize size = {320, 180}) {
    QImage image(size, QImage::Format_RGB32);
    image.fill(colour);
    return image;
}

// The mean difference of the channels, 0 to 255, both seen at 64x36; 255 where either is null or their shapes differ.
inline double pictureDistance(const QImage& a, const QImage& b) {
    if (a.isNull() || b.isNull() || std::abs(double(a.width()) / a.height() - double(b.width()) / b.height()) > 0.05 * a.width() / a.height()) {
        return 255;
    }
    const auto small = [](const QImage& image) {
        return image.convertToFormat(QImage::Format_RGB32).scaled(64, 36, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    };
    const QImage x = small(a), y = small(b);
    double sum = 0;
    for (int row = 0; row < 36; ++row) {
        for (int column = 0; column < 64; ++column) {
            const QRgb p = x.pixel(column, row), q = y.pixel(column, row);
            sum += std::abs(qRed(p) - qRed(q)) + std::abs(qGreen(p) - qGreen(q)) + std::abs(qBlue(p) - qBlue(q));
        }
    }
    return sum / (64 * 36 * 3);
}

inline QByteArray imageBytes(const QImage& image, const char* format, int quality = -1) {
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    return image.save(&buffer, format, quality) ? bytes : QByteArray();
}

struct VideoSpec {
    const char* muxer = "mp4";
    // Or AV_CODEC_ID_MJPEG, every frame alone, whose decoder says so of a damaged one: MPEG-4's hides it.
    AVCodecID codec = AV_CODEC_ID_MPEG4;
    int frames = 60;
    // Frames from one that decoding can start at to the next, at most 600; at `frames` or more there is one alone.
    int keyEvery = 12;
    std::function<QImage(int)> picture;
    AVColorTransferCharacteristic transfer = AVCOL_TRC_UNSPECIFIED;
    // What the file says its size is, where that is not the pictures' own.
    QSize said;
    // The first four numbers of the mark that says which way up it is shown: a step (x, y) in the pictures, y down, is
    // (a*x + c*y, b*x + d*y) on the screen. Not written where it changes nothing.
    std::array<int, 4> turn{1, 0, 0, 1};
    // The packet of every frame it answers true for is overwritten past its start code.
    std::function<bool(int)> damaged;
};

// Writes it at `path`. Empty string on success.
[[nodiscard]] inline QString writeVideo(const QString& path, const VideoSpec& spec) {
    const QImage first = spec.picture(0);
    const AVCodec* encoder = avcodec_find_encoder(spec.codec);
    if (encoder == nullptr) {
        return QStringLiteral("FFmpeg has no such encoder");
    }
    const auto freeCodec = [](AVCodecContext* c) { avcodec_free_context(&c); };
    const std::unique_ptr<AVCodecContext, decltype(freeCodec)> codec(avcodec_alloc_context3(encoder), freeCodec);
    codec->width = first.width();
    codec->height = first.height();
    codec->time_base = {1, 30};
    codec->framerate = {30, 1};
    codec->pix_fmt = spec.codec == AV_CODEC_ID_MJPEG ? AV_PIX_FMT_YUVJ420P : AV_PIX_FMT_YUV420P;
    codec->gop_size = spec.keyEvery;
    codec->max_b_frames = 0;
    codec->thread_count = 1;
    codec->flags |= AV_CODEC_FLAG_QSCALE | AV_CODEC_FLAG_GLOBAL_HEADER;
    codec->global_quality = FF_QP2LAMBDA * 3;
    // Or a cut would get a frame of its own to start at.
    av_opt_set_int(codec->priv_data, "sc_threshold", 1'000'000'000, 0);
    if (avcodec_open2(codec.get(), encoder, nullptr) < 0) {
        return QStringLiteral("the encoder did not open");
    }
    AVFormatContext* made = nullptr;
    const QByteArray name = QFile::encodeName(path);
    if (avformat_alloc_output_context2(&made, nullptr, spec.muxer, name.constData()) < 0) {
        return QStringLiteral("FFmpeg writes no %1").arg(QString::fromLatin1(spec.muxer));
    }
    const auto freeFormat = [](AVFormatContext* c) {
        avio_closep(&c->pb);
        avformat_free_context(c);
    };
    const std::unique_ptr<AVFormatContext, decltype(freeFormat)> format(made, freeFormat);
    AVStream* stream = avformat_new_stream(format.get(), nullptr);
    stream->time_base = codec->time_base;
    stream->avg_frame_rate = codec->framerate;
    if (avcodec_parameters_from_context(stream->codecpar, codec.get()) < 0) {
        return QStringLiteral("the stream could not be described");
    }
    if (!spec.said.isEmpty()) {
        stream->codecpar->width = spec.said.width();
        stream->codecpar->height = spec.said.height();
    }
    if (spec.transfer != AVCOL_TRC_UNSPECIFIED) {
        stream->codecpar->color_trc = spec.transfer;
        stream->codecpar->color_primaries = AVCOL_PRI_BT2020;
        stream->codecpar->color_space = AVCOL_SPC_BT2020_NCL;
    }
    if (const auto [a, b, c, d] = spec.turn; spec.turn != VideoSpec().turn) {
        const int32_t mark[9] = {a * 65536, b * 65536, 0, c * 65536, d * 65536, 0, 0, 0, 1 << 30};
        AVPacketSideData* held = av_packet_side_data_new(&stream->codecpar->coded_side_data, &stream->codecpar->nb_coded_side_data,
                                                         AV_PKT_DATA_DISPLAYMATRIX, sizeof mark, 0);
        if (held == nullptr) {
            return QStringLiteral("no memory for the mark");
        }
        std::memcpy(held->data, mark, sizeof mark);
    }
    if (avio_open(&format->pb, name.constData(), AVIO_FLAG_WRITE) < 0 || avformat_write_header(format.get(), nullptr) < 0) {
        return QStringLiteral("%1 could not be begun").arg(path);
    }
    const std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scaler(
        sws_getContext(first.width(), first.height(), AV_PIX_FMT_BGR0, first.width(), first.height(), codec->pix_fmt, SWS_BICUBIC,
                       nullptr, nullptr, nullptr),
        &sws_freeContext);
    const auto freeFrame = [](AVFrame* f) { av_frame_free(&f); };
    const std::unique_ptr<AVFrame, decltype(freeFrame)> frame(av_frame_alloc(), freeFrame);
    frame->format = codec->pix_fmt;
    frame->width = codec->width;
    frame->height = codec->height;
    const auto freePacket = [](AVPacket* p) { av_packet_free(&p); };
    const std::unique_ptr<AVPacket, decltype(freePacket)> packet(av_packet_alloc(), freePacket);
    if (!scaler || av_frame_get_buffer(frame.get(), 0) < 0) {
        return QStringLiteral("no memory for a frame");
    }
    int written = 0;
    int keys = 0;
    for (int i = 0; i <= spec.frames; ++i) {
        if (i < spec.frames) {
            const QImage picture = i == 0 ? first : spec.picture(i);
            const uint8_t* const from[4] = {picture.constBits(), nullptr, nullptr, nullptr};
            const int fromLines[4] = {int(picture.bytesPerLine()), 0, 0, 0};
            if (av_frame_make_writable(frame.get()) < 0
                || sws_scale(scaler.get(), from, fromLines, 0, picture.height(), frame->data, frame->linesize) <= 0) {
                return QStringLiteral("a frame could not be converted");
            }
            frame->pts = i;
            frame->quality = codec->global_quality;
        }
        if (avcodec_send_frame(codec.get(), i < spec.frames ? frame.get() : nullptr) < 0) {
            return QStringLiteral("a frame could not be coded");
        }
        while (avcodec_receive_packet(codec.get(), packet.get()) == 0) {
            keys += (packet->flags & AV_PKT_FLAG_KEY) != 0 ? 1 : 0;
            if (spec.damaged && spec.damaged(int(packet->pts))) {
                std::memset(packet->data + 4, 0xff, size_t(std::max(packet->size - 4, 0)));
            }
            packet->stream_index = stream->index;
            packet->duration = 1;
            av_packet_rescale_ts(packet.get(), codec->time_base, stream->time_base);
            if (av_interleaved_write_frame(format.get(), packet.get()) < 0) {
                return QStringLiteral("a frame could not be written");
            }
            ++written;
        }
    }
    if (av_write_trailer(format.get()) < 0) {
        return QStringLiteral("%1 could not be finished").arg(path);
    }
    const int wantKeys = (spec.frames + spec.keyEvery - 1) / spec.keyEvery;
    return written == spec.frames && keys == wantKeys
               ? QString()
               : QStringLiteral("%1 frames were written with %2 to start at, not %3 with %4").arg(written).arg(keys).arg(spec.frames).arg(wantKeys);
}

// A Matroska file holding sound and no video. Empty string on success.
[[nodiscard]] inline QString writeSoundOnly(const QString& path) {
    AVFormatContext* format = nullptr;
    const QByteArray name = QFile::encodeName(path);
    if (avformat_alloc_output_context2(&format, nullptr, "matroska", name.constData()) < 0) {
        return QStringLiteral("FFmpeg writes no Matroska");
    }
    AVStream* stream = avformat_new_stream(format, nullptr);
    stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    stream->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    stream->codecpar->sample_rate = 8000;
    stream->codecpar->bits_per_coded_sample = 16;
    av_channel_layout_default(&stream->codecpar->ch_layout, 1);
    stream->time_base = {1, 8000};
    AVPacket* packet = av_packet_alloc();
    bool ok = av_new_packet(packet, 1600) == 0;
    if (ok) {
        std::memset(packet->data, 0, 1600);
        packet->pts = packet->dts = 0;
        packet->duration = 800;
        packet->flags |= AV_PKT_FLAG_KEY;
        ok = avio_open(&format->pb, name.constData(), AVIO_FLAG_WRITE) >= 0 && avformat_write_header(format, nullptr) >= 0
             && av_interleaved_write_frame(format, packet) >= 0 && av_write_trailer(format) >= 0;
    }
    av_packet_free(&packet);
    avio_closep(&format->pb);
    avformat_free_context(format);
    return ok ? QString() : QStringLiteral("%1 could not be written").arg(path);
}

// An animated WebP of the two stills, put together from what Qt writes for each.
inline QByteArray animatedWebp(const QImage& one, const QImage& two) {
    QByteArray body("WEBP");
    const auto chunk = [&body](const char* tag, const QByteArray& data) {
        body.append(tag, 4);
        media::littleEndian(body, quint32(data.size()), 4);
        body.append(data);
        if (data.size() % 2 != 0) body.append('\0');
    };
    QByteArray canvas = QByteArray::fromHex("02000000");
    media::littleEndian(canvas, quint32(one.width() - 1), 3);
    media::littleEndian(canvas, quint32(one.height() - 1), 3);
    chunk("VP8X", canvas);
    chunk("ANIM", QByteArray(6, '\0'));
    for (const QImage& still : {one, two}) {
        QByteArray frame(6, '\0');
        media::littleEndian(frame, quint32(still.width() - 1), 3);
        media::littleEndian(frame, quint32(still.height() - 1), 3);
        media::littleEndian(frame, 100, 3);
        frame.append('\0');
        frame.append(imageBytes(still, "WEBP", 100).mid(12));
        chunk("ANMF", frame);
    }
    QByteArray out("RIFF");
    media::littleEndian(out, quint32(body.size()), 4);
    return out + body;
}

// The start of a PNG that says it is `size`, with right checksums, and hardly any of its data.
inline QByteArray pngSaying(QSize size) {
    QByteArray out = QByteArray::fromHex("89504e470d0a1a0a");
    const auto chunk = [&out](const char* tag, const QByteArray& data) {
        media::bigEndian(out, quint32(data.size()), 4);
        quint32 crc = 0xffffffffu;
        for (const char c : tag + data) {
            crc ^= quint8(c);
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0xedb88320u : 0);
            }
        }
        out.append(tag + data);
        media::bigEndian(out, ~crc, 4);
    };
    QByteArray header;
    media::bigEndian(header, quint32(size.width()), 4);
    media::bigEndian(header, quint32(size.height()), 4);
    chunk("IHDR", header + QByteArray::fromHex("0802000000"));
    // The size is asked for only once the picture's data begins.
    chunk("IDAT", QByteArray::fromHex("789c6360"));
    return out;
}

// `jpeg` marked to be shown turned 90 degrees clockwise (EXIF orientation 6).
inline QByteArray turnedJpeg(QByteArray jpeg) {
    const QByteArray payload = QByteArray("Exif\0\0", 6)
                               + QByteArray::fromHex("49492a0008000000" "0100" "120103000100000006000000" "00000000");
    QByteArray mark = QByteArray::fromHex("ffe1");
    media::bigEndian(mark, quint32(payload.size() + 2), 2);
    return jpeg.insert(2, mark + payload);
}

} // namespace wallpaperx::apptest
