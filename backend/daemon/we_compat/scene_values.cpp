// SPDX-License-Identifier: GPL-2.0-or-later

#include "scene_values.h"

#include "we_numbers.h"

#include <algorithm>
#include <cmath>
#include <type_traits>

namespace wallpaperx::we {

Numbers numbersOf(std::span<const double> from)
{
    Numbers out;
    out.count = std::uint8_t(std::min(from.size(), out.values.size()));
    std::copy_n(from.begin(), out.count, out.values.begin());
    return out;
}

namespace {

Numbers written(double value) { return numbersOf({&value, 1}); }
Numbers written(bool value) { return written(value ? 1.0 : 0.0); }
Numbers written(const Vec2& value) { return numbersOf(value); }
Numbers written(const Vec3& value) { return numbersOf(value); }
Numbers written(const Constant& value) { return numbersOf(value); }

std::optional<Numbers> settingNumbers(const Setting::Value& value)
{
    if (const bool* on = std::get_if<bool>(&value)) return written(*on);
    if (const double* number = std::get_if<double>(&value)) return written(*number);
    if (const Setting::Rgb* rgb = std::get_if<Setting::Rgb>(&value)) return numbersOf(*rgb);
    if (const std::string* text = std::get_if<std::string>(&value)) {
        Numbers out;
        if (const auto count = readNumbers(*text, out.values)) {
            out.count = std::uint8_t(*count);
            return out;
        }
    }
    return std::nullopt;
}

// A combo's chosen option against the condition; a number or checkbox against the number it names,
// and a checkbox also against "true" or "false". script_library.js's holds() does the same for a script's options.
std::optional<Numbers> conditionHolds(const SettingValues::Held& setting, const std::string& condition)
{
    if (const std::string* text = std::get_if<std::string>(&setting.value)) return written(*text == condition);
    if (const bool* on = std::get_if<bool>(&setting.value); on != nullptr && (condition == "true" || condition == "false")) {
        return written(*on == (condition == "true"));
    }
    const auto wanted = numberArray<1>(condition);
    if (!setting.numbers || !wanted || setting.numbers->count != 1) return std::nullopt;
    return written(setting.numbers->values[0] == (*wanted)[0]);
}

std::optional<Numbers> bound(const Binding& binding, const SettingValues::Held& setting)
{
    return binding.condition ? conditionHolds(setting, *binding.condition) : setting.numbers;
}

// `given` in place of `written`, when they suit it: one for every component, or as many. Nothing
// when they do not.
std::optional<Numbers> fitted(const Numbers& given, const Numbers& written, bool anyCount)
{
    if (given.count == 1 && written.count > 1) {
        Numbers out = written;
        out.values.fill(given.values[0]);
        return out;
    }
    if (anyCount && given.count > 0) return given;
    if (given.count == written.count) return given;
    return std::nullopt;
}

// A field without its type.
struct Chain {
    const Source& source;
    const std::vector<FieldLayer>& within;
    std::span<const std::size_t> settings;
    Numbers written;
    // A shader constant, which takes as many numbers as the setting gives, unless one fills every
    // component it is written with.
    bool anyCount = false;
    // A script's; null for none.
    const Numbers* given = nullptr;
};

template <class T> Chain chain(const Resolved<T>& field)
{
    const ScriptValue* given = field.given();
    return {field.field().source, field.field().within, field.settings(), written(field.field().value), std::is_same_v<T, Constant>,
            given != nullptr ? std::get_if<Numbers>(given) : nullptr};
}

// What decides a field's value: an animation, a setting's numbers, or neither (the written value).
struct Ruling {
    const Animation* animation = nullptr;
    std::optional<Numbers> bound;
};

Ruling ruling(const Chain& chain, const SettingValues& settings)
{
    const Source* source = &chain.source;
    for (std::size_t i = 0;; ++i) {
        if (const auto* animation = std::get_if<Animation>(source)) return {animation, std::nullopt};
        if (const auto* both = std::get_if<BoundAndAnimated>(source)) return {&both->animation, std::nullopt};
        if (const auto* binding = std::get_if<Binding>(source)) {
            if (const auto given = bound(*binding, settings.at(chain.settings[i]))) {
                if (const auto value = fitted(*given, chain.written, chain.anyCount)) return {nullptr, value};
            }
        }
        if (i == chain.within.size()) return {};
        source = &chain.within[i].source;
    }
}

// The whole frames passed after `seconds`: the last n with n / fps <= seconds, by that very division,
// so that the moment (n + 1) / fps, which nextChange() names, is one at which the frame is n + 1.
double framesPassed(double fps, double seconds)
{
    const double n = std::floor(seconds * fps);
    if ((n + 1) / fps <= seconds) return n + 1;
    if (n / fps > seconds) return n - 1;
    return n;
}

// When an animation that plays once reaches its length, and stops.
double lastSecond(const Animation& animation) { return animation.length / animation.fps; }

struct Playhead {
    double frame = 0;
    // Whether a later moment finds it elsewhere.
    bool moving = false;
};

Playhead playhead(const Animation& animation, double seconds, KeyframeTiming timing)
{
    if (animation.startPaused || !(animation.fps > 0) || !(animation.length > 0)) return {};
    const bool once = animation.mode == Animation::Mode::Single;
    if (once && seconds >= lastSecond(animation)) return {animation.length, false};
    const double passed = timing == KeyframeTiming::Stepped ? framesPassed(animation.fps, seconds) : seconds * animation.fps;
    if (once) return {std::min(passed, animation.length), true};
    // A length one frame is a whole multiple of has every whole frame at the loop's start; exactly so,
    // fmod being exact.
    const bool held = timing == KeyframeTiming::Stepped && std::fmod(1.0, animation.length) == 0;
    return {std::fmod(passed, animation.length), !held};
}

double cubic(double p0, double p1, double p2, double p3, double s)
{
    const double r = 1 - s;
    return r * r * r * p0 + 3 * r * r * s * p1 + 3 * r * s * s * p2 + s * s * s * p3;
}

struct Offset {
    double x = 0;
    double y = 0;
};

// A handle's offset as the curve takes it, the other keyframe being `span` frames away in
// `direction` (1 or -1).
Offset reach(const Keyframe::Handle& handle, double direction, double span)
{
    if (!handle.enabled) return {};
    const double toward = handle.x * direction;
    if (toward > span) return {direction * span, handle.y * (span / toward)};
    return {direction * std::max(toward, 0.0), handle.y};
}

// The curve from `a` at `aFrame` to `b` at `bFrame`, read at `frame`; at or outside either end, that
// keyframe's value exactly.
double between(const Keyframe& a, double aFrame, const Keyframe& b, double bFrame, double frame)
{
    const double span = bFrame - aFrame;
    const double x = frame - aFrame;
    if (!(x > 0)) return a.value;
    if (!(x < span)) return b.value;
    const Offset front = reach(a.front, 1, span);
    const Offset back = reach(b.back, -1, span);
    // Both handles lying along the straight line between the keyframes, the curve is that line.
    const double slope = (b.value - a.value) / span;
    if (front.y == slope * front.x && back.y == slope * back.x) return a.value + slope * x;
    // The curve's frame never falls as its parameter rises, both control points being within the
    // span, so halving finds the parameter at `frame`.
    double low = 0;
    double high = 1;
    for (int i = 0; i < 48; ++i) {
        const double mid = (low + high) / 2;
        (cubic(0, front.x, span + back.x, span, mid) < x ? low : high) = mid;
    }
    return cubic(a.value, a.value + front.y, b.value + back.y, b.value, (low + high) / 2);
}

double channelAt(const Animation& animation, const std::vector<Keyframe>& keys, double frame)
{
    if (keys.size() == 1) return keys.front().value;
    const Keyframe& first = keys.front();
    const Keyframe& last = keys.back();
    const bool wraps = animation.mode == Animation::Mode::Loop && animation.wrapLoop && animation.length > 0 &&
                       last.frame < first.frame + animation.length;
    if (wraps) {
        // Into the one length that starts at the first keyframe, which the keyframes and the way
        // back from the last to the first cover whole.
        frame = first.frame + std::fmod(frame - first.frame, animation.length);
        if (frame < first.frame) frame += animation.length;
    }
    // Past every keyframe on this frame, so the last of several there is the one read.
    const auto next = std::ranges::upper_bound(keys, frame, {}, &Keyframe::frame);
    if (next == keys.begin()) return first.value;
    if (next == keys.end()) {
        return wraps ? between(last, last.frame, first, first.frame + animation.length, frame) : last.value;
    }
    return between(*(next - 1), (next - 1)->frame, *next, next->frame, frame);
}

Numbers animated(const Animation& animation, const Numbers& written, double frame)
{
    Numbers out = written;
    for (std::size_t i = 0; i < out.count && i < animation.channels.size(); ++i) {
        if (animation.channels[i].empty()) continue;
        const double value = channelAt(animation, animation.channels[i], frame);
        out.values[i] = animation.relative ? written.values[i] + value : value;
    }
    return out;
}

double clock(const Moment& at) { return at.seconds > 0 ? at.seconds : 0; }

Numbers value(const Chain& chain, const Moment& at)
{
    if (chain.given != nullptr) return *chain.given;
    const Ruling rules = ruling(chain, at.settings);
    if (rules.animation == nullptr) return rules.bound.value_or(chain.written);
    return animated(*rules.animation, chain.written, playhead(*rules.animation, clock(at), at.timing).frame);
}

bool varies(const std::vector<Keyframe>& keys)
{
    if (keys.size() < 2) return false;
    return std::ranges::any_of(keys, [&](const Keyframe& key) {
        return key.value != keys.front().value || (key.front.enabled && key.front.y != 0) || (key.back.enabled && key.back.y != 0);
    });
}

std::optional<Change> change(const Chain& chain, const Moment& at)
{
    if (chain.given != nullptr) return std::nullopt;
    const Animation* animation = ruling(chain, at.settings).animation;
    const double seconds = clock(at);
    if (animation == nullptr || !playhead(*animation, seconds, at.timing).moving) return std::nullopt;
    const auto& channels = animation->channels;
    const std::size_t components = std::min<std::size_t>(chain.written.count, channels.size());
    if (!std::any_of(channels.begin(), channels.begin() + std::ptrdiff_t(components), varies)) return std::nullopt;
    if (at.timing == KeyframeTiming::Continuous) return Change{seconds, animation->fps};
    double next = (framesPassed(animation->fps, seconds) + 1) / animation->fps;
    if (animation->mode == Animation::Mode::Single) next = std::min(next, lastSecond(*animation));
    return Change{next, animation->fps};
}

} // namespace

SettingValues::SettingValues(std::span<const Setting> settings)
{
    for (const Setting& setting : settings) set(setting);
}

bool SettingValues::set(const Setting& setting)
{
    Held& held = m_held[index(setting.name)];
    if (held.value == setting.value) return false;
    held.value = setting.value;
    held.numbers = settingNumbers(setting.value);
    return true;
}

std::size_t SettingValues::index(std::string_view name)
{
    const auto held = std::ranges::find(m_held, name, &Held::name);
    if (held != m_held.end()) return std::size_t(held - m_held.begin());
    m_held.push_back({std::string(name), {}, std::nullopt});
    return m_held.size() - 1;
}

std::vector<std::size_t> settingIndices(const Source& source, const std::vector<FieldLayer>& within, SettingValues& settings)
{
    const auto of = [&](const Source& from) {
        const auto* binding = std::get_if<Binding>(&from);
        return binding ? settings.index(binding->setting) : 0;
    };
    std::vector<std::size_t> out{of(source)};
    for (const FieldLayer& layer : within) out.push_back(of(layer.source));
    return out;
}

double valueAt(const Resolved<double>& field, const Moment& at) { return value(chain(field), at).values[0]; }

bool valueAt(const Resolved<bool>& field, const Moment& at)
{
    if (const ScriptValue* given = field.given()) return std::get<bool>(*given);
    return value(chain(field), at).values[0] != 0.0;
}

Vec2 valueAt(const Resolved<Vec2>& field, const Moment& at)
{
    const Numbers out = value(chain(field), at);
    return {out.values[0], out.values[1]};
}

Vec3 valueAt(const Resolved<Vec3>& field, const Moment& at)
{
    const Numbers out = value(chain(field), at);
    return {out.values[0], out.values[1], out.values[2]};
}

Numbers valueAt(const Resolved<Constant>& field, const Moment& at) { return value(chain(field), at); }

std::string_view valueAt(const Resolved<std::string>& field, const Moment& at)
{
    if (const ScriptValue* given = field.given()) return std::get<std::string>(*given);
    const Source* source = &field.field().source;
    for (std::size_t i = 0;; ++i) {
        if (const auto* binding = std::get_if<Binding>(source); binding != nullptr && !binding->condition) {
            if (const auto* given = std::get_if<std::string>(&at.settings.at(field.settings()[i]).value)) return *given;
        }
        if (i == field.field().within.size()) return field.field().value;
        source = &field.field().within[i].source;
    }
}

std::optional<Change> nextChange(const Resolved<double>& field, const Moment& at) { return change(chain(field), at); }
std::optional<Change> nextChange(const Resolved<bool>& field, const Moment& at)
{
    return field.given() != nullptr ? std::nullopt : change(chain(field), at);
}
std::optional<Change> nextChange(const Resolved<Vec2>& field, const Moment& at) { return change(chain(field), at); }
std::optional<Change> nextChange(const Resolved<Vec3>& field, const Moment& at) { return change(chain(field), at); }
std::optional<Change> nextChange(const Resolved<Constant>& field, const Moment& at) { return change(chain(field), at); }

} // namespace wallpaperx::we
