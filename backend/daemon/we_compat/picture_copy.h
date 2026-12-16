// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Scene pictures compressed to BC7 ahead of being drawn, and kept on disk: a quarter of the graphics memory
// of the pictures they stand for. Only pictures held four bytes a pixel are compressed; those their author
// shipped compressed, and the one- and two-byte ones, are drawn as they are.
//
// A scene item's copies are one folder, named by the item's package as it was on disk and by the encoder
// (pictureCopiesName()). It is filled under another name and renamed into place once every picture has been
// done, so a folder found by that name is never half made. A picture with no copy in it is drawn from its
// original.

#include "resource_shortage.h"
#include "texture.h"
#include "unique_fd.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wallpaperx::we {

// Whether `texture` is one this compresses: four bytes a pixel, and not a volume.
bool compressible(const Texture& texture);

// What decides a copy's bytes but its picture: the encoder's release, its setting and this file format.
std::string_view pictureEncoder();

// The copies folder of the item whose package is `package`, a text that changes whenever its file does (its
// FileIdentity's fields), under the encoder of this build. The name of a folder; the same text gives the same.
std::string pictureCopiesName(std::string_view package);
// The file in that folder holding the copy of package entry `entry`.
std::string pictureCopyFileName(std::string_view entry);

// The copy's file of every level of every image of `file`, which must be compressible(), on `threads` threads
// counting the caller's. `proceed` is called from each of those threads between pieces of a few hundred
// blocks: it may block, and what it throws ends the encoding and is thrown from here once every thread has
// stopped. An error, a sentence, for a level that does not decode.
std::expected<std::string, std::string> encodePictureCopy(const TextureFile& file, unsigned threads,
                                                          const std::function<void()>& proceed);

// What PictureCopy throws when the process or the system is short of what reading a copy takes. It says nothing
// about the copy, nor about the picture it stands for: that is read without a descriptor of its own, so it may
// still be read.
struct PictureCopyShort : ResourceExhausted {
    using ResourceExhausted::ResourceExhausted;
};

// A copy on disk, checked to have exactly the images and levels of the texture it stands for. Its levels are read
// when asked for, so holding one holds no pixels.
class PictureCopy {
public:
    // Nothing for a texture that is not compressible(), or a file that cannot be read or does not fit `original`.
    // Throws PictureCopyShort, as level() does.
    static std::optional<PictureCopy> open(std::filesystem::path path, const Texture& original);

    // One level's BC7 blocks, rows of 4x4 blocks from the top left, partial blocks counted whole; read now, from
    // the file checked again against `original`, the texture it was opened with. An error, a sentence following
    // the copy's name, when it can no longer be read.
    std::expected<std::vector<std::uint8_t>, std::string> level(const Texture& original, std::size_t image,
                                                                std::size_t level) const;

private:
    PictureCopy() = default;
    std::expected<UniqueFd, std::string> openChecked(std::string_view header) const;

    std::filesystem::path m_path;
    std::uint64_t m_size = 0;
    // Per image, per level: where its blocks start in the file, and their bytes.
    std::vector<std::vector<std::pair<std::uint64_t, std::uint64_t>>> m_levels;
};

// The BC7 bytes of a level of this size.
std::uint64_t bc7LevelBytes(std::uint32_t width, std::uint32_t height);

// One item's finished copies folder.
class PictureCopies {
public:
    explicit PictureCopies(std::filesystem::path folder) : m_folder(std::move(folder)) {}

    const std::filesystem::path& folder() const { return m_folder; }

    // The copy of package entry `entry`, which `original` was parsed from, as PictureCopy::open() finds it. Safe
    // to call from several threads.
    std::optional<PictureCopy> copyOf(std::string_view entry, const Texture& original) const;

private:
    std::filesystem::path m_folder;
};

// wallpaperxCacheFolder("pictures") (shader_cache.h).
std::filesystem::path defaultPictureCacheFolder();

} // namespace wallpaperx::we
