// SPDX-License-Identifier: GPL-2.0-or-later

#include "scene_files.h"

#include "daemon/log_escape.h"
#include "plain_path.h"
#include "resource_shortage.h"
#include "system_error.h"
#include "wallpaper_manifest.h"

#include <sys/stat.h>

#include <cerrno>
#include <format>
#include <utility>

namespace wallpaperx::we {

namespace {

using Failure = SceneFiles::Failure;

std::string shown(std::string_view name) { return sanitizeForLog(name, 256); }

std::unexpected<Failure> missing(std::string_view name)
{
    return std::unexpected(Failure{Failure::Kind::Missing,
                                   std::format("{} is in neither the package nor the built-in assets.", shown(name))});
}

std::unexpected<Failure> refused(std::string_view name, std::string_view why)
{
    return std::unexpected(Failure{Failure::Kind::Refused, std::format("{} {}", shown(name), why)});
}

// Thrown, not returned: a Failure is the item's to answer for, and is kept as one by every reader.
[[noreturn]] void throwShortage(std::string_view name, std::string_view done, int error)
{
    throw ResourceExhausted(
        std::format("{} cannot be {} in the built-in assets: {}.", shown(name), done, resourceShortageReason(error)));
}

} // namespace

std::expected<UniqueFd, Failure> SceneFiles::openAsset(const std::string& name) const
{
    struct stat st{};
    auto fd = manifest::openRegularBeneath(m_assets.get(), name.c_str(), st);
    if (fd) return std::move(*fd);
    switch (fd.error().kind) {
    case manifest::OpenRefusal::Kind::Missing:
        return missing(name);
    case manifest::OpenRefusal::Kind::Outside:
        return refused(name, "leads outside the built-in assets folder.");
    case manifest::OpenRefusal::Kind::NotRegular:
        return refused(name, "is not a regular file in the built-in assets.");
    case manifest::OpenRefusal::Kind::Unopenable:
        break;
    }
    if (isResourceShortage(fd.error().error)) throwShortage(name, "opened", fd.error().error);
    return refused(name, std::format("cannot be opened in the built-in assets ({}).", manifest::systemError(fd.error().error)));
}

std::expected<SceneFiles::Origin, Failure> SceneFiles::locate(std::string_view name) const
{
    if (!manifest::isPlainRelativePath(name)) return refused(name, "is not a plain relative path.");
    if (m_package.find(name) != nullptr) return Origin::Package;
    if (!m_assets) return missing(name);
    auto fd = openAsset(std::string(name));
    if (!fd) return std::unexpected(std::move(fd.error()));
    return Origin::Assets;
}

std::expected<SceneFiles::File, Failure> SceneFiles::read(std::string_view name, std::size_t limit) const
{
    if (!manifest::isPlainRelativePath(name)) return refused(name, "is not a plain relative path.");
    if (m_package.find(name) != nullptr) {
        auto bytes = m_package.read(name, limit);
        if (!bytes) return std::unexpected(Failure{Failure::Kind::Refused, shown(name) + ": " + bytes.error()});
        return File{Origin::Package, std::move(*bytes)};
    }
    if (!m_assets) return missing(name);
    auto fd = openAsset(std::string(name));
    if (!fd) return std::unexpected(std::move(fd.error()));
    auto bytes = manifest::readToEnd(fd->get(), limit);
    if (!bytes) {
        if (isResourceShortage(bytes.error())) throwShortage(name, "read", bytes.error());
        return refused(name, bytes.error() == EFBIG
                                 ? std::format("is larger than the {} bytes allowed for it.", limit)
                                 : std::format("cannot be read in the built-in assets ({}).",
                                               manifest::systemError(bytes.error())));
    }
    return File{Origin::Assets, std::move(*bytes)};
}

std::optional<std::string> textureFile(std::string_view name)
{
    if (name.starts_with("_rt_") || name.starts_with("_alias_")) return std::nullopt;
    return std::format("materials/{}.tex", name);
}

std::string shaderFile(std::string_view name, ShaderStage stage)
{
    const char* extension = stage == ShaderStage::Vertex ? "vert" : stage == ShaderStage::Fragment ? "frag" : "geom";
    return std::format("shaders/{}.{}", name, extension);
}

std::string includeFile(std::string_view name) { return std::format("shaders/{}", name); }

} // namespace wallpaperx::we
