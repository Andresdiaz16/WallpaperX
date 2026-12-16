// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_scripts.h"

#include "script_protocol.h"
#include "daemon/log_escape.h"
#include "daemon/we_compat/byte_cursor.h"
#include "daemon/we_compat/helper_process.h"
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

const Animation* animationOf(const Source& source)
{
    if (const auto* bound = std::get_if<BoundAndAnimated>(&source)) return &bound->animation;
    return std::get_if<Animation>(&source);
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

// Reads an answer's fields in turn, in this machine's order; false for one that is not there.
class Reader {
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

} // namespace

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
        const auto layer = [&](const char* name, const auto& field) { visit(ScriptTarget{.owner = Owner::Layer, .object = i, .name = name}, field); };
        if (look != nullptr) layer("alpha", look->alpha);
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
            for (const auto& [name, field] : particles->overrides) {
                visit(ScriptTarget{.owner = Owner::ParticleInstance, .object = i, .name = name}, field);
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
        layer("origin", object.origin);
        if (text != nullptr) layer("padding", text->padding);
        layer("parallaxDepth", object.parallaxDepth);
        if (text != nullptr) layer("pointsize", text->pointSize);
        layer("scale", object.scale);
        if (text != nullptr) {
            layer("text", text->words);
            layer("verticalalign", text->vertical);
        }
        layer("visible", object.visible);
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
    const std::string layer = std::format("layer {}'s ", field.object);
    switch (field.owner) {
    case Owner::Scene: return "the scene's " + field.name;
    case Owner::Layer: return layer + field.name;
    case Owner::Effect:
    case Owner::Material: return std::format("{}effect {}'s {}", layer, field.item, field.name);
    case Owner::AnimationLayer: return std::format("{}animation {}'s {}", layer, field.item, field.name);
    case Owner::ParticleInstance: return layer + "particles' " + field.name;
    }
    return layer + field.name;
}

std::string SceneScripts::layersJson(const Scene& scene, const Setup& setup)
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
        if (const auto* sound = std::get_if<SoundObject>(&object.content)) layer["silent"] = sound->startSilent;

        layer["effects"] = Json::array();
        layer["animationLayers"] = Json::array();
        const ImageObject* look = lookOf(object);
        if (look == nullptr) {
            // One that does not read still answers as what it is.
            layer["alignment"] = "center";
            continue;
        }
        for (const EffectInstance& effect : look->effects) layer["effects"].push_back({{"name", effect.name}, {"materials", materialsOf(scene, effect)}});
        for (const AnimationLayer& animation : look->animationLayers) layer["animationLayers"].push_back(animation.name);
        layer["alignment"] = alignmentName(look->alignment);

        std::optional<Vec2> size = i < setup.sizes.size() ? setup.sizes[i] : std::nullopt;
        if (!size && look->size) size = look->size->value;
        if (const auto model = scene.models.find(look->model); !size && model != scene.models.end()) {
            size = model->second.fullscreen || model->second.projectLayer ? std::optional(setup.canvas) : model->second.size;
        }
        if (size) layer["size"] = *size;
    }
    return dumped(layers);
}

SceneScripts::SceneScripts(const Scene& scene, std::span<const Setting> settings, Setup setup)
    : m_setup(std::move(setup)), m_layers(layersJson(scene, m_setup)), m_settings(settings)
{
    eachField(scene, [this]<class T>(ScriptTarget target, const wallpaperx::we::Field<T>& written) {
        Field field{.source = Resolved<T>(withoutScripts(written), m_settings)};
        field.degrees = target.owner == Owner::Layer && target.name == "angles";
        field.constant = fixed(written);
        std::tie(field.script, field.properties) = scriptOf(written);
        field.base = baseOf(field, 0);
        field.type = typeOf(field.base);
        if constexpr (std::is_same_v<T, Constant>) {
            if (!written.value.empty()) field.type = typeOf(numbersOf(written.value));
        }
        m_targets.push_back(std::move(target));
        m_fields.push_back(std::move(field));
    });
}

SceneScripts::~SceneScripts() = default;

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
    ScriptValue now = baseOf(field, seconds);
    if (same(now, field.base)) return false;
    field.base = std::move(now);
    return true;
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

void SceneScripts::resize(Vec2 screen)
{
    if (screen == m_setup.screen) return;
    m_setup.screen = screen;
    m_resized = true;
}

std::vector<ScriptNote> SceneScripts::takeNotes() { return std::exchange(m_notes, {}); }

void SceneScripts::note(ScriptNote::Kind kind, std::optional<std::size_t> target, std::string_view text)
{
    // A caller that never takes them, or a process that floods them, holds no more than this.
    constexpr std::size_t kMost = 256;
    std::string clean = sanitizeForLog(text, kMaxScriptNoteBytes, LogFraming::Bare);
    const auto once = [](std::vector<std::string>& list, const std::string& what) {
        if (list.size() < kMost && !std::ranges::contains(list, what)) list.push_back(what);
    };
    if (kind == ScriptNote::Kind::Missing) once(m_missing, clean);
    if (target && (kind == ScriptNote::Kind::Failed || kind == ScriptNote::Kind::Broken || kind == ScriptNote::Kind::Stopped)) {
        Field& field = m_fields[*target];
        if (kind == ScriptNote::Kind::Stopped) once(m_stopped, nameOf(*target));
        if (!spoke(*target) && !std::exchange(field.failed, true)) field.given.moved = ++m_revision;
        if (kind != ScriptNote::Kind::Failed) field.script.clear();
    }
    if (m_notes.size() < kMost) m_notes.push_back({kind, target, std::move(clean)});
}

void SceneScripts::giveUp()
{
    m_ended = true;
    for (Field& field : m_fields) {
        if (!field.constant) give(field, std::nullopt);
    }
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
    const auto started = startHelper(m_setup.program, "wallpaperx-scene-scripts", std::move(theirs), std::move(page), environment);
    if (!started) return broken(started.error().what, started.error().error);
    process->pid = *started;
    m_process = std::move(process);
    ++m_processes;
    m_started = false;
    return true;
}

void SceneScripts::lose(std::string_view why)
{
    const int status = m_process->end();
    // The process wrote it, so it is only ever an index.
    const std::uint32_t running = static_cast<std::atomic<std::uint32_t>*>(m_process->page)->load(std::memory_order_relaxed);
    m_process.reset();
    m_asked.reset();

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

std::string SceneScripts::startMessage()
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
        const Source& source = std::visit([](const auto& resolved) -> const Source& { return resolved.field().source; }, field.source);
        if (const Animation* animation = animationOf(source)) {
            written["timeline"] = {{"name", animation->name}, {"fps", animation->fps}, {"frameCount", animation->length}, {"playing", !animation->startPaused}};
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
    Json settings = Json::object();
    for (const SettingValues::Held& setting : m_settings.all()) {
        // One only bound to is held without a value.
        if (!std::holds_alternative<std::monostate>(setting.value)) settings[setting.name] = jsonOf(setting.value);
    }
    const Json rest{{"canvas", m_setup.canvas}, {"fields", std::move(fields)}, {"given", std::move(given)}};
    const Json message{{"screen", m_setup.screen}, {"settings", std::move(settings)}, {"language", m_setup.language}, {"scene", rest}};
    // The layers are JSON already.
    std::string out = dumped(message);
    out.resize(out.size() - 2);
    return out + ",\"layers\":" + m_layers + "}}";
}

std::string SceneScripts::changeMessage(double seconds)
{
    Json message;
    for (std::size_t i = 0; i < m_fields.size(); ++i) {
        if (follow(m_fields[i], seconds)) message["values"].push_back(Json::array({i, jsonOf(asTold(i))}));
    }
    if (m_resized) message["screen"] = m_setup.screen;
    for (const std::size_t index : m_changedSettings) message["settings"][m_settings.at(index).name] = jsonOf(m_settings.at(index).value);
    return message.is_null() ? std::string() : dumped(message);
}

void SceneScripts::ask(double seconds)
{
    if (!m_started) {
        for (Field& field : m_fields) follow(field, seconds);
    }
    const std::string message = m_started ? changeMessage(seconds) : startMessage();
    const auto size = std::uint32_t(sizeof seconds + message.size());
    m_out.assign(reinterpret_cast<const char*>(&size), sizeof size);
    m_out.append(reinterpret_cast<const char*>(&seconds), sizeof seconds);
    m_out += message;
    m_sent = 0;
    m_in.clear();
    m_started = true;
    m_changedSettings.clear();
    m_resized = false;
    m_asked = Asked{Clock::now()};
    m_time = seconds;
    m_timeAgain = false;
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

bool SceneScripts::take(std::string_view answer)
{
    Reader read(answer);
    double next = 0;
    std::uint8_t screenRead = 0;
    std::uint32_t count = 0;
    if (!read.number(next) || !read.number(screenRead) || !read.number(count)) return false;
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
    }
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
    if (!read.atEnd()) return false;
    double soonest = next >= 0 ? next : kSceneEnd;
    for (const Field& field : m_fields) {
        if (field.given.value && !field.constant) soonest = std::min(soonest, field.baseUntil);
    }
    m_next = sceneMoment(soonest);
    m_screenRead = m_screenRead || screenRead != 0;
    if (++m_answers == 1) {
        for (Field& field : m_fields) {
            if (!field.given.value && std::holds_alternative<std::string>(field.base)) field.given.moved = ++m_revision;
        }
    }
    return true;
}

bool SceneScripts::due(double seconds) const
{
    return owes() || (m_next && seconds >= *m_next && (m_timeAgain || seconds > m_time));
}

std::optional<double> SceneScripts::nextChange() const
{
    if (m_ended) return std::nullopt;
    return pending() || owes() ? std::optional(m_time) : m_next;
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
