// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Draws a Wallpaper Engine scene onto offscreen targets (docs/phase4/spec_*.md): its image layers
// back to front, each material pass with its own compiled program, then the scene-wide glow over them
// with the install's built-in glow materials, as setPostProcessing() says, the scene's canvas laid onto the
// target as place() says, as the scene stands at the time setTime() gave and with the settings
// apply() gave: keyframe animations, sprite sheets and the shaders' g_Time move with the time, bound
// values with the settings, and what the scene's scripts gave a value stands before either. A puppet's layer is drawn on
// its mesh, bent on the GPU by its skeleton as its animation layers pose it. A particle layer's systems run on the processor
// (particle_motion.h) and are each drawn at once, a quad a particle. What it does not draw yet -- some particle systems, puppets' morph shapes, a layer on a puppet that cannot be drawn -- is skipped and listed by notDrawn(), and so
// is a layer or an effect this renderer refuses; neither fails the scene.
//
// It starts the scripts (SceneScripting) and draws what they gave; scripts() is for the scene's clock to run
// them by. Words a script writes are not drawn before it has run, as until then they are a placeholder.
//
// A text layer is an image layer whose picture is its words' coverage (text_picture.h), drawn on the
// processor at the size it covers on the largest target its views place it on: again by prepare() when
// its words, its font, its size or its limits change or a view asks for more pixels, by keep() when far
// fewer do. Where the budget has less room for them all, the far too large ones are drawn smaller
// first, then each as much smaller than it needs as every other, and larger again once there is room.
// Its colour, opacity, visibility and the box behind it need no new picture.
//
// A layer with effects shown is drawn into a canvas, each effect's passes run over that picture in
// turn, and the result is laid into the scene with the layer's blend mode. A canvas has about as many
// pixels as the layer covers on the largest target its views place it on (prepare(), keep()), exactly as
// many after fitExactly(), never more
// than the layer's own size, which one kept from frame to frame always has; the effects' shaders are
// told its size in the layer's own units all the same, so an offset they work out from it is the
// same distance on the layer at any size. The canvases are reused from layer to layer: their memory
// is one block, sized for the layer that needs most, which every layer's canvases take in turn, and those of
// every renderer given the same SceneSharing, no two of which may therefore be drawn at once on the GPU; only
// a canvas an effect keeps from frame to frame has its own,
// which moves on once for each new scene time drawn, whatever the view, and starts again from clear when
// a text layer's words change its size. So a renderer that
// keepsCanvases() is drawn for one screen: screens drawn at their own moments would step it at their
// combined rate, and one reading the frame behind it would carry its picture into another's.
//
// The layers attached to a composition layer that does something to them together -- effects, an opacity, a colour, a blend mode, or
// being read by another layer -- are drawn into its canvas, over a copy of what is behind it or, without one, apart from that, so that all
// of it is done to them as to one picture. They end at that layer's rectangle and come at its place in the order; while nothing is done to
// them, as with its effects switched off, they are drawn so without the canvas.
//
// An effect may read the finished picture of another layer. That layer is then drawn into its canvas while someone who is drawn reads it,
// hidden or not, at its own place in the order, or before the first reader if that comes sooner; its picture keeps its memory to itself until
// the last reader is drawn (layOut()), and has at least the pixels its readers show of it (layerScales()).
//
// A texture that is a video plays (scene_video.h): it stands where the scene's clock has it, or a script put it. Only those a draw
// shown now samples are decoded, each once however many draws do, by the prepare() of a frame; and at most kMostSceneVideos at a time,
// or as many as half the limit holds the decoders of, one at least where the rest of the scene leaves room for it: any more stand
// still, which notDrawn() says, until one of those is hidden. Decoders are counted in the limit, and no scene is refused for want of
// room for them; of the videos hidden, only the two seen last keep theirs, to go on at once.
//
// It draws only when asked: nextChange() says when the picture next differs, so a scene with
// nothing moving is drawn once.
//
// Descriptor sets of its own on every descriptor tier, with the binding layout shader_layout.h gives.
// GPU thread only, destruction included; must be destroyed before the Device.

#include "daemon/we_compat/chosen_texture.h"
#include "daemon/we_compat/particle_copies.h"
#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/scene_files.h"
#include "daemon/we_compat/scene_values.h"
#include "daemon/we_compat/shader_compiler.h"
#include "daemon/we_compat/shader_program.h"
#include "daemon/we_compat/picture_copy.h"
#include "daemon/we_compat/puppet_swing.h"
#include "daemon/we_compat/texture_plan.h"
#include "daemon/we_scripts/scene_scripts.h"
#include "scene_sharing.h"
#include "scene_sounds.h"
#include "scene_video.h"
#include "we_project.h"

#include "renderers/renderer_base.h"
#include "vulkan/device.h"
#include "vulkan/gpu_fault.h"
#include "vulkan/memory.h"

#include "give_way.h"
#include "scene_quality_setting.h"
#include "wallpaper_position.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wallpaperx {
struct Region;
}

namespace wallpaperx::we {

// What SceneRenderer::prepare() does when there is no memory to make the effects' canvases as large
// as its view asks (ResourceExhausted, or std::bad_alloc): throw it, or leave them as they are --
// logged once until they are made again -- and draw with them. A DrawSmaller prepare() tries a growth
// that fell short again only once its view asks another size or the room left has grown; a Throw one,
// and the first after a keep(), always. Declared outside the class so a header can name it without
// this one. Text, album pictures and the room for particles too: a DrawSmaller prepare() that had no memory for more keeps what it
// has, and tries again a second of scene time later, or after a keep() or an apply() that changes a value.
enum class CanvasShortfall { Throw, DrawSmaller };

// A scene's scene-wide glow, as far as post-processing changes it. Hdr: Ultra draws it another way than
// Enabled does, or may with other settings or at another time.
enum class GlowKind { None, Normal, Hdr };

// By TextureResolution, the bytes a scene's textures take with it; nothing where it is refused for the limit.
using TexturesUnder = std::array<std::optional<std::uint64_t>, std::size(kTextureResolutions)>;

// The one place the limit of a scene drawn on this device comes from: sceneMemoryLimit() of its largest
// device-local heap on a discrete card, of graphics sharing the computer's memory on anything else.
std::uint64_t sceneMemoryLimit(const Device& device);

// How a scene is fitted into the graphics memory.
struct SceneMemory {
    // What its textures, effect canvases and text pictures may take together, but for what HighQuality lets
    // the textures take past it; and particles, which only ever take the room the canvases and the text have to spare, and past
    // that go beyond the limit, by some 50 MiB a view at most. Nothing: sceneMemoryLimit() of the device.
    std::optional<std::uint64_t> limit;
    TextureResolution textures = kDefaultTextureResolution;
    // The item's compressed copies, which its package's pictures are held as where one fits and the device
    // samples block formats; read during construction only. Null: every picture as it is.
    const PictureCopies* copies = nullptr;
    // What it has in common with the other renderers of the device that are given the same. Null: nothing. The limit counts all it
    // uses, shared or not.
    std::shared_ptr<SceneSharing> sharing;
};

// The scene does not fit its SceneMemory, whatever is made smaller.
struct SceneTooLarge : WallpaperContentError {
    using WallpaperContentError::WallpaperContentError;
};

// The longest a scene being built waits for its scripts' first answer, which takes a few milliseconds. Past it the
// scene is drawn without, and what they give is taken once it comes.
inline constexpr std::chrono::milliseconds kFirstScriptsWait{500};

// How a scene's scripts are run.
struct SceneScripting {
    // As SceneScripts::Setup's.
    std::filesystem::path program;
    std::string language = "en-us";
    // The scene's time they start at.
    double seconds = 0;
    std::chrono::milliseconds wait = kFirstScriptsWait;
    // What plays on the computer as they start.
    std::shared_ptr<const MediaState> media;
    // Those to go on with, of the same scene: another renderer may be drawing with them still, and nothing is waited
    // for. Null, or of another scene: the constructor starts new ones and puts them here, as soon as they are made, so
    // that a constructor that throws leaves them to the next. They stay null for a scene without any.
    std::shared_ptr<SceneScripts> scripts;
    // Its particles to go on with, in the same way: a renderer built again as the scene plays draws every particle where it was.
    std::shared_ptr<SceneParticles> particles;
    // Its puppets' swinging bones, in the same way.
    std::shared_ptr<SceneSwings> swings;
    // Its sounds, in the same way, as long as they are those of `scripts`.
    std::shared_ptr<SceneSounds> sounds;
    // For new ones, SceneScripts::Setup's. With a storedFor the scene is drawn for that screen alone.
    ScriptStorage storage;
};

// Thrown by the constructor when a copy SceneMemory::copies gave could not be read after all: the scene
// itself is as drawable as before, from its own pictures.
struct PictureCopyUnreadable : WallpaperContentError {
    using WallpaperContentError::WallpaperContentError;
};

// The most videos of one scene decoded at a time.
inline constexpr std::size_t kMostSceneVideos = 8;

// The most a scene's text pictures take together, out of SceneMemory::limit: past it they are
// drawn smaller. The basis is in PLAN.md, "Stage 3c-1 bounds".
inline constexpr std::uint64_t kSceneTextBudgetBytes = 32ull << 20;

class TextFonts;
struct TextLayout;
struct TextLook;

class SceneRenderer final : public IRenderer {
public:
    // A texture held halved.
    struct Shrunk {
        // Its file, sanitised for a log.
        std::string file;
        std::uint64_t bytesBefore = 0;
        std::uint64_t bytes = 0;
    };
    struct TextureMemory {
        // What the scene's textures would take unhalved, and take as uploaded.
        std::uint64_t before = 0;
        std::uint64_t held = 0;
        std::vector<Shrunk> shrunk;
    };

    // What moves in the scene as it stands, for a log or a tally.
    struct Motion {
        // Values following a keyframe animation that is still playing, and the highest fps among those animations: the rate
        // they need frames at only while kKeyframeTiming is Stepped.
        std::size_t keyframed = 0;
        double keyframeFps = 0;
        // Puppets' animation layers playing (kPuppetTiming): continuously, so at whatever rate frames are drawn.
        std::size_t puppetLayers = 0;
        // Layers showing a timed sprite sheet of more than one frame, and the most frames per second
        // any of them averages.
        std::size_t spriteSheets = 0;
        double spriteFps = 0;
        // Draws whose shader moves with g_Time, particle systems running, puppets whose bones still swing, and layers whose effects carry their picture over
        // from frame to frame: continuously, so at whatever rate frames are drawn.
        std::size_t timeShaders = 0;
        // Videos playing, each at its own pace.
        std::size_t videos = 0;

        bool still() const { return keyframed == 0 && puppetLayers == 0 && spriteSheets == 0 && timeShaders == 0 && videos == 0; }
    };

    // The target the renderer will be drawn on first, laid out as it will be, which the effects'
    // canvases are made for; and the size of every screen it may be drawn on later, whose canvases are
    // counted against the limit.
    struct FirstTarget {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        Placement placement;
        std::vector<std::array<std::uint32_t, 2>> screens;
    };

    // Reads, compiles and uploads everything a frame can draw, blocking on the shader compiler and the
    // uploads: every layer but one hidden by a value no setting changes, so that a setting shows a
    // layer without building anything. The textures, the text pictures and the effects' canvases share
    // memory.limit: past it the largest textures are halved, each once, until all of it fits. That is
    // Automatic: for HighPerformance every texture a halving makes smaller is halved, and for HighQuality none,
    // which may then take more than the canvases and the text leave of the limit. The canvases and the text
    // pictures are counted at the size the largest of
    // `first`'s target and screens needs to be covered, whatever the placement, or at the layers' own without
    // it, a canvas kept from frame to frame always at its layer's; what the textures leave of the limit
    // bounds both for every view, this first one included, one needing more getting fewer pixels than it
    // covers. Throws WallpaperContentError for a scene it cannot draw at all -- no canvas size, or still past
    // the limit with every texture halved that can be, or for HighQuality with the canvases and text alone --
    // and what the Device and memory throw. A layer on a puppet that cannot be drawn, or pinned to one, is never a
    // reason: it is hidden and listed (we::hiddenByPuppet()). `settings`
    // are the item's settings at their current values, which bound values take; the scene starts at time 0.
    // `scene` is not kept. Null `scripting`: its scripts are not run, which notDrawn() says. Their screen is
    // `first`'s target. Reading and unpacking a texture and compiling a program run under `giveWay`'s await(),
    // with a step() between any two pieces of the rest; what those throw passes through. `chosen` reads the pictures the user chose for the
    // scene's own textures (Setting::Type::SceneTexture), under await() too; without it, and for one it cannot read, the scene's own
    // stands there. `videos`: what the scene's videos are played with; without it a layer showing one is refused. Throws where there is
    // no memory for one of them, unless SceneVideoMeans::withoutRoom.
    SceneRenderer(Device& device, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
                  std::span<const Setting> settings, std::optional<FirstTarget> first = std::nullopt, GiveWay& giveWay = GiveWay::inPlace(),
                  const SceneMemory& memory = {}, SceneScripting* scripting = nullptr, const ChosenTextureReader& chosen = {},
                  const SceneVideoMeans& videos = {});
    ~SceneRenderer() override;

    // What compileAhead() did: the programs it asked for, and those the compiler process failed at -- crashed,
    // ran past its limits, or the wait was stopped -- which say nothing of the shader and are not cached.
    struct CompiledAhead {
        std::size_t programs = 0;
        std::size_t compilerFailures = 0;
        // As unmet().
        UnmetList unmet;
    };
    // Compiles, into `compiler`'s cache, the programs a renderer built with `settings` would, but for those
    // of text layers, and builds nothing else: no device is needed, and any thread may call it. Takes every
    // device limit as large as can be, so it may compile a program a device would refuse. Reads and parses
    // every texture sampled, for its format. Throws as the constructor does, but for what the device throws.
    static CompiledAhead compileAhead(const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
                                      std::span<const Setting> settings, GiveWay& giveWay);

    SceneRenderer(const SceneRenderer&) = delete;
    SceneRenderer& operator=(const SceneRenderer&) = delete;

    // Gives each setting named the value given (adding one the renderer was not told of), for every
    // later record(). True when a value changed, so the picture may have and a frame is due now.
    // Nothing is rebuilt: no setting changes a compiled program, the scene reader
    // refusing a scene whose compile switch is bound to one, and a picture's changes nothing here. A layer's size is the exception to
    // "live": one bound to a setting stays as constructed (logged then). A text layer's new words, font,
    // font size, alignment and limits are shown from the next prepare() on; a font the system has nothing
    // for either leaves the one it has.
    bool apply(std::span<const Setting> settings);

    // The scene's scripts, whose values it draws with; null for a scene without any, or not given the means to run
    // them. Whoever keeps the scene's clock runs them, for the time given to setTime(): a frame is due when
    // scriptRevision() is no longer the one the last was drawn with, whatever nextChange() says.
    SceneScripts* scripts() const { return m_scripts.get(); }
    // Tells them the box of each text whose size they go by, as its values stand at time(): called before each SceneScripts::update().
    void tellTextBoxes();
    // Forgets what scripts pushed of puppets not seen, as no frame need come to take it: called after every answer, by whose values they are seen or not.
    void dropUnseenPushes();
    // What runs in it, for another renderer of the scene to go on with.
    void handOn(SceneScripting& to) const;
    // The scene time that has been run for, on which none of that has anything left to do.
    double ranTo() const;
    // One built with another's scripts and particles takes that one's place from here on: they go by the pictures this one shows, where
    // the user chose others.
    void putToUse();
    // Its sounds, as handOn() gives them, which whoever keeps the scene's clock brings on; null for a scene without any, or
    // not given the means to run it.
    const std::shared_ptr<SceneSounds>& sharedSounds() const { return m_sounds; }
    SceneSounds* sounds() const { return m_sounds.get(); }
    // Another one after what the scripts change of the picture, after another album picture where one is shown, after a video's next
    // picture, there or decoded at last, and after other levels of the sound where something seen moves with it: not after what
    // nobody sees, a hidden layer's place or a field not drawn.
    struct ScriptRevision {
        std::uint64_t fields = 0;
        // MediaState::pictureSerial.
        std::uint64_t album = 0;
        std::uint64_t sound = 0;
        std::uint64_t video = 0;
        bool operator==(const ScriptRevision&) const = default;
    };
    ScriptRevision scriptRevision() const;
    // Brings every video shown now to where it stands at time(). The next prepare() for the same time then does not, and so waits for
    // no decoder.
    void advanceVideos();

    // What plays on the computer, for the scripts (SceneScripts::setMedia()) and for the layers that show the song's album
    // picture or the one before it. Where there is none a layer shows its own picture, or nothing without one. The pictures
    // change together with what the scripts make of the change, from the next prepare() on.
    void setMedia(std::shared_ptr<const MediaState> media);
    const std::shared_ptr<const MediaState>& media() const { return m_media; }
    // Whether anything in the scene takes notice of it, drawn now or not: until the last script that does has ended.
    bool followsMedia() const { return m_showsAlbums || (m_scripts && m_scripts->listens()); }

    // The sound the computer plays, for the scripts and for the shaders that read it, from the next frame on; silence until
    // called. Nothing a draw asks of it is a reason to draw while it is silent.
    void setSound(const SoundLevels& sound);
    // Whether something in the scene takes notice of it: a script that will run again, or a draw shown now.
    bool followsSound() const { return (m_scripts && m_scripts->hears() && m_scripts->nextChange()) || soundSeen(); }
    // The same, shown now or not: setSound() changes nothing in one that does not.
    bool takesSound() const { return (m_scripts && m_scripts->hears()) || m_readsSound; }
    // A draw shown now reads the sound, or shows particles that follow it.
    bool soundSeen() const;

    // Whether the pointer can change what it shows or what its scripts are told, with the settings it has now: a draw that
    // reads it, or shows particles that go by it, and that they do not hide for good, camera parallax they have on, or a script
    // (SceneScripts::followsPointer()).
    // Changed by apply() and by the scripts, either way. Such a renderer is drawn for one screen, whose pointer it follows.
    bool followsPointer() const;
    // Where the pointer went over that screen, `width` by `height` pixels with the canvas laid on it as place() left it, at the
    // scene's time `seconds`, each state in turn: its scripts are told of them all, and the next frame shows the last.
    // An empty trail says that it is as it was told last. One that comes back from away, or in the first trail since
    // pointerStood(), begins where it comes in. A press is its button going down while it is over the screen: one that comes in
    // with the button down is held, not pressed. It is shown by one step however short or long it was, and by none if that first
    // trail holds it or nothing shown reads the button.
    // pointerRevision() moves where that changes what a frame shows; and where the camera parallax eases after it, nextChange()
    // wants a frame at every time until it is still.
    void point(std::span<const Pointer> trail, std::uint32_t width, std::uint32_t height, double seconds);
    std::uint64_t pointerRevision() const { return m_pointerRevision; }
    // It was not told of the pointer for a while, standing still or not following it.
    void pointerStood();
    // What it knows of the pointer at the scene's time `seconds`, and taking that over from the renderer whose place this one takes,
    // before its first frame: it shows the pointer and the camera where they were, and point() goes on from there. Scripts it
    // shares with that one are told nothing by it.
    PointerKept pointerKept(double seconds) const;
    void goOnFrom(const PointerKept& before, double seconds);
    // The last state point() was given; away before the first.
    const Pointer& pointerTold() const { return m_pointerTold; }

    // How the scene-wide glow is drawn from the next prepare() on, Ultra until called: not at all, as the
    // scene's normal one, or in an HDR scene from its HDR threshold. Nothing is rebuilt but a view's
    // (viewFor()), which holds neither the glow's pictures nor the frame copy while only the glow would read that.
    // Returns whether that is another than before: motion() may then answer otherwise.
    bool setPostProcessing(PostProcessing setting);
    // Whatever post-processing says, and though its settings may have it off.
    GlowKind glowKind() const;
    // What the textures would take with each resolution, under the limit and for the screens given at
    // construction. Each halving takes less, and they come in one order, so equal bytes are the same textures.
    const TexturesUnder& texturesUnder() const { return m_texturesUnder; }

    // The scene's own clock for every later prepare() and record(), in seconds since it started; the
    // caller keeps it, so stopping it pauses the scene. Set before the prepare() of the frame it is for,
    // which lays the text out for that moment. Negative or not finite reads as 0.
    void setTime(double seconds);
    double time() const { return m_seconds; }
    // g_Time, the only clock a shader is given, is time() wrapped back to 0 every this many seconds:
    // the 32-bit float it is read as keeps a step under 8 ms, where a scene left running for weeks
    // would step visibly. The wrap is a jump once a day for a shader whose motion has another period.
    // Keyframes and sprite sheets follow time() itself.
    static constexpr double kShaderTimeWrap = 86400;

    // When the picture next differs from one drawn at time(), with the settings and the scripts' values as they
    // stand; ask again after apply(). Nothing: never, so no frame is due until a setting, the placement or the
    // target changes. A time after time(): a keyframe animation's next whole frame on its own fps,
    // until which its values hold, or a sprite sheet's next frame. time() itself: a shader moves with
    // g_Time, an effect shown carries its picture over from frame to frame and is not resting(), particles live, a puppet's animation plays or its bones still swing (or
    // kKeyframeTiming is Continuous and an animation plays), so every frame the caller's frame-rate cap allows
    // differs. A second on where the last prepare() had no memory for a text, an album picture or particles, which the next
    // one then tries again.
    // time() also while the sound moves something seen (setSound()), and for a picture particles are given off by that is still to be
    // looked at, a second after it last was. And the moment tellsAnew() waits for, until it is reached, though the picture may stay as it is.
    std::optional<double> nextChange() const { return orSooner(nextMove()); }
    // Its two parts: without those second tries, the sound and what follows the pointer, so nothing where motion() is still, though a video
    // that stands may owe the picture of the place it was sent to; and
    // that, or the next such try, tellsAnew()'s moment, or time() for the sound or while what follows the pointer has not caught up with
    // it, if sooner.
    std::optional<double> nextMove() const;
    // The effects shown that carry their picture over from frame to frame have come to rest: a frame at any later time is this
    // one, until something else changes. So nextMove() asks for none for them, while motion() still counts them. Known from the
    // GPU a frame or two after they came to it, without waiting or reading a picture back.
    bool resting() const;
    std::optional<double> orSooner(std::optional<double> nextMove) const;
    Motion motion() const;

    // How every later record() lays the canvas on its target; Cover until called. Throws
    // std::invalid_argument for Tile, and for a placement placementAllowed() refuses.
    void place(const Placement& placement);

    // What is built for a screen showing the scene and outlives its frames (uniforms, descriptor
    // sets, the frame copy), named by all it depends on: the target's size and, when a layer or the glow
    // as drawn reads the frame drawn so far, the size of the copy it reads -- the part of the target the placed
    // canvas covers, 0 by 0 otherwise. Not the placement: where the canvas lies is each frame's own,
    // so moving it, or zooming it while it still covers the target, builds nothing.
    //
    // Besides, and not part of its name: what it asks of the effects' canvases and the text pictures,
    // the target pixels a scene unit covers across and down; nothing when the scene has neither or lies
    // wholly off the target.
    using Scale = std::array<double, 2>;
    struct View {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t copyWidth = 0;
        std::uint32_t copyHeight = 0;
        std::optional<Scale> canvasScale;
        bool operator==(const View& other) const
        {
            return width == other.width && height == other.height && copyWidth == other.copyWidth &&
                   copyHeight == other.copyHeight;
        }
    };
    View viewFor(std::uint32_t width, std::uint32_t height, const Placement& placement) const;
    // The most views kept at once.
    static constexpr std::size_t kMaxViews = 32;

    // The views later record()s alternate between, each of which keeps what was built for it. What
    // was built for any other is freed here, after the GPU has finished with it, which this waits
    // for as Device::wait(). Then the effects' canvases not kept from frame to frame are made smaller,
    // to exactly what is asked, when they were made for more than twice what every one of `views`
    // asks (a view asking nothing does not count); never larger, which is prepare()'s. Every canvas
    // block made again, here or by a prepare() since the last keep(), is freed once the frames drawn
    // with it are done, which this waits for: none is held past a keep() that returns. None until
    // called. Throws std::invalid_argument past kMaxViews; what Device::wait() throws, before or after
    // freeing; and what making the canvases throws, which leaves them as they were, the freeing done.
    void keep(std::span<const View> views);

    // prepare() and keep() size the effects' canvases not kept in steps of 4.4%, with headroom, so that a
    // size changing with every frame, as a zoom being dragged, does not make them again each time. This
    // makes them exactly what the largest of the views keep() last named asks, smaller or larger, as far
    // as the room left allows: on that view a layer drawn straight is copied from its canvas pixel for
    // pixel, and one turned or skewed has one canvas pixel per screen pixel along its longer axis. For
    // once the size has stopped changing. Short of room, as near as fits with no canvas left smaller than
    // both its size now and its size at the ask; where nothing does, on the same terms, each axis at the
    // lesser of now and the ask; where neither does, as they are -- unless the room has shrunk below what
    // they take now, when they go down together from there as far as the room needs, not counting what the
    // GPU is still finishing with. Not tried again for that ask until there is more room. Where memory ran
    // out, this or a prepare()'s growth, not tried again until the views keep() names ask another size:
    // nothing tells when another program frees memory, so nothing else is taken for it, a timer least of
    // all. So after a game that held the GPU's memory exits, effects stay at the smaller size until the
    // next zoom, wallpaper or screen change. Logged once until the canvases are made again.
    // Allocates, never waits: what it replaces is freed as a prepare()'s growth is. True when they were
    // made again, which a frame drawn before does not show. Throws what making them throws other than a
    // shortage of memory, leaving them as they were, and is not tried again for that ask either.
    bool fitExactly();
    // While fitExactly() has something to do, when the canvases were last made for another size or the
    // kept views came to ask another: how long the size has stood still. Nothing while it has nothing to do.
    std::optional<std::chrono::steady_clock::time_point> unfittedSince() const;

    // When the canvases are to be made again, as they are, in the memory the other renderers' lie in (ScratchMemory): moveCanvases(). Nothing
    // while they lie there.
    std::optional<std::chrono::steady_clock::time_point> canvasMoveDue();
    // That, due yet or not. Allocates, never waits: what they lay in is held with what else was replaced, until the GPU is done with it. No
    // frame looks different for it. False where there is nothing to do or no memory for it; throws as fitExactly() does.
    bool moveCanvases();

    // Builds what a record() onto a target of this size would, with the placement and time as place() and
    // setTime() left them, unless it is there already. First the effects' canvases not kept from frame to
    // frame are made larger, with some headroom over what is asked (construction's first set has none),
    // when the view asks for more than they were made for, as far as the room left allows; `shortfall`
    // says what a growth memory cannot hold does. Allocates, never waits: the old block is held until
    // the frames drawn with it are done, freed by a later prepare() that finds them done or by keep().
    // A throw leaves the renderer drawing every other view as before: what failed was this view's alone.
    // Then the text pictures, in the same way, and the canvases of a text layer whose words changed size,
    // kept ones too: smaller than asked, for that layer alone, where the room left is short, until a later
    // prepare() finds more. Each picture is sent to the GPU by the next record().
    void prepare(std::uint32_t width, std::uint32_t height, CanvasShortfall shortfall);
    // The text may not be drawn as its values ask, so that what it shows, and notDrawn() tells of, are still the words
    // before: the last prepare() had no memory for it, or an apply() changed a value since. Until a prepare() or keep()
    // draws it.
    bool textShort() const { return m_textShortAt.has_value(); }
    // A canvas block or text picture made again is still held for frames that drew with it, or what a
    // text picture was sent from: the prepare() of a later frame frees it, or dropRetired() or a keep(),
    // which wait.
    bool holdsRetired() const { return !m_retired.empty(); }
    // Frees all of that, waiting for the GPU as Device::wait(), whose failure frees none of it. Allocates
    // nothing, so it is safe where memory is short.
    void dropRetired();

    // Only inside submit(), which is what OffscreenTargetManager::render() calls it from. What it
    // builds for a view stays while keep() names that view, so drawing a kept view again allocates
    // nothing. A view not kept is built when drawn and frees what the GPU has finished with of
    // every other view not kept, so alternating two of those rebuilds on every record(). It draws
    // with the canvases as construction, prepare() and keep() left them. Once in each submit(); a
    // second throws std::logic_error and changes nothing. Does not wait for the GPU, unless it is
    // still drawing the frame kUniformSlots frames back on this view; then as Device::wait().
    [[nodiscard]] VkImageLayout record(VkCommandBuffer cmd, const OffscreenTarget& target) override;
    void submit(Device& device, const std::function<void(VkCommandBuffer)>& recordBatch) override;

    // Frames whose values the GPU may be reading at once: each frame's uniforms are written to the
    // next of this many places in turn.
    static constexpr std::uint32_t kUniformSlots = 3;

    // notDrawn(scene), then the layers and effects refused here, then the scripts that stopped, then the fonts standing in for others and
    // the system fonts taken for characters a font lacks, in the text as last laid out: ask after the
    // prepare() that follows a change. Reads no font.
    std::vector<NotDrawn> notDrawn() const;
    // What the scene and the programs drawing it ask for and is not done, besides what notDrawn() lists.
    const UnmetList& unmet() const { return m_unmet; }
    // A picture the user chose that does not show as it is, why, and how that goes on: "is not shown, its file is not found".
    struct ChosenAmiss {
        std::string path;
        std::string what;
        // Though not as chosen.
        bool shown = false;
        bool operator==(const ChosenAmiss&) const = default;
    };
    const std::vector<ChosenAmiss>& chosenAmiss() const { return m_chosenAmiss; }
    // For partlySupported() to say of the scene: of notDrawn() and of what is seen of unmet() and the scripts' own, what the user can
    // miss. Nothing of a layer that is hidden as the settings stand and that nothing else shows.
    std::vector<NotDrawn> toTell() const;
    // Whether a text that particles are given off by came to have, or no longer has, fewer places than its size asks for, or other
    // videos stand still, since this was last asked: notDrawn() lists that.
    bool thinnedAnew() { return std::exchange(m_thinnedAnew, false); }
    // Whether an animation that plays once has turned something off for good since toTell() was asked, which may then say less.
    bool tellsAnew() const { return m_tellAgain && m_seconds >= *m_tellAgain; }
    const TextureMemory& textureMemory() const { return m_textureMemory; }
    // The effects it draws when shown, over every layer.
    std::size_t effectsDrawn() const;
    // The text layers it draws when shown, and their pictures' memory as made now.
    std::size_t textsDrawn() const;
    std::uint64_t textBytes() const { return m_textBytes; }
    // The memory the effects' canvases take as made now: the block every layer's take in turn.
    // Besides it, keptCanvasBytes().
    std::uint64_t canvasBytes() const { return m_canvasBytes; }
    // The canvases effects keep from frame to frame, at four bytes a pixel, two pictures each: at
    // their layer's own size, so changing only with a text layer's words.
    std::uint64_t keptCanvasBytes() const;
    // Some effect keeps a canvas from frame to frame, shown or not: fixed from construction.
    bool keepsCanvases() const;
    // What it carries on from frame to frame is one screen's: it keepsCanvases(), or has particles that take from a layer another side of the
    // screen moves, or it alone, or scripts that keep things for the screen (SceneScripts::storedFor()). Fixed from construction.
    bool carriesOneScreen() const { return keepsCanvases() || m_particlesAcross || (m_scripts && m_scripts->storedFor()); }
    // Drawn for one screen only: that, or it followsPointer() now.
    bool forOneScreen() const { return carriesOneScreen() || followsPointer(); }
    // The copy of the frame drawn so far that blend modes and the glow read, and the glow's pictures,
    // for a target of this size with the placement as place() left it: 0 when nothing reads one.
    // Besides the target itself.
    std::uint64_t frameCopyBytes(std::uint32_t width, std::uint32_t height) const;
    // In canvas units.
    std::uint32_t canvasWidth() const { return m_canvasWidth; }
    std::uint32_t canvasHeight() const { return m_canvasHeight; }

private:
    struct Uploaded;
    struct Pipeline;
    struct Compiled;
    struct Node;
    struct Draw;
    struct Canvas;
    struct CanvasImage;
    struct EffectLayer;
    struct Glow;
    struct Framing;
    struct Retired;
    struct TextImage;
    struct AlbumImage;
    struct TextLayer;
    struct BoxedText;
    struct TextPlan;
    struct PuppetLayer;
    struct ParticleLayer;
    struct ParticleRope;
    struct ParticleQuads;
    struct ParticleOwner;
    struct Lender;
    struct LentText;
    class Builder;
    // Width and height per entry of m_canvases.
    using CanvasSizes = std::vector<std::array<std::uint32_t, 2>>;

    // What a pipeline's colour attachment does with the fragment colour.
    enum class Blend { Replace, Alpha, Add };
    // What a pipeline draws into: the target, whose alpha stays opaque, or a canvas, whose alpha the
    // effects and the layer's blending read.
    enum class Attachment { Target, Canvas };
    // What a program's vertex inputs are read from: m_vertices, or a framing's particles.
    enum class Vertices { Quads, Particles, Ropes };
    // In record()'s order: one draw; the picture of a layer with effects, or that others read; or that layer at its own place, which lays the
    // picture in, or draws its own when no effect is shown. Open: the canvas of a layer that others are drawn into, before the first of them.
    struct Item {
        enum class Kind { Draw, EffectLayer, Picture, Open };
        Kind kind = Kind::Draw;
        std::size_t index = 0;
    };

    // For compileAhead(): no device, and nothing made.
    struct NoDevice {};
    SceneRenderer(NoDevice, const Scene& scene, std::span<const Setting> settings);

    void createLayouts();
    // `cullsBack`: what faces away is left out.
    Pipeline pipelineFor(Compiled& compiled, Blend blend, Attachment attachment, Vertices vertices, bool cullsBack);
    VkRenderPass renderPass(bool first, bool last);
    // Clearing a canvas first, or drawing over its picture; either leaves it ready to sample.
    VkRenderPass canvasPass(bool clear);
    Framing& framingFor(const View& view);
    // m_canvases[index]'s image. A kept one's: the picture its effect's steps draw into, `drawnInto`,
    // when `stepped`, the other (as it was before them) otherwise.
    const CanvasImage& canvasImage(std::size_t index, std::uint8_t drawnInto, bool stepped) const;
    // The view and framebuffer of a canvas whose image is made and bound.
    void finishCanvas(CanvasImage& canvas, std::uint32_t width, std::uint32_t height);
    void releaseCanvas(CanvasImage& canvas) noexcept;
    // A canvas not kept: its view, framebuffer and image, not the memory it is bound to.
    void releaseShared(CanvasImage& canvas) noexcept;
    // A kept canvas's own two pictures at the size it holds, cleared by the next record().
    void makeKept(Canvas& canvas);
    // m_canvasRoom less the views' particles, but no less than construction counted the canvases and the text at.
    std::uint64_t roomBesideParticles() const;
    // That less the text pictures, were they to take `textBytes`, or what the budget left for them
    // if that is more.
    std::uint64_t canvasRoomBeside(std::uint64_t textBytes) const;
    // That beside the text pictures as they are, less everything m_retired holds.
    std::uint64_t canvasRoomLeft() const;
    // The canvases as they are.
    CanvasSizes madeSizes() const;
    // The largest View::canvasScale of m_kept; nothing where none asks one.
    std::optional<Scale> keptNeed() const noexcept;
    // keptNeed(), where fitExactly() has something to do for it.
    std::optional<Scale> unfittedNeed() const;
    // Logs a DrawSmaller growth or fit that ran out of memory, the first since the canvases were made.
    void logCanvasesShort(const char* why);
    // By layer of m_effectLayers, canvas pixels per unit of its own for views needing `scale`: what it covers there, or what its readers show of it.
    std::vector<double> layerScales(Scale scale) const;
    // The layer's canvases not kept, as large as that asks, into `sizes`.
    void sizeShared(const EffectLayer& layer, double perUnit, CanvasSizes& sizes) const;
    // Where the canvases not kept lie in the block they share, by their place in m_canvases, `offset` set from the other two; how large it is.
    struct Lying {
        VkDeviceSize size = 0;
        VkDeviceSize alignment = 1;
        VkDeviceSize offset = 0;
    };
    VkDeviceSize layOut(std::vector<Lying>& canvases) const;
    // The canvases' memory at these sizes, as the budget counts it.
    std::uint64_t countedBytes(const CanvasSizes& sizes) const;
    // The canvases at the size for views needing `scale`, as far as `room` allows, `scale` stepped down
    // to what it allows, or to the least; kept ones as they are.
    CanvasSizes canvasSizes(Scale& scale, std::uint64_t room) const;
    // A step of the canvases' scale down, but never past m_budgetScale on the way: an axis above it stops on it, and
    // one at or below it waits there for the other. So a search started anywhere tries the scale the budget planned.
    Scale stepDown(Scale scale) const;
    // The canvases as they are, but each text layer's at the size its nominal one asks at m_canvasScale:
    // stepped down, that layer's alone, until they all fit `room`, or what they all take now; its kept ones
    // only where that costs its others no pixels. Then the same of the other layers whose picture is read, by a text or not, but none smaller
    // than it is for want of room. `fellShort` is set when some layer got less than it asks.
    CanvasSizes textCanvasSizes(std::uint64_t room, bool& fellShort) const;
    // The canvases made again for views needing `wanted`, unless they are that size already or `room`
    // allows less than `least` on either axis, or than `floor` for any canvas where one is given;
    // m_canvasScale becomes what it allowed. True when they were made again.
    bool fitCanvases(Scale wanted, Scale least, std::uint64_t room, const CanvasSizes& floor = {});
    // fitCanvases() with headroom, for a view needing `need`, when they were made for less.
    void growCanvases(Scale need, CanvasShortfall shortfall);
    // Every canvas not kept made at `sizes`, and each kept one of another size, unless they are all that
    // size; each of `texts` put in place of the m_texts entry paired with it; and every view given
    // descriptor sets naming them. The old ones go to m_retired. A throw leaves all as it was.
    void remake(const CanvasSizes& sizes);
    // `albums`, null for leaving them, become m_albums; those of the old ones not among them are retired. `move`: `sizes` being those
    // they have, those not kept are made again all the same, in the best memory for them or not at all.
    void remake(const CanvasSizes& sizes, std::vector<std::pair<std::size_t, TextImage>>& texts, std::array<AlbumImage, 2>* albums = nullptr,
                bool move = false);
    // The text layer's picture step (sixteenths of a doubling, rounded up) for views needing `scale`, where
    // pose() left it, and for those that read it needing `read` pixels a unit of its own.
    std::int16_t textStep(const TextLayer& text, Scale scale, double read = 0) const;
    // `step`, or the nearest below it, but not below `least`, whose picture of `layout` for `look` takes no more than
    // `room` bytes.
    std::int16_t fittingStep(const TextLayout& layout, const TextLook& look, std::int16_t step, std::uint64_t room, std::int16_t least) const;
    // `layout` drawn at `step` for `look`, and ready to be sent; `ownShader`: for the shader of styled text.
    TextImage makeText(bool ownShader, const TextLayout& layout, const TextLook& look, std::int16_t step);
    void releaseText(TextImage& image) noexcept;
    // Every text picture whose layer's values ask other words, a look it does not serve or, for views needing `scale`, more pixels
    // there is room for, drawn again, and the canvases of text layers made short of room made larger where
    // there is more; with `shrink` also the pictures holding more than twice the pixels a side asked,
    // which otherwise go only where their room is wanted.
    void refreshTexts(std::optional<Scale> scale, bool shrink);
    // Sets each plan's step, so that the pictures take no more than `share` bytes together: what each needs where there is room,
    // whatever the others took before, and else at most so many bytes, as many for every one. What they all take then.
    std::uint64_t fitTexts(std::vector<TextPlan>& plans, std::uint64_t share, bool reclaim) const;
    // The layer's words as they stand; none while they are a script's placeholder.
    std::string_view wordsOf(const TextLayer& text) const;
    // TextFonts' number of the font the layer's values ask for.
    std::size_t fontOf(const TextLayer& text);
    void sendTexts(VkCommandBuffer cmd);
    // The state whose pictures are to be shown; null for none yet.
    const MediaState* shownMedia() const;
    // The album pictures made ready to be sent, where they are others than those held.
    void refreshAlbums(CanvasShortfall shortfall);
    AlbumImage makeAlbum(std::shared_ptr<const MediaPicture> picture);
    void releaseAlbum(AlbumImage& image) noexcept;
    void sendAlbums(VkCommandBuffer cmd);
    // Kept canvases made since the last frame, made transparent before anything reads them.
    void clearKept(VkCommandBuffer cmd);
    // Gives a text layer's canvases their size in its units, `size` being that of what its effects work over.
    void resizeFor(const EffectLayer& layer, const std::array<std::uint32_t, 2>& size);
    // A pool and m_descriptorSets sets from it, not written.
    void allocateSets(VkDescriptorPool& pool, std::vector<VkDescriptorSet>& sets);
    struct VideoLayer;
    bool videoSeen(const VideoLayer& video) const;
    Playhead videoHead(const VideoLayer& video) const;
    // At that place, 0 where it stands.
    static double videoRate(const VideoLayer& video, const Playhead& head);
    // Has hidden videos give up their decoders, the longest hidden first, until no more than `most` of them hold one, and `mostOfAll` of
    // all, or none is left to; how many still do.
    std::size_t restHidden(std::size_t most, std::size_t mostOfAll);
    // What m_retired holds that the GPU has finished with.
    void freeRetired() noexcept;
    void releaseRetired(Retired& retired) noexcept;
    // The images of those not kept into `memory`, taken in place of m_canvasMemory, at the sizes they hold; what they ask of it. `move`: as
    // remake().
    VkDeviceSize makeSharedCanvases(std::vector<Canvas>& canvases, ScratchMemory::Share& memory, bool move = false);
    // Every one of the framing's sets, with the canvases as they are now.
    void writeSets(Framing& framing);
    Moment now() const { return {m_settings, m_seconds}; }
    void showNodes() const;
    // Its part for what is drawn into the canvas of that layer, known to be made or not by then.
    void showGroup(std::size_t layer, const Moment& at) const;
    // Where what goes by `surface` (Draw::surface) is drawn now: the nearest of the layers it is in that is made, `past` how many that are not.
    struct Landing {
        std::optional<std::size_t> surface;
        std::uint32_t past = 0;
    };
    Landing landing(std::optional<std::size_t> surface) const;
    // It is not turned against what it is drawn on, so that a scissor can cut what is in it to its rectangle.
    bool cutsStraight(const EffectLayer& layer, const Moment& at) const;
    bool visible(const Draw& draw) const;
    bool drawn(const Draw& draw) const;
    // The same, and as fillParticles() left its system there is something to draw.
    bool recorded(const Draw& draw) const;
    // Whether the album pictures there are to be are seen, those not held yet among them.
    bool albumSeen() const;
    // Which of m_albums there are, a bit each.
    std::uint8_t heldAlbums() const;
    // Of every field there is, seen or not.
    std::uint64_t allScriptsRevision() const { return m_scripts ? m_scripts->revision() : 0; }
    // Where the camera parallax stands at the scene's time `seconds`, each way -1 to 1 from the middle, y up.
    std::array<double, 2> parallaxAt(double seconds) const;
    // How far it then moves a layer without a parent of depth 1, in the scene's units; nothing while it is off.
    std::array<double, 2> parallaxShift(double seconds) const;
    // Where the sides of a screen of that size are, as the canvas is laid there now; nothing where no layer keeps to one or none of the canvas is seen.
    std::optional<ScreenSides> sidesOf(std::uint32_t width, std::uint32_t height) const;
    // That screen is the one prepared or drawn for: what keeps to its sides is where it has them, once posed.
    void seeSides(std::uint32_t width, std::uint32_t height);
    // Node::kept, its parent's being there.
    Vec2 keptOf(const Node& node, const Moment& at) const;
    // The draw is hidden by its layer, a layer it is in, or its effect, and only another setting could show it, nor does its layer's picture show
    // in another's (`read`, as readStill() gives it).
    bool hiddenForGood(const Draw& draw, const std::vector<bool>& read) const;
    // By layer of m_effectLayers, whether a draw that is not hidden for good reads its picture.
    std::vector<bool> readStill() const;
    // It is on, and moves a layer shown or a draw shown reads it.
    bool parallaxShown() const;
    // Some draw shown reads where the pointer is or was in the frame before, that alone, or its button.
    enum class PointerUse { Place, Last, Button };
    bool pointerShown(PointerUse use) const;
    // time() where what follows the pointer has not caught up with it: the camera parallax easing, or a draw reading where it
    // was in the frame before that was not where it is, or its button where that is no longer as in the last frame.
    std::optional<double> pointerCatchUp() const;
    // Every node's transform and visibility, every sprite sheet's frame and every puppet's bones, unless m_posed.
    void pose();
    void posePuppet(PuppetLayer& puppet, const Moment& at);
    // The same of one whose bones swing or are for scripts, by where pose() put its layer.
    void swingPuppet(PuppetLayer& puppet, const Node& node, const PuppetSwing::Air& air);
    // `places` in its parent's space each, but for the bones scripts set. `space`: the bones' in the scene.
    std::vector<PuppetMatrix> asScripted(const PuppetLayer& puppet, const PuppetMatrix& space, std::vector<PuppetMatrix> places) const;
    void placeBones(PuppetLayer& puppet, std::span<const PuppetMatrix> local);
    // Every particle system brought to time(), those of hidden layers too, so that they are found where they would be once shown.
    void stepParticles(const Moment& at);
    // The pictures given off by particles as they are now, those that are to change looked at about once a second.
    void look(const Moment& at);
    // What a lent text's picture is to be made from now.
    LentText wantedOf(const Lender& lender, const Moment& at) const;
    // One text's picture; whether it had to be drawn for that.
    bool lookAtText(Lender& lender, const Moment& at);
    // When a frame is due for look() to do what it still owes there, or for what changes by itself; nothing where it owes nothing.
    std::optional<double> lookDue(const Lender& lender, const Moment& at) const;
    // Those whose picture a layer shown gives off particles by, as showNodes() left them.
    template <class OnLender> void eachPictureSeen(OnLender&& with) const;
    // What the layer's systems take from others, and where those are; `toLayer`: from the scene to the layer.
    void lend(ParticleLayer& layer, const PuppetMatrix& toLayer, const Moment& at);
    // Where the control points of that system are now, whatever they go by.
    ParticlePoints pointsOf(const ParticleLayer& layer) const;
    // How much of it is over by the clock on the wall.
    double shareOfDay();
    // The pointer in what is seen so; nothing while it is away.
    std::optional<ParticleVec> pointerIn(const PuppetMatrix& seen, const std::optional<PuppetMatrix>& inverse) const;
    // A system's ropes as its particles stand, undivided but for how many pieces each part is to have. How many parts that is.
    double layRopes(ParticleLayer& layer, const Moment& at);
    // One's quads, `drawn` of them, into the buffer.
    void fillRope(const ParticleLayer& layer, const ParticleRope& rope, void* corners) const;
    // Particles shown go by the pointer.
    bool particlesFollowPointer() const;
    // Where in the scene's units a pointer over its screen is, as the canvas is laid there now.
    Vec2 pointerInScene(const PointerOver& state) const;
    // And in its pixels.
    Vec2 pointerOnScreen(const PointerOver& state) const;
    // The sides of its screen, which need not be the one last drawn for; none moves anything while none of the canvas is seen there.
    ScreenSides pointerSides() const;
    void tellScripts(const Pointer& state, double seconds);
    // Tells them where it is once more if they heard of another place, the screen or the canvas on it having changed; or if they
    // never heard, unless it stood, when that is not known.
    void tellScriptsAnew(double seconds);
    // Room for that many particles, or none, in place of what the framing has, which goes to m_retired. A throw changes nothing.
    void makeParticles(Framing& framing, std::uint32_t room);
    // Room for the particles pose() left; where memory is short of it for DrawSmaller, as it was, and the rest are not drawn.
    void growParticles(Framing& framing, CanvasShortfall shortfall);
    // Album pictures and particles there was no memory for are tried again by the next prepare().
    void retryShort() noexcept;
    // Those there is room for, into the framing's present place.
    void fillParticles(const Framing& framing);
    template <class OnField, class OnSheet, class OnTime, class OnCarried, class OnPuppet>
    void eachSource(OnField&& field, OnSheet&& sheet, OnTime&& time, OnCarried&& carried, OnPuppet&& puppet) const;
    // nextMove() but for the effects that carry their picture over, which `carries` becomes true for.
    std::optional<double> nextMove(bool& carries) const;
    // What askStill() needs, where some effect carries its picture over.
    void makeStill();
    // Has the GPU count the pixels this frame's step changed in what such effects carry over, unless something else moves too.
    void askStill(VkCommandBuffer cmd, const Framing& framing);
    // Seconds since the frame before, as shaders are told: the same again for a frame drawn once more at its time.
    double frameTime() const;
    // What shaders are told of the left button.
    struct Button {
        // As the step ends, or a press falls in it.
        bool held = false;
        // A press falls in it.
        bool pressed = false;
        bool operator==(const Button&) const = default;
    };
    // A step of the effects that carry their picture over and go on by g_Frametime. They are steps of a simulation whose looks hang
    // on their length, so a frame sooner than kShortestStep after a step's beginning draws that step again, longer, from the
    // same picture, and every frame rate above it looks as it does. Stock effects are made for 60 frames a second or fewer.
    struct TimedStep {
        double from = 0;
        double length = 0;
        // Where the pointer was as it began.
        Vec2 pointer{0.5, 0.5};
        Button button;
    };
    // A hair under a 60th of a second, so that rounding does not make one frame in some two at 60.
    static constexpr double kShortestStep = 0.016;
    // That of the frame now recorded, and which it is to be.
    TimedStep m_timedStep;
    // The same for every other draw, whose steps are its frames.
    Button m_button;
    TimedStep timedStep() const;
    // Its effect is stepped so.
    bool isTimed(const Draw& draw) const;
    // The pointer did not cross the screen to here.
    void enterAt(const Vec2& at);
    struct Onto;
    Onto ontoFrame(const Region* region) const;
    Onto ontoGroup(std::size_t surface) const;
    void fillUniforms(const Region* region, const OffscreenTarget& target, std::uint8_t* blocks) const;
    void releaseFraming(Framing& framing) noexcept;
    void releaseCanvases(std::vector<Canvas>& canvases, ScratchMemory::Share& memory) noexcept;
    void releaseObjects() noexcept;

    // What toTell() goes by, defined in the .cpp.
    struct Switch;
    struct Showing;
    struct Gap;
    // From then on only another setting could turn it on: the one rule for what is hidden.
    bool offForGood(const Switch& what, const Moment& at) const;
    // By their place in m_showing: the layer is so now, or one it is in, but for one it is drawn into that is read all the same (`read`, as
    // readStill() gives it).
    std::vector<bool> hiddenForGood(const std::vector<bool>& read) const;
    // When the next is so that plays once.
    std::optional<double> nextHidden() const;
    // Into m_unmet, those that m_notDrawn lists.
    void noteScriptsNotRun(const Scene& scene);

    // Null only for compileAhead().
    Device* m_device;
    std::vector<NotDrawn> m_notDrawn;
    UnmetList m_unmet;
    std::vector<ChosenAmiss> m_chosenAmiss;
    // Every object of the scene, in its order; and where there, by its id.
    std::vector<Showing> m_showing;
    std::unordered_map<std::int64_t, std::size_t> m_showingOf;
    std::vector<Gap> m_gaps;
    // nextHidden(), as toTell() was last asked; nothing where there was nothing to say.
    mutable std::optional<double> m_tellAgain;
    // Some layer is tilted, or may come to be.
    bool m_tilts = false;
    TextureMemory m_textureMemory;
    TexturesUnder m_texturesUnder;
    std::uint32_t m_canvasWidth = 0;
    std::uint32_t m_canvasHeight = 0;
    // Nothing: the scene does not clear, which draws as black.
    std::optional<Resolved<Vec3>> m_clearColor;
    Placement m_placement;
    SettingValues m_settings;
    std::shared_ptr<SceneScripts> m_scripts;
    double m_seconds = 0;
    // How far the clock on the wall is ahead, as asked in that second.
    std::time_t m_zoneAsked = -1;
    long m_aheadOfUtc = 0;
    // pose() has run for all it depends on as it stands: the nodes and draws, m_settings, m_seconds,
    // which texts are empty, m_sides, and the scripts' values. Whatever changes one of them clears this, but for the last, which
    // stood at m_posedRevision, and for the sides, which seeSides() makes up for.
    bool m_posed = false;
    std::uint64_t m_posedRevision = 0;
    // scriptRevision(), its album and sound the last while an album picture, or a draw reading the sound, was shown; and the
    // allScriptsRevision() and serials it was worked out at.
    mutable ScriptRevision m_shownRevision{};
    mutable ScriptRevision m_shownRevisionAt{};

    // The first is a 1x1 white placeholder, for a slot nothing else fills; the second a clear one, for the slot of a picture
    // there is none of.
    std::vector<std::unique_ptr<Uploaded>> m_textures;
    std::vector<VideoLayer> m_videos;
    // How many of them may be decoded at a time.
    std::size_t m_mostDecoding = 0;
    // advanceVideos()'s: how often it ran, how often a picture changed by it, and how many are failed and how many find no room.
    std::uint64_t m_videoTurn = 0;
    std::uint64_t m_videoSerial = 0;
    // The time it ran for, until a prepare() has made use of that.
    std::optional<double> m_videosAt;
    std::array<std::size_t, 2> m_videosAmiss{};
    // For putToUse().
    SceneScripts::Setup::Pictures m_scriptPictures;
    std::vector<std::unique_ptr<Compiled>> m_programs;
    // The objects the draws hang from, each after its parent.
    std::vector<Node> m_nodes;
    // Some of them keeps to a side of the screen, or may come to; and seeSides()'s.
    bool m_keepsToSides = false;
    ScreenSides m_sides;
    // carriesOneScreen()'s.
    bool m_particlesAcross = false;
    // Of every node with a skeleton, by Node::puppet.
    std::vector<PuppetLayer> m_puppets;
    // Scene::physics, where some puppet has a rope to hang in it.
    struct Air {
        Resolved<Vec3> gravityDirection;
        Resolved<double> gravityStrength;
        Resolved<bool> windOn;
        Resolved<Vec3> windDirection;
        Resolved<double> windStrength;
    };
    std::optional<Air> m_air;
    // The systems drawn, by Draw::particles, and where they stand, by ParticleLayer::running.
    std::vector<ParticleLayer> m_particleLayers;
    std::vector<ParticleOwner> m_particleOwners;
    // The layers whose path, picture or bones particles go by, by ParticleLayer::lent.
    std::vector<Lender> m_lenders;
    bool m_thinnedAnew = false;
    std::shared_ptr<SceneParticles> m_particles;
    std::shared_ptr<SceneSwings> m_swings;
    std::shared_ptr<SceneSounds> m_sounds;
    // What stepParticles() left to draw, over every system shown: one a sprite, and one a piece of a rope.
    std::uint32_t m_particleQuads = 0;
    // stepParticles()'s, by system: of those drawn, and of those that are only run.
    std::array<std::vector<double>, 2> m_particleCounts;
    // The same of the copies that particles set off, by child; and what each of those may hold, by layer.
    std::vector<double> m_copyCounts;
    std::vector<ParticleCopies::Room> m_particleRooms;
    // layRopes()'s, of one particle.
    std::vector<ParticlePast> m_way;
    // How far the camera of what has a depth stands before the scene's plane.
    double m_cameraDistance = 1;
    std::vector<Draw> m_draws;
    std::vector<Item> m_items;
    // In the order they are run: each before those that read it.
    std::vector<EffectLayer> m_effectLayers;
    // The scene-wide glow, drawn over the finished frame; nothing without one.
    std::unique_ptr<Glow> m_glow;
    PostProcessing m_postProcessing = PostProcessing::Ultra;
    std::unique_ptr<TextFonts> m_fonts;
    // Where a font a setting names is found; nothing when no text layer's font follows one.
    std::optional<SceneFiles> m_files;
    std::vector<TextLayer> m_texts;
    // tellTextBoxes()'s.
    std::vector<BoxedText> m_boxedTexts;
    // By text, layerScales() at `scale` for those that read it, 0 without any; until a layer's nominal size changes (resizeFor()).
    struct TextsRead {
        Scale scale{};
        std::vector<double> perUnit;
    };
    std::optional<TextsRead> m_textsRead;
    std::uint64_t m_textBytes = 0;
    // What the budget counted for them: on the largest screen, with the words as constructed.
    std::uint64_t m_textReserve = 0;
    std::uint32_t m_maxImageSide = 0;
    // A draw samples an album picture. As albumPictureOf() numbers them: what is held of them, at most some 6 MiB each and not
    // counted in the limit, and the MediaState::pictureSerial they are of.
    bool m_showsAlbums = false;
    std::shared_ptr<const MediaState> m_media;
    // Some draw's program reads the sound, or its particles follow it, shown or not.
    bool m_readsSound = false;
    // As setSound() gave it, and how many times other levels were.
    SoundLevels m_sound;
    std::uint64_t m_soundSerial = 0;
    std::unique_ptr<std::array<AlbumImage, 2>> m_albums;
    std::uint64_t m_albumsSerial = 0;
    // As m_textShortAt, for those of this serial.
    struct AlbumsShort {
        double at = 0;
        std::uint64_t serial = 0;
    };
    std::optional<AlbumsShort> m_albumsShort;
    // The scene time at which a DrawSmaller prepare() last had no memory for a text picture, or kUntried for the next
    // one to try whenever it comes: after a change of a value, or a keep() that found it short. Nothing once there was.
    static constexpr double kUntried = -std::numeric_limits<double>::infinity();
    std::optional<double> m_textShortAt;
    std::vector<Canvas> m_canvases;
    // Never null but in one with no device.
    std::shared_ptr<SceneSharing> m_sharing;
    // What the canvases not kept are bound into, overlapping from layer to layer (layOut()), and with those of the other renderers.
    ScratchMemory::Share m_canvasMemory;
    std::uint64_t m_canvasBytes = 0;
    // What the canvases not kept were last made for, as View::canvasScale, as far as the room
    // left allowed; a text layer's, or one's that is read, may be smaller (textCanvasSizes()).
    Scale m_canvasScale{};
    // As View::canvasScale: what the budget counted the canvases at, covering the largest screen rounded up to a step.
    Scale m_budgetScale{};
    // The canvases others are drawn into are as fine as the screen there (layerScales()), as the budget left room for.
    bool m_sharpGroups = false;
    // What the textures leave of SceneMemory::limit, or what the budget counted for the rest where HighQuality
    // lets them take more than that leaves. All that is held against it -- canvases, text
    // pictures, m_retired -- is counted as the budget counts canvases, not at what the driver pads it to.
    // What m_retired holds counts only against growing every canvas (canvasRoomLeft()): the GPU is done
    // with it within a few frames, where text's pictures and canvases keep their size for longer. The
    // canvases a remake replaces are held beside the new ones, uncounted, until the remake puts them there.
    std::uint64_t m_canvasRoom = 0;
    // Of it, what the budget counted the canvases and the text at.
    std::uint64_t m_countedRoom = 0;
    // What fell short of the need it was for, held until a keep() after which the views ask another; where
    // only the room was short, also until there is more than it left then, `room`. Nothing there where
    // memory ran out.
    struct Shortfall {
        Scale need{};
        std::optional<std::uint64_t> room;
    };
    // A growth's, for one view's need; cleared by a growth or fit that reaches it.
    std::optional<Shortfall> m_shortfall;
    // fitExactly()'s, for keptNeed(), written before it tries; cleared once the canvases reach it. Its own, so
    // that a growth for one screen's view does not undo it for another's.
    std::optional<Shortfall> m_fitShortfall;
    // unfittedSince()'s: when m_canvasScale or keptNeed() last changed.
    std::chrono::steady_clock::time_point m_resizedAt{};
    // The room (canvasRoomBeside()) in which the canvases of some text layer, or of one that is read, last got less than they ask; nothing
    // when none did. They are tried again only once there is more.
    std::optional<std::uint64_t> m_textCanvasShort;
    // A CanvasShortfall::DrawSmaller growth failed and was logged since the canvases were last made.
    bool m_shortfallLogged = false;
    // Canvases made again, and the descriptor sets that named them, until the GPU is done with them.
    std::vector<Retired> m_retired;
    // record()'s own, per canvas: whether it holds this frame's picture of the layer being drawn.
    std::vector<std::uint8_t> m_canvasWritten;
    // record()'s: the effects with kept canvases it ran, by layer and effect, whose step submit()
    // takes as done once the frame is the GPU's.
    std::vector<std::pair<std::size_t, std::size_t>> m_stepped;
    // A layer's draw, shown or not, reads the frame drawn so far.
    bool m_layersReadFrame = false;

    // A draw, shown or not, reads the pointer or where it was in the frame before, or shows particles that go by it.
    bool m_readsPointer = false;
    // The scene's camera parallax, where it can be on: easing from `from` towards `aim` since the scene's time `since`, each
    // way -1 to 1 from the middle, y up. The aim is the pointer's place times the mouse influence, or the middle while it is
    // away.
    struct Parallax {
        Resolved<bool> on;
        Resolved<double> amount;
        Resolved<double> delay;
        Resolved<double> influence;
        std::array<double, 2> from{};
        std::array<double, 2> aim{};
        double since = 0;
    };
    std::optional<Parallax> m_parallax;
    // Where the pointer last was over the screen, which it is taken to stay at while away, the middle until then; and where
    // it was in the last frame and in the one before it, which g_PointerPositionLast reads. In fractions of the screen, y down.
    Vec2 m_pointer{0.5, 0.5};
    Vec2 m_pointerDrawn{0.5, 0.5};
    Vec2 m_pointerBefore{0.5, 0.5};
    // Its button was pressed since the last frame.
    bool m_pressDue = false;
    // pointerStood(), or never told; until told again.
    bool m_pointerStood = true;
    Pointer m_pointerTold;
    // The screen it is over, as last told or prepared for.
    std::array<std::uint32_t, 2> m_pointerScreen{};
    std::uint64_t m_pointerRevision = 0;
    // The last frame submitted: its time, and frameTime() in it. A scene that rested or stood goes on as after one long frame,
    // not as after all of that time.
    static constexpr double kLongestFrame = 0.1;
    struct LastFrame {
        double at = 0;
        double length = 0;
        Button button;
        TimedStep step;
    };
    std::optional<LastFrame> m_lastFrame;
    // A frame now is that one once more, and is told the same.
    bool drawnAgain() const { return m_lastFrame && m_lastFrame->at == m_seconds; }
    // As a frame at another time is told it.
    Button buttonNow() const;
    // That is not what the last frame was told, or was not all.
    bool buttonOwed() const;

    // The canvases of effects that carry their picture over, each with a descriptor set of its own from m_carriedSets on.
    struct Carried {
        std::size_t layer = 0;
        std::size_t effect = 0;
        std::size_t canvas = 0;
    };
    std::vector<Carried> m_carried;
    std::uint32_t m_carriedSets = 0;
    // All a frame depends on besides the time: another when something changes that is not of itself, the last counting apply(), the
    // canvases, the screen and post-processing.
    struct StillFor {
        ScriptRevision scripts;
        std::uint64_t pointer = 0;
        std::uint64_t given = 0;
        bool operator==(const StillFor&) const = default;
    };
    std::uint64_t m_given = 0;
    StillFor stillFor() const;
    // By the query of the same place, what a frame asked: answered once `frame` is done, and good until something else moves.
    struct StillQuestion {
        StillFor of;
        std::optional<double> until;
        std::optional<Device::SubmitTicket> frame;
    };
    std::array<std::optional<StillQuestion>, 4> m_stillQuestions;
    std::uint32_t m_stillNext = 0;
    // The one the frame being recorded asks.
    std::optional<std::uint32_t> m_stillAsked;
    VkQueryPool m_stillQueries = VK_NULL_HANDLE;
    VkRenderPass m_stillPass = VK_NULL_HANDLE;

    VkFramebuffer m_stillTarget = VK_NULL_HANDLE;
    VkPipeline m_stillPipeline = VK_NULL_HANDLE;
    // Post-processing lets the glow be drawn; its own settings may still have it off.
    bool glowDrawn() const { return m_glow && m_postProcessing != PostProcessing::Disabled; }
    bool readsFrame() const { return m_layersReadFrame || glowDrawn(); }
    // One frame's uniforms, every draw's block in turn.
    VkDeviceSize m_frameUniformBytes = 0;
    std::uint32_t m_descriptorSets = 0;

    // Indexed by nearest filter * 2 + clamp.
    std::array<VkSampler, 4> m_samplers{};
    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    // Indexed by first * 2 + last: whether the pass clears, and whether it leaves the target as render()
    // expects or ready for a copy.
    std::array<VkRenderPass, 4> m_renderPasses{};
    // Indexed by clear.
    std::array<VkRenderPass, 2> m_canvasPasses{};
    AllocatedBuffer m_vertices;
    // 16-bit, every quad's first and then each puppet mesh's.
    AllocatedBuffer m_indices;
    // 16-bit, the two triangles of quad after quad, for as many particles as one system may have; nothing without any.
    AllocatedBuffer m_particleIndices;
    // The most one draw of particles takes, which that has room for; and whether it was said that one took more.
    std::uint32_t m_particleIndexQuads = 0;
    bool m_saidMiscount = false;
    VkDeviceSize m_uniformAlignment = 256;

    std::vector<std::unique_ptr<Framing>> m_framings;
    std::vector<View> m_kept;
    bool kept(const Framing& framing) const;
    // The framing record() drew with, while submit() runs.
    Framing* m_recording = nullptr;
    bool m_inSubmit = false;
};

} // namespace wallpaperx::we
