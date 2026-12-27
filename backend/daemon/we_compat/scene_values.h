// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The values a scene's fields take at a moment of its run: what a script last gave one, else every setting at the
// value last given and its keyframe animations that far along. No script is run here (we_scripts/scene_scripts.h).

#include "particle_motion.h"
#include "playback.h"
#include "scene.h"
#include "we_project.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace wallpaperx::we {

// One to four numbers, held in place: a shader constant's, or what a setting gives a field.
struct Numbers {
    std::array<double, 4> values{};
    std::uint8_t count = 0;

    // A view into this object, so of a named one only.
    std::span<const double> span() const& { return {values.data(), count}; }
    std::span<const double> span() const&& = delete;
};
// No more than four are kept.
Numbers numbersOf(std::span<const double> from);

// What a script gives a field, in scene.json's units: angles in radians. A number is one Numbers.
using ScriptValue = std::variant<bool, Numbers, std::string>;

// Where a field's value is held while it is a script's.
struct ScriptGiven {
    // Nothing: the field is the settings' and its own animation's.
    std::optional<ScriptValue> value;
    // Moves whenever what the field shows may have changed by the scripts; never twice to one number, for any field.
    std::uint64_t moved = 0;
};

// Where a script's word on how something plays is held: a keyframe animation, for every field it is the one of, or a layer's
// sprite sheet.
struct ScriptRun {
    Playback playback;
    // As ScriptGiven's, and of the same numbers.
    std::uint64_t moved = 0;
};

// The same for whether a layer's particles run.
struct ScriptParticles {
    ParticleRun run;
    std::uint64_t moved = 0;
};

// What scripts have a sound layer do. `starts`: how often they had it begin anew, from its beginning.
struct SoundRun {
    enum class Phase : std::uint8_t { Plays, Paused, Stopped };
    Phase phase = Phase::Plays;
    std::uint64_t starts = 0;
    bool operator==(const SoundRun&) const = default;
};
// And what has become of that, which only the player knows: Waits between two sounds of one that plays at random, Ended for one that
// has come to its end or has nothing to play. Not of one paused or stopped.
enum class SoundStands : std::uint8_t { Sounds, Waits, Ended };

// Some 30 years. An author may write any number, and the clocks count in nanoseconds: what is not due by then never is.
inline constexpr double kSceneEnd = 1e9;
// When something of a scene is due, in its seconds; nothing for never.
inline std::optional<double> sceneMoment(double seconds)
{
    return seconds >= 0 && seconds < kSceneEnd ? std::optional(seconds) : std::nullopt;
}

// A wallpaper's settings as fields read them. A text or combo value's numbers are parsed when it is
// set, and a field finds its settings once (Resolved), so reading a bound field neither allocates nor
// searches.
class SettingValues {
public:
    SettingValues() = default;
    explicit SettingValues(std::span<const Setting> settings);

    // Gives the setting of this name the value, adding it if there is none. Whether its value changed. Not a picture's: no field can
    // be bound to one, and the scripts are not told where the user's files are.
    bool set(const Setting& setting);
    // How many set() calls changed a value: what was worked out from the values is current while this is.
    std::uint64_t changes() const { return m_changes; }

    struct Held {
        std::string name;
        Setting::Value value;
        // A colour's three, a slider's one, a checkbox's 1 or 0, the numbers a text holds
        // (we_numbers.h); nothing for a text that is not a number list, or a setting with no value.
        std::optional<Numbers> numbers;
    };
    // Where the setting of this name is held, for at(). One not given yet is held from now on with no
    // value, which reads as a setting there is not; so an index never changes and never stops being
    // valid, whatever set() does later.
    std::size_t index(std::string_view name);
    const Held& at(std::size_t index) const { return m_held[index]; }
    // By that index. Not past a later set() or index().
    std::span<const Held> all() const { return m_held; }

private:
    std::vector<Held> m_held;
    std::uint64_t m_changes = 0;
};

struct Moment {
    const SettingValues& settings;
    // Since the scene started; a negative one reads as 0.
    double seconds = 0;
    KeyframeTiming timing = kKeyframeTiming;
};

// The setting each source of a field is bound to, the field's own first and then each written within
// it, as SettingValues::index() gives it; 0, unread, for a source that is not a binding.
std::vector<std::size_t> settingIndices(const Source& source, const std::vector<FieldLayer>& within, SettingValues& settings);

// A field with the settings it is bound to found once. Read it only with the SettingValues it was
// made with, or a copy of them. `given` is where a script's value for it is held, of the field's own kind and with
// as many numbers as it is written with; `run` where its word on the field's animation is. Both must outlive the field.
// Null: no script can give it one.
template <class T> class Resolved {
public:
    Resolved() = default;
    Resolved(Field<T> field, SettingValues& values, const ScriptGiven* given = nullptr, const ScriptRun* run = nullptr)
        : m_field(std::move(field)), m_settings(settingIndices(m_field.source, m_field.within, values)), m_given(given), m_run(run)
    {
    }

    const Field<T>& field() const { return m_field; }
    std::span<const std::size_t> settings() const { return m_settings; }
    // What a script gave it; null for nothing.
    const ScriptValue* given() const { return m_given != nullptr && m_given->value ? &*m_given->value : nullptr; }
    // How its animation plays; null for as the scene has it.
    const Playback* playback() const { return m_run != nullptr ? &m_run->playback : nullptr; }
    std::uint64_t moved() const { return std::max(m_given != nullptr ? m_given->moved : 0, m_run != nullptr ? m_run->moved : 0); }
    // A script can give it a value, or say how its animation plays.
    bool scripted() const { return m_given != nullptr || m_run != nullptr; }

private:
    Field<T> m_field;
    std::vector<std::size_t> m_settings;
    const ScriptGiven* m_given = nullptr;
    const ScriptRun* m_run = nullptr;
};

// What a script gave stands before everything. Otherwise, outermost first: a binding to a setting there is, whose value suits the field, gives that value; one
// to a setting there is not, or whose value does not suit the field, passes to the field written
// inside it. A keyframe animation gives its curves' values, bound or not (a value both bound and
// animated follows its animation; the setting is ignored), added to the written value when relative,
// component by component, the written value standing for a component without a channel. Otherwise
// the written value. One number fills every component of a vector field and of a constant written
// with several. None of these allocates.
//
// An animation's playhead, in frames, is the whole frames passed after `seconds` at its fps (Stepped)
// or `seconds` times its fps (Continuous): left at 0 when it starts paused (only a script starts one);
// when the mode is single, held at its length from `length / fps` seconds on, which it reaches
// exactly; when it loops, taken modulo its length after stepping, so a loop starts over on a frame,
// and a Stepped loop whose length one frame is a whole multiple of (1, 0.5, 0.25) never leaves frame 0;
// when the mode is mirror, going to its length and back to 0 (INFERRED: from the name alone). All of it
// counts from where, when and how fast a script last had it play (playhead()).
//
// Between two keyframes the value follows the cubic Bezier curve from the first, through the first's
// front handle and the second's back handle (each an offset from its keyframe in halves of the frames
// between the two, Keyframe::Handle; a disabled handle is no offset), to the second, read at the
// playhead's frame. The usual handles, x 1 and y 0, ease out of the one and into the other. On
// a keyframe's frame the value is that keyframe's exactly. A handle reaching past the other keyframe
// is shortened along its own direction to end at it, and one pointing away from it is stood upright,
// so the curve has one value per frame. Keyframes sharing a frame are a step: before the frame the
// earlier one's curve, at it and after it the last one's value and curve, at frame 0 as anywhere.
//
// Outside the keyframes the nearest one's value stands, so a keyframe past the length shapes the
// curve before it and is never reached -- unless the animation loops with wraploop and its keyframes
// span less than its length: then the last keyframe leads on to the first one length later, and a
// keyframe outside 0..length is met one length earlier or later, where the playhead comes round to it.
double valueAt(const Resolved<double>& field, const Moment& at);
bool valueAt(const Resolved<bool>& field, const Moment& at);
Vec2 valueAt(const Resolved<Vec2>& field, const Moment& at);
Vec3 valueAt(const Resolved<Vec3>& field, const Moment& at);
Numbers valueAt(const Resolved<Constant>& field, const Moment& at);
// A text setting's words as given, empty ones too; the reader takes no animation on words. Valid until
// the settings, the field or what a script gave it change.
std::string_view valueAt(const Resolved<std::string>& field, const Moment& at);

// How a field goes on changing after `at`, by the keyframe animation it follows.
struct Change {
    // The next moment its value may differ from its value at `at`. Stepped: the animation's next whole
    // frame, and no later than the end of one that plays once; valueAt() holds until then, and reads
    // the new frame at it. Continuous: `at` itself.
    double seconds = 0;
    // The animation's own.
    double fps = 0;
};
// Nothing when the value never changes again while the settings and the scripts' values stand: a script gave it, no
// animation rules it, the
// animation starts paused, has run out, is a loop that never leaves frame 0, or has no channel whose
// keyframes differ.
std::optional<Change> nextChange(const Resolved<double>& field, const Moment& at);
std::optional<Change> nextChange(const Resolved<bool>& field, const Moment& at);
std::optional<Change> nextChange(const Resolved<Vec2>& field, const Moment& at);
std::optional<Change> nextChange(const Resolved<Vec3>& field, const Moment& at);
std::optional<Change> nextChange(const Resolved<Constant>& field, const Moment& at);
// Words have no animation.
inline std::optional<Change> nextChange(const Resolved<std::string>&, const Moment&) { return std::nullopt; }

inline Track trackOf(const Animation& animation) { return {animation.length, animation.fps, animation.mode}; }
// As the scene has it, until a script says otherwise.
inline Playback playbackOf(const Animation& animation) { return {.playing = !animation.startPaused}; }

inline const Animation* animationOf(const Source& source)
{
    if (const auto* bound = std::get_if<BoundAndAnimated>(&source)) return &bound->animation;
    return std::get_if<Animation>(&source);
}
// The one animation that can rule the field: the outermost. Null for none.
template <class T> const Animation* animationOf(const Field<T>& field)
{
    const Animation* found = animationOf(field.source);
    for (std::size_t i = 0; found == nullptr && i < field.within.size(); ++i) found = animationOf(field.within[i].source);
    return found;
}

// When the field changes for the last time, of one that goes on changing (nextChange()) by an animation that plays once.
template <class T> std::optional<double> lastChange(const Resolved<T>& field, const Moment& at)
{
    const Animation* animation = animationOf(field.field());
    if (animation == nullptr || animation->mode != PlayMode::Single || !nextChange(field, at)) return std::nullopt;
    return endOf(trackOf(*animation), field.playback() != nullptr ? *field.playback() : playbackOf(*animation));
}

// Whether no setting and no passing of time changes the field: it is written plainly.
template <class T> bool fixed(const Field<T>& field)
{
    if (!std::holds_alternative<Fixed>(field.source)) return false;
    for (const FieldLayer& layer : field.within) {
        if (!std::holds_alternative<Fixed>(layer.source)) return false;
    }
    return true;
}

inline Track trackOf(const PuppetAnimation& animation) { return {double(animation.frames), animation.fps, animation.mode}; }
// A puppet's animation layer's rate written plainly is its playback's own, which scripts read and set; one a setting or
// keyframes give multiplies the playback's instead, as it goes.
inline Playback playbackOf(const AnimationLayer& layer)
{
    return {.rate = fixed(layer.rate) ? std::clamp(layer.rate.value, -kMaxPlaybackRate, kMaxPlaybackRate) : 1.0};
}

// Whether the field, or one written inside it, is both bound to a setting and animated.
template <class T> bool boundAndAnimated(const Field<T>& field)
{
    if (std::holds_alternative<BoundAndAnimated>(field.source)) return true;
    for (const FieldLayer& layer : field.within) {
        if (std::holds_alternative<BoundAndAnimated>(layer.source)) return true;
    }
    return false;
}

} // namespace wallpaperx::we
