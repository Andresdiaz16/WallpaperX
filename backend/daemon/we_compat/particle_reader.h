// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// For implementation files only, as json_document.h is.

#include "json_document.h"
#include "particles.h"

namespace wallpaperx::we {

// A particle system's file, a JSON object, as described. Never fails: what does not read is as if not written, but for the
// material, empty then.
ParticleSystem readParticleSystem(const nlohmann::ordered_json& file);

} // namespace wallpaperx::we
