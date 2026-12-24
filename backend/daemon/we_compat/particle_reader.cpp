// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_reader.h"

#include "package_name.h"
#include "particle_math.h"
#include "we_numbers.h"
#include "daemon/log_escape.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <iterator>
#include <limits>
#include <numbers>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

namespace wallpaperx::we {

namespace {

using Json = nlohmann::ordered_json;

// Within these every place, size and time worked out from the file is finite.
constexpr double kMost = 1e6;
constexpr double kMostSeconds = kDaySeconds;
constexpr double kMostRate = 1e5;
constexpr double kTurn = 6.283185307179586;
// Of a rope trail: Wallpaper Engine keeps a place of the way no more than once a frame, taken as a 60th of a second, so that its shortest
// trail, whatever the file says, reaches back to the frame before (INFERRED).
constexpr double kTrailStep = 1.0 / 60;
// A trail that fades is laid by places of its own between those kept (ParticleMotion::way()), so it keeps this many at least, as far as a frame
// allows: its bends are not cut short, and its fade is round.
constexpr double kFadeParts = 8;

// The bits of a system's "flags" (INFERRED from which stock systems carry them: trails and splashes; lightning and ash,
// whose frames are pictures apart; leaves, snow and rain with a depth).
constexpr std::int64_t kWorldSpace = 1;
constexpr std::int64_t kFramesApart = 2;
constexpr std::int64_t kPerspective = 4;

// INFERRED: the five switches the documentation lists after perspective, in its order, as the one stock system that has any has all.
constexpr std::int64_t kIgnoresColor = 8;
constexpr std::int64_t kIgnoresCount = 16;
constexpr std::int64_t kIgnoresLifetime = 32;
constexpr std::int64_t kIgnoresSize = 64;
constexpr std::int64_t kIgnoresSpeed = 128;

// The modules' own bits, INFERRED from the stock files that have them beside what the documentation says each switch goes with.
// An emitter's: one particle a frame, as those of ropes have; periods, as just those that give them have.
constexpr std::int64_t kSingly = 2;
constexpr std::int64_t kPeriodic = 4;
// A movement's: the second is on snow that comes to rest on the ground.
constexpr std::int64_t kWorldGravity = 1;
constexpr std::int64_t kGravityOnlyMoving = 2;
// A control point's: a point that is not its system's has none but the last, which only the editor goes by; 8 is by its place
// among the documentation's.
constexpr std::int64_t kAtPointer = 1;
constexpr std::int64_t kInScene = 2;
constexpr std::int64_t kFromParent = 4;
constexpr std::int64_t kRawValue = 8;
constexpr std::int64_t kHidesGizmo = 16;
// A pull's: the first is on unless said, the second by elimination; the third goes with a lift.
constexpr std::int64_t kGentle = 1;
constexpr std::int64_t kDeletes = 2;
constexpr std::int64_t kUnderPointer = 4;
// A vortex's: the first is on a helix, the second took the place of a pull that held particles in; the third by elimination.
constexpr std::int64_t kEndless = 1;
constexpr std::int64_t kKeepsDistance = 2;
constexpr std::int64_t kHoop = 4;
// Those of the line between two control points: a system without spread or speed has the third alone, the arcs the fourth, a
// periodic one the fifth.
constexpr std::int64_t kNarrows = 1;
constexpr std::int64_t kCalms = 2;
constexpr std::int64_t kShrinks = 4;
constexpr std::int64_t kArc = 8;
constexpr std::int64_t kRestarts = 16;
// A sprite's.
constexpr std::int64_t kFacesInScene = 1;
// A remap's: the stock rain on a screen, which stops and goes, has both; one that is to flicker has none, so without flags it has the first.
constexpr std::int64_t kClampsInput = 1;
constexpr std::int64_t kLimitsOutput = 2;
// Of particles that flock.
constexpr std::int64_t kClampsSpeed = 1;
// A wall's, in the documentation's order: the last two are on the stock snow that comes to lie on the ground.
constexpr std::int64_t kAtControlPoint = 1;
constexpr std::int64_t kByEdge = 4;
constexpr std::int64_t kStopsTurning = 8;
// A child's: the stock thunderbolt has the first on those that reach between particles, the second on the glow of each of its periods.
constexpr std::int64_t kPointsAtParticles = 1;
constexpr std::int64_t kRestartsWithPeriods = 2;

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

    // The same, but one written as a number is every axis's.
    ParticleVec same(const char* key, const ParticleVec& otherwise)
    {
        if (!find(key).is_number()) return vec(key, otherwise);
        const double one = number(key, 0);
        return {one, one, one};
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

    bool on(const char* key) { return !isOff(member(key)); }

    // Its "flags"; those not of `known` are listed.
    std::int64_t flags(std::int64_t known, std::int64_t otherwise = 0)
    {
        const std::int64_t read = std::int64_t(number("flags", double(otherwise), 0, 4294967295.0));
        m_unknownFlags = read & ~known;
        return read;
    }

    // Each key that could change the picture and was not read, and the flags not known, as a phrase after `owner`: "a sprite's
    // flags 1". One that is off, 0 or empty changes nothing. One read is drawn as written, so where a setting, an animation or a
    // script would change it, it is among them: "an emitter's changing rate". Until `each` answers false.
    template <class Each> void eachUnread(std::string_view owner, Each&& each) const
    {
        if (m_unknownFlags != 0 && !each(std::format("{} flags {}", owner, m_unknownFlags))) return;
        const bool silent = isOff(find(kSoundMode));
        for (const auto& [key, written] : m_json->items()) {
            // The editor's own.
            if (key == "id" || key == "name") continue;
            const bool changes = isDriven(written);
            const bool read = std::ranges::contains(m_read, std::string_view(key)) || (silent && key.starts_with(kSoundKeys));
            if (!changes && (read || isOff(plainValue(written)))) continue;
            if (!each(std::format("{} {}{}", owner, changes ? "changing " : "", sanitizeForLog(key, 64, LogFraming::Bare)))) return;
        }
    }

    // How it is set to follow the sound. INFERRED: the mode switches it on, as the install's shaders' does, and without it the
    // others count for nothing, in any module. A mode not known is not on, and is listed.
    std::optional<ParticleHearing> hearing()
    {
        const Json& mode = find(kSoundMode);
        if (mode != 1 && mode != 2 && mode != 3) return std::nullopt;
        ParticleHearing out{.side = ParticleHearing::Side(whole(kSoundMode))};
        const ParticleVec bounds = vec("audioprocessingbounds", {out.bounds[0], out.bounds[1], 0});
        out.bounds = {bounds[0], bounds[1]};
        out.exponent = number("audioprocessingexponent", out.exponent, 0, 100);
        out.from = std::size_t(number("audioprocessingfrequencystart", double(out.from), 0, 15));
        out.to = std::max(out.from, std::size_t(number("audioprocessingfrequencyend", double(out.to), 0, 15)));
        return out;
    }

    // The control point `key` names; nothing for one there is not, or for what is no number, which then is not read.
    std::optional<std::size_t> point(const char* key, std::size_t otherwise = 0)
    {
        const double id = number(key, isOff(find(key)) ? double(otherwise) : -1, -kMost, kMost);
        if (id >= 0 && id < double(kControlPoints)) return std::size_t(id);
        if (!m_read.empty() && m_read.back() == key) m_read.pop_back();
        return std::nullopt;
    }

private:
    static inline const Json kNull;
    static constexpr const char* kSoundMode = "audioprocessingmode";
    static constexpr std::string_view kSoundKeys = "audioprocessing";

    const Json& find(const char* key) const
    {
        const auto it = m_json->find(key);
        return it != m_json->end() ? plainValue(*it) : kNull;
    }

    const Json* m_json;
    // Of the literals the reader asks by, so short whatever the file holds.
    std::vector<std::string_view> m_read;
    std::int64_t m_unknownFlags = 0;
};

// What carries a particle: its place set for it, or its speed, which takes it nowhere without a movement.
enum class Carried { Place, Speed };

// The small letters of what a file writes: the spellings INFERRED here are the documentation's words run together.
std::string wordOf(std::string_view written)
{
    std::string out;
    for (const char c : written) {
        if (c >= 'A' && c <= 'Z') out += char(c - 'A' + 'a');
        else if (c >= 'a' && c <= 'z') out += c;
    }
    return out;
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
        const std::int64_t flags = top.flags(kWorldSpace | kFramesApart | kPerspective | kIgnoresColor | kIgnoresCount | kIgnoresLifetime |
                                             kIgnoresSize | kIgnoresSpeed);
        m_out.ignored = {(flags & kIgnoresColor) != 0, (flags & kIgnoresCount) != 0, (flags & kIgnoresLifetime) != 0,
                         (flags & kIgnoresSize) != 0, (flags & kIgnoresSpeed) != 0};
        m_out.worldSpace = flags & kWorldSpace;
        m_out.perspective = flags & kPerspective;
        const std::string mode = top.text("animationmode");
        if (mode == "randomframe") {
            m_out.sheet = ParticleSystem::Sheet::RandomFrame;
        } else if (!mode.empty() && mode != "sequence") {
            leaveOut("animationmode", mode);
        }
        m_out.blendFrames = m_out.sheet == ParticleSystem::Sheet::Sequence && !(flags & kFramesApart);

        // Whether the file lists any.
        const auto each = [&](const char* key, void (Reader::*read)(Module&), std::size_t most = kMaxParticleModules) {
            const Json& list = top.member(key);
            bool cut = !list.is_array() && !isOff(list);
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
            return cut || taken > 0;
        };
        each("controlpoint", &Reader::controlPoint);
        // settle() lists it.
        m_out.astray = each("emitter", &Reader::emitter) && m_out.emitters.empty();
        each("initializer", &Reader::initializer, kMaxParticleSteps);
        each("operator", &Reader::particleOperator, kMaxParticleSteps);
        each("renderer", &Reader::renderer);
        // As the clips of the two stock systems with an empty list show: they are there for what they set off.
        if (const Json& list = top.member("renderer"); list.is_array() && list.empty()) m_out.unseen = true;
        m_leaves = &m_out.childrenLeftOut;
        each("children", &Reader::child);
        m_leaves = &m_out.leftOut;
        listUnread(top, "the system's");
        settle();
        return std::move(m_out);
    }

private:
    // Whether there is room for more.
    bool leaveOut(std::string part)
    {
        return we::leaveOut(*m_leaves, std::move(part));
    }
    // The same for what the file writes there.
    void leaveOut(const std::string& part, std::string_view written) { leaveOut(part + " " + sanitizeForLog(written, 64, LogFraming::Bare)); }
    void hide(std::string why)
    {
        if (m_out.hidden.empty()) m_out.hidden = std::move(why);
    }
    void astray(std::string why)
    {
        m_out.astray = true;
        hide(std::move(why));
    }
    void listUnread(const Module& module, std::string_view owner)
    {
        module.eachUnread(owner, [this](std::string part) { return leaveOut(std::move(part)); });
    }

    // A part of the motion not run, which would have carried a particle `reach` units a second, about.
    void still(std::string part, double reach, Carried by = Carried::Speed)
    {
        if (Missing& most = m_missing[std::size_t(by)]; reach > most.reach) most = {reach, part};
        leaveOut(std::move(part));
    }

    void controlPoint(Module& point)
    {
        // One of a number there is not is none; what names it is listed.
        const std::optional<std::size_t> id = point.point("id");
        if (!id) return;
        m_out.controlPoints[*id] = point.vec("offset", {});
        ParticlePointRule& rule = m_out.pointRules[*id];
        rule = {.angles = point.vec("angles", {})};
        const std::int64_t flags = point.flags(kAtPointer | kInScene | kFromParent | kRawValue | kHidesGizmo);
        const std::optional<std::size_t> parent = point.point("parentcontrolpoint");
        const bool locked = point.on("locktopointer");
        using enum ParticlePointRule::Of;
        if ((flags & kAtPointer) != 0 || locked) {
            rule.of = Pointer;
        } else if ((flags & kFromParent) != 0 && parent) {
            rule.of = (flags & kRawValue) != 0 ? ParentRaw : Parent;
            rule.parent = *parent;
        } else if ((flags & kInScene) != 0) {
            rule.of = Scene;
        }
        m_points[*id] = point;
    }

    // The control point `key` names, which something goes by: only then does what is not known of it matter.
    std::optional<std::size_t> usedPoint(Module& module, const char* key, std::size_t otherwise = 0)
    {
        const std::optional<std::size_t> id = module.point(key, otherwise);
        if (id && m_points[*id]) listUnread(*m_points[*id], std::format("control point {}'s", *id));
        return id;
    }

    void emitter(Module& module)
    {
        ParticleEmitter out;
        const std::string name = module.name("unnamed");
        using enum ParticleEmitter::Shape;
        if (name == "boxrandom") {
            out.shape = Box;
        } else if (name == "layerpath") {
            out.shape = Path;
        } else if (name == "layerimage") {
            out.shape = Picture;
        } else if (name != "sphererandom") {
            leaveOut(name + " emitter");
            return;
        }
        out.rate = module.number("rate", out.rate, 0, kMostRate);
        out.instantaneous = std::uint32_t(module.whole("instantaneous"));
        if (out.shape == Path) {
            out.along = alongPath(module);
        } else if (out.shape == Picture) {
            out.within = withinPicture(module);
        } else {
            out.origin = module.vec("origin", {});
            out.controlPoint = usedPoint(module, "controlpoint");
            out.directions = module.vec("directions", out.directions);
            const auto distance = [&](const char* key, const ParticleVec& otherwise) {
                if (out.shape == Box) return module.vec(key, otherwise);
                const double one = module.number(key, otherwise[0]);
                return ParticleVec{one, one, one};
            };
            out.distanceMin = distance("distancemin", out.distanceMin);
            out.distanceMax = distance("distancemax", out.distanceMax);
            const ParticleVec sign = module.vec("sign", {});
            for (std::size_t axis = 0; axis < 3; ++axis) out.sign[axis] = signOf(sign[axis]);
        }
        if (out.shape != Picture) {
            out.speedMin = module.number("speedmin", out.speedMin);
            out.speedMax = module.number("speedmax", out.speedMax);
        }
        out.duration = module.number("duration", 0, 0, kMostSeconds);
        const auto seconds = [&](const char* key) { return module.number(key, 0, 0, kMostSeconds); };
        // INFERRED: each is drawn from between its two, whichever of them is the longer.
        const auto [delayMin, delayMax] = std::minmax({seconds("minperiodicdelay"), seconds("maxperiodicdelay")});
        const auto [durationMin, durationMax] = std::minmax({seconds("minperiodicduration"), seconds("maxperiodicduration")});
        if (delayMax > 0) out.periodic = ParticleEmitter::Periodic{delayMin, delayMax, durationMin, durationMax};
        const std::int64_t flags = module.flags(kPeriodic | kSingly);
        if (((flags & kPeriodic) != 0) != out.periodic.has_value()) leaveOut("an emitter's periods");
        out.singly = (flags & kSingly) != 0;
        out.hears = module.hearing();
        listUnread(module, "an emitter's");
        if (out.borrows()) {
            // How large what it starts from is only the scene says.
            m_ownPlaces = m_ownPlaces || out.shape == Picture || out.along.start != out.along.end;
            m_ownSpeed = std::max({m_ownSpeed, std::abs(out.speedMin), std::abs(out.speedMax)});
        }
        for (std::size_t axis = 0; !out.borrows() && axis < 3; ++axis) {
            m_spread = std::max(m_spread, std::abs(out.directions[axis] * out.distanceMax[axis]));
            m_ownSpeed = std::max(m_ownSpeed, std::abs(out.directions[axis]) * std::max(std::abs(out.speedMin), std::abs(out.speedMax)));
        }
        m_out.emitters.push_back(std::move(out));
    }

    // Whether what `name` counts places by turns back at the end, or starts again.
    bool goesBack(Module& module, const std::string& name, const char* key)
    {
        const std::string end = module.text(key);
        if (!end.empty() && end != "mirror" && end != "repeat") leaveOut(std::format("{}'s {}", name, key), end);
        return end == "mirror";
    }

    // Of a path, `from` one share of its length `to` another.
    static void between(Module& module, double& from, double& to)
    {
        from = module.number("start", from, 0, 1);
        to = module.number("end", to, 0, 1);
    }

    ParticleEmitter::Along alongPath(Module& module)
    {
        ParticleEmitter::Along out;
        const std::string placed = module.text("placement");
        out.sequential = placed == "sequential";
        if (!placed.empty() && placed != "sequential" && placed != "random") leaveOut("layerpath's placement", placed);
        out.count = std::floor(module.number("sequencecount", out.count, 1));
        out.backAndForth = goesBack(module, "layerpath", "sequenceend");
        between(module, out.start, out.end);
        out.exponent = module.number("exponent", out.exponent, 0.001, 1000);
        out.directions = {module.number("along", out.directions[0]), module.number("side", out.directions[1]), module.number("depth", out.directions[2])};
        return out;
    }

    static ParticleEmitter::Within withinPicture(Module& module)
    {
        ParticleEmitter::Within out;
        const Json& color = module.member("copylayercolor");
        out.takesColor = color.is_null() || !isOff(color);
        out.updates = module.on("updateemissionbitmap");
        const std::array shares{module.number("speedmin", 0.1), module.number("speedmax", 0.2)};
        if (module.on("inheritlayermotion")) out.carried = shares;
        out.offMin = module.vec("offsetmin", {});
        out.offMax = module.vec("offsetmax", {});
        return out;
    }

    ParticleMovement movement(Module& module)
    {
        ParticleMovement out{.gravity = module.vec("gravity", {}), .drag = module.number("drag", 0, -1000, 1000)};
        const std::int64_t flags = module.flags(kWorldGravity | kGravityOnlyMoving);
        out.worldGravity = (flags & kWorldGravity) != 0;
        out.onlyMoving = (flags & kGravityOnlyMoving) != 0;
        out.gravityLimit = module.number("gravityspeedlimit", 0, 0);
        out.term = termOf(module);
        m_ownSpeed = std::max(m_ownSpeed, length(out.gravity));
        return out;
    }

    // Goes along the path in place of a movement.
    ParticleTravel travel(Module& module)
    {
        ParticleTravel out;
        // What a file writes as a number is one of these, counted in the documentation's order. INFERRED but for 2, to repeat.
        const auto choose = [&](const char* key, std::size_t count) {
            const double read = module.number(key, 0);
            if (read >= 0 && read < double(count)) return std::size_t(read);
            leaveOut(std::format("movementpath's {} {}", key, read));
            return std::size_t(0);
        };
        using enum ParticleTravel::End;
        static constexpr std::optional<ParticleTravel::End> kEnds[] = {std::nullopt, Stop, Repeat, Mirror, Delete, Release};
        out.then = kEnds[choose("endbehavior", std::size(kEnds))];
        out.by = ParticleTravel::By(choose("travelmode", 3));
        out.loosely = choose("mode", 2) == 1;
        out.speedMin = module.number("speedmin", out.speedMin);
        out.speedMax = module.number("speedmax", out.speedMax);
        out.laps = module.number("laps", out.laps);
        between(module, out.start, out.end);
        out.own = movement(module);
        m_travels = true;
        return out;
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
        if (name == "inheritinitialvaluefromevent") {
            if (const auto taken = inherited(module, name)) m_out.initializers.push_back({.kind = Kind::Inherit, .inherit = *taken});
            listUnread(module, name + "'s");
            return;
        }
        if (name == "remapinitialvalue") {
            if (const auto remap = remapped(module, name, true)) m_out.initializers.push_back({.kind = Kind::Remap, .remap = *remap});
            return;
        }
        if (name == "hsvcolorrandom" || name == "colorlist") {
            ParticleInitializer out{.kind = Kind::Color, .coloring = name == "colorlist" ? palette(module) : hues(module)};
            out.own = module.on("disabledinstanceoverrides");
            listUnread(module, name + "'s");
            if (!std::holds_alternative<std::monostate>(out.coloring)) m_out.initializers.push_back(std::move(out));
            return;
        }
        const auto known = std::ranges::find_if(kKnown, [&](const Known& k) { return name == k.name; });
        if (known == std::end(kKnown)) {
            ParticleInitializer out{.kind = Kind::Placing, .placing = placing(module, name)};
            if (std::holds_alternative<std::monostate>(out.placing)) {
                // Not put one after another, they would lie on one another as a bright spot.
                if (name.starts_with("mapsequence")) astray("its " + name + " initializer");
                return;
            }
            out.own = module.on("disabledinstanceoverrides");
            listUnread(module, name + "'s");
            m_out.initializers.push_back(std::move(out));
            return;
        }
        // A turn written as one number is about z (INFERRED from the stock light shafts).
        const std::size_t alone = known->kind == Kind::Rotation || known->kind == Kind::AngularVelocity ? 2 : 0;
        ParticleInitializer out{known->kind, module.vec("min", known->min, alone), module.vec("max", known->max, alone),
                                module.number("exponent", 1, 0.001, 1000)};
        out.own = module.on("disabledinstanceoverrides");
        listUnread(module, name + "'s");
        if (out.kind == Kind::Lifetime) {
            for (ParticleVec* side : {&out.min, &out.max}) (*side)[0] = std::clamp((*side)[0], 0.0, kLongestParticleLife);
        }
        // The last one is what they are given.
        if (out.kind == Kind::Size) m_width = std::max(std::abs(out.min[0]), std::abs(out.max[0])) / 2;
        if (out.kind == Kind::Velocity) m_ownSpeed = std::max({m_ownSpeed, length(out.min), length(out.max)});
        m_out.initializers.push_back(out);
    }

    // What it takes, set where it does not say: the clips of both show the colour. INFERRED, as no file there is writes one: that it is
    // the documentation's words run together, "multiplysize". Nothing for one not known, which it lists.
    std::optional<ParticleInherit> inherited(Module& module, const std::string& name)
    {
        const std::string written = module.text("input");
        std::string word = wordOf(written);
        ParticleInherit out;
        if (word.empty()) return out;
        using enum ParticleInherit::By;
        for (const auto& [verb, by] : {std::pair(std::string_view("set"), Set), {"multiply", Multiply}, {"add", Add}}) {
            if (!word.starts_with(verb)) continue;
            out.by = by;
            word.erase(0, verb.size());
            break;
        }
        using enum ParticleInherit::What;
        for (const auto& [noun, what] : {std::pair(std::string_view("color"), Color), {"opacity", Opacity}, {"alpha", Opacity}, {"size", Size},
                                         {"velocity", Velocity}, {"rotation", Rotation}, {"angularvelocity", AngularVelocity}}) {
            if (word != noun) continue;
            out.what = what;
            return out;
        }
        leaveOut(name + "'s input", written);
        return std::nullopt;
    }

    static ParticleColoring hues(Module& module)
    {
        // INFERRED: as strong and bright as half of what they can be at least.
        ParticleHues out;
        const std::array<const char*, 3> least{"huemin", "saturationmin", "valuemin"}, most{"huemax", "saturationmax", "valuemax"};
        for (std::size_t i = 0; i < 3; ++i) {
            out.min[i] = module.number(least[i], out.min[i], 0, 1);
            out.max[i] = module.number(most[i], out.max[i], 0, 1);
        }
        out.steps = std::floor(module.number("huesteps", out.steps, 0));
        return out;
    }

    // Nothing without a colour.
    ParticleColoring palette(Module& module)
    {
        ParticlePalette out;
        const Json& list = module.member("colors");
        for (std::size_t i = 0; list.is_array() && i < list.size(); ++i) {
            if (isDriven(list[i])) leaveOut("colorlist's changing colors");
            const Json& each = plainValue(list[i]);
            ParticleVec read{};
            if (out.count == out.colors.size() || !each.is_string() || !readNumbers(each.get_ref<const std::string&>(), read)) {
                leaveOut("part of colorlist's colors");
                break;
            }
            for (double& c : read) c = std::isfinite(c) ? std::clamp(c, 0.0, 1.0) : 0;
            out.colors[out.count++] = read;
        }
        out.noise = {module.number("huenoise", 0, 0, 1), module.number("saturationnoise", 0, 0, 1), module.number("valuenoise", 0, 0, 1)};
        if (out.count > 0) return out;
        leaveOut("colorlist's colors");
        return {};
    }

    // Nothing for one that is not run, which it lists. `once`: of an initializer.
    std::optional<ParticleRemap> remapped(Module& module, const std::string& name, bool once)
    {
        ParticleRemap out;
        std::vector<std::string> unknown;
        const auto choose = [&](const char* key, auto& value, const auto& words) {
            const std::string written = module.text(key);
            if (written.empty()) return;
            const std::string word = wordOf(written);
            const auto found = std::ranges::find_if(words, [&](const auto& each) { return word == each.first; });
            if (found != std::end(words)) value = found->second;
            else unknown.push_back(name + "'s " + key + " " + sanitizeForLog(written, 64, LogFraming::Bare));
        };
        using In = ParticleRemap::Input;
        // The two that files have are "particlesystemtime" and "distancetocontrolpoint". What it is without one is INFERRED from the stock rain on a screen.
        static constexpr std::pair<std::string_view, In> kInputs[] = {
            {"lifetime", In::Life}, {"timeofday", In::Day}, {"daytime", In::Day}, {"runtime", In::Runtime}, {"particlesystemtime", In::SystemTime},
            {"speed", In::Speed}, {"size", In::Size}, {"opacity", In::Opacity}, {"alpha", In::Opacity}, {"color", In::Color}, {"position", In::Position},
            {"velocity", In::Velocity}, {"rotation", In::Rotation}, {"angularvelocity", In::AngularVelocity}, {"controlpoint", In::Point},
            {"controlpointposition", In::Point}, {"distancetocontrolpoint", In::Distance}, {"distancebetweencontrolpoints", In::Between}};
        choose("input", out.input, kInputs);
        using Out = ParticleRemap::Output;
        static constexpr std::pair<std::string_view, Out> kOutputs[] = {
            {"size", Out::Size}, {"opacity", Out::Opacity}, {"alpha", Out::Opacity}, {"color", Out::Color}, {"position", Out::Position},
            {"velocity", Out::Velocity}, {"speed", Out::Speed}, {"rotation", Out::Rotation}, {"angularvelocity", Out::AngularVelocity},
            {"distancetocontrolpoint", Out::Distance}, {"lifetime", Out::Lifetime}};
        // The last is for what is only just emitted.
        choose("output", out.output, std::span(kOutputs).first(std::size(kOutputs) - (once ? 0 : 1)));
        using enum ParticleRemap::By;
        static constexpr std::pair<std::string_view, ParticleRemap::By> kOperations[] = {
            {"remap", Set}, {"assign", Set}, {"set", Set}, {"multiply", Multiply}, {"add", Add}, {"subtract", Subtract}};
        choose("operation", out.by, kOperations);
        using enum ParticleRemap::Wave;
        static constexpr std::pair<std::string_view, ParticleRemap::Wave> kWaves[] = {
            {"none", None}, {"sine", Sine}, {"square", Square}, {"saw", Saw}, {"triangle", Triangle}, {"sinewave", Sine}, {"squarewave", Square},
            {"sawwave", Saw}, {"trianglewave", Triangle}, {"simplexnoise", Noise}, {"fbmnoise", Layered}};
        choose("transformfunction", out.wave, kWaves);
        using enum ParticleRemap::Part;
        static constexpr std::pair<std::string_view, ParticleRemap::Part> kParts[] = {{"all", All}, {"x", X}, {"y", Y}, {"z", Z}, {"sum", Sum},
                                                                                       {"average", Average}, {"max", Most}, {"min", Least}};
        choose("inputcomponent", out.taken, kParts);
        choose("outputcomponent", out.given, std::span(kParts).first(4));
        out.inputMin = module.number("inputrangemin", 0);
        out.inputMax = module.number("inputrangemax", 1);
        out.outputMin = module.same("outputrangemin", out.outputMin);
        out.outputMax = module.same("outputrangemax", out.outputMax);
        out.waveScale = module.number("transforminputscale", 1);
        out.octaves = int(module.number("transformoctaves", out.octaves, 1, 8));
        const std::int64_t flags = module.flags(kClampsInput | kLimitsOutput, kClampsInput);
        // Of a lifetime always: past its range it could be any, and nothing would tell when what goes by it is over.
        out.clamps = (flags & kClampsInput) != 0 || out.output == Out::Lifetime;
        out.limits = (flags & kLimitsOutput) != 0;
        if (!once) out.term = termOf(module);
        // What only another choice goes by counts for nothing, and is no part that is missing.
        const auto point = [&](const char* key, std::size_t& value, bool used) {
            if (!used) return (void)module.member(key);
            if (const auto id = usedPoint(module, key, value)) value = *id;
            else unknown.push_back(name + "'s control point");
        };
        point("inputcontrolpoint0", out.from[0], out.readsPoint());
        point("inputcontrolpoint1", out.from[1], out.input == In::Between);
        point("outputcontrolpoint", out.to, out.output == Out::Distance);

        const double least = length(out.outputMin), most = std::max(least, length(out.outputMax));
        const bool places = out.output == Out::Position || out.output == Out::Distance, speeds = out.output == Out::Velocity || out.output == Out::Speed;
        if (!once && unknown.empty() && m_noises + out.noises() > kMaxRemappedNoises) unknown.push_back("the noise of another " + name);
        for (const std::string& part : unknown) still(part, places ? kMost : speeds ? most : 0, places ? Carried::Place : Carried::Speed);
        listUnread(module, name + "'s");
        if (!unknown.empty()) return std::nullopt;
        if (out.output == Out::Lifetime && (flags & kClampsInput) == 0) leaveOut(name + "'s lifetime past its input range");
        if (!once) m_noises += out.noises();
        m_ownPlaces = m_ownPlaces || places;
        if (speeds) m_pushes = std::max(m_pushes, most);
        return out;
    }

    // One of those a particle does not pass.
    void wall(Module& module, const std::string& name, ParticleWall::Shape shape)
    {
        using enum ParticleWall::Shape;
        ParticleWall out{.shape = shape};
        const std::string behavior = module.text("collisionbehavior");
        using enum ParticleWall::Then;
        static constexpr std::pair<std::string_view, ParticleWall::Then> kThen[] = {{"bounce", Bounce}, {"slide", Slide}, {"stop", Stop}, {"delete", Delete}};
        const auto then = std::ranges::find(kThen, std::string_view(behavior), &std::pair<std::string_view, ParticleWall::Then>::first);
        if (then != std::end(kThen)) out.then = then->second;
        else if (!behavior.empty()) leaveOut(name + "'s collisionbehavior", behavior);
        const bool placed = shape != Edges && shape != Bones;
        const std::int64_t flags = module.flags((placed ? kAtControlPoint : 0) | kByEdge | kStopsTurning);
        out.byEdge = (flags & kByEdge) != 0;
        out.stopsTurning = (flags & kStopsTurning) != 0;
        if ((flags & kAtControlPoint) != 0 && placed) {
            out.point = usedPoint(module, "controlpoint");
            if (!out.point) return still(name + "'s control point", 0);
        } else if (placed) {
            // Without its flag it counts for nothing.
            (void)module.member("controlpoint");
        }
        out.bounce = module.number("bouncefactor", out.bounce, 0, 100);
        const auto way = [&](const char* key, ParticleVec& value) {
            if (const ParticleVec read = module.vec(key, value); length(read) > 0) value = normalized(read);
        };
        if (shape == Plane || shape == Rectangle) way("plane", out.normal);
        if (shape == Plane) out.distance = module.number("distance", 0);
        if (shape == Rectangle || shape == Sphere) out.origin = module.vec("origin", {});
        if (shape == Sphere) out.radius = module.number("radius", out.radius, 0);
        if (shape == Rectangle) {
            way("forward", out.forward);
            const ParticleVec size = module.vec("size", {out.size[0], out.size[1], 0});
            out.size = {std::abs(size[0]), std::abs(size[1])};
            // Lies in it; one that points out of it leads nowhere there.
            const ParticleVec flat = out.forward - out.normal * dot(out.forward, out.normal);
            const ParticleVec other = cross(out.normal, std::abs(out.normal[2]) < 0.9 ? ParticleVec{0, 0, 1} : ParticleVec{0, 1, 0});
            out.forward = normalized(length(flat) > 1e-6 ? flat : other);
        }
        out.term = termOf(module);
        m_out.operators.emplace_back(out);
        listUnread(module, name + "'s");
    }

    // Nothing for one that is not run, which it lists.
    ParticlePlacing placing(Module& module, const std::string& name)
    {
        const auto number = [&](const char* key, double& value, double least = -kMost, double most = kMost) { value = module.number(key, value, least, most); };
        // Particles are placed by counting up to it.
        const auto sequence = [&](auto& out) {
            number("count", out.count, 1e-3);
            const ParticleVec bounds = module.vec("bounds", {out.bounds[0], out.bounds[1], 0});
            out.bounds = {bounds[0], bounds[1]};
            out.backAndForth = goesBack(module, name, "limitbehavior");
        };
        const auto missing = [&] {
            leaveOut(name + "'s control point");
            return ParticlePlacing{};
        };
        if (name == "turbulentvelocityrandom") {
            ParticleGust out;
            number("scale", out.scale);
            number("timescale", out.timeScale);
            number("offset", out.offset);
            number("speedmin", out.speedMin);
            number("speedmax", out.speedMax);
            number("phasemin", out.phaseMin);
            number("phasemax", out.phaseMax);
            if (const ParticleVec read = module.vec("forward", out.forward); length(read) > 0) out.forward = normalized(read);
            if (const ParticleVec read = module.vec("normal", out.normal); length(read) > 0) out.normal = normalized(read);
            out.hears = module.hearing();
            m_ownSpeed = std::max({m_ownSpeed, std::abs(out.speedMin), std::abs(out.speedMax)});
            return out;
        }
        if (name == "inheritcontrolpointvelocity") {
            ParticleCarry out;
            const auto point = usedPoint(module, "controlpoint");
            number("min", out.min);
            number("max", out.max);
            if (!point) {
                still(name + "'s control point", out.min != 0 || out.max != 0 ? kMost : 0);
                return {};
            }
            out.point = *point;
            return out;
        }
        if (name == "mapsequencearoundcontrolpoint") {
            ParticleRing out;
            const auto point = usedPoint(module, "controlpoint");
            if (!point) return missing();
            out.point = *point;
            sequence(out);
            if (const ParticleVec axis = module.vec("axis", out.axis); length(axis) > 0) out.axis = normalized(axis);
            out.speedMin = module.vec("speedmin", {});
            out.speedMax = module.vec("speedmax", {});
            (void)module.flags(0);
            m_ownSpeed = std::max({m_ownSpeed, length(out.speedMin), length(out.speedMax)});
            return out;
        }
        if (name == "mapsequencebetweencontrolpoints") {
            ParticleLine out;
            const auto from = usedPoint(module, "controlpointstart", out.from), to = usedPoint(module, "controlpointend", out.to);
            if (!from || !to) return missing();
            out.from = *from;
            out.to = *to;
            sequence(out);
            const std::int64_t flags = module.flags(kNarrows | kCalms | kShrinks | kArc | kRestarts);
            out.narrows = (flags & kNarrows) != 0;
            out.calms = (flags & kCalms) != 0;
            const double shrink = module.number("sizereductionamount", 1, 0, 1), arc = module.number("arcamount", 0);
            if ((flags & kShrinks) != 0) out.shrink = shrink;
            if ((flags & kArc) != 0) out.arc = arc;
            if (const ParticleVec bulge = module.vec("arcdirection", out.bulge); length(bulge) > 0) out.bulge = normalized(bulge);
            out.restarts = (flags & kRestarts) != 0;
            m_ownPlaces = true;
            return out;
        }
        if (name == "positionoffsetrandom") {
            ParticleStray out;
            out.directions = module.vec("directions", out.directions);
            const ParticleVec sign = module.vec("sign", {});
            for (std::size_t axis = 0; axis < 3; ++axis) out.sign[axis] = signOf(sign[axis]);
            number("distance", out.distance);
            out.octaves = int(module.number("octaves", out.octaves, 1, 8));
            number("scale", out.scale);
            number("timescale", out.timeScale);
            m_spread = std::max(m_spread, std::abs(out.distance));
            return out;
        }
        leaveOut(name);
        return {};
    }

    static int signOf(double value) { return value > 0 ? 1 : value < 0 ? -1 : 0; }

    static ParticleTerm termOf(Module& module)
    {
        const auto share = [&](const char* key, double otherwise) { return module.number(key, otherwise, 0, 1); };
        ParticleTerm out{share("blendinstart", 0), share("blendinend", 0), share("blendoutstart", 1), share("blendoutend", 1),
                         module.on("disabledinstanceoverrides")};
        // One written without the other is a switch.
        out.inEnd = std::max(out.inStart, out.inEnd);
        out.outStart = std::min(out.outStart, out.outEnd);
        return out;
    }

    void particleOperator(Module& module)
    {
        const std::string name = module.name("unnamed operator");
        const auto change = [&](ParticleChange::Of of, const ParticleVec& to) {
            ParticleChange out{of, module.number("starttime", 0), module.number("endtime", 1), module.vec("startvalue", {1, 1, 1}),
                               module.vec("endvalue", to), termOf(module)};
            m_out.operators.emplace_back(out);
        };
        const auto force = [&](double speed) { m_pushes = std::max(m_pushes, std::abs(speed)); };
        // Without the point it goes by it is not run, which would have carried particles so far a second.
        const auto missing = [&](double reach, Carried by = Carried::Speed) { still(name + "'s control point", reach, by); };
        const auto swing = [&](ParticleSwing out) {
            out.frequencyMin = module.number("frequencymin", out.frequencyMin);
            out.frequencyMax = module.number("frequencymax", out.frequencyMax);
            out.scaleMin = module.number("scalemin", out.scaleMin);
            out.scaleMax = module.number("scalemax", out.scaleMax);
            out.phaseMin = module.number("phasemin", out.phaseMin);
            out.phaseMax = module.number("phasemax", out.phaseMax);
            out.mask = module.vec("mask", out.mask);
            if (out.of == ParticleSwing::Of::Position) out.onlyMoving = module.on("onlywhenmoving");
            out.term = termOf(module);
            m_out.operators.emplace_back(out);
        };
        if (name == "movement") {
            // Wallpaper Engine takes the first of these two kinds alone.
            if (std::exchange(m_moves, true)) {
                if (m_travels) leaveOut("a movement after a movementpath");
                return;
            }
            m_out.operators.emplace_back(movement(module));
        } else if (name == "movementpath") {
            if (std::exchange(m_moves, true)) return (void)leaveOut(m_travels ? "a second movementpath" : "a movementpath after a movement");
            m_out.operators.emplace_back(travel(module));
        } else if (name == "forcepath") {
            ParticleCurrent out;
            between(module, out.start, out.end);
            // What Wallpaper Engine calls the strength along it is not known: written as "tangentstrength" it passes it over, so that is left unread.
            out.draws = module.number("attraction", out.draws);
            out.damping = module.number("damping", 0, 0);
            out.reach = module.number("radius", 0, 0);
            out.term = termOf(module);
            m_pathPushes = std::max({m_pathPushes, std::abs(out.along), std::abs(out.draws)});
            m_out.operators.emplace_back(out);
        } else if (name == "angularmovement") {
            m_out.operators.emplace_back(ParticleTurning{module.vec("force", {}), module.number("drag", 0, -1000, 1000), termOf(module)});
        } else if (name == "alphafade") {
            const ParticleFade fade;
            m_out.operators.emplace_back(ParticleFade{module.number("fadeintime", fade.in), module.number("fadeouttime", fade.out), termOf(module)});
        } else if (name == "alphachange") {
            change(ParticleChange::Of::Alpha, {});
        } else if (name == "sizechange") {
            change(ParticleChange::Of::Size, {});
        } else if (name == "colorchange") {
            // To black without an end, as the clip of inheritvaluefromevent, the one stock file that has none, shows.
            change(ParticleChange::Of::Color, {});
        } else if (name == "oscillatealpha") {
            swing({.of = ParticleSwing::Of::Alpha});
        } else if (name == "oscillatesize") {
            // Seen in the clip of the stock light sparkle: every other stock file writes both.
            swing({.of = ParticleSwing::Of::Size, .scaleMin = 0.8, .scaleMax = 1.2});
        } else if (name == "oscillateposition") {
            swing({.of = ParticleSwing::Of::Position, .frequencyMin = 1, .frequencyMax = 5, .scaleMax = 10});
        } else if (name == "turbulence") {
            ParticleTurbulence out;
            out.scale = module.number("scale", out.scale);
            out.timeScale = module.number("timescale", out.timeScale);
            out.speedMin = module.number("speedmin", out.speedMin);
            out.speedMax = module.number("speedmax", out.speedMax);
            out.phaseMin = module.number("phasemin", out.phaseMin);
            out.phaseMax = module.number("phasemax", out.phaseMax);
            out.mask = module.vec("mask", out.mask);
            out.hears = module.hearing();
            out.term = termOf(module);
            force(out.speedMax);
            m_out.operators.emplace_back(out);
        } else if (name == "controlpointattract") {
            ParticlePull out;
            const std::int64_t flags = module.flags(kGentle | kDeletes | kUnderPointer, kGentle);
            out.underPointer = (flags & kUnderPointer) != 0;
            const auto point = usedPoint(module, "controlpoint");
            out.strength = module.number("scale", out.strength);
            if (!point && !out.underPointer) return missing(std::abs(out.strength));
            out.point = point.value_or(0);
            out.offset = module.vec("origin", {});
            out.reach = module.number("threshold", out.reach, 0);
            out.gentle = (flags & kGentle) != 0;
            out.lift = module.number("lift", 0);
            out.fastestFall = module.number("maxdownwardspeed", 0, 0);
            const double within = module.number("deletionthreshold", 1, 0);
            if ((flags & kDeletes) != 0) out.deletesWithin = within;
            out.term = termOf(module);
            if (!out.underPointer && m_out.pointRules[out.point].of != ParticlePointRule::Of::Pointer) force(out.strength);
            m_out.operators.emplace_back(out);
        } else if (name == "vortex" || name == "vortex_v2") {
            const bool second = name == "vortex_v2";
            ParticleVortex out;
            if (second) out.speedInner = 2500;
            const auto point = usedPoint(module, "controlpoint");
            out.speedInner = module.number("speedinner", out.speedInner);
            out.speedOuter = module.number("speedouter", out.speedOuter);
            const double fastest = std::max(std::abs(out.speedInner), std::abs(out.speedOuter));
            if (!point) return missing(fastest);
            out.point = *point;
            if (const ParticleVec axis = module.vec("axis", out.axis); length(axis) > 0) out.axis = normalized(axis);
            out.inner = module.number("distanceinner", out.inner, 0);
            out.outer = module.number("distanceouter", out.outer, 0);
            const std::int64_t flags = module.flags(second ? kEndless | kKeepsDistance | kHoop : kEndless);
            out.endless = (flags & kEndless) != 0;
            if (second) {
                const double keeps = module.number("centerforce", 1, 0, 1);
                if ((flags & kKeepsDistance) != 0) out.keeps = keeps;
                ParticleVortex::Hoop hoop;
                hoop.radius = module.number("ringradius", hoop.radius, 0);
                hoop.width = module.number("ringwidth", hoop.width, 0);
                hoop.reach = module.number("ringpulldistance", hoop.reach, 0);
                hoop.force = module.number("ringpullforce", hoop.force);
                if ((flags & kHoop) != 0) out.hoop = hoop;
            }
            out.hears = module.hearing();
            out.term = termOf(module);
            force(fastest);
            m_out.operators.emplace_back(out);
        } else if (name == "maintaindistancetocontrolpoint") {
            ParticleTether out;
            const auto point = usedPoint(module, "controlpoint");
            if (!point) return missing(kMost, Carried::Place);
            out.point = *point;
            out.distance = module.number("distance", out.distance, 0);
            out.strength = module.number("variablestrength", 0, 0);
            out.term = termOf(module);
            m_ownPlaces = true;
            m_out.operators.emplace_back(out);
        } else if (name == "maintaindistancebetweencontrolpoints") {
            ParticleStretch out;
            const auto from = usedPoint(module, "controlpointstart", out.from), to = usedPoint(module, "controlpointend", out.to);
            // It takes particles along with its points, all alike: none away from another.
            if (!from || !to) return missing(0);
            m_out.operators.emplace_back(ParticleStretch{*from, *to, termOf(module)});
        } else if (name == "reducemovementnearcontrolpoint") {
            ParticleBrake out;
            const auto point = usedPoint(module, "controlpoint");
            if (!point) return missing(0);
            out.point = *point;
            out.inner = module.number("distanceinner", out.inner, 0);
            out.outer = module.number("distanceouter", out.outer, 0);
            out.reductionInner = module.number("reductioninner", out.reductionInner, 0);
            out.reductionOuter = module.number("reductionouter", out.reductionOuter, 0);
            out.term = termOf(module);
            m_out.operators.emplace_back(out);
        } else if (name == "capvelocity") {
            const ParticleCap out;
            m_out.operators.emplace_back(ParticleCap{module.number("maxspeed", out.speed, 0), termOf(module)});
        } else if (name == "inheritvaluefromevent") {
            auto taken = inherited(module, name);
            using enum ParticleInherit::What;
            if (taken && (taken->what == Velocity || taken->what == AngularVelocity) && taken->by != ParticleInherit::By::Set) {
                // Over and over, that would have no end.
                leaveOut(name + "'s input", module.text("input"));
                taken.reset();
            }
            if (taken) {
                taken->term = termOf(module);
                m_out.operators.emplace_back(*taken);
            }
        } else if (name == "remapvalue") {
            if (const auto remap = remapped(module, name, false)) m_out.operators.emplace_back(*remap);
            return;
        } else if (name == "boids") {
            ParticleFlocking out;
            out.reach = module.number("neighborthreshold", out.reach, 0);
            out.apart = module.number("separationthreshold", out.apart, 0);
            const auto factor = [&](const char* key, double otherwise) { return module.number(key, otherwise, 0); };
            out.separation = factor("separationfactor", out.separation);
            out.cohesion = factor("cohesionfactor", out.cohesion);
            out.alignment = factor("alignmentfactor", out.alignment);
            const std::int64_t flags = module.flags(kClampsSpeed, kClampsSpeed);
            const double fastest = module.number("maxspeed", 1000, 0);
            if ((flags & kClampsSpeed) != 0) out.fastest = fastest;
            out.term = termOf(module);
            m_out.operators.emplace_back(out);
        } else if (name == "collisionplane") {
            return wall(module, name, ParticleWall::Shape::Plane);
        } else if (name == "collisionquad") {
            return wall(module, name, ParticleWall::Shape::Rectangle);
        } else if (name == "collisionsphere") {
            return wall(module, name, ParticleWall::Shape::Sphere);
        } else if (name == "collisionmodel") {
            return wall(module, name, ParticleWall::Shape::Bones);
        } else if (name == "collisionbounds") {
            return wall(module, name, ParticleWall::Shape::Edges);
        } else {
            still(name, 0);
            return;
        }
        listUnread(module, name + "'s");
    }

    void renderer(Module& module)
    {
        const std::string name = module.name("unnamed");
        ++m_renderers;
        const bool trail = name == "spritetrail";
        const bool ropeTrail = name == "ropetrail", rope = ropeTrail || name == "rope";
        if (name != "sprite" && !trail && !rope) {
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
            leaveOut("orientation", orientation);
        }
        out.inScene = (module.flags(kFacesInScene) & kFacesInScene) != 0;
        if (trail) {
            ParticleSprite::Trail along;
            along.length = module.number("length", along.length);
            along.most = module.number("maxlength", along.most, 0);
            along.least = module.number("minlength", along.least, 0);
            out.trail = along;
        }
        if (rope) {
            ParticleSprite::Rope laid;
            // 4 without a number, as measured on its clip.
            laid.subdivision = std::uint32_t(module.number("subdivision", 4, 0, kMaxRopePieces - 1));
            laid.uvScale = module.number("uvscale", 1, 1e-3);
            const Json& smooth = module.member("uvsmoothing");
            laid.uvSmooth = smooth.is_null() || !isOff(smooth);
            laid.uvScrolls = module.on("uvscrolling");
            laid.turned = !orientation.empty() && orientation != "screen";
            if (ropeTrail) {
                ParticleSprite::Rope::Trail behind;
                const double whole = module.number("length", 1, 0, kMostSeconds);
                // As measured on its clips, one with no number of its own has 4; and it reaches back one short of them, as the shader counts.
                const double segment = whole / std::floor(module.number("segments", 4, 2, kMaxTrailPlaces));
                behind.length = std::max(whole - segment, kTrailStep);
                // The documentation has both only where the picture scrolls, and so has the install's shader.
                behind.fadesAlpha = module.on("fadealpha") && laid.uvScrolls;
                behind.fadesSize = module.on("fadesize") && laid.uvScrolls;
                const double every = std::max(behind.fades() ? std::min(segment, behind.length / kFadeParts) : segment, kTrailStep);
                m_out.trailEvery = m_out.trailEvery > 0 ? std::min(m_out.trailEvery, every) : every;
                laid.trail = behind;
            }
            out.rope = laid;
        }
        listUnread(module, rope ? ropeTrail ? "a rope trail's" : "a rope's" : trail ? "a sprite trail's" : "a sprite's");
        m_out.sprites.push_back(out);
    }

    void child(Module& module)
    {
        const std::string file = module.text("name");
        if (file.empty()) {
            leaveOut("a child that names no file");
            return;
        }
        using enum ParticleChild::How;
        ParticleChild out{.file = file, .pose = {module.vec("origin", {}), module.vec("angles", {}), module.vec("scale", {1, 1, 1})}};
        const std::string type = module.text("type");
        if (type == "eventfollow") out.how = Follows;
        else if (type == "eventspawn") out.how = AtBirth;
        else if (type == "eventdeath") out.how = AtDeath;
        else if (!type.empty() && type != "static") return leaveOut("a child of type", type);
        out.most = std::uint32_t(module.number("maxcount", out.most, 0, 4294967295.0));
        out.probability = module.number("probability", 1, 0, 1);
        const std::int64_t flags = module.flags(kPointsAtParticles | kRestartsWithPeriods);
        // Without its flag it is not read, and so is listed.
        if ((flags & kPointsAtParticles) != 0) out.pointsFrom = module.point("controlpointstartindex");
        out.restarts = (flags & kRestartsWithPeriods) != 0;
        m_out.children.push_back(std::move(out));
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
        // The last of a kind is what particles are given.
        const auto own = [&](ParticleInitializer::Kind kind) {
            const auto last = std::ranges::find(m_out.initializers.rbegin(), m_out.initializers.rend(), kind, &ParticleInitializer::kind);
            return last != m_out.initializers.rend() && last->own;
        };
        m_out.ignored.lifetime = m_out.ignored.lifetime || own(ParticleInitializer::Kind::Lifetime);
        m_out.ignored.size = m_out.ignored.size || own(ParticleInitializer::Kind::Size);
        m_out.ignored.color = m_out.ignored.color || own(ParticleInitializer::Kind::Color);
        // Before anything asks for places().
        for (const ParticleSprite& sprite : m_out.sprites) {
            if (sprite.rope && sprite.rope->trail) m_out.trailEvery = std::max(m_out.trailEvery, sprite.rope->trail->length / kMaxTrailPlaces);
        }
        double most = 0;
        for (ParticleEmitter& emitter : m_out.emitters) {
            most += emitter.mostAlive(m_out.longestLife(), 1) + (emitter.burstsAgain() ? 0 : emitter.instantaneous);
            // Only now that what the file asks for is weighed.
            emitter.instantaneous = std::min(emitter.instantaneous, kMaxLiveParticles);
        }
        if (const std::uint32_t places = m_out.places(); std::min(most, double(m_out.maxCount)) > places) leaveOut(std::format("more than {} particles at once", places));
        // Without the missing motion they would lie on one another as a bright spot, where the author's spread out.
        const bool moves = m_ownPlaces || (m_moves && std::max(m_ownSpeed, m_pushes) > 0);
        const auto& [places, speeds] = m_missing;
        const Missing& missing = m_moves && speeds.reach > places.reach ? speeds : places;
        if (moves || m_spread >= m_width) return;
        m_out.needsPath = m_travels || (m_moves && m_pathPushes > 0);
        if (!m_out.needsPath && missing.reach * m_out.longestLife() > m_width) astray("the " + missing.part + " that spreads it");
    }

    const Json& m_file;
    ParticleSystem m_out;
    // Where leaveOut() lists.
    std::vector<std::string>* m_leaves = &m_out.leftOut;
    // For what of each is not read, listed where something goes by it.
    std::array<std::optional<Module>, kControlPoints> m_points{};
    std::size_t m_renderers = 0;
    std::string m_otherRenderer;
    bool m_moves = false;
    // The widest particle there may be (ParticleLook::width), how far from the emitters' origins they start, how fast its own motion takes them, and how fast
    // what is left out would.
    double m_width = kDefaultParticleSize / 2;
    double m_spread = 0;
    double m_ownSpeed = 0;
    // The strongest force on them, and whether something else puts them apart.
    double m_pushes = 0;
    bool m_ownPlaces = false;
    // What a path of the scene's does to them, where there is one: takes them along, and the strongest force.
    bool m_travels = false;
    double m_pathPushes = 0;
    // Those its operators' remaps take so far.
    int m_noises = 0;
    // Of what is not run, the part that would have carried them furthest a second; one for each Carried.
    struct Missing {
        double reach = 0;
        std::string part;
    };
    std::array<Missing, 2> m_missing;
};

// Within what one number of a file may be, as children's places multiply however deep they nest.
PuppetMatrix bounded(PuppetMatrix m)
{
    for (double& v : m) v = std::clamp(v, -kMost, kMost);
    return m;
}

// `without`: the files that have no system, once each.
void place(const ParticleSystems& systems, const std::string& file, const PuppetMatrix& at, std::optional<std::size_t> parent, const ParticleChild& as,
           std::vector<const std::string*>& above, std::vector<PlacedParticles>& out, std::vector<PlacedParticles>& without)
{
    const auto leave = [&](std::string why) {
        if (without.size() > kMaxLayerSystems || std::ranges::contains(without, file, &PlacedParticles::file)) return;
        if (without.size() == kMaxLayerSystems) why = "it and those after it are not drawn either";
        without.push_back({.file = file, .error = std::move(why)});
    };
    if (std::ranges::any_of(above, [&](const std::string* parent) { return *parent == file; })) {
        // Beside itself it is there once; where anything on the way round is set off, that would go on.
        bool sets = as.how != ParticleChild::How::Beside;
        for (auto on = parent; on && out[*on].file != file; on = out[*on].parent) sets = sets || out[*on].child.how != ParticleChild::How::Beside;
        if (sets) leave("its own particles would set it off again");
        return;
    }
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
    const std::size_t self = out.size();
    PlacedParticles& made = out.emplace_back(PlacedParticles{.file = file, .system = system, .error = {}, .place = at, .parent = parent, .child = as});
    if (parent) {
        const PlacedParticles& above = out[*parent];
        const bool beside = as.how == ParticleChild::How::Beside;
        made.copied = above.copied || !beside;
        // Beside the layer's own system, and with nothing that goes by it in turn: all that the stock files have it for.
        const bool supported = beside && *parent == 0 && system->children.empty();
        made.child.restarts = as.restarts && supported && above.system->periodsEvery() > 0;
        made.restartLeftOut = as.restarts && !supported;
    }
    above.push_back(&file);
    for (const ParticleChild& child : system->children) {
        place(systems, child.file, bounded(product(at, poseMatrix(child.pose))), self, child, above, out, without);
    }
    above.pop_back();
}

// Whether that place's point is at the pointer; or the system whose particles it is among, and the one of its children that has it there.
struct PointSource {
    bool pointer = false;
    std::optional<std::size_t> particles;
    std::size_t led = 0;
};
PointSource sourceOf(const std::vector<PlacedParticles>& placed, std::size_t place, std::size_t point)
{
    for (;;) {
        const PlacedParticles& at = placed[place];
        const ParticlePointRule& rule = at.system->pointRules[point];
        if (!at.parent || !rule.ofParent()) {
            const bool among = at.parent && rule.of == ParticlePointRule::Of::System && at.child.pointsFrom && point >= *at.child.pointsFrom;
            return {rule.of == ParticlePointRule::Of::Pointer, among ? at.parent : std::nullopt, place};
        }
        place = *at.parent;
        point = rule.parent;
    }
}
// Calls `each` with the source of each point the particles of that place go by.
template <class Each> void eachSource(const std::vector<PlacedParticles>& placed, std::size_t place, Each&& each)
{
    const std::array<bool, kControlPoints> used = placed[place].system->pointsUsed();
    for (std::size_t point = 0; point < kControlPoints; ++point) {
        if (used[point]) each(sourceOf(placed, place, point));
    }
}

} // namespace

const Json& plainValue(const Json& written)
{
    const Json* found = &written;
    while (found->is_object()) {
        const auto inside = found->find("value");
        if (inside == found->end()) break;
        found = &*inside;
    }
    return *found;
}

bool isOff(const Json& value)
{
    if (value.is_boolean()) return !value.get<bool>();
    if (value.is_number()) return value.get<double>() == 0;
    if (!value.is_string()) return value.empty();
    const auto& written = value.get_ref<const std::string&>();
    const auto numbers = numberList(written, 4);
    return written.empty() || (numbers && std::ranges::all_of(*numbers, [](double n) { return n == 0; }));
}

bool isDriven(const Json& written)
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

double ParticleEmitter::mostAlive(double life, double count) const
{
    const double lasts = duration > 0 ? std::min(life, duration) : life;
    double most = std::ceil((singly ? std::min(rate * count, kMostSingly) : rate * count) * lasts);
    // As many bursts as may begin while the first one's particles live.
    if (burstsAgain()) most += instantaneous * (std::floor(lasts / std::max(periodic->durationMin + periodic->delayMin, kShortestPeriod)) + 1);
    return most;
}

std::uint32_t ParticleSystem::trailPlaces(const ParticleSprite::Rope::Trail& trail) const
{
    return std::uint32_t(std::min(std::ceil(trail.length / trailEvery - 1e-6), double(kMaxTrailPlaces)));
}

std::uint32_t ParticleSystem::quadsEach() const
{
    std::uint32_t each = std::ranges::any_of(sprites, [](const ParticleSprite& sprite) { return !sprite.rope; });
    for (const ParticleSprite& sprite : sprites) {
        if (sprite.rope) each += quadsEach(*sprite.rope);
    }
    return std::clamp(each, 1u, kMaxLiveParticles);
}

double ParticleSystem::ropeRepeat(double count, double lifetime) const
{
    double lasting = 0, ending = 0, once = 0;
    for (const ParticleEmitter& emitter : emitters) {
        (emitter.duration > 0 ? ending : lasting) += emitter.mostAlive(longestLife() * lifetime, count);
        if (!emitter.burstsAgain()) once += emitter.instantaneous;
    }
    for (const double source : {lasting, ending, once}) {
        if (source >= 2) return std::max(std::min<double>(source, places()), 2.0);
    }
    return std::max<double>(places(), 2.0);
}

double ParticleSystem::givenIn(double seconds, double count) const
{
    double most = 0;
    for (const ParticleEmitter& emitter : emitters) most += emitter.mostAlive(seconds, count) + (emitter.burstsAgain() ? 0 : emitter.instantaneous);
    return most;
}

ParticleSpan spanOf(const ParticleSystem& system, double lifetime)
{
    return {std::max(system.lasts(lifetime) - system.startTime, 0.0), system.longestLife() * lifetime};
}

double ParticleSystem::periodsEvery() const
{
    // A second's of all its emitters.
    double most = 0;
    for (const ParticleEmitter& emitter : emitters) {
        if (emitter.periodic) most += 1 / std::max(emitter.periodic->durationMin + emitter.periodic->delayMin, kShortestPeriod);
    }
    return most > 0 ? 1 / most : 0;
}

double copiesEach(const ParticleSystem& parent, const ParticleChild& child, const ParticleSpan& own, double count, double lifetime)
{
    using enum ParticleChild::How;
    if (child.how == Beside) return 1;
    // Those that die within a while were given off within that and the longest life before it.
    const double each = (child.how == Follows ? own.lingers : own.lasts) + (child.how == AtBirth ? 0 : parent.longestLife() * lifetime);
    return std::min(double(child.most), parent.givenIn(std::min(each, kMostSeconds), count) + 1);
}

double copiesHeld(const ParticleSystem& system, double count, double lifetime)
{
    return std::clamp(std::floor(kMaxLiveParticles / system.quadsEach() / std::max(system.livesAtOnce(count, lifetime), 1.0)), 1.0, double(kMaxCopies));
}

double ParticleSystem::lasts(double lifetime) const
{
    double longest = 0;
    for (const ParticleEmitter& emitter : emitters) {
        if (!(emitter.rate > 0) && !emitter.burstsAgain()) continue;
        if (emitter.duration == 0) return std::numeric_limits<double>::infinity();
        longest = std::max(longest, emitter.duration);
    }
    return longest + longestLife() * lifetime;
}

std::array<double, 2> ParticleRemap::firstBounds() const
{
    constexpr double kEndless = std::numeric_limits<double>::infinity();
    const double lowest = input == Input::Life || input == Input::Day || input == Input::Runtime || input == Input::SystemTime || input == Input::Speed ||
                                  input == Input::Distance || input == Input::Between ? 0 : -kEndless;
    const double highest = input == Input::Life ? 0 : input == Input::Day ? 1 : kEndless;
    // How far through its range that is.
    const auto through = [&](double value) {
        const double wide = inputMax - inputMin;
        return wide != 0 ? std::clamp((value - inputMin) / wide, 0.0, 1.0) : double(value >= inputMax);
    };
    auto [from, to] = std::minmax({through(lowest), through(highest)});
    if (wave == Wave::Sine) {
        std::tie(from, to) = waveScale != 0 ? std::minmax({from * waveScale, to * waveScale}) : std::pair(0.0, 0.0);
        // Its crests are at a half and every second one from there, its troughs at one and a half.
        const auto passes = [&](double first) { return !(to - from < 2) || std::ceil((from - first) / 2) * 2 + first <= to; };
        const double a = std::sin(from * std::numbers::pi), b = std::sin(to * std::numbers::pi);
        const bool falls = passes(1.5), rises = passes(0.5);
        from = falls ? -1 : std::min(a, b);
        to = rises ? 1 : std::max(a, b);
    } else if (wave != Wave::None) {
        from = 0;
        to = 1;
    }
    const auto given = [&](double at) {
        const double wide = outputMax[0] - outputMin[0], out = wide != 0 ? std::clamp(outputMin[0] + wide * at, -kMostKept, kMostKept) : outputMin[0];
        return limits ? std::clamp(out, 0.0, 1.0) : out;
    };
    const auto [least, most] = std::minmax({given(from), given(to)});
    return {least, most};
}

double ParticleSystem::longestLife() const
{
    // The last one is what they are given.
    double life = kDefaultParticleLife;
    for (const ParticleInitializer& given : initializers) {
        if (given.kind == ParticleInitializer::Kind::Lifetime) life = std::max(given.min[0], given.max[0]);
        if (given.kind != ParticleInitializer::Kind::Remap || given.remap.output != ParticleRemap::Output::Lifetime) continue;
        const ParticleRemap& remap = given.remap;
        const auto [least, most] = remap.firstBounds();
        const double after = std::clamp(std::max(remap.of(life, least), remap.of(life, most)), 0.0, kLongestParticleLife);
        // Where a point it goes by may not be there, it may not be run.
        const auto stands = [&](std::size_t point) { return pointRules[point].of == ParticlePointRule::Of::System; };
        const bool runs = !remap.readsPoint() || (stands(remap.from[0]) && (remap.input != ParticleRemap::Input::Between || stands(remap.from[1])));
        life = runs ? after : std::max(life, after);
    }
    return life;
}

bool ParticleSystem::hears() const
{
    const auto listens = [](const auto& part) {
        if constexpr (requires { part.hears; }) return part.hears.has_value();
        else return false;
    };
    return std::ranges::any_of(emitters, listens) ||
           std::ranges::any_of(initializers, [&](const ParticleInitializer& given) { return std::visit(listens, given.placing); }) ||
           std::ranges::any_of(operators, [&](const ParticleOperator& each) { return std::visit(listens, each); });
}

std::array<bool, kControlPoints> ParticleSystem::pointsUsed() const
{
    std::array<bool, kControlPoints> out{};
    for (const ParticleEmitter& emitter : emitters) {
        if (emitter.controlPoint) out[*emitter.controlPoint] = true;
    }
    const auto uses = [&](const auto& part) {
        using Part = std::remove_cvref_t<decltype(part)>;
        if constexpr (std::is_same_v<Part, ParticleRemap>) {
            if (part.readsPoint()) out[part.from[0]] = true;
            if (part.input == ParticleRemap::Input::Between) out[part.from[1]] = true;
            if (part.output == ParticleRemap::Output::Distance) out[part.to] = true;
        } else if constexpr (std::is_same_v<Part, ParticleWall>) {
            if (part.point) out[*part.point] = true;
        } else if constexpr (std::is_same_v<Part, ParticleLine> || std::is_same_v<Part, ParticleStretch>) out[part.from] = out[part.to] = true;
        else if constexpr (requires { part.point; }) out[part.point] = true;
    };
    for (const ParticleInitializer& given : initializers) {
        std::visit(uses, given.placing);
        if (given.kind == ParticleInitializer::Kind::Remap) uses(given.remap);
    }
    for (const ParticleOperator& each : operators) std::visit(uses, each);
    return out;
}

std::array<bool, kParticleLoans> ParticleSystem::borrows() const
{
    std::array<bool, kParticleLoans> out{};
    for (const ParticleEmitter& emitter : emitters) {
        if (const auto loan = emitter.borrows()) out[std::size_t(*loan)] = true;
    }
    for (const ParticleOperator& each : operators) {
        const auto* wall = std::get_if<ParticleWall>(&each);
        if (std::holds_alternative<ParticleTravel>(each) || std::holds_alternative<ParticleCurrent>(each)) out[std::size_t(ParticleLoan::Path)] = true;
        if (wall != nullptr && wall->shape == ParticleWall::Shape::Bones) out[std::size_t(ParticleLoan::Bones)] = true;
    }
    return out;
}

bool ParticleSystem::followsPointer() const
{
    const auto under = [](const ParticleOperator& each) {
        const auto* pull = std::get_if<ParticlePull>(&each);
        return pull != nullptr && pull->underPointer;
    };
    const auto points = pointsUsed();
    for (std::size_t i = 0; i < kControlPoints; ++i) {
        if (points[i] && pointRules[i].of == ParticlePointRule::Of::Pointer) return true;
    }
    return std::ranges::any_of(operators, under);
}

bool ParticleSystem::stepped() const
{
    return std::ranges::any_of(operators, [](const ParticleOperator& each) {
        if (const auto* movement = std::get_if<ParticleMovement>(&each)) {
            return movement->gravityLimit > 0 || movement->onlyMoving || !movement->term.always();
        }
        if (const auto* turning = std::get_if<ParticleTurning>(&each)) return !turning->term.always();
        if (const auto* taken = std::get_if<ParticleInherit>(&each)) {
            return taken->what == ParticleInherit::What::Velocity || taken->what == ParticleInherit::What::AngularVelocity;
        }
        return isForce(each);
    });
}

bool leaveOut(std::vector<std::string>& list, std::string part)
{
    if (list.size() <= kMostLeftOut && !std::ranges::contains(list, part)) list.push_back(list.size() < kMostLeftOut ? std::move(part) : "more");
    return list.size() <= kMostLeftOut;
}

ParticleSystem readParticleSystem(const Json& file) { return Reader(file).read(); }

std::vector<PlacedParticles> placedParticles(const ParticleSystems& systems, const std::string& file, bool pathThere)
{
    std::vector<PlacedParticles> out;
    std::vector<PlacedParticles> without;
    std::vector<const std::string*> above;
    place(systems, file, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, std::nullopt, {}, above, out, without);
    // Each after its parent: from the last on, what runs beside one is known before that counts.
    std::vector<ParticleSpan> spans(out.size());
    for (std::size_t i = out.size(); i-- > 0;) {
        if (out[i].system == nullptr) continue;
        spans[i].join(spanOf(*out[i].system, 1));
        if (out[i].parent && out[i].child.how == ParticleChild::How::Beside) spans[*out[i].parent].join(spans[i]);
    }
    // Whether the particles of one are there, and where its files have them. None by its author's choice are no wrong ones.
    const auto right = [&](std::size_t place) { return out[place].reached && out[place].system->runs(); };
    const auto wrong = [&](std::size_t place) { return !out[place].reached || (out[place].system->maxCount > 0 && out[place].system->astray); };
    // Whether a copy is there to be, whatever its own points go by.
    std::vector<bool> there(out.size(), true);
    for (std::size_t i = 0; i < out.size(); ++i) {
        PlacedParticles& each = out[i];
        if (each.system == nullptr) continue;
        if (each.copied) {
            const PlacedParticles& above = out[*each.parent];
            each.copies = std::min(above.copies * copiesEach(*above.system, each.child, spans[i], 1, 1), 1e9);
            there[i] = each.child.how == ParticleChild::How::Beside ? there[*each.parent] : right(*each.parent);
        }
        each.reached = there[i];
        eachSource(out, i, [&](const PointSource& source) { each.reached = each.reached && !(source.particles && wrong(*source.particles)); });
        each.strays = !pathThere && each.system->needsPath && each.system->maxCount > 0;
        each.reached = each.reached && !each.strays;
    }
    std::ranges::move(without, std::back_inserter(out));
    return out;
}

std::vector<ParticleNeed> needOf(const std::vector<PlacedParticles>& placed, const std::vector<bool>& seen)
{
    std::vector<ParticleNeed> out(placed.size());
    // Each after its parent: from the last on, what goes by one is known before that counts.
    for (std::size_t i = placed.size(); i-- > 0;) {
        out[i].runs = out[i].runs || seen[i];
        if (!out[i].runs) continue;
        if (placed[i].copied || placed[i].child.restarts) out[*placed[i].parent].runs = true;
        eachSource(placed, i, [&](const PointSource& source) {
            if (source.particles) out[source.led].led = out[source.led].runs = out[*source.particles].runs = true;
        });
    }
    // What the origins of one's copies follow, which it shares with what runs beside it.
    std::vector<ParticleNeed> origins(placed.size());
    const auto follow = [](ParticleNeed& one, const ParticleNeed& other) {
        one.pointer = one.pointer || other.pointer;
        one.sound = one.sound || other.sound;
    };
    for (std::size_t i = 0; i < placed.size(); ++i) {
        const PlacedParticles& each = placed[i];
        if (each.system == nullptr) continue;
        if (each.copied) follow(origins[i], each.child.how == ParticleChild::How::Beside ? origins[*each.parent] : out[*each.parent]);
        follow(out[i], origins[i]);
        out[i].pointer = out[i].pointer || each.system->followsPointer();
        out[i].sound = out[i].sound || each.system->hears();
        eachSource(placed, i, [&](const PointSource& source) {
            out[i].pointer = out[i].pointer || source.pointer;
            if (source.particles) follow(out[i], out[*source.particles]);
        });
    }
    return out;
}

} // namespace wallpaperx::we
