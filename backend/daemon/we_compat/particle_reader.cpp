// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_reader.h"

#include "package_name.h"
#include "we_numbers.h"
#include "daemon/log_escape.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <iterator>
#include <limits>
#include <utility>

namespace wallpaperx::we {

namespace {

using Json = nlohmann::ordered_json;

// Within these every place, size and time worked out from the file is finite.
constexpr double kMost = 1e6;
constexpr double kMostSeconds = 86400;
constexpr double kMostRate = 1e5;
constexpr double kTurn = 6.283185307179586;
// Of what one system leaves out, for a file made to write a great many keys.
constexpr std::size_t kMostLeftOut = 16;

// The bits of a system's "flags" (INFERRED from which stock systems carry them: trails and splashes; lightning and ash,
// whose frames are pictures apart; leaves, snow and rain with a depth).
constexpr std::int64_t kWorldSpace = 1;
constexpr std::int64_t kFramesApart = 2;
constexpr std::int64_t kPerspective = 4;

// The bit known of an emitter's (INFERRED: just the stock ones that are given periods have it), a movement's and a control point's.
constexpr std::int64_t kPeriodic = 4;
constexpr std::int64_t kWorldGravity = 1;
constexpr std::int64_t kFollowsPointer = 1;

// One object of the file. It remembers what of it was read, so what a file writes and nothing here uses can be listed.
class Module {
public:
    explicit Module(const Json& json) : m_json(&json) {}

    // As written plainly, or what it is given beside a setting; null when there is none. For whoever makes something of every
    // form it may have: it counts as read.
    const Json& member(const char* key)
    {
        m_read.push_back(key);
        return find(key);
    }

    double number(const char* key, double otherwise, double least = -kMost, double most = kMost)
    {
        const Json& value = find(key);
        std::array<double, 1> read{std::numeric_limits<double>::quiet_NaN()};
        if (value.is_number()) read[0] = value.get<double>();
        if (value.is_string()) read = numberArray<1>(value.get_ref<const std::string&>()).value_or(read);
        if (!std::isfinite(read[0])) return otherwise;
        m_read.push_back(key);
        return std::clamp(read[0], least, most);
    }

    // One to three numbers; axes past them are 0. One written as a number, not as text, is axis `alone`'s.
    ParticleVec vec(const char* key, ParticleVec otherwise, std::size_t alone = 0)
    {
        const Json& value = find(key);
        ParticleVec read{};
        if (value.is_number()) {
            read[alone] = value.get<double>();
        } else if (!value.is_string() || !readNumbers(value.get_ref<const std::string&>(), read)) {
            return otherwise;
        }
        m_read.push_back(key);
        for (double& axis : read) axis = std::isfinite(axis) ? std::clamp(axis, -kMost, kMost) : 0;
        return read;
    }

    std::int64_t whole(const char* key) { return std::int64_t(number(key, 0, 0, 4294967295.0)); }

    std::string text(const char* key)
    {
        const Json& value = find(key);
        if (!value.is_string() || value.get_ref<const std::string&>().size() > kMaxPackageNameBytes) return {};
        m_read.push_back(key);
        return value.get<std::string>();
    }

    // To be shown; `unnamed` for one without.
    std::string name(const char* unnamed)
    {
        const std::string read = text("name");
        return read.empty() ? unnamed : sanitizeForLog(read, 64, LogFraming::Bare);
    }

    // Its "flags" but those of `known`, which are not listed.
    std::int64_t flags(std::int64_t known)
    {
        const std::int64_t read = whole("flags");
        m_unknownFlags = read & ~known;
        return read;
    }

    // Each key that could change the picture and was not read, and the flags not known, as a phrase after `owner`: "a sprite's
    // flags 1". One that is off, 0 or empty changes nothing. One read is drawn as written, so where a setting, an animation or a
    // script would change it, it is among them: "an emitter's changing rate". Until `each` answers false.
    template <class Each> void eachUnread(std::string_view owner, Each&& each) const
    {
        if (m_unknownFlags != 0 && !each(std::format("{} flags {}", owner, m_unknownFlags))) return;
        for (const auto& [key, written] : m_json->items()) {
            // The editor's own.
            if (key == "id" || key == "name") continue;
            const bool changes = driven(written);
            const bool read = std::ranges::contains(m_read, std::string_view(key)) || (m_soundAsked && key.starts_with(kSoundKeys));
            if (!changes && (read || off(plain(written)))) continue;
            if (!each(std::format("{} {}{}", owner, changes ? "changing " : "", sanitizeForLog(key, 64, LogFraming::Bare)))) return;
        }
    }

    // Whether it is set to follow the sound; its keys for that count as asked for. INFERRED: the mode switches it on, as the
    // install's shaders' does, and the others say how.
    bool followsSound()
    {
        m_soundAsked = true;
        return !off(member("audioprocessingmode"));
    }

    static bool off(const Json& value)
    {
        if (value.is_boolean()) return !value.get<bool>();
        if (value.is_number()) return value.get<double>() == 0;
        if (!value.is_string()) return value.empty();
        const auto& written = value.get_ref<const std::string&>();
        const auto numbers = numberList(written, 4);
        return written.empty() || (numbers && std::ranges::all_of(*numbers, [](double n) { return n == 0; }));
    }

private:
    static inline const Json kNull;
    static constexpr std::string_view kSoundKeys = "audioprocessing";

    const Json& find(const char* key) const
    {
        const auto it = m_json->find(key);
        return it != m_json->end() ? plain(*it) : kNull;
    }
    // An object without a value stays as it is, which no reader above takes.
    static const Json& plain(const Json& written)
    {
        const Json* found = &written;
        while (found->is_object()) {
            const auto inside = found->find("value");
            if (inside == found->end()) break;
            found = &*inside;
        }
        return *found;
    }
    static bool driven(const Json& written)
    {
        const auto within = [](const Json& object, const char* key) {
            const auto it = object.find(key);
            return it != object.end() ? &*it : nullptr;
        };
        for (const Json* at = &written; at != nullptr && at->is_object(); at = within(*at, "value")) {
            for (const char* source : {"user", "animation", "script"}) {
                if (const Json* by = within(*at, source); by != nullptr && !by->is_null()) return true;
            }
        }
        return false;
    }

    const Json* m_json;
    // Of the literals the reader asks by, so short whatever the file holds.
    std::vector<std::string_view> m_read;
    bool m_soundAsked = false;
    std::int64_t m_unknownFlags = 0;
};

ParticleVec cross(const ParticleVec& a, const ParticleVec& b)
{
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

double length(const ParticleVec& v) { return std::hypot(v[0], v[1], v[2]); }

ParticleVec normalized(const ParticleVec& v)
{
    const double l = length(v);
    return {v[0] / l, v[1] / l, v[2] / l};
}

// Whether an operator that is not run would carry particles away from where they start; any other only slows, holds or changes
// them.
bool carries(Module& module, const std::string& name)
{
    if (name == "remapvalue") {
        const std::string output = module.text("output");
        return output == "velocity" || output == "speed" || output == "position";
    }
    static constexpr std::string_view kCarry[] = {"turbulence", "vortex", "controlpointattract", "boids", "movementpath", "forcepath",
                                                  "maintaindistance"};
    return std::ranges::any_of(kCarry, [&](std::string_view known) { return name.starts_with(known); });
}

class Reader {
public:
    explicit Reader(const Json& file) : m_file(file) {}

    ParticleSystem read()
    {
        Module top(m_file);
        m_out.material = top.text("material");
        const double most = top.number("maxcount", -1, -1, 4294967295.0);
        if (most < 0) hide("it does not say how many particles it holds");
        m_out.maxCount = std::uint32_t(std::max(most, 0.0));
        m_out.startTime = top.number("starttime", 0, 0, kMostSeconds);
        m_out.sequenceMultiplier = top.number("sequencemultiplier", 1, 0, 1000);
        const std::int64_t flags = top.flags(kWorldSpace | kFramesApart | kPerspective);
        m_out.worldSpace = flags & kWorldSpace;
        m_out.perspective = flags & kPerspective;
        const std::string mode = top.text("animationmode");
        if (mode == "randomframe") {
            m_out.sheet = ParticleSystem::Sheet::RandomFrame;
        } else if (!mode.empty() && mode != "sequence") {
            leaveOut("animationmode " + sanitizeForLog(mode, 64, LogFraming::Bare));
        }
        m_out.blendFrames = m_out.sheet == ParticleSystem::Sheet::Sequence && !(flags & kFramesApart);

        const auto each = [&](const char* key, void (Reader::*read)(Module&), std::size_t most = kMaxParticleModules) {
            const Json& list = top.member(key);
            bool cut = !list.is_array() && !Module::off(list);
            std::size_t taken = 0;
            for (std::size_t i = 0; list.is_array() && i < list.size(); ++i) {
                const Json& written = list[i];
                if (written.empty()) continue;
                if (taken == most || !written.is_object()) {
                    cut = true;
                    continue;
                }
                ++taken;
                Module module(written);
                (this->*read)(module);
            }
            if (cut) leaveOut(std::format("part of its {} list", key));
        };
        each("controlpoint", &Reader::controlPoint);
        each("emitter", &Reader::emitter);
        each("initializer", &Reader::initializer, kMaxParticleSteps);
        each("operator", &Reader::particleOperator, kMaxParticleSteps);
        each("renderer", &Reader::renderer);
        each("children", &Reader::child);
        listUnread(top, "the system's");
        settle();
        return std::move(m_out);
    }

private:
    // Whether there is room for more.
    bool leaveOut(std::string part)
    {
        if (m_out.leftOut.size() <= kMostLeftOut && !std::ranges::contains(m_out.leftOut, part)) {
            m_out.leftOut.push_back(m_out.leftOut.size() < kMostLeftOut ? std::move(part) : "more");
        }
        return m_out.leftOut.size() <= kMostLeftOut;
    }
    void hide(std::string why)
    {
        if (m_out.hidden.empty()) m_out.hidden = std::move(why);
    }
    void listUnread(const Module& module, std::string_view owner)
    {
        module.eachUnread(owner, [this](std::string part) { return leaveOut(std::move(part)); });
    }

    // A part of the motion not run, which would have carried a particle `reach` units a second, about.
    void still(std::string part, double reach)
    {
        if (reach > m_missingSpeed) {
            m_missingSpeed = reach;
            m_missing = part;
        }
        leaveOut(std::move(part));
    }

    void controlPoint(Module& point)
    {
        const std::int64_t id = point.whole("id");
        if (id >= std::int64_t(m_points.size())) return;
        ControlPoint& out = m_points[std::size_t(id)];
        m_out.controlPoints[std::size_t(id)] = point.vec("offset", {});
        out.pointer = (point.flags(kFollowsPointer) & kFollowsPointer) != 0 || !Module::off(point.member("locktopointer"));
        out.module = point;
    }

    // The control point `id` an emitter starts from. What is not known of a point matters only here: what else would go by one is
    // not run.
    std::optional<std::size_t> startingPoint(std::int64_t id)
    {
        if (id >= std::int64_t(m_points.size())) {
            leaveOut(std::format("control point {}", id));
            return std::nullopt;
        }
        const ControlPoint& point = m_points[std::size_t(id)];
        if (point.pointer) hide("it follows the pointer");
        if (point.module) listUnread(*point.module, std::format("control point {}'s", id));
        return std::size_t(id);
    }

    void emitter(Module& module)
    {
        ParticleEmitter out;
        const std::string name = module.name("unnamed");
        if (name == "boxrandom") {
            out.shape = ParticleEmitter::Shape::Box;
        } else if (name != "sphererandom") {
            leaveOut(name + " emitter");
            return;
        }
        const bool box = out.shape == ParticleEmitter::Shape::Box;
        out.rate = module.number("rate", out.rate, 0, kMostRate);
        out.instantaneous = std::uint32_t(std::min<std::int64_t>(module.whole("instantaneous"), kMaxLiveParticles));
        out.origin = module.vec("origin", {});
        out.controlPoint = startingPoint(module.whole("controlpoint"));
        out.directions = module.vec("directions", out.directions);
        const auto distance = [&](const char* key, const ParticleVec& otherwise) {
            if (box) return module.vec(key, otherwise);
            const double one = module.number(key, otherwise[0]);
            return ParticleVec{one, one, one};
        };
        out.distanceMin = distance("distancemin", out.distanceMin);
        out.distanceMax = distance("distancemax", out.distanceMax);
        const ParticleVec sign = module.vec("sign", {});
        for (std::size_t axis = 0; axis < 3; ++axis) out.sign[axis] = sign[axis] > 0 ? 1 : sign[axis] < 0 ? -1 : 0;
        out.speedMin = module.number("speedmin", 0);
        out.speedMax = module.number("speedmax", 0);
        out.duration = module.number("duration", 0, 0, kMostSeconds);
        const auto seconds = [&](const char* key) { return module.number(key, 0, 0, kMostSeconds); };
        const ParticleEmitter::Periodic periodic{seconds("minperiodicdelay"), seconds("maxperiodicdelay"), seconds("minperiodicduration"),
                                                 seconds("maxperiodicduration")};
        if (periodic.delayMax > 0 || periodic.delayMin > 0) out.periodic = periodic;
        const bool saidPeriodic = (module.flags(kPeriodic) & kPeriodic) != 0;
        if (saidPeriodic != out.periodic.has_value()) leaveOut("an emitter's periods");
        if (module.followsSound()) leaveOut("an emitter that follows the sound");
        listUnread(module, "an emitter's");
        for (std::size_t axis = 0; axis < 3; ++axis) {
            m_spread = std::max(m_spread, std::abs(out.directions[axis] * out.distanceMax[axis]));
            m_ownSpeed = std::max(m_ownSpeed, std::abs(out.directions[axis]) * std::max(std::abs(out.speedMin), std::abs(out.speedMax)));
        }
        m_out.emitters.push_back(std::move(out));
    }

    void initializer(Module& module)
    {
        using Kind = ParticleInitializer::Kind;
        struct Known {
            const char* name;
            Kind kind;
            ParticleVec min;
            ParticleVec max;
        };
        // What a file leaves out. That of alpharandom, and a colour's max, are what re-saved copies of stock systems leave out;
        // the rest is INFERRED.
        static const Known kKnown[] = {
            {"lifetimerandom", Kind::Lifetime, {1, 0, 0}, {1, 0, 0}},
            {"sizerandom", Kind::Size, {0, 0, 0}, {20, 0, 0}},
            {"colorrandom", Kind::Color, {0, 0, 0}, {255, 255, 255}},
            {"alpharandom", Kind::Alpha, {0.05, 0, 0}, {1, 0, 0}},
            {"velocityrandom", Kind::Velocity, {-32, -32, 0}, {32, 32, 0}},
            {"rotationrandom", Kind::Rotation, {0, 0, 0}, {0, 0, kTurn}},
            {"angularvelocityrandom", Kind::AngularVelocity, {0, 0, -5}, {0, 0, 5}},
        };
        const std::string name = module.name("unnamed initializer");
        const auto known = std::ranges::find_if(kKnown, [&](const Known& k) { return name == k.name; });
        if (known == std::end(kKnown)) {
            // Ways of placing particles, which they would look wrong without.
            if (name.starts_with("mapsequence") || name == "positionoffsetrandom") hide("its " + name + " initializer");
            const double reach = name == "turbulentvelocityrandom" ? module.number("speedmax", 250) : 0;
            still(name, std::abs(reach));
            return;
        }
        // A turn written as one number is about z (INFERRED from the stock light shafts).
        const std::size_t alone = known->kind == Kind::Rotation || known->kind == Kind::AngularVelocity ? 2 : 0;
        ParticleInitializer out{known->kind, module.vec("min", known->min, alone), module.vec("max", known->max, alone),
                                module.number("exponent", 1, 0.001, 1000)};
        settleModule(module, name);
        if (out.kind == Kind::Lifetime) {
            for (ParticleVec* side : {&out.min, &out.max}) (*side)[0] = std::clamp((*side)[0], 0.0, kMostSeconds);
        }
        // The last one is what they are given.
        if (out.kind == Kind::Size) m_width = std::max(std::abs(out.min[0]), std::abs(out.max[0])) / 2;
        if (out.kind == Kind::Velocity) m_ownSpeed = std::max({m_ownSpeed, length(out.min), length(out.max)});
        m_out.initializers.push_back(out);
    }

    void particleOperator(Module& module)
    {
        const std::string name = module.name("unnamed operator");
        const auto change = [&](ParticleChange::Of of, const ParticleVec& to) {
            ParticleChange out{of, module.number("starttime", 0), module.number("endtime", 1), module.vec("startvalue", {1, 1, 1}),
                               module.vec("endvalue", to)};
            m_out.operators.emplace_back(out);
        };
        const auto swing = [&](ParticleSwing out) {
            out.frequencyMin = module.number("frequencymin", out.frequencyMin);
            out.frequencyMax = module.number("frequencymax", out.frequencyMax);
            out.scaleMin = module.number("scalemin", out.scaleMin);
            out.scaleMax = module.number("scalemax", out.scaleMax);
            out.phaseMin = module.number("phasemin", out.phaseMin);
            out.phaseMax = module.number("phasemax", out.phaseMax);
            out.mask = module.vec("mask", out.mask);
            m_out.operators.emplace_back(out);
        };
        if (name == "movement") {
            const ParticleMovement out{module.vec("gravity", {}), module.number("drag", 0, 0, 1000), (module.flags(kWorldGravity) & kWorldGravity) != 0};
            m_moves = true;
            m_ownSpeed = std::max(m_ownSpeed, length(out.gravity));
            m_out.operators.emplace_back(out);
        } else if (name == "angularmovement") {
            m_out.operators.emplace_back(ParticleTurning{module.vec("force", {}), module.number("drag", 0, 0, 1000)});
        } else if (name == "alphafade") {
            const ParticleFade fade;
            m_out.operators.emplace_back(ParticleFade{module.number("fadeintime", fade.in), module.number("fadeouttime", fade.out)});
        } else if (name == "alphachange") {
            change(ParticleChange::Of::Alpha, {});
        } else if (name == "sizechange") {
            change(ParticleChange::Of::Size, {});
        } else if (name == "colorchange") {
            change(ParticleChange::Of::Color, {1, 1, 1});
        } else if (name == "oscillatealpha") {
            swing({.of = ParticleSwing::Of::Alpha});
        } else if (name == "oscillatesize") {
            swing({.of = ParticleSwing::Of::Size});
        } else if (name == "oscillateposition") {
            swing({.of = ParticleSwing::Of::Position, .scaleMax = 10});
        } else {
            // One that keeps particles away from the pointer moves none until it comes near.
            const std::int64_t point = module.whole("controlpoint");
            const bool fromPointer = name == "controlpointattract" && point < std::int64_t(m_points.size()) && m_points[std::size_t(point)].pointer;
            still(name, carries(module, name) && !fromPointer ? module.number("speedmax", kMost) : 0);
            return;
        }
        settleModule(module, name);
    }

    void renderer(Module& module)
    {
        const std::string name = module.name("unnamed");
        ++m_renderers;
        if (name != "sprite") {
            leaveOut(name + " renderer");
            m_otherRenderer = name;
            return;
        }
        ParticleSprite out;
        const std::string orientation = module.text("orientation");
        const ParticleVec axis = module.vec("axis", {0, 0, 1});
        if (orientation == "fixed" && length(axis) > 0) {
            // Lies across the axis; one along the view faces it, upright.
            const ParticleVec facing = normalized(axis);
            const ParticleVec aside = cross({0, 1, 0}, facing);
            out.right = length(aside) > 1e-6 ? normalized(aside) : ParticleVec{1, 0, 0};
            out.up = cross(facing, out.right);
        } else if (orientation == "upright" && length(axis) > 0) {
            // Stands along the axis and turns about it to the view; along the view itself there is nothing to stand along.
            const ParticleVec up = normalized(axis);
            const ParticleVec aside = cross(up, {0, 0, 1});
            if (length(aside) > 1e-6) out = {normalized(aside), up};
        } else if (!orientation.empty() && orientation != "screen") {
            leaveOut("orientation " + sanitizeForLog(orientation, 64, LogFraming::Bare));
        }
        (void)module.flags(0);
        listUnread(module, "a sprite's");
        m_out.sprites.push_back(out);
    }

    // One that is run, once read.
    void settleModule(Module& module, const std::string& name)
    {
        if (module.followsSound()) leaveOut(name + " that follows the sound");
        listUnread(module, name + "'s");
    }

    void child(Module& module)
    {
        const std::string file = module.text("name");
        if (file.empty()) {
            leaveOut("a child that names no file");
            return;
        }
        const std::string type = module.text("type");
        if (!type.empty() && type != "static") {
            m_out.eventChildren.push_back(file);
            return;
        }
        // How many of it other particles may set off at once.
        (void)module.member("maxcount");
        if (module.number("probability", 1) != 1) leaveOut("a child's probability");
        (void)module.flags(0);
        m_out.children.push_back({file, {module.vec("origin", {}), module.vec("angles", {}), module.vec("scale", {1, 1, 1})}});
        listUnread(module, "a child's");
    }

    // What is known only of all of it together.
    void settle()
    {
        if (m_renderers == 0) {
            // INFERRED: the stock snow and light shafts that list none are sprites in their later versions.
            m_out.sprites.emplace_back();
        } else if (m_out.sprites.empty()) {
            hide("its " + m_otherRenderer + " renderer");
        }
        if (m_out.emitters.empty()) hide("it has no emitter that is known");
        // Without the missing motion they would lie on one another as a bright spot, where the author's spread out.
        const bool moves = m_moves && m_ownSpeed > 0;
        if (!moves && m_spread < m_width && m_missingSpeed * m_out.longestLife() > m_width) hide("the " + m_missing + " that spreads it");
    }

    const Json& m_file;
    ParticleSystem m_out;
    struct ControlPoint {
        bool pointer = false;
        // For what of it is not read, listed where an emitter starts from it.
        std::optional<Module> module;
    };
    std::array<ControlPoint, kControlPoints> m_points{};
    std::size_t m_renderers = 0;
    std::string m_otherRenderer;
    bool m_moves = false;
    // The widest particle there may be (ParticleLook::width), how far from the emitters' origins they start, how fast its own motion takes them, and how fast
    // what is left out would.
    double m_width = kDefaultParticleSize / 2;
    double m_spread = 0;
    double m_ownSpeed = 0;
    double m_missingSpeed = 0;
    std::string m_missing;
};

// Within what one number of a file may be, as children's places multiply however deep they nest.
PuppetMatrix bounded(PuppetMatrix m)
{
    for (double& v : m) v = std::clamp(v, -kMost, kMost);
    return m;
}

// `without`: the files that have no system, once each.
void place(const ParticleSystems& systems, const std::string& file, const PuppetMatrix& at, std::vector<const std::string*>& above,
           std::vector<PlacedParticles>& out, std::vector<PlacedParticles>& without)
{
    if (std::ranges::any_of(above, [&](const std::string* parent) { return *parent == file; })) return;
    const auto leave = [&](std::string why) {
        if (without.size() > kMaxLayerSystems || std::ranges::contains(without, file, &PlacedParticles::file)) return;
        if (without.size() == kMaxLayerSystems) why = "it and those after it are not drawn either";
        without.push_back({.file = file, .error = std::move(why)});
    };
    if (above.size() >= kMaxParticleDepth) return leave(std::format("it is nested more than {} deep", kMaxParticleDepth));
    const auto read = systems.find(file);
    if (read == systems.end()) return leave("it was not read");
    if (!read->second) return leave(read->second.error());
    if (out.size() >= kMaxLayerSystems) {
        if (out.size() > kMaxLayerSystems) return;
        out.push_back({.file = file, .error = std::format("it and those after it are past the {} systems a layer may have", kMaxLayerSystems)});
        return;
    }
    const std::shared_ptr<const ParticleSystem>& system = *read->second;
    out.push_back({.file = file, .system = system, .error = {}, .place = at});
    above.push_back(&file);
    for (const ParticleChild& child : system->children) {
        place(systems, child.file, bounded(product(at, poseMatrix(child.pose))), above, out, without);
    }
    above.pop_back();
}

} // namespace

double ParticleSystem::longestLife() const
{
    // The last one is what they are given.
    double life = kDefaultParticleLife;
    for (const ParticleInitializer& given : initializers) {
        if (given.kind == ParticleInitializer::Kind::Lifetime) life = std::max(given.min[0], given.max[0]);
    }
    return life;
}

ParticleSystem readParticleSystem(const Json& file) { return Reader(file).read(); }

std::vector<PlacedParticles> placedParticles(const ParticleSystems& systems, const std::string& file)
{
    std::vector<PlacedParticles> out;
    std::vector<PlacedParticles> without;
    std::vector<const std::string*> above;
    place(systems, file, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, above, out, without);
    std::ranges::move(without, std::back_inserter(out));
    return out;
}

} // namespace wallpaperx::we
