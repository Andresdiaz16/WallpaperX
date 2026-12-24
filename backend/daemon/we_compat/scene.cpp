// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene.h"

#include "json_document.h"
#include "particle_reader.h"
#include "shader_program.h"
#include "we_numbers.h"
#include "daemon/log_escape.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace wallpaperx::we {

namespace {

using Json = nlohmann::ordered_json;

// A value reader says what is wrong as a predicate ("is not a number"); each caller puts in front of
// it what was being read ("alpha", "object 12: "), and readScene() the file and the full stop. A
// refusal that is already a sentence -- a file not found, or not JSON -- travels as Sentence.
struct Sentence {
    std::string text;
};
template <class T> using Read = std::expected<T, std::string>;
template <class T> using FileRead = std::expected<T, Sentence>;

std::unexpected<std::string> fail(std::string what) { return std::unexpected(std::move(what)); }

std::string shown(std::string_view text) { return sanitizeForLog(text, 256); }

std::unexpected<Sentence> sentence(std::string_view file, std::string_view what)
{
    return std::unexpected(Sentence{std::format("{}: {}.", shown(file), what)});
}

std::optional<double> number(const Json& value)
{
    if (!value.is_number()) return std::nullopt;
    const double out = value.get<double>();
    return std::isfinite(out) ? std::optional(out) : std::nullopt;
}

std::optional<bool> boolean(const Json& value)
{
    return value.is_boolean() ? std::optional(value.get<bool>()) : std::nullopt;
}

template <std::size_t N> std::optional<std::array<double, N>> numbers(const Json& value)
{
    if (!value.is_string()) return std::nullopt;
    return numberArray<N>(value.get_ref<const std::string&>());
}

std::optional<Constant> constant(const Json& value)
{
    if (const auto one = number(value)) return Constant{*one};
    if (!value.is_string()) return std::nullopt;
    auto read = numberList(value.get_ref<const std::string&>(), 4);
    if (!read) return std::nullopt;
    return std::move(*read);
}

std::optional<std::int64_t> whole(const Json& value)
{
    if (value.is_number_unsigned()) {
        const auto out = value.get<std::uint64_t>();
        if (out > std::uint64_t(std::numeric_limits<std::int64_t>::max())) return std::nullopt;
        return std::int64_t(out);
    }
    return value.is_number_integer() ? std::optional(value.get<std::int64_t>()) : std::nullopt;
}

// The member `key` of `object`, or null when there is none.
const Json& member(const Json& object, const char* key)
{
    static const Json kNull;
    const auto it = object.find(key);
    return it == object.end() ? kNull : *it;
}

// Value readers, each refusing with a predicate.

// A name the scene's files give another file, a setting, a shader or a switch.
Read<std::string> name(const Json& value)
{
    if (!value.is_string()) return fail("is not text");
    const auto& text = value.get_ref<const std::string&>();
    if (text.empty()) return fail("is empty");
    if (text.size() > kMaxPackageNameBytes) return fail(std::format("is longer than {} bytes", kMaxPackageNameBytes));
    return text;
}

// As name(), but empty for none.
Read<std::string> nameOrNone(const Json& value)
{
    if (value.is_string() && value.get_ref<const std::string&>().empty()) return std::string();
    return name(value);
}

// A layer of it is drawn in its own rectangle, which a puppet's mesh may take the place of: not one covering the whole scene,
// nor one passing on what is behind it.
bool bendable(const Model& model) { return !model.fullscreen && !model.passthrough; }

Read<bool> flag(const Json& value)
{
    const auto read = boolean(value);
    return read ? Read<bool>(*read) : fail("is not true or false");
}

Read<Vec2> vec2(const Json& value)
{
    const auto read = numbers<2>(value);
    return read ? Read<Vec2>(*read) : fail("is not two numbers");
}

Read<Vec3> vec3(const Json& value)
{
    const auto read = numbers<3>(value);
    return read ? Read<Vec3>(*read) : fail("is not three numbers");
}

Read<double> plainNumber(const Json& value)
{
    const auto read = number(value);
    return read ? Read<double>(*read) : fail("is not a number");
}

// Reads `object`'s `key` into `into` when it is there and not null; else leaves `into` as it was.
template <class T, class Reader> std::optional<std::string> readMember(const Json& object, const char* key, T& into, Reader reader)
{
    const Json& value = member(object, key);
    if (value.is_null()) return std::nullopt;
    auto read = reader(value);
    if (!read) return std::format("{} {}", key, read.error());
    into = std::move(*read);
    return std::nullopt;
}

Read<Binding> readBinding(const Json& user)
{
    Binding binding;
    auto setting = name(user.is_object() ? member(user, "name") : user);
    if (!setting) return fail("names a setting that " + setting.error());
    binding.setting = std::move(*setting);
    if (!user.is_object()) return binding;
    if (const Json& condition = member(user, "condition"); !condition.is_null()) {
        if (!condition.is_string() || condition.get_ref<const std::string&>().size() > kMaxPackageNameBytes) {
            return fail("has a setting condition that is not short text");
        }
        binding.condition = condition.get<std::string>();
    }
    return binding;
}

Read<Keyframe::Handle> handle(const Json& value)
{
    if (!value.is_object()) return fail("is not an object");
    Keyframe::Handle out;
    if (auto why = readMember(value, "enabled", out.enabled, flag)) return fail(std::move(*why));
    if (auto why = readMember(value, "x", out.x, plainNumber)) return fail(std::move(*why));
    if (auto why = readMember(value, "y", out.y, plainNumber)) return fail(std::move(*why));
    return out;
}

// A well-formed animation outside the limits scene.h sets: which one.
struct OutOfRange {
    std::string what;
};

// Every refusal comes before OutOfRange, so a malformed animation refuses whatever its numbers.
Read<std::variant<Animation, OutOfRange>> readAnimation(const Json& animation)
{
    if (!animation.is_object()) return fail("has an animation that is not an object");
    Animation out;
    std::optional<OutOfRange> outside;
    const auto limit = [&outside](std::string what) {
        if (!outside) outside = OutOfRange{std::move(what)};
    };
    static constexpr const char* kChannels[] = {"c0", "c1", "c2", "c3"};
    for (const char* key : kChannels) {
        const Json& channel = member(animation, key);
        if (channel.is_null()) break;
        if (!channel.is_array()) return fail(std::format("has an animation channel {} that is not a list", key));
        if (channel.size() > kMaxKeyframes) {
            return fail(std::format("has an animation channel of {} keyframes, more than {}", channel.size(), kMaxKeyframes));
        }
        std::vector<Keyframe>& frames = out.channels.emplace_back();
        for (const Json& written : channel) {
            const auto at = written.is_object() ? number(member(written, "frame")) : std::nullopt;
            const auto value = written.is_object() ? number(member(written, "value")) : std::nullopt;
            if (!at || !value) return fail(std::format("has a keyframe in {} without a numeric frame and value", key));
            if (std::abs(*at) > kMaxAnimationFrames) {
                limit(std::format("keyframe in {} is further than {:.0f} frames from the start", key, kMaxAnimationFrames));
            }
            if (!frames.empty() && *at < frames.back().frame) {
                return fail(std::format("has keyframes in {} that are not in rising frame order", key));
            }
            Keyframe frame{*at, *value};
            if (auto why = readMember(written, "front", frame.front, handle)) {
                return fail(std::format("has a keyframe in {} whose {}", key, *why));
            }
            if (auto why = readMember(written, "back", frame.back, handle)) {
                return fail(std::format("has a keyframe in {} whose {}", key, *why));
            }
            frames.push_back(frame);
        }
    }
    if (out.channels.empty()) return fail("is animated without a channel c0");
    for (std::size_t i = out.channels.size(); i < std::size(kChannels); ++i) {
        if (!member(animation, kChannels[i]).is_null()) return fail("has animation channels with a gap between them");
    }

    const Json& options = member(animation, "options");
    if (!options.is_object()) return fail("has an animation without options");
    const auto fps = number(member(options, "fps"));
    const auto length = number(member(options, "length"));
    if (!fps || *fps <= 0) return fail("has an animation whose fps is not a positive number");
    if (*fps < kMinAnimationFps || *fps > kMaxAnimationFps) {
        limit(std::format("fps is outside {} to {}", kMinAnimationFps, kMaxAnimationFps));
    }
    if (!length || *length < 0) return fail("has an animation whose length is not a number of frames");
    if (*length > kMaxAnimationFrames) limit(std::format("length is more than {:.0f} frames", kMaxAnimationFrames));
    out.fps = *fps;
    out.length = *length;
    const Json& mode = member(options, "mode");
    if (mode == "loop") {
        out.mode = Animation::Mode::Loop;
    } else if (mode == "single") {
        out.mode = Animation::Mode::Single;
    } else if (mode == "mirror") {
        out.mode = Animation::Mode::Mirror;
    } else {
        return fail("has an animation whose mode is neither loop, single nor mirror");
    }
    for (const auto& [object, key, into] : {std::tuple{&options, "wraploop", &out.wrapLoop},
                                            std::tuple{&options, "startpaused", &out.startPaused},
                                            std::tuple{&animation, "relative", &out.relative}}) {
        if (auto why = readMember(*object, key, *into, flag)) return fail("has an animation whose " + *why);
    }
    if (const Json& label = member(options, "name"); !label.is_null()) {
        if (!label.is_string()) return fail("has an animation whose name is not text");
        out.name = label.get<std::string>();
    }
    if (const Json& parent = member(options, "parent"); parent.is_object() && member(parent, "key").is_string()) {
        out.parent = member(parent, "key").get<std::string>();
    }
    if (outside) return std::move(*outside);
    return out;
}

// The source and script of a field written as an object. An animation on a field that cannot take its
// values, not `animates`, is left out unread.
Read<FieldLayer> readLayer(const Json& value, bool animates)
{
    FieldLayer layer;
    std::optional<Binding> binding;
    if (const Json& user = member(value, "user"); !user.is_null()) {
        auto read = readBinding(user);
        if (!read) return fail(std::move(read.error()));
        binding = std::move(*read);
    }
    std::optional<Animation> played;
    const Json& animation = member(value, "animation");
    if (!animation.is_null() && !animates) {
        layer.ignoredAnimation = "keyframes cannot give text";
    } else if (!animation.is_null()) {
        auto read = readAnimation(animation);
        if (!read) return fail(std::move(read.error()));
        if (auto* outside = std::get_if<OutOfRange>(&*read)) {
            layer.ignoredAnimation = std::move(outside->what);
        } else {
            played = std::get<Animation>(std::move(*read));
        }
    }
    if (binding && played) {
        layer.source = BoundAndAnimated{std::move(*binding), std::move(*played)};
    } else if (played) {
        layer.source = std::move(*played);
    } else if (binding && (!animates || layer.ignoredAnimation.empty())) {
        // An ignored animation still outranks the binding it was written with, where one can play.
        layer.source = std::move(*binding);
    }
    if (const Json& script = member(value, "script"); !script.is_null()) {
        if (!script.is_string()) return fail("has a script that is not text");
        layer.script = script.get<std::string>();
    }
    if (const Json& given = member(value, "scriptproperties"); given.is_object()) layer.scriptProperties = given.dump();
    return layer;
}

// `value` as a field whose plain form `plain` reads, `type` saying what that form is. A field written
// as another's value is read without recursing; the JSON depth limit bounds how many there are.
// `animates`: whether keyframes can give it a value.
template <class T, class Plain> Read<Field<T>> readField(const Json& value, Plain plain, std::string_view type, bool animates = true)
{
    Field<T> field;
    const Json* written = &value;
    // An animation was ignored further out: it outranked everything written inside it, so none of
    // that decides the value either.
    bool overruled = false;
    for (; written->is_object(); written = &member(*written, "value")) {
        auto layer = readLayer(*written, animates);
        if (!layer) return fail(std::move(layer.error()));
        if (overruled) layer->source = Fixed{};
        overruled = overruled || (animates && !layer->ignoredAnimation.empty());
        if (written == &value) {
            field.source = std::move(layer->source);
            field.script = std::move(layer->script);
            field.ignoredAnimation = std::move(layer->ignoredAnimation);
            field.scriptProperties = std::move(layer->scriptProperties);
        } else {
            field.within.push_back(std::move(*layer));
        }
    }
    auto read = plain(*written);
    if (!read) {
        return fail(written == &value ? std::format("is not {}", type) : std::format("has a value that is not {}", type));
    }
    field.value = std::move(*read);
    return field;
}

Read<Field<double>> numberField(const Json& value) { return readField<double>(value, number, "a number"); }
Read<Field<bool>> boolField(const Json& value) { return readField<bool>(value, boolean, "true or false"); }
Read<Field<Vec2>> vec2Field(const Json& value) { return readField<Vec2>(value, numbers<2>, "two numbers"); }
Read<Field<Vec3>> vec3Field(const Json& value) { return readField<Vec3>(value, numbers<3>, "three numbers"); }
Read<Field<Constant>> constantField(const Json& value)
{
    return readField<Constant>(value, constant, "one to four numbers");
}

// The members of a particle layer's "instanceoverride": one that does not read is passed over, its name in `unread` where it says
// something.
std::map<std::string, Field<Constant>> readableConstants(const Json& values, std::vector<std::string>& unread)
{
    std::map<std::string, Field<Constant>> out;
    if (!values.is_object() || values.size() > kMaxPassValues) {
        if (!isOff(values)) unread.push_back("instanceoverride");
        return out;
    }
    for (const auto& [key, value] : values.items()) {
        auto field = usableName(key) ? constantField(value) : std::unexpected(std::string());
        if (field) out.insert_or_assign(key, std::move(*field));
        else if (key != "id" && saysSomething(value)) unread.push_back(sanitizeForLog(key, 64, LogFraming::Bare));
    }
    return out;
}

std::vector<AnimationLayer> animationLayers(const Json& layers)
{
    std::vector<AnimationLayer> out;
    if (!layers.is_array() || layers.size() > kMaxLayerEffects) return out;
    for (const Json& layer : layers) {
        AnimationLayer& read = out.emplace_back();
        if (!layer.is_object()) continue;
        if (const Json& label = member(layer, "name"); label.is_string()) read.name = label.get<std::string>();
        (void)readMember(layer, "visible", read.visible, boolField);
        if (const auto id = whole(member(layer, "animation")); id && *id >= 0 && *id <= std::numeric_limits<std::uint32_t>::max()) {
            read.animation = std::uint32_t(*id);
        }
        (void)readMember(layer, "rate", read.rate, numberField);
        (void)readMember(layer, "blend", read.blend, numberField);
        read.additive = member(layer, "additive") == true;
    }
    return out;
}

Read<std::map<std::string, std::int64_t>> readCombos(const Json& combos)
{
    if (!combos.is_object()) return fail("is not an object");
    if (combos.size() > kMaxPassValues) return fail(std::format("holds {}, more than {}", combos.size(), kMaxPassValues));
    std::map<std::string, std::int64_t> out;
    for (const auto& [key, value] : combos.items()) {
        const auto read = whole(value);
        if (key.empty() || key.size() > kMaxPackageNameBytes || !read) {
            return fail("holds one that is not a short name with a whole number");
        }
        out.insert_or_assign(key, *read);
    }
    return out;
}

Read<TextureSlots> readTextures(const Json& textures)
{
    if (!textures.is_array()) return fail("is not a list");
    if (textures.size() > kMaxPassTextures) {
        return fail(std::format("lists {} slots, more than {}", textures.size(), kMaxPassTextures));
    }
    TextureSlots out;
    for (const Json& texture : textures) {
        if (texture.is_null()) {
            out.emplace_back();
            continue;
        }
        auto read = name(texture);
        if (!read) return fail("lists a texture that " + read.error());
        out.emplace_back(std::move(*read));
    }
    return out;
}

Read<std::vector<UserTexture>> readUserTextures(const Json& textures)
{
    if (!textures.is_array()) return fail("is not a list");
    if (textures.size() > kMaxPassTextures) {
        return fail(std::format("lists {} slots, more than {}", textures.size(), kMaxPassTextures));
    }
    std::vector<UserTexture> out;
    for (const Json& texture : textures) {
        if (texture.is_null()) {
            out.emplace_back();
        } else if (texture.is_object()) {
            auto system = name(member(texture, "name"));
            if (!system) return fail("lists a system texture whose name " + system.error());
            out.emplace_back(SystemTexture{std::move(*system)});
        } else {
            auto setting = name(texture);
            if (!setting) return fail("lists a setting that " + setting.error());
            out.emplace_back(SettingTexture{std::move(*setting)});
        }
    }
    return out;
}

Read<Blending> blending(const Json& value)
{
    if (value == "normal") return Blending::Normal;
    if (value == "translucent") return Blending::Translucent;
    if (value == "additive") return Blending::Additive;
    return fail("is not normal, translucent or additive");
}

Read<std::map<std::string, Field<Constant>>> readConstants(const Json& constants)
{
    if (!constants.is_object()) return fail("is not an object");
    if (constants.size() > kMaxPassValues) {
        return fail(std::format("holds {}, more than {}", constants.size(), kMaxPassValues));
    }
    std::map<std::string, Field<Constant>> out;
    for (const auto& [key, value] : constants.items()) {
        if (key.empty() || key.size() > kMaxPackageNameBytes) return fail("holds one without a short name");
        auto field = constantField(value);
        if (!field) return fail(std::format("holds {}, which {}", shown(key), field.error()));
        out.insert_or_assign(key, std::move(*field));
    }
    return out;
}

Read<MaterialPass> readPass(const Json& pass)
{
    if (!pass.is_object()) return fail("is not an object");
    MaterialPass out;
    if (auto why = readMember(pass, "shader", out.shader, name)) return fail(std::move(*why));
    if (out.shader.empty()) return fail("names no shader");
    if (auto why = readMember(pass, "blending", out.blending, blending)) return fail(std::move(*why));
    if (auto why = readMember(pass, "textures", out.textures, readTextures)) return fail(std::move(*why));
    if (auto why = readMember(pass, "usertextures", out.userTextures, readUserTextures)) return fail(std::move(*why));
    if (auto why = readMember(pass, "combos", out.combos, readCombos)) return fail(std::move(*why));
    if (auto why = readMember(pass, "constantshadervalues", out.constants, readConstants)) return fail(std::move(*why));
    out.colorWrite = member(pass, "colorwrite") != "disabled";
    out.cullsBack = member(pass, "cullmode") == "normal";
    return out;
}

// In Alignment's order.
constexpr std::string_view kAlignmentNames[] = {"center",   "left",       "right",      "top", "bottom", "topleft",
                                                "topright", "bottomleft", "bottomright"};
static_assert(std::size(kAlignmentNames) == std::size_t(Alignment::BottomRight) + 1);

Read<Alignment> alignment(const Json& value)
{
    if (value.is_string()) {
        const auto name = std::ranges::find(kAlignmentNames, std::string_view(value.get_ref<const std::string&>()));
        if (name != std::end(kAlignmentNames)) return Alignment(name - std::begin(kAlignmentNames));
    }
    return fail("is not one of center, left, right, top, bottom, topleft, topright, bottomleft or bottomright");
}

Read<std::int64_t> blendMode(const Json& value)
{
    const auto read = whole(value);
    if (!read || *read < 0 || *read > std::numeric_limits<std::int32_t>::max()) {
        return fail(std::format("is not a whole number from 0 to {}", std::numeric_limits<std::int32_t>::max()));
    }
    return *read;
}

Read<EffectPassValues> effectPassValues(const Json& pass)
{
    EffectPassValues out;
    if (pass.is_null()) return out;
    if (!pass.is_object()) return fail("is not an object");
    if (auto why = readMember(pass, "combos", out.combos, readCombos)) return fail(std::move(*why));
    if (auto why = readMember(pass, "constantshadervalues", out.constants, readConstants)) return fail(std::move(*why));
    if (auto why = readMember(pass, "textures", out.textures, readTextures)) return fail(std::move(*why));
    if (auto why = readMember(pass, "usertextures", out.userTextures, readUserTextures)) return fail(std::move(*why));
    return out;
}

// What the entry sets besides its file; an error here costs the effect, not the scene.
Read<EffectInstance> effectValues(const Json& effect)
{
    EffectInstance out;
    if (auto why = readMember(effect, "visible", out.visible, boolField)) return fail(std::move(*why));
    const Json& passes = member(effect, "passes");
    if (passes.is_null()) return out;
    if (!passes.is_array()) return fail("passes is not a list");
    if (passes.size() > kMaxEffectPasses) return fail(std::format("passes lists {}, more than {}", passes.size(), kMaxEffectPasses));
    for (const Json& pass : passes) {
        auto read = effectPassValues(pass);
        if (!read) return fail(std::format("pass {} {}", out.passes.size(), read.error()));
        out.passes.push_back(std::move(*read));
    }
    return out;
}

Read<std::vector<EffectInstance>> effectInstances(const Json& effects)
{
    if (!effects.is_array()) return fail("is not a list");
    if (effects.size() > kMaxLayerEffects) return fail(std::format("lists {}, more than {}", effects.size(), kMaxLayerEffects));
    std::vector<EffectInstance> out;
    for (const Json& effect : effects) {
        if (!effect.is_object()) return fail("lists an effect that is not an object");
        auto file = name(member(effect, "file"));
        if (!file) return fail("lists an effect whose file " + file.error());
        auto values = effectValues(effect);
        EffectInstance instance = values ? std::move(*values) : EffectInstance{};
        if (!values) instance.error = std::format("its entry in the scene: {}.", values.error());
        instance.file = std::move(*file);
        if (const Json& label = member(effect, "name"); label.is_string()) instance.name = label.get<std::string>();
        out.push_back(std::move(instance));
    }
    return out;
}

Read<Conditions> conditions(const Json& value)
{
    if (!value.is_array()) return fail("is not a list");
    if (value.size() > kMaxPassValues) return fail(std::format("lists {}, more than {}", value.size(), kMaxPassValues));
    Conditions out;
    for (const Json& condition : value) {
        auto combos = readCombos(condition);
        if (!combos) return fail("lists one that " + combos.error());
        std::map<std::string, std::int64_t> upper;
        addCombos(upper, *combos);
        out.push_back(std::move(upper));
    }
    return out;
}

Read<std::vector<EffectBind>> effectBinds(const Json& binds)
{
    if (!binds.is_array()) return fail("is not a list");
    if (binds.size() > kMaxPassTextures) return fail(std::format("lists {}, more than {}", binds.size(), kMaxPassTextures));
    std::vector<EffectBind> out;
    for (const Json& bind : binds) {
        if (!bind.is_object()) return fail("lists one that is not an object");
        EffectBind read;
        if (auto why = readMember(bind, "name", read.name, name)) return fail(std::move(*why));
        const auto slot = whole(member(bind, "index"));
        if (read.name.empty() || !slot || *slot < 0 || *slot >= std::int64_t(kMaxPassTextures)) {
            return fail(std::format("lists one without a name and a slot from 0 to {}", kMaxPassTextures - 1));
        }
        read.slot = std::uint32_t(*slot);
        if (auto why = readMember(bind, "conditions", read.conditions, conditions)) return fail(std::move(*why));
        out.push_back(std::move(read));
    }
    return out;
}

Read<EffectPass> effectPass(const Json& pass)
{
    if (!pass.is_object()) return fail("is not an object");
    EffectPass out;
    if (auto why = readMember(pass, "target", out.target, name)) return fail(std::move(*why));
    if (auto why = readMember(pass, "conditions", out.conditions, conditions)) return fail(std::move(*why));
    if (const Json& command = member(pass, "command"); !command.is_null()) {
        if (command == "copy") {
            out.kind = EffectPass::Kind::Copy;
        } else if (command == "swap") {
            out.kind = EffectPass::Kind::Swap;
        } else {
            return fail("is a command other than copy or swap");
        }
        if (auto why = readMember(pass, "source", out.source, name)) return fail(std::move(*why));
        if (out.source.empty() || out.target.empty()) return fail("is a command without a source and a target");
        return out;
    }
    if (auto why = readMember(pass, "material", out.material, name)) return fail(std::move(*why));
    if (out.material.empty()) return fail("names no material");
    if (auto why = readMember(pass, "bind", out.binds, effectBinds)) return fail(std::move(*why));
    if (auto why = readMember(pass, "compose", out.compose, flag)) return fail(std::move(*why));
    return out;
}

Read<EffectTarget> effectTarget(const Json& fbo)
{
    if (!fbo.is_object()) return fail("is not an object");
    EffectTarget out;
    if (auto why = readMember(fbo, "name", out.name, name)) return fail(std::move(*why));
    if (out.name.empty()) return fail("has no name");
    const auto scale = [](const Json& value) -> Read<std::int64_t> {
        const auto read = whole(value);
        if (!read || *read < 1 || *read > kMaxTargetScale) {
            return fail(std::format("is not a whole number from 1 to {}", kMaxTargetScale));
        }
        return *read;
    };
    if (auto why = readMember(fbo, "scale", out.scale, scale)) return fail(std::move(*why));
    // Every target is held as four 8-bit channels, whatever it asks for.
    if (const Json& format = member(fbo, "format"); !format.is_null() && !format.is_string()) return fail("format is not text");
    if (auto why = readMember(fbo, "unique", out.kept, flag)) return fail(std::move(*why));
    if (auto why = readMember(fbo, "conditions", out.conditions, conditions)) return fail(std::move(*why));
    return out;
}

Read<std::vector<std::string>> soundFiles(const Json& sounds)
{
    if (!sounds.is_array()) return fail("is not a list");
    if (sounds.size() > kMaxSoundFiles) return fail(std::format("lists {} files, more than {}", sounds.size(), kMaxSoundFiles));
    std::vector<std::string> out;
    for (const Json& file : sounds) {
        auto read = name(file);
        if (!read) return fail("lists a file that " + read.error());
        out.push_back(std::move(*read));
    }
    return out;
}

// The fields an image layer and a text layer share.
std::optional<std::string> readLook(const Json& object, ImageObject& into)
{
    for (const auto& [key, field] : {std::pair{"alpha", &into.alpha}, std::pair{"brightness", &into.brightness}}) {
        if (auto why = readMember(object, key, *field, numberField)) return why;
    }
    if (auto why = readMember(object, "color", into.color, vec3Field)) return why;
    if (auto why = readMember(object, "colorBlendMode", into.blendMode, blendMode)) return why;
    return readMember(object, "effects", into.effects, effectInstances);
}

// The fields of an image layer besides its model.
Read<ImageObject> imageFields(const Json& object)
{
    ImageObject image;
    if (auto why = readLook(object, image)) return fail(std::move(*why));
    if (const Json& size = member(object, "size"); !size.is_null()) {
        auto read = vec2Field(size);
        if (!read) return fail("size " + read.error());
        image.size = std::move(*read);
    }
    if (auto why = readMember(object, "copybackground", image.copyBackground, flag)) return fail(std::move(*why));
    if (auto why = readMember(object, "alignment", image.alignment, alignment)) return fail(std::move(*why));
    if (auto why = readMember(object, "perspective", image.perspective, flag)) return fail(std::move(*why));
    if (const Json& instance = member(object, "instance"); !instance.is_null()) {
        if (!instance.is_object()) return fail("instance is not an object");
        Instance out;
        if (auto why = readMember(instance, "combos", out.combos, readCombos)) return fail("instance " + *why);
        if (auto why = readMember(instance, "textures", out.textures, readTextures)) return fail("instance " + *why);
        if (auto why = readMember(instance, "usertextures", out.userTextures, readUserTextures)) return fail("instance " + *why);
        image.instance = std::move(out);
    }
    image.animationLayers = animationLayers(member(object, "animationlayers"));
    return image;
}

// The fields of a text layer, or why one does not read.
Read<TextObject> textFields(const Json& object)
{
    TextObject out;
    // One number, or one for across and one for up and down.
    const auto padding = [](const Json& value) {
        bool both = false;
        auto field = readField<Vec2>(
            value,
            [&both](const Json& plain) {
                const auto one = number(plain);
                both = one.has_value();
                const auto read = one ? Vec2{*one, *one} : numbers<2>(plain).value_or(Vec2{-1, -1});
                return read[0] >= 0 && read[1] >= 0 ? std::optional(read) : std::nullopt;
            },
            "one or two numbers from 0 up");
        if (!field || !both) return field;
        // Written as one number, the keyframes of its one channel are for both sides too.
        const auto spread = [](Source& source) {
            auto* animation = std::get_if<Animation>(&source);
            if (auto* bound = std::get_if<BoundAndAnimated>(&source)) animation = &bound->animation;
            if (animation != nullptr && animation->channels.size() == 1) animation->channels.resize(2, animation->channels.front());
        };
        spread(field->source);
        for (FieldLayer& layer : field->within) spread(layer.source);
        return field;
    };
    // Text `takes` accepts.
    const auto textField = [](auto takes, std::string type) {
        return [takes, type = std::move(type)](const Json& value) {
            return readField<std::string>(
                value,
                [&takes](const Json& plain) {
                    const bool good = plain.is_string() && takes(std::string_view(plain.get_ref<const std::string&>()));
                    return good ? std::optional(plain.get<std::string>()) : std::nullopt;
                },
                type, false);
        };
    };
    const auto words = textField([](std::string_view text) { return text.size() <= kMaxTextBytes; },
                                 std::format("text of at most {} bytes", kMaxTextBytes));
    const auto font = textField(usableName, std::format("a name of 1 to {} bytes", kMaxPackageNameBytes));
    const auto horizontal = textField([](std::string_view word) { return TextObject::horizontalEdge(word).has_value(); },
                                      "one of left, center or right");
    const auto vertical = textField([](std::string_view word) { return TextObject::verticalEdge(word).has_value(); },
                                    "one of top, center or bottom");
    if (auto why = readMember(object, "text", out.words, words)) return fail(std::move(*why));
    if (auto why = readMember(object, "font", out.font, font)) return fail(std::move(*why));
    if (auto why = readMember(object, "horizontalalign", out.horizontal, horizontal)) return fail(std::move(*why));
    if (auto why = readMember(object, "verticalalign", out.vertical, vertical)) return fail(std::move(*why));
    if (auto why = readMember(object, "padding", out.padding, padding)) return fail(std::move(*why));
    for (const auto& [key, into] : {std::pair{"pointsize", &out.pointSize}, std::pair{"maxwidth", &out.maxWidth},
                                    std::pair{"maxrows", &out.maxRows}, std::pair{"backgroundbrightness", &out.backgroundBrightness}}) {
        if (auto why = readMember(object, key, *into, numberField)) return fail(std::move(*why));
    }
    for (const auto& [key, into] : {std::pair{"limitwidth", &out.limitWidth}, std::pair{"limitrows", &out.limitRows},
                                    std::pair{"limituseellipsis", &out.ellipsis}, std::pair{"opaquebackground", &out.opaqueBackground}}) {
        if (auto why = readMember(object, key, *into, boolField)) return fail(std::move(*why));
    }
    if (auto why = readMember(object, "backgroundcolor", out.backgroundColor, vec3Field)) return fail(std::move(*why));
    if (auto why = readLook(object, out.look)) return fail(std::move(*why));
    return out;
}

// The keys that decide an object's kind: at most one is there and not null. With none it is a path where it has an object under "path", else a
// group, unless it carries a member not in kGroupMembers.
constexpr const char* kContentKeys[] = {"image", "particle", "text", "sound", "model"};
// What the user's real groups carry: the members objectFields() reads, and three it does not.
constexpr std::string_view kGroupMembers[] = {
    "id", "name", "parent", "origin", "scale", "angles", "visible", "parallaxDepth", "attachment",
    "disablepropagation", "locktransforms", "solid",
};

// An object's fields, its content apart.
Read<SceneObject> objectFields(const Json& object)
{
    SceneObject out;
    if (const Json& label = member(object, "name"); !label.is_null()) {
        if (!label.is_string()) return fail("name is not text");
        out.name = label.get<std::string>();
    }
    if (const Json& parent = member(object, "parent"); !parent.is_null()) {
        const auto read = whole(parent);
        if (!read) return fail("parent is not a whole-number id");
        out.parent = *read;
    }
    for (const auto& [key, into] : {std::pair{"origin", &out.origin}, std::pair{"scale", &out.scale},
                                    std::pair{"angles", &out.angles}}) {
        if (auto why = readMember(object, key, *into, vec3Field)) return fail(std::move(*why));
    }
    if (auto why = readMember(object, "visible", out.visible, boolField)) return fail(std::move(*why));
    if (auto why = readMember(object, "parallaxDepth", out.parallaxDepth, vec2Field)) return fail(std::move(*why));
    out.solid = member(object, "solid") != false;
    if (auto why = readMember(object, "attachment", out.attachment, nameOrNone)) return fail(std::move(*why));
    return out;
}

// Whether `test` holds for the script of the field, or of one written inside it.
template <class T, class Test> bool anyScript(const Field<T>& field, const Test& test)
{
    return test(field.script) || std::ranges::any_of(field.within, [&](const FieldLayer& layer) { return test(layer.script); });
}

bool nonEmpty(std::string_view script) { return !script.empty(); }

// Whether something -- a setting, an animation, a script -- could give it another value than the one written.
template <class T> bool varies(const Field<T>& field)
{
    return !std::holds_alternative<Fixed>(field.source) || !field.within.empty() || !field.script.empty();
}

bool plainlyOff(const Field<bool>& field) { return !field.value && !varies(field); }

// Its number is there for the editor.
constexpr std::string_view kPointMembers[] = {"id", "mode", "position", "incoming", "outgoing"};

// Of the object that is one. A point of mode 0 is a corner, one of mode 1 has a handle either way, as the stock paths have them.
PathObject pathFields(const Json& object)
{
    PathObject out;
    const Json& path = member(object, "path");
    const auto leaveOut = [&out](std::string part) { return we::leaveOut(out.leftOut, std::move(part)); };
    // Lists what `of` says besides.
    const auto unread = [&](const Json& of, std::string_view whose, const auto& known) {
        for (const auto& [key, value] : of.items()) {
            if (known(key) || !saysSomething(value)) continue;
            if (!leaveOut(std::format("{} {}", whose, sanitizeForLog(key, 64, LogFraming::Bare)))) break;
        }
    };
    const Json& points = member(path, "points");
    if (!points.is_array()) leaveOut("a path's points");
    for (std::size_t i = 0; points.is_array() && i < points.size(); ++i) {
        if (out.points.size() == kMaxPathPoints) {
            leaveOut(std::format("more than {} points of a path", kMaxPathPoints));
            break;
        }
        PathPoint point;
        bool read = points[i].is_object() && !member(points[i], "position").is_null();
        for (const auto& [key, into] : {std::pair{"position", &point.position}, std::pair{"incoming", &point.incoming}, std::pair{"outgoing", &point.outgoing}}) {
            Field<Vec3> field;
            read = read && !readMember(points[i], key, field, vec3Field);
            if (varies(field)) leaveOut(std::format("a path's changing {}", key));
            for (std::size_t axis = 0; axis < 3; ++axis) (*into)[axis] = std::clamp(field.value[axis], -kMostPathReach, kMostPathReach);
        }
        if (!read) {
            leaveOut("a path's points");
            continue;
        }
        const Json& written = member(points[i], "mode");
        const std::optional<std::int64_t> mode = written.is_null() ? 1 : whole(written);
        if (mode == 0) point.incoming = point.outgoing = {};
        else if (!mode) leaveOut("the mode of a path's points");
        else if (mode != 1) leaveOut(std::format("a path's points of mode {}", *mode));
        out.points.push_back(point);
        unread(points[i], "a path's points'", [](const std::string& key) { return std::ranges::contains(kPointMembers, std::string_view(key)); });
    }
    Field<bool> closed;
    if (readMember(path, "closed", closed, boolField)) leaveOut("a path's closed");
    if (varies(closed)) leaveOut("a path's changing closed");
    out.closed = closed.value;
    unread(path, "a path's", [](const std::string& key) { return key == "points" || key == "closed"; });
    // Its "pathquality" says how finely Wallpaper Engine divides it; PathLine always does so finely.
    unread(object, "a path layer's", [](const std::string& key) {
        return key == "path" || key == "pathquality" || std::ranges::contains(kGroupMembers, std::string_view(key));
    });
    return out;
}

// ParticleObject::connected and `connectedUnread`, by what the file calls each. Of several of one kind the lowest "index" counts. An id alone, as other
// layers write them, connects nothing.
void connect(ParticleObject& layer, const Json& dependencies)
{
    static constexpr std::string_view kNames[] = {"path", "emitterimage", "collisionmodel"};
    static_assert(std::size(kNames) == kParticleLoans);
    std::array<std::int64_t, kParticleLoans> first{};
    // What may be of any kind.
    std::vector<std::string> unread;
    if (!dependencies.is_array() && !dependencies.is_null()) leaveOut(unread, "its dependencies are not a list");
    for (std::size_t i = 0; dependencies.is_array() && i < dependencies.size(); ++i) {
        const Json& each = dependencies[i];
        if (whole(each)) continue;
        const auto id = each.is_object() ? whole(member(each, "id")) : std::nullopt;
        const Json& type = each.is_object() ? member(each, "type") : each;
        constexpr const char* kLacking = "a dependency without a whole-number id and a type";
        if (!type.is_string()) {
            leaveOut(unread, kLacking);
            continue;
        }
        const std::string& named = type.get_ref<const std::string&>();
        const std::size_t loan = std::size_t(std::ranges::find(kNames, std::string_view(named)) - std::begin(kNames));
        if (loan == kParticleLoans) {
            leaveOut(unread, id ? "a dependency of type " + sanitizeForLog(named, 64, LogFraming::Bare) : kLacking);
            continue;
        }
        if (!id) {
            leaveOut(layer.connectedUnread[loan], kLacking);
            continue;
        }
        const Json& written = member(each, "index");
        if (!written.is_null() && !whole(written)) leaveOut(layer.connectedUnread[loan], "a dependency's index");
        const std::int64_t index = whole(written).value_or(0);
        if (layer.connected[loan] && index >= first[loan]) continue;
        layer.connected[loan] = *id;
        first[loan] = index;
    }
    for (std::size_t loan = 0; loan < kParticleLoans; ++loan) {
        for (const std::string& each : unread) {
            if (!layer.connected[loan]) leaveOut(layer.connectedUnread[loan], each);
        }
    }
}

// Whether a pass turns this compile switch on, as the renderer gives its shader them.
bool comboOn(const std::map<std::string, std::int64_t>& written, std::string_view name)
{
    std::map<std::string, std::int64_t> combos;
    addCombos(combos, written);
    const auto on = combos.find(std::string(name));
    return on != combos.end() && on->second != 0;
}

class Reader {
public:
    Reader(const SceneFiles& files, std::string sceneFile) : m_files(files), m_sceneFile(std::move(sceneFile)) {}

    FileRead<Scene> scene()
    {
        auto json = parse(m_sceneFile, kMaxSceneFileBytes, true);
        if (!json) return std::unexpected(std::move(json.error()));
        const auto refuse = [this](std::string_view what) { return sentence(m_sceneFile, what); };

        Scene scene;
        const Json& general = member(*json, "general");
        if (!general.is_object()) return refuse("it has no general settings");
        const Json& projection = member(general, "orthogonalprojection");
        if (!projection.is_object()) return refuse("it has no orthographic canvas, and perspective scenes are not read");
        if (member(projection, "auto") != true) {
            const auto width = whole(member(projection, "width"));
            const auto height = whole(member(projection, "height"));
            constexpr std::int64_t kMaxSide = 1 << 20;
            if (!width || !height || *width < 1 || *height < 1 || *width > kMaxSide || *height > kMaxSide) {
                return refuse(std::format("its canvas's width and height are not whole numbers from 1 to {}", kMaxSide));
            }
            scene.canvas = Scene::Canvas{*width, *height};
        }
        if (auto why = readMember(general, "clearcolor", scene.clearColor, vec3Field)) return refuse(*why);
        if (auto why = readMember(general, "clearenabled", scene.clearEnabled, flag)) return refuse(*why);
        // An unreadable bloom is taken as off rather than guessed into a glow the author may not have
        // made; its reason is the glow's, which a renderer logs. An unreadable hdr is taken as on, so it is
        // listed as not drawn, but its thresholds are not used.
        const std::optional<std::string> unreadableBloom = readMember(general, "bloom", scene.bloom, boolField);
        const bool unreadableHdr = readMember(general, "hdr", scene.hdr, boolField).has_value();
        if (unreadableHdr) scene.hdr = Field<bool>{.value = true};
        for (const char* key : {"bloomstrength", "bloomthreshold", "bloomtint"}) {
            const Json& written = member(general, key);
            if (written.is_null()) continue;
            if (auto value = constantField(written)) scene.bloomValues.emplace(key, std::move(*value));
        }
        for (const auto& [key, into] : {std::pair{"bloomhdrthreshold", &scene.bloomHdrThreshold},
                                        std::pair{"bloomhdrfeather", &scene.bloomHdrFeather}}) {
            const Json& written = member(general, key);
            if (unreadableHdr || written.is_null()) continue;
            if (auto value = numberField(written)) *into = std::move(*value);
        }
        if (const Json& written = member(general, "cameraparallax"); !written.is_null()) {
            if (auto value = boolField(written)) scene.parallax.on = std::move(*value);
        }
        for (const auto& [key, into] : {std::pair{"cameraparallaxamount", &scene.parallax.amount},
                                        std::pair{"cameraparallaxdelay", &scene.parallax.delay},
                                        std::pair{"cameraparallaxmouseinfluence", &scene.parallax.mouseInfluence}}) {
            const Json& written = member(general, key);
            if (written.is_null()) continue;
            if (auto value = numberField(written)) *into = std::move(*value);
        }
        if (const Json& written = member(general, "perspectiveoverridefov"); !written.is_null()) {
            if (auto fov = numberField(written)) {
                // 0 or less is no angle, and overrides nothing.
                fov->value = fov->value > 0 ? std::clamp(fov->value, 1.0, 170.0) : scene.perspectiveFov.value;
                scene.perspectiveFov = std::move(*fov);
            }
        }
        if (const Json& camera = member(*json, "camera"); !camera.is_null()) {
            if (!camera.is_object()) return refuse("its camera is not an object");
            for (const auto& [key, into] : {std::pair{"center", &scene.camera.center},
                                            std::pair{"eye", &scene.camera.eye}, std::pair{"up", &scene.camera.up}}) {
                if (auto why = readMember(camera, key, *into, vec3)) return refuse("camera " + *why);
            }
        }

        const Json& objects = member(*json, "objects");
        if (!objects.is_array()) return refuse("it has no list of objects");
        if (objects.size() > kMaxSceneObjects) {
            return refuse(std::format("it has {} objects, more than {}", objects.size(), kMaxSceneObjects));
        }
        scene.objects.reserve(objects.size());
        for (const Json& object : objects) {
            auto read = this->object(object, scene);
            if (!read) return std::unexpected(std::move(read.error()));
            scene.objects.push_back(std::move(*read));
        }
        // Into scene.objects, which takes no more.
        std::unordered_map<std::int64_t, const SceneObject*> byId;
        if (auto why = parentsProblem(scene.objects, byId)) return refuse(*why);
        // After every file a layer needs, so the budget an effect spends is never one a layer needed.
        for (const SceneObject& object : scene.objects) {
            const ImageObject* look = lookOf(object);
            if (look == nullptr) continue;
            for (const EffectInstance& instance : look->effects) effect(instance.file, scene);
        }
        if (unreadableBloom) {
            scene.glowPasses = std::unexpected(std::format("general.{}, so it is taken as off", *unreadableBloom));
        } else if (!plainlyOff(scene.bloom)) {
            scene.glowPasses = glowPasses();
        }
        // Next, so a mesh is read with what the files drawn from leave of the budget.
        for (const auto& [file, model] : scene.models) {
            if (model.puppet.empty() || !bendable(model) || scene.puppets.contains(model.puppet)) continue;
            auto read = m_files.read(model.puppet, kMaxPuppetBytes);
            if (!read) {
                scene.puppets.emplace(model.puppet, std::unexpected(std::move(read.error().reason)));
                continue;
            }
            if (auto why = count(model.puppet, read->bytes.size())) {
                scene.puppets.emplace(model.puppet, std::unexpected(std::move(why->text)));
                continue;
            }
            auto puppet = readPuppet(read->bytes);
            if (!puppet) {
                scene.puppets.emplace(model.puppet, std::unexpected(std::format("{}: {}.", shown(model.puppet), puppet.error())));
            } else {
                scene.puppets.emplace(model.puppet, std::make_shared<const Puppet>(std::move(*puppet)));
            }
        }
        // Last, so particles take nothing another part of the scene needed.
        for (const SceneObject& object : scene.objects) {
            if (const auto* layer = std::get_if<ParticleObject>(&object.content)) particles(layer->file, scene);
        }
        return scene;
    }

private:
    // `file`, out of what is left of kMaxSceneReadBytes.
    FileRead<SceneFiles::File> counted(const std::string& file, std::size_t limit)
    {
        auto read = m_files.read(file, limit);
        if (!read) return std::unexpected(Sentence{std::move(read.error().reason)});
        if (auto why = count(file, read->bytes.size())) return std::unexpected(std::move(*why));
        return std::move(*read);
    }

    std::optional<Sentence> count(const std::string& file, std::size_t bytes)
    {
        // A file refused costs nothing, so a smaller one after it may still fit.
        if (bytes > kMaxSceneReadBytes - m_read) {
            return sentence(file, std::format("with it the scene's files come to more than {} MiB", kMaxSceneReadBytes >> 20)).error();
        }
        m_read += bytes;
        return std::nullopt;
    }

    // `file` parsed; `fromPackage` refuses one found only in the assets.
    FileRead<Json> parse(const std::string& file, std::size_t limit, bool fromPackage = false)
    {
        auto read = counted(file, limit);
        if (!read) return std::unexpected(std::move(read.error()));
        if (fromPackage && read->origin != SceneFiles::Origin::Package) return sentence(file, "it is not in the package");
        // Wallpaper Engine's own files carry comments; packages were never seen to.
        const JsonComments comments =
            read->origin == SceneFiles::Origin::Assets ? JsonComments::Allowed : JsonComments::Refused;
        auto json = parseJsonDocument(read->bytes, shown(file), comments);
        if (!json) return std::unexpected(Sentence{std::move(json.error())});
        if (!json->is_object()) return sentence(file, "it is not a JSON object");
        return std::move(*json);
    }

    FileRead<SceneObject> object(const Json& object, Scene& scene)
    {
        const std::size_t position = scene.objects.size();
        if (!object.is_object()) return sentence(m_sceneFile, std::format("object {} in the list is not an object", position));
        const auto id = whole(member(object, "id"));
        if (!id) return sentence(m_sceneFile, std::format("object {} in the list has no whole-number id", position));
        const auto refuse = [&](std::string_view what) { return sentence(m_sceneFile, std::format("object {}: {}", *id, what)); };

        auto out = objectFields(object);
        if (!out) return refuse(out.error());
        out->id = *id;
        const char* kind = nullptr;
        for (const char* key : kContentKeys) {
            if (member(object, key).is_null()) continue;
            if (kind != nullptr) return refuse(std::format("it is both {} and {}", kind, key));
            kind = key;
        }
        const bool path = member(object, "path").is_object();
        out->pathLeftOut = path && kind != nullptr;
        const std::string_view key = kind != nullptr ? kind : "";
        if (path && kind == nullptr) {
            out->content = pathFields(object);
        } else if (key.empty()) {
            out->content = GroupObject{};
            for (const auto& [written, value] : object.items()) {
                if (!value.is_null() && !std::ranges::contains(kGroupMembers, std::string_view(written))) {
                    out->content = UnknownObject{sanitizeForLog(written, 256, LogFraming::Bare)};
                    break;
                }
            }
        } else if (key == "sound") {
            SoundObject sound;
            if (auto why = readMember(object, "sound", sound.files, soundFiles)) return refuse(*why);
            sound.startSilent = member(object, "startsilent") == true;
            out->content = std::move(sound);
        } else if (key == "text") {
            auto text = textFields(object);
            if (!text) text = TextObject{.error = std::format("object {}: {}", *id, text.error())};
            out->content = std::move(*text);
        } else {
            std::string file;
            if (auto why = readMember(object, kind, file, name)) return refuse(*why);
            if (key == "particle") {
                ParticleObject layer{.file = std::move(file)};
                layer.overrides = readableConstants(member(object, "instanceoverride"), layer.unread);
                connect(layer, member(object, "dependencies"));
                out->content = std::move(layer);
            } else if (key == "model") {
                out->content = MeshObject{std::move(file)};
            } else {
                auto image = imageFields(object);
                if (!image) return refuse(image.error());
                if (auto missing = model(file, scene)) return std::unexpected(std::move(*missing));
                image->model = std::move(file);
                out->content = std::move(*image);
            }
        }
        return std::move(*out);
    }

    // Reads `file`, and the material it names, into the scene unless already there.
    std::optional<Sentence> model(const std::string& file, Scene& scene)
    {
        if (scene.models.contains(file)) return std::nullopt;
        auto json = parse(file, kMaxScenePartBytes);
        if (!json) return std::move(json.error());
        const auto refuse = [&file](std::string_view what) { return sentence(file, what).error(); };

        Model out;
        if (auto why = readMember(*json, "material", out.material, name)) return refuse(*why);
        if (out.material.empty()) return refuse("it names no material");
        for (const auto& [key, into] :
             {std::pair{"autosize", &out.autosize}, std::pair{"nopadding", &out.noPadding},
              std::pair{"passthrough", &out.passthrough}, std::pair{"fullscreen", &out.fullscreen},
              std::pair{"projectlayer", &out.projectLayer}, std::pair{"solidlayer", &out.solidLayer}}) {
            if (auto why = readMember(*json, key, *into, flag)) return refuse(*why);
        }
        if (auto why = readMember(*json, "cropoffset", out.cropOffset, vec2)) return refuse(*why);
        const Json& width = member(*json, "width");
        const Json& height = member(*json, "height");
        if (!width.is_null() || !height.is_null()) {
            const auto w = number(width);
            const auto h = number(height);
            if (!w || !h || *w <= 0 || *h <= 0) return refuse("its width and height are not both positive numbers");
            out.size = Vec2{*w, *h};
        }
        if (auto why = readMember(*json, "puppet", out.puppet, name)) return refuse(*why);
        if (auto missing = material(out.material, scene)) return missing;
        scene.models.emplace(file, std::move(out));
        return std::nullopt;
    }

    std::optional<Sentence> material(const std::string& file, Scene& scene)
    {
        if (scene.materials.contains(file)) return std::nullopt;
        auto read = readMaterial(file);
        if (!read) return std::move(read.error());
        scene.materials.emplace(file, std::move(*read));
        return std::nullopt;
    }

    FileRead<Material> readMaterial(const std::string& file)
    {
        auto json = parse(file, kMaxScenePartBytes);
        if (!json) return std::unexpected(std::move(json.error()));
        const Json& passes = member(*json, "passes");
        if (!passes.is_array() || passes.empty()) return sentence(file, "it has no list of passes");
        if (passes.size() > kMaxMaterialPasses) {
            return sentence(file, std::format("it has {} passes, more than {}", passes.size(), kMaxMaterialPasses));
        }
        Material out;
        for (const Json& pass : passes) {
            auto read = readPass(pass);
            if (!read) return sentence(file, std::format("pass {}: {}", out.passes.size(), read.error()));
            out.passes.push_back(std::move(*read));
        }
        return out;
    }

    std::expected<std::vector<MaterialPass>, std::string> glowPasses()
    {
        std::vector<MaterialPass> out;
        for (const std::string_view name : kGlowMaterials) {
            const std::string file(name);
            auto read = readMaterial(file);
            if (!read) return std::unexpected(std::move(read.error().text));
            if (read->passes.size() != 1) {
                return std::unexpected(sentence(file, std::format("it has {} passes, where the glow draws one", read->passes.size())).error().text);
            }
            out.push_back(std::move(read->passes.front()));
        }
        return out;
    }

    // Reads `file` and the materials its passes name into the scene unless already there; one that does
    // not read is kept as its reason.
    void effect(const std::string& file, Scene& scene)
    {
        if (scene.effects.contains(file)) return;
        scene.effects.emplace(file, readEffect(file, scene));
    }

    std::expected<Effect, std::string> readEffect(const std::string& file, Scene& scene)
    {
        auto json = parse(file, kMaxScenePartBytes);
        if (!json) return std::unexpected(std::move(json.error().text));
        const auto refuse = [&file](std::string_view what) { return std::unexpected(sentence(file, what).error().text); };
        Effect out;
        const Json& passes = member(*json, "passes");
        if (!passes.is_array() || passes.empty()) return refuse("it has no list of passes");
        if (passes.size() > kMaxEffectPasses) {
            return refuse(std::format("it has {} passes, more than {}", passes.size(), kMaxEffectPasses));
        }
        for (const Json& pass : passes) {
            auto read = effectPass(pass);
            if (!read) return refuse(std::format("pass {}: {}", out.passes.size(), read.error()));
            out.passes.push_back(std::move(*read));
        }
        if (const Json& fbos = member(*json, "fbos"); !fbos.is_null()) {
            if (!fbos.is_array()) return refuse("its fbos are not a list");
            if (fbos.size() > kMaxEffectTargets) return refuse(std::format("it has {} fbos, more than {}", fbos.size(), kMaxEffectTargets));
            for (const Json& fbo : fbos) {
                auto read = effectTarget(fbo);
                if (!read) return refuse(std::format("fbo {}: {}", out.targets.size(), read.error()));
                if (std::ranges::contains(out.targets, read->name, &EffectTarget::name)) {
                    return refuse(std::format("it has two fbos named {}", shown(read->name)));
                }
                out.targets.push_back(std::move(*read));
            }
        }
        for (const EffectPass& pass : out.passes) {
            if (pass.kind != EffectPass::Kind::Draw) continue;
            if (auto missing = material(pass.material, scene)) return std::unexpected(std::move(missing->text));
        }
        return out;
    }

    // Reads `file`, its material and its children into the scene unless already there; one that does not read is kept as its reason.
    void particles(const std::string& file, Scene& scene)
    {
        std::vector<std::string> pending{file};
        while (!pending.empty()) {
            const std::string next = std::move(pending.back());
            pending.pop_back();
            if (scene.particles.contains(next)) continue;
            auto system = readParticles(next, scene);
            if (system) {
                for (const ParticleChild& child : (*system)->children) pending.push_back(child.file);
            }
            scene.particles.emplace(next, std::move(system));
        }
    }

    std::expected<std::shared_ptr<const ParticleSystem>, std::string> readParticles(const std::string& file, Scene& scene)
    {
        const auto json = parse(file, kMaxScenePartBytes);
        if (!json) return std::unexpected(json.error().text);
        ParticleSystem out = readParticleSystem(*json);
        if (out.shown()) out.hidden = hiddenByMaterial(out, scene);
        return std::make_shared<const ParticleSystem>(std::move(out));
    }

    // Reads the material of a particle system; why the system is not drawn with it, empty when it is, or when its author has
    // no pass of it write colour.
    std::string hiddenByMaterial(ParticleSystem& system, Scene& scene)
    {
        if (system.material.empty()) return "it names no material";
        if (auto missing = material(system.material, scene)) return std::move(missing->text);
        if (std::ranges::none_of(scene.materials.at(system.material).passes, &MaterialPass::colorWrite)) system.unseen = true;
        return "";
    }

    // Every parent is another object of the scene, and following parents never comes back round. Fills `byId`.
    static std::optional<std::string> parentsProblem(const std::vector<SceneObject>& objects,
                                                     std::unordered_map<std::int64_t, const SceneObject*>& byId)
    {
        for (const SceneObject& object : objects) {
            if (!byId.emplace(object.id, &object).second) return std::format("two objects have id {}", object.id);
        }
        for (const SceneObject& object : objects) {
            const SceneObject* at = &object;
            for (std::size_t steps = 0; at->parent; ++steps) {
                const auto parent = byId.find(*at->parent);
                if (parent == byId.end()) return std::format("object {}'s parent {} is not in the scene", at->id, *at->parent);
                // After as many steps as there are objects, the walk is inside the loop.
                if (steps == objects.size()) return std::format("object {} is among parents that form a loop", at->id);
                at = parent->second;
            }
        }
        return std::nullopt;
    }

    const SceneFiles& m_files;
    const std::string m_sceneFile;
    std::size_t m_read = 0;
};

} // namespace

std::string_view alignmentName(Alignment alignment) { return kAlignmentNames[std::size_t(alignment)]; }

std::string_view kindName(const SceneObject& object)
{
    static constexpr std::string_view kNames[] = {"image", "particle", "text", "sound", "model", "group", "unknown", "path"};
    static_assert(std::size(kNames) == std::variant_size_v<decltype(SceneObject::content)>);
    return kNames[object.content.index()];
}

bool TextObject::writtenByScript() const
{
    return anyScript(words, nonEmpty);
}

std::optional<TextObject::Edge> TextObject::horizontalEdge(std::string_view word)
{
    if (word == "left") return Edge::Start;
    if (word == "center") return Edge::Center;
    if (word == "right") return Edge::End;
    return std::nullopt;
}

std::optional<TextObject::Edge> TextObject::verticalEdge(std::string_view word)
{
    if (word == "top") return Edge::Start;
    if (word == "center") return Edge::Center;
    if (word == "bottom") return Edge::End;
    return std::nullopt;
}

const ImageObject* lookOf(const SceneObject& object)
{
    if (const auto* image = std::get_if<ImageObject>(&object.content)) return image;
    const auto* text = std::get_if<TextObject>(&object.content);
    return text != nullptr && text->error.empty() ? &text->look : nullptr;
}

std::expected<std::shared_ptr<const Puppet>, std::string> puppetOf(const Scene& scene, const Model& model)
{
    if (model.puppet.empty()) return nullptr;
    if (!bendable(model)) {
        return std::unexpected(std::format("{}: its layer covers the whole scene or passes on what is behind it, which WallpaperX does not "
                                           "bend on a puppet.", shown(model.puppet)));
    }
    const auto read = scene.puppets.find(model.puppet);
    if (read == scene.puppets.end()) return std::unexpected(std::format("{}: it was not read.", shown(model.puppet)));
    return read->second;
}

ObjectsById objectsById(const Scene& scene)
{
    ObjectsById out;
    out.reserve(scene.objects.size());
    for (const SceneObject& object : scene.objects) out.emplace(object.id, &object);
    return out;
}

std::optional<std::string> hiddenByPuppet(const Scene& scene, const SceneObject& object)
{
    return hiddenByPuppet(scene, object, objectsById(scene));
}

std::optional<std::string> hiddenByPuppet(const Scene& scene, const SceneObject& object, const ObjectsById& byId)
{
    const auto modelOf = [&scene](const SceneObject& of) -> const Model* {
        const auto* image = std::get_if<ImageObject>(&of.content);
        const auto model = image != nullptr ? scene.models.find(image->model) : scene.models.end();
        return model != scene.models.end() ? &model->second : nullptr;
    };
    if (const Model* own = modelOf(object)) {
        if (auto drawnOn = puppetOf(scene, *own); !drawnOn) return std::move(drawnOn.error());
    }
    // The reader refuses loops.
    for (const SceneObject* at = &object; at->parent;) {
        const auto parent = byId.find(*at->parent);
        if (parent == byId.end()) break;
        const Model* model = modelOf(*parent->second);
        if (!at->attachment.empty() && model != nullptr && !model->puppet.empty() && !puppetOf(scene, *model)) {
            return std::format("{} (attachment {})", model->puppet, at->attachment);
        }
        at = parent->second;
    }
    return std::nullopt;
}

std::expected<const SceneObject*, std::string> lenderOf(const Scene& scene, const ParticleObject& layer, ParticleLoan loan, const ObjectsById& byId)
{
    const std::optional<std::int64_t>& id = layer.connected[std::size_t(loan)];
    if (!id) {
        std::string unread;
        for (const std::string& each : layer.connectedUnread[std::size_t(loan)]) unread += (unread.empty() ? "" : ", ") + each;
        if (unread.empty()) return nullptr;
        return std::unexpected(std::move(unread));
    }
    const auto found = byId.find(*id);
    if (found == byId.end()) return std::unexpected("its connected layer is not in the scene");
    const SceneObject& object = *found->second;
    const std::unexpected other(std::format("its connected layer is of kind {}", kindName(object)));
    const auto* image = std::get_if<ImageObject>(&object.content);
    const auto model = image != nullptr ? scene.models.find(image->model) : scene.models.end();
    switch (loan) {
    case ParticleLoan::Path:
        if (const auto* path = std::get_if<PathObject>(&object.content); path == nullptr) return other;
        else if (path->points.empty()) return std::unexpected("its connected path has no points that are read");
        return &object;
    case ParticleLoan::Picture:
        if (const auto* text = std::get_if<TextObject>(&object.content)) {
            if (!text->error.empty()) return std::unexpected("its connected text is not read");
            return &object;
        }
        if (model != scene.models.end() && !bendable(model->second)) {
            return std::unexpected("its connected layer covers the whole scene or passes on what is behind it");
        }
        break;
    case ParticleLoan::Bones: break;
    }
    if (model == scene.models.end()) return other;
    const auto puppet = puppetOf(scene, model->second);
    // Why, that layer's own entry says.
    if (!puppet) return std::unexpected("its connected layer's puppet is not drawn");
    if (loan == ParticleLoan::Bones && (*puppet == nullptr || (*puppet)->bones.empty())) return std::unexpected("its connected layer has no bones");
    return &object;
}

double hdrGlowThreshold(double threshold, double feather)
{
    if (!(feather > 0)) return threshold;
    const double knee = std::clamp(1 - threshold + feather, 0.0, 2 * feather);
    return std::min(threshold, 1 - knee * knee / (4 * feather));
}

std::expected<Scene, std::string> readScene(const SceneFiles& files, std::string_view sceneFile)
{
    auto scene = Reader(files, std::string(sceneFile)).scene();
    if (!scene) return std::unexpected(std::move(scene.error().text));
    return std::move(*scene);
}

std::string_view kindName(NotDrawn::Kind kind)
{
    switch (kind) {
    case NotDrawn::Kind::Particles:
        return "particles";
    case NotDrawn::Kind::ParticleMotion:
        return "particle-motion";
    case NotDrawn::Kind::Text:
        return "text";
    case NotDrawn::Kind::Font:
        return "font";
    case NotDrawn::Kind::Sound:
        return "sound";
    case NotDrawn::Kind::Mesh:
        return "3D model";
    case NotDrawn::Kind::Effect:
        return "effect";
    case NotDrawn::Kind::Script:
        return "script";
    case NotDrawn::Kind::ScriptsStopped:
        return "scripts-stopped";
    case NotDrawn::Kind::Puppet:
        return "puppet";
    case NotDrawn::Kind::Unknown:
        return "unknown";
    case NotDrawn::Kind::Layer:
        return "layer";
    case NotDrawn::Kind::Bloom:
        return "bloom";
    case NotDrawn::Kind::Hdr:
        return "hdr";
    case NotDrawn::Kind::HdrGlow:
        return "hdr-glow";
    case NotDrawn::Kind::Animation:
        return "animation";
    case NotDrawn::Kind::Media:
        return "media";
    case NotDrawn::Kind::SoundReactive:
        return "sound-reactive";
    }
    return {};
}

namespace {

// Names a script uses, as spec_scene_json.md lists them: the hooks the playing music's title, state
// and album art arrive by, and the call that hands it the sound's levels.
constexpr std::string_view kMediaHooks[] = {"mediaPlaybackChanged", "mediaThumbnailChanged", "mediaPropertiesChanged",
                                            "mediaTimelineChanged", "mediaStatusChanged"};
constexpr std::string_view kAudioHook = "registerAudioBuffers";
// The shader switch a layer turns its reaction to sound on with.
constexpr std::string_view kAudioCombo = "AUDIOPROCESSING";
constexpr std::string_view kMediaTexturePrefix = "$media";
constexpr std::string_view kAlbumPictures[] = {"$mediaThumbnail", "$mediaPreviousThumbnail"};

} // namespace

bool callsMedia(std::string_view script)
{
    return std::ranges::any_of(kMediaHooks, [script](std::string_view hook) { return script.contains(hook); });
}

std::optional<std::size_t> albumPictureOf(const UserTexture& texture)
{
    const auto* system = std::get_if<SystemTexture>(&texture);
    if (system == nullptr) return std::nullopt;
    const auto found = std::ranges::find(kAlbumPictures, std::string_view(system->name));
    return found == std::end(kAlbumPictures) ? std::nullopt : std::optional(std::size_t(found - std::begin(kAlbumPictures)));
}

bool callsSound(std::string_view script) { return script.contains(kAudioHook); }

bool TextObject::writtenFromMedia() const { return anyScript(words, callsMedia); }

namespace {

// The places of partlySupported()'s sentence, in its order: what is not drawn yet, then from LeftOut on
// what stays otherwise than its author made it, each a clause of its own.
enum class Part { Effects, Scripts, SoundReactive, Text, Particles, Sound, Puppet, Mesh, Layer, Unknown, LeftOut, Stopped, Fonts };
constexpr std::size_t kParts = std::size_t(Part::Fonts) + 1;
// Fonts the sentence names at most.
constexpr std::size_t kNamedFonts = 3;

// No default: a new kind fails -Werror=switch until the sentence has a place for it.
Part partOf(NotDrawn::Kind kind)
{
    using enum NotDrawn::Kind;
    switch (kind) {
    case Bloom:
    case Hdr:
    case HdrGlow:
    case Effect:
        return Part::Effects;
    case Script:
    case Media:
        return Part::Scripts;
    case SoundReactive:
        return Part::SoundReactive;
    case ScriptsStopped:
        return Part::Stopped;
    case Text:
        return Part::Text;
    case Font:
        return Part::Fonts;
    case Particles:
    case ParticleMotion:
        return Part::Particles;
    case Sound:
        return Part::Sound;
    case Puppet:
        return Part::Puppet;
    case Mesh:
        return Part::Mesh;
    case Layer:
        return Part::Layer;
    case Unknown:
        return Part::Unknown;
    case Animation:
        return Part::LeftOut;
    }
    return Part::Unknown;
}

} // namespace

std::string partlySupported(const std::vector<NotDrawn>& items)
{
    using Kind = NotDrawn::Kind;
    const auto has = [&items](Kind kind) { return std::ranges::contains(items, kind, &NotDrawn::kind); };
    // A script is "other" unless it is one of those that show the music.
    const auto otherScript = [&items] {
        return std::ranges::any_of(items, [&items](const NotDrawn& item) {
            return item.kind == Kind::Script && !std::ranges::any_of(items, [&item](const NotDrawn& media) {
                return media.kind == Kind::Media && media.object == item.object && media.what == item.what;
            });
        });
    };
    const auto fonts = [&items] {
        std::vector<std::string_view> named;
        for (const NotDrawn& item : items) {
            if (item.kind == Kind::Font && !std::ranges::contains(named, std::string_view(item.what))) named.push_back(item.what);
        }
        std::string list;
        for (std::size_t i = 0; i < std::min(named.size(), kNamedFonts); ++i) list += (i == 0 ? "" : ", ") + std::string(named[i]);
        return std::format("some text is shown in another font ({}{})", list, named.size() > kNamedFonts ? " and others" : "");
    };
    // No default: a new place fails -Werror=switch until it has words.
    const auto words = [&](Part part) -> std::string {
        switch (part) {
        case Part::Effects: {
            const bool effects = has(Kind::Effect);
            if (has(Kind::Bloom)) return effects ? "glow and some effects" : "glow";
            if (has(Kind::HdrGlow)) return effects ? "HDR glow and some effects" : "HDR glow";
            if (has(Kind::Hdr)) return effects ? "HDR lighting and some effects" : "HDR lighting";
            return "some effects";
        }
        case Part::Scripts:
            if (!has(Kind::Media)) return "scripted parts";
            return otherScript() ? "the music player and other scripted parts" : "the music player";
        case Part::SoundReactive: return "sound-reactive parts";
        case Part::Text: return "text";
        case Part::Particles:
            if (!has(Kind::ParticleMotion)) return "some particles";
            return has(Kind::Particles) ? "some particles and how others move" : "how some particles move";
        case Part::Sound: return "its own sound";
        case Part::Puppet: return "puppet animation";
        case Part::Mesh: return "3D models";
        case Part::Layer: return "some pictures";
        case Part::Unknown: return "parts of a kind WallpaperX does not know";
        case Part::LeftOut: return "some animations are left out";
        case Part::Stopped: {
            const bool all = std::ranges::any_of(items, [](const NotDrawn& i) { return i.kind == Kind::ScriptsStopped && i.what.empty(); });
            return all ? "its scripts stopped working" : "some of its scripts stopped working";
        }
        case Part::Fonts: return fonts();
        }
        return {};
    };

    std::array<bool, kParts> present{};
    for (const NotDrawn& item : items) present[std::size_t(partOf(item.kind))] = true;

    std::string text;
    for (std::size_t part = 0; part < std::size_t(Part::LeftOut); ++part) {
        if (!present[part]) continue;
        text += text.empty() ? "partly supported, not drawn yet: " : ", ";
        text += words(Part(part));
    }
    // These stay this way for good, so they are not among what is "not drawn yet".
    for (const Part part : {Part::LeftOut, Part::Stopped, Part::Fonts}) {
        if (!present[std::size_t(part)]) continue;
        text += text.empty() ? "partly supported: " : "; ";
        text += words(part);
    }
    return text;
}

// Whether a renderer passes over what a particle layer overrides.
static bool unusedOverride(std::string_view name, const Field<Constant>& field)
{
    // The editor's own number for it.
    if (name == "id") return false;
    const std::size_t known = std::size_t(std::ranges::find(kParticleOverrides, name) - kParticleOverrides.begin());
    if (known < std::size_t(ParticleOverride::Color) || (known < kParticleOverrides.size() && field.value.size() == 3)) return false;
    return varies(field) || std::ranges::any_of(field.value, [](double number) { return number != 0; });
}

void makePrintable(std::vector<NotDrawn>& items)
{
    for (NotDrawn& item : items) {
        // Cleaned again, a name that is quoted already would read otherwise.
        if (!showsAsWritten(item.what)) item.what = sanitizeForLog(item.what, item.what.size(), LogFraming::Bare);
    }
}

std::vector<NotDrawn> notDrawn(const Scene& scene)
{
    std::vector<NotDrawn> out;
    // What a field's script shows of the sound, where that is not drawn.
    const auto listens = [&out](const auto& field, std::optional<std::int64_t> object, const std::string& what) {
        if (anyScript(field, callsSound)) {
            out.push_back({NotDrawn::Kind::SoundReactive, object, what});
        }
    };
    // A field's ignored animation: the outermost one's.
    const auto leftOut = [&out](const auto& field, std::optional<std::int64_t> object, std::string what) {
        const std::string* why = &field.ignoredAnimation;
        for (const FieldLayer& layer : field.within) {
            if (why->empty()) why = &layer.ignoredAnimation;
        }
        if (!why->empty()) out.push_back({NotDrawn::Kind::Animation, object, std::move(what) + ": " + *why});
    };
    // A field whose script is run: its ignored animation, and on what is not drawn what it shows of the sound.
    const auto scripted = [&](const auto& field, std::optional<std::int64_t> object, std::string what, bool unseen = false) {
        if (unseen) listens(field, object, what);
        leftOut(field, object, std::move(what));
    };
    // The same of a field SceneScripts does not know, so whose script is not run; `listed`: its animation is already.
    const auto unrun = [&](const auto& field, std::optional<std::int64_t> object, std::string what, bool listed = false) {
        if (anyScript(field, nonEmpty)) out.push_back({NotDrawn::Kind::Script, object, what});
        if (anyScript(field, callsMedia)) out.push_back({NotDrawn::Kind::Media, object, what});
        listens(field, object, what);
        if (!listed) leftOut(field, object, std::move(what));
    };
    // The materials whose constants' animations are listed: each is one animation in the files, however
    // many layers use it.
    std::set<const Material*> seen;
    scripted(scene.clearColor, std::nullopt, "clearcolor");
    scripted(scene.bloom, std::nullopt, "bloom");
    if (!plainlyOff(scene.bloom)) out.push_back({NotDrawn::Kind::Bloom, std::nullopt, "bloom"});
    unrun(scene.hdr, std::nullopt, "hdr");
    if (!plainlyOff(scene.hdr)) out.push_back({NotDrawn::Kind::Hdr, std::nullopt, "hdr"});
    bool depth = false;
    const ObjectsById byId = objectsById(scene);
    // Those whose path, picture or puppet particles go by.
    std::set<std::int64_t> lenders;
    // Those that cannot be gone by, which what is listed of the particles says already.
    std::set<std::int64_t> refused;
    // What of a particle layer's systems is not drawn; whether any is.
    const auto systemsOf = [&](std::int64_t id, const ParticleObject& layer) {
        bool shows = false;
        // Once, however many times the layer places a file or a material.
        std::set<std::string> told;
        const auto tell = [&](NotDrawn::Kind kind, std::string what) {
            if (told.insert(what).second) out.push_back({kind, id, std::move(what)});
        };
        const auto missing = [&](const std::string& file, std::string_view why) {
            tell(NotDrawn::Kind::Particles, std::format("{}: {}", shown(file), why));
        };
        std::set<const Material*> looked;
        const auto path = lenderOf(scene, layer, ParticleLoan::Path, byId);
        const std::vector<PlacedParticles> all = placedParticles(scene.particles, layer.file, path.has_value());
        std::vector<bool> drawn;
        for (const PlacedParticles& each : all) drawn.push_back(each.reached && each.system != nullptr && each.system->shown());
        const std::vector<ParticleNeed> need = needOf(all, drawn);
        std::vector<bool> restartsLeftOut(all.size());
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (all[i].restartLeftOut && need[i].runs) restartsLeftOut[*all[i].parent] = true;
        }
        for (std::size_t i = 0; i < all.size(); ++i) {
            const PlacedParticles& placed = all[i];
            if (placed.system == nullptr) {
                missing(placed.file, placed.error);
                continue;
            }
            if (!placed.system->hidden.empty()) missing(placed.file, placed.system->hidden);
            if (placed.strays && placed.system->shown()) {
                missing(placed.file, "the path that spreads it: " + path.error());
                if (const auto& id = layer.connected[std::size_t(ParticleLoan::Path)]) refused.insert(*id);
            } else if (!placed.reached && placed.system->shown()) {
                missing(placed.file, placed.copied ? "the particles that set it off are not run" : "the particles it goes by are not run");
            }
            std::string parts;
            const auto add = [&parts](const std::string& part) { parts += (parts.empty() ? "" : ", ") + part; };
            // What one that is not drawn leaves out shows on what goes by it.
            if (need[i].runs) std::ranges::for_each(placed.system->leftOut, add);
            // A child that is not known could have been seen whatever its parent is.
            std::ranges::for_each(placed.system->childrenLeftOut, add);
            // As the reader lists a flag it does not know.
            if (restartsLeftOut[i]) add("a child's flags 2");
            const std::array<bool, kParticleLoans> own = placed.system->borrows();
            for (std::size_t loan = 0; need[i].runs && loan < kParticleLoans; ++loan) {
                if (!own[loan]) continue;
                for (const std::string& each : layer.connectedUnread[loan]) add(std::format("{}: {}", kLoanNames[loan], each));
                if (!layer.connected[loan]) continue;
                const auto lender = lenderOf(scene, layer, ParticleLoan(loan), byId);
                if (!lender) {
                    add(std::format("{}: {}", kLoanNames[loan], lender.error()));
                    refused.insert(*layer.connected[loan]);
                } else {
                    lenders.insert((*lender)->id);
                    const auto* line = std::get_if<PathObject>(&(*lender)->content);
                    if (line != nullptr) std::ranges::for_each(line->leftOut, add);
                    if (loan == std::size_t(ParticleLoan::Picture) &&
                        std::ranges::any_of(lookOf(**lender)->effects, [](const EffectInstance& effect) { return !plainlyOff(effect.visible); })) add("the effects on its connected layer");
                }
            }
            if (const double most = copiesHeld(*placed.system, 1, 1); need[i].runs && placed.copies > most) {
                add(std::format("more than {} copies of it at once", std::uint32_t(most)));
            }
            const auto listParts = [&] {
                if (!parts.empty()) tell(NotDrawn::Kind::ParticleMotion, std::format("{} ({})", shown(placed.file), parts));
            };
            if (!drawn[i]) {
                listParts();
                continue;
            }
            shows = true;
            depth = depth || placed.system->perspective;
            const Material& material = scene.materials.at(placed.system->material);
            const bool fresh = looked.insert(&material).second;
            const bool listed = !seen.insert(&material).second;
            for (const MaterialPass& pass : material.passes) {
                for (const auto& [name, constant] : pass.constants) {
                    if (fresh) unrun(constant, id, "particles' constant " + sanitizeForLog(name, 256, LogFraming::Bare), listed);
                }
                // Particles show none of these, album pictures neither; a slot that names no other the renderer refuses.
                for (std::size_t slot = 0; slot < pass.userTextures.size(); ++slot) {
                    const auto* system = std::get_if<SystemTexture>(&pass.userTextures[slot]);
                    if (system != nullptr && system->name.starts_with(kMediaTexturePrefix)) {
                        tell(NotDrawn::Kind::Media, sanitizeForLog(system->name, 256, LogFraming::Bare));
                    } else if (!std::holds_alternative<std::monostate>(pass.userTextures[slot]) && slot < pass.textures.size() && pass.textures[slot]) {
                        add(std::format("the user's own texture {}", slot));
                    }
                }
            }
            listParts();
        }
        if (!shows) return false;
        // What the layer writes, once for all of its systems.
        std::vector<std::string> passed = layer.unread;
        for (const auto& [name, field] : layer.overrides) {
            if (unusedOverride(name, field)) passed.push_back(shown(name));
        }
        std::string names;
        for (std::size_t i = 0; i < std::min(passed.size(), kMostLeftOut); ++i) names += (i > 0 ? ", the layer's " : "the layer's ") + passed[i];
        if (passed.size() > kMostLeftOut) names += ", more";
        if (!names.empty()) tell(NotDrawn::Kind::ParticleMotion, std::format("{} ({})", shown(layer.file), names));
        return true;
    };
    // Those that show something.
    std::set<std::int64_t> drawnLayers;
    // What a drawn layer hangs from, whose transform and visibility it is drawn with.
    std::set<std::int64_t> carried;
    const auto carry = [&](std::optional<std::int64_t> id) {
        while (id && carried.insert(*id).second) {
            const auto found = byId.find(*id);
            id = found != byId.end() ? found->second->parent : std::nullopt;
        }
    };
    for (const SceneObject& object : scene.objects) {
        const auto* particles = std::get_if<ParticleObject>(&object.content);
        if (lookOf(object) == nullptr && (particles == nullptr || !systemsOf(object.id, *particles))) continue;
        drawnLayers.insert(object.id);
        carry(object.parent);
    }
    for (const std::int64_t lender : lenders) carry(lender);
    for (const SceneObject& object : scene.objects) {
        const std::int64_t id = object.id;
        const auto* text = std::get_if<TextObject>(&object.content);
        const ImageObject* look = lookOf(object);
        const auto* particles = std::get_if<ParticleObject>(&object.content);
        const bool drawn = drawnLayers.contains(id);
        const bool unseen = !drawn && !carried.contains(id);
        if (object.pathLeftOut) out.push_back({NotDrawn::Kind::Unknown, id, "path"});
        scripted(object.origin, id, "origin", unseen);
        scripted(object.scale, id, "scale", unseen);
        scripted(object.angles, id, "angles", unseen);
        scripted(object.visible, id, "visible", unseen);
        const std::optional<std::string> hidden = hiddenByPuppet(scene, object, byId);
        if (hidden) {
            out.push_back({NotDrawn::Kind::Puppet, id, *hidden});
        } else if (!object.attachment.empty() && object.parent) {
            const auto parent = byId.find(*object.parent);
            const auto* image = parent != byId.end() ? std::get_if<ImageObject>(&parent->second->content) : nullptr;
            if (const Model* model = image != nullptr ? &scene.models.at(image->model) : nullptr; model != nullptr && !model->puppet.empty()) {
                // Drawn where it stands, unpinned.
                if (const auto on = puppetOf(scene, *model); on && (*on)->attachment(object.attachment) == nullptr) {
                    out.push_back({NotDrawn::Kind::Puppet, id, std::format("{} (attachment {})", model->puppet, object.attachment)});
                }
            }
        }
        if (look != nullptr) {
            if (look->size) unrun(*look->size, id, "size");
            scripted(look->alpha, id, "alpha");
            scripted(look->color, id, "color");
            scripted(look->brightness, id, "brightness");
            if (text != nullptr) {
                scripted(text->words, id, "text");
                scripted(text->font, id, "font");
                scripted(text->horizontal, id, "horizontalalign");
                scripted(text->vertical, id, "verticalalign");
                scripted(text->pointSize, id, "pointsize");
                scripted(text->padding, id, "padding");
                scripted(text->limitWidth, id, "limitwidth");
                scripted(text->maxWidth, id, "maxwidth");
                scripted(text->limitRows, id, "limitrows");
                scripted(text->maxRows, id, "maxrows");
                scripted(text->ellipsis, id, "limituseellipsis");
                scripted(text->opaqueBackground, id, "opaquebackground");
                scripted(text->backgroundColor, id, "backgroundcolor");
                scripted(text->backgroundBrightness, id, "backgroundbrightness");
            }
            const std::string* media = nullptr;
            bool audio = false;
            const auto mediaOf = [&media](const std::vector<UserTexture>& textures) {
                for (const UserTexture& texture : textures) {
                    const auto* system = std::get_if<SystemTexture>(&texture);
                    if (!media && system && system->name.starts_with(kMediaTexturePrefix) && !albumPictureOf(texture)) media = &system->name;
                }
            };
            // A text layer has no model: the renderer draws its words itself.
            if (text == nullptr) {
                const Model& model = scene.models.at(look->model);
                if (const auto drawnOn = puppetOf(scene, model); !hidden && drawnOn && *drawnOn != nullptr) {
                    // Drawn but for what it leaves out, and the animations it is to play that it has not.
                    std::string parts;
                    const auto add = [&parts](std::string_view part) { parts += std::format("{}{}", parts.empty() ? "" : ", ", part); };
                    for (const std::string& part : (*drawnOn)->leftOut) add(part);
                    for (const AnimationLayer& animation : look->animationLayers) {
                        if (animation.animation && (*drawnOn)->animation(*animation.animation) == nullptr) {
                            add(std::format("animation {}", *animation.animation));
                        }
                    }
                    if (!parts.empty()) out.push_back({NotDrawn::Kind::Puppet, id, std::format("{} ({})", model.puppet, parts)});
                }
                for (const AnimationLayer& animation : look->animationLayers) {
                    scripted(animation.visible, id, "animation visible");
                    unrun(animation.rate, id, "animation rate");
                    unrun(animation.blend, id, "animation blend");
                }
                const Material& material = scene.materials.at(model.material);
                if (look->instance) mediaOf(look->instance->userTextures);
                const bool listed = !seen.insert(&material).second;
                for (const MaterialPass& pass : material.passes) {
                    for (const auto& [name, constant] : pass.constants) unrun(constant, id, "constant " + name, listed);
                    mediaOf(pass.userTextures);
                }
            }
            for (const EffectInstance& effect : look->effects) {
                const auto read = scene.effects.find(effect.file);
                const bool unread = read == scene.effects.end() || !read->second;
                scripted(effect.visible, id, "effect visible", unread);
                for (const EffectPassValues& pass : effect.passes) {
                    for (const auto& [name, constant] : pass.constants) scripted(constant, id, "effect constant " + name, unread);
                    mediaOf(pass.userTextures);
                }
                if (unread) {
                    for (const EffectPassValues& pass : effect.passes) audio = audio || comboOn(pass.combos, kAudioCombo);
                    continue;
                }
                // Each draw pass's material.
                for (const EffectPass& pass : read->second->passes) {
                    if (pass.kind != EffectPass::Kind::Draw) continue;
                    const Material& drawn = scene.materials.at(pass.material);
                    const bool listedDrawn = !seen.insert(&drawn).second;
                    for (const MaterialPass& materialPass : drawn.passes) {
                        for (const auto& [name, constant] : materialPass.constants) {
                            unrun(constant, id, "effect constant " + name, listedDrawn);
                        }
                        mediaOf(materialPass.userTextures);
                    }
                }
            }
            if (media) out.push_back({NotDrawn::Kind::Media, id, *media});
            if (audio) out.push_back({NotDrawn::Kind::SoundReactive, id, std::string(kAudioCombo)});
        } else if (particles != nullptr) {
            for (const auto& [name, field] : particles->overrides) scripted(field, id, "particles' " + name, !drawn);
        } else if (text != nullptr) {
            out.push_back({NotDrawn::Kind::Text, id, text->error});
        } else if (const auto* sound = std::get_if<SoundObject>(&object.content)) {
            std::string files;
            for (const std::string& file : sound->files) files += (files.empty() ? "" : ", ") + file;
            out.push_back({NotDrawn::Kind::Sound, id, std::move(files)});
        } else if (const auto* mesh = std::get_if<MeshObject>(&object.content)) {
            out.push_back({NotDrawn::Kind::Mesh, id, mesh->file});
        } else if (const auto* unknown = std::get_if<UnknownObject>(&object.content)) {
            out.push_back({NotDrawn::Kind::Unknown, id, unknown->member});
        } else if (std::holds_alternative<PathObject>(object.content) && !lenders.contains(id) && !refused.contains(id)) {
            // It is there for something that does not go by it: a script, or a system that is not drawn.
            out.push_back({NotDrawn::Kind::Unknown, id, "path"});
        }
    }
    // Drawn as written.
    if (depth && varies(scene.perspectiveFov)) out.push_back({NotDrawn::Kind::ParticleMotion, std::nullopt, "perspectiveoverridefov"});
    makePrintable(out);
    return out;
}

} // namespace wallpaperx::we
