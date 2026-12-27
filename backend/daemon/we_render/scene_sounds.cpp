// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_sounds.h"

#include "audio/audio_decoder.h"
#include "daemon/log_escape.h"
#include "display_text.h"
#include "unique_fd.h"
#include "vulkan/gpu_fault.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <map>
#include <utility>

namespace wallpaperx::we {

namespace {

// Two beginnings of one layer are this far apart at least, in seconds, however short its files are.
constexpr double kShortestTurn = 0.05;
// How long past its end, by the scene's clock, a sound is waited for that the sound server has not asked for yet: its stream may still be
// made, and a short one would be over before it was heard. In seconds; without a server it ends then.
constexpr double kServerAnswers = 2;
// The volume of a layer that keyframes move is followed no closer than this, in seconds: the output smooths what is between.
constexpr double kVolumeStep = 1.0 / 60;
// A sound the scripts began no longer ago than this, in seconds, is not given up for another's place: the click that begins it may be the
// one that brings the focus.
constexpr double kJustStarted = 0.25;
// Past the fade of a track that is stopped (AudioTrack::stop()).
constexpr std::chrono::milliseconds kFade{100};
// The most that fade out at once; past that the oldest goes. Twice what one round can stop, as a fade cut in the round it began in is a
// click, and one from before is over or nearly so.
constexpr std::size_t kMostFading = 2 * kMostSoundsAtOnce;
// Turns of an unheard layer gone through one by one; what is left of the time after them is passed over.
constexpr int kMostTurns = 4096;
// Files the log says one by one why they are not played.
constexpr std::size_t kMostNotes = 16;

double inSeconds(std::chrono::nanoseconds time) { return std::chrono::duration<double>(time).count(); }
std::chrono::nanoseconds nanoseconds(double seconds)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(seconds));
}

} // namespace

bool SceneSounds::any(const Scene& scene)
{
    return std::ranges::any_of(scene.objects, [](const SceneObject& object) { return std::holds_alternative<SoundObject>(object.content); });
}

bool SceneSounds::goesOn() const
{
    return std::ranges::any_of(m_voices, [](const Voice& voice) { return we::goesOn(voice.state); });
}

SceneSounds::SceneSounds(const Scene& scene, const SceneFiles& files, std::span<const Setting> settings, std::shared_ptr<SceneScripts> scripts,
                         const SceneScripts::Places& places, double seconds, GiveWay& giveWay)
    : m_settings(settings), m_scripts(std::move(scripts)), m_random(std::random_device{}())
{
    const auto live = [&]<class T>(const Field<T>& field) -> Resolved<T> {
        const auto place = places.find(&field);
        if (m_scripts == nullptr || place == places.end()) return {field, m_settings};
        return {field, m_settings, m_scripts->given(place->second), m_scripts->run(place->second)};
    };
    for (const SceneObject& object : scene.objects) {
        const auto* sound = std::get_if<SoundObject>(&object.content);
        if (sound == nullptr) continue;
        Voice& voice = m_voices.emplace_back();
        voice.object = object.id;
        voice.mode = live(sound->mode);
        voice.volume = live(sound->volume);
        voice.minTime = live(sound->minTime);
        voice.maxTime = live(sound->maxTime);
        if (m_scripts) voice.asked = m_scripts->sound(object.id);
        // As the scene has it, so that what scripts said since is followed.
        voice.followed.phase = sound->startSilent ? SoundRun::Phase::Stopped : SoundRun::Phase::Plays;
        if (!sound->startSilent) voice.state = SoundWaiting{seconds};
    }
    openFiles(scene, files, giveWay);
}

SceneSounds::~SceneSounds() = default;

void SceneSounds::openFiles(const Scene& scene, const SceneFiles& files, GiveWay& giveWay)
{
    giveWay.await([&](std::stop_token stop) {
        // By name; nothing for one that cannot be played.
        std::map<std::string, std::optional<std::size_t>> known;
        // One for every file of the package, each reading at places of its own.
        std::shared_ptr<const int> package;
        const auto amiss = [this](std::string why) {
            // A reason of SceneFiles' is one printable line already, its name quoted.
            if (!showsAsWritten(why)) why = sanitizeForLog(why, 512, LogFraming::Bare);
            if (m_notes.size() < kMostNotes) m_notes.push_back("a sound is not played, " + why);
            else if (m_notes.size() == kMostNotes) m_notes.push_back("more sounds are not played");
            // Of no layer: it is heard, or not, wherever that is seen.
            m_amiss.push_back({NotDrawn::Kind::Sound, std::nullopt, std::move(why)});
        };
        const auto open = [&](const std::string& name) -> std::optional<File> {
            auto held = files.open(name, std::numeric_limits<std::uint32_t>::max());
            if (!held) {
                amiss(held.error().reason);
                return std::nullopt;
            }
            std::shared_ptr<const int> descriptor = held->origin == SceneFiles::Origin::Package ? package : nullptr;
            if (!descriptor) {
                descriptor = sharedFd(std::move(held->fd));
                if (held->origin == SceneFiles::Origin::Package) package = descriptor;
            }
            VideoFile source(name, VideoFile::Part{std::move(descriptor), held->offset, held->size});
            try {
                const auto decoder = AudioDecoder::open(source);
                if (decoder == nullptr) {
                    amiss(std::format("{}: it holds no sound of a known kind", name));
                    return std::nullopt;
                }
                const auto length = decoder->length(stop);
                std::array<float, AudioDecoder::kChannels> first{};
                if (decoder->read(first.data(), 1) == 0) {
                    amiss(std::format("{}: there is no sound in it", name));
                    return std::nullopt;
                }
                return File{std::move(source), length ? inSeconds(*length) : kSceneEnd};
            } catch (const WallpaperContentError& e) {
                amiss(e.what());
            } catch (const ResourceExhausted&) {
                return File{std::move(source), kSceneEnd};
            }
            return std::nullopt;
        };
        std::size_t voice = 0;
        for (const SceneObject& object : scene.objects) {
            const auto* sound = std::get_if<SoundObject>(&object.content);
            if (sound == nullptr) continue;
            for (const std::string& name : sound->files) {
                if (stop.stop_requested()) return;
                auto found = known.find(name);
                if (found == known.end()) {
                    if (known.size() == kMostSoundFiles) {
                        amiss(std::format("{}: a scene plays no more than {} files", name, kMostSoundFiles));
                        return;
                    }
                    std::optional<File> file = open(name);
                    found = known.emplace(name, file ? std::optional(m_files.size()) : std::nullopt).first;
                    // One that cannot be played has a place too: another session of the item counts them alike.
                    m_files.push_back(file ? std::move(*file) : File{name});
                }
                if (found->second) m_voices[voice].files.push_back(*found->second);
            }
            ++voice;
        }
    });
}

void SceneSounds::apply(std::span<const Setting> settings)
{
    for (const Setting& setting : settings) m_settings.set(setting);
}

// ---- how the layers stand, by the scene's clock -------------------------------------------------------

void SceneSounds::place(Voice& voice, double seconds)
{
    auto* plays = std::get_if<SoundPlaying>(&voice.state);
    if (plays == nullptr || !on(voice)) return;
    Track& track = *voice.track;
    const auto at = track.track->place();
    if (!at) return;
    // It goes on from there with its next stream; until then the scene's clock counts on, once from there.
    if (track.track->served()) track.lostAt.reset();
    else if (std::exchange(track.lostAt, at) == at) return;
    plays->began = seconds - inSeconds(*at);
}

void SceneSounds::begin(Voice& voice, double at)
{
    if (voice.files.empty()) {
        voice.state = SoundSilent{};
        return;
    }
    const std::size_t which = std::uniform_int_distribution<std::size_t>(0, voice.files.size() - 1)(m_random);
    voice.state = SoundPlaying{voice.files[which], at};
    ++voice.turn;
}

void SceneSounds::follow(Voice& voice, double seconds)
{
    if (voice.asked == nullptr || *voice.asked == voice.followed) return;
    const SoundRun before = std::exchange(voice.followed, *voice.asked);
    if (voice.followed.starts != before.starts) {
        begin(voice, seconds);
        voice.started = seconds;
    }
    if (voice.followed.phase == SoundRun::Phase::Stopped) voice.state = SoundSilent{};
    stand(voice, seconds);
}

void SceneSounds::stand(Voice& voice, double seconds)
{
    switch (voice.followed.phase) {
    case SoundRun::Phase::Stopped:
        break;
    case SoundRun::Phase::Paused:
        if (const auto* plays = std::get_if<SoundPlaying>(&voice.state)) {
            voice.state = SoundPaused{plays->file, seconds - plays->began};
        } else if (const auto* waits = std::get_if<SoundWaiting>(&voice.state)) {
            voice.state = SoundPaused{std::nullopt, std::max(waits->until - seconds, 0.0)};
        }
        break;
    case SoundRun::Phase::Plays:
        if (const auto* paused = std::get_if<SoundPaused>(&voice.state)) {
            const SoundPaused was = *paused;
            if (was.file) voice.state = SoundPlaying{*was.file, seconds - was.held};
            else voice.state = SoundWaiting{seconds + was.held};
        }
        break;
    }
}

void SceneSounds::goOn(const SoundsKept& kept, SceneSounds* other, double then, double seconds)
{
    if (kept.size() != m_voices.size()) return;
    // First, as nothing after it throws: one of its own and one of the other's for each layer at most.
    m_leaving.reserve(m_leaving.size() + (other != nullptr ? other->m_leaving.size() : 0) + 2 * m_voices.size());
    if (other != nullptr) other->m_leaving.reserve(other->m_leaving.size() + other->m_voices.size());
    for (std::size_t i = 0; i < kept.size(); ++i) {
        Voice& voice = m_voices[i];
        const SoundKept& from = kept[i];
        follow(voice, seconds);
        if (from.phase == SoundRun::Phase::Stopped || voice.followed.phase == SoundRun::Phase::Stopped) continue;
        // Scripts that never ran beside the other's begin what those began long before.
        if (m_advanced && voice.started && seconds - *voice.started < kJustStarted) continue;
        SoundState state = from.state;
        if (auto* plays = std::get_if<SoundPlaying>(&state)) {
            if (!voice.plays(plays->file)) continue;
            plays->began += seconds - then;
        } else if (auto* waits = std::get_if<SoundWaiting>(&state)) {
            waits->until += seconds - then;
        } else if (const auto* paused = std::get_if<SoundPaused>(&state); paused != nullptr && paused->file && !voice.plays(*paused->file)) {
            continue;
        }
        if (voice.track) leave(voice);
        voice.state = state;
        voice.loops = from.loops;
        ++voice.turn;
        if (other != nullptr) {
            Voice& gives = other->m_voices[i];
            voice.turn = gives.turn;
            voice.track = std::exchange(gives.track, std::nullopt);
        }
        stand(voice, seconds);
    }
    if (other == nullptr) return;
    for (Voice& voice : other->m_voices) {
        if (voice.track) other->leave(voice);
    }
    std::ranges::move(other->m_leaving, std::back_inserter(m_leaving));
    other->m_leaving.clear();
}

bool SceneSounds::on(const Voice& voice)
{
    const auto* plays = std::get_if<SoundPlaying>(&voice.state);
    return plays != nullptr && voice.track && voice.track->track->anchor() && voice.track->turn == voice.turn && voice.track->file == plays->file;
}

std::optional<double> SceneSounds::endOf(const Voice& voice) const
{
    const auto* plays = std::get_if<SoundPlaying>(&voice.state);
    if (plays == nullptr) return std::nullopt;
    if (!voice.plays(plays->file)) return plays->began;
    if (voice.loops) return std::nullopt;
    const double end = plays->began + m_files[plays->file].seconds;
    if (!on(voice)) return end;
    if (voice.track->track->served()) return std::nullopt;
    return end + kServerAnswers;
}

void SceneSounds::step(Voice& voice, double seconds, bool heard)
{
    const Moment at{m_settings, seconds};
    const SoundMode mode = soundMode(valueAt(voice.mode, at));
    const bool looped = std::exchange(voice.loops, mode == SoundMode::Loop && voice.files.size() == 1);
    if (auto* plays = std::get_if<SoundPlaying>(&voice.state); plays != nullptr && looped && !voice.loops) {
        // The time it is on is its last.
        const double length = m_files[plays->file].seconds;
        plays->began += std::floor((seconds - plays->began) / length) * length;
    }
    // It was to play once, and is to go on now.
    if (std::holds_alternative<SoundSilent>(voice.state) && voice.followed.phase == SoundRun::Phase::Plays && mode != SoundMode::Single) {
        voice.state = SoundWaiting{seconds};
    }
    for (int turns = 0;; ++turns) {
        if (const auto* waits = std::get_if<SoundWaiting>(&voice.state)) {
            if (waits->until > seconds) return;
            // What is heard begins at its beginning, however late this round is.
            begin(voice, heard || turns >= kMostTurns ? seconds : waits->until);
        }
        const auto* plays = std::get_if<SoundPlaying>(&voice.state);
        if (plays == nullptr) return;
        double end = seconds;
        if (voice.plays(plays->file) && !(on(voice) && voice.track->track->finished())) {
            const std::optional<double> ends = endOf(voice);
            if (!ends || *ends > seconds) return;
            end = *ends;
        }
        end = std::max(end, plays->began + kShortestTurn);
        double pause = 0;
        switch (mode) {
        case SoundMode::Single:
            voice.state = SoundSilent{};
            return;
        case SoundMode::Loop:
            break;
        case SoundMode::Random: {
            const auto [least, most] = std::minmax({std::clamp(valueAt(voice.minTime, at), 0.0, kSceneEnd), std::clamp(valueAt(voice.maxTime, at), 0.0, kSceneEnd)});
            pause = std::uniform_real_distribution<double>(0, 1)(m_random) * (most - least) + least;
            break;
        }
        }
        voice.state = SoundWaiting{end + pause};
    }
}

void SceneSounds::tell(const Voice& voice)
{
    if (m_scripts == nullptr || voice.followed.phase != SoundRun::Phase::Plays) return;
    const SoundStands how = std::holds_alternative<SoundSilent>(voice.state)    ? SoundStands::Ended
                            : std::holds_alternative<SoundWaiting>(voice.state) ? SoundStands::Waits
                                                                           : SoundStands::Sounds;
    m_scripts->stands(voice.object, voice.followed.starts, how);
}

// ---- what is heard ------------------------------------------------------------------------------------

float SceneSounds::level(const Voice& voice, double seconds, const Heard* heard) const
{
    const auto* plays = std::get_if<SoundPlaying>(&voice.state);
    if (plays == nullptr || heard == nullptr || !voice.plays(plays->file)) return 0;
    return float(std::clamp(valueAt(voice.volume, Moment{m_settings, seconds}), 0.0, 1.0)) * heard->volume;
}

void SceneSounds::silence(Voice& voice, bool heard)
{
    if (!heard || (std::holds_alternative<SoundSilent>(voice.state) && voice.asked == nullptr)) return leave(voice);
    voice.track->track->stop();
}

void SceneSounds::leave(Voice& voice)
{
    // First, as nothing after it throws.
    m_leaving.reserve(m_leaving.size() + 1);
    voice.track->track->stop();
    m_leaving.push_back({std::move(voice.track->track), std::chrono::steady_clock::now()});
    voice.track.reset();
}

bool SceneSounds::makeRoom()
{
    std::size_t held = 0;
    for (const Voice& voice : m_voices) held += voice.track ? 1 : 0;
    for (Voice& voice : m_voices) {
        if (held < kMostSoundsAtOnce) return true;
        if (!voice.track || voice.track->track->anchor()) continue;
        leave(voice);
        --held;
    }
    return held < kMostSoundsAtOnce;
}

void SceneSounds::sound(Voice& voice, double seconds, const Heard& heard, float volume)
{
    const SoundPlaying plays = std::get<SoundPlaying>(voice.state);
    const File& file = m_files[plays.file];
    if (voice.track && voice.track->file != plays.file) leave(voice);
    if (!voice.track) {
        if (!makeRoom()) {
            if (!std::exchange(m_tooMany, true)) m_notes.push_back(std::format("some of its sounds are not heard, as more than {} would play at once", kMostSoundsAtOnce));
            return;
        }
        while (m_leaving.size() >= kMostFading) m_leaving.erase(std::ranges::min_element(m_leaving, {}, &Leaving::since));
        voice.track.emplace(Track{.track = heard.output.track(file.source, heard.tag, heard.name), .file = plays.file, .name = heard.name, .tag = heard.tag});
    }
    Track& track = *voice.track;
    using Content = AudioTrack::Content;
    if (const Content content = track.track->content(); content == Content::Failed || content == Content::None) {
        // The output's own line says why.
        m_amiss.push_back({NotDrawn::Kind::Sound, std::nullopt, sanitizeForLog(file.source.path + ": it could not be played on", 512, LogFraming::Bare)});
        m_notes.push_back("a sound is not played on, " + m_amiss.back().what);
        voice.track.reset();
        for (Voice& other : m_voices) std::erase(other.files, plays.file);
        return;
    }
    if (track.name != heard.name || track.tag != heard.tag) {
        track.track->rename(heard.name, heard.tag);
        track.name = heard.name;
        track.tag = heard.tag;
    }
    track.track->setVolume(volume);
    track.track->setLoop(voice.loops);
    if (on(voice)) return;
    double place = std::max(seconds - plays.began, 0.0);
    if (voice.loops) place = std::fmod(place, file.seconds);
    track.turn = voice.turn;
    track.lostAt.reset();
    track.track->play({.from = nanoseconds(place), .at = std::chrono::steady_clock::now(), .alone = true});
}

std::optional<double> SceneSounds::advance(double seconds, const Heard* heard)
{
    std::erase_if(m_leaving, [now = std::chrono::steady_clock::now()](const Leaving& leaving) { return now - leaving.since >= kFade; });
    m_advanced = true;
    std::optional<double> next;
    const auto sooner = [&next](std::optional<double> at) {
        if (at && (!next || *at < *next)) next = at;
    };
    for (Voice& voice : m_voices) {
        place(voice, seconds);
        follow(voice, seconds);
        step(voice, seconds, heard != nullptr);
    }
    // Those that fall silent first, so that their tracks can go to others.
    for (Voice& voice : m_voices) {
        if (voice.track && !(level(voice, seconds, heard) > 0)) silence(voice, heard != nullptr);
    }
    for (Voice& voice : m_voices) {
        if (const float volume = level(voice, seconds, heard); volume > 0) sound(voice, seconds, *heard, volume);
    }
    for (Voice& voice : m_voices) {
        tell(voice);
        if (heard == nullptr) continue;
        sooner(endOf(voice));
        if (const auto* waits = std::get_if<SoundWaiting>(&voice.state)) sooner(waits->until);
        if (!std::holds_alternative<SoundPlaying>(voice.state)) continue;
        if (const auto change = nextChange(voice.volume, Moment{m_settings, seconds})) sooner(std::max(change->seconds, seconds + kVolumeStep));
    }
    if (!m_leaving.empty()) sooner(seconds + 2 * inSeconds(kFade));
    return next && *next < kSceneEnd ? next : std::nullopt;
}

bool SceneSounds::served() const
{
    return std::ranges::any_of(m_voices, [](const Voice& voice) {
        using Content = AudioTrack::Content;
        if (!on(voice)) return false;
        const Content content = voice.track->track->content();
        return content == Content::Unknown || (content == Content::Sound && voice.track->track->served());
    });
}

SoundsKept SceneSounds::kept(double seconds)
{
    SoundsKept out;
    for (Voice& voice : m_voices) {
        place(voice, seconds);
        out.push_back({voice.state, voice.followed.phase, voice.loops});
    }
    return out;
}

std::vector<NotDrawn> SceneSounds::amiss() const
{
    std::vector<NotDrawn> out = m_amiss;
    if (m_tooMany) out.push_back({NotDrawn::Kind::SoundsMany, std::nullopt, std::format("more than {} sounds at once", kMostSoundsAtOnce)});
    return out;
}

} // namespace wallpaperx::we
