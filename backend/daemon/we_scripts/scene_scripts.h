// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A scene's scripts, run in a process of their own (script_protocol.h), and what they make of the scene's
// values. A scene renderer makes it and reads its fields through given(); whoever keeps the scene's clock calls
// update(), once a frame.
//
// One of these answers for one scene on one size of screen: screens of the same size may share it, and
// screens of any size while screenRead() is false. Not for two threads at once.

#include "media_state.h"
#include "pointer.h"
#include "script_members.h"
#include "script_protocol.h"
#include "script_store.h"
#include "sound_levels.h"
#include "daemon/we_compat/particle_copies.h"
#include "daemon/we_compat/puppet_swing.h"
#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/scene_values.h"
#include "unique_fd.h"
#include "we_project.h"
#include "we_unmet.h"

#include <nlohmann/json_fwd.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <sys/types.h>

namespace wallpaperx::we {

// A process that has neither taken nor given a byte of a request for so long, whatever its own limits
// (script_protocol.h), is ended. Between two looks at it no more than kScriptUnlooked counts: the daemon may be away for
// hours, as from a paused scene.
inline constexpr std::chrono::seconds kScriptAnswerLimit{30};
inline constexpr std::chrono::seconds kScriptUnlooked{1};
// Processes one scene may lose before its scripts are given up. Each after the first starts without the
// scripts stopped so far, the one the last process died in among them.
inline constexpr int kMaxScriptProcesses = 3;
// How long the answer to come is waited for at the end, for what it says to keep: one takes well under a millisecond. Of all
// scenes together as the daemon ends.
inline constexpr std::chrono::milliseconds kLastAnswerWait{100};
// Of one script: errors told of that it goes on after, before only one more a minute is.
inline constexpr int kMaxScriptFailures = 3;

// A field of the scene that a script is bound to, or can read and write.
struct ScriptTarget {
    // As script_library.js numbers them.
    enum class Owner : std::uint8_t { Scene, Layer, Effect, Material, AnimationLayer, ParticleInstance };
    Owner owner = Owner::Layer;
    // Its place in Scene::objects; 0 for the scene's own.
    std::size_t object = 0;
    // Its effect's place in the layer's effects, or its animation layer's in the image's.
    std::size_t item = 0;
    // A material's in the effect's passes, as EffectInstance::passes counts them.
    std::size_t pass = 0;
    // As scene.json names the member: "origin", "text", a shader constant's name.
    std::string name;
    // Of a material's: EffectPassValues::unset has it, and shares. Of a particle layer's: ParticleObject::unset does.
    bool unset = false;
    bool share = false;
    bool operator==(const ScriptTarget&) const = default;
};

// The pointer over the screen as scripts are told of it: in the screen's pixels, y down, and in the scene's units, y up;
// whether the left button is down; how far the camera parallax then moves a layer of depth 1, in the scene's units; and how far the
// screen one that keeps to a side of it.
// Nothing: away.
struct ScriptPointerOver {
    Vec2 screen{};
    Vec2 world{};
    bool leftDown = false;
    Vec2 shift{};
    ScreenSides sides{};
};
using ScriptPointer = std::optional<ScriptPointerOver>;

// For the log, its text cleaned for one (log_escape.h) and short.
struct ScriptNote {
    // Stopped: past a limit, or the process died in it; the script runs no more. What it gave stands only where the scene
    // has nothing else: a field with a setting or an animation of its own follows that again, and an animation or particles it
    // started or stopped play as the scene has them. Broken: the same, but by its own errors. Failed: it threw, and goes on; no more than
    // kMaxScriptFailures say. Asked: for a member that is not there or does nothing (unmet()), told once a scene. Console: its own words.
    // Process: the scripts' process.
    using Kind = ScriptNoteKind;
    Kind kind = Kind::Process;
    // The script's, by its place in targets().
    std::optional<std::size_t> target;
    // Empty past what a scene may log.
    std::string text;
};

// What scripts have a puppet's bones do. For whoever places them, once a frame; a screen that shares them finds the same.
struct ScriptBones {
    struct Set {
        std::size_t bone = 0;
        // Its place in the scene, else in its parent's space.
        bool inScene = false;
        PuppetMatrix place{};
        bool operator==(const Set&) const = default;
    };
    struct Push {
        // Along the scene's axes, in units a second; and about its parent's, in radians a second.
        Vec3 way{};
        Vec3 turn{};
    };
    // In the frame, each bone's once, in their order.
    std::vector<Set> sets;
    // To be done once, and taken out: first what is reset, each by its PuppetSwing::Yields::resetWith; then the pushes by bone, none of which was
    // asked for before a reset of that bone.
    std::vector<std::size_t> resets;
    std::map<std::size_t, Push> pushes;
    void done() { resets.clear(), pushes.clear(); }
    // The SceneScripts::revision() of any one's last change.
    std::uint64_t moved = 0;
};

class SceneScripts {
public:
    struct Setup {
        // The wallpaperx-scene-scripts executable.
        std::filesystem::path program;
        // Of the screen, in pixels, and of the scene, in its own units.
        Vec2 screen{};
        Vec2 canvas{};
        // As sceneLanguage() gives one.
        std::string language = "en-us";
        // By place in Scene::objects, a layer's size where only its picture tells it. May be shorter than the scene; what it leaves
        // out is the size the scene gives, or nothing. A text's comes with lays().
        std::vector<std::optional<Vec2>> sizes;
        // By the same place, the composition layer whose rectangle ends what is seen of the layer, by its own; nothing for most. May be shorter too.
        std::vector<std::optional<std::size_t>> cutBy;
        // What the layers show that scripts may take hold of, each by its place in Scene::objects, which another file chosen by the
        // user changes (show()). Empty where no script asks for either kind.
        struct Pictures {
            // The sprite sheets: the layers showing one, and when each of its frames ends, from the first one's start; those of a still
            // picture without.
            struct Sheet {
                std::vector<std::size_t> layers;
                std::vector<double> ends;
                bool operator==(const Sheet&) const = default;
            };
            std::vector<Sheet> sheets;
            // Among those without, the layers showing one there was no room for, which the scripts are told cannot be had.
            std::vector<std::size_t> sheetsLeftOut;
            // The videos: the layers showing one, which so share how it plays, and its length in seconds; 0 where none is shown. `same`: a
            // number of the video's. Those of one, which other settings may part, play alike while they show it.
            struct Video {
                std::vector<std::size_t> layers;
                double seconds = 0;
                std::optional<std::size_t> same;
                bool operator==(const Video&) const = default;
            };
            std::vector<Video> videos;
            // Among those of length 0, the layers whose video cannot be played.
            std::vector<std::size_t> videosLeftOut;
            bool operator==(const Pictures&) const = default;
        };
        Pictures pictures;
        // The animations of puppets with a skeleton, whether or not their layer turns out to be drawn, which scripts may take
        // hold of: the layer's place in Scene::objects, the animation layer's among its own (ImageObject::animationLayers),
        // and what plays there and how, as the scene has it.
        struct Puppet {
            std::size_t layer = 0;
            std::size_t item = 0;
            Track track;
            Playback playback;
            std::string name;
        };
        std::vector<Puppet> puppets;
        // The bones of those puppets, by the layer's place, where a script may ask for them: each one's parent, before it, its place in
        // that as no animation has moved it, and the box around what it moves, from left and bottom to right and top, in its own space.
        struct Skeleton {
            struct Bone {
                std::string name;
                std::optional<std::size_t> parent;
                PuppetMatrix place{};
                std::optional<std::array<double, 4>> box;
                // A push that can move nothing is none.
                PuppetSwing::Yields yields;
            };
            std::size_t layer = 0;
            // Where the bones' space has its origin on the layer.
            Vec2 middle{};
            std::vector<Bone> bones;
        };
        std::vector<Skeleton> skeletons;
        ScriptStorage storage;
    };

    // A script as the scene has it, with its "scriptproperties", JSON.
    struct Written {
        ScriptTarget target;
        std::string script;
        std::string properties;
    };
    // Every script there is, in the order they run; without one there is nothing to make this for.
    static std::vector<Written> scriptsOf(const Scene& scene);

    // Whether some script of it may use localStorage, going by its text.
    static bool mayStore(const Scene& scene);

    // Starts nothing yet. Keeps what it needs of `scene`.
    SceneScripts(const Scene& scene, std::span<const Setting> settings, Setup setup);
    ~SceneScripts();
    SceneScripts(const SceneScripts&) = delete;
    SceneScripts& operator=(const SceneScripts&) = delete;

    // What changed since, told to the scripts at the next update(). Settings as SceneRenderer::apply() takes them.
    void apply(std::span<const Setting> settings);
    void resize(Vec2 screen);
    // Of the layers this was made with. Which share how a video plays stays as it was then.
    void show(Setup::Pictures pictures);
    // What plays on the computer; null for not known yet, which is as nothing playing. Told of when the scripts next run, and
    // where the song stands again at each whole second of it: what is worked out from what the player last said. Scripts
    // that started, or start again, are told what plays then, and nothing where nothing does.
    void setMedia(std::shared_ptr<const MediaState> media) { m_media = std::move(media); }
    // The one the values scripts gave go with, so that a picture never changes before what they do at its change.
    const std::shared_ptr<const MediaState>& media() const { return !m_listens || m_ended ? m_media : m_shownMedia; }
    // Some script that still runs is told of it.
    bool listens() const { return m_listens; }
    // The sound as it is to be heard when the scripts next run; and whether some script that still runs asks for it.
    void setSound(const SoundLevels& sound) { m_sound = sound; }
    bool hears() const { return m_hears; }
    // Where the pointer went next, told to the scripts while followsPointer(), every arrival, departure, press and release among
    // it at a turn of its own (pointerDue()); from when that begins, where it is then.
    void point(const ScriptPointer& next)
    {
        m_pointerNow = next;
        if (followsPointer()) m_pointer.add(next);
    }
    // What point() was given last; nothing before the first.
    const ScriptPointer& pointed() const { return m_pointerNow; }
    // Takes the answer still to come, waiting for it until `deadline`, where it may say what to keep. The last call: they are not
    // updated after it, nor waited for again as they are destroyed, which does the same with kLastAnswerWait.
    void finish(std::chrono::steady_clock::time_point deadline) noexcept;
    // As the last answer said: some script that still runs has a cursor event, or has read input's pointer. Before the first,
    // taken to, as what they do is not known yet; never again once they are given up.
    bool followsPointer() const { return !ready() || m_followsPointer; }

    // Runs the scripts for the scene's time `seconds`, and waits for them for `wait` at most: past it the values
    // stay as they are and the answer comes in with a later call, so that a wait of zero costs the caller nothing
    // and shows each value one frame late. Nothing is asked twice for one time, nor before nextChange(). Starts the
    // process the first time, and throws nothing for its sake.
    void update(double seconds, std::chrono::milliseconds wait);
    // The latest time they were run for. Their timers and animations count from it, so none before it is asked for: a
    // clock that is to run them starts no earlier.
    double time() const { return m_time; }
    // Takes the answer still to come, if it is there: waits for nothing and asks for nothing new.
    void collect();
    // They were asked and have not answered.
    bool pending() const { return m_asked.has_value(); }
    // For how long, as of the last look for an answer.
    std::chrono::nanoseconds waited() const { return m_asked ? m_asked->waited : std::chrono::nanoseconds(0); }
    // How many answers there have been, and which of them will be the first to know all that was told until now; 0 when
    // the last did, or none will come. Until then update() is to be called, or what they say is shown nowhere.
    std::uint64_t answers() const { return m_answers; }
    std::uint64_t answerOwed() const { return m_ended || !(pending() || owes()) ? 0 : m_answers + (pending() ? 1 : 0) + (owes() ? 1 : 0); }
    // The scene goes on after standing still: the time last asked for is asked for again, as the hour of the day, which
    // scripts read besides, has moved on.
    void resume()
    {
        m_clock = SceneClock::Resumed;
        // The music went on meanwhile.
        if (m_nextSecond) m_nextSecond = m_time;
    }
    // The scene stands still: the pointer states waiting are told once it goes on, and until then nothing waits for them.
    void halt() { m_clock = SceneClock::Still; }
    // Whether the scripts have answered once, or never will: until then a text may still hold its placeholder.
    bool ready() const { return m_answers > 0 || m_ended; }

    // Every field there is, its place never changing; and the values scripts gave them, nothing for none yet, each
    // held where it is for as long as this lives.
    std::span<const ScriptTarget> targets() const { return m_targets; }
    const ScriptGiven* given(std::size_t target) const { return &m_fields[target].given; }
    // What the scripts say of how the field's animation plays, and the sprite sheet of the layer at `object`, held as those
    // are; null for none.
    const ScriptRun* run(std::size_t target) const { return m_fields[target].run ? &m_runs[*m_fields[target].run].said : nullptr; }
    const ScriptRun* sheetRun(std::size_t object) const
    {
        const auto found = m_sheetRuns.find(object);
        return found == m_sheetRuns.end() ? nullptr : &m_runs[found->second].said;
    }
    // The same of the video the layer at `object` shows.
    const ScriptRun* videoRun(std::size_t object) const
    {
        const auto found = m_videoRuns.find(object);
        return found == m_videoRuns.end() ? nullptr : &m_runs[found->second].said;
    }
    // The same of a puppet's animation layer given in Setup::puppets, by the layer's place and its own.
    const ScriptRun* puppetRun(std::size_t object, std::size_t item) const
    {
        const auto found = m_puppetRuns.find({object, item});
        return found == m_puppetRuns.end() ? nullptr : &m_runs[found->second].said;
    }
    // What they say of the particle layer whose id that is, held as those are; null for any other object.
    const ScriptParticles* particles(std::int64_t object) const
    {
        const auto found = m_systemOf.find(object);
        return found == m_systemOf.end() ? nullptr : &m_systems[found->second].said;
    }
    // The same of the sound layer whose id that is; and what has become of it since that `starts`, which they are told as they next run.
    const SoundRun* sound(std::int64_t object) const
    {
        const auto found = m_soundOf.find(object);
        return found == m_soundOf.end() ? nullptr : &m_sounds[found->second].said;
    }
    void stands(std::int64_t object, std::uint64_t starts, SoundStands how);
    // The box of a text layer, by its place in Scene::objects: its left and bottom edge from the layer's origin, and its size, in the
    // layer's units. It is the size scripts read, and where the pointer finds the layer. Told as they next run, for which it is no reason.
    void lays(std::size_t object, const Vec2& corner, const Vec2& size);
    // Of the puppet at that place in Scene::objects, null for one not among Setup::skeletons. Held as those above.
    ScriptBones* bones(std::size_t object);
    // Its bones as the frame has them before what the scripts set of them, each in its parent's space. Told as they next run, for which it is no
    // reason: so what scripts read is of the frame before.
    void stands(std::size_t object, std::span<const PuppetMatrix> bones);
    // The same of the point of its parent's puppet that the layer at that place in Scene::objects is pinned to, as the frame has it: on the parent,
    // whose own place scripts know. Until it is told they take the layer to hang from its parent's origin.
    void pins(std::size_t object, const PuppetMatrix& point);
    // The scene's particles as they run, so that scripts are told of those that come to their end by themselves.
    void watch(std::shared_ptr<const SceneParticles> particles) { m_particles = std::move(particles); }
    // The highest ScriptGiven::moved, ScriptRun::moved and ScriptParticles::moved there is: moves whenever one of those, or what spoke() says of a text, does.
    std::uint64_t revision() const { return m_revision; }
    // Each field of `scene` by its address, as its place in targets(). Nothing when its fields are not the ones
    // this was made with: of another scene.
    using Places = std::unordered_map<const void*, std::size_t>;
    std::optional<Places> places(const Scene& scene) const;
    // Whether the field bound to a script holds what that script makes of it: a value it gave, or the one written,
    // which it ran without changing. Until then, and for one that failed first, a text holds its placeholder.
    bool spoke(std::size_t target) const { return m_fields[target].given.value || (m_answers > 0 && !m_fields[target].failed); }
    // For a person asking what is not right: the scripts Stopped, not those Broken, "layer 3's text"; and whether none runs any more.
    std::span<const std::string> stopped() const { return m_stopped; }
    bool ended() const { return m_ended; }
    // Each member they asked for in vain, by the script of which layer and field.
    const UnmetList& unmet() const { return m_members; }
    // Some script asked to keep something for the next start, which nothing does (ScriptStore::kept()).
    bool storageAsked() const { return m_storageAsked; }
    // Setup's.
    const ScriptStorage& storage() const { return m_setup.storage; }
    const std::optional<std::string>& storedFor() const { return m_setup.storage.storedFor; }
    // "layer 3's text", by the layer's place in the scene.
    std::string nameOf(std::size_t target) const;

    // When update() next has something to do, in the scene's time, whatever the caller draws meanwhile: for a
    // script with an update function that is every frame. Nothing while only apply() and its like can wake one.
    std::optional<double> nextChange() const;
    // Whether they have something to do some time, as they last said it and the song was last told, whatever they are being asked
    // or told now.
    bool goesOn() const { return !m_ended && nextMoment().has_value(); }
    // A script has read the screen's size, so another size would give other values.
    bool screenRead() const { return m_screenRead; }
    Vec2 screen() const { return m_setup.screen; }
    // What there is to log since the last call.
    std::vector<ScriptNote> takeNotes();

private:
    struct Process {
        ~Process();
        // Ends it, if it still runs, and gives its wait status.
        int end();
        pid_t pid = -1;
        UniqueFd socket;
        // script_protocol.h's, on its standard output.
        void* page = nullptr;
    };
    // For lines about one thing: so many at once, then one a minute of the scene's time, so that a flood says little and
    // something new hours later is still said.
    struct NoteRoom {
        static constexpr double kMinute = 60;
        int most = 0;
        double left = most;
        double at = 0;
        bool take(double seconds);
    };
    struct Field {
        // One of the kinds scene_values.h reads, without its scripts.
        std::variant<Resolved<double>, Resolved<bool>, Resolved<Vec2>, Resolved<Vec3>, Resolved<Constant>, Resolved<std::string>> source;
        // Scripts count angles in degrees.
        bool degrees = false;
        // Never changes but by a script.
        bool constant = false;
        // As it is written, which is what scripts know it by and give it, though a setting may give an effect's constant another
        // count of numbers.
        ScriptType type = ScriptType::Bool;
        // What the scene gives it, whatever the count, as the scripts were last told (asTold()); and the scene's time up to which
        // that stands while the settings do.
        ScriptValue base;
        double baseUntil = 0;
        // `base` is what its animation made of it as a script started or moved that, which the scripts are to be told though
        // it be the same again by then: what they gave it before ends there.
        bool untold = false;
        ScriptGiven given;
        // Its animation's place in m_runs, which is its parent's where the two go together; and its own name all the same.
        std::optional<std::size_t> run;
        std::string animation;
        // JavaScript, empty for none or once it runs no more; and its "scriptproperties", JSON.
        std::string script;
        std::string properties;
        // Its script threw, or ran no more, before it had spoken.
        bool failed = false;
        // Of a field that has a script, or had one, as unmet() names it.
        UnmetPlace place;
        NoteRoom failures{.most = kMaxScriptFailures};
    };
    // What plays in the scene, and scripts may start and stop: a keyframe animation, which several fields of one object may
    // be parts of, a layer's sprite sheet or a video, their length in seconds.
    struct Run {
        Track track;
        KeyframeTiming timing = kKeyframeTiming;
        std::string name;
        bool sheet = false;
        bool video = false;
        // As the scene has it play; and as it does.
        Playback made;
        ScriptRun said;
    };
    // A particle layer, which scripts may start, stop and ask for particles.
    struct System {
        std::int64_t object = 0;
        ScriptParticles said;
        // The scripts know that it came to its end, `said` being what they last said.
        bool toldFinished = false;
    };
    // A sound layer, which scripts may start and stop.
    struct Sound {
        SoundRun::Phase made = SoundRun::Phase::Plays;
        SoundRun said;
        SoundStands stands = SoundStands::Sounds;
        // The scripts know that.
        bool told = true;
    };
    enum class Reply { Here, Late, Lost };
    // Reads an answer's fields in turn.
    class Reader;

    template <class Visit> static void eachField(const Scene& scene, Visit&& visit);
    std::string layersJson(const Scene& scene) const;
    // Fills m_targets, m_runs and m_sheetRuns, and gives each field's `run`.
    std::vector<std::optional<std::size_t>> findRuns(const Scene& scene);

    ScriptValue baseOf(const Field& field, double seconds) const;
    // The base of the field at `target` as one of its type.
    ScriptValue asTold(std::size_t target) const;
    // Works out a field's base anew where it may have changed; whether it did, and the scripts are to be told. Whose the field
    // then is they decide, and answer.
    bool follow(Field& field, double seconds);
    // After an answer, for a field whose animation a script started, stopped or moved in it; `given`: one gave it a value in the
    // same answer too, the one it had or another.
    void animationMoved(Field& field, bool given);
    // Nothing for `value`: the field is the scene's again.
    void give(Field& field, std::optional<ScriptValue> value);
    // There is something to tell the scripts: whatever the time, or a pointer state (pointerDue()).
    bool mustTell() const { return !m_started || m_resized || m_shownAnew || !m_changedSettings.empty() || (m_listens && m_media != m_askedMedia); }
    // The same, or the layers are still to hear of the state last shown: at the next frame, or where the scene has stopped,
    // once more at the time it stands at (due()), so that they do not wait for it to go on.
    bool owes() const { return mustTell() || m_toHear || (!m_pointer.empty() && m_clock != SceneClock::Still); }
    // One pointer state a turn, each at a later time than the last, so that each has a frame of its own: update() sees it, and the
    // layers hear of it at the next turn, where that frame left them (script_library.js's turn()). None while the scene stands still.
    bool pointerDue(double seconds) const
    {
        return !m_pointer.empty() && m_clock != SceneClock::Still && (!m_started || m_clock == SceneClock::Resumed || seconds > m_time);
    }
    // m_next, or where the song is another second on, if that is sooner.
    std::optional<double> nextMoment() const;
    bool due(double seconds) const;
    bool launch();
    void ask(double seconds);
    // Setup::pictures, as script_library.js's showPictures() takes them. From here on the runs are those lengths.
    nlohmann::ordered_json picturesTold();
    std::string startMessage(double seconds);
    std::string changeMessage(double seconds);
    // `message`, JSON or empty for nothing to tell, with what of m_media differs from m_askedMedia, as script_library.js's
    // tellMedia() takes it. Sets m_nextSecond from the scene's time `seconds`.
    std::string withMedia(std::string message, double seconds);
    // The same with the first of m_pointer, which it takes, while pointerDue(seconds).
    std::string withPointer(std::string message, double seconds);
    // The same with the sound layers that stand otherwise than the scripts know, by their place in m_sounds.
    std::string withSounds(std::string message);
    // The same with the boxes lays() gave that they do not know.
    std::string withBoxes(std::string message);
    // The same with how the bones stand.
    std::string withBones(std::string message);
    // The same with the points layers are pinned to.
    std::string withPins(std::string message);
    // Of an answer: what scripts set of bones, and how they push them.
    bool takeBones(Reader& read);
    // The same with what localStorage holds that they do not know.
    std::string withStorage(std::string message);
    // The same with the particle layers that have come to their end by the scene's time `seconds`, by their place in m_systems.
    std::string withFinished(std::string message, double seconds);
    Reply receive(std::chrono::steady_clock::time_point deadline);
    // False when the answer is not one script_protocol.h allows.
    bool take(std::string_view answer);
    // Sets m_listens, m_listensToTime and m_hears.
    void findListeners();
    void followPointer(bool follows);
    // The process is gone, or is to go, for `why` unless its end says more. What plays does so as the scene has it again.
    void lose(std::string_view why);
    void note(ScriptNote::Kind kind, std::optional<std::size_t> target, std::string_view text);
    void noteAsked(std::size_t target, ScriptObject object, std::string_view name);
    // Onto m_notes, without its text once the scene has logged its share.
    void log(ScriptNote note);
    // Every bone is its animation's again.
    void letBonesGo();
    // No process again: as if each script had been Stopped.
    void giveUp();

    Setup m_setup;
    // The layers as the scripts are told them, JSON: what does not change.
    std::string m_layers;
    SettingValues m_settings;
    std::vector<ScriptTarget> m_targets;
    // By the same place.
    std::vector<Field> m_fields;
    // As many from construction on, as their places are pointed to; and those of sheets, by the layer's place.
    std::vector<Run> m_runs;
    std::unordered_map<std::size_t, std::size_t> m_sheetRuns;
    std::unordered_map<std::size_t, std::size_t> m_videoRuns;
    std::map<std::pair<std::size_t, std::size_t>, std::size_t> m_puppetRuns;
    // As m_runs; and each layer's place there, by its id.
    std::vector<System> m_systems;
    std::unordered_map<std::int64_t, std::size_t> m_systemOf;
    // The same of the sound layers.
    std::vector<Sound> m_sounds;
    std::unordered_map<std::int64_t, std::size_t> m_soundOf;
    // By ScriptLocation, never null; and as of what the scripts know them.
    std::array<std::shared_ptr<ScriptStore>, kScriptLocations> m_stores;
    std::array<std::uint64_t, kScriptLocations> m_knownStores{};
    // lays()'s.
    struct Box {
        Vec2 corner{};
        Vec2 size{};
        bool told = false;
    };
    std::map<std::size_t, Box> m_boxes;
    // By Setup::Skeleton::layer, which has the place in Setup::skeletons too.
    struct Skeleton {
        std::size_t of = 0;
        ScriptBones asked;
        // Whether its animation layers that play something are on, by their place in m_fields.
        std::vector<std::size_t> shows;
        // stands()'s.
        std::vector<PuppetMatrix> bones;
        bool told = true;
    };
    std::map<std::size_t, Skeleton> m_skeletons;
    // pins()'s.
    struct Pin {
        PuppetMatrix point{};
        bool told = false;
    };
    std::map<std::size_t, Pin> m_pins;
    // Null until watch().
    std::shared_ptr<const SceneParticles> m_particles;

    // What the next request tells, besides the values; the settings by their index.
    std::vector<std::size_t> m_changedSettings;
    bool m_resized = false;
    bool m_shownAnew = false;

    // Some script that still runs has a function for it, and one for where the song stands.
    bool m_listens = false;
    bool m_listensToTime = false;
    bool m_hears = false;
    SoundLevels m_sound;
    bool m_followsPointer = false;
    // Not told yet; and the last of all, told or not.
    PointerTrail<ScriptPointerOver> m_pointer;
    ScriptPointer m_pointerNow;
    // The last request showed a state that the layers hear of at the next.
    bool m_toHear = false;
    // The one to tell of, the one the last request told of, and the one the last answer knew.
    std::shared_ptr<const MediaState> m_media;
    std::shared_ptr<const MediaState> m_askedMedia;
    std::shared_ptr<const MediaState> m_shownMedia;
    // The position and duration last told of, in whole seconds, which the scripts may still show; and when the position is another one, in the scene's time.
    std::optional<std::array<std::int64_t, 2>> m_toldTime;
    std::optional<double> m_nextSecond;

    std::unique_ptr<Process> m_process;
    int m_processes = 0;
    bool m_ended = false;
    // Told the scene, so that only changes follow.
    bool m_started = false;
    std::uint64_t m_answers = 0;
    // The request under way: when it was last looked at, and how long it has been waited for since a byte moved.
    struct Asked {
        std::chrono::steady_clock::time_point looked;
        std::chrono::nanoseconds waited{};
    };
    std::optional<Asked> m_asked;
    // time(); and the scene's clock as last told: standing still, gone on with that very time to be asked for (again), or going.
    double m_time = 0;
    enum class SceneClock { Still, Resumed, Running };
    SceneClock m_clock = SceneClock::Resumed;
    // The request, and how much of it is sent.
    std::string m_out;
    std::size_t m_sent = 0;
    std::string m_in;

    // When they want to be asked, or are to be told that the scene moved a field one of them gave a value.
    std::optional<double> m_next;
    bool m_screenRead = false;
    std::uint64_t m_revision = 0;
    std::vector<std::string> m_stopped;
    std::vector<ScriptNote> m_notes;
    // The members asked for, by the processes so far.
    UnmetList m_members;
    MembersTold m_membersTold;
    bool m_storageAsked = false;
    bool m_saidStorageFull = false;
    // For the notes with text; and whether it was said that it ran out.
    NoteRoom m_logRoom{.most = 256};
    bool m_saidFull = false;
    // The scripts' own words.
    int m_said = 0;
};

// The language code Wallpaper Engine gives scripts ("de-de") for a locale's name ("de_AT.UTF-8"); "en-us" for one it
// has no code for.
std::string sceneLanguage(std::string_view locale);
// Of this process's environment.
std::string userLanguage();

} // namespace wallpaperx::we
