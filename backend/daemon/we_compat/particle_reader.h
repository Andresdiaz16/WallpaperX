// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// For implementation files only, as json_document.h is.

#include "json_document.h"
#include "particles.h"

namespace wallpaperx::we {

// A particle system's file, a JSON object, as described. Never fails: what does not read is as if not written, but for the
// material, empty then.
ParticleSystem readParticleSystem(const nlohmann::ordered_json& file);

// Onto a list of what is not drawn, once each; past kMostLeftOut one "more" stands for the rest. Whether there is room for more.
bool leaveOut(std::vector<std::string>& list, std::string part);

// Of what a file writes for a key. What it stands at: itself, or what it is given beside a setting, an animation or a script; one
// given nothing beside them stays as it is.
const nlohmann::ordered_json& plainValue(const nlohmann::ordered_json& written);
// Off, 0 or empty.
bool isOff(const nlohmann::ordered_json& value);
// A setting, an animation or a script changes it.
bool isDriven(const nlohmann::ordered_json& written);
// Whether it matters that it is passed over.
inline bool saysSomething(const nlohmann::ordered_json& written) { return isDriven(written) || !isOff(plainValue(written)); }

} // namespace wallpaperx::we
