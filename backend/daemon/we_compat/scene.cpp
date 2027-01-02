// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene.h"

#include "display_text.h"
#include "json_document.h"
#include "particle_reader.h"
#include "puppet_swing.h"
#include "we_read_object.h"
#include "shader_program.h"
#include "texture.h"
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

// Where what is not done is noted, for the file and the layer being read.
struct Notes {
    UnmetList& list;
    UnmetPlace at;

    void word(Unmet::Shows shows, std::string_view what) { list.add(Unmet::Kind::Word, shows, what, at); }
    void seen(NotDrawnKind said, std::string_view what) { list.add(Unmet::Kind::Word, Unmet::Shows::Seen, what, at, said); }
};

// An object of a scene's files whose members nothing goes by are noted.
struct Object : ReadObject {
    Object(const Json& json, Notes& to) : ReadObject(json), notes(to) {}

    void noteRest(std::string_view whose, std::span<const UnusedKey> known = {}) const { noteUnused(*this, whose, known, notes.list, notes.at); }

    Notes& notes;
};

using enum Unmet::Shows;
using Said = NotDrawnKind;

// What nothing goes by, or where only part of a kind of layer does, apart from the members an object is unknown for.
constexpr UnusedKey kGeneralKeys[] = {
    // Light only lit layers, whose shaders ask for it themselves.
    {"ambientcolor", std::nullopt, {}}, {"skylightcolor", std::nullopt, {}}, {"lightconfig", std::nullopt, {}},
    // The editor's, and what the scene is packed with.
    {"camerapreview", std::nullopt, {}}, {"norecompile", std::nullopt, {}}, {"supportsaudioprocessing", std::nullopt, {}},
    // How a GIF keeps time with the screen; its frames are shown by their own times.
    {"spritesheetrefreshsync", std::nullopt, {}},
    // Only a scene with a depth, which is refused.
    {"fov", std::nullopt, {}}, {"nearz", std::nullopt, {}}, {"farz", std::nullopt, {}}, {"transparentsorting", std::nullopt, {}},
    // Only HDR's glow, and notDrawn() lists HDR.
    {"bloomhdrstrength", std::nullopt, {}}, {"bloomhdrscatter", std::nullopt, {}}, {"bloomhdriterations", std::nullopt, {}},
    // How it shakes, not that it does.
    {"camerashake", Seen, {}, Said::CameraShake}, {"camerashakeamplitude", std::nullopt, {}}, {"camerashakeroughness", std::nullopt, {}},
    {"camerashakespeed", std::nullopt, {}},
    {"clearenabled", Seen, "true", Said::PictureLook},
    {"zoom", Seen, "1", Said::CameraView},
};
constexpr UnusedKey kCameraKeys[] = {{"paths", Seen, {}, Said::CameraView}};
constexpr UnusedKey kLayerKeys[] = {
    // The editor's own.
    {"locktransforms", std::nullopt, {}}, {"muteineditor", std::nullopt, {}},
    // Lights of a keyboard or a case.
    {"ledsource", std::nullopt, {}},
    // The ids of the layers it uses, which its effects name themselves.
    {"dependencies", std::nullopt, {}},
    // Only with lights, and notDrawn() lists those.
    {"castshadow", std::nullopt, {}},
    // Only a scene with a depth has one to test.
    {"depthtest", std::nullopt, {}},
    // Only a side that is not known.
    {"anchor", Seen, {}, Said::Unknown},
    {"clampuvs", Seen, "true", Said::PictureLook},
    {"copybackground", Seen, "true", Said::EffectsReach},
    {"disablepropagation", Seen, {}, Said::Clicks},
    {"effects", Seen, {}, Said::Effect},
    {"perspective", Seen, {}, Said::Tilted},
    {"spacing", Seen, {}, Said::Spacing},
};
// Of a sound's. The last two are how loud one with a place of its own is from afar, by the names scripts know them by: no item seen writes them.
// The key of the switch for it, the editor's Spatialization, is not known.
constexpr UnusedKey kSoundKeys[] = {
    {"locktransforms", std::nullopt, {}}, {"muteineditor", std::nullopt, {}}, {"dependencies", std::nullopt, {}}, {"disablepropagation", std::nullopt, {}},
    {"attenuation", Seen, {}, Said::SoundPlace}, {"mindistance", Seen, {}, Said::SoundPlace},
};
constexpr std::array<std::string_view, 3> kSoundModes{"loop", "random", "single"}; // SoundMode's
constexpr UnusedKey kModelKeys[] = {
    // Where in the picture it was cut from the editor found it: the layer's origin already counts it.
    {"cropoffset", std::nullopt, {}},
    // How the editor made the texture.
    {"nopadding", std::nullopt, {}},
    // INFERRED: that the material it names is one layer's own.
    {"instanced", std::nullopt, {}},
};
constexpr UnusedKey kInstanceKeys[] = {{"id", std::nullopt, {}}};
constexpr UnusedKey kAnimationLayerKeys[] = {
    {"id", std::nullopt, {}},
    {"additive", Seen, {}, Said::Puppet},
    {"blendin", Seen, {}, Said::Puppet},
    {"blendout", Seen, {}, Said::Puppet},
    // How long those two take.
    {"blendtime", std::nullopt, {}},
};
// What the editor draws its curves by.
constexpr UnusedKey kAnimationKeys[] = {{"previewvalue", std::nullopt, {}}};
// The other end of "parent", which is read.
constexpr UnusedKey kOptionKeys[] = {{"children", std::nullopt, {}}};
constexpr UnusedKey kKeyframeKeys[] = {{"lockangle", std::nullopt, {}}, {"locklength", std::nullopt, {}}};
constexpr UnusedKey kHandleKeys[] = {{"magic", std::nullopt, {}}};
constexpr UnusedKey kMaterialPassKeys[] = {
    // Only a scene with a depth writes one or tests it.
    {"depthtest", std::nullopt, {}}, {"depthtesting", std::nullopt, {}}, {"depthwrite", std::nullopt, {}}, {"depthwriting", std::nullopt, {}},
    {"alphawriting", Unknown, "default"},
    {"culling", Unknown, "nocull"},
    {"usershadervalues", SettingLost, {}},
};
constexpr UnusedKey kEffectEntryKeys[] = {{"id", std::nullopt, {}}, {"username", std::nullopt, {}}};
constexpr UnusedKey kEffectKeys[] = {
    // What the editor lists it by, and shows of it.
    {"name", std::nullopt, {}}, {"description", std::nullopt, {}}, {"group", std::nullopt, {}}, {"preview", std::nullopt, {}},
    {"version", std::nullopt, {}}, {"replacementkey", std::nullopt, {}}, {"gizmos", std::nullopt, {}}, {"performance", std::nullopt, {}},
    {"editable", std::nullopt, {}},
    // The files it comes with.
    {"dependencies", std::nullopt, {}},
};
constexpr UnusedKey kTargetKeys[] = {{"width", Seen, {}, Said::Effect}, {"height", Seen, {}, Said::Effect}, {"uvs", Seen, "clamp", Said::Effect}};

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

// Reads `object`'s `key` into `into` when it is there and not null; else leaves `into` as it was, and the key as one nothing
// goes by.
template <class T, class Reader> std::optional<std::string> readMember(Object& object, const char* key, T& into, Reader reader)
{
    const Json& value = member(object, key);
    if (value.is_null()) return std::nullopt;
    auto read = [&] {
        if constexpr (std::invocable<Reader&, const Json&, Notes&>) return reader(value, object.notes);
        else return reader(value);
    }();
    if (!read) {
        object.notUsed(key);
        return std::format("{} {}", key, read.error());
    }
    into = std::move(*read);
    return std::nullopt;
}

// The same where the scene makes something of it; elsewhere what it holds is nothing to tell of.
template <class T, class Reader> void readWhere(bool used, Object& object, const char* key, T& into, Reader reader)
{
    if (used) (void)readMember(object, key, into, reader);
    else object.used(key);
}

// The same for what is kept and nothing goes by yet.
template <class T, class Reader> std::optional<std::string> keepMember(Object& object, const char* key, T& into, Reader reader)
{
    auto why = readMember(object, key, into, reader);
    object.notUsed(key);
    return why;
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

Read<Keyframe::Handle> handle(const Json& written, Notes& notes)
{
    if (!written.is_object()) return fail("is not an object");
    Object value(written, notes);
    Keyframe::Handle out;
    if (auto why = readMember(value, "enabled", out.enabled, flag)) return fail(std::move(*why));
    if (auto why = readMember(value, "x", out.x, plainNumber)) return fail(std::move(*why));
    if (auto why = readMember(value, "y", out.y, plainNumber)) return fail(std::move(*why));
    value.noteRest("keyframe handle", kHandleKeys);
    return out;
}

// A well-formed animation outside the limits scene.h sets: which one.
struct OutOfRange {
    std::string what;
};

// Every refusal comes before OutOfRange, so a malformed animation refuses whatever its numbers.
Read<std::variant<Animation, OutOfRange>> readAnimation(const Json& written, Notes& notes)
{
    if (!written.is_object()) return fail("has an animation that is not an object");
    Object animation(written, notes);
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
        for (const Json& each : channel) {
            Object keyframe(each, notes);
            const auto at = number(member(keyframe, "frame"));
            const auto value = number(member(keyframe, "value"));
            if (!at || !value) return fail(std::format("has a keyframe in {} without a numeric frame and value", key));
            if (std::abs(*at) > kMaxAnimationFrames) {
                limit(std::format("keyframe in {} is further than {:.0f} frames from the start", key, kMaxAnimationFrames));
            }
            if (!frames.empty() && *at < frames.back().frame) {
                return fail(std::format("has keyframes in {} that are not in rising frame order", key));
            }
            Keyframe frame{*at, *value};
            if (auto why = readMember(keyframe, "front", frame.front, handle)) {
                return fail(std::format("has a keyframe in {} whose {}", key, *why));
            }
            if (auto why = readMember(keyframe, "back", frame.back, handle)) {
                return fail(std::format("has a keyframe in {} whose {}", key, *why));
            }
            keyframe.noteRest("keyframe", kKeyframeKeys);
            frames.push_back(frame);
        }
    }
    if (out.channels.empty()) return fail("is animated without a channel c0");
    for (std::size_t i = out.channels.size(); i < std::size(kChannels); ++i) {
        if (!member(animation, kChannels[i]).is_null()) return fail("has animation channels with a gap between them");
    }

    Object options(member(animation, "options"), notes);
    if (!options.json().is_object()) return fail("has an animation without options");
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
    options.noteRest("animation option", kOptionKeys);
    animation.noteRest("animation", kAnimationKeys);
    if (outside) return std::move(*outside);
    return out;
}

// The source and script of a field written as an object. An animation on a field that cannot take its
// values, not `animates`, is left out unread.
Read<FieldLayer> readLayer(const Json& written, Notes& notes, bool animates)
{
    Object value(written, notes);
    value.used("value");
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
        auto read = readAnimation(animation, notes);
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
    else value.notUsed("scriptproperties");
    value.noteRest("value's");
    return layer;
}

// `value` as a field whose plain form `plain` reads, `type` saying what that form is. A field written
// as another's value is read without recursing; the JSON depth limit bounds how many there are.
// `animates`: whether keyframes can give it a value.
template <class T, class Plain> Read<Field<T>> readField(const Json& value, Notes& notes, Plain plain, std::string_view type, bool animates = true)
{
    Field<T> field;
    const Json* written = &value;
    // An animation was ignored further out: it outranked everything written inside it, so none of
    // that decides the value either.
    bool overruled = false;
    for (; written->is_object(); written = &member(*written, "value")) {
        auto layer = readLayer(*written, notes, animates);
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

Read<Field<double>> numberField(const Json& value, Notes& notes) { return readField<double>(value, notes, number, "a number"); }
Read<Field<bool>> boolField(const Json& value, Notes& notes) { return readField<bool>(value, notes, boolean, "true or false"); }
Read<Field<Vec2>> vec2Field(const Json& value, Notes& notes) { return readField<Vec2>(value, notes, numbers<2>, "two numbers"); }
Read<Field<Vec3>> vec3Field(const Json& value, Notes& notes) { return readField<Vec3>(value, notes, numbers<3>, "three numbers"); }
Read<Field<Constant>> constantField(const Json& value, Notes& notes)
{
    return readField<Constant>(value, notes, constant, "one to four numbers");
}

// The members of a particle layer's "instanceoverride": one that does not read is passed over, its name in `unread` where it says
// something.
std::map<std::string, Field<Constant>> readableConstants(const Json& values, Notes& notes, std::vector<std::string>& unread)
{
    std::map<std::string, Field<Constant>> out;
    if (!values.is_object() || values.size() > kMaxPassValues) {
        if (!isOff(values)) unread.push_back("instanceoverride");
        return out;
    }
    for (const auto& [key, value] : values.items()) {
        auto field = usableName(key) ? constantField(value, notes) : std::unexpected(std::string());
        if (field) out.insert_or_assign(key, std::move(*field));
        else if (key != "id" && saysSomething(value)) unread.push_back(sanitizeForLog(key, 64, LogFraming::Bare));
    }
    return out;
}

std::vector<AnimationLayer> animationLayers(const Json& layers, Notes& notes)
{
    std::vector<AnimationLayer> out;
    if (!layers.is_array() || layers.size() > kMaxLayerEffects) {
        if (!isOff(layers)) notes.seen(Said::Puppet, "animation layers");
        return out;
    }
    for (const Json& written : layers) {
        AnimationLayer& read = out.emplace_back();
        if (!written.is_object()) continue;
        Object layer(written, notes);
        if (const Json& label = member(layer, "name"); label.is_string()) read.name = label.get<std::string>();
        (void)readMember(layer, "visible", read.visible, boolField);
        if (const auto id = whole(member(layer, "animation")); id && *id >= 0 && *id <= std::numeric_limits<std::uint32_t>::max()) {
            read.animation = std::uint32_t(*id);
        } else {
            layer.notUsed("animation");
        }
        (void)readMember(layer, "rate", read.rate, numberField);
        (void)readMember(layer, "blend", read.blend, numberField);
        (void)readMember(layer, "additive", read.additive, flag);
        layer.noteRest("animation layer", kAnimationLayerKeys);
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

Read<std::vector<UserTexture>> readUserTextures(const Json& textures, Notes& notes)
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
            Object written(texture, notes);
            auto system = name(member(written, "name"));
            if (!system) return fail("lists a system texture whose name " + system.error());
            // One without a type is one of the system's as well.
            if (const Json& type = member(written, "type"); !type.is_null() && type != "system") {
                notes.word(SettingLost, std::format("picture of type {}", type.is_string() ? type.get<std::string>() : std::string("not text")));
            }
            written.noteRest("picture");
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

Read<std::map<std::string, Field<Constant>>> readConstants(const Json& constants, Notes& notes)
{
    if (!constants.is_object()) return fail("is not an object");
    if (constants.size() > kMaxPassValues) {
        return fail(std::format("holds {}, more than {}", constants.size(), kMaxPassValues));
    }
    std::map<std::string, Field<Constant>> out;
    for (const auto& [key, value] : constants.items()) {
        if (key.empty() || key.size() > kMaxPackageNameBytes) return fail("holds one without a short name");
        auto field = constantField(value, notes);
        if (!field) return fail(std::format("holds {}, which {}", shown(key), field.error()));
        out.insert_or_assign(key, std::move(*field));
    }
    return out;
}

Read<MaterialPass> readPass(const Json& written, Notes& notes)
{
    if (!written.is_object()) return fail("is not an object");
    Object pass(written, notes);
    MaterialPass out;
    if (auto why = readMember(pass, "shader", out.shader, name)) return fail(std::move(*why));
    if (out.shader.empty()) return fail("names no shader");
    if (auto why = readMember(pass, "blending", out.blending, blending)) return fail(std::move(*why));
    if (auto why = readMember(pass, "textures", out.textures, readTextures)) return fail(std::move(*why));
    if (auto why = readMember(pass, "usertextures", out.userTextures, readUserTextures)) return fail(std::move(*why));
    if (auto why = readMember(pass, "combos", out.combos, readCombos)) return fail(std::move(*why));
    if (auto why = readMember(pass, "constantshadervalues", out.constants, readConstants)) return fail(std::move(*why));
    const auto word = [&](const char* key, std::initializer_list<std::string_view> known) -> const Json& {
        const Json& value = member(pass, key);
        const auto* text = value.get_ptr<const std::string*>();
        if (!value.is_null() && (text == nullptr || !std::ranges::contains(known, std::string_view(*text)))) {
            notes.word(Unknown, std::format("material {} {}", key, text != nullptr ? utf8::cut(*text, 128) : "not text"));
        }
        return value;
    };
    out.colorWrite = word("colorwrite", {"enabled", "disabled"}) != "disabled";
    out.cullsBack = word("cullmode", {"normal", "nocull"}) == "normal";
    pass.noteRest("material", kMaterialPassKeys);
    return out;
}

// In Alignment's order.
constexpr std::string_view kAlignmentNames[] = {"center",   "left",       "right",      "top", "bottom", "topleft",
                                                "topright", "bottomleft", "bottomright"};
static_assert(std::size(kAlignmentNames) == std::size_t(Alignment::BottomRight) + 1);

std::optional<Alignment> alignmentNamed(std::string_view word)
{
    const auto name = std::ranges::find(kAlignmentNames, word);
    return name == std::end(kAlignmentNames) ? std::nullopt : std::optional(Alignment(name - std::begin(kAlignmentNames)));
}

Read<Alignment> alignment(const Json& value)
{
    if (value.is_string()) {
        if (const auto named = alignmentNamed(value.get_ref<const std::string&>())) return *named;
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

Read<EffectPassValues> effectPassValues(const Json& written, Notes& notes)
{
    EffectPassValues out;
    if (written.is_null()) return out;
    if (!written.is_object()) return fail("is not an object");
    Object pass(written, notes);
    if (auto why = readMember(pass, "combos", out.combos, readCombos)) return fail(std::move(*why));
    if (auto why = readMember(pass, "constantshadervalues", out.constants, readConstants)) return fail(std::move(*why));
    if (auto why = readMember(pass, "textures", out.textures, readTextures)) return fail(std::move(*why));
    if (auto why = readMember(pass, "usertextures", out.userTextures, readUserTextures)) return fail(std::move(*why));
    pass.noteRest("effect pass's", kInstanceKeys);
    return out;
}

// What the entry sets besides its file; an error here costs the effect, not the scene.
Read<EffectInstance> effectValues(Object& effect)
{
    EffectInstance out;
    if (auto why = readMember(effect, "visible", out.visible, boolField)) return fail(std::move(*why));
    const Json& passes = member(effect, "passes");
    if (passes.is_null()) return out;
    if (!passes.is_array()) return fail("passes is not a list");
    if (passes.size() > kMaxEffectPasses) return fail(std::format("passes lists {}, more than {}", passes.size(), kMaxEffectPasses));
    for (const Json& pass : passes) {
        auto read = effectPassValues(pass, effect.notes);
        if (!read) return fail(std::format("pass {} {}", out.passes.size(), read.error()));
        out.passes.push_back(std::move(*read));
    }
    return out;
}

Read<std::vector<EffectInstance>> effectInstances(const Json& effects, Notes& notes)
{
    if (!effects.is_array()) return fail("is not a list");
    if (effects.size() > kMaxLayerEffects) return fail(std::format("lists {}, more than {}", effects.size(), kMaxLayerEffects));
    std::vector<EffectInstance> out;
    for (const Json& written : effects) {
        if (!written.is_object()) return fail("lists an effect that is not an object");
        Object effect(written, notes);
        auto file = name(member(effect, "file"));
        if (!file) return fail("lists an effect whose file " + file.error());
        auto values = effectValues(effect);
        EffectInstance instance = values ? std::move(*values) : EffectInstance{};
        if (!values) instance.error = std::format("its entry in the scene: {}.", values.error());
        instance.file = std::move(*file);
        if (const Json& label = member(effect, "name"); label.is_string()) instance.name = label.get<std::string>();
        effect.noteRest("effect entry", kEffectEntryKeys);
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

Read<std::vector<EffectBind>> effectBinds(const Json& binds, Notes& notes)
{
    if (!binds.is_array()) return fail("is not a list");
    if (binds.size() > kMaxPassTextures) return fail(std::format("lists {}, more than {}", binds.size(), kMaxPassTextures));
    std::vector<EffectBind> out;
    for (const Json& written : binds) {
        if (!written.is_object()) return fail("lists one that is not an object");
        Object bind(written, notes);
        EffectBind read;
        if (auto why = readMember(bind, "name", read.name, name)) return fail(std::move(*why));
        const auto slot = whole(member(bind, "index"));
        if (read.name.empty() || !slot || *slot < 0 || *slot >= std::int64_t(kMaxPassTextures)) {
            return fail(std::format("lists one without a name and a slot from 0 to {}", kMaxPassTextures - 1));
        }
        read.slot = std::uint32_t(*slot);
        if (auto why = readMember(bind, "conditions", read.conditions, conditions)) return fail(std::move(*why));
        bind.noteRest("effect bind");
        out.push_back(std::move(read));
    }
    return out;
}

Read<EffectPass> effectPass(const Json& written, Notes& notes)
{
    if (!written.is_object()) return fail("is not an object");
    Object pass(written, notes);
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
        pass.noteRest("effect pass");
        return out;
    }
    if (auto why = readMember(pass, "material", out.material, name)) return fail(std::move(*why));
    if (out.material.empty()) return fail("names no material");
    if (auto why = readMember(pass, "bind", out.binds, effectBinds)) return fail(std::move(*why));
    if (auto why = readMember(pass, "compose", out.compose, flag)) return fail(std::move(*why));
    pass.noteRest("effect pass");
    return out;
}

Read<EffectTarget> effectTarget(const Json& written, Notes& notes)
{
    if (!written.is_object()) return fail("is not an object");
    Object fbo(written, notes);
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
    const auto fit = [](const Json& value) -> Read<std::int64_t> {
        const auto read = whole(value);
        if (!read || *read < 1 || *read > kMaxTextureDimension) return fail(std::format("is not a whole number from 1 to {}", kMaxTextureDimension));
        return *read;
    };
    (void)keepMember(fbo, "fit", out.fit, fit);
    // Every target is held as four 8-bit channels, whatever it asks for.
    if (const Json& format = member(fbo, "format"); !format.is_null()) {
        if (!format.is_string()) return fail("format is not text");
        const std::string& asked = format.get_ref<const std::string&>();
        // Those four channels hold all that these do.
        if (!std::ranges::contains(std::array{"rgba_backbuffer", "rgba8888", "rgb888", "rg88", "r8"}, std::string_view(asked))) {
            const std::string what = std::format("effect target format {}", utf8::cut(asked, 128));
            // Of the sixteen-bit ones, the values past 1 and the finer steps are lost.
            if (asked.ends_with('f')) notes.seen(Said::Effect, what);
            else notes.word(Unknown, what);
        }
    }
    if (auto why = readMember(fbo, "unique", out.kept, flag)) return fail(std::move(*why));
    if (auto why = readMember(fbo, "conditions", out.conditions, conditions)) return fail(std::move(*why));
    fbo.noteRest("effect target", kTargetKeys);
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

SoundObject soundFields(Object& object)
{
    SoundObject out;
    const auto mode = [](const Json& value, Notes& notes) {
        return readField<std::string>(
            value, notes,
            [](const Json& plain) {
                const bool good = plain.is_string() && std::ranges::contains(kSoundModes, std::string_view(plain.get_ref<const std::string&>()));
                return good ? std::optional(plain.get<std::string>()) : std::nullopt;
            },
            "one of loop, random or single", false);
    };
    (void)readMember(object, "playbackmode", out.mode, mode);
    for (const auto& [key, into] : {std::pair{"volume", &out.volume}, std::pair{"mintime", &out.minTime}, std::pair{"maxtime", &out.maxTime}}) {
        (void)readMember(object, key, *into, numberField);
    }
    (void)readMember(object, "startsilent", out.startSilent, flag);
    object.noteRest("sound", kSoundKeys);
    return out;
}

// The fields an image layer and a text layer share.
std::optional<std::string> readLook(Object& object, ImageObject& into)
{
    for (const auto& [key, field] : {std::pair{"alpha", &into.alpha}, std::pair{"brightness", &into.brightness}}) {
        if (auto why = readMember(object, key, *field, numberField)) return why;
    }
    if (auto why = readMember(object, "color", into.color, vec3Field)) return why;
    if (auto why = readMember(object, "colorBlendMode", into.blendMode, blendMode)) return why;
    // common_blending.h's; it draws any other as normal.
    constexpr std::int64_t kLastBlendMode = 32;
    if (into.blendMode > kLastBlendMode) object.notes.seen(Said::PictureLook, std::format("layer blend mode {}", into.blendMode));
    return readMember(object, "effects", into.effects, effectInstances);
}

// The fields of an image layer besides its model.
Read<ImageObject> imageFields(Object& object)
{
    ImageObject image;
    if (auto why = readLook(object, image)) return fail(std::move(*why));
    if (const Json& size = member(object, "size"); !size.is_null()) {
        auto read = vec2Field(size, object.notes);
        if (!read) return fail("size " + read.error());
        image.size = std::move(*read);
    }
    if (auto why = keepMember(object, "copybackground", image.copyBackground, flag)) return fail(std::move(*why));
    if (auto why = readMember(object, "alignment", image.alignment, alignment)) return fail(std::move(*why));
    if (auto why = keepMember(object, "perspective", image.perspective, flag)) return fail(std::move(*why));
    if (const Json& written = member(object, "instance"); !written.is_null()) {
        if (!written.is_object()) return fail("instance is not an object");
        Object instance(written, object.notes);
        Instance out;
        if (auto why = readMember(instance, "combos", out.combos, readCombos)) return fail("instance " + *why);
        if (auto why = readMember(instance, "textures", out.textures, readTextures)) return fail("instance " + *why);
        if (auto why = readMember(instance, "usertextures", out.userTextures, readUserTextures)) return fail("instance " + *why);
        instance.noteRest("layer instance", kInstanceKeys);
        image.instance = std::move(out);
    }
    image.animationLayers = animationLayers(member(object, "animationlayers"), object.notes);
    return image;
}

// The fields of a text layer, or why one does not read.
Read<TextObject> textFields(Object& object)
{
    TextObject out;
    // What the editor measured its words to be.
    object.used("size");
    // One number, or one for across and one for up and down.
    const auto padding = [](const Json& value, Notes& notes) {
        bool both = false;
        auto field = readField<Vec2>(
            value, notes,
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
        return [takes, type = std::move(type)](const Json& value, Notes& notes) {
            return readField<std::string>(
                value, notes,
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
    // Any word but a side's counts as none, as the reference has it; one written here is listed all the same.
    (void)readMember(object, "anchor", out.anchor, textField([](std::string_view word) { return word.size() <= kMaxPackageNameBytes; }, "short text"));
    if (const std::string& word = out.anchor.value; !word.empty() && word != "none" && !TextObject::screenSide(word)) object.notUsed("anchor");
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
    // The words are drawn without what does not read of the rest, and that is listed.
    (void)readMember(object, "spacing", out.spacing, vec2Field);
    // What belongs to a switch that is not there is listed too: that one's name may be another.
    bool switched = false;
    TextObject::eachStyling(out, [&]<class T>(const char* key, Field<T>& into) {
        if constexpr (std::is_same_v<T, bool>) switched = !object.written(key).is_null() && !readMember(object, key, into, boolField);
        else if (!switched) return;
        else if constexpr (std::is_same_v<T, double>) (void)readMember(object, key, into, numberField);
        else if constexpr (std::is_same_v<T, Vec2>) (void)readMember(object, key, into, vec2Field);
        else (void)readMember(object, key, into, vec3Field);
    });
    return out;
}

// Of a text layer: what is told of the members that speak of an outline, a blur or a shadow and that nothing goes by, as the
// keys read for them are guesses.
void noteStyling(Object& object)
{
    std::vector<std::string_view> speaking;
    object.eachMember([&](const std::string& key, const Json& written, bool used) {
        if (used || !text_keys::speaksOfStyling(key) || std::ranges::contains(kLayerKeys, std::string_view(key), &UnusedKey::key)) return true;
        speaking.push_back(key);
        if (asksForSomething(key, written, {})) {
            object.notes.list.add(Unmet::Kind::Key, Unknown, std::format("layer {}", utf8::cut(key, 128)), object.notes.at, Said::TextLook);
        }
        return true;
    });
    for (const std::string_view key : speaking) object.used(key);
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
Read<SceneObject> objectFields(Object& object)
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
    if (const auto solid = boolean(member(object, "solid"))) out.solid = *solid;
    else object.notUsed("solid");
    if (auto why = readMember(object, "attachment", out.attachment, nameOrNone)) return fail(std::move(*why));
    return out;
}

// Whether something -- a setting, an animation, a script -- could give it another value than the one written.
template <class T> bool varies(const Field<T>& field)
{
    return !std::holds_alternative<Fixed>(field.source) || !field.within.empty() || !field.script.empty();
}

bool plainlyOff(const Field<bool>& field) { return !field.value && !varies(field); }

// Whether some puppet has a rope, which hangs in Scene::physics as nothing else does.
bool hasRopes(const Scene& scene)
{
    return std::ranges::any_of(scene.puppets, [](const auto& each) { return each.second && !swingPlan((*each.second)->bones).ropes.empty(); });
}

// Its number is there for the editor.
constexpr UnusedKey kPointKeys[] = {{"id", std::nullopt, {}}};

// Of the object that is one. A point of mode 0 is a corner, one of mode 1 has a handle either way, as the stock paths have them.
PathObject pathFields(Object& object)
{
    PathObject out;
    Object path(member(object, "path"), object.notes);
    const auto leaveOut = [&out](std::string part) { return we::leaveOut(out.leftOut, std::move(part)); };
    // Lists what `of` says besides.
    const auto unread = [&](const Object& of, std::string_view whose, std::span<const UnusedKey> known) {
        of.eachMember([&](const std::string& key, const Json& value, bool used) {
            if (used || !asksForSomething(key, value, known)) return true;
            return leaveOut(std::format("{} {}", whose, sanitizeForLog(key, 64, LogFraming::Bare)));
        });
    };
    const Json& points = member(path, "points");
    if (!points.is_array()) leaveOut("a path's points");
    for (std::size_t i = 0; points.is_array() && i < points.size(); ++i) {
        if (out.points.size() == kMaxPathPoints) {
            leaveOut(std::format("more than {} points of a path", kMaxPathPoints));
            break;
        }
        PathPoint point;
        Object made(points[i], object.notes);
        bool read = !made.written("position").is_null();
        for (const auto& [key, into] : {std::pair{"position", &point.position}, std::pair{"incoming", &point.incoming}, std::pair{"outgoing", &point.outgoing}}) {
            Field<Vec3> field;
            read = read && !readMember(made, key, field, vec3Field);
            if (varies(field)) leaveOut(std::format("a path's changing {}", key));
            for (std::size_t axis = 0; axis < 3; ++axis) (*into)[axis] = std::clamp(field.value[axis], -kMostPathReach, kMostPathReach);
        }
        if (!read) {
            leaveOut("a path's points");
            continue;
        }
        const Json& written = member(made, "mode");
        const std::optional<std::int64_t> mode = written.is_null() ? 1 : whole(written);
        if (mode == 0) point.incoming = point.outgoing = {};
        else if (!mode) leaveOut("the mode of a path's points");
        else if (mode != 1) leaveOut(std::format("a path's points of mode {}", *mode));
        out.points.push_back(point);
        unread(made, "a path's points'", kPointKeys);
    }
    Field<bool> closed;
    if (readMember(path, "closed", closed, boolField)) leaveOut("a path's closed");
    if (varies(closed)) leaveOut("a path's changing closed");
    out.closed = closed.value;
    unread(path, "a path's", {});
    // How finely Wallpaper Engine divides it; PathLine always does so finely.
    object.used("pathquality");
    for (const std::string_view key : kGroupMembers) object.used(key);
    // It has no picture and no words.
    for (const char* key : {"anchor", "clampuvs", "copybackground", "effects", "spacing"}) object.used(key);
    unread(object, "a path layer's", kLayerKeys);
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
        Notes notes = notesFor(m_sceneFile, scene);
        Object root(*json, notes);
        // The editor's, of how it wrote the file.
        root.used("version");
        Object general(member(root, "general"), notes);
        if (!general.json().is_object()) return refuse("it has no general settings");
        Object projection(member(general, "orthogonalprojection"), notes);
        if (!projection.json().is_object()) return refuse("it has no orthographic canvas, and perspective scenes are not read");
        if (member(projection, "auto") != true) {
            const auto width = whole(member(projection, "width"));
            const auto height = whole(member(projection, "height"));
            constexpr std::int64_t kMaxSide = 1 << 20;
            if (!width || !height || *width < 1 || *height < 1 || *width > kMaxSide || *height > kMaxSide) {
                return refuse(std::format("its canvas's width and height are not whole numbers from 1 to {}", kMaxSide));
            }
            scene.canvas = Scene::Canvas{*width, *height};
        } else {
            for (const char* key : {"width", "height"}) projection.used(key);
        }
        projection.noteRest("scene projection");
        if (auto why = readMember(general, "clearcolor", scene.clearColor, vec3Field)) return refuse(*why);
        if (auto why = keepMember(general, "clearenabled", scene.clearEnabled, flag)) return refuse(*why);
        // An unreadable bloom is taken as off rather than guessed into a glow the author may not have
        // made; its reason is the glow's, which a renderer logs. An unreadable hdr is taken as on, so it is
        // listed as not drawn, but its thresholds are not used.
        const std::optional<std::string> unreadableBloom = readMember(general, "bloom", scene.bloom, boolField);
        const bool unreadableHdr = readMember(general, "hdr", scene.hdr, boolField).has_value();
        if (unreadableHdr) scene.hdr = Field<bool>{.value = true};
        for (const char* key : {"bloomstrength", "bloomthreshold", "bloomtint"}) {
            const Json& written = member(general, key);
            if (written.is_null()) continue;
            if (auto value = constantField(written, notes)) scene.bloomValues.emplace(key, std::move(*value));
            else general.notUsed(key);
        }
        for (const auto& [key, into] : {std::pair{"bloomhdrthreshold", &scene.bloomHdrThreshold},
                                        std::pair{"bloomhdrfeather", &scene.bloomHdrFeather}}) {
            readWhere(!unreadableHdr, general, key, *into, numberField);
        }
        (void)readMember(general, "cameraparallax", scene.parallax.on, boolField);
        (void)keepMember(general, "camerashake", scene.cameraShake, boolField);
        for (const auto& [key, into] : {std::pair{"cameraparallaxamount", &scene.parallax.amount},
                                        std::pair{"cameraparallaxdelay", &scene.parallax.delay},
                                        std::pair{"cameraparallaxmouseinfluence", &scene.parallax.mouseInfluence}}) {
            readWhere(!plainlyOff(scene.parallax.on), general, key, *into, numberField);
        }
        if (Field<double> fov = scene.perspectiveFov; !readMember(general, "perspectiveoverridefov", fov, numberField)) {
            // 0 or less is no angle, and overrides nothing.
            fov.value = fov.value > 0 ? std::clamp(fov.value, 1.0, 170.0) : scene.perspectiveFov.value;
            scene.perspectiveFov = std::move(fov);
        }
        if (const Json& written = member(root, "camera"); !written.is_null()) {
            if (!written.is_object()) return refuse("its camera is not an object");
            Object camera(written, notes);
            for (const auto& [key, into] : {std::pair{"center", &scene.camera.center},
                                            std::pair{"eye", &scene.camera.eye}, std::pair{"up", &scene.camera.up}}) {
                if (auto why = readMember(camera, key, *into, vec3)) return refuse("camera " + *why);
            }
            // A flat scene is drawn seen straight on. INFERRED: from where is only where the editor's view stood, as many scenes write
            // it far off the middle.
            const Scene::Camera& at = scene.camera;
            const bool straight = at.eye[0] == at.center[0] && at.eye[1] == at.center[1] && at.up == Scene::Camera{}.up;
            if (!straight) notes.seen(Said::CameraView, "scene camera at an angle");
            camera.noteRest("scene camera", kCameraKeys);
        }

        const Json& objects = member(root, "objects");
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
        root.noteRest("scene file");
        // Into scene.objects, which takes no more.
        std::unordered_map<std::int64_t, const SceneObject*> byId;
        if (auto why = parentsProblem(scene.objects, byId)) return refuse(*why);
        // After every file a layer needs, so the budget an effect spends is never one a layer needed.
        for (const SceneObject& object : scene.objects) {
            const ImageObject* look = lookOf(object);
            if (look == nullptr) continue;
            m_layer = {{}, object.id, object.name};
            for (const EffectInstance& instance : look->effects) effect(instance.file, scene);
        }
        m_layer = {};
        if (unreadableBloom) {
            scene.glowPasses = std::unexpected(std::format("general.{}, so it is taken as off", *unreadableBloom));
        } else if (!plainlyOff(scene.bloom)) {
            scene.glowPasses = glowPasses(scene);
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
                const auto layer = std::ranges::find_if(scene.objects, [&](const SceneObject& object) {
                    const auto* image = std::get_if<ImageObject>(&object.content);
                    return image != nullptr && image->model == file;
                });
                scene.unmet.addAt(puppet->unmet, layer != scene.objects.end() ? UnmetPlace{model.puppet, layer->id, layer->name} : UnmetPlace{model.puppet, {}, {}});
                scene.puppets.emplace(model.puppet, std::make_shared<const Puppet>(std::move(*puppet)));
            }
        }
        // Only now is it known whether something hangs in them.
        const bool ropes = hasRopes(scene);
        readWhere(ropes, general, "gravitydirection", scene.physics.gravityDirection, vec3Field);
        readWhere(ropes, general, "gravitystrength", scene.physics.gravityStrength, numberField);
        readWhere(ropes, general, "windenabled", scene.physics.windOn, boolField);
        readWhere(ropes, general, "winddirection", scene.physics.windDirection, vec3Field);
        readWhere(ropes, general, "windstrength", scene.physics.windStrength, numberField);
        general.noteRest("scene", kGeneralKeys);
        // Last, so particles take nothing another part of the scene needed.
        for (const SceneObject& object : scene.objects) {
            if (const auto* layer = std::get_if<ParticleObject>(&object.content)) {
                m_layer = {{}, object.id, object.name};
                particles(layer->file, scene);
            }
        }
        return scene;
    }

private:
    // For `file`, read for the layer being read.
    Notes notesFor(const std::string& file, Scene& scene) const { return {scene.unmet, {file, m_layer.object, m_layer.layer}}; }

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

    FileRead<SceneObject> object(const Json& written, Scene& scene)
    {
        const std::size_t position = scene.objects.size();
        if (!written.is_object()) return sentence(m_sceneFile, std::format("object {} in the list is not an object", position));
        const auto id = whole(member(written, "id"));
        if (!id) return sentence(m_sceneFile, std::format("object {} in the list has no whole-number id", position));
        const Json& label = member(written, "name");
        m_layer = {{}, *id, label.is_string() ? label.get<std::string>() : std::string()};
        Notes notes = notesFor(m_sceneFile, scene);
        Object object(written, notes);
        object.used("id");
        const auto refuse = [&](std::string_view what) { return sentence(m_sceneFile, std::format("object {}: {}", *id, what)); };

        auto out = objectFields(object);
        if (!out) return refuse(out.error());
        out->id = *id;
        const char* kind = nullptr;
        for (const char* key : kContentKeys) {
            if (object.written(key).is_null()) continue;
            if (kind != nullptr) return refuse(std::format("it is both {} and {}", kind, key));
            kind = key;
        }
        const bool path = object.written("path").is_object();
        out->pathLeftOut = path && kind != nullptr;
        // Listed by that.
        if (out->pathLeftOut) object.used("path");
        const std::string_view key = kind != nullptr ? kind : "";
        if (path && kind == nullptr) {
            out->content = pathFields(object);
        } else if (key.empty()) {
            out->content = GroupObject{};
            for (const auto& [key, value] : written.items()) {
                if (!value.is_null() && !std::ranges::contains(kGroupMembers, std::string_view(key))) {
                    out->content = UnknownObject{sanitizeForLog(key, 256, LogFraming::Bare)};
                    break;
                }
            }
        } else if (key == "sound") {
            std::vector<std::string> files;
            if (auto why = readMember(object, "sound", files, soundFiles)) return refuse(*why);
            SoundObject sound = soundFields(object);
            sound.files = std::move(files);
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
                layer.overrides = readableConstants(member(object, "instanceoverride"), notes, layer.unread);
                connect(layer, member(object, "dependencies"));
                out->content = std::move(layer);
            } else if (key == "model") {
                out->content = MeshObject{std::move(file)};
            } else {
                auto image = imageFields(object);
                if (!image) return refuse(image.error());
                if (auto missing = model(file, scene)) return std::unexpected(std::move(*missing));
                // What the full-screen one does to all behind it needs that there.
                if (scene.models.at(file).composition()) object.used("copybackground");
                image->model = std::move(file);
                out->content = std::move(*image);
            }
        }
        // The other kinds, and a text that does not read, are listed whole by notDrawn(), and a path by its own reader.
        const auto* text = std::get_if<TextObject>(&out->content);
        if (std::holds_alternative<ImageObject>(out->content) || std::holds_alternative<ParticleObject>(out->content) ||
            std::holds_alternative<GroupObject>(out->content) || (text != nullptr && text->error.empty())) {
            // Only words keep to an edge or stand apart.
            if (text == nullptr) {
                for (const char* key : {"anchor", "spacing"}) object.used(key);
            }
            // Nor has it a picture of its own.
            if (std::holds_alternative<ParticleObject>(out->content)) {
                for (const char* key : {"clampuvs", "copybackground"}) object.used(key);
            }
            if (text != nullptr) noteStyling(object);
            object.noteRest("layer", kLayerKeys);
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
        Notes notes = notesFor(file, scene);
        Object model(*json, notes);
        if (auto why = readMember(model, "material", out.material, name)) return refuse(*why);
        if (out.material.empty()) return refuse("it names no material");
        for (const auto& [key, into] :
             {std::pair{"autosize", &out.autosize},
              std::pair{"passthrough", &out.passthrough}, std::pair{"fullscreen", &out.fullscreen},
              std::pair{"projectlayer", &out.projectLayer}, std::pair{"solidlayer", &out.solidLayer}}) {
            if (auto why = readMember(model, key, *into, flag)) return refuse(*why);
        }
        if (auto why = keepMember(model, "nopadding", out.noPadding, flag)) return refuse(*why);
        if (auto why = keepMember(model, "cropoffset", out.cropOffset, vec2)) return refuse(*why);
        const Json& width = member(model, "width");
        const Json& height = member(model, "height");
        if (!width.is_null() || !height.is_null()) {
            const auto w = number(width);
            const auto h = number(height);
            if (!w || !h || *w <= 0 || *h <= 0) return refuse("its width and height are not both positive numbers");
            out.size = Vec2{*w, *h};
        }
        if (auto why = readMember(model, "puppet", out.puppet, name)) return refuse(*why);
        model.noteRest("model", kModelKeys);
        if (auto missing = material(out.material, scene)) return missing;
        noteLook(out.material, scene);
        // INFERRED: that its back, seen only where it is turned right over, would be hidden.
        if (std::ranges::any_of(scene.materials.at(out.material).passes, &MaterialPass::cullsBack)) {
            notesFor(out.material, scene).word(Unknown, "material cullmode normal");
        }
        scene.models.emplace(file, std::move(out));
        return std::nullopt;
    }

    // Of a material a layer or an effect draws with, read already: only particles go by its colour write.
    void noteLook(const std::string& file, Scene& scene) const
    {
        if (!std::ranges::all_of(scene.materials.at(file).passes, &MaterialPass::colorWrite)) {
            notesFor(file, scene).seen(Said::PictureLook, "material colorwrite disabled");
        }
    }

    std::optional<Sentence> material(const std::string& file, Scene& scene)
    {
        if (scene.materials.contains(file)) return std::nullopt;
        auto read = readMaterial(file, scene);
        if (!read) return std::move(read.error());
        scene.materials.emplace(file, std::move(*read));
        return std::nullopt;
    }

    FileRead<Material> readMaterial(const std::string& file, Scene& scene)
    {
        auto json = parse(file, kMaxScenePartBytes);
        if (!json) return std::unexpected(std::move(json.error()));
        Notes notes = notesFor(file, scene);
        Object material(*json, notes);
        const Json& passes = member(material, "passes");
        if (!passes.is_array() || passes.empty()) return sentence(file, "it has no list of passes");
        if (passes.size() > kMaxMaterialPasses) {
            return sentence(file, std::format("it has {} passes, more than {}", passes.size(), kMaxMaterialPasses));
        }
        Material out;
        for (const Json& pass : passes) {
            auto read = readPass(pass, notes);
            if (!read) return sentence(file, std::format("pass {}: {}", out.passes.size(), read.error()));
            out.passes.push_back(std::move(*read));
        }
        material.noteRest("material file");
        return out;
    }

    std::expected<std::vector<MaterialPass>, std::string> glowPasses(Scene& scene)
    {
        std::vector<MaterialPass> out;
        for (const std::string_view name : kGlowMaterials) {
            const std::string file(name);
            auto read = readMaterial(file, scene);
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
        Notes notes = notesFor(file, scene);
        Object effect(*json, notes);
        const Json& passes = member(effect, "passes");
        if (!passes.is_array() || passes.empty()) return refuse("it has no list of passes");
        if (passes.size() > kMaxEffectPasses) {
            return refuse(std::format("it has {} passes, more than {}", passes.size(), kMaxEffectPasses));
        }
        for (const Json& pass : passes) {
            auto read = effectPass(pass, notes);
            if (!read) return refuse(std::format("pass {}: {}", out.passes.size(), read.error()));
            out.passes.push_back(std::move(*read));
        }
        if (const Json& fbos = member(effect, "fbos"); !fbos.is_null()) {
            if (!fbos.is_array()) return refuse("its fbos are not a list");
            if (fbos.size() > kMaxEffectTargets) return refuse(std::format("it has {} fbos, more than {}", fbos.size(), kMaxEffectTargets));
            for (const Json& fbo : fbos) {
                auto read = effectTarget(fbo, notes);
                if (!read) return refuse(std::format("fbo {}: {}", out.targets.size(), read.error()));
                if (std::ranges::contains(out.targets, read->name, &EffectTarget::name)) {
                    return refuse(std::format("it has two fbos named {}", shown(read->name)));
                }
                out.targets.push_back(std::move(*read));
            }
        }
        effect.noteRest("effect", kEffectKeys);
        for (const EffectPass& pass : out.passes) {
            if (pass.kind != EffectPass::Kind::Draw) continue;
            if (auto missing = material(pass.material, scene)) return std::unexpected(std::move(missing->text));
            noteLook(pass.material, scene);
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
    // The layer being read, or whose files are; its file is not of it.
    UnmetPlace m_layer;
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
    return hasScript(words);
}

std::optional<Alignment> TextObject::screenSide(std::string_view word) { return alignmentNamed(word); }

std::array<std::size_t, 2> placeNamed(Alignment alignment)
{
    const auto at = [alignment](std::initializer_list<Alignment> first, std::initializer_list<Alignment> last) -> std::size_t {
        return std::ranges::contains(first, alignment) ? 0 : std::ranges::contains(last, alignment) ? 2 : 1;
    };
    using enum Alignment;
    return {at({Left, TopLeft, BottomLeft}, {Right, TopRight, BottomRight}), at({Bottom, BottomLeft, BottomRight}, {Top, TopLeft, TopRight})};
}

Vec2 cornerOf(Alignment alignment, const Vec2& size)
{
    const auto [x, y] = placeNamed(alignment);
    return {-size[0] * double(x) / 2, -size[1] * double(y) / 2};
}

Vec2 ScreenSides::moves(Alignment side) const
{
    const auto [x, y] = placeNamed(side);
    return {across[x], up[y]};
}

SoundMode soundMode(std::string_view word)
{
    const auto found = std::ranges::find(kSoundModes, word);
    return found == kSoundModes.end() ? SoundMode::Loop : SoundMode(found - kSoundModes.begin());
}

bool text_keys::speaksOfStyling(std::string_view key)
{
    std::string lower(key);
    for (char& c : lower) c = c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
    return std::ranges::any_of(std::array<std::string_view, 3>{kOutline, kBlur, "shadow"}, [&](std::string_view word) { return lower.contains(word); });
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
    case NotDrawn::Kind::SoundsMany:
        return "sounds-many";
    case NotDrawn::Kind::SoundPlace:
        return "sound-place";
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
    case NotDrawn::Kind::Spacing:
        return "spacing";
    case NotDrawn::Kind::TextLook:
        return "text-look";
    case NotDrawn::Kind::Dates:
        return "dates";
    case NotDrawn::Kind::Clicks:
        return "clicks";
    case NotDrawn::Kind::Tilted:
        return "tilted";
    case NotDrawn::Kind::Rearranged:
        return "rearranged";
    case NotDrawn::Kind::Moved:
        return "moved";
    case NotDrawn::Kind::Swinging:
        return "swinging";
    case NotDrawn::Kind::Reaching:
        return "reaching";
    case NotDrawn::Kind::EffectsReach:
        return "effects-reach";
    case NotDrawn::Kind::Video:
        return "video";
    case NotDrawn::Kind::VideoStill:
        return "video-still";
    case NotDrawn::Kind::VideoMemory:
        return "video-memory";
    case NotDrawn::Kind::CameraShake:
        return "camera-shake";
    case NotDrawn::Kind::CameraView:
        return "camera-view";
    case NotDrawn::Kind::PictureLook:
        return "picture-look";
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

// The places of partlySupported()'s sentence, in its order: what is not drawn yet, then from Reach on
// what stays otherwise than its author made it, each a clause of its own. Rearranged ends the first, as its words have a comma.
enum class Part {
    Effects, Scripts, SoundReactive, Clicks, Text, Spacing, TextLook, Dates, Tilted, Particles, SoundPlace, Puppet, Swinging, Reaching, Mesh, Layer, Video,
    CameraShake, CameraView, Unknown, Rearranged,
    Reach, Sound, SoundsMany, VideoStill, LeftOut, Stopped, Fonts
};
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
    case SoundsMany:
        return Part::SoundsMany;
    case SoundPlace:
        return Part::SoundPlace;
    case Puppet:
        return Part::Puppet;
    case Mesh:
        return Part::Mesh;
    case Layer:
    case PictureLook:
        return Part::Layer;
    case Unknown:
        return Part::Unknown;
    case Spacing:
        return Part::Spacing;
    case TextLook:
        return Part::TextLook;
    case Dates:
        return Part::Dates;
    case Clicks:
        return Part::Clicks;
    case Tilted:
        return Part::Tilted;
    case Rearranged:
    case Moved:
        return Part::Rearranged;
    case Swinging:
        return Part::Swinging;
    case Reaching:
        return Part::Reaching;
    case EffectsReach:
        return Part::Reach;
    case Video:
        return Part::Video;
    case VideoStill:
    case VideoMemory:
        return Part::VideoStill;
    case CameraShake:
        return Part::CameraShake;
    case CameraView:
        return Part::CameraView;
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
        return std::ranges::any_of(items, [](const NotDrawn& item) { return item.kind == Kind::Script && !item.music; });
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
        case Part::SoundPlace: return "where its sounds come from";
        case Part::Puppet: return "puppet animation";
        case Part::Mesh: return "3D models";
        case Part::Layer:
            if (!has(Kind::PictureLook)) return "some pictures";
            return has(Kind::Layer) ? "some pictures and how others look" : "how some pictures look";
        case Part::Unknown: return "parts of a kind WallpaperX does not know";
        case Part::Spacing: return "text spacing";
        case Part::TextLook: return "how some text looks";
        case Part::Dates: return "how some dates are written";
        case Part::Clicks: return "how some parts take clicks";
        case Part::Tilted: return "tilted layers";
        case Part::Swinging: return "swinging hair and clothes";
        case Part::Reaching: return "how characters reach for and hold things";
        case Part::Video: return "videos inside the scene";
        case Part::CameraShake: return "camera shake";
        case Part::CameraView: return "its own camera view";
        case Part::Rearranged:
            if (!has(Kind::Moved)) return "parts its scripts add, remove or reorder";
            return has(Kind::Rearranged) ? "parts its scripts add, remove, reorder or move" : "parts its scripts move";
        case Part::Reach: return "some effects reach further than they should";
        case Part::Sound: return "some of its sounds cannot be played";
        case Part::SoundsMany: return "some of its sounds are left out, as too many would play at once";
        case Part::VideoStill:
            return has(Kind::VideoStill) ? "some of its videos stand still, as too many would play at once"
                                         : "some of its videos stand still, as there is too little graphics memory to play them all";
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
    for (std::size_t part = 0; part < std::size_t(Part::Reach); ++part) {
        if (!present[part]) continue;
        text += text.empty() ? "partly supported, not drawn yet: " : ", ";
        text += words(Part(part));
    }
    // These stay this way for good, so they are not among what is "not drawn yet".
    for (const Part part : {Part::Reach, Part::Sound, Part::SoundsMany, Part::VideoStill, Part::LeftOut, Part::Stopped, Part::Fonts}) {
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

// How much of a text an entry has that stands for others.
constexpr std::size_t kShortWhat = 128;
// Particle systems listed whole.
constexpr std::size_t kMostParticlesListed = 1024;

// As few of what constants miss as partlySupported() says the same of: the first of each sort.
static std::vector<NotDrawn> fewOf(const std::vector<NotDrawn>& all)
{
    std::vector<NotDrawn> out;
    for (const NotDrawn& item : all) {
        if (std::ranges::any_of(out, [&item](const NotDrawn& kept) { return kept.kind == item.kind && kept.music == item.music; })) continue;
        out.push_back(item);
        out.back().what = utf8::cut(item.what, kShortWhat);
    }
    return out;
}

// The first system texture of the music among them that is no album picture; null for none.
static const std::string* musicTexture(const std::vector<UserTexture>& textures)
{
    for (const UserTexture& texture : textures) {
        const auto* system = std::get_if<SystemTexture>(&texture);
        if (system != nullptr && system->name.starts_with(kMediaTexturePrefix) && !albumPictureOf(texture)) return &system->name;
    }
    return nullptr;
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
    // The same of a field SceneScripts does not know, so whose script is not run.
    const auto unrun = [&](const auto& field, std::optional<std::int64_t> object, std::string what) {
        const bool music = anyScript(field, callsMedia);
        if (hasScript(field)) out.push_back({.kind = NotDrawn::Kind::Script, .object = object, .what = what, .music = music});
        if (music) out.push_back({NotDrawn::Kind::Media, object, what});
        listens(field, object, what);
        leftOut(field, object, std::move(what));
    };
    // What the constants of a material miss, or by few of all an effect draws with. Any number of layers may draw with one.
    struct Misses {
        std::vector<NotDrawn> all;
        std::vector<NotDrawn> few;
        const std::string* media = nullptr;
        bool listed = false;
    };
    std::map<const Material*, Misses> ofMaterials;
    std::map<const Effect*, Misses> ofEffects;
    const auto missesOf = [&](const std::string& file) -> Misses& {
        const Material& material = scene.materials.at(file);
        const auto [at, fresh] = ofMaterials.try_emplace(&material);
        Misses& misses = at->second;
        if (!fresh) return misses;
        const auto first = std::ptrdiff_t(out.size());
        for (const MaterialPass& pass : material.passes) {
            for (const auto& [name, constant] : pass.constants) unrun(constant, std::nullopt, name);
            if (misses.media == nullptr) misses.media = musicTexture(pass.userTextures);
        }
        misses.all.assign(std::move_iterator(out.begin() + first), std::move_iterator(out.end()));
        out.erase(out.begin() + first, out.end());
        for (NotDrawn& each : misses.all) each.material = file;
        misses.few = fewOf(misses.all);
        return misses;
    };
    const auto list = [&out](const std::vector<NotDrawn>& misses, std::int64_t object, std::string_view whose) {
        for (NotDrawn each : misses) {
            each.object = object;
            each.what.insert(0, whose);
            out.push_back(std::move(each));
        }
    };
    // Whole the first time, and otherwise by its few into `rest`.
    const auto listOnce = [&](Misses& misses, std::int64_t object, std::string_view whose, std::vector<NotDrawn>& rest) {
        if (!std::exchange(misses.listed, true)) list(misses.all, object, whose);
        else rest.insert(rest.end(), misses.few.begin(), misses.few.end());
    };
    // Those listed since `first` are about that of their layer.
    const auto about = [&out](std::size_t first, NotDrawn::About what) {
        for (NotDrawn& item : std::span(out).subspan(first)) item.about = what;
    };
    scripted(scene.clearColor, std::nullopt, "clearcolor");
    scripted(scene.bloom, std::nullopt, "bloom");
    if (!plainlyOff(scene.bloom)) out.push_back({NotDrawn::Kind::Bloom, std::nullopt, "bloom"});
    unrun(scene.hdr, std::nullopt, "hdr");
    if (!plainlyOff(scene.hdr)) {
        out.push_back({NotDrawn::Kind::Hdr, std::nullopt, "hdr"});
        if (scene.bloomHdrThreshold) unrun(*scene.bloomHdrThreshold, std::nullopt, "bloomhdrthreshold");
        if (scene.bloomHdrFeather) unrun(*scene.bloomHdrFeather, std::nullopt, "bloomhdrfeather");
    }
    unrun(scene.parallax.on, std::nullopt, "cameraparallax");
    // These are read only where they count, and so ask for nothing elsewhere.
    unrun(scene.parallax.amount, std::nullopt, "cameraparallaxamount");
    unrun(scene.parallax.delay, std::nullopt, "cameraparallaxdelay");
    unrun(scene.parallax.mouseInfluence, std::nullopt, "cameraparallaxmouseinfluence");
    unrun(scene.physics.gravityDirection, std::nullopt, "gravitydirection");
    unrun(scene.physics.gravityStrength, std::nullopt, "gravitystrength");
    unrun(scene.physics.windOn, std::nullopt, "windenabled");
    unrun(scene.physics.windDirection, std::nullopt, "winddirection");
    unrun(scene.physics.windStrength, std::nullopt, "windstrength");
    bool depth = false;
    const ObjectsById byId = objectsById(scene);
    // Those whose path, picture or puppet particles go by.
    std::set<std::int64_t> lenders;
    // Those that cannot be gone by, which what is listed of the particles says already.
    std::set<std::int64_t> refused;
    // What was listed of particles, by every layer.
    std::set<std::string> particlesListed;
    // What of a particle layer's systems is not drawn; whether any is.
    const auto systemsOf = [&](std::int64_t id, const ParticleObject& layer) {
        bool shows = false;
        // Once, however many times the layer places a file or a material.
        std::set<std::string> told;
        std::set<NotDrawn::Kind> again;
        const auto tell = [&](NotDrawn::Kind kind, std::string what) {
            if (!told.insert(what).second) return;
            if (particlesListed.size() < kMostParticlesListed && particlesListed.insert(what).second) out.push_back({kind, id, std::move(what)});
            else if (again.insert(kind).second) out.push_back({kind, id, std::string(utf8::cut(what, kShortWhat))});
        };
        const auto missing = [&](const std::string& file, std::string_view why) {
            tell(NotDrawn::Kind::Particles, std::format("{}: {}", shown(file), why));
        };
        std::set<const Material*> looked;
        std::vector<NotDrawn> constants;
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
            if (looked.insert(&material).second) listOnce(missesOf(placed.system->material), id, "particles' constant ", constants);
            for (const MaterialPass& pass : material.passes) {
                // Particles show none of the system's, album pictures neither; a slot that names no other the renderer refuses.
                for (std::size_t slot = 0; slot < pass.userTextures.size(); ++slot) {
                    const auto* system = std::get_if<SystemTexture>(&pass.userTextures[slot]);
                    if (system != nullptr && system->name.starts_with(kMediaTexturePrefix)) {
                        tell(NotDrawn::Kind::Media, sanitizeForLog(system->name, 256, LogFraming::Bare));
                    } else if (system != nullptr && slot < pass.textures.size() && pass.textures[slot]) {
                        add(std::format("the system's own texture {}", slot));
                    }
                }
            }
            listParts();
        }
        list(fewOf(constants), id, "particles' constant ");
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
        const std::size_t placed = out.size();
        if (object.pathLeftOut) out.push_back({NotDrawn::Kind::Unknown, id, "path"});
        scripted(object.origin, id, "origin", unseen);
        scripted(object.scale, id, "scale", unseen);
        scripted(object.angles, id, "angles", unseen);
        about(placed, NotDrawn::About::Place);
        scripted(object.visible, id, "visible", unseen);
        const std::optional<std::string> hidden = hiddenByPuppet(scene, object, byId);
        if (hidden) {
            const auto* image = std::get_if<ImageObject>(&object.content);
            const bool own = image != nullptr && !puppetOf(scene, scene.models.at(image->model));
            out.push_back({.kind = NotDrawn::Kind::Puppet, .object = id, .what = *hidden, .about = own ? NotDrawn::About::Bones : NotDrawn::About::Place});
        } else if (!object.attachment.empty() && object.parent) {
            const auto parent = byId.find(*object.parent);
            const auto* image = parent != byId.end() ? std::get_if<ImageObject>(&parent->second->content) : nullptr;
            if (const Model* model = image != nullptr ? &scene.models.at(image->model) : nullptr; model != nullptr && !model->puppet.empty()) {
                // Drawn where it stands, unpinned.
                if (const auto on = puppetOf(scene, *model); on && (*on)->attachment(object.attachment) == nullptr) {
                    out.push_back({.kind = NotDrawn::Kind::Puppet, .object = id, .what = std::format("{} (attachment {})", model->puppet, object.attachment),
                                   .about = NotDrawn::About::Place});
                }
            }
        }
        if (look != nullptr) {
            const std::size_t sized = out.size();
            if (look->size) unrun(*look->size, id, "size");
            about(sized, NotDrawn::About::Look);
            scripted(look->alpha, id, "alpha");
            const std::size_t looks = out.size();
            scripted(look->color, id, "color");
            scripted(look->brightness, id, "brightness");
            if (text != nullptr) {
                scripted(text->words, id, "text");
                scripted(text->font, id, "font");
                scripted(text->horizontal, id, "horizontalalign");
                scripted(text->vertical, id, "verticalalign");
                scripted(text->anchor, id, "anchor");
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
                scripted(text->spacing, id, "spacing");
                TextObject::eachStyling(*text, [&](const char* key, const auto& field) { scripted(field, id, key); });
            }
            const std::string* media = nullptr;
            const auto tellMusic = [&](bool audio) {
                if (const std::string* const picture = std::exchange(media, nullptr)) out.push_back({NotDrawn::Kind::Media, id, *picture});
                if (audio) out.push_back({NotDrawn::Kind::SoundReactive, id, std::string(kAudioCombo)});
            };
            // A text layer has no model: the renderer draws its words itself.
            if (text == nullptr) {
                const Model& model = scene.models.at(look->model);
                Misses& misses = missesOf(model.material);
                if (look->instance) media = musicTexture(look->instance->userTextures);
                if (media == nullptr) media = misses.media;
                tellMusic(false);
                about(looks, NotDrawn::About::Look);
                const std::size_t bones = out.size();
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
                about(bones, NotDrawn::About::Bones);
                std::vector<NotDrawn> constants;
                listOnce(misses, id, "constant ", constants);
                list(constants, id, "constant ");
            } else {
                about(looks, NotDrawn::About::Look);
            }
            for (std::size_t place = 0; place < look->effects.size(); ++place) {
                const EffectInstance& effect = look->effects[place];
                const auto read = scene.effects.find(effect.file);
                const bool unread = read == scene.effects.end() || !read->second;
                // Of what switches it, so told whether it is on or not.
                scripted(effect.visible, id, "effect visible", unread);
                const std::size_t first = out.size();
                bool audio = false;
                for (const EffectPassValues& pass : effect.passes) {
                    for (const auto& [name, constant] : pass.constants) scripted(constant, id, "effect constant " + name, unread);
                    if (media == nullptr) media = musicTexture(pass.userTextures);
                    audio = audio || (unread && comboOn(pass.combos, kAudioCombo));
                }
                if (!unread) {
                    const auto [at, fresh] = ofEffects.try_emplace(&*read->second);
                    Misses& misses = at->second;
                    std::vector<NotDrawn> constants;
                    if (fresh) {
                        std::set<std::string_view> looked;
                        for (const EffectPass& pass : read->second->passes) {
                            if (pass.kind != EffectPass::Kind::Draw || !looked.insert(pass.material).second) continue;
                            Misses& own = missesOf(pass.material);
                            misses.few.insert(misses.few.end(), own.few.begin(), own.few.end());
                            listOnce(own, id, "effect constant ", constants);
                            if (misses.media == nullptr) misses.media = own.media;
                        }
                        misses.few = fewOf(misses.few);
                    }
                    list(fresh ? fewOf(constants) : misses.few, id, "effect constant ");
                    if (media == nullptr) media = misses.media;
                }
                tellMusic(audio);
                for (NotDrawn& item : std::span(out).subspan(first)) item.effect = place;
            }
        } else if (particles != nullptr) {
            for (const auto& [name, field] : particles->overrides) scripted(field, id, "particles' " + name, !drawn);
        } else if (text != nullptr) {
            out.push_back({NotDrawn::Kind::Text, id, text->error});
        } else if (const auto* sound = std::get_if<SoundObject>(&object.content)) {
            scripted(sound->volume, id, "volume", false);
            scripted(sound->mode, id, "playbackmode", false);
            scripted(sound->minTime, id, "mintime", false);
            scripted(sound->maxTime, id, "maxtime", false);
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
    if (depth) unrun(scene.perspectiveFov, std::nullopt, "perspectiveoverridefov");
    if (depth && varies(scene.perspectiveFov)) out.push_back({NotDrawn::Kind::ParticleMotion, std::nullopt, "perspectiveoverridefov"});
    makePrintable(out);
    return out;
}

} // namespace wallpaperx::we
