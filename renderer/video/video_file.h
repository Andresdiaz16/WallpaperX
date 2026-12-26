// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <concepts>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

namespace wallpaperx {

// Which video a decoder is to open: a file by its path, or a part of one already open that is a whole video by
// itself, as a package holds one.
struct VideoFile {
    struct Part {
        // Read at places of its own, so that several readers may share it.
        std::shared_ptr<const int> descriptor;
        uint64_t offset = 0;
        uint64_t size = 0;
    };

    // Implicit: a path is what most callers have.
    template <class T>
        requires(std::convertible_to<T, std::string> && !std::same_as<std::remove_cvref_t<T>, VideoFile>)
    VideoFile(T&& path) : path(std::forward<T>(path)) {}
    VideoFile(std::string name, Part part) : path(std::move(name)), part(std::move(part)) {}

    // With a part, only what messages call it.
    std::string path;
    std::optional<Part> part;
};

}
