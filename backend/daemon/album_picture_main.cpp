// SPDX-License-Identifier: GPL-3.0-or-later

// wallpaperx-album-picture: reads one album picture for the daemon (album_picture.h). Started by it, never by hand.

#include "album_picture.h"

#include "wallpaper_file.h"
#include "we_compat/confinement.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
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
constexpr std::uint64_t kMemoryBytes = 2ull << 30;
static_assert(kMemoryBytes > 28ull * STBI_MAX_DIMENSIONS * STBI_MAX_DIMENSIONS + 3 * kMaxAlbumFileBytes + std::max(kAlbumFileBytes, kMaxAlbumBase64Bytes));
constexpr rlim_t kProcessorSeconds = 4;

struct Pixels {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
    const std::uint8_t* at(std::uint32_t x, std::uint32_t y) const { return rgba.data() + (std::size_t(y) * width + x) * 4; }
};

// Each pixel the mean of those it stands for, their colour by how much of it is seen: what hides under a clear one would
// darken the edge of what does not.
Pixels shrunk(const std::uint8_t* from, std::uint32_t width, std::uint32_t height, std::uint32_t toWidth, std::uint32_t toHeight)
{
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
                    const std::uint8_t* pixel = from + (std::size_t(v) * width + u) * 4;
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

std::optional<std::string> readPath()
{
    std::string path(PATH_MAX, '\0');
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

AlbumPictureExit serve()
{
    using Exit = AlbumPictureExit;
    struct stat memory {};
    if (::fstat(STDOUT_FILENO, &memory) != 0 || std::uint64_t(memory.st_size) < kAlbumFileBytes) return Exit::Failed;
    void* page = ::mmap(nullptr, std::size_t(memory.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, STDOUT_FILENO, 0);
    const std::optional<std::string> path = readPath();
    if (page == MAP_FAILED || !path) return Exit::Failed;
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
        if (std::uint64_t(is.st_size) > kMaxAlbumFileBytes) return Exit::TooLarge;
    }
    if (!we::limitResource(RLIMIT_CPU, kProcessorSeconds) || !we::limitProcess(kMemoryBytes) || !we::allowOnlyComputing()) return Exit::Failed;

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
    int width = 0;
    int height = 0;
    int channels = 0;
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> decoded(
        stbi_load_from_memory(bytes.data(), int(bytes.size()), &width, &height, &channels, STBI_rgb_alpha), &stbi_image_free);
    if (!decoded) {
        const char* why = stbi_failure_reason();
        return why != nullptr && std::string_view(why) == "too large" ? Exit::TooLarge : Exit::NotAPicture;
    }

    const auto fitted = [](const std::uint8_t* from, std::uint32_t width, std::uint32_t height, std::uint32_t most) {
        const double scale = std::min(1.0, double(most) / std::max(width, height));
        const auto side = [scale](std::uint32_t length) { return std::uint32_t(std::max(1L, std::lround(length * scale))); };
        return shrunk(from, width, height, side(width), side(height));
    };
    Pixels level = fitted(decoded.get(), std::uint32_t(width), std::uint32_t(height), kAlbumSide);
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
