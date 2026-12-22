// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Which filesystems wallpapers, and the Wallpaper Engine files scenes need, are not read from: the network ones, and
// any FUSE mount not on a short list of local ones. A server that stops answering would freeze every screen.
// Standard library and Linux only.

#include <sys/types.h>

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace wallpaperx {

// What every FUSE type refused begins with.
inline constexpr std::string_view kFusePrefix = "fuse";

// Each: the refused filesystem's type, such as "nfs4", plain enough to show; empty for one that is read from.

// Of the filesystem holding `path`, existing or not. Answered from /proc's mount table, and every symlink on the way is
// resolved against that table before anything inside it is touched, so a mount whose server has gone is never asked and
// waited on. The error is the errno that kept the table from being read.
std::expected<std::string, int> refusedTypeAtPath(const std::string& path);
// Of the filesystem an open file's st_dev names, by the same table and with the same error.
std::expected<std::string, int> refusedTypeOfDevice(dev_t device);
// Of statfs(2)'s f_type, for when the table cannot be read. Every FUSE mount shares one number and shows no subtype, so
// none is read from then, local or not.
std::string refusedTypeOfMagic(std::uint32_t magic);

}  // namespace wallpaperx
