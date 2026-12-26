// SPDX-License-Identifier: GPL-3.0-or-later

#include "chosen_picture.h"

#include <poll.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <span>
#include <utility>
#include <vector>

namespace wallpaperx {

namespace {

constexpr std::chrono::seconds kReadLimit{30};

// The process's word is a stranger's: whether a texture can be made of it.
bool holds(const ChosenPictureHeader& header)
{
    const auto side = [](std::uint32_t length, std::uint32_t most) { return length >= 1 && length <= most; };
    if (header.frames == 0) {
        return side(header.width, kChosenSide) && side(header.height, kChosenSide) &&
               header.levels == std::uint32_t(std::bit_width(std::max(header.width, header.height)));
    }
    if (header.frames < 2 || header.frames > kMaxChosenFrames || header.levels != 2) return false;
    if (!side(header.width, kMaxSheetSide) || !side(header.height, kMaxSheetSide)) return false;
    if (std::uint64_t(header.width) * header.height > kMaxSheetPixels) return false;
    if (!side(header.frameWidth, header.width) || !side(header.frameHeight, header.height)) return false;
    return header.columns >= 1 && std::uint64_t(header.columns) * header.frameWidth <= header.width &&
           std::uint64_t((header.frames - 1) / header.columns + 1) * header.frameHeight <= header.height;
}

} // namespace

std::expected<std::variant<we::ChosenTexture, we::ChosenVideo>, std::string> readChosenPicture(const std::string& path, const we::ChosenShape& shape,
                                                                                               std::stop_token stop)
{
    const auto failed = [] { return std::unexpected(std::string(kPictureReadFailed)); };
    auto process = PictureProcess::start(chosenRequest(shape, path), {}, kChosenFileBytes, kReadLimit);
    if (!process) return std::unexpected(std::move(process.error()));
    for (;;) {
        if (stop.stop_requested()) return failed();
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(process->deadline() - std::chrono::steady_clock::now());
        if (left.count() <= 0) return std::unexpected(std::string("reading it takes too long"));
        // Woken now and then only to see `stop`, while a file is being read.
        constexpr std::chrono::milliseconds kLook{100};
        pollfd wait{process->fd(), 0, 0};
        if (::poll(&wait, 1, int(std::min(left, kLook).count())) > 0) break;
    }
    const AlbumPictureExit exit = process->exit();
    if (exit == AlbumPictureExit::Video) return we::ChosenVideo{};
    if (exit == AlbumPictureExit::NotAPicture) return std::unexpected(std::string("it is not a PNG, JPEG or GIF picture or an MP4 or WebM video, or a broken one"));
    if (const auto why = wordsOf(exit)) return std::unexpected(std::string(*why));

    ChosenPictureHeader header;
    if (!process->read(&header, sizeof header, 0) || !holds(header)) return failed();
    std::vector<float> seconds(header.frames);
    std::size_t at = sizeof header;
    if (!process->read(seconds.data(), std::span(seconds).size_bytes(), at)) return failed();
    at += std::span(seconds).size_bytes();

    we::ChosenTexture out;
    out.stopped = header.stopped != 0;
    we::Texture& texture = out.texture;
    texture.width = texture.pictureWidth = header.width;
    texture.height = texture.pictureHeight = header.height;
    we::TextureImage& image = texture.images.emplace_back();
    std::size_t bytes = 0;
    for (std::uint32_t level = 0; level < header.levels; ++level) {
        const std::uint32_t width = std::max(header.width >> level, 1u), height = std::max(header.height >> level, 1u);
        image.levels.push_back({.width = width, .height = height, .decodedBytes = std::uint64_t(width) * height * 4});
        bytes += image.levels.back().decodedBytes;
    }
    if (header.frames > 0) {
        we::TextureFrames& frames = texture.frames.emplace();
        frames.frameSize = {header.frameWidth, header.frameHeight};
        for (std::uint32_t i = 0; i < header.frames; ++i) {
            if (!std::isfinite(seconds[i])) return failed();
            frames.frames.push_back({.image = 0, .seconds = std::clamp(seconds[i], we::kMinTextureFrameSeconds, 3600.0f),
                                     .x = float(i % header.columns * header.frameWidth), .y = float(i / header.columns * header.frameHeight),
                                     .ux = float(header.frameWidth), .uy = 0, .vx = 0, .vy = float(header.frameHeight)});
        }
    }
    out.bytes.resize_and_overwrite(bytes, [&](char* into, std::size_t size) { return process->read(into, size, at) ? size : 0; });
    if (out.bytes.size() != bytes) return failed();
    return out;
}

} // namespace wallpaperx
