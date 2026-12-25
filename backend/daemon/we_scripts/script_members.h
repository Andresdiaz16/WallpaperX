// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What is known of members scripts ask for and do not get, or that do not do what they should: those the script reference names, and
// a few files write. Any other is noted all the same, as not known whether it is seen. The scripts' process goes by it to tell a
// member of Wallpaper Engine's from one a script made up for itself, the daemon to say how it shows.

#include "script_protocol.h"
#include "../../../shared/we_unmet.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace wallpaperx::we {

constexpr std::string_view nameOf(ScriptObject object)
{
    using enum ScriptObject;
    switch (object) {
    case Scene: return "scene";
    case ImageLayer: return "image layer";
    case TextLayer: return "text layer";
    case SoundLayer: return "sound layer";
    case ParticleLayer: return "particle layer";
    case Layer: return "layer";
    case ParticleInstance: return "particle settings";
    case Effect: return "effect";
    case Material: return "material";
    case Animation: return "animation";
    case PictureAnimation: return "picture animation";
    case AnimationLayer: return "animation layer";
    case Video: return "video or still picture";
    case Engine: return "engine";
    case Input: return "input";
    case LocalStorage: return "localStorage";
    case Console: return "console";
    case ScriptProperties: return "script properties";
    case AudioBuffers: return "audio buffers";
    case Constant: return "constant";
    case Event: return "event";
    case Handler: return "event function";
    case Module: return "module";
    case Date: return "date option";
    case Vec2: return "Vec2";
    case Vec3: return "Vec3";
    case Vec4: return "Vec4";
    case Mat3: return "Mat3";
    case Mat4: return "Mat4";
    case Count: break;
    }
    return "object";
}

struct KnownMember {
    // A bit for each ScriptObject it is a member of.
    std::uint32_t objects;
    // "()" ends one called, "*" stands for any ending.
    std::string_view name;
    // Nothing: it is no gap.
    std::optional<Unmet::Shows> shows;
    // Unmet::said.
    std::optional<NotDrawnKind> said = std::nullopt;
};

namespace known_members {

constexpr std::uint32_t of(auto... objects) { return ((std::uint32_t(1) << std::uint8_t(objects)) | ...); }

using enum ScriptObject;
using enum Unmet::Shows;
using Said = NotDrawnKind;

inline constexpr std::uint32_t kLayers = of(ImageLayer, TextLayer, SoundLayer, ParticleLayer, Layer);
inline constexpr std::uint32_t kPictures = of(ImageLayer, TextLayer);

inline constexpr KnownMember kAll[] = {
    {kLayers, "getAttachment*", Seen, Said::Moved},
    {kLayers, "setParent()", Seen, Said::Rearranged},
    {kLayers, "perspective", Seen, Said::Tilted},
    {kLayers, "copybackground", Seen, Said::EffectsReach},
    {kLayers, "pathfollow", Seen, Said::Moved},
    {kLayers, "pathprogress", Seen, Said::Moved},
    {kLayers, "pathalign", Seen, Said::Moved},
    {kPictures, "pathdeform*", Seen, Said::Moved},
    {kPictures, "transformAttachmentToTexture()", Seen, Said::Moved},
    {of(ImageLayer), "alignment", Seen, Said::Moved},
    {of(ImageLayer), "getTextureAnimation()", Seen, Said::Animation},
    {of(ImageLayer), "getVideoTexture()", Seen, Said::Video},
    {of(ImageLayer), "playSingleAnimation()", Seen, Said::Puppet},
    {of(ImageLayer), "createAnimationLayer()", Seen, Said::Puppet},
    {of(ImageLayer), "destroyAnimationLayer()", Seen, Said::Puppet},
    {of(ImageLayer), "getBone*", Seen, Said::Puppet},
    {of(ImageLayer), "getLocalBone*", Seen, Said::Puppet},
    {of(ImageLayer), "setBone*", Seen, Said::Puppet},
    {of(ImageLayer), "setLocalBone*", Seen, Said::Puppet},
    {of(ImageLayer), "applyBonePhysicsImpulse()", Seen, Said::Swinging},
    {of(ImageLayer), "getBlendShape*", Seen, Said::Puppet},
    {of(ImageLayer), "setBlendShapeWeight()", Seen, Said::Puppet},
    {of(TextLayer), "anchor", Seen, Said::Anchored},
    // Heard, not seen; as sound layers are not played at all, the layer itself is told of.
    {of(SoundLayer), "playbackmode", Unknown},
    {of(SoundLayer), "mintime", Unknown},
    {of(SoundLayer), "maxtime", Unknown},
    {of(SoundLayer), "attenuation", Unknown},
    {of(SoundLayer), "mindistance", Unknown},
    // Of the models, lights, cameras and sprites of 3D scenes.
    {of(Layer), "rootmotion", Unknown},
    {of(Layer), "rootMotionDelta*", Unknown},
    {of(Layer), "castshadow", Unknown},
    {of(Layer), "castvolumetrics", Unknown},
    {of(Layer), "cascadedistance*", Unknown},
    {of(Layer), "light", Unknown},
    {of(Layer), "lightsourcesize", Unknown},
    {of(Layer), "color", Unknown},
    {of(Layer), "intensity", Unknown},
    {of(Layer), "radius", Unknown},
    {of(Layer), "exponent", Unknown},
    {of(Layer), "innercone", Unknown},
    {of(Layer), "outercone", Unknown},
    {of(Layer), "controlpoint", Unknown},
    {of(Layer), "usecookie", Unknown},
    {of(Layer), "density", Unknown},
    {of(Layer), "volumetrics*", Unknown},
    {of(Layer), "distance", Unknown},
    {of(Layer), "fov", Unknown},
    {of(Layer), "zoom", Unknown},
    {of(Layer), "queuemode", Unknown},
    {of(Layer), "repeatsequence", Unknown},
    {of(Layer), "disableaftercompletion", Unknown},
    {of(Layer), "backgroundplay", Unknown},
    {of(Layer), "size", Unknown},
    {of(Layer), "alpha", Unknown},
    {of(Layer), "brightness", Unknown},
    {of(Layer), "orientation", Unknown},
    {of(Layer), "axis", Unknown},
    {of(Layer), "worldspace", Unknown},
    {of(Layer), "rotation", Unknown},
    {of(Layer), "camerarelative", Unknown},
    {of(Layer), "orienttowardsscreencenter", Unknown},
    {of(Layer), "occlusion*", Unknown},
    {of(ParticleInstance), "*", Seen, Said::ParticleMotion},
    {of(Effect), "executeMaterialFunction()", Seen, Said::Effect},
    {of(AnimationLayer), "blend", Seen, Said::Puppet},
    {of(AnimationLayer), "rate", Seen, Said::Puppet},
    {of(AnimationLayer), "play()", Seen, Said::Puppet},
    {of(AnimationLayer), "pause()", Seen, Said::Puppet},
    {of(AnimationLayer), "stop()", Seen, Said::Puppet},
    {of(AnimationLayer), "setFrame()", Seen, Said::Puppet},
    {of(AnimationLayer), "addEndedCallback()", Seen, Said::Puppet},
    // Of what getVideoTexture() gives, which is told already, or of a still picture.
    {of(Video), "addEndedCallback()", Seen},
    {of(Video), "loop", Seen},
    {of(Scene), "createLayer()", Seen, Said::Rearranged},
    {of(Scene), "duplicateLayer()", Seen, Said::Rearranged},
    {of(Scene), "destroyLayer()", Seen, Said::Rearranged},
    {of(Scene), "sortLayer()", Seen, Said::Rearranged},
    {of(Scene), "setCameraTransforms()", Seen, Said::CameraView},
    {of(Scene), "createModelData()", Seen, Said::Mesh},
    {of(Scene), "camerashake*", Seen, Said::CameraShake},
    {of(Scene), "cameraparallax*", Seen, Said::CameraView},
    {of(Scene), "clearenabled", Seen, Said::PictureLook},
    {of(Scene), "bloomhdr*", Seen, Said::Hdr},
    {of(Scene), "perspectiveoverridefov", Seen, Said::CameraView},
    {of(Scene), "ambientcolor", Unknown},
    {of(Scene), "skylightcolor", Unknown},
    {of(Scene), "fog*", Unknown},
    {of(Scene), "fov", Unknown},
    {of(Scene), "nearz", Unknown},
    {of(Scene), "farz", Unknown},
    {of(Scene), "transparentsorting", Unknown},
    {of(Scene), "gravity*", Unknown},
    {of(Scene), "wind*", Unknown},
    // Only what is asked for as a script loads is filled.
    {of(Engine), "registerAudioBuffers()", Seen, Said::SoundReactive},
    // A shortcut the user sets, and what a script keeps of what the user chose.
    {of(Engine), "openUserShortcut()", Setting},
    {of(LocalStorage), "set()", Setting},
    {of(Event), "hitBox", Unknown},
    {of(Handler), "animationEvent()", Seen, Said::Script},
    {of(Handler), "cameraEvent()", Unknown},
    // Told when a script removes a layer, which none can, and that is noted; and only within the editor.
    {of(Handler), "destroy()", std::nullopt},
    {of(Handler), "editorDraw()", std::nullopt},
    // Always given as nothing, which only shows where the time is read out.
    {of(Date), "*", Seen, Said::Dates},
    // The components a vector of fewer numbers has not, there as here.
    {of(Vec2, Vec3, Vec4), "x", std::nullopt},
    {of(Vec2, Vec3, Vec4), "y", std::nullopt},
    {of(Vec2, Vec3, Vec4), "z", std::nullopt},
    {of(Vec2, Vec3, Vec4), "w", std::nullopt},
    {of(Vec2, Vec3, Vec4), "2", std::nullopt},
    {of(Vec2, Vec3, Vec4), "3", std::nullopt},
    // Every matrix has its own.
    {of(Mat3, Mat4), "m", std::nullopt},
};

} // namespace known_members

// Null for one that is not known.
constexpr const KnownMember* knownMember(ScriptObject object, std::string_view name)
{
    const auto found = std::ranges::find_if(known_members::kAll, [&](const KnownMember& known) {
        if ((known.objects >> std::uint8_t(object) & 1) == 0) return false;
        return known.name.ends_with('*') ? name.starts_with(known.name.substr(0, known.name.size() - 1)) : name == known.name;
    });
    return found == std::ranges::end(known_members::kAll) ? nullptr : found;
}

// Which members are told of: each once, and of the many a script may make up, or name of one row that stands for many, only so
// many, so that none keeps out one of another row. The scripts' process goes by it, and the daemon again, as it believes nothing
// of what that says.
class MembersTold {
public:
    static constexpr std::size_t kMostUnknown = 64;
    static constexpr std::size_t kMostOfOne = 8;
    static constexpr std::size_t kMost = kMostUnknown + std::size(known_members::kAll) * kMostOfOne;

    // Whether that one is still to be told of.
    bool wants(ScriptObject object, std::string_view name) const
    {
        const KnownMember* const known = knownMember(object, name);
        return m_counts[rowOf(known)] < (known != nullptr ? kMostOfOne : kMostUnknown) && !m_told.contains(std::pair(object, std::string(name)));
    }
    void add(ScriptObject object, std::string_view name)
    {
        if (m_told.emplace(object, name).second) ++m_counts[rowOf(knownMember(object, name))];
    }

private:
    // The last is for those that are not known.
    static std::size_t rowOf(const KnownMember* known) { return known != nullptr ? std::size_t(known - known_members::kAll) : std::size(known_members::kAll); }

    std::set<std::pair<ScriptObject, std::string>> m_told;
    std::array<std::size_t, std::size(known_members::kAll) + 1> m_counts{};
};

} // namespace wallpaperx::we
