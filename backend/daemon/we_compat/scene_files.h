// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Where a scene's files are found (docs/phase4/spec_assets.md section 3): its own package first,
// then the Wallpaper Engine install's built-in assets folder, at the same relative path. Names come
// from the scene's files and are untrusted.

#include "package.h"
#include "unique_fd.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace wallpaperx::we {

class SceneFiles {
public:
    enum class Origin { Package, Assets };

    struct File {
        Origin origin = Origin::Package;
        std::string bytes;
    };

    struct Failure {
        // Missing: in neither place. Refused: a name that is not a plain relative path, a link out of
        // the assets folder, something other than a regular file, too large, or unreadable.
        enum class Kind { Missing, Refused };
        Kind kind = Kind::Missing;
        // A sentence naming the file.
        std::string reason;
    };

    // `assets` is the open assets folder, or none when no install was found: then only the package is
    // looked in.
    SceneFiles(Package package, UniqueFd assets) : m_package(std::move(package)), m_assets(std::move(assets)) {}

    const Package& package() const { return m_package; }
    bool hasAssets() const { return bool(m_assets); }

    // The same places in descriptors of their own, so it outlives this. Throws as below.
    SceneFiles duplicate() const;

    // These throw ResourceExhausted (resource_shortage.h) when the process or the system is out of
    // descriptors or memory: that says nothing about the file, so it is never a Failure.
    //
    // Where `name` would be read from, without reading it.
    std::expected<Origin, Failure> locate(std::string_view name) const;
    // `name`'s bytes, refused past `limit`. Safe to call from several threads at once.
    std::expected<File, Failure> read(std::string_view name, std::size_t limit) const;

    // `name` left on disk to be read in parts, at `offset` in a descriptor of its own, so it outlives
    // this; refused past `limit` as read() refuses it. The file may shrink later: a read then falls short.
    struct Opened {
        Origin origin = Origin::Package;
        UniqueFd fd;
        std::uint64_t offset = 0;
        std::uint64_t size = 0;
    };
    std::expected<Opened, Failure> open(std::string_view name, std::size_t limit) const;

private:
    // Where a name is: the package's entry, or, with none, the assets' file, opened, and its size.
    struct Found {
        const Package::Entry* packaged = nullptr;
        UniqueFd asset;
        std::uint64_t size = 0;
    };
    std::expected<Found, Failure> find(std::string_view name) const;

    Package m_package;
    UniqueFd m_assets;
};

// The file a texture name in a material or effect names: "util/white" is "materials/util/white.tex".
// Nothing for the names the player supplies itself, the render targets "_rt_…" and "_alias_…".
std::optional<std::string> textureFile(std::string_view name);

enum class ShaderStage { Vertex, Fragment, Geometry };
// "genericimage2" is "shaders/genericimage2.vert", ".frag" and, where there is one, ".geom".
std::string shaderFile(std::string_view name, ShaderStage stage);
// An #include's file: every include file is directly in shaders/.
std::string includeFile(std::string_view name);

} // namespace wallpaperx::we
