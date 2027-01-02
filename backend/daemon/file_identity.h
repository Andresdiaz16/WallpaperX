// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <format>
#include <string>

#include <sys/stat.h>

namespace wallpaperx {

// Which file, and as it was written last: what something taken from a file's bytes is trusted against. Taken before any of
// them is read, so that bytes written since are never held for those of the newer file.
struct FileIdentity {
    uint64_t device = 0;
    uint64_t inode = 0;
    int64_t size = 0;
    int64_t modifiedNs = 0;
    bool operator==(const FileIdentity&) const = default;
};

inline FileIdentity fileIdentityFrom(const struct stat& st) {
    return FileIdentity{static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino),
                        static_cast<int64_t>(st.st_size),
                        static_cast<int64_t>(st.st_mtim.tv_sec) * 1'000'000'000 + st.st_mtim.tv_nsec};
}

// Part of names on the disk (ScenePreparer): another text leaves all that was kept under the old one behind.
inline std::string identityText(const FileIdentity& file) {
    return std::format("{}:{}:{}:{}", file.device, file.inode, file.size, file.modifiedNs);
}

}  // namespace wallpaperx
