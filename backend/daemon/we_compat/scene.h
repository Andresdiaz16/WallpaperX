// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A Wallpaper Engine scene as a description to draw from (docs/phase4/spec_scene_json.md): its
// scene.json, and the model and material files its image layers name, read through SceneFiles.
// Nothing is resolved here: a value bound to a setting or keyframe-animated stays so, scripts are
// kept as text, and textures and shaders as the names the files give. The files are untrusted:
// every count and size is bounded, and a malformed file refuses the scene with a reason.

#include "particle_path.h"
#include "particles.h"
#include "playback.h"
#include "puppet.h"
#include "scene_files.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace wallpaperx::we {

// Far above any real scene (the bases are in PLAN.md).
inline constexpr std::size_t kMaxSceneFileBytes = 8u << 20;
// One model or material file.
inline constexpr std::size_t kMaxScenePartBytes = 1u << 20;
// Every file one scene reads, together.
inline constexpr std::size_t kMaxSceneReadBytes = 32u << 20;
inline constexpr std::size_t kMaxSceneObjects = 4096;
inline constexpr std::size_t kMaxLayerEffects = 256;
// Files one sound object lists; the most any real one lists is 2.
inline constexpr std::size_t kMaxSoundFiles = 256;
// One text layer's words as written; a setting's are bounded where they are laid out (text_picture.h).
inline constexpr std::size_t kMaxTextBytes = 64u << 10;
inline constexpr std::size_t kMaxMaterialPasses = 16;
inline constexpr std::size_t kMaxPassTextures = 16;
// Combos, and shader constants, of one pass.
inline constexpr std::size_t kMaxPassValues = 256;
// Per animation channel.
inline constexpr std::size_t kMaxKeyframes = 4096;
// An animation's fps, and its length and its keyframes' frames either side of 0: within these every
// time worked out from them is finite and exact to the frame. An animation outside them is not kept,
// and its field says so (ignoredAnimation) and keeps its written value: the animation outranked the
// binding written with it and everything written inside it, so those sources are not kept either. One on
// a field of text, which no keyframes can give, is left out and said so as well, but outranks nothing.
inline constexpr double kMinAnimationFps = 0.001;
inline constexpr double kMaxAnimationFps = 1000;
inline constexpr double kMaxAnimationFrames = 1e9;

// Whether `name` is of a length the reader takes for a file's, a setting's or a shader's name.
inline bool usableName(std::string_view name) { return !name.empty() && name.size() <= kMaxPackageNameBytes; }

using Vec2 = std::array<double, 2>;
using Vec3 = std::array<double, 3>;
// A shader constant: one to four numbers, as many as the shader's uniform takes.
using Constant = std::vector<double>;

struct Binding {
    // A project.json setting by name. It may name none the item has; the field's value then stands.
    std::string setting;
    // A combo's: the field is true exactly when the setting's value is this text, else false.
    std::optional<std::string> condition;
};

struct Keyframe {
    // A Bezier-style tangent, x and y in halves of the frames to the keyframe it reaches toward: x 1 reaches halfway, and
    // y / x is the slope, in the value's units a frame. y's scale is INFERRED: only handles with y 0 have been checked
    // against Wallpaper Engine.
    struct Handle {
        bool enabled = false;
        double x = 0;
        double y = 0;
    };
    double frame = 0;
    double value = 0;
    Handle front;
    Handle back;
};

struct Animation {
    using Mode = PlayMode;
    // One per component, c0 first. Each is in rising frame order, equal frames allowed (a falling one
    // refuses the scene). Frames may lie outside [0, length], as in a real item, within
    // kMaxAnimationFrames of 0.
    std::vector<std::vector<Keyframe>> channels;
    // kMinAnimationFps to kMaxAnimationFps.
    double fps = 0;
    // In frames, 0 to kMaxAnimationFrames.
    double length = 0;
    Mode mode = Mode::Loop;
    bool wrapLoop = false;
    bool startPaused = false;
    // The keyframes add to the field's value rather than replace it.
    bool relative = false;
    std::string name;
    // The property of the same object whose animation this one is a part of, for scripts to play as one; empty for none.
    std::string parent;
};

struct Fixed {};
// Both written on one value; which wins is the drawing's rule, not decided here.
struct BoundAndAnimated {
    Binding binding;
    Animation animation;
};
using Source = std::variant<Fixed, Binding, Animation, BoundAndAnimated>;

// A field written in another's place as its value.
struct FieldLayer {
    Source source;
    std::string script;
    // Why an animation written here was left out, a phrase to follow the field's name and a colon: "fps is
    // outside 0.001 to 1000". Unless the field is text, `source` is then Fixed, whatever binding was
    // written beside it, and so is that of every layer inside this one. Empty when none was left out.
    std::string ignoredAnimation;
    // The settings the scene gives the script's own, its "scriptproperties" object as JSON; empty for none.
    std::string scriptProperties;
};

// A value the format lets be fixed, bound to a setting, keyframe-animated or both, and in any of those
// cases recomputed by a script.
template <class T> struct Field {
    // As written: the value when fixed, what a bound one takes without its setting, an animated one's
    // value at rest. With layers `within`, the innermost one's.
    T value{};
    Source source;
    // SceneScript (JavaScript) source; empty for none. Run by we_scripts/scene_scripts.h, not here.
    std::string script;
    // The fields written as this one's value, each inside the one before; empty for a plain value.
    std::vector<FieldLayer> within;
    // As FieldLayer's, for what is written on the field itself.
    std::string ignoredAnimation;
    std::string scriptProperties;
};

enum class Alignment { Center, Left, Right, Top, Bottom, TopLeft, TopRight, BottomLeft, BottomRight };
enum class Blending { Normal, Translucent, Additive };

// Per sampler slot, g_Texture0 first: a texture name (textureFile()), or nothing for the shader's own
// default.
using TextureSlots = std::vector<std::optional<std::string>>;

// A picture the user or the system supplies for a slot: a "scenetexture" setting by name, or a system
// one such as "$mediaThumbnail".
struct SettingTexture {
    std::string setting;
};
struct SystemTexture {
    std::string name;
};
using UserTexture = std::variant<std::monostate, SettingTexture, SystemTexture>;

struct MaterialPass {
    std::string shader;
    Blending blending = Blending::Normal;
    TextureSlots textures;
    std::vector<UserTexture> userTextures;
    // Compile switches as written; the shaders test the upper-case names.
    std::map<std::string, std::int64_t> combos;
    // Shader parameters by the material name in the uniform's annotation.
    std::map<std::string, Field<Constant>> constants;
    // Heeded for particles alone. Off, it draws nothing: in a flat scene there is no depth for it to leave behind.
    bool colorWrite = true;
    // What is seen from behind is not drawn.
    bool cullsBack = false;
};

struct Material {
    std::vector<MaterialPass> passes;
};

struct Model {
    // Its key in Scene::materials.
    std::string material;
    bool autosize = false;
    bool noPadding = false;
    // The built-in helper layers' kinds (spec_assets.md 4.6).
    bool passthrough = false;
    bool fullscreen = false;
    bool projectLayer = false;
    bool solidLayer = false;
    // A composition layer: it passes on what is behind it within its own rectangle.
    bool composition() const { return passthrough && !fullscreen; }
    std::optional<Vec2> cropOffset;
    // Width and height, where the file gives them.
    std::optional<Vec2> size;
    // A .mdl mesh replacing the plain quad, its key in Scene::puppets; empty for none.
    std::string puppet;
};

// A layer's own overrides of its material's combos and textures.
struct Instance {
    std::map<std::string, std::int64_t> combos;
    TextureSlots textures;
    std::vector<UserTexture> userTextures;
};

// One effect.json file (spec_scene_json.md, "Effect JSON"), and the bounds on it.
inline constexpr std::size_t kMaxEffectPasses = 64;
inline constexpr std::size_t kMaxEffectTargets = 32;
// The most a target's side is divided by.
inline constexpr std::int64_t kMaxTargetScale = 64;

// Each holds when every combo it names has the value it gives; a list holds when any of its maps does,
// and an empty list always. Combos are as the shader sees them: upper case.
using Conditions = std::vector<std::map<std::string, std::int64_t>>;

struct EffectBind {
    // "previous" (the layer's picture as the effect found it), or a target's name.
    std::string name;
    std::uint32_t slot = 0;
    Conditions conditions;
};

struct EffectPass {
    // Draw: a material's pass drawn into `target`. Copy: `source`'s picture into `target`. Swap:
    // `source` and `target` change names for the passes after it.
    enum class Kind { Draw, Copy, Swap };
    Kind kind = Kind::Draw;
    // Its key in Scene::materials, a material of one pass.
    std::string material;
    // Empty for a Draw onto the layer's next picture.
    std::string target;
    std::string source;
    std::vector<EffectBind> binds;
    // The pass reads the scene drawn behind the layer.
    bool compose = false;
    Conditions conditions;
};

struct EffectTarget {
    std::string name;
    // Its width and height are the layer's divided by this, 1 to kMaxTargetScale.
    std::int64_t scale = 1;
    // INFERRED (fbos[].fit): then made smaller, its shape kept, until neither side is longer than this. 0: not.
    std::int64_t fit = 0;
    // Its picture is kept from one frame to the next (fbos[].unique).
    bool kept = false;
    Conditions conditions;
};

struct Effect {
    std::vector<EffectPass> passes;
    std::vector<EffectTarget> targets;
};

// What a layer's entry for an effect sets on one of its Draw passes, matched by position.
struct EffectPassValues {
    std::map<std::string, std::int64_t> combos;
    std::map<std::string, Field<Constant>> constants;
    // What `constants` leaves out, as a script finds it (shader_settings.h). Drawn with only once one has set it: until then the
    // program draws with what it has itself, which may be another value for each of several inputs of one name.
    std::map<std::string, Field<Constant>> unset;
    // Which of both the drawing counts as shares of the layer's own (shader_settings.h): a number one lacks is 1, and 0 in any other.
    std::set<std::string> shares;
    TextureSlots textures;
    std::vector<UserTexture> userTextures;
};

struct EffectInstance {
    // Its key in Scene::effects.
    std::string file;
    Field<bool> visible{true};
    std::vector<EffectPassValues> passes;
    // Why the entry itself is not read, a sentence; empty when it is. Such an effect is not drawn.
    std::string error;
    // What scripts find it by; empty for none.
    std::string name;
};

// One of a layer's puppet animations playing, in the order they apply: each moves the bones from where those before left
// them towards its own pose by `blend`, but one `additive` after the first shown by its own movement since its first frame
// times `blend`.
struct AnimationLayer {
    std::string name;
    Field<bool> visible{true};
    // PuppetAnimation::id; nothing where the entry gives none, which plays nothing.
    std::optional<std::uint32_t> animation;
    Field<double> rate{1.0};
    Field<double> blend{1.0};
    bool additive = false;
};

struct ImageObject {
    // Its key in Scene::models.
    std::string model;
    // Nothing: sized by its model or its picture.
    std::optional<Field<Vec2>> size;
    Field<double> alpha{1.0};
    Field<Vec3> color{{1.0, 1.0, 1.0}};
    Field<double> brightness{1.0};
    // colorBlendMode: the shaders' BLENDMODE.
    std::int64_t blendMode = 0;
    // Of a composition layer: it starts with a copy of what is behind it, or clear, so that it shows only the layers attached to it.
    bool copyBackground = true;
    Alignment alignment = Alignment::Center;
    bool perspective = false;
    std::optional<Instance> instance;
    // In the order they apply.
    std::vector<EffectInstance> effects;
    // An entry that does not read is left at its defaults, so the others keep their places.
    std::vector<AnimationLayer> animationLayers;
};

struct ParticleObject {
    // Its key in Scene::particles.
    std::string file;
    // Its "instanceoverride" members that hold numbers, by name (kParticleOverrides, and what is not drawn). For its children too.
    std::map<std::string, Field<Constant>> overrides;
    // The documented ones its scripts may set and the file leaves out, as they read until then. The reader leaves it empty; the
    // renderer fills it in for what scripts reach.
    std::map<std::string, Field<Constant>> unset;
    // Members of its "instanceoverride" that hold something else, which are drawn as if they were not there.
    std::vector<std::string> unread;
    // The layer it takes each kind of ParticleLoan from, by its id: of those its "dependencies" name, the one of lowest "index".
    std::array<std::optional<std::int64_t>, kParticleLoans> connected{};
    // What of its "dependencies" is not understood, a phrase each: of that kind, or where it is connected to none, what may be of any.
    std::array<std::vector<std::string>, kParticleLoans> connectedUnread;
};
// The keys of a text's outline, blur and drop shadow, in scene.json and to scripts. INFERRED, every one: no file seen has any,
// and no documentation names them. They follow those that are known (limitwidth and maxwidth, opaquebackground and
// backgroundcolor). To be put right here and nowhere else.
namespace text_keys {
inline constexpr const char* kOutline = "outline";
inline constexpr const char* kOutlineWidth = "outlinewidth";
inline constexpr const char* kOutlineColor = "outlinecolor";
inline constexpr const char* kBlur = "blur";
inline constexpr const char* kBlurRadius = "blurradius";
inline constexpr const char* kShadow = "dropshadow";
inline constexpr const char* kShadowRadius = "dropshadowradius";
inline constexpr const char* kShadowColor = "dropshadowcolor";
inline constexpr const char* kShadowOffset = "dropshadowoffset";
inline constexpr const char* kShadowOpacity = "dropshadowopacity";
// Whether a member of a text layer is about one of the three, by whatever name.
bool speaksOfStyling(std::string_view key);
}

// A text layer. Its stored box (`size`) is the editor's own measure of the words, so it is not kept.
struct TextObject {
    enum class Edge { Start, Center, End };

    // Why the entry is not read, "object 12: alpha is not a number"; empty when it is. Such a layer is
    // not drawn, and costs the scene nothing else.
    std::string error;
    // A file in the package or the assets, or "systemfont_<name>": the system's font of that name. Empty
    // when the layer names none. A setting's is not checked (usableName()).
    Field<std::string> font;
    // With a script the value is only a placeholder, not to be shown before the script has run: writtenByScript().
    Field<std::string> words;
    // Of 300 to the inch, one pixel a canvas unit (INFERRED: the boxes the editor stores).
    Field<double> pointSize{32.0};
    // Left, center, right; top, center, bottom: which edge of the text lies on its origin, as
    // horizontalEdge() and verticalEdge() read them. A setting's may be any text.
    Field<std::string> horizontal{"center"};
    Field<std::string> vertical{"center"};
    // The side, corner or middle of the screen it keeps its distance to, as screenSide() reads it. May be any text, as none.
    Field<std::string> anchor{"none"};
    // Canvas units kept clear around the words on every side, for effects to spread into; it does not
    // move them. From 0 up as written; an animation may give less, which reads as 0.
    Field<Vec2> padding;
    // Rows wrap at maxWidth when limitWidth, and those past maxRows are left out when limitRows, the
    // last kept one ending in an ellipsis when that is on.
    Field<bool> limitWidth;
    Field<bool> limitRows;
    Field<bool> ellipsis;
    Field<double> maxWidth{500.0};
    Field<double> maxRows{1.0};
    // A filled box behind the words, padding included.
    Field<bool> opaqueBackground;
    Field<Vec3> backgroundColor;
    Field<double> backgroundBrightness{1.0};
    // Canvas units between letters and between rows, on top of what the font has.
    Field<Vec2> spacing;
    // An outline around the letters, their edges softened, and a shadow under both; lengths in canvas units. INFERRED: each
    // is off unless switched on, and what the values are where the layer gives none.
    Field<bool> outline;
    Field<double> outlineWidth{1.0};
    Field<Vec3> outlineColor;
    Field<bool> blur;
    Field<double> blurRadius{1.0};
    Field<bool> shadow;
    Field<double> shadowRadius{1.0};
    Field<Vec3> shadowColor;
    Field<Vec2> shadowOffset{{1.0, 1.0}};
    Field<double> shadowOpacity{1.0};
    // What it shares with an image layer: opacity, brightness, colour, blend mode and effects; the rest
    // is not read.
    ImageObject look;

    bool writtenByScript() const;
    // By one that takes them from the music playing on the computer.
    bool writtenFromMedia() const;
    // Nothing for any other word.
    static std::optional<Edge> horizontalEdge(std::string_view word);
    static std::optional<Edge> verticalEdge(std::string_view word);
    static std::optional<Alignment> screenSide(std::string_view word);

    // Calls each(key, field) for every field text_keys names, the switch of each group before what it switches.
    template <class Text, class Each> static void eachStyling(Text& text, Each&& each)
    {
        each(text_keys::kOutline, text.outline);
        each(text_keys::kOutlineWidth, text.outlineWidth);
        each(text_keys::kOutlineColor, text.outlineColor);
        each(text_keys::kBlur, text.blur);
        each(text_keys::kBlurRadius, text.blurRadius);
        each(text_keys::kShadow, text.shadow);
        each(text_keys::kShadowRadius, text.shadowRadius);
        each(text_keys::kShadowColor, text.shadowColor);
        each(text_keys::kShadowOffset, text.shadowOffset);
        each(text_keys::kShadowOpacity, text.shadowOpacity);
    }
};
// How far what keeps to a side of the screen is moved from where the scene has it, on a screen that cuts parts of the scene off: as far as
// that side of what is seen lies from the scene's own. In its units, y up: `across` by the left side, the middle and the right one, `up` by the
// bottom, the middle and the top.
struct ScreenSides {
    std::array<double, 3> across{};
    std::array<double, 3> up{};

    Vec2 moves(Alignment side) const;
    bool operator==(const ScreenSides&) const = default;
};
// A line that particles go along or start from (ParticleObject::connected); it draws nothing itself.
struct PathObject {
    // kMaxPathPoints at most.
    std::vector<PathPoint> points;
    bool closed = false;
    // What of it is not followed, a phrase each: "a path's changing position".
    std::vector<std::string> leftOut;
};
// A layer that is heard, not seen (we_render/scene_sounds.h).
struct SoundObject {
    // Each time it plays, one of them at random.
    std::vector<std::string> files;
    // "loop", "random" or "single", as soundMode() reads it.
    Field<std::string> mode{"loop"};
    // 0 to 1. INFERRED: the samples are multiplied by it, and more is 1, though one item writes 2.
    Field<double> volume{1.0};
    // Of "random": how long it is silent after each time, in seconds.
    Field<double> minTime;
    Field<double> maxTime;
    // Waits for a script to start it.
    bool startSilent = false;
};
enum class SoundMode { Loop, Random, Single };
// Loop for any other word.
SoundMode soundMode(std::string_view word);
// The kinds below are recognised and kept, with the file each names, but not drawn.
// A 3D model object; none of the user's scenes has one.
struct MeshObject {
    std::string file;
};
// No content of its own: a parent for the transforms of others.
struct GroupObject {};
// No content key, but a member no group carries, so of a kind this reader does not know. Its
// transform is still read, as it may be a parent.
struct UnknownObject {
    // The first such member's name, sanitised for a log (sanitizeForLog, unquoted, 256 bytes).
    std::string member;
};

// As scene.json names it: "center", "topleft".
std::string_view alignmentName(Alignment alignment);
// Which it names of three places, across and up: 0 the left or the bottom, 1 the middle, 2 the right or the top.
std::array<std::size_t, 2> placeNamed(Alignment alignment);
// The left and bottom edge of what is `size` large and has the point it names on its origin.
Vec2 cornerOf(Alignment alignment, const Vec2& size);

struct SceneObject {
    std::int64_t id = 0;
    std::string name;
    // Another object's id, whose transform this one's composes with; never a cycle.
    std::optional<std::int64_t> parent;
    // Canvas units, x right and y up from the bottom left.
    Field<Vec3> origin;
    Field<Vec3> scale{{1.0, 1.0, 1.0}};
    // Radians about x, y and z.
    Field<Vec3> angles;
    Field<bool> visible{true};
    Field<Vec2> parallaxDepth{{1.0, 1.0}};
    // Its scripts are told of the pointer over it ("Enable click events"). Taken as on where not written plainly.
    bool solid = true;
    // The point of its parent's puppet it is pinned to (PuppetAttachment::name), which its transform then composes with
    // after the parent's; empty for none. One its parent's puppet does not have is as none, and notDrawn() lists it.
    std::string attachment;
    // It has a path too, which is not followed.
    bool pathLeftOut = false;
    std::variant<ImageObject, ParticleObject, TextObject, SoundObject, MeshObject, GroupObject, UnknownObject, PathObject> content;
};

// "image", "particle", "text", "sound", "model", "group", "unknown" or "path".
std::string_view kindName(const SceneObject& object);
// What the object is drawn with as a layer: an image layer itself, or the look of a text layer that is
// read; null for any other.
const ImageObject* lookOf(const SceneObject& object);

// The install's built-in materials the scene-wide glow is drawn with, one pass each, in drawing order
// (spec_assets.md 4.5).
inline constexpr std::array<std::string_view, 4> kGlowMaterials = {
    "materials/util/downsample_quarter_bloom.json", "materials/util/downsample_eighth_blur_v.json",
    "materials/util/blur_h_bloom.json", "materials/util/combine_ldr.json"};

struct Scene {
    struct Canvas {
        std::int64_t width = 0;
        std::int64_t height = 0;
    };
    struct Camera {
        Vec3 center{};
        Vec3 eye{0.0, 0.0, 1.0};
        Vec3 up{0.0, 1.0, 0.0};
    };

    // general.camerashake, which nothing draws yet.
    Field<bool> cameraShake = {false, {}};
    // general.cameraparallax and its amount, delay in seconds and mouse influence: layers shifted by their parallaxDepth as
    // the pointer moves. One unreadable keeps the value it has here.
    struct Parallax {
        Field<bool> on;
        Field<double> amount{0.5};
        Field<double> delay{0.1};
        Field<double> mouseInfluence{0.5};
    };

    // Nothing for a scene sized by its picture (orthogonalprojection {auto: true}).
    std::optional<Canvas> canvas;
    Camera camera;
    // general.gravitydirection and gravitystrength, windenabled, winddirection and windstrength: what a puppet's ropes hang in. One
    // unreadable keeps the value it has here, as do all of a scene without a rope.
    struct Physics {
        Field<Vec3> gravityDirection{Vec3{0, -1, 0}, {}};
        Field<double> gravityStrength{1};
        Field<bool> windOn;
        Field<Vec3> windDirection{Vec3{0.707, 0.707, 0}, {}};
        Field<double> windStrength{1};
    };
    Physics physics;
    // general.perspectiveoverridefov: how much the camera takes in from top to bottom, in degrees, for what a flat scene
    // shows with a depth; its written value is 1 to 170. INFERRED: such a camera stands where the scene's own plane fills its canvas.
    Field<double> perspectiveFov{95.0};
    Parallax parallax;
    Field<Vec3> clearColor;
    bool clearEnabled = true;
    // general.bloom and general.hdr. A renderer draws the glow bloom turns on; of HDR only the glow's
    // threshold is drawn. An unreadable bloom is off, an unreadable hdr on.
    Field<bool> bloom;
    Field<bool> hdr;
    // general.bloomstrength, bloomthreshold and bloomtint as written, keyed by those names, which are
    // also the material names the built-in glow shader gives its parameters. One unreadable is left out,
    // so the shader's default stands.
    std::map<std::string, Field<Constant>> bloomValues;
    // general.bloomhdrthreshold and bloomhdrfeather, which an HDR scene's glow starts from in place of
    // bloomthreshold (hdrGlowThreshold()). Nothing for one not written or unreadable, and for both when
    // hdr itself is unreadable: a guess lists HDR, it does not change the glow.
    std::optional<Field<double>> bloomHdrThreshold;
    std::optional<Field<double>> bloomHdrFeather;
    // The pass of each of kGlowMaterials, in that order; or why one could not be read, or why bloom
    // itself could not be, a sentence. Empty when bloom is written plainly off, which no setting can
    // turn on.
    std::expected<std::vector<MaterialPass>, std::string> glowPasses;
    // Back to front.
    std::vector<SceneObject> objects;
    // By file name: every model an image layer names, and every material a model, a read effect or a particle system shown() names.
    std::map<std::string, Model> models;
    std::map<std::string, Material> materials;
    // Every effect file an image layer, or a text layer that is read, names: read, or why not, a sentence.
    // One not read is not drawn, and costs the scene nothing else.
    std::map<std::string, std::expected<Effect, std::string>> effects;
    // Every particle system a layer, or another as its child, names: read, or why not, a sentence. One not read is not
    // drawn, and costs the scene nothing else; one whose material is not is `hidden`. placedParticles() lays out a layer's.
    ParticleSystems particles;
    // Every puppet a model that draws its own picture names: read, or why not, a sentence. puppetOf() says what is drawn.
    std::map<std::string, std::expected<std::shared_ptr<const Puppet>, std::string>> puppets;
    // What its files ask for and is not done, besides what notDrawn() lists.
    UnmetList unmet;
};

// What a layer of `model` is drawn on: its rectangle (null), its puppet's mesh, or nothing at all, and why, a sentence naming
// the file. Its picture alone would show the loose parts the puppet puts together, so where the puppet cannot be drawn,
// neither is the layer. The scene still plays.
std::expected<std::shared_ptr<const Puppet>, std::string> puppetOf(const Scene& scene, const Model& model);

// Why `object` is not drawn for a puppet that cannot be: its own layer's (puppetOf()'s sentence), or that of a layer it, or
// one it hangs from, is pinned to by an attachment, as it would be drawn out of place ("models/a.mdl (attachment eyes)").
// Nothing otherwise. notDrawn() lists it; the renderer does not draw it. `byId` holds every object of the scene's.
using ObjectsById = std::unordered_map<std::int64_t, const SceneObject*>;
ObjectsById objectsById(const Scene& scene);
std::optional<std::string> hiddenByPuppet(const Scene& scene, const SceneObject& object, const ObjectsById& byId);
// By ParticleLoan, what of a system goes by it.
inline constexpr std::array<std::string_view, kParticleLoans> kLoanNames{"its path", "layerimage emitter", "collisionmodel"};
// The layer whose path, picture or puppet the particles of `layer` go by; null where none is connected, and so nothing comes of what goes by it, as in
// Wallpaper Engine; or why it lends none, a phrase: one connected cannot, or it is not understood whether one is.
std::expected<const SceneObject*, std::string> lenderOf(const Scene& scene, const ParticleObject& layer, ParticleLoan loan, const ObjectsById& byId);
// The same for one object alone, which builds the lookup.
std::optional<std::string> hiddenByPuppet(const Scene& scene, const SceneObject& object);

// The bloomthreshold that makes the built-in glow's first pass take from a pixel of full brightness, the
// most a frame holds, what the install's HDR pass takes from it. From any darker pixel it then takes no
// more than that pass does, whatever the two values are. That pass (hdr_downsample) takes the share c / b
// of a pixel of brightness b, c the brightness past the threshold t, or, within the feather f of it either
// way, (b - t + f)^2 / 4f, whichever is more; this one the share b - bloomthreshold. INFERRED: the feather
// is that pass's knee, in brightness.
double hdrGlowThreshold(double threshold, double feather);

// `sceneFile` is project.json's "file"; it must be in the package. Errors are sentences naming the
// file at fault.
std::expected<Scene, std::string> readScene(const SceneFiles& files, std::string_view sceneFile);

// What the description holds that stage 2 does not draw, derived from it.
struct NotDrawn {
    // Layer: an image layer the drawing refused, and Effect: an effect it does not draw, which
    // notDrawn() never lists; only a renderer does.
    // Bloom, Hdr: the scene's own, listed unless written plainly off, as a setting may turn them on; a
    // renderer that draws the glow takes Bloom out and makes Hdr HdrGlow, the glow drawn without HDR.
    // Animation: one left out (ignoredAnimation), once a field.
    // What a material's constants miss is listed whole for the first that draws with it; for every other layer, and each of its
    // effects, by as few entries as partlySupported() says the same of. So are particle systems past many.
    // Script: a script that is not run, on a field scripts have no name for, or what one asked for that is not there
    // yet. ScriptsStopped: what was stopped, past a limit or with its process, or all of them (an empty
    // `what`); one its own errors end is not listed. Only a renderer lists either of the last two.
    // Media, SoundReactive: what shows the music playing on the computer, and what moves with its sound, where either is not
    // drawn: in a script that is not run, of an object not drawn, or in an effect that is not read.
    // Text: a text layer that cannot be read, or that a renderer has no font for. Font: text drawn, but
    // in another font than its own; only a renderer lists it.
    // Particles: a particle system not drawn, a layer's or a child of one. ParticleMotion: one drawn without some of what moves it,
    // or with something its file or its layer writes passed over.
    // Those after Font notDrawn() never lists: a renderer tells of them, from what its files, shaders and scripts ask for in
    // vain (unmet_said.h), of its sounds (scene_sounds.h) Sound for a file that cannot be played and SoundsMany for those past what
    // plays at once, or Video for a video that cannot be played, or no further, and VideoStill for one too many to play, VideoMemory for one there is no graphics memory to play beside the others. Tilted: a layer to be seen with a depth.
    // Rearranged, Moved: what scripts do to layers. EffectsReach: an effect that changes what lies behind its layer too.
    using Kind = NotDrawnKind;
    Kind kind = Kind::Particles;
    // The object's id; nothing for the scene's own settings.
    std::optional<std::int64_t> object;
    // The file; for a particle system not drawn its file, a colon and the reason, and for one drawn without some of its motion what
    // that is, "particles/a.json (turbulence, a sprite's flags 1)", or what its layer writes, "particles/a.json (the layer's controlpoint1)"; for a puppet drawn but for some of it, what that is, "models/a.mdl (morph shapes, animation 7)", and the
    // same of its parent's for a layer pinned to a point that puppet does not have, "models/a.mdl (attachment eyes)"; for an
    // object not drawn for a puppet, hiddenByPuppet(), its only Puppet entry; for a script the field it drives; for an
    // unknown kind its UnknownObject::member; for a refused layer the reason, a sentence; for an effect not drawn its file,
    // a colon and the reason;
    // for bloom, HDR, either kind, and the depth of particles, the member of general; for an animation
    // the field and the outermost ignoredAnimation, "alpha: fps is outside 0.001 to 1000". For media, the
    // field of a script that is not run, or a system texture that is no album picture. For sound-reactive content, a
    // script's field, or "AUDIOPROCESSING" for the shader switch of an effect not read. For text not drawn
    // its font, or the reason; for a font "Cambria in Caladea", printable and short.
    std::string what;
    // Of what only one of a layer's effects misses, which matters only while that is on: its place in ImageObject::effects.
    std::optional<std::size_t> effect = std::nullopt;
    // What of its layer it is about, as others may show that of a layer that is hidden itself. Own: how it is drawn, which only
    // it shows. Look: the picture or the words, which particles take. Place: where it stands, as what hangs from it goes by.
    // Bones: its puppet's, which what is pinned to them goes by too.
    enum class About { Own, Look, Place, Bones };
    About about = About::Own;
    // Of a script: one that is told of the music playing, for which Media is listed too.
    bool music = false;
    // The file of the material, for what a constant written there misses, which is the same for every layer that draws with it.
    std::string material = {};
};
std::vector<NotDrawn> notDrawn(const Scene& scene);
// The last step of whoever makes such a list, as names of a file's are put into it raw: every `what` is one line of valid UTF-8 from then on.
void makePrintable(std::vector<NotDrawn>& items);
// Whether `test` holds for the script of the field, or of one written inside it.
template <class T, class Test> bool anyScript(const Field<T>& field, const Test& test)
{
    return test(field.script) || std::ranges::any_of(field.within, [&](const FieldLayer& layer) { return test(layer.script); });
}
template <class T> bool hasScript(const Field<T>& field)
{
    return anyScript(field, [](std::string_view script) { return !script.empty(); });
}
// Whether a script has one of the functions that are told of the music playing.
bool callsMedia(std::string_view script);
// Whether a script asks for the sound's levels.
bool callsSound(std::string_view script);
// Which of the two album pictures a system texture is: 0 the song's that plays, 1 the one before it; nothing for any other.
std::optional<std::size_t> albumPictureOf(const UserTexture& texture);
std::string_view kindName(NotDrawn::Kind kind);
// For a person, in words a user of the scene recognises and without counts: "partly supported, not
// drawn yet: glow and some effects, the music player and other scripted parts, sound-reactive parts,
// text, some particles; some animations are left out; some of its scripts stopped working; some text is shown in
// another font (Cambria in Caladea)", in a fixed order, each part left out when it has nothing; empty
// when the list is. Effects and particles are drawn, so those listed are only "some". Bloom, with HDR
// or not, is "glow"; HdrGlow "HDR glow", the glow drawn but not as an HDR scene draws it; Hdr alone,
// with no glow, "HDR lighting". No name a file or a script uses is among the words.
std::string partlySupported(const std::vector<NotDrawn>& items);

} // namespace wallpaperx::we
