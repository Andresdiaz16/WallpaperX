// SPDX-License-Identifier: GPL-3.0-or-later

// wallpaperx-album-picture: reads one album picture, or one the user chose for a scene, for the daemon (album_picture.h). Started by
// it, never by hand.

#include "album_picture.h"
#include "chosen_picture.h"

#include "preview_start.h"
#include "wallpaper_file.h"
#include "we_compat/confinement.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_MAX_DIMENSIONS 8192
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <stb_image.h>
#pragma GCC diagnostic pop

namespace wallpaperx {

namespace {

using we::Color;

// The decoder's worst for a picture of the largest side and file accepted, 28 bytes a pixel (we_compat/texture.cpp), with the
// file twice, and the memory file: a limit for what means harm, and no picture accepted runs into it.
constexpr std::uint64_t kMemoryBytes = 9ull << 28;
static_assert(kMemoryBytes > 28ull * STBI_MAX_DIMENSIONS * STBI_MAX_DIMENSIONS + 3 * kMaxAlbumFileBytes +
                                 std::max({kAlbumFileBytes, kMaxAlbumBase64Bytes, kChosenFileBytes}));
constexpr rlim_t kProcessorSeconds = 4;
// A chosen GIF is read to its end, twice, but for one of more than kMostGifPixels over its frames, which stands still.
constexpr rlim_t kChosenProcessorSeconds = 20;
constexpr std::uint64_t kMostGifPixels = 640ull << 20;

struct Pixels {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
    const std::uint8_t* at(std::uint32_t x, std::uint32_t y) const { return rgba.data() + (std::size_t(y) * width + x) * 4; }
};

// Each pixel the mean of those it stands for, their colour by how much of it is seen: what hides under a clear one would
// darken the edge of what does not. `row`: how many pixels one row is from the next, where that is not `width`.
Pixels shrunk(const std::uint8_t* from, std::uint32_t width, std::uint32_t height, std::uint32_t toWidth, std::uint32_t toHeight, std::uint32_t row = 0)
{
    if (row == 0) row = width;
    Pixels out{toWidth, toHeight, std::vector<std::uint8_t>(std::size_t(toWidth) * toHeight * 4)};
    const auto edge = [](std::uint32_t i, std::uint32_t from, std::uint32_t to) { return std::uint32_t(std::uint64_t(i) * from / to); };
    for (std::uint32_t y = 0; y < toHeight; ++y) {
        const std::uint32_t y0 = edge(y, height, toHeight);
        const std::uint32_t y1 = std::max(edge(y + 1, height, toHeight), y0 + 1);
        for (std::uint32_t x = 0; x < toWidth; ++x) {
            const std::uint32_t x0 = edge(x, width, toWidth);
            const std::uint32_t x1 = std::max(edge(x + 1, width, toWidth), x0 + 1);
            std::array<std::uint64_t, 4> sum{};
            for (std::uint32_t v = y0; v < y1; ++v) {
                for (std::uint32_t u = x0; u < x1; ++u) {
                    const std::uint8_t* pixel = from + (std::size_t(v) * row + u) * 4;
                    for (std::size_t c = 0; c < 3; ++c) sum[c] += std::uint64_t(pixel[c]) * pixel[3];
                    sum[3] += pixel[3];
                }
            }
            const std::uint64_t count = std::uint64_t(y1 - y0) * (x1 - x0);
            std::uint8_t* to = out.rgba.data() + (std::size_t(y) * toWidth + x) * 4;
            for (std::size_t c = 0; c < 3 && sum[3] > 0; ++c) to[c] = std::uint8_t((sum[c] + sum[3] / 2) / sum[3]);
            to[3] = std::uint8_t((sum[3] + count / 2) / count);
        }
    }
    return out;
}

struct Side {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};
// No side longer than `most`, its shape kept.
Side fittedTo(Side side, std::uint32_t most)
{
    const double scale = std::min(1.0, double(most) / std::max(side.width, side.height));
    const auto length = [scale](std::uint32_t of) { return std::uint32_t(std::max(1L, std::lround(of * scale))); };
    return {length(side.width), length(side.height)};
}
Pixels fitted(const std::uint8_t* from, std::uint32_t width, std::uint32_t height, std::uint32_t most)
{
    const Side to = fittedTo({width, height}, most);
    return shrunk(from, width, height, to.width, to.height);
}

// ---- a GIF -----------------------------------------------------------------------------------------

// One frame at a time by stb_image's own steps, as stbi_load_gif_from_memory() keeps every frame of the file at once.
class GifFrames {
public:
    explicit GifFrames(std::span<const std::uint8_t> bytes) : m_gif(static_cast<stbi__gif*>(std::calloc(1, sizeof(stbi__gif))))
    {
        if (m_gif == nullptr) throw std::bad_alloc();
        stbi__start_mem(&m_context, bytes.data(), int(bytes.size()));
    }
    ~GifFrames()
    {
        std::free(m_gif->out);
        std::free(m_gif->background);
        std::free(m_gif->history);
        std::free(m_gif);
    }
    GifFrames(const GifFrames&) = delete;
    GifFrames& operator=(const GifFrames&) = delete;

    // Nothing at the end, and at a broken frame.
    std::optional<TimedFrame<Pixels>> next()
    {
        const bool first = m_gif->out == nullptr;
        int channels = 0;
        // Null for the picture two frames back: what was there before the last frame, kept as the background, is the same.
        const stbi_uc* const out = stbi__gif_load_next(&m_context, m_gif, &channels, STBI_rgb_alpha, nullptr);
        // Its mark for the end is the context's own address.
        if (out == nullptr || out == reinterpret_cast<const stbi_uc*>(&m_context)) return std::nullopt;
        const std::size_t size = std::size_t(m_gif->w) * std::size_t(m_gif->h) * 4;
        // stb_image fills what the first frame leaves out with the background colour, its red and blue swapped, and not when
        // that is the table's first; here it is clear, and filled below.
        for (std::size_t i = 0; first && i < size / 4; ++i) {
            if (m_gif->history[i] == 0) std::memset(m_gif->out + i * 4, 0, 4);
        }
        Pixels frame{std::uint32_t(m_gif->w), std::uint32_t(m_gif->h), {out, out + size}};
        // As Qt has it for the app: without a transparent colour, what no frame covers is the background colour. A table of
        // the whole file's, which that colour is from, is flag 0x80.
        m_transparent |= m_gif->transparent >= 0;
        if (!m_transparent && (m_gif->flags & 0x80) != 0) {
            // Blue first.
            const stbi_uc* const color = m_gif->pal[m_gif->bgindex];
            const std::array<std::uint8_t, 4> background{color[2], color[1], color[0], 255};
            for (std::size_t i = 0; i < size; i += 4) {
                if (frame.rgba[i + 3] == 0) std::ranges::copy(background, frame.rgba.begin() + std::ptrdiff_t(i));
            }
        }
        return TimedFrame<Pixels>{std::move(frame), shownForMs(m_gif->delay)};
    }

private:
    stbi__context m_context{};
    stbi__gif* m_gif;
    // Whether a frame so far had a transparent colour.
    bool m_transparent = false;
};

bool isGif(std::span<const std::uint8_t> bytes)
{
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return text.starts_with("GIF87a") || text.starts_with("GIF89a");
}

// ---- a JPEG's turn ---------------------------------------------------------------------------------

// The orientation its Exif tag gives, 1 to 8 as Exif numbers them: 1, upright, without one.
int orientationOf(std::span<const std::uint8_t> jpeg)
{
    if (jpeg.size() < 2 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) return 1;
    for (std::size_t at = 2; at + 4 <= jpeg.size() && jpeg[at] == 0xFF;) {
        const std::uint8_t marker = jpeg[at + 1];
        // One fill byte more.
        if (marker == 0xFF) {
            ++at;
            continue;
        }
        const std::size_t length = std::size_t(jpeg[at + 2]) << 8 | jpeg[at + 3];
        // The picture itself begins, or it is broken.
        if (marker == 0xDA || length < 2 || length > jpeg.size() - at - 2) return 1;
        std::span<const std::uint8_t> tiff = jpeg.subspan(at + 4, length - 2);
        at += 2 + length;
        constexpr std::string_view kExif("Exif\0\0", 6);
        if (marker != 0xE1 || tiff.size() < kExif.size() + 8 || std::memcmp(tiff.data(), kExif.data(), kExif.size()) != 0) continue;
        tiff = tiff.subspan(kExif.size());
        const bool little = tiff[0] == 'I';
        // Zero past the end.
        const auto number = [&](std::size_t from, std::size_t bytes) {
            std::uint32_t value = 0;
            for (std::size_t i = 0; i < bytes; ++i) {
                const std::size_t place = from + (little ? bytes - 1 - i : i);
                value = value << 8 | (place < tiff.size() ? tiff[place] : 0u);
            }
            return value;
        };
        const std::size_t entries = number(4, 4);
        const std::size_t count = number(entries, 2);
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t entry = entries + 2 + i * 12;
            // Tag 0x0112, one 16-bit number.
            if (number(entry, 2) != 0x0112 || number(entry + 2, 2) != 3) continue;
            const std::uint32_t value = number(entry + 8, 2);
            return value >= 1 && value <= 8 ? int(value) : 1;
        }
        return 1;
    }
    return 1;
}

// `picture`, stored with this orientation, as it is to be seen.
Pixels upright(Pixels picture, int orientation)
{
    if (orientation == 1) return picture;
    const bool swapped = orientation >= 5;
    const bool fromRight = orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8;
    const bool fromBottom = orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7;
    Pixels out{swapped ? picture.height : picture.width, swapped ? picture.width : picture.height, std::vector<std::uint8_t>(picture.rgba.size())};
    std::uint8_t* to = out.rgba.data();
    for (std::uint32_t y = 0; y < out.height; ++y) {
        for (std::uint32_t x = 0; x < out.width; ++x, to += 4) {
            const std::uint32_t u = swapped ? y : x;
            const std::uint32_t v = swapped ? x : y;
            std::memcpy(to, picture.at(fromRight ? picture.width - 1 - u : u, fromBottom ? picture.height - 1 - v : v), 4);
        }
    }
    return out;
}

// The picture `bytes` hold, no side longer than `most`; empty when they hold none, and stbi_failure_reason() then says
// why.
Pixels decoded(std::span<const std::uint8_t> bytes, std::uint32_t most = kAlbumSide)
{
    if (isGif(bytes)) {
        GifFrames frames(bytes);
        std::optional<TimedFrame<Pixels>> first = frames.next();
        if (!first) return {};
        const std::int64_t size = std::int64_t(first->image.width) * first->image.height;
        const auto look = [](const Pixels& frame) {
            return lookOf(int(frame.width), int(frame.height), [&frame](int x, int y) {
                const std::uint8_t* p = frame.at(std::uint32_t(x), std::uint32_t(y));
                return std::uint32_t(p[3]) << 24 | std::uint32_t(p[0]) << 16 | std::uint32_t(p[1]) << 8 | p[2];
            });
        };
        const Pixels start = startOfAnimation(std::move(*first), size, [&frames] { return frames.next(); }, look).second;
        return fitted(start.rgba.data(), start.width, start.height, most);
    }
    int width = 0;
    int height = 0;
    int channels = 0;
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(bytes.data(), int(bytes.size()), &width, &height, &channels, STBI_rgb_alpha), &stbi_image_free);
    if (!pixels) return {};
    return upright(fitted(pixels.get(), std::uint32_t(width), std::uint32_t(height), most), orientationOf(bytes));
}

// ---- a chosen picture ------------------------------------------------------------------------------

// The middle of a picture that has the asked shape: INFERRED, as Wallpaper Engine's documentation says that what users pick is cropped
// to the shape of the wallpaper's own, not which part is kept.
struct Cropped {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    Side side;
};
Cropped croppedTo(Side shape, Side whole)
{
    if (shape.width == 0 || shape.height == 0) return {0, 0, whole};
    const double wanted = double(shape.width) / shape.height;
    Side side = whole;
    if (double(whole.width) / whole.height > wanted) {
        side.width = std::clamp(std::uint32_t(std::lround(whole.height * wanted)), 1u, whole.width);
    } else {
        side.height = std::clamp(std::uint32_t(std::lround(whole.width / wanted)), 1u, whole.height);
    }
    return {(whole.width - side.width) / 2, (whole.height - side.height) / 2, side};
}

Pixels shrunkPart(const std::uint8_t* from, std::uint32_t row, const Cropped& part, Side to)
{
    return shrunk(from + (std::size_t(part.y) * row + part.x) * 4, part.side.width, part.side.height, to.width, to.height, row);
}

// Where a chosen picture goes in the memory file.
class ChosenOut {
public:
    explicit ChosenOut(void* page) : m_page(static_cast<std::uint8_t*>(page)) {}

    void put(const ChosenPictureHeader& header, std::span<const float> seconds, Pixels level)
    {
        std::memcpy(m_page, &header, sizeof header);
        std::uint8_t* at = m_page + sizeof header;
        std::ranges::copy(std::as_bytes(seconds), reinterpret_cast<std::byte*>(at));
        at += seconds.size_bytes();
        for (std::uint32_t i = 0; i < header.levels; ++i) {
            if (i > 0) level = shrunk(level.rgba.data(), level.width, level.height, std::max(level.width / 2, 1u), std::max(level.height / 2, 1u));
            std::memcpy(at, level.rgba.data(), level.rgba.size());
            at += level.rgba.size();
        }
    }
    void still(Pixels picture, bool stopped)
    {
        const std::uint32_t levels = std::uint32_t(std::bit_width(std::max(picture.width, picture.height)));
        put({.width = picture.width, .height = picture.height, .levels = levels, .frameWidth = 0, .frameHeight = 0, .columns = 0, .frames = 0, .stopped = stopped}, {},
            std::move(picture));
    }

private:
    std::uint8_t* m_page;
};

// How the frames of a moving picture are laid out in one, row by row; nothing where they would be too small to look at.
struct Sheet {
    Side frame;
    std::uint32_t columns = 0;
    std::uint32_t rows = 0;
};
std::optional<Sheet> sheetOf(Side part, std::size_t frames)
{
    // No smaller than half its size unless as large as this, on its longest side.
    constexpr std::uint32_t kLargeEnough = 480;
    if (frames > kMaxChosenFrames) return std::nullopt;
    const std::uint32_t longest = std::max(part.width, part.height);
    double scale = std::min({1.0, double(kChosenSide) / longest, std::sqrt(double(kMaxSheetPixels) / (double(frames) * part.width * part.height))});
    // What the last row leaves empty may still be too much, or a side too long.
    for (; scale * longest >= std::min(kLargeEnough, (longest + 1) / 2); scale *= 0.95) {
        // Even, so that the level below holds whole ones too.
        const auto even = [scale](std::uint32_t length) { return std::max(std::uint32_t(length * scale) / 2 * 2, 2u); };
        const Side frame{even(part.width), even(part.height)};
        const std::uint32_t most = kMaxSheetSide / frame.width;
        const auto columns = std::clamp(std::uint32_t(std::ceil(std::sqrt(double(frames) * frame.height / frame.width))), 1u, std::max(most, 1u));
        const auto rows = std::uint32_t((frames + columns - 1) / columns);
        if (std::uint64_t(rows) * frame.height <= kMaxSheetSide && std::uint64_t(rows) * columns * frame.width * frame.height <= kMaxSheetPixels) {
            return Sheet{frame, columns, rows};
        }
    }
    return std::nullopt;
}

// False when `bytes` hold no picture, and stbi_failure_reason() then says why.
bool putChosen(std::span<const std::uint8_t> bytes, const ChosenRequest& request, ChosenOut out)
{
    if (isGif(bytes)) {
        std::vector<float> seconds;
        Side whole;
        // Read only as far as shows whether it can move.
        bool moves = request.moves;
        {
            GifFrames frames(bytes);
            while (const auto frame = frames.next()) {
                whole = {frame->image.width, frame->image.height};
                seconds.push_back(float(frame->lengthMs) / 1000);
                moves = moves && seconds.size() <= kMaxChosenFrames && seconds.size() * whole.width * whole.height <= kMostGifPixels;
                if (!moves && seconds.size() > 1) break;
            }
        }
        if (seconds.empty()) return false;
        const Cropped part = croppedTo({request.width, request.height}, whole);
        const std::optional<Sheet> sheet = moves && seconds.size() > 1 ? sheetOf(part.side, seconds.size()) : std::nullopt;
        if (!sheet) {
            const Pixels start = decoded(bytes, std::max(whole.width, whole.height));
            out.still(shrunkPart(start.rgba.data(), start.width, part, fittedTo(part.side, kChosenSide)), seconds.size() > 1);
            return true;
        }
        Pixels all{sheet->columns * sheet->frame.width, sheet->rows * sheet->frame.height, {}};
        all.rgba.resize(std::size_t(all.width) * all.height * 4);
        GifFrames frames(bytes);
        for (std::size_t i = 0; i < seconds.size(); ++i) {
            const auto frame = frames.next();
            if (!frame) return false;
            const Pixels made = shrunkPart(frame->image.rgba.data(), whole.width, part, sheet->frame);
            const std::size_t x = i % sheet->columns * sheet->frame.width, y = i / sheet->columns * sheet->frame.height;
            for (std::uint32_t row = 0; row < made.height; ++row) {
                std::memcpy(all.rgba.data() + ((y + row) * all.width + x) * 4, made.at(0, row), std::size_t(made.width) * 4);
            }
        }
        out.put({.width = all.width, .height = all.height, .levels = 2, .frameWidth = sheet->frame.width, .frameHeight = sheet->frame.height,
                 .columns = sheet->columns, .frames = std::uint32_t(seconds.size()), .stopped = 0},
                seconds, std::move(all));
        return true;
    }
    int width = 0;
    int height = 0;
    int channels = 0;
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(bytes.data(), int(bytes.size()), &width, &height, &channels, STBI_rgb_alpha), &stbi_image_free);
    if (!pixels) return false;
    const int orientation = orientationOf(bytes);
    // The middle is the same whichever way up it is stored, but for a side lying down.
    const Side shape = orientation >= 5 ? Side{request.height, request.width} : Side{request.width, request.height};
    const Cropped part = croppedTo(shape, {std::uint32_t(width), std::uint32_t(height)});
    Pixels picture = shrunkPart(pixels.get(), std::uint32_t(width), part, fittedTo(part.side, kChosenSide));
    pixels.reset();
    out.still(upright(std::move(picture), orientation), false);
    return true;
}

// ---- its colours -----------------------------------------------------------------------------------

// Of light, as the Web Content Accessibility Guidelines count contrast.
double luminance(const Color& color)
{
    const auto linear = [](double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
    return 0.2126 * linear(color[0]) + 0.7152 * linear(color[1]) + 0.0722 * linear(color[2]);
}
double contrast(const Color& a, const Color& b)
{
    const double one = luminance(a) + 0.05;
    const double other = luminance(b) + 0.05;
    return std::max(one, other) / std::min(one, other);
}

// Primary, secondary, tertiary, text, high contrast. The first three are the hues that cover most of the picture, a vivid
// pixel counting for more than a dull one and one near grey, black or white for nothing, each the mean of its own pixels.
std::array<Color, 5> colorsOf(const Pixels& picture)
{
    constexpr int kBins = 36;
    // Either way, of another colour already taken, in bins of 10 degrees.
    constexpr int kApart = 4;
    // Of the whole picture: a hue on less of it is a speck.
    constexpr double kLeastShare = 0.02;
    constexpr double kLeastSaturation = 0.2;
    constexpr double kLeastValue = 0.2;
    struct Bin {
        double pixels = 0;
        double weight = 0;
        Color sum{};
    };
    std::array<Bin, kBins> bins{};
    Color whole{};
    double seen = 0;
    for (std::uint32_t y = 0; y < picture.height; ++y) {
        for (std::uint32_t x = 0; x < picture.width; ++x) {
            const std::uint8_t* pixel = picture.at(x, y);
            if (pixel[3] < 128) continue;
            const Color color{pixel[0] / 255.0, pixel[1] / 255.0, pixel[2] / 255.0};
            ++seen;
            for (std::size_t c = 0; c < 3; ++c) whole[c] += color[c];
            const double most = std::ranges::max(color);
            const double range = most - std::ranges::min(color);
            if (most < kLeastValue || range < kLeastSaturation * most) continue;
            double hue = most == color[0]   ? (color[1] - color[2]) / range
                         : most == color[1] ? 2 + (color[2] - color[0]) / range
                                            : 4 + (color[0] - color[1]) / range;
            if (hue < 0) hue += 6;
            Bin& bin = bins[std::size_t(std::min(int(hue * kBins / 6), kBins - 1))];
            // Its saturation times its value.
            bin.weight += range;
            ++bin.pixels;
            for (std::size_t c = 0; c < 3; ++c) bin.sum[c] += range * color[c];
        }
    }

    std::vector<Color> found;
    std::array<bool, kBins> taken{};
    // A hue on the edge of two bins is in both, so each is weighed with its neighbours.
    const auto around = [&](int at) {
        Bin out;
        for (const int near : {at + kBins - 1, at, at + 1}) {
            const Bin& bin = bins[std::size_t(near % kBins)];
            out.pixels += bin.pixels;
            out.weight += bin.weight;
            for (std::size_t c = 0; c < 3; ++c) out.sum[c] += bin.sum[c];
        }
        return out;
    };
    while (found.size() < 3) {
        Bin best;
        int place = -1;
        for (int i = 0; i < kBins; ++i) {
            if (taken[std::size_t(i)]) continue;
            if (const Bin bin = around(i); bin.pixels >= kLeastShare * seen && bin.weight > best.weight) {
                best = bin;
                place = i;
            }
        }
        if (place < 0) break;
        for (double& c : best.sum) c /= best.weight;
        found.push_back(best.sum);
        for (int i = place - kApart; i <= place + kApart; ++i) taken[std::size_t((i + kBins) % kBins)] = true;
    }
    // One of greys alone: its mean.
    if (found.empty()) {
        for (double& c : whole) c = seen > 0 ? c / seen : 0;
        found.push_back(whole);
    }
    const Color primary = found.front();
    // "Very dark" is where white stands out more than black does.
    constexpr Color kWhite{1, 1, 1};
    constexpr Color kBlack{0, 0, 0};
    const Color high = contrast(kWhite, primary) > contrast(kBlack, primary) ? kWhite : kBlack;
    // The hues it has not: shades of the first, on the way to what stands out from it.
    for (const double share : {0.35, 0.65}) {
        if (found.size() == 3) break;
        if (found.size() == 2 && share < 0.5) continue;
        Color shade{};
        for (std::size_t c = 0; c < 3; ++c) shade[c] = primary[c] + (high[c] - primary[c]) * share;
        found.push_back(shade);
    }
    // What the guidelines ask of ordinary text.
    constexpr double kReadable = 4.5;
    const Color text = contrast(found[1], primary) >= kReadable ? found[1] : contrast(found[2], primary) >= kReadable ? found[2] : high;
    return {primary, found[1], found[2], text, high};
}

// ---- the process -----------------------------------------------------------------------------------

std::optional<std::string> readRequest()
{
    std::string path(PATH_MAX + kMostChosenRequest, '\0');
    std::size_t size = 0;
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, path.data() + size, path.size() - size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || size == path.size()) return std::nullopt;
        if (n == 0) break;
        size += std::size_t(n);
    }
    path.resize(size);
    return path;
}

// Nothing when it is not base64. As an address has it: some of it may be written as %2B, and there may be white space.
std::optional<std::vector<std::uint8_t>> fromBase64(std::string_view text)
{
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    std::vector<std::uint8_t> out;
    out.reserve(text.size() / 4 * 3 + 3);
    std::uint32_t bits = 0;
    int held = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '%' && i + 2 < text.size() && digit(text[i + 1]) >= 0 && digit(text[i + 2]) >= 0) {
            c = static_cast<char>(digit(text[i + 1]) * 16 + digit(text[i + 2]));
            i += 2;
        }
        if (c == '=') break;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        const int value = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (value < 0) return std::nullopt;
        bits = bits << 6 | std::uint32_t(value);
        held += 6;
        if (held < 8) continue;
        held -= 8;
        out.push_back(std::uint8_t(bits >> held));
    }
    return out;
}

// By how an MP4 file begins, its first box named so, and a WebM or Matroska one.
bool isVideo(int file)
{
    std::array<char, 12> head{};
    const ssize_t n = ::pread(file, head.data(), head.size(), 0);
    const std::string_view begins(head.data(), std::size_t(std::max<ssize_t>(n, 0)));
    if (begins.starts_with("\x1A\x45\xDF\xA3")) return true;
    // Pictures in the same container name one of these.
    constexpr std::string_view kPictures[] = {"avif", "avis", "heic", "heix", "mif1", "msf1"};
    return begins.size() == head.size() && begins.substr(4, 4) == "ftyp" && !std::ranges::contains(kPictures, begins.substr(8));
}

AlbumPictureExit serve()
{
    using Exit = AlbumPictureExit;
    struct stat memory {};
    if (::fstat(STDOUT_FILENO, &memory) != 0 || std::uint64_t(memory.st_size) < kAlbumFileBytes) return Exit::Failed;
    void* page = ::mmap(nullptr, std::size_t(memory.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, STDOUT_FILENO, 0);
    std::optional<std::string> path = readRequest();
    if (page == MAP_FAILED || !path) return Exit::Failed;
    const std::optional<ChosenRequest> chosen = chosenRequestOf(*path);
    if (chosen) {
        if (std::uint64_t(memory.st_size) < kChosenFileBytes) return Exit::Failed;
        path->erase(0, path->find('/'));
    }
    int file = -1;
    struct stat is {};
    if (!path->empty()) {
        const WallpaperOpen opened = openWallpaper(*path, "AlbumPicture");
        if (const auto* failed = std::get_if<WallpaperOpen::Failed>(&opened.result)) {
            return failed->error == ENOENT || failed->error == ENOTDIR ? Exit::NotFound : Exit::NotAFile;
        }
        const auto* held = std::get_if<WallpaperOpen::Opened>(&opened.result);
        if (held == nullptr) return Exit::NotAFile;
        file = held->fd;
        if (::fstat(file, &is) != 0) return Exit::Failed;
        if (chosen && isVideo(file)) return Exit::Video;
        if (std::uint64_t(is.st_size) > kMaxAlbumFileBytes) return Exit::TooLarge;
    }
    if (!we::limitResource(RLIMIT_CPU, chosen ? kChosenProcessorSeconds : kProcessorSeconds) || !we::limitProcess(kMemoryBytes) || !we::allowOnlyComputing()) return Exit::Failed;

    std::vector<std::uint8_t> bytes(std::size_t(is.st_size));
    for (std::size_t held = 0; held < bytes.size();) {
        const ssize_t n = ::read(file, bytes.data() + held, bytes.size() - held);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return Exit::Failed;
        held += std::size_t(n);
    }
    if (path->empty()) {
        const char* text = static_cast<const char*>(page);
        std::optional<std::vector<std::uint8_t>> given = fromBase64({text, ::strnlen(text, std::size_t(memory.st_size))});
        if (!given) return Exit::NotAPicture;
        bytes = std::move(*given);
    }
    if (bytes.empty()) return Exit::NotAPicture;
    const auto refused = [&] {
        const char* why = stbi_failure_reason();
        return why != nullptr && std::string_view(why) == "too large" ? Exit::TooLarge : Exit::NotAPicture;
    };
    if (chosen) return putChosen(bytes, *chosen, ChosenOut(page)) ? Exit::Read : refused();
    Pixels level = decoded(bytes);
    if (level.rgba.empty()) return refused();

    AlbumPictureHeader header{level.width, level.height, {}};
    const std::array<Color, 5> colors = colorsOf(fitted(level.rgba.data(), level.width, level.height, 128));
    for (std::size_t i = 0; i < colors.size(); ++i) std::ranges::copy(colors[i], header.colors[i]);
    auto* at = static_cast<std::uint8_t*>(page);
    std::memcpy(at, &header, sizeof header);
    at += sizeof header;
    for (;;) {
        std::memcpy(at, level.rgba.data(), level.rgba.size());
        at += level.rgba.size();
        if (level.width == 1 && level.height == 1) return Exit::Read;
        level = shrunk(level.rgba.data(), level.width, level.height, std::max(level.width / 2, 1u), std::max(level.height / 2, 1u));
    }
}

} // namespace

} // namespace wallpaperx

int main()
{
    try {
        return int(wallpaperx::serve());
    } catch (const std::exception&) {
        return int(wallpaperx::AlbumPictureExit::Failed);
    }
}
