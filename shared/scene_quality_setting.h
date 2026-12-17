// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// How Wallpaper Engine scenes are drawn and what they are told, on every screen, shared by the daemon, wpxctl and the app.
// Header-only: the app does not link the daemon.

#include "frame_rate_setting.h"
#include "setting_choices.h"
#include "setting_text.h"

#include <optional>
#include <string>
#include <string_view>

namespace wallpaperx {

// The scene-wide glow, and no other effect.
enum class PostProcessing { Disabled, Enabled, Ultra };

inline constexpr ChoiceNames<PostProcessing> kPostProcessing[] = {
    {PostProcessing::Disabled, "disabled", "disabled", "no glow over the whole scene"},
    {PostProcessing::Enabled, "enabled", "enabled", "the normal glow, in HDR scenes too"},
    {PostProcessing::Ultra, "ultra", "ultra", "the normal glow, and in HDR scenes the HDR one"},
};

inline constexpr PostProcessing kDefaultPostProcessing = PostProcessing::Ultra;

// Whether a scene's pictures are held at half their width and height. "The limit" is that on the graphics
// memory of one scene (we::sceneMemoryLimit()).
enum class TextureResolution { HighQuality, HighPerformance, Automatic };

inline constexpr ChoiceNames<TextureResolution> kTextureResolutions[] = {
    {TextureResolution::HighQuality, "high_quality", "quality",
     "every picture whole, even where a scene then takes more graphics memory than its limit"},
    {TextureResolution::HighPerformance, "high_performance", "performance",
     "every picture at half its width and height, where that takes less memory"},
    {TextureResolution::Automatic, "automatic", "auto",
     "every picture whole while the scene is within its limit; past it the largest at half size"},
};

inline constexpr TextureResolution kDefaultTextureResolution = TextureResolution::HighQuality;

// Whether a scene's pictures are drawn from copies compressed to BC7 once those are made, in the background. Pictures
// a scene's author shipped compressed are drawn as they are either way.
enum class PictureCompression { Off, On };

inline constexpr ChoiceNames<PictureCompression> kPictureCompressions[] = {
    {PictureCompression::Off, "off", "off", "every picture as the scene holds it"},
    {PictureCompression::On, "on", "on", "pictures compressed once, in the background, to a quarter of their graphics memory"},
};

inline constexpr PictureCompression kDefaultPictureCompression = PictureCompression::On;

// Whether scenes are told what plays on the computer: Wallpaper Engine's "Media integration support".
enum class MediaIntegration { Off, On };

inline constexpr ChoiceNames<MediaIntegration> kMediaIntegrations[] = {
    {MediaIntegration::Off, "off", "off", "scenes are told that nothing plays, and no media player is asked"},
    {MediaIntegration::On, "on", "on", "scenes made for it show the song, its album picture and where it stands"},
};

inline constexpr MediaIntegration kDefaultMediaIntegration = MediaIntegration::On;

static_assert(inEnumOrder(kPostProcessing, PostProcessing::Ultra), "one row per PostProcessing, in the enum's order");
static_assert(inEnumOrder(kTextureResolutions, TextureResolution::Automatic),
              "one row per TextureResolution, in the enum's order");
static_assert(inEnumOrder(kPictureCompressions, PictureCompression::On), "one row per PictureCompression, in the enum's order");
static_assert(inEnumOrder(kMediaIntegrations, MediaIntegration::On), "one row per MediaIntegration, in the enum's order");

constexpr const auto& tableOf(PostProcessing) { return kPostProcessing; }
constexpr const auto& tableOf(TextureResolution) { return kTextureResolutions; }
constexpr const auto& tableOf(PictureCompression) { return kPictureCompressions; }
constexpr const auto& tableOf(MediaIntegration) { return kMediaIntegrations; }

// Sets the frame rate of every screen and the post-processing in one action. Never stored: which one is in
// force is what the two settings come to (presetOf()).
struct Preset {
    const char* name;  // on the wire, and what wpxctl takes and shows
    int frameRate;
    PostProcessing postProcessing;
};

inline constexpr Preset kPresets[] = {
    {"low", 15, PostProcessing::Disabled},
    {"medium", 15, PostProcessing::Enabled},
    {"high", 25, PostProcessing::Enabled},
    {"ultra", 30, PostProcessing::Ultra},
};

inline const Preset* presetNamed(std::string_view name) {
    for (const Preset& preset : kPresets) {
        if (name == preset.name) return &preset;
    }
    return nullptr;
}

// The one the settings in force amount to; null for any other pair, and where either is not known.
inline const Preset* presetOf(std::optional<int> frameRate, std::optional<PostProcessing> postProcessing) {
    for (const Preset& preset : kPresets) {
        if (frameRate == preset.frameRate && postProcessing == preset.postProcessing) return &preset;
    }
    return nullptr;
}

// "low, medium, high or ultra", for a refusal.
inline std::string presetChoices() {
    return choicesText(kPresets, [](const Preset& preset) { return preset.name; });
}

}  // namespace wallpaperx
