// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// For implementation files only, as json_document.h is.

#include "json_document.h"
#include "particles.h"
#include "we_read_object.h"

namespace wallpaperx::we {

// A particle system's file, a JSON object, as described. Never fails: what does not read is as if not written, but for the
// material, empty then.
ParticleSystem readParticleSystem(const nlohmann::ordered_json& file);

// Onto a list of what is not drawn, once each; past kMostLeftOut one "more" stands for the rest. Whether there is room for more.
bool leaveOut(std::vector<std::string>& list, std::string part);

} // namespace wallpaperx::we
