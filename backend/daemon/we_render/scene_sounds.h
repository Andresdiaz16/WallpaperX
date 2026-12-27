// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A scene's sound layers as they play (SoundObject, we_compat/scene.h): which of its files each plays, from when, and what its scripts say of
// it. That goes by the scene's clock whether anyone hears it or not, as a muted video's pictures go on, and stands where the scene stands.
// What is heard is a track of the daemon's one AudioOutput for each layer, which decodes and keeps its own time, and which the layer's
// place follows as long as it plays. Unheard, a scene has none, and nothing is opened or decoded past each file's beginning.
//
// It outlives a renderer built again (SceneScripting::sounds), and nothing here waits for a file, a decoder or the sound server but the
// constructor. One thread at a time. Two of one item, each with its own clock, settings and scripts, share one place in its sounds:
// the one to be heard goes on from the one heard before (goOnFrom()).

#include "audio/audio_output.h"
#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/scene_files.h"
#include "daemon/we_compat/scene_values.h"
#include "daemon/we_compat/sound_state.h"
#include "daemon/we_scripts/scene_scripts.h"
#include "give_way.h"
#include "video/video_file.h"
#include "we_project.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace wallpaperx::we {

// The most of one scene that are heard at once: one past them goes on unheard, which amiss() lists. The items seen have 8 at most.
inline constexpr std::size_t kMostSoundsAtOnce = 32;
// The most files of one scene that are opened.
inline constexpr std::size_t kMostSoundFiles = 512;

class SceneSounds {
public:
    // Opens every file once, to learn its length and that it can be played: what cannot is left out and amiss(). Not one there is no
    // memory for, be that short or the file damaged and asking for any amount: playing it tells. `scripts` and `places` are of `scene`, null and empty for none; its clock
    // stands at `seconds`. Throws ResourceExhausted where a file cannot be opened for want of descriptors, and what `giveWay` does.
    SceneSounds(const Scene& scene, const SceneFiles& files, std::span<const Setting> settings, std::shared_ptr<SceneScripts> scripts,
                const SceneScripts::Places& places, double seconds, GiveWay& giveWay);
    ~SceneSounds();
    SceneSounds(const SceneSounds&) = delete;
    SceneSounds& operator=(const SceneSounds&) = delete;

    // A scene without a sound layer needs none of this.
    static bool any(const Scene& scene);
    // Those that started it still run the scene.
    bool goesWith(const std::shared_ptr<SceneScripts>& scripts) const { return m_scripts == scripts; }
    void apply(std::span<const Setting> settings);

    // How it is heard: `name` and `tag` as AudioOutput::track() takes them, `volume` over every layer's own.
    struct Heard {
        AudioOutput& output;
        const std::string& name;
        const std::string& tag;
        float volume = 1;
    };
    // Brings every layer to the scene's time `seconds`, with what the scripts said last, and tells them what came of it. `heard`: null
    // while the scene stands still or nobody is to hear it. When this is next wanted, in the scene's time from now, though it stands still
    // and nothing else happens; the output's `changed` says when a sound came to its end. Throws std::bad_alloc, and is then to be called again.
    std::optional<double> advance(double seconds, const Heard* heard);

    // Something plays, or will by itself.
    bool goesOn() const;
    // The sound server takes some layer's sound, or is asked to.
    bool served() const;

    // At the scene's time `seconds`.
    SoundsKept kept(double seconds);
    // Every layer goes on from where it was in `kept`, of the same item as its clock stood at `then`, this one's being at `seconds`.
    // Its own scripts and mode still say what becomes of it from there. Where one's scripts have stopped a layer and the other's have
    // not, or these have just begun it, it keeps its own place.
    void goOnFrom(const SoundsKept& kept, double then, double seconds) { goOn(kept, nullptr, then, seconds); }
    // The same of one still there, whose tracks play on here unbroken; `other` is left without any. Throws std::bad_alloc, with nothing changed.
    void goOnFrom(SceneSounds& other, double then, double seconds) { goOn(other.kept(then), &other, then, seconds); }

    // The files that cannot be played, and the layers past kMostSoundsAtOnce.
    std::vector<NotDrawn> amiss() const;
    // What of that is new since the last call, a sentence each, for the log.
    std::vector<std::string> takeNotes() { return std::exchange(m_notes, {}); }

private:
    struct File {
        VideoFile source;
        // kSceneEnd where that could not be learned, as of a file damaged part way: unheard, it then plays on to the scene's end, and
        // whether it is over shows once it is heard.
        double seconds = 0;
    };
    // The track last playing, and what of the layer it was asked for.
    struct Track {
        std::unique_ptr<AudioTrack> track;
        std::size_t file = 0;
        std::uint64_t turn = 0;
        std::string name;
        std::string tag;
        // Where it was when its stream was last found lost, from where the scene's clock runs on without the sound server.
        std::optional<std::chrono::nanoseconds> lostAt;
    };
    struct Voice {
        std::int64_t object = 0;
        // Those of its files that can be played, by their place in m_files. One found out later goes from here, and is over where it plays.
        std::vector<std::size_t> files;
        bool plays(std::size_t file) const { return std::ranges::contains(files, file); }
        Resolved<std::string> mode;
        Resolved<double> volume;
        Resolved<double> minTime;
        Resolved<double> maxTime;
        // What the scripts say, and what of it was last followed; null without scripts.
        const SoundRun* asked = nullptr;
        SoundRun followed;
        // When they last began it.
        std::optional<double> started;
        SoundState state;
        // Moves whenever a file begins, so that a track knows another beginning of the same file.
        std::uint64_t turn = 0;
        // The one file it has plays again and again, in the decoder, as of the last step().
        bool loops = false;
        std::optional<Track> track;
    };

    void openFiles(const Scene& scene, const SceneFiles& files, GiveWay& giveWay);
    // Has its state say where its track is, which keeps the sound card's time.
    void place(Voice& voice, double seconds);
    void begin(Voice& voice, double at);
    void follow(Voice& voice, double seconds);
    // Brings its state to what its scripts said last, short of a stop.
    static void stand(Voice& voice, double seconds);
    void goOn(const SoundsKept& kept, SceneSounds* other, double then, double seconds);
    void step(Voice& voice, double seconds, bool heard);
    // How loud it is to be; 0 where it is not to sound.
    float level(const Voice& voice, double seconds, const Heard* heard) const;
    void sound(Voice& voice, double seconds, const Heard& heard, float volume);
    // Stops its track, given up where nobody hears the scene or it never sounds again; else the next sound begins sooner with it.
    void silence(Voice& voice, bool heard);
    void tell(const Voice& voice);
    // Its track was asked for the file as it plays now.
    static bool on(const Voice& voice);
    // When what it plays ends; nothing where it does not by itself, or its track is to say so.
    std::optional<double> endOf(const Voice& voice) const;
    // Room for one more track, those that stand idle given up for it. Those that fade out take none.
    bool makeRoom();
    void leave(Voice& voice);

    std::vector<File> m_files;
    SettingValues m_settings;
    std::shared_ptr<SceneScripts> m_scripts;
    std::vector<Voice> m_voices;
    bool m_advanced = false;
    // Fading out, before they go.
    struct Leaving {
        std::unique_ptr<AudioTrack> track;
        std::chrono::steady_clock::time_point since;
    };
    std::vector<Leaving> m_leaving;
    std::minstd_rand m_random;
    std::vector<NotDrawn> m_amiss;
    bool m_tooMany = false;
    std::vector<std::string> m_notes;
};

} // namespace wallpaperx::we
