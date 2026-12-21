// SPDX-License-Identifier: GPL-3.0-or-later

#include "shader_settings.h"

#include "shader_annotations.h"
#include "shader_text.h"

#include <map>
#include <optional>
#include <string>
#include <utility>

namespace wallpaperx::we {

namespace {

struct Default {
    // Nothing where it does not read.
    std::optional<Constant> value;
    bool share = false;
};
// By the name scenes set each by.
using Settings = std::map<std::string, Default>;

Settings settingsOf(const ProgramInput* input)
{
    if (input == nullptr) return {};
    Settings out;
    const auto take = [&](const std::string& name, const Annotations::Uniform& uniform) {
        const std::string material = stringOf(uniform.json, "material");
        const auto type = parseType(canonicalType(uniform.type));
        if (material.empty() || uniform.array || !type || !type->value || type->value->columns != 1) return;
        if (type->value->base == GlslType::Base::Bool) return;
        auto numbers = annotatedDefault(uniform.json);
        const bool share = layersOwn(name) != LayersOwn::None;
        if (numbers) numbers->resize(type->value->rows, share ? 1.0 : 0.0);
        out.emplace(material, Default{std::move(numbers), share});
    };
    const Annotations annotations = annotationsOf(*input);
    for (const auto& [name, uniform] : annotations.uniforms) take(name, uniform);
    for (const auto& [name, uniform] : annotations.fragmentOwn) take(name, uniform);
    return out;
}

// A material file's scripts are not run.
Field<Constant> withoutScripts(Field<Constant> field)
{
    field.script.clear();
    for (FieldLayer& layer : field.within) layer.script.clear();
    return field;
}

} // namespace

void writeOutSettings(Scene& scene, const std::function<const ProgramInput*(const std::string&)>& input)
{
    std::map<std::string, Settings> byShader;
    for (SceneObject& object : scene.objects) {
        auto* look = std::get_if<ImageObject>(&object.content);
        if (auto* text = std::get_if<TextObject>(&object.content); text != nullptr && text->error.empty()) look = &text->look;
        if (look == nullptr) continue;
        for (EffectInstance& instance : look->effects) {
            const auto effect = scene.effects.find(instance.file);
            if (effect == scene.effects.end() || !effect->second) continue;
            std::size_t position = 0;
            for (const EffectPass& pass : effect->second->passes) {
                if (pass.kind != EffectPass::Kind::Draw) continue;
                const std::size_t at = position++;
                const auto material = scene.materials.find(pass.material);
                if (material == scene.materials.end() || material->second.passes.empty()) continue;
                const MaterialPass& drawn = material->second.passes.front();
                auto known = byShader.find(drawn.shader);
                if (known == byShader.end()) known = byShader.emplace(drawn.shader, settingsOf(input(drawn.shader))).first;
                if (instance.passes.size() <= at) instance.passes.resize(at + 1);
                EffectPassValues& values = instance.passes[at];
                for (const auto& [name, setting] : known->second) {
                    if (setting.share) values.shares.insert(name);
                    if (!setting.value || values.constants.contains(name)) continue;
                    const auto ofMaterial = drawn.constants.find(name);
                    values.unset.emplace(name, ofMaterial != drawn.constants.end() ? withoutScripts(ofMaterial->second) : Field<Constant>{*setting.value});
                }
            }
        }
    }
}

} // namespace wallpaperx::we
