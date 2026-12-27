// SPDX-License-Identifier: GPL-3.0-or-later

#include "unmet_said.h"

#include "scene_values.h"

#include <algorithm>

namespace wallpaperx::we {

std::optional<std::vector<Asker>> askersOf(const Scene& scene, const Unmet& entry)
{
    // The one that stands for the rest (UnmetList::kMore), or a script's.
    if (entry.place.file.empty() || entry.kind == Unmet::Kind::ScriptMember) return std::nullopt;
    const bool reaches = entry.said == NotDrawnKind::EffectsReach;
    std::vector<Asker> out;
    const std::string& file = entry.place.file;
    const auto ofEffect = [&](const EffectInstance& effect) {
        if (effect.file == file) return true;
        const auto read = scene.effects.find(effect.file);
        return read != scene.effects.end() && read->second &&
               std::ranges::contains(read->second->passes, file, &EffectPass::material);
    };
    for (const SceneObject& object : scene.objects) {
        const ImageObject* look = lookOf(object);
        const bool names = entry.place.object == object.id || std::ranges::contains(entry.others, object.id);
        // Of a file, only the first layer naming it is noted.
        const Model* model = nullptr;
        if (look != nullptr && !look->model.empty()) {
            const auto found = scene.models.find(look->model);
            if (found != scene.models.end()) model = &found->second;
        }
        const bool uses = model != nullptr && (look->model == file || model->material == file || model->puppet == file);
        Asker asker{&object, {}};
        if (look != nullptr && !uses) {
            for (const EffectInstance& effect : look->effects) {
                if (ofEffect(effect) || (names && reaches)) asker.effects.push_back(&effect);
            }
        }
        if (names || uses || !asker.effects.empty()) out.push_back(std::move(asker));
    }
    if (out.empty() && !entry.place.object) return std::nullopt;
    // What a layer passes on shows only through its effects.
    if (reaches) std::erase_if(out, [](const Asker& asker) { return asker.effects.empty(); });
    return out;
}

// No default: a new kind fails -Werror=switch until it is here.
NotDrawn::About aboutOf(NotDrawnKind kind)
{
    using enum NotDrawnKind;
    using enum NotDrawn::About;
    switch (kind) {
    case Anchored:
        return Place;
    case Puppet:
    case Swinging:
        return Bones;
    // INFERRED: of a tilted layer only itself is seen with a depth, not what hangs from it.
    case Tilted:
    case Spacing:
    case Font:
    case Text:
    case Video:
    case VideoStill:
    case VideoMemory:
        return Look;
    case Bloom:
    case Hdr:
    case HdrGlow:
    case Effect:
    case EffectsReach:
    case Script:
    case ScriptsStopped:
    case Media:
    case SoundReactive:
    case Particles:
    case ParticleMotion:
    case Sound:
    case SoundsMany:
    case SoundPlace:
    case Mesh:
    case Layer:
    case PictureLook:
    case Clicks:
    case Dates:
    case Rearranged:
    case Moved:
    case CameraShake:
    case CameraView:
    case Animation:
    case Unknown:
        return Own;
    }
    return Own;
}

bool mayTilt(const SceneObject& object)
{
    const Field<Vec3>& angles = object.angles;
    const auto bound = [](const Source& source) { return std::holds_alternative<Binding>(source); };
    if (bound(angles.source) || std::ranges::any_of(angles.within, bound, &FieldLayer::source)) return true;
    const Animation* animation = animationOf(angles);
    const auto turns = [&](std::size_t axis) {
        const bool moved = animation != nullptr && axis < animation->channels.size() && !animation->channels[axis].empty();
        if (moved && std::ranges::any_of(animation->channels[axis], [](const Keyframe& key) { return key.value != 0; })) return true;
        return angles.value[axis] != 0 && (!moved || animation->relative);
    };
    return turns(0) || turns(1);
}

} // namespace wallpaperx::we
