// SPDX-License-Identifier: GPL-3.0-or-later

#include "picture_copy.h"

#include "resource_shortage.h"
#include "sha256.h"
#include "shader_cache.h"
#include "unique_fd.h"

#include <bc7enc.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <mutex>
#include <thread>

#ifndef WALLPAPERX_BC7ENC_SHA256
#error "WALLPAPERX_BC7ENC_SHA256 must name the bc7enc_rdo archive the encoder is built from"
#endif

namespace wallpaperx::we {

namespace {

constexpr std::string_view kMagic = "WPXBC7C1";
constexpr unsigned kUberLevel = 1;
constexpr std::size_t kBlockBytes = 16;
// Blocks a thread takes at a time: about a millisecond of work, so a hold or a stop is felt at once.
constexpr std::size_t kBlocksPerPiece = 256;
// A level of fewer blocks is encoded on the calling thread alone.
constexpr std::size_t kBlocksForThreads = 4 * kBlocksPerPiece;

const bc7enc_compress_block_params& encoderParams()
{
    static bc7enc_compress_block_params params;
    static std::once_flag once;
    std::call_once(once, [] {
        bc7enc_compress_block_init();
        bc7enc_compress_block_params_init(&params);
        // Linear error, not perceptual: the pictures feed shaders that treat them as numbers, not only colours.
        // pictureEncoder() says "linear": the two change together.
        bc7enc_compress_block_params_init_linear_weights(&params);
        params.m_uber_level = kUberLevel;
    });
    return params;
}

void putU32(std::string& out, std::uint32_t value)
{
    for (int i = 0; i < 4; ++i) out += char((value >> (8 * i)) & 0xff);
}

// What a copy of `texture` starts with: its images and levels, by size.
std::string copyHeader(const Texture& texture)
{
    std::string out(kMagic);
    putU32(out, std::uint32_t(texture.images.size()));
    for (const TextureImage& image : texture.images) {
        putU32(out, std::uint32_t(image.levels.size()));
        for (const TextureLevel& level : image.levels) {
            putU32(out, level.width);
            putU32(out, level.height);
        }
    }
    return out;
}

// All `size` bytes at `offset`, retrying a short or interrupted read. Throws PictureCopyShort for a shortage.
bool readAt(int fd, void* into, std::size_t size, std::uint64_t offset)
{
    auto* out = static_cast<char*>(into);
    while (size > 0) {
        const ssize_t n = ::pread(fd, out, size, off_t(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && isResourceShortage(errno)) {
            throw PictureCopyShort("A compressed picture could not be read: " + resourceShortageReason(errno) + ".");
        }
        if (n <= 0) return false;
        out += n;
        size -= std::size_t(n);
        offset += std::uint64_t(n);
    }
    return true;
}

// The 16 pixels of block (bx, by), RGBA as the encoder takes them; past the level's edge the nearest edge pixel
// stands in.
void gatherBlock(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height, std::uint32_t bx, std::uint32_t by,
                 color_rgba* out)
{
    for (std::uint32_t y = 0; y < 4; ++y) {
        const std::uint32_t sy = std::min(by * 4 + y, height - 1);
        for (std::uint32_t x = 0; x < 4; ++x) {
            const std::uint32_t sx = std::min(bx * 4 + x, width - 1);
            std::memcpy(&out[y * 4 + x], pixels + (std::size_t(sy) * width + sx) * 4, 4);
        }
    }
}

// Encodes blocks [first, end) of a level into `out`, that level's blocks.
void encodeBlocks(const std::uint8_t* pixels, std::uint32_t width, std::uint32_t height, std::size_t first, std::size_t end,
                  std::uint8_t* out)
{
    const std::uint32_t across = (width + 3) / 4;
    const bc7enc_compress_block_params& params = encoderParams();
    color_rgba gathered[16];
    for (std::size_t block = first; block < end; ++block) {
        gatherBlock(pixels, width, height, std::uint32_t(block % across), std::uint32_t(block / across), gathered);
        bc7enc_compress_block(out + block * kBlockBytes, gathered, &params);
    }
}

void encodeLevel(const std::vector<std::uint8_t>& pixels, std::uint32_t width, std::uint32_t height, unsigned threads,
                 const std::function<void()>& proceed, std::uint8_t* out)
{
    const std::size_t blocks = std::size_t((width + 3) / 4) * ((height + 3) / 4);
    if (blocks < kBlocksForThreads || threads <= 1) {
        for (std::size_t at = 0; at < blocks; at += kBlocksPerPiece) {
            proceed();
            encodeBlocks(pixels.data(), width, height, at, std::min(blocks, at + kBlocksPerPiece), out);
        }
        return;
    }
    std::atomic<std::size_t> next{0};
    std::atomic<bool> failed{false};
    std::exception_ptr thrown;
    std::mutex thrownMutex;
    const auto work = [&] {
        try {
            for (;;) {
                if (failed.load(std::memory_order_relaxed)) return;
                const std::size_t at = next.fetch_add(kBlocksPerPiece);
                if (at >= blocks) return;
                proceed();
                encodeBlocks(pixels.data(), width, height, at, std::min(blocks, at + kBlocksPerPiece), out);
            }
        } catch (...) {
            failed = true;
            const std::lock_guard lock(thrownMutex);
            if (!thrown) thrown = std::current_exception();
        }
    };
    {
        std::vector<std::jthread> helpers;
        helpers.reserve(threads - 1);
        try {
            for (unsigned i = 1; i < threads; ++i) helpers.emplace_back(work);
        } catch (const std::system_error&) {
            // Fewer helpers than asked for still finish the level.
        }
        work();
    }
    if (thrown) std::rethrow_exception(thrown);
}

} // namespace

bool compressible(const Texture& texture) { return texture.format == TextureFormat::Rgba8 && !texture.volume(); }

std::string_view pictureEncoder()
{
    static const std::string encoder =
        std::format("bc7enc_rdo {} bc7enc uber {} linear, {}", WALLPAPERX_BC7ENC_SHA256, kUberLevel, kMagic);
    return encoder;
}

std::string pictureCopiesName(std::string_view package)
{
    Sha256 hash;
    hash.update(pictureEncoder());
    hash.update(std::string_view("\0", 1));
    hash.update(package);
    return hex(hash.finish()).substr(0, 40);
}

std::string pictureCopyFileName(std::string_view entry) { return hex(sha256(entry)).substr(0, 40) + ".bc7"; }

std::uint64_t bc7LevelBytes(std::uint32_t width, std::uint32_t height)
{
    return std::uint64_t((width + 3) / 4) * ((height + 3) / 4) * kBlockBytes;
}

std::expected<std::string, std::string> encodePictureCopy(const TextureFile& file, unsigned threads,
                                                          const std::function<void()>& proceed)
{
    const Texture& texture = file.texture();
    std::string out = copyHeader(texture);
    std::uint64_t blocks = 0;
    for (const TextureImage& image : texture.images) {
        for (const TextureLevel& level : image.levels) blocks += bc7LevelBytes(level.width, level.height);
    }
    std::size_t at = out.size();
    out.resize(at + std::size_t(blocks));
    for (std::size_t i = 0; i < texture.images.size(); ++i) {
        for (std::size_t l = 0; l < texture.images[i].levels.size(); ++l) {
            const TextureLevel& level = texture.images[i].levels[l];
            proceed();
            auto pixels = file.decode(i, l);
            if (!pixels) return std::unexpected(pixels.error());
            encodeLevel(*pixels, level.width, level.height, threads, proceed, reinterpret_cast<std::uint8_t*>(out.data() + at));
            at += bc7LevelBytes(level.width, level.height);
        }
    }
    return out;
}

std::optional<PictureCopy> PictureCopy::open(std::filesystem::path path, const Texture& original)
{
    if (!compressible(original)) return std::nullopt;
    const std::string header = copyHeader(original);
    PictureCopy copy;
    std::uint64_t at = header.size();
    for (const TextureImage& image : original.images) {
        auto& levels = copy.m_levels.emplace_back();
        for (const TextureLevel& level : image.levels) {
            const std::uint64_t size = bc7LevelBytes(level.width, level.height);
            levels.emplace_back(at, size);
            at += size;
        }
    }
    copy.m_size = at;
    copy.m_path = std::move(path);
    const auto fd = copy.openChecked(header);
    if (!fd) return std::nullopt;
    return copy;
}

std::expected<UniqueFd, std::string> PictureCopy::openChecked(std::string_view header) const
{
    UniqueFd fd(::open(m_path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY));
    if (!fd && isResourceShortage(errno)) {
        throw PictureCopyShort("A compressed picture could not be opened: " + resourceShortageReason(errno) + ".");
    }
    if (!fd) return std::unexpected("cannot be opened");
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || std::uint64_t(st.st_size) != m_size) {
        return std::unexpected("is not as long as its picture's blocks");
    }
    std::string read(header.size(), '\0');
    if (!readAt(fd.get(), read.data(), read.size(), 0) || read != header) return std::unexpected("is not of its picture");
    return fd;
}

std::expected<std::vector<std::uint8_t>, std::string> PictureCopy::level(const Texture& original, std::size_t image,
                                                                         std::size_t level) const
{
    const auto fd = openChecked(copyHeader(original));
    if (!fd) return std::unexpected(fd.error());
    const auto [offset, size] = m_levels.at(image).at(level);
    std::vector<std::uint8_t> blocks(static_cast<std::size_t>(size));
    if (!readAt(fd->get(), blocks.data(), blocks.size(), offset)) return std::unexpected("cannot be read");
    return blocks;
}

std::optional<PictureCopy> PictureCopies::copyOf(std::string_view entry, const Texture& original) const
{
    return PictureCopy::open(m_folder / pictureCopyFileName(entry), original);
}

std::filesystem::path defaultPictureCacheFolder() { return wallpaperxCacheFolder("pictures"); }

} // namespace wallpaperx::we
