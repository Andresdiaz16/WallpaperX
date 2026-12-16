// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A scene's scripts, run in a process of their own (script_protocol.h), and what they make of the scene's
// values. A scene renderer makes it and reads its fields through given(); whoever keeps the scene's clock calls
// update(), once a frame.
//
// One of these answers for one scene on one size of screen: screens of the same size may share it, and
// screens of any size while screenRead() is false. Not for two threads at once.

#include "script_protocol.h"
#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/scene_values.h"
#include "unique_fd.h"
#include "we_project.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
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
    // Of a material's: EffectPassValues::unset has it, and shares.
    bool unset = false;
    bool share = false;
    bool operator==(const ScriptTarget&) const = default;
};

// For the log, its text cleaned for one (log_escape.h) and short.
struct ScriptNote {
    // Stopped: past a limit, or the process died in it; the script runs no more. What it gave stands only where the scene
    // has nothing else: a field with a setting or an animation of its own follows that again. Broken: the same, but by
    // its own errors. Failed: it threw, and goes on. Missing: it used what is not there yet, told once a
    // scene. Console: its own words. Process: the scripts' process.
    using Kind = ScriptNoteKind;
    Kind kind = Kind::Process;
    // The script's, by its place in targets().
    std::optional<std::size_t> target;
    std::string text;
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
        // By place in Scene::objects, a layer's size where only its picture or its laid-out text tells it. May be
        // shorter than the scene; what it leaves out is the size the scene gives, or nothing.
        std::vector<std::optional<Vec2>> sizes;
    };

    // A script as the scene has it, with its "scriptproperties", JSON.
    struct Written {
        ScriptTarget target;
        std::string script;
        std::string properties;
    };
    // Every script there is, in the order they run; without one there is nothing to make this for.
    static std::vector<Written> scriptsOf(const Scene& scene);

    // Starts nothing yet. Keeps what it needs of `scene`.
    SceneScripts(const Scene& scene, std::span<const Setting> settings, Setup setup);
    ~SceneScripts();
    SceneScripts(const SceneScripts&) = delete;
    SceneScripts& operator=(const SceneScripts&) = delete;

    // What changed since, told to the scripts at the next update(). Settings as SceneRenderer::apply() takes them.
    void apply(std::span<const Setting> settings);
    void resize(Vec2 screen);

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
    void resume() { m_timeAgain = true; }
    // Whether the scripts have answered once, or never will: until then a text may still hold its placeholder.
    bool ready() const { return m_answers > 0 || m_ended; }

    // Every field there is, its place never changing; and the values scripts gave them, nothing for none yet, each
    // held where it is for as long as this lives.
    std::span<const ScriptTarget> targets() const { return m_targets; }
    const ScriptGiven* given(std::size_t target) const { return &m_fields[target].given; }
    // The highest ScriptGiven::moved there is: moves whenever one of those values, or what spoke() says of a text, does.
    std::uint64_t revision() const { return m_revision; }
    // Each field of `scene` by its address, as its place in targets(). Nothing when its fields are not the ones
    // this was made with: of another scene.
    using Places = std::unordered_map<const void*, std::size_t>;
    std::optional<Places> places(const Scene& scene) const;
    // Whether the field bound to a script holds what that script makes of it: a value it gave, or the one written,
    // which it ran without changing. Until then, and for one that failed first, a text holds its placeholder.
    bool spoke(std::size_t target) const { return m_fields[target].given.value || (m_answers > 0 && !m_fields[target].failed); }
    // For a person asking what is not right: the scripts Stopped, not those Broken, "layer 3's text"; what scripts asked for that
    // is not there yet, each once; and whether none runs any more.
    std::span<const std::string> stopped() const { return m_stopped; }
    std::span<const std::string> missing() const { return m_missing; }
    bool ended() const { return m_ended; }
    // "layer 3's text", by the layer's place in the scene.
    std::string nameOf(std::size_t target) const;

    // When update() next has something to do, in the scene's time, whatever the caller draws meanwhile: for a
    // script with an update function that is every frame. Nothing while only apply() and its like can wake one.
    std::optional<double> nextChange() const;
    // The same as they last said it, whatever they are being asked or told now.
    bool goesOn() const { return !m_ended && m_next; }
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
        ScriptGiven given;
        // JavaScript, empty for none or once it runs no more; and its "scriptproperties", JSON.
        std::string script;
        std::string properties;
        // Its script threw, or ran no more, before it had spoken.
        bool failed = false;
    };
    enum class Reply { Here, Late, Lost };

    template <class Visit> static void eachField(const Scene& scene, Visit&& visit);
    static std::string layersJson(const Scene& scene, const Setup& setup);

    ScriptValue baseOf(const Field& field, double seconds) const;
    // The base of the field at `target` as one of its type.
    ScriptValue asTold(std::size_t target) const;
    // Works out a field's base anew where it may have changed; whether it did, and the scripts are to be told. Whose the field
    // then is they decide, and answer.
    bool follow(Field& field, double seconds);
    // Nothing for `value`: the field is the scene's again.
    void give(Field& field, std::optional<ScriptValue> value);
    // There is something to tell the scripts, whatever the time.
    bool owes() const { return !m_started || m_resized || !m_changedSettings.empty(); }
    bool due(double seconds) const;
    bool launch();
    void ask(double seconds);
    std::string startMessage();
    std::string changeMessage(double seconds);
    Reply receive(std::chrono::steady_clock::time_point deadline);
    // False when the answer is not one script_protocol.h allows.
    bool take(std::string_view answer);
    // The process is gone, or is to go, for `why` unless its end says more.
    void lose(std::string_view why);
    void note(ScriptNote::Kind kind, std::optional<std::size_t> target, std::string_view text);
    // No process again: as if each script had been Stopped.
    void giveUp();

    Setup m_setup;
    // The layers as the scripts are told them, JSON: what does not change.
    std::string m_layers;
    SettingValues m_settings;
    std::vector<ScriptTarget> m_targets;
    // By the same place.
    std::vector<Field> m_fields;

    // What the next request tells, besides the values; the settings by their index.
    std::vector<std::size_t> m_changedSettings;
    bool m_resized = false;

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
    // time(), and whether that very time may be asked for (again).
    double m_time = 0;
    bool m_timeAgain = true;
    // The request, and how much of it is sent.
    std::string m_out;
    std::size_t m_sent = 0;
    std::string m_in;

    // When they want to be asked, or are to be told that the scene moved a field one of them gave a value.
    std::optional<double> m_next;
    bool m_screenRead = false;
    std::uint64_t m_revision = 0;
    std::vector<std::string> m_stopped;
    std::vector<std::string> m_missing;
    std::vector<ScriptNote> m_notes;
};

// The language code Wallpaper Engine gives scripts ("de-de") for a locale's name ("de_AT.UTF-8"); "en-us" for one it
// has no code for.
std::string sceneLanguage(std::string_view locale);
// Of this process's environment.
std::string userLanguage();

} // namespace wallpaperx::we
