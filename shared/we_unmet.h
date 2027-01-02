// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What a Wallpaper Engine item asks for and WallpaperX does not do, as the readers of its files and shaders come across it, for
// the log. What of it the user is told besides is on the entry itself: Unmet::said, its place in the sentence, and
// Shows::SettingLost, the note on settings.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wallpaperx::we {

// What of a scene is not drawn, as its user is told of it: NotDrawn (backend/daemon/we_compat/scene.h) says what each is,
// partlySupported() in which words.
enum class NotDrawnKind : std::uint8_t {
    Particles, ParticleMotion, Text, Sound, Mesh, Effect, Script, ScriptsStopped, Puppet, Unknown, Layer, Bloom, Hdr, HdrGlow, Animation,
    Media, SoundReactive, Font,
    Spacing, TextLook, Dates, Clicks, Tilted, Rearranged, Moved, Swinging, Reaching, EffectsReach, Video, VideoStill, VideoMemory, CameraShake, CameraView,
    PictureLook, SoundsMany, SoundPlace
};

struct UnmetPlace {
    // For a script "script of text", by the field it drives.
    std::string file;
    // The layer that asks: its id and its name. Of a file several layers name, the first of them.
    std::optional<std::int64_t> object;
    std::string layer;
};

struct Unmet {
    // Key: one a file writes and nothing goes by. Word: one of a fixed set, taken as the usual one. ShaderInput: one a compiled
    // shader reads and nothing fills. ScriptMember: one a script asks of what it is given.
    enum class Kind { Key, Word, ShaderInput, ScriptMember };
    // Seen: the picture is another without it. Unknown: whether it is, is not known. SettingLost: a setting of the item that is not
    // offered or changes nothing. Setting: anything else of what the user can change.
    enum class Shows { Seen, Unknown, SettingLost, Setting };
    Kind kind = Kind::Key;
    Shows shows = Shows::Unknown;
    // "layer perspective", "effect target format r16f", "g_Frametime".
    std::string what;
    UnmetPlace place;
    // The ids of the further layers that ask for the same in the same file, each once.
    std::vector<std::int64_t> others;
    // What the user is told of one that is seen; nothing for one told of in another way already.
    std::optional<NotDrawnKind> said;
};

// Two notes of their own to the user, beside the sentence: under settingsLeftOut(), and once a scene's scripts asked to keep
// something that nothing keeps (SceneScripts::storageAsked()), or while what they keep cannot be written.
inline constexpr std::string_view kSettingsLeftOut = "Some of its settings cannot be changed here.";
inline constexpr std::string_view kChoicesForgotten = "What you move or choose inside this wallpaper is forgotten when WallpaperX restarts.";

// Each once by its kind, `what` and file; every text of it one printable line. Those that show and are said alike have room of
// their own, so none pushes out another the user is told differently of.
class UnmetList {
public:
    // Of each such group; one more entry then stands for the rest, kMore, at no place.
    static constexpr std::size_t kMost = 64;
    static constexpr std::string_view kMore = "more than these";

    // One there already is counted, and shown where it is seen if it is anywhere.
    void add(Unmet::Kind kind, Unmet::Shows shows, std::string_view what, const UnmetPlace& place, std::optional<NotDrawnKind> said = std::nullopt);
    void add(const UnmetList& other);
    // Those of a file whose reader does not know its place.
    void addAt(const UnmetList& other, const UnmetPlace& place);

    std::span<const Unmet> entries() const { return m_entries; }
    // No further one of `shows` that nothing is said of is kept: whoever has many need not ask.
    bool full(Unmet::Shows shows) const;

private:
    void add(Unmet made);

    std::vector<Unmet> m_entries;
};

// For a log: a line for each Shows there are entries of, "seen on screen: layer perspective (scene.json, layer "hair" and 2
// more); shader input g_Frametime (...)".
std::vector<std::string> unmetLines(const UnmetList& list);

// Whether some setting is not offered or changes nothing.
bool settingsLeftOut(const UnmetList& list);

} // namespace wallpaperx::we
