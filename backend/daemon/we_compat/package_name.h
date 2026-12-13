// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace wallpaperx::we {

// The longest name a scene package may give a file, which also bounds every text of a compiled program.
// The basis is in PLAN.md.
inline constexpr std::uint32_t kMaxPackageNameBytes = 4096;

} // namespace wallpaperx::we
