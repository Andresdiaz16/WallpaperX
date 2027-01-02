// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_scripts.h"

#include "script_members.h"
#include "script_protocol.h"
#include "daemon/log_escape.h"
#include "daemon/we_compat/byte_cursor.h"
#include "daemon/we_compat/helper_process.h"
#include "display_text.h"
#include "json_document.h"
#include "system_error.h"

#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <numbers>
#include <tuple>
#include <type_traits>
#include <utility>

namespace wallpaperx::we {

namespace {

using Clock = std::chrono::steady_clock;
using Json = nlohmann::ordered_json;
using Owner = ScriptTarget::Owner;

static_assert(kMaxScriptTextBytes == kMaxTextBytes);

constexpr double kDegrees = 180.0 / std::numbers::pi;

// What a place is without its last row, by column.
std::array<double, 12> rowsOf(const PuppetMatrix& m)
{
    return {m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10], m[12], m[13], m[14]};
}

// The script of a field, and the settings written with it: the outermost, which is the one whose word is last.
template <class T> std::pair<std::string, std::string> scriptOf(const Field<T>& field)
{
    if (!field.script.empty()) return {field.script, field.scriptProperties};
    for (const FieldLayer& layer : field.within) {
        if (!layer.script.empty()) return {layer.script, layer.scriptProperties};
    }
    return {};
}

template <class T> Field<T> withoutScripts(Field<T> field)
{
    field.script.clear();
    field.scriptProperties.clear();
    for (FieldLayer& layer : field.within) {
        layer.script.clear();
        layer.scriptProperties.clear();
    }
    return field;
}

ScriptType typeOf(const ScriptValue& value)
{
    if (std::holds_alternative<bool>(value)) return ScriptType::Bool;
    if (const auto* numbers = std::get_if<Numbers>(&value)) return ScriptType(numbers->count);
    return ScriptType::Text;
}

bool same(const ScriptValue& a, const ScriptValue& b)
{
    const auto* left = std::get_if<Numbers>(&a);
    const auto* right = std::get_if<Numbers>(&b);
    if (left == nullptr || right == nullptr) {
        if (a.index() != b.index()) return false;
        return std::holds_alternative<bool>(a) ? std::get<bool>(a) == std::get<bool>(b) : std::get<std::string>(a) == std::get<std::string>(b);
    }
    return std::ranges::equal(left->span(), right->span());
}

// Whether the two draw alike: shaders count in floats, and what eases towards a value for ever would otherwise have
// every frame of a scene at rest drawn again.
bool sameDrawn(const ScriptValue& a, const ScriptValue& b)
{
    const auto* left = std::get_if<Numbers>(&a);
    const auto* right = std::get_if<Numbers>(&b);
    if (left == nullptr || right == nullptr) return same(a, b);
    return std::ranges::equal(left->span(), right->span(), [](double x, double y) { return float(x) == float(y); });
}

Json jsonOf(const ScriptValue& value)
{
    if (const auto* flag = std::get_if<bool>(&value)) return *flag;
    if (const auto* text = std::get_if<std::string>(&value)) return *text;
    const auto& numbers = std::get<Numbers>(value);
    if (numbers.count == 1) return numbers.values[0];
    return Json(std::vector<double>(numbers.span().begin(), numbers.span().end()));
}

Json jsonOf(const Setting::Value& value)
{
    return std::visit(
        [](const auto& held) -> Json {
            if constexpr (std::is_same_v<std::decay_t<decltype(held)>, std::monostate>) {
                return nullptr;
            } else {
                return held;
            }
        },
        value);
}

// Text from an item need not be well formed; a broken character is replaced rather than thrown on.
std::string dumped(const Json& json) { return json.dump(-1, ' ', false, Json::error_handler_t::replace); }

// `message`, a dumped object or empty for none, with `name` first. Not for "{}".
std::string withMember(std::string_view name, const Json& value, const std::string& message)
{
    std::string out = std::format("{{\"{}\":{}", name, dumped(value));
    if (message.empty()) return out + '}';
    out += ',';
    return out.append(message, 1);
}

// A read text layer's fields; null for any other object.
const TextObject* textOf(const SceneObject& object)
{
    const auto* text = std::get_if<TextObject>(&object.content);
    return text != nullptr && text->error.empty() ? text : nullptr;
}

// As many as it draws passes, whether or not the scene sets anything on them; every effect has one.
std::size_t materialsOf(const Scene& scene, const EffectInstance& effect)
{
    std::size_t drawn = 1;
    if (const auto read = scene.effects.find(effect.file); read != scene.effects.end() && read->second) {
        drawn = std::max<std::size_t>(drawn, std::ranges::count(read->second->passes, EffectPass::Kind::Draw, &EffectPass::kind));
    }
    return std::max(drawn, effect.passes.size());
}

// The field within its layer, or the scene.
std::string fieldOf(const ScriptTarget& target)
{
    switch (target.owner) {
    case Owner::Scene:
    case Owner::Layer: return target.name;
    case Owner::Effect:
    case Owner::Material: return std::format("effect {}'s {}", target.item, target.name);
    case Owner::AnimationLayer: return std::format("animation {}'s {}", target.item, target.name);
    case Owner::ParticleInstance: return "particles' " + target.name;
    }
    return target.name;
}

UnmetPlace placeOf(const Scene& scene, const ScriptTarget& target)
{
    UnmetPlace out{"script of " + fieldOf(target), {}, {}};
    if (target.owner != Owner::Scene) {
        const SceneObject& object = scene.objects[target.object];
        out.object = object.id;
        out.layer = object.name;
    }
    return out;
}

// How a process with this wait status ended, in words that follow "the scripts' process ".
std::string endedHow(int status)
{
    if (WIFSIGNALED(status)) {
        if (WTERMSIG(status) == SIGPROF) return "ran for too long in a step that cannot be interrupted";
        if (WTERMSIG(status) == SIGKILL) return "was killed (signal 9) from outside, or by the system for want of memory";
        return stoppedOnSignal(WTERMSIG(status));
    }
    switch (ScriptExit(WEXITSTATUS(status))) {
    case ScriptExit::OutOfMemory: return std::format("passed its {} MiB of memory", kScriptMemoryBytes >> 20);
    case ScriptExit::RanAway: return "was left with work that would not end";
    case ScriptExit::NotConfined: return "could not limit itself";
    case ScriptExit::SocketFailed: return "lost its socket";
    case ScriptExit::NotPrepared: return "could not prepare its engine";
    case ScriptExit::NotLoaded: return "needs a library that is missing or does not fit it";
    case ScriptExit::Done: break;
    }
    return std::format("ended with exit status {}", WEXITSTATUS(status));
}

} // namespace

// Reads an answer's fields in turn, in this machine's order; false for one that is not there.
class SceneScripts::Reader {
public:
    explicit Reader(std::string_view bytes) : m_cursor(bytes) {}
    template <class T> bool number(T& into)
    {
        const auto raw = m_cursor.take(sizeof into);
        if (raw) std::memcpy(&into, raw->data(), sizeof into);
        return raw.has_value();
    }
    bool text(std::string_view& into, std::size_t most)
    {
        std::uint32_t size = 0;
        if (!number(size) || size > most) return false;
        const auto raw = m_cursor.take(size);
        into = raw.value_or(std::string_view());
        return raw.has_value();
    }
    bool atEnd() const { return m_cursor.atEnd(); }

private:
    ByteCursor m_cursor;
};

// ---- the scene, as scripts see it --------------------------------------------------------------------

// Calls visit(ScriptTarget, const Field<T>&) for each. A layer's are in the order of their names, which is how
// scene.json writes them and so the order its scripts run in; that they run so is inferred.
template <class Visit> void SceneScripts::eachField(const Scene& scene, Visit&& visit)
{
    const auto own = [&](const char* name, const auto& field) { visit(ScriptTarget{.owner = Owner::Scene, .name = name}, field); };
    own("bloom", scene.bloom);
    for (const auto& [name, field] : scene.bloomValues) own(name.c_str(), field);
    own("clearcolor", scene.clearColor);

    for (std::size_t i = 0; i < scene.objects.size(); ++i) {
        const SceneObject& object = scene.objects[i];
        const ImageObject* look = lookOf(object);
        const TextObject* text = textOf(object);
        const auto* sound = std::get_if<SoundObject>(&object.content);
        const auto layer = [&](const char* name, const auto& field) { visit(ScriptTarget{.owner = Owner::Layer, .object = i, .name = name}, field); };
        if (look != nullptr) layer("alpha", look->alpha);
        if (text != nullptr) layer("anchor", text->anchor);
        layer("angles", object.angles);
        if (look != nullptr) {
            for (std::size_t a = 0; a < look->animationLayers.size(); ++a) {
                visit(ScriptTarget{.owner = Owner::AnimationLayer, .object = i, .item = a, .name = "visible"}, look->animationLayers[a].visible);
            }
        }
        if (text != nullptr) {
            layer("backgroundbrightness", text->backgroundBrightness);
            layer("backgroundcolor", text->backgroundColor);
        }
        if (look != nullptr) {
            layer("brightness", look->brightness);
            layer("color", look->color);
            for (std::size_t e = 0; e < look->effects.size(); ++e) {
                const EffectInstance& effect = look->effects[e];
                for (std::size_t p = 0; p < effect.passes.size(); ++p) {
                    const EffectPassValues& pass = effect.passes[p];
                    for (const bool unset : {false, true}) {
                        for (const auto& [name, field] : unset ? pass.unset : pass.constants) {
                            visit(ScriptTarget{.owner = Owner::Material, .object = i, .item = e, .pass = p, .name = name, .unset = unset,
                                               .share = pass.shares.contains(name)}, field);
                        }
                    }
                }
                visit(ScriptTarget{.owner = Owner::Effect, .object = i, .item = e, .name = "visible"}, effect.visible);
            }
        }
        if (text != nullptr) {
            layer("font", text->font);
            layer("horizontalalign", text->horizontal);
        }
        if (const auto* particles = std::get_if<ParticleObject>(&object.content)) {
            for (const bool unset : {false, true}) {
                for (const auto& [name, field] : unset ? particles->unset : particles->overrides) {
                    visit(ScriptTarget{.owner = Owner::ParticleInstance, .object = i, .name = name, .unset = unset}, field);
                }
            }
        }
        if (text != nullptr) {
            layer("limitrows", text->limitRows);
            layer("limituseellipsis", text->ellipsis);
            layer("limitwidth", text->limitWidth);
            layer("maxrows", text->maxRows);
            layer("maxwidth", text->maxWidth);
            layer("opaquebackground", text->opaqueBackground);
        }
        if (sound != nullptr) {
            layer("maxtime", sound->maxTime);
            layer("mintime", sound->minTime);
        }
        layer("origin", object.origin);
        if (text != nullptr) layer("padding", text->padding);
        layer("parallaxDepth", object.parallaxDepth);
        if (sound != nullptr) layer("playbackmode", sound->mode);
        if (text != nullptr) layer("pointsize", text->pointSize);
        layer("scale", object.scale);
        if (text != nullptr) {
            layer("spacing", text->spacing);
            // Not among the others by their names, which are guesses.
            TextObject::eachStyling(*text, layer);
            layer("text", text->words);
            layer("verticalalign", text->vertical);
        }
        layer("visible", object.visible);
        if (sound != nullptr) layer("volume", sound->volume);
    }
}

std::vector<SceneScripts::Written> SceneScripts::scriptsOf(const Scene& scene)
{
    std::vector<Written> out;
    eachField(scene, [&](ScriptTarget target, const auto& field) {
        auto [script, properties] = scriptOf(field);
        if (!script.empty()) out.push_back({std::move(target), std::move(script), std::move(properties)});
    });
    return out;
}

bool SceneScripts::mayStore(const Scene& scene)
{
    bool out = false;
    eachField(scene, [&](const ScriptTarget&, const auto& field) { out = out || scriptOf(field).first.contains("localStorage"); });
    return out;
}

std::optional<SceneScripts::Places> SceneScripts::places(const Scene& scene) const
{
    Places out;
    std::size_t next = 0;
    bool same = true;
    eachField(scene, [&](const ScriptTarget& target, const auto& field) {
        same = same && next < m_targets.size() && m_targets[next] == target;
        out.emplace(&field, next++);
    });
    if (!same || next != m_targets.size()) return std::nullopt;
    return out;
}

std::string SceneScripts::nameOf(std::size_t target) const
{
    const ScriptTarget& field = m_targets[target];
    return (field.owner == Owner::Scene ? "the scene's " : std::format("layer {}'s ", field.object)) + fieldOf(field);
}

std::string SceneScripts::layersJson(const Scene& scene) const
{
    std::unordered_map<std::int64_t, std::int64_t> placeOf;
    for (const SceneObject& object : scene.objects) placeOf.emplace(object.id, std::int64_t(placeOf.size()));
    Json layers = Json::array();
    for (std::size_t i = 0; i < scene.objects.size(); ++i) {
        const SceneObject& object = scene.objects[i];
        Json& layer = layers.emplace_back(Json::object());
        layer["name"] = object.name;
        layer["id"] = object.id;
        // The reader refuses a parent that is not there.
        layer["parent"] = object.parent ? placeOf.at(*object.parent) : -1;
        layer["kind"] = kindName(object);
        if (!object.solid) layer["solid"] = false;
        if (i < m_setup.cutBy.size() && m_setup.cutBy[i]) layer["cutBy"] = *m_setup.cutBy[i];
        if (const auto sound = m_soundOf.find(object.id); sound != m_soundOf.end()) layer["sound"] = sound->second;

        if (const auto system = m_systemOf.find(object.id); system != m_systemOf.end()) layer["system"] = system->second;

        layer["effects"] = Json::array();
        layer["animationLayers"] = Json::array();
        const ImageObject* look = lookOf(object);
        if (look == nullptr) {
            // One that does not read still answers as what it is.
            layer["alignment"] = "center";
            continue;
        }
        for (const EffectInstance& effect : look->effects) layer["effects"].push_back({{"name", effect.name}, {"materials", materialsOf(scene, effect)}});
        for (std::size_t a = 0; a < look->animationLayers.size(); ++a) {
            Json& animation = layer["animationLayers"].emplace_back(Json{{"name", look->animationLayers[a].name}});
            if (const auto run = m_puppetRuns.find({i, a}); run != m_puppetRuns.end()) animation["run"] = run->second;
        }
        layer["alignment"] = alignmentName(look->alignment);

        std::optional<Vec2> size = i < m_setup.sizes.size() ? m_setup.sizes[i] : std::nullopt;
        if (!size && look->size) size = look->size->value;
        if (const auto model = scene.models.find(look->model); !size && model != scene.models.end()) {
            size = model->second.fullscreen || model->second.projectLayer ? std::optional(m_setup.canvas) : model->second.size;
        }
        if (size) {
            layer["size"] = *size;
            layer["corner"] = cornerOf(look->alignment, *size);
        }
        if (const auto puppet = m_skeletons.find(i); puppet != m_skeletons.end()) {
            const Setup::Skeleton& skeleton = m_setup.skeletons[puppet->second.of];
            layer["middle"] = skeleton.middle;
            Json& bones = layer["bones"] = Json::array();
            for (const Setup::Skeleton::Bone& bone : skeleton.bones) {
                bones.push_back(Json::array({bone.name, bone.parent ? std::int64_t(*bone.parent) : -1, rowsOf(bone.place), bone.box ? Json(*bone.box) : Json()}));
            }
        }
        if (const auto sheet = m_sheetRuns.find(i); sheet != m_sheetRuns.end()) layer["run"] = sheet->second;
        if (const auto video = m_videoRuns.find(i); video != m_videoRuns.end()) layer["video"] = video->second;
    }
    return dumped(layers);
}

std::vector<std::optional<std::size_t>> SceneScripts::findRuns(const Scene& scene)
{
    std::vector<const Animation*> animations;
    eachField(scene, [&]<class T>(ScriptTarget target, const wallpaperx::we::Field<T>& written) {
        // Words have no animation.
        animations.push_back(std::is_same_v<T, std::string> ? nullptr : animationOf(written));
        m_targets.push_back(std::move(target));
    });
    const auto place = [this](std::size_t i, std::string_view name) {
        const ScriptTarget& target = m_targets[i];
        return std::tuple(target.owner, target.object, target.item, target.pass, std::string(name));
    };
    std::vector<std::optional<std::size_t>> out(animations.size());
    std::map<decltype(place(0, {})), std::size_t> roots;
    const auto add = [&](std::size_t i) {
        out[i] = m_runs.size();
        const Playback made = playbackOf(*animations[i]);
        m_runs.push_back({.track = trackOf(*animations[i]), .name = animations[i]->name, .made = made, .said = {.playback = made}});
    };
    for (std::size_t i = 0; i < animations.size(); ++i) {
        if (animations[i] == nullptr || !animations[i]->parent.empty()) continue;
        add(i);
        roots.emplace(place(i, m_targets[i].name), i);
    }
    for (std::size_t i = 0; i < animations.size(); ++i) {
        if (animations[i] == nullptr || animations[i]->parent.empty()) continue;
        // One that runs otherwise than its parent goes on by itself, as it does with no script in the scene.
        const auto root = roots.find(place(i, animations[i]->parent));
        const Animation* of = root == roots.end() ? nullptr : animations[root->second];
        if (of != nullptr && trackOf(*of) == trackOf(*animations[i]) && of->startPaused == animations[i]->startPaused) {
            out[i] = out[root->second];
        } else {
            add(i);
        }
    }
    // Their lengths follow in picturesTold().
    for (const auto& sheet : m_setup.pictures.sheets) {
        for (const std::size_t layer : sheet.layers) {
            m_sheetRuns.emplace(layer, m_runs.size());
            m_runs.push_back({.track = sheetTrack(0), .timing = kSheetTiming, .sheet = true});
        }
    }
    for (const auto& video : m_setup.pictures.videos) {
        for (const std::size_t layer : video.layers) m_videoRuns.emplace(layer, m_runs.size());
        m_runs.push_back({.track = sheetTrack(0), .timing = kVideoTiming, .video = true});
    }
    for (const Setup::Puppet& puppet : m_setup.puppets) {
        m_puppetRuns.emplace(std::pair{puppet.layer, puppet.item}, m_runs.size());
        m_runs.push_back({.track = puppet.track, .timing = kPuppetTiming, .name = puppet.name, .made = puppet.playback, .said = {.playback = puppet.playback}});
    }
    return out;
}

SceneScripts::SceneScripts(const Scene& scene, std::span<const Setting> settings, Setup setup)
    : m_setup(std::move(setup)), m_settings(settings), m_stores{m_setup.storage.screen, m_setup.storage.global}
{
    for (std::shared_ptr<ScriptStore>& store : m_stores) {
        if (store == nullptr) store = std::make_shared<ScriptStore>();
    }
    const std::vector<std::optional<std::size_t>> runs = findRuns(scene);
    for (const SceneObject& object : scene.objects) {
        if (const auto* sound = std::get_if<SoundObject>(&object.content)) {
            const auto phase = sound->startSilent ? SoundRun::Phase::Stopped : SoundRun::Phase::Plays;
            m_soundOf.emplace(object.id, m_sounds.size());
            m_sounds.push_back({.made = phase, .said = {.phase = phase}});
        }
        if (!std::holds_alternative<ParticleObject>(object.content)) continue;
        m_systemOf.emplace(object.id, m_systems.size());
        m_systems.push_back({.object = object.id});
    }
    for (std::size_t i = 0; i < m_setup.skeletons.size(); ++i) m_skeletons[m_setup.skeletons[i].layer].of = i;
    m_layers = layersJson(scene);
    eachField(scene, [&]<class T>(const ScriptTarget& target, const wallpaperx::we::Field<T>& written) {
        const std::optional<std::size_t> run = runs[m_fields.size()];
        Field field{.source = Resolved<T>(withoutScripts(written), m_settings, nullptr, run ? &m_runs[*run].said : nullptr)};
        field.run = run;
        if constexpr (!std::is_same_v<T, std::string>) {
            if (run) field.animation = animationOf(written)->name;
        }
        field.degrees = (target.owner == Owner::Layer && target.name == "angles") ||
                        (target.owner == Owner::ParticleInstance && target.name.starts_with("controlpointangle"));
        field.constant = fixed(written);
        std::tie(field.script, field.properties) = scriptOf(written);
        if (!field.script.empty()) field.place = placeOf(scene, target);
        field.base = baseOf(field, 0);
        field.type = typeOf(field.base);
        if constexpr (std::is_same_v<T, Constant>) {
            if (!written.value.empty()) field.type = typeOf(numbersOf(written.value));
        }
        m_fields.push_back(std::move(field));
    });
    for (std::size_t i = 0; i < m_targets.size(); ++i) {
        const ScriptTarget& target = m_targets[i];
        if (target.owner != Owner::AnimationLayer || target.name != "visible" || !m_puppetRuns.contains({target.object, target.item})) continue;
        if (const auto puppet = m_skeletons.find(target.object); puppet != m_skeletons.end()) puppet->second.shows.push_back(i);
    }
    findListeners();
}

void SceneScripts::findListeners()
{
    const auto some = [this](const auto& wants) { return !m_ended && std::ranges::any_of(m_fields, wants, &Field::script); };
    m_listens = some(callsMedia);
    m_listensToTime = some([](const std::string& script) { return script.contains("mediaTimelineChanged"); });
    m_hears = some(callsSound);
    if (!m_listensToTime) m_nextSecond.reset();
    if (m_ended) followPointer(false);
}

void SceneScripts::followPointer(bool follows)
{
    // Before the first answer the trail was gathered as if they follow it, and is kept for them if they do.
    const bool was = followsPointer();
    m_followsPointer = follows;
    if (follows && was) return;
    m_pointer.clear();
    // Told where it is now: what it went through before is past.
    if (follows && m_pointerNow) m_pointer.add(m_pointerNow);
}

SceneScripts::~SceneScripts() { finish(Clock::now() + kLastAnswerWait); }

void SceneScripts::finish(Clock::time_point deadline) noexcept
{
    if (!pending()) return;
    if (std::ranges::any_of(m_stores, [](const auto& store) { return store->kept() && !store->retired(); })) {
        try {
            receive(deadline);
        } catch (const std::bad_alloc&) {
            // Lost, as with a daemon that is killed.
        }
    }
    m_asked.reset();
}

ScriptValue SceneScripts::baseOf(const Field& field, double seconds) const
{
    const Moment at{m_settings, seconds};
    return std::visit(
        [&]<class T>(const Resolved<T>& source) -> ScriptValue {
            if constexpr (std::is_same_v<T, bool>) {
                return valueAt(source, at);
            } else if constexpr (std::is_same_v<T, std::string>) {
                return std::string(valueAt(source, at));
            } else {
                Numbers out;
                if constexpr (std::is_same_v<T, double>) {
                    const double one = valueAt(source, at);
                    out = numbersOf({&one, 1});
                } else if constexpr (std::is_same_v<T, Constant>) {
                    out = valueAt(source, at);
                } else {
                    const T several = valueAt(source, at);
                    out = numbersOf(several);
                }
                if (field.degrees) {
                    for (double& number : out.values) number *= kDegrees;
                }
                return out;
            }
        },
        field.source);
}

ScriptValue SceneScripts::asTold(std::size_t target) const
{
    const Field& field = m_fields[target];
    ScriptValue out = field.base;
    if (auto* numbers = std::get_if<Numbers>(&out)) {
        const std::size_t given = numbers->count;
        numbers->count = std::uint8_t(field.type);
        // As the drawing has those it is not given.
        for (std::size_t i = given; i < numbers->count; ++i) numbers->values[i] = m_targets[target].share ? 1 : 0;
    }
    return out;
}

bool SceneScripts::follow(Field& field, double seconds)
{
    if (field.constant || (m_changedSettings.empty() && seconds < field.baseUntil)) return false;
    const auto change = std::visit([&](const auto& source) { return wallpaperx::we::nextChange(source, {m_settings, seconds}); }, field.source);
    field.baseUntil = change ? change->seconds : std::numeric_limits<double>::infinity();
    const bool untold = std::exchange(field.untold, false);
    ScriptValue now = baseOf(field, seconds);
    if (same(now, field.base)) return untold;
    field.base = std::move(now);
    return true;
}

void SceneScripts::animationMoved(Field& field, bool given)
{
    field.baseUntil = 0;
    ScriptValue now = baseOf(field, m_time);
    if (same(now, field.base)) return;
    field.base = std::move(now);
    // What was given beside an animation that stands is the last word.
    const bool plays = std::visit([&](const auto& source) { return wallpaperx::we::nextChange(source, {m_settings, m_time}).has_value(); }, field.source);
    field.untold = plays || !given;
}

void SceneScripts::give(Field& field, std::optional<ScriptValue> value)
{
    if (value.has_value() == field.given.value.has_value() && (!value || sameDrawn(*value, *field.given.value))) return;
    field.given = {std::move(value), ++m_revision};
}

// ---- what the caller tells ---------------------------------------------------------------------------

void SceneScripts::apply(std::span<const Setting> settings)
{
    for (const Setting& setting : settings) {
        if (!m_settings.set(setting)) continue;
        const std::size_t index = m_settings.index(setting.name);
        if (!std::ranges::contains(m_changedSettings, index)) m_changedSettings.push_back(index);
    }
}

void SceneScripts::show(Setup::Pictures pictures)
{
    if (m_setup.pictures == pictures) return;
    m_setup.pictures = std::move(pictures);
    m_shownAnew = true;
}

void SceneScripts::resize(Vec2 screen)
{
    if (screen == m_setup.screen) return;
    m_setup.screen = screen;
    m_resized = true;
}

std::vector<ScriptNote> SceneScripts::takeNotes() { return std::exchange(m_notes, {}); }

// That a script runs no more, which is said once of each. Of none in particular the process may say it without end.
static bool isEnd(ScriptNote::Kind kind, std::optional<std::size_t> target)
{
    return target && (kind == ScriptNote::Kind::Stopped || kind == ScriptNote::Kind::Broken);
}

void SceneScripts::note(ScriptNote::Kind kind, std::optional<std::size_t> target, std::string_view text)
{
    // A caller that never takes them, or a process that floods them, holds no more than this.
    constexpr std::size_t kMost = 256;
    std::string clean = sanitizeForLog(text, kMaxScriptNoteBytes, LogFraming::Bare);
    if (target && (kind == ScriptNote::Kind::Failed || isEnd(kind, target))) {
        Field& field = m_fields[*target];
        // One that runs no more has nothing left to fail with.
        if (field.script.empty()) return;
        if (kind == ScriptNote::Kind::Failed && !field.failures.take(m_time)) return;
        if (const std::string who = nameOf(*target); kind == ScriptNote::Kind::Stopped && m_stopped.size() < kMost && !std::ranges::contains(m_stopped, who)) {
            m_stopped.push_back(who);
        }
        if (!spoke(*target) && !std::exchange(field.failed, true)) field.given.moved = ++m_revision;
        if (kind != ScriptNote::Kind::Failed) {
            field.script.clear();
            findListeners();
        }
    }
    if (kind == ScriptNote::Kind::Console) {
        // Those let through are counted, as a process may send any number.
        if (m_said >= kMaxScriptProcesses * kMaxScriptConsoleLines) return;
        ++m_said;
    }
    // Kind::Process is the daemon's own: take() refuses it from the process.
    if (m_notes.size() < kMost || kind == ScriptNote::Kind::Process || isEnd(kind, target)) log({kind, target, std::move(clean)});
}

bool SceneScripts::NoteRoom::take(double seconds)
{
    // A clock that was set back has gone on by an unknown time.
    const double passed = seconds < at ? kMinute : seconds - at;
    at = seconds;
    left = std::min(left + passed / kMinute, double(most));
    if (left < 1) return false;
    left -= 1;
    return true;
}

void SceneScripts::log(ScriptNote note)
{
    // The daemon's own are few.
    const bool room = note.kind == ScriptNote::Kind::Process || isEnd(note.kind, note.target) || m_logRoom.take(m_time);
    if (!room) note.text.clear();
    m_notes.push_back(std::move(note));
    if (!room && !std::exchange(m_saidFull, true)) {
        m_notes.push_back({ScriptNote::Kind::Process, std::nullopt, "of what this scene's scripts run into, only one line a minute more is logged"});
    }
}

void SceneScripts::noteAsked(std::size_t target, ScriptObject object, std::string_view name)
{
    const KnownMember* known = knownMember(object, name);
    if (known != nullptr && !known->shows) return;
    // Asked again by the scripts' next process, maybe through another script first.
    if (!m_membersTold.wants(object, name)) return;
    m_storageAsked = m_storageAsked || (object == ScriptObject::LocalStorage && name == "set()");
    try {
        const std::string what = std::format("{} {}", wallpaperx::we::nameOf(object), oneLine(name, kMaxScriptMemberBytes));
        m_members.add(Unmet::Kind::ScriptMember, known != nullptr ? *known->shows : Unmet::Shows::Unknown, what, m_fields[target].place, known != nullptr ? known->said : std::nullopt);
        m_membersTold.add(object, name);
        log({ScriptNote::Kind::Asked, target, what});
    } catch (const std::bad_alloc&) {
        // Not worth the scene's picture. The scripts' next process asks again.
    }
}

void SceneScripts::letBonesGo()
{
    for (auto& [object, puppet] : m_skeletons) {
        if (puppet.asked.sets.empty() && puppet.asked.resets.empty() && puppet.asked.pushes.empty()) continue;
        puppet.asked = {.moved = ++m_revision};
    }
}

void SceneScripts::giveUp()
{
    m_ended = true;
    letBonesGo();
    for (Field& field : m_fields) {
        if (!field.constant) give(field, std::nullopt);
    }
    findListeners();
}

// ---- the process -------------------------------------------------------------------------------------

SceneScripts::Process::~Process()
{
    end();
    if (page != nullptr) ::munmap(page, sizeof(std::uint32_t));
}

int SceneScripts::Process::end()
{
    return pid > 0 ? endHelper(std::exchange(pid, -1)) : 0;
}

bool SceneScripts::launch()
{
    auto process = std::make_unique<Process>();
    const auto broken = [this](std::string_view what, int error) {
        note(ScriptNote::Kind::Process, std::nullopt,
             std::format("the scripts' process could not be started: {} ({})", what, manifest::systemError(error)));
        giveUp();
        return false;
    };
    UniqueFd page(::memfd_create("scene-scripts", MFD_CLOEXEC));
    if (!page || ::ftruncate(page.get(), sizeof(std::uint32_t)) != 0) return broken("no shared memory", errno);
    void* mapped = ::mmap(nullptr, sizeof(std::uint32_t), PROT_READ | PROT_WRITE, MAP_SHARED, page.get(), 0);
    if (mapped == MAP_FAILED) return broken("no shared memory", errno);
    process->page = mapped;
    UniqueFd theirs;
    if (!socketPair(SOCK_STREAM, process->socket, theirs)) return broken("no socket pair", errno);

    // What its dates are written by: the language and the time zone, and other zones if one may be named.
    std::vector<std::string> environment;
    for (const char* name : {"LC_ALL", "LC_TIME", "LC_CTYPE", "LANG", "LOCPATH", "TZ", "TZDIR"}) {
        if (const char* value = std::getenv(name)) environment.push_back(std::format("{}={}", name, value));
    }
    if (std::ranges::any_of(m_fields, [](const Field& field) { return field.script.contains("timeZone"); })) {
        environment.push_back(std::format("{}=1", kScriptZonesVariable));
    }
    const auto started = startHelper(m_setup.program, std::move(theirs), std::move(page), environment);
    if (!started) return broken(started.error().what, started.error().error);
    process->pid = *started;
    m_process = std::move(process);
    ++m_processes;
    m_started = false;
    m_askedMedia.reset();
    m_toldTime.reset();
    return true;
}

void SceneScripts::lose(std::string_view why)
{
    const int status = m_process->end();
    // The process wrote it, so it is only ever an index.
    const std::uint32_t running = static_cast<std::atomic<std::uint32_t>*>(m_process->page)->load(std::memory_order_relaxed);
    m_process.reset();
    m_asked.reset();
    // The next one is told where the pointer is now, as it knows of nothing before.
    m_pointer.clear();
    if (followsPointer() && m_pointerNow) m_pointer.add(m_pointerNow);
    // Its scripts start over in the next one, if there is one, and find the scene as it was made.
    for (Run& run : m_runs) {
        if (run.said.playback != run.made) run.said = {run.made, ++m_revision};
    }
    for (Field& field : m_fields) {
        if (field.run) field.baseUntil = 0;
    }
    letBonesGo();
    for (System& system : m_systems) {
        system.toldFinished = false;
        if (!std::exchange(system.said.run.playing, true)) system.said.moved = ++m_revision;
    }

    for (Sound& sound : m_sounds) {
        if (sound.said.phase == sound.made) continue;
        sound.said = {sound.made, sound.said.starts + 1};
        sound.stands = SoundStands::Sounds;
    }

    const bool known = running > 0 && running <= m_fields.size() && !m_fields[running - 1].script.empty();
    const std::string how = why.empty() ? endedHow(status) : std::string(why);
    if (known) {
        note(ScriptNote::Kind::Stopped, running - 1, std::format("the scripts' process {}", how));
    } else {
        note(ScriptNote::Kind::Process, std::nullopt, std::format("the scripts' process {}", how));
    }
    if (m_processes < kMaxScriptProcesses) return;
    note(ScriptNote::Kind::Process, std::nullopt, std::format("the scripts' process was lost {} times: the scene goes on without scripts", m_processes));
    giveUp();
}

// ---- a request and its answer ------------------------------------------------------------------------

std::string SceneScripts::withMedia(std::string message, double seconds)
{
    m_nextSecond.reset();
    if (!m_listens) return message;
    static const MediaState kNothing;
    const MediaState& now = m_media ? *m_media : kNothing;
    const MediaState& was = m_askedMedia ? *m_askedMedia : kNothing;
    Json out = Json::object();
    if (!m_started || now.enabled != was.enabled) out["enabled"] = now.enabled;
    if (now.playback != was.playback) out["state"] = int(now.playback);
    if (now.song != was.song) {
        out["properties"] = {{"title", now.song.title},    {"artist", now.song.artist},           {"albumTitle", now.song.album},
                             {"subTitle", ""},             {"albumArtist", now.song.albumArtist}, {"genres", now.song.genres},
                             {"contentType", ""}};
    }
    // Also when music begins without a picture; not for each further song without one, as that is no change.
    const bool begins = was.playback == MediaState::Playback::Stopped && now.playback != MediaState::Playback::Stopped;
    if (begins || now.picture != was.picture) {
        static const MediaPicture kNone;
        const MediaPicture& picture = now.picture ? *now.picture : kNone;
        out["thumbnail"] = {{"hasThumbnail", now.picture != nullptr},
                            {"colors", {picture.primary, picture.secondary, picture.tertiary, picture.text, picture.highContrast}}};
    }
    if (m_listensToTime) {
        std::optional<std::array<std::int64_t, 2>> time;
        if (now.timeline) {
            const double position = now.timeline->positionAt(Clock::now());
            const double whole = std::floor(position);
            time = {std::int64_t(whole), std::int64_t(now.timeline->duration)};
            // A moment past the second, or a clock's last digit would find it not there yet.
            constexpr double kPast = 0.005;
            if (now.timeline->rate > 0 && position < now.timeline->duration) {
                m_nextSecond = sceneMoment(seconds + (whole + 1 - position) / now.timeline->rate + kPast);
            }
        } else if (m_toldTime && now.playback != MediaState::Playback::Stopped) {
            // A song of no known length, after one whose time still shows.
            time = {0, 0};
        }
        if (time && (time != m_toldTime || now.song != was.song)) out["timeline"] = {{"position", (*time)[0]}, {"duration", (*time)[1]}};
        if (time) m_toldTime = time;
    }
    if (out.empty()) return message;
    return withMember("media", out, message);
}

std::string SceneScripts::withPointer(std::string message, double seconds)
{
    if (!pointerDue(seconds)) return message;
    const ScriptPointer& state = m_pointer.states().front();
    Json told;
    if (state) {
        told = {{"screen", state->screen}, {"world", state->world}, {"down", state->leftDown}, {"shift", state->shift}, {"sides", Json::object()}};
        for (std::size_t i = 0; i <= std::size_t(Alignment::BottomRight) && state->sides != ScreenSides{}; ++i) {
            told["sides"][alignmentName(Alignment(i))] = state->sides.moves(Alignment(i));
        }
    }
    m_pointer.dropFirst();
    m_toHear = true;
    return withMember("pointer", told, message);
}

void SceneScripts::stands(std::int64_t object, std::uint64_t starts, SoundStands how)
{
    const auto found = m_soundOf.find(object);
    if (found == m_soundOf.end()) return;
    Sound& sound = m_sounds[found->second];
    if (sound.said.starts != starts || sound.stands == how) return;
    sound.stands = how;
    sound.told = false;
}

std::string SceneScripts::withSounds(std::string message)
{
    Json standing = Json::array();
    for (std::size_t i = 0; i < m_sounds.size(); ++i) {
        Sound& sound = m_sounds[i];
        if (!std::exchange(sound.told, true)) standing.push_back(Json::array({i, sound.said.starts, int(sound.stands)}));
    }
    if (standing.empty()) return message;
    return withMember("sounding", standing, message);
}

void SceneScripts::lays(std::size_t object, const Vec2& corner, const Vec2& size)
{
    Box& box = m_boxes[object];
    if (box.corner != corner || box.size != size) box = {corner, size, false};
}

std::string SceneScripts::withBoxes(std::string message)
{
    Json boxes = Json::array();
    for (auto& [object, box] : m_boxes) {
        // Another process is told them all.
        if (!std::exchange(box.told, true) || !m_started) boxes.push_back(Json::array({object, box.corner, box.size}));
    }
    if (boxes.empty()) return message;
    return withMember("boxes", boxes, message);
}

ScriptBones* SceneScripts::bones(std::size_t object)
{
    const auto found = m_skeletons.find(object);
    return found == m_skeletons.end() ? nullptr : &found->second.asked;
}

void SceneScripts::stands(std::size_t object, std::span<const PuppetMatrix> bones)
{
    Skeleton& puppet = m_skeletons.at(object);
    if (std::ranges::equal(puppet.bones, bones)) return;
    puppet.bones.assign(bones.begin(), bones.end());
    puppet.told = false;
}

std::string SceneScripts::withBones(std::string message)
{
    Json told = Json::array();
    for (auto& [object, puppet] : m_skeletons) {
        // Another process is told them all.
        if ((std::exchange(puppet.told, true) && m_started) || puppet.bones.empty()) continue;
        Json bones = Json::array();
        for (const PuppetMatrix& bone : puppet.bones) bones.push_back(rowsOf(bone));
        told.push_back(Json::array({object, std::move(bones)}));
    }
    if (told.empty()) return message;
    return withMember("bones", told, message);
}

void SceneScripts::pins(std::size_t object, const PuppetMatrix& point)
{
    Pin& pin = m_pins[object];
    if (pin.point != point) pin = {point, false};
}

std::string SceneScripts::withPins(std::string message)
{
    Json told = Json::array();
    for (auto& [object, pin] : m_pins) {
        // Another process is told them all.
        if (!std::exchange(pin.told, true) || !m_started) told.push_back(Json::array({object, rowsOf(pin.point)}));
    }
    if (told.empty()) return message;
    return withMember("pins", told, message);
}

std::string SceneScripts::withStorage(std::string message)
{
    static constexpr const char* kNames[kScriptLocations] = {"screen", "global"};
    Json told = Json::object();
    for (std::size_t i = 0; i < m_stores.size(); ++i) {
        const ScriptStore& store = *m_stores[i];
        // Another process knows nothing.
        if (!m_started) m_knownStores[i] = 0;
        const auto news = store.since(m_knownStores[i]);
        if (!news || (!m_started && news->values.empty() && !store.kept())) continue;
        Json values = Json::array();
        for (const auto& [name, text] : news->values) values.push_back(Json::array({name, text}));
        told[kNames[i]] = {{"kept", store.kept()}, {"whole", news->whole}, {"values", std::move(values)}};
    }
    if (told.empty()) return message;
    return withMember("storage", told, message);
}

std::string SceneScripts::withFinished(std::string message, double seconds)
{
    if (!m_particles || m_systems.empty()) return message;
    // By layer, how many of its systems run, and how many of those have ended. One not stepped yet by what was last said of it
    // is not known to.
    std::vector<std::size_t> running(m_systems.size());
    std::vector<std::size_t> ended(m_systems.size());
    for (const auto& part : m_particles->systems) {
        const auto found = m_systemOf.find(part->key.object);
        if (found == m_systemOf.end()) continue;
        ++running[found->second];
        const System& system = m_systems[found->second];
        if (!system.toldFinished && part->motion.run() == system.said.run && part->finished(seconds)) ++ended[found->second];
    }
    Json finished = Json::array();
    for (std::size_t i = 0; i < m_systems.size(); ++i) {
        if (ended[i] == 0 || ended[i] < running[i]) continue;
        m_systems[i].toldFinished = true;
        finished.push_back(i);
    }
    if (finished.empty()) return message;
    return withMember("finished", finished, message);
}

Json SceneScripts::picturesTold()
{
    const auto& [sheets, sheetsLeftOut, videos, videosLeftOut] = m_setup.pictures;
    Json ends = Json::array();
    Json runs = Json::array();
    std::set<std::size_t> told;
    const auto tell = [&](const std::unordered_map<std::size_t, std::size_t>& of, std::size_t layer, double length, Json sheet, Json same) {
        const auto run = of.find(layer);
        // Of layers that shared one and no more do, the first has it.
        if (run == of.end() || !told.insert(run->second).second) return;
        m_runs[run->second].track = sheetTrack(length);
        runs.push_back(Json::array({run->second, length, std::move(sheet), std::move(same)}));
    };
    for (std::size_t s = 0; s < sheets.size(); ++s) {
        ends.push_back(sheets[s].ends);
        for (const std::size_t layer : sheets[s].layers) tell(m_sheetRuns, layer, sheets[s].ends.empty() ? 0 : sheets[s].ends.back(), s, nullptr);
    }
    for (const auto& video : videos) {
        for (const std::size_t layer : video.layers) tell(m_videoRuns, layer, video.seconds, nullptr, video.same ? Json(*video.same) : Json());
    }
    return {{"sheets", std::move(ends)}, {"runs", std::move(runs)}, {"sheetsLeftOut", sheetsLeftOut}, {"videosLeftOut", videosLeftOut}};
}

std::string SceneScripts::startMessage(double seconds)
{
    Json fields = Json::array();
    Json given = Json::array();
    for (std::size_t i = 0; i < m_fields.size(); ++i) {
        Field& field = m_fields[i];
        const ScriptTarget& target = m_targets[i];
        // With no script of its own to give it one again, what was last given stands, but where the scene has something
        // to say.
        const bool stands = field.script.empty() && field.given.value && field.constant;
        const ScriptValue value = stands ? *field.given.value : asTold(i);
        Json written{{"owner", int(target.owner)}, {"layer", target.owner == Owner::Scene ? -1 : std::int64_t(target.object)},
                     {"item", target.item},        {"pass", target.pass},
                     {"name", target.name},        {"type", int(field.type)},
                     {"value", jsonOf(value)}};
        if (!field.constant) written["follows"] = true;
        if (target.unset) written["unset"] = true;
        if (stands && field.degrees) {
            for (Json& number : written["value"]) number = number.get<double>() * kDegrees;
        }
        if (field.run) {
            written["run"] = *field.run;
            written["animation"] = field.animation;
        }
        if (!field.script.empty()) {
            written["script"] = field.script;
            if (!field.properties.empty()) {
                if (auto properties = parseJsonDocument(field.properties, "scriptproperties")) written["properties"] = std::move(*properties);
            }
        }
        fields.push_back(std::move(written));
        if (field.given.value) given.push_back(i);
    }
    Json pictures = picturesTold();
    Json runs = Json::array();
    for (const Run& run : m_runs) {
        const Playback& said = run.said.playback;
        Json& written = runs.emplace_back(Json{{"length", run.track.length}, {"fps", run.track.fps}, {"mode", int(run.track.mode)},
                                               {"stepped", run.timing == KeyframeTiming::Stepped}, {"name", run.name},
                                               {"made", Json::array({run.made.playing, run.made.from, run.made.at, run.made.rate})},
                                               {"playing", said.playing}, {"from", said.from}, {"at", said.at}, {"rate", said.rate},
                                               {"once", said.once}});
        if (run.sheet) written["sheet"] = true;
        if (run.video) written["video"] = true;
    }
    Json systems = Json::array();
    for (const System& system : m_systems) {
        const ParticleRun& run = system.said.run;
        systems.push_back({{"playing", run.playing}, {"clears", run.clears}, {"asked", run.asked}});
    }
    Json sounds = Json::array();
    for (const Sound& sound : m_sounds) sounds.push_back({{"phase", int(sound.said.phase)}, {"made", int(sound.made)}, {"starts", sound.said.starts}});
    Json settings = Json::object();
    for (const SettingValues::Held& setting : m_settings.all()) {
        // One only bound to is held without a value.
        if (!std::holds_alternative<std::monostate>(setting.value)) settings[setting.name] = jsonOf(setting.value);
    }
    const Json rest{{"canvas", m_setup.canvas}, {"fields", std::move(fields)}, {"given", std::move(given)}, {"runs", std::move(runs)}, {"systems", std::move(systems)}, {"sounds", std::move(sounds)}};
    const Json message{{"pictures", std::move(pictures)}, {"screen", m_setup.screen}, {"settings", std::move(settings)}, {"language", m_setup.language}, {"scene", rest}};
    for (Sound& sound : m_sounds) sound.told = sound.stands == SoundStands::Sounds;
    // The layers are JSON already.
    std::string out = dumped(message);
    out.resize(out.size() - 2);
    return withStorage(withPins(withBones(withBoxes(withSounds(withFinished(withPointer(withMedia(out + ",\"layers\":" + m_layers + "}}", seconds), seconds), seconds))))));
}

std::string SceneScripts::changeMessage(double seconds)
{
    Json message;
    for (std::size_t i = 0; i < m_fields.size(); ++i) {
        if (follow(m_fields[i], seconds)) message["values"].push_back(Json::array({i, jsonOf(asTold(i))}));
    }
    if (m_shownAnew) message["pictures"] = picturesTold();
    if (m_resized) message["screen"] = m_setup.screen;
    for (const std::size_t index : m_changedSettings) message["settings"][m_settings.at(index).name] = jsonOf(m_settings.at(index).value);
    return withStorage(withPins(withBones(withBoxes(withSounds(withFinished(withPointer(withMedia(message.is_null() ? std::string() : dumped(message), seconds), seconds), seconds))))));
}

void SceneScripts::ask(double seconds)
{
    if (!m_started) {
        for (Field& field : m_fields) follow(field, seconds);
    }
    m_toHear = false;
    const std::string message = m_started ? changeMessage(seconds) : startMessage(seconds);
    const std::uint32_t levels = m_hears && !m_sound.silent() ? kScriptSoundLevels : 0;
    const auto size = std::uint32_t(sizeof seconds + sizeof levels + levels * sizeof(float) + message.size());
    m_out.assign(reinterpret_cast<const char*>(&size), sizeof size);
    m_out.append(reinterpret_cast<const char*>(&seconds), sizeof seconds);
    m_out.append(reinterpret_cast<const char*>(&levels), sizeof levels);
    if (levels != 0) {
        m_out.append(reinterpret_cast<const char*>(m_sound.left.data()), sizeof m_sound.left);
        m_out.append(reinterpret_cast<const char*>(m_sound.right.data()), sizeof m_sound.right);
    }
    m_out += message;
    m_sent = 0;
    m_in.clear();
    m_started = true;
    m_changedSettings.clear();
    m_resized = false;
    m_shownAnew = false;
    m_askedMedia = m_media;
    m_asked = Asked{Clock::now()};
    m_time = seconds;
    if (m_clock == SceneClock::Resumed) m_clock = SceneClock::Running;
}

SceneScripts::Reply SceneScripts::receive(Clock::time_point deadline)
{
    for (;;) {
        bool moved = false;
        while (m_sent < m_out.size()) {
            const ssize_t n = ::send(m_process->socket.get(), m_out.data() + m_sent, m_out.size() - m_sent, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) break;
            if (n < 0) {
                lose({});
                return Reply::Lost;
            }
            m_sent += std::size_t(n);
            moved = true;
        }
        std::uint32_t size = 0;
        for (;;) {
            const bool sized = m_in.size() >= sizeof size;
            if (sized) std::memcpy(&size, m_in.data(), sizeof size);
            if (sized && size > kMaxScriptAnswerBytes) {
                lose("answered at too great a length");
                return Reply::Lost;
            }
            if (sized && m_in.size() == sizeof size + size) {
                m_asked.reset();
                if (take(std::string_view(m_in).substr(sizeof size))) return Reply::Here;
                lose("gave an answer of the wrong form");
                return Reply::Lost;
            }
            char buffer[65536];
            const std::size_t wanted = sized ? sizeof size + size - m_in.size() : sizeof size - m_in.size();
            const ssize_t n = ::recv(m_process->socket.get(), buffer, std::min(wanted, sizeof buffer), MSG_DONTWAIT);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) break;
            if (n <= 0) {
                lose({});
                return Reply::Lost;
            }
            m_in.append(buffer, std::size_t(n));
            moved = true;
        }
        const Clock::time_point now = Clock::now();
        m_asked->waited = moved ? std::chrono::nanoseconds(0) : m_asked->waited + std::min<std::chrono::nanoseconds>(now - m_asked->looked, kScriptUnlooked);
        m_asked->looked = now;
        if (m_asked->waited > kScriptAnswerLimit) {
            lose(std::format("did not answer within {} seconds", kScriptAnswerLimit.count()));
            return Reply::Lost;
        }
        if (now >= deadline) return Reply::Late;
        pollfd event{m_process->socket.get(), short(m_sent == m_out.size() ? POLLIN : POLLIN | POLLOUT), 0};
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
        // Whatever it answers, the reads above say what there is.
        (void)::poll(&event, 1, int(std::min<long long>(left, 60'000)));
    }
}

bool SceneScripts::takeBones(Reader& read)
{
    const auto numbers = [&read](std::span<double> into) {
        return std::ranges::all_of(into, [&read](double& number) { return read.number(number) && std::abs(number) <= kMaxScriptBoneNumber; });
    };
    // Which puppet's, a bone it has, and the flag after them.
    const auto next = [&](std::uint32_t& object, std::uint32_t& bone, std::uint8_t& flag) -> Skeleton* {
        if (!read.number(object) || !read.number(bone) || !read.number(flag)) return nullptr;
        const auto puppet = m_skeletons.find(object);
        return puppet != m_skeletons.end() && bone < m_setup.skeletons[puppet->second.of].bones.size() ? &puppet->second : nullptr;
    };
    std::map<std::size_t, std::vector<ScriptBones::Set>> sets;
    std::uint32_t count = 0, object = 0, bone = 0;
    std::uint8_t flag = 0;
    if (!read.number(count)) return false;
    for (; count > 0; --count) {
        std::array<double, 12> m{};
        if (next(object, bone, flag) == nullptr || !numbers(m)) return false;
        std::vector<ScriptBones::Set>& into = sets[object];
        if (!into.empty() && into.back().bone >= bone) return false;
        into.push_back({bone, flag != 0, {m[0], m[1], m[2], 0, m[3], m[4], m[5], 0, m[6], m[7], m[8], 0, m[9], m[10], m[11], 1}});
    }
    for (auto& [place, puppet] : m_skeletons) {
        // Each frame's anew: what it does not say is its animation's again.
        const auto found = sets.find(place);
        std::vector<ScriptBones::Set> now = found == sets.end() ? std::vector<ScriptBones::Set>() : std::move(found->second);
        if (now == puppet.asked.sets) continue;
        puppet.asked.sets = std::move(now);
        puppet.asked.moved = ++m_revision;
    }
    if (!read.number(count)) return false;
    for (; count > 0; --count) {
        std::array<double, 6> by{};
        Skeleton* const puppet = next(object, bone, flag);
        if (puppet == nullptr || !numbers(by)) return false;
        const auto yieldsOf = [&bones = m_setup.skeletons[puppet->of].bones](std::size_t of) -> const PuppetSwing::Yields& { return bones[of].yields; };
        const PuppetSwing::Yields& yields = yieldsOf(bone);
        ScriptBones& asked = puppet->asked;
        if (flag != 0) {
            if (!yields.resetWith) continue;
            std::erase_if(asked.pushes, [&](const auto& push) { return yieldsOf(push.first).resetWith == yields.resetWith; });
            if (!std::ranges::contains(asked.resets, *yields.resetWith)) asked.resets.push_back(*yields.resetWith);
        } else {
            bool moves = yields.moves && (by[0] != 0 || by[1] != 0 || by[2] != 0);
            for (std::size_t axis = 0; axis < 3; ++axis) moves = moves || (yields.turns[axis] && by[3 + axis] != 0);
            const auto shown = [this](std::size_t field) { return std::get<bool>(m_fields[field].given.value.value_or(m_fields[field].base)); };
            if (!moves || (yields.byAnimation && std::ranges::none_of(puppet->shows, shown))) continue;
            ScriptBones::Push& push = asked.pushes[bone];
            for (std::size_t axis = 0; axis < 3; ++axis) push.way[axis] += by[axis], push.turn[axis] += by[3 + axis];
        }
        asked.moved = ++m_revision;
    }
    return true;
}

bool SceneScripts::take(std::string_view answer)
{
    const std::uint64_t before = m_revision;
    // Whether this answer gives it a value, for each field with an animation; empty while it gives none.
    std::vector<bool> given;
    Reader read(answer);
    double next = 0;
    std::uint8_t scriptsRead = 0;
    std::uint32_t count = 0;
    if (!read.number(next) || !read.number(scriptsRead) || !read.number(count)) return false;
    for (; count > 0; --count) {
        std::uint32_t index = 0;
        std::uint8_t type = 0;
        if (!read.number(index) || !read.number(type) || index >= m_fields.size()) return false;
        Field& field = m_fields[index];
        if (ScriptType(type) == ScriptType::None) {
            give(field, std::nullopt);
            continue;
        }
        if (ScriptType(type) != field.type) return false;
        ScriptValue value;
        if (ScriptType(type) == ScriptType::Text) {
            std::string_view text;
            if (!read.text(text, kMaxScriptTextBytes)) return false;
            value = std::string(text);
        } else {
            Numbers numbers;
            numbers.count = std::max<std::uint8_t>(type, 1);
            for (std::size_t i = 0; i < numbers.count; ++i) {
                if (!read.number(numbers.values[i]) || !std::isfinite(numbers.values[i])) return false;
                if (field.degrees) numbers.values[i] /= kDegrees;
            }
            if (ScriptType(type) == ScriptType::Bool) {
                value = numbers.values[0] != 0;
            } else {
                value = numbers;
            }
        }
        give(field, std::move(value));
        if (field.run) {
            given.resize(m_fields.size());
            given[index] = true;
        }
    }
    if (!read.number(count)) return false;
    for (; count > 0; --count) {
        std::uint32_t index = 0;
        std::uint8_t playing = 0;
        Playback said;
        if (!read.number(index) || !read.number(playing) || !read.number(said.from) || !read.number(said.at) || !read.number(said.rate)) return false;
        if (index >= m_runs.size()) return false;
        Run& run = m_runs[index];
        said.playing = (playing & kScriptRunPlays) != 0;
        said.once = (playing & kScriptRunOnce) != 0;
        // Written so that what is no number is refused too.
        const bool speed = run.video ? said.rate >= 0 && said.rate <= kMaxVideoRate : std::abs(said.rate) <= kMaxPlaybackRate;
        const bool possible = said.from >= 0 && said.from <= run.track.period() && said.at >= 0 && said.at <= m_time && speed;
        if (!possible) return false;
        if (said != run.said.playback) run.said = {said, ++m_revision};
    }
    if (!read.number(count)) return false;
    for (; count > 0; --count) {
        std::uint32_t index = 0;
        std::uint8_t playing = 0;
        ParticleRun said;
        if (!read.number(index) || !read.number(playing) || !read.number(said.clears) || !read.number(said.asked)) return false;
        if (index >= m_systems.size()) return false;
        said.playing = playing != 0;
        System& system = m_systems[index];
        system.toldFinished = false;
        if (said != system.said.run) system.said = {said, ++m_revision};
    }
    if (!read.number(count)) return false;
    for (; count > 0; --count) {
        std::uint32_t index = 0;
        std::uint8_t phase = 0;
        SoundRun said;
        if (!read.number(index) || !read.number(phase) || !read.number(said.starts)) return false;
        if (index >= m_sounds.size() || phase > std::uint8_t(SoundRun::Phase::Stopped)) return false;
        said.phase = SoundRun::Phase(phase);
        Sound& sound = m_sounds[index];
        // What begins anew sounds until said otherwise, as the scripts take it too.
        if (said.starts != sound.said.starts) {
            sound.stands = SoundStands::Sounds;
            sound.told = true;
        }
        sound.said = said;
    }
    if (!takeBones(read)) return false;
    std::uint32_t notes = 0;
    if (!read.number(notes)) return false;
    for (; notes > 0; --notes) {
        std::uint8_t kind = 0;
        std::int32_t script = 0;
        std::string_view text;
        if (!read.number(kind) || !read.number(script) || !read.text(text, kMaxScriptNoteBytes)) return false;
        if (kind >= std::uint8_t(ScriptNote::Kind::Process) || script < -1 || script >= std::int64_t(m_fields.size())) return false;
        note(ScriptNote::Kind(kind), script < 0 ? std::nullopt : std::optional(std::size_t(script)), text);
    }
    std::uint32_t members = 0;
    if (!read.number(members) || members > MembersTold::kMost) return false;
    for (; members > 0; --members) {
        std::int32_t script = 0;
        std::uint8_t object = 0;
        std::string_view name;
        if (!read.number(script) || !read.number(object) || !read.text(name, kMaxScriptMemberBytes)) return false;
        // Only of a field that has a script, or had one.
        if (script < 0 || script >= std::int64_t(m_fields.size()) || m_fields[std::size_t(script)].place.file.empty() || object >= std::uint8_t(ScriptObject::Count)) return false;
        noteAsked(std::size_t(script), ScriptObject(object), name);
    }
    std::array<std::vector<ScriptStore::Change>, kScriptLocations> stored;
    std::uint32_t changes = 0;
    if (!read.number(changes)) return false;
    for (; changes > 0; --changes) {
        std::uint8_t location = 0;
        std::uint8_t holds = 0;
        std::string_view name;
        std::string_view text;
        if (!read.number(location) || !read.text(name, kMaxScriptStoredBytes) || !read.number(holds)) return false;
        if (holds != 0 && !read.text(text, kMaxScriptStoredBytes)) return false;
        if (location >= stored.size() || stored[location].size() >= 2 * kMaxScriptStoredNames || !isValidUtf8(name) || !isValidUtf8(text)) return false;
        stored[location].push_back({std::string(name), holds != 0 ? std::optional<std::string>(text) : std::nullopt});
    }
    if (!read.atEnd()) return false;
    bool storageFull = (scriptsRead & kScriptStorageFull) != 0;
    for (std::size_t i = 0; i < stored.size(); ++i) {
        if (!stored[i].empty() && !m_stores[i]->take(std::move(stored[i]), m_knownStores[i])) storageFull = true;
    }
    if (storageFull && !std::exchange(m_saidStorageFull, true)) {
        note(ScriptNote::Kind::Process, std::nullopt,
             std::format("localStorage is full and a script's set() is refused: each of its two locations holds {} bytes of values, as many of names, and {} names",
                         kMaxScriptStoredBytes, kMaxScriptStoredNames));
    }
    double soonest = next >= 0 ? next : kSceneEnd;
    for (std::size_t i = 0; i < m_fields.size(); ++i) {
        Field& field = m_fields[i];
        if (field.run && m_runs[*field.run].said.moved > before) animationMoved(field, i < given.size() && given[i]);
        if (field.given.value && !field.constant) soonest = std::min(soonest, field.baseUntil);
    }
    m_next = sceneMoment(soonest);
    m_screenRead = m_screenRead || (scriptsRead & kScriptReadScreen) != 0;
    followPointer((scriptsRead & kScriptReadPointer) != 0);
    m_shownMedia = m_askedMedia;
    if (++m_answers == 1) {
        for (Field& field : m_fields) {
            if (!field.given.value && std::holds_alternative<std::string>(field.base)) field.given.moved = ++m_revision;
        }
    }
    return true;
}

std::optional<double> SceneScripts::nextMoment() const
{
    return m_next && m_nextSecond ? std::min(*m_next, *m_nextSecond) : m_next ? m_next : m_nextSecond;
}

bool SceneScripts::due(double seconds) const
{
    const std::optional<double> next = nextMoment();
    return mustTell() || pointerDue(seconds) || (m_toHear && (m_clock != SceneClock::Running || seconds > m_time)) ||
           (next && seconds >= *next && (m_clock == SceneClock::Resumed || seconds > m_time));
}

std::optional<double> SceneScripts::nextChange() const
{
    if (m_ended) return std::nullopt;
    return pending() || owes() ? std::optional(m_time) : nextMoment();
}

void SceneScripts::collect()
{
    if (pending()) receive(Clock::now());
}

void SceneScripts::update(double seconds, std::chrono::milliseconds wait)
{
    seconds = std::max(seconds, m_time);
    const Clock::time_point deadline = Clock::now() + wait;
    while (!m_ended) {
        if (!pending()) {
            if (!due(seconds) && m_process) break;
            if (!m_process && !launch()) break;
            ask(seconds);
        }
        if (receive(deadline) == Reply::Late) break;
    }
}

// ---- languages ---------------------------------------------------------------------------------------

std::string sceneLanguage(std::string_view locale)
{
    // The codes the script reference lists; the first of a language stands for its other countries.
    static constexpr std::string_view kCodes[] = {
        "ar-sa", "be-by", "bg-bg", "cs-cz", "da-dk", "de-de", "el-gr", "en-us", "es-419", "es-es", "fa-ir", "fi-fi", "fil-ph",
        "fr-fr", "he-il", "hu-hu", "id-id", "it-it", "ja-jp", "ko-kr", "lt-lt", "ms-my", "nb-no", "nl-nl", "pl-pl", "pt-pt",
        "pt-br", "ro-ro", "ru-ru", "sk-sk", "sl-si", "sv-se", "th-th", "tr-tr", "uk-ua", "vi-vn", "zh-chs", "zh-cht"};
    std::string code(locale.substr(0, locale.find_first_of(".@")));
    for (char& c : code) c = c == '_' ? '-' : char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (std::ranges::contains(kCodes, std::string_view(code))) return code;
    std::string_view language = std::string_view(code).substr(0, code.find('-'));
    if (language == "zh") return std::ranges::any_of(std::array{"tw", "hk", "mo", "hant"}, [&](const char* part) { return code.contains(part); }) ? "zh-cht" : "zh-chs";
    if (language == "no" || language == "nn") language = "nb";
    if (language == "tl") language = "fil";
    for (const std::string_view known : kCodes) {
        if (!language.empty() && known.substr(0, known.find('-')) == language) return std::string(known);
    }
    return "en-us";
}

std::string userLanguage()
{
    for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        if (const char* value = std::getenv(name); value != nullptr && *value != '\0') return sceneLanguage(value);
    }
    return "en-us";
}

} // namespace wallpaperx::we
