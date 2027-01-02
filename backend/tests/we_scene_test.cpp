// SPDX-License-Identifier: GPL-3.0-or-later

// The Wallpaper Engine file lookup (SceneFiles) and scene reader (readScene) in
// backend/daemon/we_compat/, on synthetic packages and assets folders built here, and on the real
// items under WALLPAPERX_TEST_STEAMAPPS when it names a folder.

#include "daemon/we_compat/scene.h"
#include "tests/known_real_items.h"
#include "tests/puppet_file.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "json_document.h"
#include "wallpaper_manifest.h"

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
using namespace wallpaperx::we;
using wallpaperx::UniqueFd;
using wallpaperx::testing::check;
using wallpaperx::testing::guardedPhase;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::KnownFailures;
using wallpaperx::testing::phaseSelected;
using wallpaperx::testing::Refused;
using Json = nlohmann::ordered_json;

namespace {

bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

// Empty when no folder could be made; main() reports that as a harness fault before any phase runs.
fs::path scratchDir()
{
    static const fs::path dir = [] {
        std::error_code ec;
        const fs::path tmp = fs::temp_directory_path(ec);
        if (ec) return fs::path();
        std::string pattern = (tmp / "we_scene.XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) return fs::path();
        return fs::path(pattern);
    }();
    return dir;
}

bool writeFile(const fs::path& path, const std::string& bytes)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
    out.close();
    if (!out || fs::file_size(path, ec) != bytes.size() || ec) {
        harnessFailure("could not write the fixture " + path.string());
        return false;
    }
    return true;
}

// A fixture literal that is not JSON is the test's fault: thrown past guardedPhase's
// std::exception handler (it is not one) so it cannot be graded as the reader's.
struct FixtureFault {};

Json fixture(const std::string& text)
{
    Json parsed = Json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
        harnessFailure("a fixture literal is not valid JSON: " + text.substr(0, 60));
        throw FixtureFault{};
    }
    return parsed;
}

void u32(std::string& out, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) out += char((v >> (8 * i)) & 0xff);
}

using Files = std::vector<std::pair<std::string, std::string>>;

std::string packageBytes(const Files& files)
{
    std::string out;
    u32(out, 8);
    out += "PKGV0018";
    u32(out, std::uint32_t(files.size()));
    std::uint32_t offset = 0;
    for (const auto& [name, bytes] : files) {
        u32(out, std::uint32_t(name.size()));
        out += name;
        u32(out, offset);
        u32(out, std::uint32_t(bytes.size()));
        offset += std::uint32_t(bytes.size());
    }
    for (const auto& [name, bytes] : files) out += bytes;
    return out;
}

// The folder sceneFiles() last built its fixture in.
fs::path g_caseRoot;

// A fixture folder of its own per call: a package of `inPackage` and an assets folder of `inAssets`.
// Nothing when any part could not be built, reported as a harness fault.
std::optional<SceneFiles> sceneFiles(const Files& inPackage, const Files& inAssets, bool withAssets = true)
{
    static int made = 0;
    const fs::path root = scratchDir() / ("case" + std::to_string(made++));
    g_caseRoot = root;
    bool written = writeFile(root / "scene.pkg", packageBytes(inPackage));
    for (const auto& [name, bytes] : inAssets) written = writeFile(root / "assets" / name, bytes) && written;
    std::error_code ec;
    fs::create_directories(root / "assets", ec);
    if (!written || ec) return std::nullopt;
    auto package = Package::open(UniqueFd(::open((root / "scene.pkg").c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)));
    if (!package) {
        harnessFailure("the fixture package did not open: " + package.error());
        return std::nullopt;
    }
    UniqueFd assets(withAssets ? ::open((root / "assets").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1);
    if (withAssets && !assets) {
        harnessFailure("the fixture assets folder did not open");
        return std::nullopt;
    }
    return SceneFiles(std::move(*package), std::move(assets));
}

// The parts every synthetic scene shares: a model and material in the package.
Json baseScene()
{
    return fixture(R"({
        "camera": {"center": "960 540 0", "eye": "960 540 1", "up": "0 1 0"},
        "general": {"clearcolor": "0.1 0.2 0.3", "clearenabled": null,
                    "orthogonalprojection": {"width": 1920, "height": 1080}},
        "objects": [
            {"id": 1, "name": "Background", "image": "models/bg.json", "origin": "960 540 0",
             "size": "1920 1080", "colorBlendMode": 7, "alignment": "topleft", "copybackground": true,
             "effects": [{"file": "effects/shake/effect.json"}]}
        ]
    })");
}

const Files kParts = {
    {"models/bg.json", R"({"material": "materials/bg.json", "autosize": true, "cropoffset": "4 8"})"},
    {"materials/bg.json",
     R"({"passes": [{"shader": "genericimage2", "blending": "translucent", "textures": ["bg", null, "util/noise"],
                     "usertextures": [null, "mytex", {"name": "$mediaThumbnail"}],
                     "combos": {"VERSION": 2}, "constantshadervalues": {"Alpha": 0.5, "tint": "1 0.5 0.25"}}]})"},
};

std::expected<Scene, std::string> readText(const std::string& sceneText, Files extra = {}, const Files& assets = {})
{
    Files files = kParts;
    files.emplace_back("scene.json", sceneText);
    for (auto& file : extra) files.push_back(std::move(file));
    auto lookup = sceneFiles(files, assets);
    if (!lookup) return std::unexpected("(fixture not built)");
    return readScene(*lookup, "scene.json");
}

std::expected<Scene, std::string> readFrom(const Json& scene, Files extra = {}, const Files& assets = {})
{
    return readText(scene.dump(), std::move(extra), assets);
}

// A refusal for the named reason, the reason printed when it is not.
void refusedFor(const std::expected<Scene, std::string>& read, std::string_view reason, const std::string& what)
{
    const bool refused = !read && contains(read.error(), reason) && read.error().ends_with('.');
    check(refused, what.c_str());
    if (!refused) std::fprintf(stderr, "  %s: %s\n", what.c_str(), read ? "described" : read.error().c_str());
}

std::string listed(const Scene& scene)
{
    std::string out;
    for (const NotDrawn& item : notDrawn(scene)) out += std::string(kindName(item.kind)) + ":" + item.what + ";";
    return out;
}

// ---- phases ---------------------------------------------------------------------------------------

// GOAL: a name is found in the package first and in the assets folder otherwise, at the same relative
//       path; one in neither is Missing, never Refused; a name that is not a plain relative path, a
//       link out of the assets folder (absolute or relative), a folder, a FIFO and an over-limit file
//       are Refused; a link staying inside is followed; without an assets folder only the package counts.
// WHY-THIS-SHAPE: the same name is put in both places with different bytes, so a lookup reading the
//       assets first returns the wrong bytes rather than an indistinguishable success.
// CONTROL: control_batch.sh, we_scene --phase lookup (T40a, each restored green).
//       backend/daemon/we_compat/scene_files.cpp find(): the package looked in only without assets -> "FAIL:
//       a name in both places is read from the package"; its Outside case returning missing() -> "FAIL: a
//       link out of the assets folder is refused: materials/out.tex"; missing() of kind Refused -> "FAIL: a
//       name in neither place is Missing"; shared/wallpaper_manifest.cpp openRegularBeneath() refusing a
//       folder only, not all that is no regular file -> "FAIL: a FIFO in the assets is refused".
void lookup()
{
    const auto files = sceneFiles({{"materials/both.tex", "package"}, {"scene.json", "{}"}},
                                  {{"materials/both.tex", "assets"}, {"materials/util/white.tex", "white"}});
    if (!files) return;
    const auto both = files->read("materials/both.tex", 64);
    check(both && both->origin == SceneFiles::Origin::Package && both->bytes == "package",
          "a name in both places is read from the package");
    const auto builtIn = files->read("materials/util/white.tex", 64);
    check(builtIn && builtIn->origin == SceneFiles::Origin::Assets && builtIn->bytes == "white",
          "a name only in the assets is read from there");
    const auto where = files->locate("materials/util/white.tex");
    check(where && *where == SceneFiles::Origin::Assets, "locate() finds an assets file without reading it");
    const auto none = files->read("materials/none.tex", 64);
    check(!none && none.error().kind == SceneFiles::Failure::Kind::Missing && contains(none.error().reason, "neither"),
          "a name in neither place is Missing");
    for (const char* bad : {"../escape.tex", "/etc/passwd", "materials//x.tex", "materials/./x.tex", "a\\b", ""}) {
        const auto read = files->read(bad, 64);
        check(!read && read.error().kind == SceneFiles::Failure::Kind::Refused && contains(read.error().reason, "plain"),
              (std::string("a name that is not a plain relative path is refused: ") + bad).c_str());
    }
    const auto large = files->read("materials/util/white.tex", 2);
    check(!large && large.error().kind == SceneFiles::Failure::Kind::Refused && contains(large.error().reason, "larger than"),
          "an assets file over the limit is refused");
    const auto largePackaged = files->read("materials/both.tex", 2);
    check(!largePackaged && largePackaged.error().kind == SceneFiles::Failure::Kind::Refused,
          "a packaged file over the limit is refused");

    // Links: one leaving the assets folder is refused, one staying inside is followed.
    const fs::path assets = g_caseRoot / "assets";
    if (!writeFile(g_caseRoot / "outside.tex", "secret")) return;
    std::error_code ec;
    fs::create_directory_symlink("materials", assets / "linked", ec);
    if (!ec) fs::create_symlink(g_caseRoot / "outside.tex", assets / "materials" / "out.tex", ec);
    if (!ec) fs::create_symlink("../../outside.tex", assets / "materials" / "relout.tex", ec);
    if (!ec && ::mkfifo((assets / "materials" / "fifo.tex").c_str(), 0600) != 0) ec.assign(errno, std::generic_category());
    if (ec) {
        harnessFailure("the link and FIFO fixtures could not be made: " + ec.message());
        return;
    }
    for (const char* escaping : {"materials/out.tex", "materials/relout.tex"}) {
        const auto read = files->read(escaping, 64);
        check(!read && read.error().kind == SceneFiles::Failure::Kind::Refused && contains(read.error().reason, "outside"),
              (std::string("a link out of the assets folder is refused: ") + escaping).c_str());
    }
    const auto inside = files->read("linked/util/white.tex", 64);
    check(inside && inside->bytes == "white", "a link that stays inside the assets folder is followed");
    const auto folder = files->read("materials", 64);
    check(!folder && folder.error().kind == SceneFiles::Failure::Kind::Refused, "a folder is refused");
    const auto fifo = files->read("materials/fifo.tex", 64);
    check(!fifo && fifo.error().kind == SceneFiles::Failure::Kind::Refused && contains(fifo.error().reason, "regular"),
          "a FIFO in the assets is refused");

    const auto packageOnly = sceneFiles({{"scene.json", "{}"}}, {{"materials/util/white.tex", "white"}}, false);
    if (!packageOnly) return;
    const auto unseen = packageOnly->read("materials/util/white.tex", 64);
    check(!packageOnly->hasAssets() && !unseen && unseen.error().kind == SceneFiles::Failure::Kind::Missing,
          "without an assets folder only the package is looked in");
}

// GOAL: names map to files as spec_assets.md 3.1 says, and the player's own targets map to none.
// CONTROL: backend/daemon/we_compat/scene_files.cpp textureFile's ".tex" made ".png" (texture_suffix)
//       -> "FAIL: a texture name maps under materials/ with .tex". Restored.
void naming()
{
    check(textureFile("util/white") == "materials/util/white.tex", "a texture name maps under materials/ with .tex");
    check(!textureFile("_rt_FullFrameBuffer") && !textureFile("_alias_lightCookie"),
          "render targets and aliases map to no file");
    check(shaderFile("genericimage2", ShaderStage::Vertex) == "shaders/genericimage2.vert" &&
              shaderFile("effects/x", ShaderStage::Fragment) == "shaders/effects/x.frag" &&
              shaderFile("genericparticle", ShaderStage::Geometry) == "shaders/genericparticle.geom",
          "a shader name maps to its stages under shaders/");
    check(includeFile("common.h") == "shaders/common.h", "an include maps directly under shaders/");
}

// GOAL: a text layer's fields are read; one that does not read costs only itself, listed with why; one
//       whose words a script writes, outright or inside its binding, is drawn, so only what its scripts listen
//       to and its ignored animations are listed. A member only
//       an image layer has cannot cost a text layer; every field, font and alignment too, keeps the setting
//       it is bound to; an animation on text is listed and takes no setting away, beside it or inside it;
//       one on a padding written as one number is for both sides; the effects of a text a script writes are
//       read, so that what they need is listed.
// WHY-THIS-SHAPE: what is listed is compared whole, with its order: an entry too many or under the wrong
//       layer is as wrong as one missing.
// CONTROL: control_batch.sh, we_scene --phase textFields, backend/daemon/we_compat/scene.cpp (T40a, each
//       restored green), the FAIL line its check's own text. A text that does not read refusing the scene ->
//       "a text layer that does not read costs the scene nothing else". readLayer(): a text's binding
//       dropped -> "... keep the settings they are bound to"; dropped only beside an ignored animation ->
//       "words bound to a setting stay bound ..."; readField()'s `animates &&` removed -> "a setting written
//       inside an animation on text ...". textFields(): the spread not done in field.within -> "... written
//       as one number ..."; done whatever was written -> "... written as two numbers ..."; a font required ->
//       "a text layer naming no font reads"; verticalalign, maxrows and limituseellipsis looked for under
//       other names -> "... words, font, size, alignment and padding", "... limits and background are read",
//       "... switches are read inside what wraps them"; limitWidth's source made Fixed -> "... limits,
//       background and padding follow ..."; imageFields() asked of it too -> "a text layer's look ...".
//       notDrawn() without the words' ignored animation, and lookOf() giving no look for a text a script writes ->
//       each "text not drawn is listed with why" (both T55a, 2026-12-16).
void textFields()
{
    using wallpaperx::we::TextObject;
    Json scene = baseScene();
    scene["objects"].push_back(fixture(R"({"id": 901, "text": {"user": "name", "value": "hi"}, "font": "fonts/a.ttf", "pointsize": 12.5,
        "horizontalalign": "right", "verticalalign": "top", "padding": "3 4", "limitwidth": true, "maxwidth": 250, "limitrows": true,
        "maxrows": 2, "limituseellipsis": true, "opaquebackground": true, "backgroundcolor": "0 0.5 1", "backgroundbrightness": 0.5,
        "alpha": 0.25, "color": "1 0 0", "colorBlendMode": 31, "size": "auto", "alignment": "sideways", "instance": 3,
        "copybackground": "no", "perspective": 2})"));
    scene["objects"].push_back(fixture(R"({"id": 902, "text": "x", "font": "fonts/a.ttf", "padding": "wide"})"));
    scene["objects"].push_back(fixture(R"({"id": 903, "text": {"script": "'use strict';", "value": "<Clock>"}, "font": "fonts/a.ttf"})"));
    scene["objects"].push_back(fixture(R"({"id": 904, "text": {"user": "name", "value": {"script": "mediaPropertiesChanged", "value": "ARTIST"}}, "font": "fonts/a.ttf"})"));
    const std::string played = R"({"c0": [{"frame": 0, "value": 1}], "options": {"fps": 30, "length": 60, "mode": "loop"}})";
    const std::string tooFast = R"({"c0": [{"frame": 0, "value": 1}], "options": {"fps": 1e6, "length": 60, "mode": "loop"}})";
    scene["objects"].push_back(fixture(R"({"id": 905, "text": {"user": "name", "value": "a", "animation": )" + played + R"(},
        "font": {"user": "face", "value": "fonts/b.ttf"}, "horizontalalign": {"user": "side", "value": "left"},
        "opaquebackground": {"user": "box", "value": true}, "limitwidth": {"user": "narrow", "value": true},
        "limituseellipsis": {"value": true}, "backgroundcolor": {"user": "tint", "value": "1 0 0"},
        "backgroundbrightness": {"user": "bright", "value": 2}, "padding": {"user": "space", "value": 7}})"));
    scene["objects"].push_back(fixture(R"({"id": 906, "text": {"user": "name", "value": "a", "animation": )" + tooFast + "}}"));
    scene["objects"].push_back(fixture(R"({"id": 907, "text": {"script": "s", "value": "a"}, "font": "fonts/a.ttf",
        "color": {"script": "registerAudioBuffers", "value": "1 1 1"}, "alpha": {"animation": )" + tooFast + R"(, "value": 1}})"));
    scene["objects"].push_back(fixture(R"({"id": 908, "text": "x", "font": {"script": "s", "value": "fonts/a.ttf"},
        "horizontalalign": {"animation": )" + played + R"(, "value": {"user": "side", "value": "right"}}, "verticalalign": {"script": "s", "value": "top"},
        "padding": {"animation": )" + played + R"(, "value": 10}})"));
    scene["objects"].push_back(fixture(R"({"id": 909, "text": "x", "padding": {"user": "space", "value": {"animation": )" + played + R"(, "value": 10}}})"));
    scene["objects"].push_back(fixture(R"({"id": 910, "text": "x", "padding": {"animation": )" + played + R"(, "value": "10 10"}})"));
    scene["objects"].push_back(fixture(R"({"id": 911, "text": {"script": "s", "value": "a"}, "effects": [{"file": "effects/loud/effect.json"}]})"));
    scene["objects"].push_back(fixture(R"({"id": 912, "text": "x", "horizontalalign": "top"})"));
    const auto read = readFrom(scene, {{"effects/loud/effect.json", R"({"passes": [{"material": "materials/effects/loud.json"}]})"},
                                       {"materials/effects/loud.json", R"({"passes": [{"shader": "plain", "combos": {"AUDIOPROCESSING": 1}}]})"}});
    check(read.has_value(), "a text layer that does not read costs the scene nothing else");
    if (!read) return;
    const std::size_t first = read->objects.size() - 12;
    const auto boundTo = [](const auto& field) -> std::string {
        const auto* bound = std::get_if<Binding>(&field.source);
        return bound ? bound->setting : "";
    };
    const auto& wrapped = std::get<TextObject>(read->objects[first + 4].content);
    check(wrapped.error.empty() && wrapped.font.value == "fonts/b.ttf" && wrapped.horizontal.value == "left" && wrapped.ellipsis.value,
          "a text layer's font, alignment and switches are read inside what wraps them");
    check(boundTo(wrapped.font) == "face" && boundTo(wrapped.horizontal) == "side", "a text layer's font and alignment keep the settings they are bound to");
    check(boundTo(wrapped.opaqueBackground) == "box" && wrapped.opaqueBackground.value && boundTo(wrapped.limitWidth) == "narrow" &&
              boundTo(wrapped.backgroundColor) == "tint" && wrapped.backgroundColor.value == Vec3{1, 0, 0} &&
              boundTo(wrapped.backgroundBrightness) == "bright" && boundTo(wrapped.padding) == "space" && wrapped.padding.value == Vec2{7, 7},
          "a text layer's limits, background and padding follow the settings they are bound to");
    const auto& ignored = std::get<TextObject>(read->objects[first + 5].content);
    check(boundTo(wrapped.words) == "name" && boundTo(ignored.words) == "name",
          "words bound to a setting stay bound whatever animation is written with them");
    const auto& inside = std::get<TextObject>(read->objects[first + 7].content);
    const auto* side = inside.horizontal.within.size() == 1 ? std::get_if<Binding>(&inside.horizontal.within[0].source) : nullptr;
    check(side && side->setting == "side" && inside.horizontal.value == "right", "a setting written inside an animation on text stays bound");
    const auto channels = [](const wallpaperx::we::Source& source) {
        const auto* animation = std::get_if<Animation>(&source);
        return animation ? animation->channels.size() : 0;
    };
    const auto& nested = std::get<TextObject>(read->objects[first + 8].content);
    const auto& pair = std::get<TextObject>(read->objects[first + 9].content);
    check(channels(inside.padding.source) == 2 && nested.padding.within.size() == 1 && channels(nested.padding.within[0].source) == 2,
          "an animated padding written as one number moves both sides, inside a setting too");
    check(channels(pair.padding.source) == 1, "an animated padding written as two numbers moves the side its channel gives");
    check(ignored.error.empty() && ignored.font.value.empty(), "a text layer naming no font reads");
    const auto& text = std::get<TextObject>(read->objects[first].content);
    const auto* binding = std::get_if<Binding>(&text.words.source);
    check(binding && binding->setting == "name" && text.words.value == "hi" && text.font.value == "fonts/a.ttf" && text.pointSize.value == 12.5 &&
              text.horizontal.value == "right" && text.vertical.value == "top" && text.padding.value == Vec2{3, 4},
          "a text layer's words, font, size, alignment and padding are read");
    check(text.limitWidth.value && text.limitRows.value && text.ellipsis.value && text.maxWidth.value == 250 && text.maxRows.value == 2 &&
              text.opaqueBackground.value && text.backgroundColor.value == Vec3{0, 0.5, 1} && text.backgroundBrightness.value == 0.5,
          "a text layer's limits and background are read");
    check(text.look.alpha.value == 0.25 && text.look.color.value == Vec3{1, 0, 0} && text.look.blendMode == 31 && !text.look.size,
          "a text layer's look is read as an image layer's, and what only those have cannot refuse it");
    check(wallpaperx::we::lookOf(read->objects[first]) == &text.look && !wallpaperx::we::lookOf(read->objects[first + 1]) &&
              wallpaperx::we::lookOf(read->objects[first + 2]) && wallpaperx::we::lookOf(read->objects[first + 3]),
          "only text that reads has a look to draw, its words a script's or not");
    std::string what;
    for (const NotDrawn& item : notDrawn(*read)) {
        if (item.object && *item.object > 900) what += std::format("{} {}:{};", *item.object, kindName(item.kind), item.what);
    }
    check(what == "902 text:object 902: padding is not one or two numbers from 0 up;"
                  "905 animation:text: keyframes cannot give text;"
                  "906 animation:text: keyframes cannot give text;907 animation:alpha: fps is outside 0.001 to 1000;"
                  "908 animation:horizontalalign: keyframes cannot give text;"
                  "912 text:object 912: horizontalalign is not one of left, center or right;",
          ("text not drawn is listed with why: " + what).c_str());
}

// GOAL: a scene reads into its canvas, camera, clear colour and objects in order, an image layer with
//       its geometry, appearance, blend mode, model and material (shader, blending, slots with their
//       nulls, user textures, combos, constants); every kind is recognised; and a particle
//       layer whose file is not there, with why, and every 3D model and puppet are listed by notDrawn(), not dropped (sounds are played, effects are
//       listed by the renderer that does not draw them, text that reads is drawn, and scripts are run).
// WHY-THIS-SHAPE: "read once" is not graded: Scene::models is a map, so its size is 1 however often
//       the file was parsed, and nothing outside SceneFiles can count reads.
// CONTROL: backend/daemon/we_compat/scene.cpp: the usertextures readMember deleted (user_textures) ->
//       "FAIL: a pass's user textures are kept"; the Puppet push in notDrawn deleted (puppet) -> "FAIL:
//       what is not drawn is listed"; "model" taken out of kContentKeys (mesh_kind) -> "FAIL: the
//       objects keep their order and kinds". Each restored.
void describes()
{
    Json scene = baseScene();
    scene["objects"].push_back(fixture(R"({"id": 2, "image": "models/bg.json", "parent": 5,
        "alpha": {"user": "opacity", "value": 0.75},
        "visible": {"user": {"name": "mode", "condition": "2"}, "value": true},
        "scale": {"animation": {"c0": [{"frame": 0, "value": 1}, {"frame": 30, "value": 2,
                     "back": {"enabled": true, "x": -2, "y": 0.5}}], "c1": [], "c2": [],
                   "options": {"fps": 30, "length": 60, "mode": "single", "wraploop": null}, "relative": true},
                  "value": "1 1 1"},
        "origin": {"script": "export function update(v) { return v; }", "value": "1 2 3"}})"));
    scene["objects"].push_back(fixture(R"({"id": 3, "particle": "particles/fog.json", "image": null})"));
    scene["objects"].push_back(fixture(R"({"id": 4, "text": {"value": "hi"}, "font": "systemfont_arial"})"));
    scene["objects"].push_back(fixture(R"({"id": 5, "name": "group", "origin": "10 20 0"})"));
    scene["objects"].push_back(fixture(R"({"id": 6, "sound": ["sounds/a.mp3", "sounds/b.ogg"]})"));
    scene["objects"].push_back(fixture(R"({"id": 7, "model": "models/robot.mdl"})"));
    scene["objects"].push_back(fixture(R"({"id": 8, "image": "models/puppet.json"})"));
    const auto read = readFrom(scene, {{"models/puppet.json", R"({"material": "materials/bg.json", "puppet": "models/p.mdl"})"}});
    check(read.has_value(), "a synthetic scene is described");
    if (!read) {
        std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
        return;
    }
    check(read->canvas && read->canvas->width == 1920 && read->canvas->height == 1080, "the canvas size is read");
    check(read->camera.eye == Vec3{960, 540, 1} && read->clearColor.value == Vec3{0.1, 0.2, 0.3} && read->clearEnabled,
          "the camera and clear colour are read, a null clearenabled clearing");
    check(read->objects.size() == 8, "every object is kept");
    if (read->objects.size() != 8) return;
    std::string kinds;
    for (const SceneObject& object : read->objects) kinds += std::string(kindName(object)) + ",";
    check(kinds == "image,image,particle,text,group,sound,model,image,",
          ("the objects keep their order and kinds: " + kinds).c_str());

    const auto* bg = std::get_if<ImageObject>(&read->objects[0].content);
    check(bg && bg->model == "models/bg.json" && bg->size && bg->size->value == Vec2{1920, 1080} && bg->blendMode == 7 &&
              bg->alignment == Alignment::TopLeft && bg->copyBackground && bg->alpha.value == 1.0 &&
              bg->color.value == Vec3{1, 1, 1} && bg->effects.size() == 1 && bg->effects[0].file == "effects/shake/effect.json",
          "an image layer's fields are read, absent ones at their defaults");
    const auto shake = read->effects.find("effects/shake/effect.json");
    check(shake != read->effects.end() && !shake->second && contains(shake->second.error(), "effects/shake/effect.json"),
          "an effect file not in the package is kept as the reason it is not read, and the scene still reads");
    const auto model = read->models.find("models/bg.json");
    check(model != read->models.end() && model->second.material == "materials/bg.json" && model->second.autosize &&
              model->second.cropOffset == Vec2{4, 8},
          "the model is read");
    const auto material = read->materials.find("materials/bg.json");
    const MaterialPass* pass = material != read->materials.end() && material->second.passes.size() == 1
                                   ? &material->second.passes[0] : nullptr;
    check(pass && pass->shader == "genericimage2" && pass->blending == Blending::Translucent &&
              pass->textures == TextureSlots{"bg", std::nullopt, "util/noise"} && pass->combos.at("VERSION") == 2 &&
              pass->constants.at("Alpha").value == Constant{0.5} && pass->constants.at("tint").value == Constant{1, 0.5, 0.25},
          "the material's pass is read");
    const auto* setting = pass && pass->userTextures.size() == 3 ? std::get_if<SettingTexture>(&pass->userTextures[1]) : nullptr;
    const auto* system = pass && pass->userTextures.size() == 3 ? std::get_if<SystemTexture>(&pass->userTextures[2]) : nullptr;
    check(setting && setting->setting == "mytex" && system && system->name == "$mediaThumbnail" &&
              std::holds_alternative<std::monostate>(pass->userTextures[0]),
          "a pass's user textures are kept");

    const SceneObject& second = read->objects[1];
    const auto* image = std::get_if<ImageObject>(&second.content);
    const auto* opacity = image ? std::get_if<Binding>(&image->alpha.source) : nullptr;
    check(opacity && opacity->setting == "opacity" && !opacity->condition && image->alpha.value == 0.75,
          "a field bound to a setting keeps the setting's name and its fallback");
    const auto* shown = std::get_if<Binding>(&second.visible.source);
    check(shown && shown->setting == "mode" && shown->condition == "2", "a combo binding keeps its condition");
    const auto* animation = std::get_if<Animation>(&second.scale.source);
    check(animation && animation->channels.size() == 3 && animation->channels[0].size() == 2 &&
              animation->channels[0][1].frame == 30 && animation->channels[0][1].back.enabled &&
              animation->channels[0][1].back.x == -2 && animation->fps == 30 && animation->length == 60 &&
              animation->mode == Animation::Mode::Single && animation->relative && second.scale.value == Vec3{1, 1, 1},
          "a keyframe animation is kept with its channels, handles and options");
    check(std::holds_alternative<Fixed>(second.origin.source) && contains(second.origin.script, "update") &&
              second.origin.value == Vec3{1, 2, 3},
          "a scripted field keeps its value and its script");
    check(second.parent == 5, "a parent is kept");

    const std::string what = listed(*read);
    // GOAL: what is not drawn is listed, and the album picture in the material's $mediaThumbnail slot, which is, is not.
    // CONTROL: control_batch.sh 2026-12-16 (T60a), restored green, --phase describes, backend/daemon/we_compat/scene.cpp
    //       notDrawn() not asking for albumPictureOf() (d_album) -> "FAIL: what is not drawn is listed"; listing every sound, which
    //       is played (2026-12-26, T82a) -> the same.
    check(what == "particles:\"particles/fog.json\": \"particles/fog.json\" is in neither the package nor the built-in assets.;"
                  "3D model:models/robot.mdl;puppet:\"models/p.mdl\" is in neither the package nor the built-in assets.;",
          ("what is not drawn is listed: " + what).c_str());
}

// GOAL: built-in files are read with their comments, a GIF-template canvas is sized by its picture,
//       an absent clearenabled clears, a model in the assets folder may name a material there, and a
//       comment in a packaged file is refused.
// CONTROL: backend/daemon/we_compat/scene.h Scene::clearEnabled defaulting to false (clear_default) ->
//       "FAIL: an absent clearenabled clears"; backend/daemon/we_compat/scene.cpp parse() always
//       JsonComments::Allowed (package_comments) -> "FAIL: a packaged file with a comment is refused".
//       Each restored.
void builtIns()
{
    Json scene = baseScene();
    scene["general"]["orthogonalprojection"] = fixture(R"({"auto": true, "width": null, "height": null})");
    scene["general"].erase("clearenabled");
    scene["objects"].push_back(fixture(R"({"id": 2, "image": "models/util/solidlayer.json"})"));
    const Files assets = {
        {"models/util/solidlayer.json", "{\n// a comment with a \" quote and a [ bracket\n\"material\": \"materials/util/solid.json\", \"solidlayer\": true}"},
        {"materials/util/solid.json", R"({/* block */ "passes": [{"shader": "flat"}]})"},
    };
    const auto read = readFrom(scene, {}, assets);
    check(read && !read->canvas, "an auto canvas is sized by its picture");
    check(read && read->clearEnabled, "an absent clearenabled clears");
    check(read && read->models.contains("models/util/solidlayer.json") && read->models.at("models/util/solidlayer.json").solidLayer &&
              read->materials.at("materials/util/solid.json").passes.at(0).blending == Blending::Normal,
          "a built-in model and material are read, comments and all");
    if (!read) std::fprintf(stderr, "  refused: %s\n", read.error().c_str());

    // The same comment in a packaged file is refused: packages were never seen to carry one.
    Files packaged = {{"models/c.json", "{// no\n\"material\": \"materials/bg.json\"}"}};
    Json commented = baseScene();
    commented["objects"].push_back(fixture(R"({"id": 2, "image": "models/c.json"})"));
    const auto refused = readFrom(commented, packaged);
    check(!refused && contains(refused.error(), "models/c.json") && contains(refused.error(), "not valid JSON"),
          "a packaged file with a comment is refused");
}

// GOAL: a value both bound and keyframe-animated is kept as BoundAndAnimated with both parts; a
//       binding written as another's value keeps the outer one in `source`, the inner one in
//       within[0] and the innermost value, and a drawn layer's inner sound script is not listed by notDrawn(); equal frames
//       and frames outside [0, length] are read; an object with no content key is a group when it
//       carries only members real groups carry (null members not counting), else `unknown`, listed
//       with that member's name sanitised.
// WHY-THIS-SHAPE: these replace two refusal rows of the old contract (user decision, PLAN.md
//       "2b decided"); a row asserting only "described" would pass a reader that dropped the binding,
//       so each part is read back.
// CONTROL: backend/daemon/we_compat/scene.cpp: readLayer's BoundAndAnimated branch disabled
//       (bound_animated) -> "FAIL: a value bound and animated keeps both"; readField's within.push_back
//       deleted (nested) -> "FAIL: a nested binding keeps the inner one in within"; the inner-script checks: see
//       their own block below; frame
//       order test `<` made `<=` (equal_frames) -> "FAIL: equal frames and frames outside the length
//       are read"; the UnknownObject assignment deleted (unknown) -> "FAIL: an object with a member no
//       group carries is unknown"; the `!value.is_null() &&` test deleted (null_member) -> "FAIL: a null
//       member does not make an object unknown"; sanitizeForLog(written,...) made `written`
//       (unsanitised) -> "FAIL: an unknown member's name is sanitised". Each restored.
void fieldForms()
{
    Json scene = baseScene();
    Json& layer = scene["objects"][0];
    layer["alpha"] = fixture(R"({"user": "a", "animation": {"c0": [{"frame": 0, "value": 0}, {"frame": 10, "value": 1}],
                                  "options": {"fps": 30, "length": 60, "mode": "loop"}}, "value": 0.5})");
    layer["brightness"] = fixture(R"({"user": "outer", "value": {"user": {"name": "inner", "condition": "1"},
                                       "script": "inner registerAudioBuffers", "value": 0.25}})");
    scene["objects"].push_back(fixture(R"({"id": 7, "name": "g", "disablepropagation": true, "solid": true,
                                           "locktransforms": false, "origin": "0 0 0",
                                           "scale": {"user": "outer", "value": {"user": "inner", "script": "registerAudioBuffers", "value": "1 1 1"}}})"));
    scene["objects"].push_back(fixture(R"({"id": 8, "widget": {"x": 1}})"));
    scene["objects"].push_back(fixture(R"({"id": 9, "name": "n", "widget": null})"));
    scene["objects"].push_back(fixture(R"({"id": 10, "odd\u0001name": 1})"));
    const auto read = readFrom(scene);
    check(read.has_value() && read->objects.size() == 5, "a scene of every field form is described");
    if (!read || read->objects.size() != 5) {
        if (!read) std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
        return;
    }
    const SceneObject& first = read->objects[0];
    const auto* image = std::get_if<ImageObject>(&first.content);
    if (image == nullptr) {
        check(false, "the first object is an image layer");
        return;
    }
    const auto* both = std::get_if<BoundAndAnimated>(&image->alpha.source);
    check(both && both->binding.setting == "a" && both->animation.channels.size() == 1 &&
              both->animation.channels[0].size() == 2 && both->animation.channels[0][1].value == 1 &&
              image->alpha.value == 0.5,
          "a value bound and animated keeps both");
    const auto* outer = std::get_if<Binding>(&image->brightness.source);
    const auto* inner = image->brightness.within.size() == 1 ? std::get_if<Binding>(&image->brightness.within[0].source) : nullptr;
    check(outer && outer->setting == "outer" && image->brightness.value == 0.25,
          "a nested binding keeps the outer one in source and the innermost value");
    check(inner && inner->setting == "inner" && inner->condition == "1" && image->brightness.within[0].script == "inner registerAudioBuffers",
          "a nested binding keeps the inner one in within");
    // In a scene of its own, so a reader refusing these frames fails this check and not the others.
    Json timed = baseScene();
    timed["objects"][0]["scale"] = fixture(R"({"animation": {"c0": [{"frame": 5, "value": 1}, {"frame": 5, "value": 2}],
                                  "c1": [{"frame": -5, "value": 1}, {"frame": 100, "value": 1}], "c2": [],
                                  "options": {"fps": 30, "length": 60, "mode": "single"}}, "value": "1 1 1"})");
    const auto timedRead = readFrom(timed);
    if (!timedRead) std::fprintf(stderr, "  refused: %s\n", timedRead.error().c_str());
    const auto* frames = timedRead ? std::get_if<Animation>(&timedRead->objects[0].scale.source) : nullptr;
    check(frames && frames->channels.size() == 3 && frames->channels[0].size() == 2 && frames->channels[1].size() == 2 &&
              frames->channels[1][0].frame == -5 && frames->channels[1][1].frame == 100,
          "equal frames and frames outside the length are read");

    // GOAL (P4.484): a sound script inside a binding is found: on a group with nothing drawn below it, whose sound nothing
    //       shows, it is listed as sound-reactive; on a drawn layer, which hears it, it is not.
    // WHY-THIS-SHAPE: the drawn layer's line alone cannot fail through the inner script (a drawn field is never listed), so
    //       the group's line is what proves the inner script is read at all; the two together pin the drawn/undrawn rule.
    // CONTROL (control_batch.sh, we_scene --phase fieldForms, T62a, again T76a, each held): anyScript() in
    //       backend/daemon/we_compat/scene.h not looking in field.within, and notDrawn()'s `unseen` in scene.cpp made false -> "FAIL: a group's sound script
    //       in an inner layer, with nothing drawn below, is listed"; scripted() listening whatever `unseen` -> "FAIL: a drawn
    //       layer's sound script in an inner layer is heard, not listed".
    const std::string what = listed(*read);
    check(contains(what, "sound-reactive:scale;"), ("a group's sound script in an inner layer, with nothing drawn below, is listed: " + what).c_str());
    check(!contains(what, "sound-reactive:brightness;"), ("a drawn layer's sound script in an inner layer is heard, not listed: " + what).c_str());
    std::string kinds;
    for (const SceneObject& object : read->objects) kinds += std::string(kindName(object)) + ",";
    check(kindName(read->objects[1]) == "group", "an object carrying only real group members is a group");
    check(kindName(read->objects[2]) == "unknown" && contains(what, "unknown:widget;"),
          ("an object with a member no group carries is unknown: " + kinds + " " + what).c_str());
    check(kindName(read->objects[3]) == "group", "a null member does not make an object unknown");
    const auto* odd = std::get_if<UnknownObject>(&read->objects[4].content);
    check(odd && contains(odd->member, "odd") && !contains(odd->member, "\x01"), "an unknown member's name is sanitised");
}

// GOAL: malformed input is refused, with a sentence naming the file and what is wrong; each row's
//       reason is matched, so a refusal for another rule cannot stand in for it.
// WHY-THIS-SHAPE: no count of rows driven: the loop cannot exit early, so such a count only
//       re-measures the table; each row's own reason check is the coverage.
// CONTROL: backend/daemon/we_compat/scene.cpp: the missing-parent return made `break` (missing_parent) ->
//       "FAIL: a scene with a missing parent is refused saying why"; the loop message's at->id made
//       object.id (loop_id) -> "FAIL: a parent loop entered from another names an object in the loop";
//       the rising-order test deleted (falling) -> "FAIL: a scene with falling keyframes is refused
//       saying why"; blendMode's upper bound deleted (blend_top) -> "FAIL: a scene with a blend mode past
//       2^31-1 is refused saying why"; the fromPackage test in parse() deleted (scene_in_assets) ->
//       "FAIL: a scene file found only in the assets is refused". Each restored.
void refusals()
{
    struct Case {
        const char* what;
        std::function<void(Json&)> edit;
        const char* reason;
        Files extra = {};
    };
    const auto alpha = [](const char* text) { return [text](Json& s) { s["objects"][0]["alpha"] = fixture(text); }; };
    const std::vector<Case> cases = {
        {"no general", [](Json& s) { s.erase("general"); }, "no general settings"},
        {"no orthographic canvas", [](Json& s) { s["general"].erase("orthogonalprojection"); }, "perspective scenes"},
        {"a zero canvas", [](Json& s) { s["general"]["orthogonalprojection"]["width"] = 0; }, "canvas"},
        {"objects not a list", [](Json& s) { s["objects"] = Json::object(); }, "no list of objects"},
        {"an object without an id", [](Json& s) { s["objects"][0].erase("id"); }, "no whole-number id"},
        {"two objects of one id", [](Json& s) { s["objects"].push_back(fixture(R"({"id": 1})")); }, "two objects have id 1"},
        {"a missing parent", [](Json& s) { s["objects"][0]["parent"] = 9; }, "parent 9 is not in the scene"},
        {"a parent loop",
         [](Json& s) {
             s["objects"][0]["parent"] = 2;
             s["objects"].push_back(fixture(R"({"id": 2, "parent": 1})"));
         },
         "among parents that form a loop"},
        {"two kinds", [](Json& s) { s["objects"][0]["particle"] = "particles/p.json"; }, "both image and particle"},
        {"an alpha that is text", [](Json& s) { s["objects"][0]["alpha"] = "half"; }, "alpha is not a number"},
        {"an origin of two numbers", [](Json& s) { s["objects"][0]["origin"] = "1 2"; }, "origin is not three numbers"},
        {"an origin of four numbers", [](Json& s) { s["objects"][0]["origin"] = "1 2 3 4"; }, "origin is not three numbers"},
        {"a parallaxDepth of one number", [](Json& s) { s["objects"][0]["parallaxDepth"] = "1"; }, "parallaxDepth is not two numbers"},
        {"a parallaxDepth of three numbers", [](Json& s) { s["objects"][0]["parallaxDepth"] = "1 2 3"; },
         "parallaxDepth is not two numbers"},
        {"an origin with a non-finite number", [](Json& s) { s["objects"][0]["origin"] = "1 inf 2"; }, "origin is not three numbers"},
        {"an origin that is empty", [](Json& s) { s["objects"][0]["origin"] = ""; }, "origin is not three numbers"},
        {"an origin that is all blanks", [](Json& s) { s["objects"][0]["origin"] = " \t "; }, "origin is not three numbers"},
        {"an origin with a word", [](Json& s) { s["objects"][0]["origin"] = "1 x 3"; }, "origin is not three numbers"},
        {"an origin of numbers with no blank between",
         [](Json& s) { s["objects"][0]["origin"] = "1-2 3"; }, "origin is not three numbers"},
        {"an animation with a gap",
         alpha(R"({"animation": {"c0": [], "c2": [], "options": {"fps": 1, "length": 1, "mode": "loop"}}, "value": 1})"),
         "gap"},
        {"an animation mode unknown",
         alpha(R"({"animation": {"c0": [], "options": {"fps": 1, "length": 1, "mode": "pingpong"}}, "value": 1})"),
         "neither loop, single nor mirror"},
        {"a keyframe without a value",
         alpha(R"({"animation": {"c0": [{"frame": 0}], "options": {"fps": 1, "length": 1, "mode": "loop"}}, "value": 1})"),
         "without a numeric frame and value"},
        {"falling keyframes",
         alpha(R"({"animation": {"c0": [{"frame": 10, "value": 0}, {"frame": 9, "value": 1}],
                   "options": {"fps": 1, "length": 20, "mode": "loop"}}, "value": 1})"),
         "not in rising frame order"},
        {"a setting name that is empty", alpha(R"({"user": "", "value": 1})"), "names a setting that is empty"},
        {"an alignment unknown", [](Json& s) { s["objects"][0]["alignment"] = "middle"; }, "alignment is not one of"},
        {"a negative blend mode", [](Json& s) { s["objects"][0]["colorBlendMode"] = -1; },
         "colorBlendMode is not a whole number from 0 to 2147483647"},
        {"a blend mode past 2^31-1", [](Json& s) { s["objects"][0]["colorBlendMode"] = 2147483648LL; },
         "colorBlendMode is not a whole number from 0 to 2147483647"},
        {"an effect without a file", [](Json& s) { s["objects"][0]["effects"] = fixture(R"([{"id": 1}])"); }, "effect whose file"},
        {"a model in neither place", [](Json& s) { s["objects"][0]["image"] = "models/none.json"; }, "neither the package"},
        {"a model that is not plain", [](Json& s) { s["objects"][0]["image"] = "../models/bg.json"; }, "plain relative path"},
        {"a material without passes", [](Json& s) { s["objects"][0]["image"] = "models/nopass.json"; }, "no list of passes",
         {{"models/nopass.json", R"({"material": "materials/nopass.json"})"}, {"materials/nopass.json", R"({"passes": []})"}}},
        {"a pass blending unknown", [](Json& s) { s["objects"][0]["image"] = "models/blend.json"; },
         "blending is not normal, translucent or additive",
         {{"models/blend.json", R"({"material": "materials/blend.json"})"},
          {"materials/blend.json", R"({"passes": [{"shader": "s", "blending": "multiply"}]})"}}},
        {"a combo that is not whole", [](Json& s) { s["objects"][0]["image"] = "models/combo.json"; }, "combos holds one",
         {{"models/combo.json", R"({"material": "materials/combo.json"})"},
          {"materials/combo.json", R"({"passes": [{"shader": "s", "combos": {"A": 1.5}}]})"}}},
        {"a model without a material", [](Json& s) { s["objects"][0]["image"] = "models/empty.json"; }, "names no material",
         {{"models/empty.json", R"({"autosize": true})"}}},
    };
    for (const Case& c : cases) {
        Json scene = baseScene();
        c.edit(scene);
        refusedFor(readFrom(scene, c.extra), c.reason, std::string("a scene with ") + c.what + " is refused saying why");
    }

    // Entered from object 1, the walk 1 -> 2 -> 3 -> 2 ... must name 2 or 3, which are in the loop.
    Json entered = baseScene();
    entered["objects"][0]["parent"] = 2;
    entered["objects"].push_back(fixture(R"({"id": 2, "parent": 3})"));
    entered["objects"].push_back(fixture(R"({"id": 3, "parent": 2})"));
    const auto loop = readFrom(entered);
    check(!loop && (contains(loop.error(), "object 2 is among") || contains(loop.error(), "object 3 is among")),
          "a parent loop entered from another names an object in the loop");
    if (loop) std::fprintf(stderr, "  the loop was described\n");
    else if (!contains(loop.error(), "is among")) std::fprintf(stderr, "  %s\n", loop.error().c_str());

    Json topBlend = baseScene();
    topBlend["objects"][0]["colorBlendMode"] = 2147483647;
    const auto top = readFrom(topBlend);
    check(top && std::get<ImageObject>(top->objects[0].content).blendMode == 2147483647, "a blend mode of 2^31-1 is read");

    // The scene file itself: not JSON, not an object, and found only in the assets.
    const auto notJson = sceneFiles({{"scene.json", "{"}}, {});
    const auto notObject = sceneFiles({{"scene.json", "[]"}}, {});
    const auto elsewhere = sceneFiles({}, {{"scene.json", baseScene().dump()}});
    if (!notJson || !notObject || !elsewhere) return;
    const auto a = readScene(*notJson, "scene.json");
    const auto b = readScene(*notObject, "scene.json");
    const auto c = readScene(*elsewhere, "scene.json");
    check(!a && contains(a.error(), "not valid JSON"), "a scene file that is not JSON is refused");
    check(!b && contains(b.error(), "not a JSON object"), "a scene file that is not an object is refused");
    check(!c && contains(c.error(), "not in the package"), "a scene file found only in the assets is refused");
}

// GOAL: a number list in a scene vector or a shader constant reads through any run of spaces and
//       tabs between its numbers and at either end, or one comma with blanks around it ("0.0, 1.0",
//       "0,1", "0 ,1", "0\t,\t1", "1, 2 3"); a constant of more than four numbers, of blanks only, with
//       numbers not separated ("1-2"), with "+1", or with a missing number ("1,,2", "1, ,2", ",1",
//       "1,", "1 , ") is refused.
// WHY-THIS-SHAPE: tabs, doubled spaces and blanks at both ends in one value, so a reader skipping one
//       blank, or only spaces, cannot pass; the constant is graded apart from the vector, since
//       constant() reaches the list parser by its own route.
// CONTROL: shared/we_numbers.h readNumbers(), where the rules live now (control_run.sh, --phase
//       numberLists): its `while` over blanks made `if` -> "FAIL: a vector with runs of blanks is read"
//       and "FAIL: a shader constant with runs of blanks is read"; its comma branch made never taken ->
//       "FAIL: a vector with commas is read" and "FAIL: a shader constant "0.0, 1.0" is read"; the end
//       after a comma answering the count -> "FAIL: a shader constant "1," is refused"; a run of commas
//       and blanks skipped as one separator -> "FAIL: a shader constant "1,,2" is refused". REMOVING the
//       end-after-comma test is no control any more (run: not red): the number read that follows
//       refuses an empty rest by itself. backend/daemon/we_compat/scene.cpp constant() refusing a tab ->
//       "FAIL: a shader constant with runs of blanks is read" stands from before, its lines unchanged.
void numberLists()
{
    Json scene = baseScene();
    scene["objects"][0]["origin"] = " 1\t 2  3 ";
    scene["objects"][0]["size"] = "\t1920  1080\t";
    scene["objects"][0]["image"] = "models/n.json";
    const Files parts = {
        {"models/n.json", R"({"material": "materials/n.json"})"},
        {"materials/n.json",
         R"({"passes": [{"shader": "s", "constantshadervalues": {"spaced": " 1\t0.5  0.25 ", "single": "\t2 "}}]})"},
    };
    const auto read = readFrom(scene, parts);
    const auto* image = read ? std::get_if<ImageObject>(&read->objects[0].content) : nullptr;
    check(image && read->objects[0].origin.value == Vec3{1, 2, 3} && image->size && image->size->value == Vec2{1920, 1080},
          "a vector with runs of blanks is read");
    if (!read) std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
    const auto material = read ? read->materials.find("materials/n.json") : decltype(read->materials.end()){};
    const bool found = read && material != read->materials.end() && material->second.passes.size() == 1;
    check(found && material->second.passes[0].constants.at("spaced").value == Constant{1, 0.5, 0.25} &&
              material->second.passes[0].constants.at("single").value == Constant{2},
          "a shader constant with runs of blanks is read");

    Json commas = baseScene();
    commas["objects"][0]["origin"] = "1, 2 ,3";
    commas["objects"][0]["size"] = "1920\t,\t1080";
    commas["objects"][0]["image"] = "models/n.json";
    const auto commaRead = readFrom(commas, parts);
    check(commaRead && commaRead->objects[0].origin.value == Vec3{1, 2, 3} && std::get_if<ImageObject>(&commaRead->objects[0].content) &&
              std::get_if<ImageObject>(&commaRead->objects[0].content)->size &&
              std::get_if<ImageObject>(&commaRead->objects[0].content)->size->value == Vec2{1920, 1080},
          "a vector with commas is read");
    if (!commaRead) std::fprintf(stderr, "  refused: %s\n", commaRead.error().c_str());

    const auto withConstant = [](const char* text) {
        Json pass = {{"shader", "s"}, {"constantshadervalues", {{"k", text}}}};
        Json scene = baseScene();
        scene["objects"][0]["image"] = "models/n.json";
        return readFrom(scene, {{"models/n.json", R"({"material": "materials/n.json"})"},
                                {"materials/n.json", Json{{"passes", Json::array({pass})}}.dump()}});
    };
    const std::vector<std::pair<const char*, Constant>> good = {
        {"0.0, 1.0", Constant{0, 1}}, {"0,1", Constant{0, 1}}, {"0 ,1", Constant{0, 1}}, {"0\t,\t1", Constant{0, 1}},
        {"1, 2 3", Constant{1, 2, 3}}};
    for (const auto& [text, value] : good) {
        const auto read = withConstant(text);
        const auto m = read ? read->materials.find("materials/n.json") : decltype(read->materials.end()){};
        const bool ok = read && m != read->materials.end() && m->second.passes.size() == 1 &&
                        m->second.passes[0].constants.contains("k") && m->second.passes[0].constants.at("k").value == value;
        check(ok, (std::string("a shader constant \"") + text + "\" is read").c_str());
        if (!read) std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
    }
    for (const char* bad : {"1 2 3 4 5", " \t ", "", "1-2", "+1", "1,,2", "1, ,2", ",1", "1,", "1 , "}) {
        refusedFor(withConstant(bad), "holds \"k\", which is not one to four numbers",
                   std::string("a shader constant \"") + bad + "\" is refused");
    }
}

// GOAL: each count and size is taken at its limit and refused one past, for that limit's reason:
//       objects, keyframes, effects, sound files, passes, texture slots, combos, constants, canvas
//       side, name length, a scene file, a model file, and all the bytes one scene reads together.
// WHY-THIS-SHAPE: every refusal matches its own wording; `!read` alone would also pass on a fixture
//       that failed to build or a refusal for another rule at N+1. The 32 MiB case is padded to the
//       byte so exactly the total is read and one more byte is not.
// CONTROL: backend/daemon/we_compat/scene.cpp, each limit test moved one up: keyframes (keyframes) ->
//       "FAIL: one more keyframe is refused"; effects (effects) -> "FAIL: one more effect is refused";
//       passes (passes) -> "FAIL: one pass more is refused"; readTextures (slots) -> "FAIL: one texture
//       slot more is refused"; readCombos (combos) -> "FAIL: one combo more is refused"; readConstants
//       (constants) -> "FAIL: one constant more is refused"; soundFiles (sounds, again 2026-12-26, T82c) -> "FAIL: one sound
//       file more is refused"; objects (objects) -> "FAIL: one more object is refused"; kMaxSide
//       (canvas) -> "FAIL: a canvas side past 1048576 is refused"; name() (name_length) -> "FAIL: a name
//       past 4096 bytes is refused"; the scene's parse limit (scene_size) -> "FAIL: a scene file one byte
//       over 8 MiB is refused"; the model's (part_size) -> "FAIL: a model file one byte over 1 MiB is
//       refused"; `size > kMaxSceneReadBytes - m_read` made `>=` (total_at, re-run T36a) -> "FAIL:
//       exactly 32 MiB read is described"; soundFiles
//       `>` made `>=` (sounds_at, again 2026-12-26, T82c) -> "FAIL: 256 sound files are read". Each restored.
void bounds()
{
    const auto withObjects = [](std::size_t count) {
        Json scene = baseScene();
        scene["objects"] = Json::array();
        for (std::size_t i = 0; i < count; ++i) scene["objects"].push_back(Json{{"id", i}});
        return scene;
    };
    check(readFrom(withObjects(kMaxSceneObjects)).has_value(), "a scene of kMaxSceneObjects objects is read");
    refusedFor(readFrom(withObjects(kMaxSceneObjects + 1)), "it has 4097 objects, more than 4096", "one more object is refused");

    const auto withKeyframes = [](std::size_t count) {
        Json scene = baseScene();
        Json frames = Json::array();
        for (std::size_t i = 0; i < count; ++i) frames.push_back(Json{{"frame", i}, {"value", 1}});
        scene["objects"][0]["alpha"] =
            Json{{"animation", {{"c0", frames}, {"options", {{"fps", 30}, {"length", 60}, {"mode", "loop"}}}}}, {"value", 1}};
        return scene;
    };
    check(readFrom(withKeyframes(kMaxKeyframes)).has_value(), "a channel of kMaxKeyframes keyframes is read");
    refusedFor(readFrom(withKeyframes(kMaxKeyframes + 1)), "channel of 4097 keyframes, more than 4096",
               "one more keyframe is refused");

    const auto withEffects = [](std::size_t count) {
        Json scene = baseScene();
        scene["objects"][0]["effects"] = Json::array();
        for (std::size_t i = 0; i < count; ++i) scene["objects"][0]["effects"].push_back(Json{{"file", "e.json"}});
        return scene;
    };
    check(readFrom(withEffects(kMaxLayerEffects)).has_value(), "kMaxLayerEffects effects are read");
    refusedFor(readFrom(withEffects(kMaxLayerEffects + 1)), "effects lists 257, more than 256", "one more effect is refused");

    const auto withSounds = [](std::size_t count) {
        Json scene = baseScene();
        Json files = Json::array();
        for (std::size_t i = 0; i < count; ++i) files.push_back("sounds/" + std::to_string(i) + ".mp3");
        scene["objects"].push_back(Json{{"id", 2}, {"sound", files}});
        return scene;
    };
    const auto sounds = readFrom(withSounds(kMaxSoundFiles));
    check(sounds && sounds->objects.size() == 2 && std::get_if<SoundObject>(&sounds->objects[1].content) &&
              std::get<SoundObject>(sounds->objects[1].content).files.size() == 256,
          "256 sound files are read");
    refusedFor(readFrom(withSounds(kMaxSoundFiles + 1)), "sound lists 257 files, more than 256", "one sound file more is refused");

    const auto withMaterial = [](const Json& pass, std::size_t passes) {
        Json material = {{"passes", Json::array()}};
        for (std::size_t i = 0; i < passes; ++i) material["passes"].push_back(pass);
        Json scene = baseScene();
        scene["objects"][0]["image"] = "models/m.json";
        return readFrom(scene, {{"models/m.json", R"({"material": "materials/m.json"})"}, {"materials/m.json", material.dump()}});
    };
    const auto slotted = [](std::size_t slots) {
        Json pass = {{"shader", "s"}, {"textures", Json::array()}};
        for (std::size_t i = 0; i < slots; ++i) pass["textures"].push_back("t");
        return pass;
    };
    const auto valued = [](const char* key, std::size_t count) {
        Json pass = {{"shader", "s"}, {key, Json::object()}};
        for (std::size_t i = 0; i < count; ++i) pass[key]["V" + std::to_string(i)] = 1;
        return pass;
    };
    check(withMaterial(slotted(kMaxPassTextures), kMaxMaterialPasses).has_value(), "a material at the pass and slot limits is read");
    refusedFor(withMaterial(slotted(1), kMaxMaterialPasses + 1), "it has 17 passes, more than 16", "one pass more is refused");
    refusedFor(withMaterial(slotted(kMaxPassTextures + 1), 1), "textures lists 17 slots, more than 16",
               "one texture slot more is refused");
    check(withMaterial(valued("combos", kMaxPassValues), 1).has_value() &&
              withMaterial(valued("constantshadervalues", kMaxPassValues), 1).has_value(),
          "256 combos and 256 constants are read");
    refusedFor(withMaterial(valued("combos", kMaxPassValues + 1), 1), "combos holds 257, more than 256", "one combo more is refused");
    refusedFor(withMaterial(valued("constantshadervalues", kMaxPassValues + 1), 1),
               "constantshadervalues holds 257, more than 256", "one constant more is refused");

    const auto withWidth = [](std::int64_t width) {
        Json scene = baseScene();
        scene["general"]["orthogonalprojection"]["width"] = width;
        return readFrom(scene);
    };
    check(withWidth(1 << 20).has_value(), "a canvas side of 1048576 is read");
    refusedFor(withWidth((1 << 20) + 1), "whole numbers from 1 to 1048576", "a canvas side past 1048576 is refused");

    const auto withSetting = [](std::size_t length) {
        Json scene = baseScene();
        scene["objects"][0]["alpha"] = Json{{"user", std::string(length, 's')}, {"value", 1}};
        return readFrom(scene);
    };
    check(withSetting(kMaxPackageNameBytes).has_value(), "a name of 4096 bytes is read");
    refusedFor(withSetting(kMaxPackageNameBytes + 1), "longer than 4096 bytes", "a name past 4096 bytes is refused");

    // Sizes, padded with JSON whitespace to the byte.
    const auto padded = [](std::string text, std::size_t size) {
        if (text.size() > size) {
            harnessFailure("a padded fixture is already larger than " + std::to_string(size) + " bytes");
            return text;
        }
        text.append(size - text.size(), ' ');
        return text;
    };
    const std::string base = baseScene().dump();
    check(readText(padded(base, kMaxSceneFileBytes)).has_value(), "a scene file of 8 MiB is read");
    refusedFor(readText(padded(base, kMaxSceneFileBytes + 1)), "over the 8388608 allowed",
               "a scene file one byte over 8 MiB is refused");
    Json bigModel = baseScene();
    bigModel["objects"][0]["image"] = "models/big.json";
    const std::string model = R"({"material": "materials/bg.json"})";
    check(readFrom(bigModel, {{"models/big.json", padded(model, kMaxScenePartBytes)}}).has_value(), "a model file of 1 MiB is read");
    refusedFor(readFrom(bigModel, {{"models/big.json", padded(model, kMaxScenePartBytes + 1)}}), "over the 1048576 allowed",
               "a model file one byte over 1 MiB is refused");

    // The scene, kParts' model and material, and 24 models of 1 MiB come to 32 MiB exactly.
    Json many = baseScene();
    Files bigs;
    for (int i = 0; i < 24; ++i) {
        const std::string name = "models/big" + std::to_string(i) + ".json";
        many["objects"].push_back(Json{{"id", 100 + i}, {"image", name}});
        bigs.emplace_back(name, padded(model, kMaxScenePartBytes));
    }
    const std::size_t sceneSize = kMaxSceneReadBytes - 24 * kMaxScenePartBytes - kParts[0].second.size() - kParts[1].second.size();
    const auto atTotal = readText(padded(many.dump(), sceneSize), bigs);
    check(atTotal.has_value(), "exactly 32 MiB read is described");
    if (!atTotal) std::fprintf(stderr, "  refused: %s\n", atTotal.error().c_str());
    refusedFor(readText(padded(many.dump(), sceneSize + 1), bigs), "more than 32 MiB", "one byte past the total is refused");

    // GOAL (P4.263): effects are read after every layer's model and material, so an effect that would
    //       cross the read budget is left unread (kept as its reason) and the scene still loads; and a
    //       file refused for the budget costs nothing, so a smaller effect read after it still fits.
    // WHY-THIS-SHAPE: the same exact-32-MiB scene with 100 bytes taken from the scene file: the first
    //       layer's effect is 1000 bytes, so read in layer order it would fit and push a later 1 MiB
    //       model past the budget, refusing the scene; the last layer's effect is under 100 bytes and
    //       names an already-read material, so it fits only if the refused 1000 bytes were not counted.
    // CONTROL (control_batch.sh, we_scene --phase bounds, T36a, each restored green):
    //       backend/daemon/we_compat/scene.cpp: each layer's effects read inside the object loop ->
    //       "FAIL: an effect past the read budget leaves the scene loading"; the budget refusal adding
    //       the refused file to m_read (capped at the budget) -> "FAIL: a smaller effect after one
    //       refused for the budget is still read: the refused file cost nothing".
    {
        Json withEffects = many;
        withEffects["objects"][1]["effects"] = Json::array({Json{{"file", "effects/small/effect.json"}}});
        const std::string effect = R"({"passes": [{"material": "materials/bg.json"}]})";
        Files files = bigs;
        files.emplace_back("effects/shake/effect.json", padded(effect, 1000));
        files.emplace_back("effects/small/effect.json", effect);
        const auto read = readText(padded(withEffects.dump(), sceneSize - 100), files);
        check(read.has_value(), "an effect past the read budget leaves the scene loading");
        if (!read) std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
        if (read) {
            const auto big = read->effects.find("effects/shake/effect.json");
            const auto small = read->effects.find("effects/small/effect.json");
            check(big != read->effects.end() && !big->second && contains(big->second.error(), "more than 32 MiB"),
                  "the effect past the read budget is kept unread, for the budget");
            check(small != read->effects.end() && small->second.has_value(),
                  "a smaller effect after one refused for the budget is still read: the refused file cost nothing");
        }
    }

    // Deeper than the shared JSON limit: a scene file, and a built-in file whose brackets follow a quote
    // inside a comment, which a depth count taking it for a string would never see.
    const std::string deep = std::string(70, '[') + std::string(70, ']');
    const auto nested = sceneFiles({{"scene.json", deep}}, {});
    if (!nested) return;
    const auto refusedDeep = readScene(*nested, "scene.json");
    check(!refusedDeep && contains(refusedDeep.error(), "nested more than"), "a scene file nested too deep is refused");
    Json scene = baseScene();
    scene["objects"][0]["image"] = "models/util/deep.json";
    const auto hidden =
        readFrom(scene, {}, {{"models/util/deep.json", "{\"material\": \"materials/bg.json\", // \"\n\"x\": " + deep + "}"}});
    check(!hidden && contains(hidden.error(), "nested more than"), "brackets after a quote in a comment are counted");

    // GOAL: P4.77 -- with comments allowed, a `//` comment ended by "\r" or a NUL, then 64 levels, is read;
    //       then 65, or a million, levels is refused for depth without a crash; a NUL inside /* */ never lets
    //       a deeper document through.
    // WHY-THIS-SHAPE: parseJsonDocument() is called directly so the 64-level side is judged on the shared
    //       reader alone, with no scene rule to refuse it first. The /* NUL */ rows assert only a refusal:
    //       nlohmann refuses at that NUL, so no change to the depth count can make them accept (their
    //       control is on the test input).
    // CONTROL: shared/json_document.cpp nestsWithin(), control_batch 2026-11-12 (T28b), each alone, reverted:
    //       kLineEnds made "\n" alone -> red, "FAIL: a // comment ended by \r, then 65 levels, is refused for
    //       depth", its million line and the NUL 65 line; kLineEnds' length 3 made 2 (no NUL) -> red, the NUL 65
    //       and million lines. Test input (control_run): the block-comment row's NUL removed and 65 made 64 -> red,
    //       "FAIL: a NUL in a /* */ comment, then 65 levels, is refused".
    // COVERAGE-ASSERT: the number of documents graded is asserted.
    {
        const auto levels = [](std::size_t n) { return std::string(n, '[') + std::string(n, ']'); };
        const auto read = [](const std::string& text) {
            return wallpaperx::parseJsonDocument(text, "x.json", wallpaperx::JsonComments::Allowed);
        };
        const std::string kDepth = "x.json is nested more than 64 levels deep.";
        int graded = 0;
        for (const auto& [name, opener] : {std::pair<const char*, std::string>{"\\r", std::string("//x\r")},
                                           std::pair<const char*, std::string>{"NUL", std::string("//x\0", 4)}}) {
            const auto ok = read(opener + levels(64));
            check(ok.has_value(), (std::string("a // comment ended by ") + name + ", then 64 levels, is read").c_str());
            if (!ok) std::fprintf(stderr, "  refused: %s\n", ok.error().c_str());
            for (const std::size_t n : {std::size_t{65}, std::size_t{1000000}}) {
                const auto deep = read(opener + levels(n));
                check(!deep && deep.error() == kDepth, (std::string("a // comment ended by ") + name + ", then " +
                                                        std::to_string(n) + " levels, is refused for depth").c_str());
                ++graded;
            }
            ++graded;
        }
        for (const std::size_t n : {std::size_t{65}, std::size_t{1000000}}) {
            const auto deep = read(std::string("/*x\0*/", 6) + levels(n));
            check(!deep, (std::string("a NUL in a /* */ comment, then ") + std::to_string(n) + " levels, is refused").c_str());
            ++graded;
        }
        check(graded == 8, "every comment-and-depth document was graded");
    }
}

// GOAL: the wallpaper-folder opener (manifest::FolderContents) and the assets opener (SceneFiles)
//       refuse the same things -- missing, a link out of the folder, a FIFO, a folder, an unopenable
//       file -- each in its own words.
// WHY-THIS-SHAPE: one folder serves both openers, so a rule changed in the shared
//       openRegularBeneath() shows in both rows at once; each opener's own wording is matched, so one
//       mapping a refusal to the wrong kind fails too.
// CONTROL: shared/wallpaper_manifest.cpp openRegularBeneath's EXDEV case deleted (exdev) -> "FAIL: both
//       openers refuse a link out of the folder, each in its own words"; its default case returning
//       Missing (unopenable) -> "FAIL: both openers refuse an unopenable file, each in its own words".
//       Each restored, and re-run held (T40a) once SceneFiles::find()
//       (backend/daemon/we_compat/scene_files.cpp) did the assets opener's part.
void openers()
{
    const auto files = sceneFiles({{"scene.json", "{}"}}, {{"ok", "fine"}});
    if (!files) return;
    const fs::path dir = g_caseRoot / "assets";
    if (!writeFile(g_caseRoot / "outside", "x") || !writeFile(dir / "locked", "x")) return;
    std::error_code ec;
    fs::create_directory(dir / "sub", ec);
    if (!ec) fs::create_symlink(g_caseRoot / "outside", dir / "out", ec);
    if (!ec && (::mkfifo((dir / "fifo").c_str(), 0600) != 0 || ::chmod((dir / "locked").c_str(), 0) != 0)) {
        ec.assign(errno, std::generic_category());
    }
    UniqueFd dirfd(ec ? -1 : ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (ec || !dirfd) {
        harnessFailure("the opener fixtures could not be made: " + (ec ? ec.message() : std::string(std::strerror(errno))));
        return;
    }
    wallpaperx::manifest::FolderContents folder(dirfd.get());
    struct Row {
        const char* name;
        const char* folderWords;
        const char* sceneWords;
        const char* what;
    };
    const Row rows[] = {
        {"none", "The folder has no none.", "is in neither the package nor the built-in assets", "a missing file"},
        {"out", "out leads outside the wallpaper's folder.", "leads outside the built-in assets folder", "a link out of the folder"},
        {"fifo", "fifo is not a regular file.", "is not a regular file in the built-in assets", "a FIFO"},
        {"sub", "sub is not a regular file.", "is not a regular file in the built-in assets", "a folder"},
        {"locked", "locked cannot be opened: ", "cannot be opened in the built-in assets", "an unopenable file"},
    };
    for (const Row& row : rows) {
        if (std::string_view(row.name) == "locked") {
            if (UniqueFd probe(::open((dir / "locked").c_str(), O_RDONLY | O_CLOEXEC)); probe) {
                wallpaperx::testing::notVerified("the unopenable-file row", "this process can open a mode-000 file");
                continue;
            }
        }
        const auto byFolder = folder.read(row.name, 64);
        const auto byScene = files->read(row.name, 64);
        const bool same = !byFolder && contains(byFolder.error(), row.folderWords) && !byScene &&
                          contains(byScene.error().reason, row.sceneWords);
        const std::string what = std::string("both openers refuse ") + row.what + ", each in its own words";
        check(same, what.c_str());
        if (!same) {
            std::fprintf(stderr, "  folder: %s; scene: %s\n", byFolder ? "read" : byFolder.error().c_str(),
                         byScene ? "read" : byScene.error().reason.c_str());
        }
    }
    ::chmod((dir / "locked").c_str(), 0600);
}

// Lists `folder`; one that cannot be listed is a fault of the host's items, not of the reader.
void listFolder(const fs::path& folder, const std::function<void(const fs::directory_entry&)>& each)
{
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) each(*it);
    if (ec) harnessFailure("could not list " + folder.string() + ": " + ec.message());
}

// GOAL: every scene package among the user's items opens and is described, every image layer with its
//       model and material, but the scenes known_real_items.h lists, which are refused for the reason
//       given there; any other package the reader refuses is the reader's failure, while a file or
//       folder the run cannot open or examine is the host's (a harness fault), and a steamapps folder
//       holding no scene packages is not verified, never a pass or a failure.
// WHY-THIS-SHAPE: the descriptor is opened by the test first (O_NONBLOCK, so a pipe cannot park it),
//       so open(2) failing and Package::open refusing are told apart; the assets folder is opened once,
//       checked, and dup'ed per scene, since an empty descriptor is SceneFiles' "no assets" state.
// CONTROL: backend/daemon/we_compat/scene.cpp blending() refusing "translucent" (real_blend), entry
//       we_scene_real_items -> "FAIL: a real scene is described". Test side, a fake steamapps under the
//       sandbox: a scene.pkg of garbage -> "FAIL: a real scene package opens"; an item folder of mode 0
//       -> "FAIL (harness): could not examine"; the assets folder of mode 0 -> "FAIL (harness): could not
//       open"; no scene items -> "NOT VERIFIED -- the real-item phase" and exit 77. Each restored. For
//       the list, see known_real_items.h: with one scene's row removed, "FAIL: a real scene is described".
// COVERAGE-ASSERT: the scene and layer counts are printed; no scenes is a skip, scenes with no image
//       layer a failure.
void realItems()
{
    const char* root = std::getenv("WALLPAPERX_TEST_STEAMAPPS");
    const fs::path workshop = root ? fs::path(root) / "workshop/content/431960" : fs::path();
    const fs::path assets = root ? fs::path(root) / "common/wallpaper_engine/assets" : fs::path();
    std::error_code ec;
    if (!root || !*root || !fs::is_directory(workshop, ec) || !fs::is_directory(assets, ec)) {
        wallpaperx::testing::notVerified("the real-item phase", "WALLPAPERX_TEST_STEAMAPPS names no steamapps folder with "
                                                                "Wallpaper Engine items and its assets");
        return;
    }
    const UniqueFd assetsFd(::open(assets.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!assetsFd) {
        harnessFailure("could not open " + assets.string() + ": " + std::strerror(errno));
        return;
    }
    int scenes = 0;
    int layers = 0;
    KnownFailures known;
    listFolder(workshop, [&](const fs::directory_entry& item) {
        // Each scene item holds scene.json or gifscene.json in a package of the same stem.
        for (const char* stem : {"scene", "gifscene"}) {
            const fs::path pkg = item.path() / (std::string(stem) + ".pkg");
            std::error_code examined;
            const bool isPackage = fs::is_regular_file(pkg, examined);
            if (examined && examined != std::errc::no_such_file_or_directory && examined != std::errc::not_a_directory) {
                harnessFailure("could not examine " + pkg.string() + ": " + examined.message());
                continue;
            }
            if (!isPackage) continue;
            const int fd = ::open(pkg.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
            if (fd < 0) {
                harnessFailure(pkg.string() + " could not be opened: " + std::strerror(errno));
                continue;
            }
            ++scenes;
            auto package = Package::open(UniqueFd(fd));
            if (!package) std::fprintf(stderr, "  %s: %s\n", pkg.c_str(), package.error().c_str());
            check(package.has_value(), "a real scene package opens");
            if (!package) continue;
            UniqueFd copy(::fcntl(assetsFd.get(), F_DUPFD_CLOEXEC, 0));
            if (!copy) {
                harnessFailure("could not copy the assets folder's descriptor: " + std::string(std::strerror(errno)));
                continue;
            }
            const SceneFiles files(std::move(*package), std::move(copy));
            const auto scene = readScene(files, std::string(stem) + ".json");
            const std::string id = item.path().filename().string();
            known.graded(Refused::Scene, id);
            check(scene || known.holds(Refused::Scene, id, "", scene.error()), "a real scene is described");
            if (!scene) continue;
            for (const SceneObject& object : scene->objects) {
                const auto* image = std::get_if<ImageObject>(&object.content);
                if (image == nullptr) continue;
                ++layers;
                const auto model = scene->models.find(image->model);
                check(model != scene->models.end() && scene->materials.contains(model->second.material),
                      "a real image layer has its model and material");
            }
        }
    });
    std::printf("we_scene_test: real items: %d scenes, %d image layers\n", scenes, layers);
    if (scenes == 0) {
        wallpaperx::testing::notVerified("the real-item phase", "the steamapps folder holds no scene packages");
        return;
    }
    known.checkAllStillFail();
    check(layers > 0, "the real scenes held image layers");
}

void f32(std::string& out, float v) { u32(out, std::bit_cast<std::uint32_t>(v)); }

void u16(std::string& out, std::uint16_t v)
{
    out += char(v & 0xff);
    out += char(v >> 8);
}

enum class MdlPart { Bones, Attachment, Animation, Unknown };

// A made-up skinned puppet (docs/phase4/spec_models.md, MDLV0013, 52-byte vertices): one 1000-unit square on bone 1, a child
// of bone 0; attachment "A" on bone 1; animation 5 of one frame. `parts` are its sections in file order. `flatBone` gives
// bone 1 a place at rest whose 3x3 is all zeros, which has no inverse.
std::string puppetMesh(const std::vector<MdlPart>& parts, bool flatBone = false)
{
    const auto matrix = [](std::string& to, float scale) {
        for (int i = 0; i < 16; ++i) f32(to, i == 15 ? 1.f : (i % 5 == 0 ? scale : 0.f));
    };
    std::string out = "MDLV0013";
    out += '\0';
    for (const std::uint32_t head : {0x01800009u, 1u, 1u}) u32(out, head);
    out += "m";
    out += '\0';
    u32(out, 0);
    std::string vertices;
    for (const auto& [x, y] : {std::pair{-1.f, -1.f}, std::pair{1.f, -1.f}, std::pair{1.f, 1.f}, std::pair{-1.f, 1.f}}) {
        for (const float n : {x * 500, y * 500, 0.f}) f32(vertices, n);
        for (const std::uint32_t bone : {1u, 0u, 0u, 0u}) u32(vertices, bone);
        for (const float w : {1.f, 0.f, 0.f, 0.f}) f32(vertices, w);
        for (const float n : {(x + 1) / 2, (1 - y) / 2}) f32(vertices, n);
    }
    u32(out, std::uint32_t(vertices.size()));
    out += vertices;
    u32(out, 12);
    for (const std::uint16_t index : {0, 1, 2, 0, 2, 3}) u16(out, index);
    for (const MdlPart part : parts) {
        std::string body;
        const char* tag = "MDXX0001";
        switch (part) {
        case MdlPart::Bones:
            tag = "MDLS0001";
            u32(body, 2);
            for (const int bone : {0, 1}) {
                body += '\0';
                u32(body, 1);
                u32(body, std::uint32_t(bone - 1));
                u32(body, 64);
                matrix(body, bone == 1 && flatBone ? 0.f : 1.f);
                body += '\0';
            }
            break;
        case MdlPart::Attachment:
            tag = "MDAT0001";
            u16(body, 1);
            u16(body, 1);
            body += "A";
            body += '\0';
            matrix(body, 1);
            break;
        case MdlPart::Animation:
            tag = "MDLA0001";
            for (const std::uint32_t n : {1u, 5u, 0u}) u32(body, n);
            body += std::string("a\0loop\0", 7);
            f32(body, 30);
            for (const std::uint32_t n : {1u, 0u, 2u}) u32(body, n);
            for (int track = 0; track < 2; ++track) {
                u32(body, 0);
                u32(body, 2 * 36);
                for (int key = 0; key < 2; ++key) {
                    for (const float n : {0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f}) f32(body, n);
                }
            }
            u32(body, 0);
            break;
        case MdlPart::Unknown: u32(body, 0); break;
        }
        out += tag;
        out += '\0';
        u32(out, std::uint32_t(out.size() + 4 + body.size()));
        out += body;
    }
    return out;
}

// Each Puppet entry notDrawn() gives `id`, its words.
std::vector<std::string> puppetEntries(const Scene& scene, std::int64_t id)
{
    std::vector<std::string> out;
    for (const NotDrawn& item : notDrawn(scene)) {
        if (item.kind == NotDrawn::Kind::Puppet && item.object == id) out.push_back(item.what);
    }
    return out;
}

// GOAL (P4.512): a puppet that cannot be drawn (missing, a repeated skeleton, a rest pose with no inverse) never refuses the
//       scene: its layer (20), one pinned to its attachment (21) and one hanging from that (22) are hidden, each listed with
//       exactly one reason; one with its sections out of order is read whole, and an unknown section is listed, not refused.
// WHY-THIS-SHAPE: each case is asserted through notDrawn() and hiddenByPuppet() both, the second being what the renderer's
//       canShow() asks before drawing, so the listing and the drawing cannot disagree unseen. Exact entry lists, not
//       "contains": the contract is one entry an object, and a second, contradicting entry is the defect to catch.
// CONTROL: control_batch.sh 2026-12-19 (T66a), each held, restored green, --phase puppets; the four r_ again 2026-12-30 (T89b).
//       backend/daemon/we_compat/scene.cpp hiddenByPuppet(): own puppet not asked (h_own) -> "FAIL: a layer whose puppet has
//       a missing file is hidden ..."; attachment pin not followed (h_pinned) -> "FAIL: a layer pinned to a puppet with a
//       missing file ...". backend/daemon/we_compat/puppet.cpp: MDLA read before MDLS refused (r_order) -> "FAIL: a puppet
//       with its animations and attachment before its skeleton is read whole ..."; unknown section not listed (r_unknown) ->
//       "FAIL: a puppet with a section of an unknown kind is listed ..."; repeat not refused (r_repeat) and singular rest
//       pose taken as is (r_singular) -> "FAIL: a layer whose puppet has a repeated skeleton / a rest pose with no inverse
//       is hidden ...".
void puppets()
{
    const auto scene = [](std::optional<std::string> mdl) {
        Json out = baseScene();
        out["objects"].push_back(fixture(R"({"id": 20, "image": "models/puppet.json", "origin": "960 540 0", "size": "1000 1000"})"));
        out["objects"].push_back(fixture(R"({"id": 21, "image": "models/bg.json", "parent": 20, "attachment": "A", "size": "10 10"})"));
        out["objects"].push_back(fixture(R"({"id": 22, "image": "models/bg.json", "parent": 21, "size": "10 10"})"));
        Files files = {{"models/puppet.json", R"({"material": "materials/bg.json", "puppet": "models/p.mdl"})"}};
        if (mdl) files.emplace_back("models/p.mdl", *mdl);
        return readFrom(out, files);
    };
    const auto objectOf = [](const Scene& read, std::int64_t id) { return std::ranges::find(read.objects, id, &SceneObject::id); };
    const std::vector<MdlPart> normal = {MdlPart::Bones, MdlPart::Attachment, MdlPart::Animation};
    struct Drawn {
        const char* what;
        std::vector<MdlPart> parts;
        std::vector<std::string> listed;
    };
    for (const Drawn& c : {Drawn{"in the usual order", normal, {}},
                           Drawn{"with its animations and attachment before its skeleton",
                                 {MdlPart::Animation, MdlPart::Attachment, MdlPart::Bones}, {}},
                           Drawn{"with a section of an unknown kind",
                                 {MdlPart::Bones, MdlPart::Unknown, MdlPart::Attachment, MdlPart::Animation},
                                 {"models/p.mdl (its section MDXX0001)"}}}) {
        const auto read = scene(puppetMesh(c.parts));
        if (!read) {
            check(false, std::format("a scene whose puppet is {} is read", c.what).c_str());
            std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
            continue;
        }
        const auto found = read->puppets.find("models/p.mdl");
        const Puppet* puppet = found != read->puppets.end() && found->second ? found->second->get() : nullptr;
        check(puppet && puppet->bones.size() == 2 && puppet->bones[1].parent == 0 && puppet->attachment("A") &&
                  puppet->attachment("A")->bone == 1 && puppet->animation(5) && puppet->animation(5)->keys.size() == 4,
              std::format("a puppet {} is read whole: two bones, its attachment and its animation", c.what).c_str());
        if (found != read->puppets.end() && !found->second) std::fprintf(stderr, "  not read: %s\n", found->second.error().c_str());
        bool shown = true;
        for (const std::int64_t id : {20, 21, 22}) shown = shown && !hiddenByPuppet(*read, *objectOf(*read, id));
        check(shown, std::format("a puppet {} is drawn with what is pinned to it", c.what).c_str());
        const auto entries = puppetEntries(*read, 20);
        const bool listedRight = entries == c.listed && puppetEntries(*read, 21).empty() && puppetEntries(*read, 22).empty();
        check(listedRight, std::format("a puppet {} is listed for what it leaves out and nothing else", c.what).c_str());
        if (!listedRight) std::fprintf(stderr, "  listed: %s\n", listed(*read).c_str());
    }

    struct Hidden {
        const char* what;
        std::optional<std::string> mdl;
        const char* reason;
    };
    for (const Hidden& c : {Hidden{"a missing file", std::nullopt, "models/p.mdl"},
                            Hidden{"a repeated skeleton", puppetMesh({MdlPart::Bones, MdlPart::Bones, MdlPart::Attachment}),
                                   "it has two MDLS sections"},
                            Hidden{"a rest pose with no inverse", puppetMesh(normal, true),
                                   "bone 1's place at rest cannot be undone"}}) {
        const auto read = scene(c.mdl);
        if (!read) {
            check(false, std::format("a scene whose puppet has {} is read, not refused", c.what).c_str());
            std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
            continue;
        }
        const auto own = puppetEntries(*read, 20);
        const auto why = hiddenByPuppet(*read, *objectOf(*read, 20));
        const bool ownRight = own.size() == 1 && contains(own[0], c.reason) && why && *why == own[0];
        check(ownRight, std::format("a layer whose puppet has {} is hidden and listed once with why", c.what).c_str());
        bool pinnedRight = true;
        for (const std::int64_t id : {21, 22}) {
            const auto hidden = hiddenByPuppet(*read, *objectOf(*read, id));
            pinnedRight = pinnedRight && puppetEntries(*read, id) == std::vector<std::string>{"models/p.mdl (attachment A)"} && hidden &&
                          *hidden == "models/p.mdl (attachment A)";
        }
        check(pinnedRight, std::format("a layer pinned to a puppet with {}, and one hanging from it, are hidden and listed once each",
                                       c.what).c_str());
        if (!ownRight || !pinnedRight) std::fprintf(stderr, "  listed: %s\n", listed(*read).c_str());
    }
}

// The scene of one puppet (layer 20), with `general` as members of its general settings.
std::expected<Scene, std::string> readPuppetScene(const std::string& mdl, const Json& general = Json::object())
{
    Json out = baseScene();
    for (const auto& [key, value] : general.items()) out["general"][key] = value;
    out["objects"].push_back(fixture(R"({"id": 20, "image": "models/puppet.json", "origin": "960 540 0", "size": "1000 1000"})"));
    return readFrom(out, {{"models/puppet.json", R"({"material": "materials/bg.json", "puppet": "models/p.mdl"})"}, {"models/p.mdl", mdl}});
}

// GOAL (P4.752): what follows a puppet's last animation costs nothing, damaged or missing; events between two animations are passed over; those that do not read hide the puppet and
//       name the animation they follow; animations of a version not read hide it too, but not where there are none.
// WHY-THIS-SHAPE: the damage follows the second of three, so a reader that goes on by guessing names the third, or none. The animation after the events has a rate of its own, by which it is
//       seen to be read from its right place.
// CONTROL: control_batch.sh 2026-12-30 (T89b), each restored green, --phase puppetAnimations, backend/daemon/we_compat/puppet.cpp animations(): what follows the last read too (m_last) -> "FAIL: a puppet with damage after its last animation is read whole" and "... nothing
//       after ..."; events not passed over (m_events) -> "... events between two animations is read whole"; going on from those that do not read (m_guess) -> "... events that do not read between two animations is hidden and listed with the one at fault"; the version
//       asked before there is an animation (m_empty) -> "... a list without animations, of a version not read is read whole", not at all (m_version) -> "... an animation of a version not read is hidden ...". All again 2027-01-01, T93c.
void puppetAnimations()
{
    using namespace wallpaperx::testing::puppet_file;
    const auto still = [](std::uint32_t id, float fps, std::string after = std::string(4, '\0')) {
        MdlAnimation out = turning(id, fps, 1, [](std::uint32_t) { return 0.f; });
        out.after = std::move(after);
        return out;
    };
    std::string events;
    for (const std::uint32_t n : {2u, 0u}) wallpaperx::testing::we_item::u32(events, n);
    events += std::string("{\"name\": \"a\"}\0", 14) + std::string("\0\0\x80\x3f{}\0", 7);
    const std::string damage = "\xff\xff\xff\x7f";
    const MdlForm unread{.animations = "MDLA0009", .always = true};
    struct Row {
        const char* what;
        std::vector<MdlAnimation> animations;
        MdlForm form;
        // Of the last animation, where it is read whole.
        float fps;
        // Why it is not, else.
        const char* reason;
    };
    for (const Row& c : {Row{"damage after its last animation", {still(5, 30), still(6, 4, damage)}, {}, 4, nullptr},
                         Row{"nothing after its last animation", {still(5, 30), still(6, 4, "")}, {}, 4, nullptr},
                         Row{"events between two animations", {still(5, 30, events), still(6, 4)}, {}, 4, nullptr},
                         Row{"events that do not read between two animations", {still(5, 30), still(6, 30, damage), still(7, 30)}, {}, 0, "animation 1 has events that do not read"},
                         Row{"a list without animations, of a version not read", {}, unread, 0, nullptr},
                         Row{"an animation of a version not read", {still(5, 30)}, unread, 0, "its animations are of version 9"}}) {
        const auto read = readPuppetScene(puppetFile(kFigureBones, figureSquares(), c.animations, {}, c.form));
        if (!read) {
            check(false, std::format("a scene whose puppet has {} is read", c.what).c_str());
            continue;
        }
        const auto entries = puppetEntries(*read, 20);
        bool ok = false;
        if (c.reason != nullptr) {
            ok = entries.size() == 1 && contains(entries[0], c.reason);
        } else {
            const auto& puppet = read->puppets.at("models/p.mdl");
            ok = entries.empty() && puppet && (*puppet)->animations.size() == c.animations.size() &&
                 (c.animations.empty() || ((*puppet)->animation(6) && (*puppet)->animation(6)->fps == c.fps));
        }
        check(ok, std::format("a puppet with {} is {}", c.what, c.reason ? "hidden and listed with the one at fault" : "read whole").c_str());
        if (!ok) std::fprintf(stderr, "  listed: %s\n", listed(*read).c_str());
    }
}

// GOAL (P4.754): gravity and wind that do not read are told of where a rope hangs in them and nowhere else; the numbers of the camera parallax likewise, wherever it may be on.
// WHY-THIS-SHAPE: the exact members told of. The same unreadable ones stand beside a puppet whose hair swings but has no rope, so that nothing else is what makes them silent, and readable ones beside the
//       rope, so that a member is not told of for being there.
// CONTROL: control_batch.sh 2026-12-30 (T89b), each restored green, --phase sceneAir, backend/daemon/we_compat/scene.cpp: readWhere() telling wherever it is (a_always) -> "FAIL: gravity and wind that do not read, with hair but no rope: nothing is told of" and "... parallax ..., with it off: ...", telling of what it read
//       (a_there) -> "... that read, with a rope: nothing is told of"; ropes taken for none (a_rope) -> "... that do not read, with a rope: each is told of"; the parallax numbers never read (a_shift) -> "... with it on: each is told of",
//       or by its written switch alone (a_setting) -> "... with a setting that may turn it on: ...".
void sceneAir()
{
    using namespace wallpaperx::testing::puppet_file;
    const auto figure = [](const std::string& settings) {
        std::vector<MdlBone> bones = kFigureBones;
        bones.push_back({1, {5, 0}, {}, settings});
        return puppetFile(bones, figureSquares(), {}, {});
    };
    const std::string rope = figure(R"({"ik": true, "ikcp": true, "ikd": 2, "m": 20, "rf": 10})"), hair = figure(R"({"se": true, "r": true, "rs": 40, "rf": 4})");
    const Json broken = fixture(R"({"gravitydirection": "down", "gravitystrength": "strong", "windenabled": "maybe", "winddirection": 5, "windstrength": "strong"})");
    const Json sound = fixture(R"({"gravitydirection": "0 -1 0", "gravitystrength": 1, "windenabled": true, "winddirection": "1 0 0", "windstrength": 2})");
    const auto shifting = [](const char* on) {
        Json out = fixture(R"({"cameraparallaxamount": "much", "cameraparallaxdelay": "long", "cameraparallaxmouseinfluence": "some"})");
        out["cameraparallax"] = fixture(on);
        return out;
    };
    const std::string air = "gravitydirection gravitystrength windenabled winddirection windstrength", shift = "cameraparallaxamount cameraparallaxdelay cameraparallaxmouseinfluence";
    struct Row {
        const char* what;
        const std::string& mdl;
        Json general;
        std::string told;
    };
    for (const Row& c : {Row{"gravity and wind that do not read, with a rope", rope, broken, air}, Row{"gravity and wind that do not read, with hair but no rope", hair, broken, ""},
                         Row{"gravity and wind that read, with a rope", rope, sound, ""}, Row{"parallax numbers that do not read, with it on", hair, shifting("true"), shift},
                         Row{"parallax numbers that do not read, with it off", hair, shifting("false"), ""},
                         Row{"parallax numbers that do not read, with a setting that may turn it on", hair, shifting(R"({"user": "moves", "value": false})"), shift}}) {
        const auto read = readPuppetScene(c.mdl, c.general);
        if (!read) {
            check(false, std::format("a scene with {} is read", c.what).c_str());
            std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
            continue;
        }
        std::set<std::string> told, want;
        for (const Unmet& entry : read->unmet.entries()) {
            if (entry.what.starts_with("scene ")) told.insert(entry.what.substr(6));
        }
        std::istringstream words(c.told);
        for (std::string word; words >> word;) want.insert(word);
        check(told == want, std::format("{}: {}", c.what, c.told.empty() ? "nothing is told of" : "each is told of").c_str());
        if (told != want) for (const std::string& each : told) std::fprintf(stderr, "  told of: %s\n", each.c_str());
    }
}

// GOAL (P4.530): a scene draws a particle layer without what is not known of it and says what, once for the layer; a system that is not
//       drawn -- by a renderer not known, a child not read -- is listed with its reason, and costs neither its parent nor the scene; a child
//       other particles set off, a rope and one whose material bends the picture behind it are drawn. A layer value for a point nothing starts from is not listed.
// WHY-THIS-SHAPE: the exact list of a whole scene, so an entry too many fails as one missing does.
// CONTROL: control_batch.sh 2026-12-21 (T70a), --phase ^particles$, each restored green, backend/daemon/we_compat/scene.cpp:
//       hiddenByMaterial() hiding a material with REFRACT (s_refract, T71a) -> "FAIL: a system that bends the picture behind it is drawn";
//       particle_reader.cpp not knowing a rope (r_rope, T72a) -> "FAIL: a rope is drawn", settle() not hiding for a renderer not known (r_beam, T72a) -> "FAIL: a system of a renderer not known is not drawn";
//       what the layer writes told for each of its systems (s_each, T71a) -> "FAIL: what of the particles is not drawn is listed: ...";
//       particle_reader.cpp not knowing one set off at a death (s_death, T73a) -> "FAIL: a child other particles set off is read with its parent";
//       particles() not reading a system's children (s_children) -> "FAIL: a child is read with its parent"; systemsOf() not asking
//       what it told already (s_twice), and unusedOverride() listing the instance members the daemon applies, a control point among them (s_point2, T70c) -> "FAIL: what of the particles is not drawn is listed: ...".
void particles()
{
    const std::string head = R"({"maxcount": 10, "emitter": [{"name": "sphererandom"}], )";
    const std::string sprite = R"("renderer": [{"name": "sprite"}], )";
    const Files files = {
        {"materials/dot.json", R"({"passes": [{"shader": "genericparticle", "blending": "additive", "textures": ["dot"]}]})"},
        {"materials/bend.json", R"({"passes": [{"shader": "genericparticle", "textures": ["dot"], "combos": {"REFRACT": 1}}]})"},
        {"particles/fog.json", head + sprite + R"("material": "materials/dot.json", "operator": [{"name": "shimmer"}, {"name": "movement"}],
            "children": [{"name": "particles/spark.json"}, {"name": "particles/spark.json"}, {"name": "particles/gone.json"},
                         {"name": "particles/splash.json", "type": "eventdeath"}]})"},
        {"particles/spark.json", head + sprite + R"("material": "materials/dot.json", "operator": [{"name": "turbulence", "speedmax": 1}, {"name": "sway"}]})"},
        {"particles/splash.json", head + sprite + R"("material": "materials/dot.json"})"},
        {"particles/rope.json", head + R"("renderer": [{"name": "rope"}], "material": "materials/dot.json"})"},
        {"particles/beam.json", head + R"("renderer": [{"name": "beam"}], "material": "materials/dot.json"})"},
        {"particles/heat.json", head + sprite + R"("material": "materials/bend.json"})"},
    };
    Json scene = baseScene();
    scene["objects"][0].erase("effects");
    scene["objects"].push_back(fixture(R"({"id": 2, "particle": "particles/fog.json",
        "instanceoverride": {"id": 7, "alpha": 0.5, "count": 2, "controlpoint3": "10 0 0", "shine": 0, "glimmer": 2}})"));
    scene["objects"].push_back(fixture(R"({"id": 3, "particle": "particles/rope.json"})"));
    scene["objects"].push_back(fixture(R"({"id": 4, "particle": "particles/heat.json"})"));
    scene["objects"].push_back(fixture(R"({"id": 5, "particle": "particles/beam.json"})"));
    const auto read = readFrom(scene, files);
    check(read.has_value(), "a scene with particles that are not all drawn is read");
    if (!read) {
        std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
        return;
    }
    const auto shows = [&](const char* file) {
        const auto found = read->particles.find(file);
        return found != read->particles.end() && found->second && (*found->second)->shown();
    };
    check(shows("particles/fog.json"), "a particle layer is drawn without what is not known of it");
    check(shows("particles/spark.json"), "a child is read with its parent");
    check(shows("particles/splash.json"), "a child other particles set off is read with its parent");
    check(shows("particles/rope.json"), "a rope is drawn");
    check(!shows("particles/beam.json"), "a system of a renderer not known is not drawn");
    check(shows("particles/heat.json"), "a system that bends the picture behind it is drawn");
    const std::string what = listed(*read);
    check(what == "particle-motion:\"particles/fog.json\" (shimmer);"
                  "particle-motion:\"particles/spark.json\" (sway);"
                  "particles:\"particles/gone.json\": \"particles/gone.json\" is in neither the package nor the built-in assets.;"
                  "particle-motion:\"particles/fog.json\" (the layer's \"glimmer\");"
                  "particles:\"particles/beam.json\": its beam renderer;",
          ("what of the particles is not drawn is listed: " + what).c_str());
}

// GOAL (P4.531): particle files never cost a scene what it had: they are read after everything else, so with more of them than the 32 MiB a
//       scene may read its puppet still loads and only the particles past it are listed; and a puppet past the 32 MiB is hidden and
//       listed instead of the scene being refused.
// WHY-THIS-SHAPE: the particle layers stand before the puppet in the scene, and are 40 files of 1 MiB: read in the scene's order, or
//       just before the puppet, they leave it no room.
// CONTROL: control_batch.sh 2026-12-21 (T70a), --phase particleBudget, each restored green, backend/daemon/we_compat/scene.cpp: the
//       particles read before the puppets (s_first) -> "FAIL: with particle files past the reading limit the puppet loads"; a puppet
//       past the limit refusing the scene (s_refuses) -> "FAIL: a puppet past the reading limit does not cost the scene".
void particleBudget()
{
    const auto padded = [](std::string text, std::size_t size) {
        text.append(size > text.size() ? size - text.size() : 0, ' ');
        return text;
    };
    const Json puppetLayer = fixture(R"({"id": 20, "image": "models/puppet.json", "origin": "960 540 0", "size": "1000 1000"})");
    const std::string mesh = puppetMesh({MdlPart::Bones, MdlPart::Attachment, MdlPart::Animation});
    const std::pair<std::string, std::string> puppetModel = {"models/puppet.json", R"({"material": "materials/bg.json", "puppet": "models/p.mdl"})"};
    {
        const std::string system = R"({"maxcount": 10, "emitter": [{"name": "sphererandom"}], "material": "materials/bg.json"})";
        Json scene = baseScene();
        Files files = {puppetModel, {"models/p.mdl", mesh}};
        for (int i = 0; i < 40; ++i) {
            const std::string name = std::format("particles/{}.json", i);
            scene["objects"].push_back(Json{{"id", 100 + i}, {"particle", name}});
            files.emplace_back(name, padded(system, kMaxScenePartBytes));
        }
        scene["objects"].push_back(puppetLayer);
        // Were the particles read first, 31 of them would leave the puppet one byte too few.
        const std::size_t others = kParts[0].second.size() + kParts[1].second.size() + puppetModel.second.size();
        const auto read = readText(padded(scene.dump(), kMaxScenePartBytes - others - mesh.size() + 1), files);
        check(read.has_value(), "a scene whose particle files pass the reading limit is read");
        if (!read) {
            std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
        } else {
            const auto found = read->puppets.find("models/p.mdl");
            check(found != read->puppets.end() && found->second.has_value(), "with particle files past the reading limit the puppet loads");
            const auto entries = notDrawn(*read);
            const auto past = std::ranges::count_if(entries, [](const NotDrawn& item) {
                return item.kind == NotDrawn::Kind::Particles && contains(item.what, "more than 32 MiB");
            });
            check(past == 10, std::format("the 10 particle files past the reading limit are listed, not {}", past).c_str());
        }
    }
    Json scene = baseScene();
    scene["objects"].push_back(puppetLayer);
    Files files = {puppetModel, {"models/p.mdl", padded(mesh, kMaxPuppetBytes)}};
    for (int i = 0; i < 20; ++i) {
        const std::string name = std::format("models/big{}.json", i);
        scene["objects"].push_back(Json{{"id", 100 + i}, {"image", name}});
        files.emplace_back(name, padded(R"({"material": "materials/bg.json"})", kMaxScenePartBytes));
    }
    const auto read = readFrom(scene, files);
    check(read.has_value(), "a puppet past the reading limit does not cost the scene");
    if (!read) {
        std::fprintf(stderr, "  refused: %s\n", read.error().c_str());
        return;
    }
    const auto layer = std::ranges::find(read->objects, std::int64_t(20), &SceneObject::id);
    const auto entries = puppetEntries(*read, 20);
    check(layer != read->objects.end() && hiddenByPuppet(*read, *layer) && entries.size() == 1 && contains(entries[0], "more than 32 MiB"),
          "a puppet past the reading limit is hidden and listed once with why");
}

// GOAL (P4.589): what of a layer's children is not drawn as its files say is listed: a restart in a place not supported as "a child's flags 2" of the parent's file, a child that goes by particles that would be misplaced,
//       and what a system not seen itself leaves out where something seen goes by it. A child drawn as its files say lists nothing, nor does what no one can see.
// WHY-THIS-SHAPE: the exact list of a whole scene for each case, so an entry too many fails as one missing does; each form left out stands beside the nearest one that is drawn: the same flag
//       in its simple place, the same parent well placed, the same unseen system with nothing that goes by it.
// CONTROL: control_batch.sh 2026-12-23 (T73b), --phase childLists, each restored green. backend/daemon/we_compat/particle_reader.cpp place(): no restart said
//       to be left out (l_restart) -> "FAIL: list: a restart of a child that is set off", every one said to be (l_simple) -> "FAIL: list: a restart in its
//       simple form", one with a child of its own taken for supported (l_deep) -> "FAIL: list: a restart of a child with a child"; placedParticles() taking
//       no particles for misplaced (l_led) -> "FAIL: list: a child by misplaced particles", or their children for there (l_set) -> "FAIL: list: a child set
//       off by misplaced particles"; child() not knowing one that follows (l_kind) -> "FAIL: list: a child of every kind drawn as its files say".
//       backend/daemon/we_compat/scene.cpp notDrawn() listing the parts of systems drawn alone (l_unseen, l_unseen_led) -> "FAIL: list: what an unseen system
//       leaves out, with a child set off" and "... by its points", or of every one (l_all) -> "... nothing going by it".
void childLists()
{
    const auto file = [](const std::string& more, const std::string& children = "", bool seen = true, const std::string& emitter = "") {
        return std::format(R"({{"maxcount": 10, "material": "materials/dot.json", "emitter": [{{"name": "sphererandom"{}}}], "renderer": [{}]{}, "children": [{}]}})", emitter,
                           seen ? R"({"name": "sprite"})" : "", more, children);
    };
    const std::string periods = R"(, "flags": 4, "minperiodicdelay": 1, "maxperiodicdelay": 1, "minperiodicduration": 1, "maxperiodicduration": 1)";
    const std::string leaves = R"(, "operator": [{"name": "shimmer"}])", led = R"({"name": "particles/a.json", "flags": 1, "controlpointstartindex": 1})";
    const auto child = [](const std::string& type, int flags = 0) { return std::format(R"({{"name": "particles/a.json", "type": "{}", "flags": {}}})", type, flags); };
    const std::string byPoint = R"(, "operator": [{"name": "controlpointattract", "controlpoint": 1, "scale": 10}])";
    struct Case {
        const char* name;
        std::string top;
        std::string a;
        std::string want;
    };
    const Case cases[] = {
        {"a child of every kind drawn as its files say", file("", child("static") + ", " + child("eventspawn") + ", " + child("eventdeath") + ", " + child("eventfollow") + ", " + led), file(byPoint), ""},
        {"a restart in its simple form", file("", child("static", 2), true, periods), file(""), ""},
        {"a restart of a child that is set off", file("", child("eventspawn", 2), true, periods), file(""), "particle-motion:\"particles/top.json\" (a child's flags 2);"},
        {"a restart of a child with a child", file("", child("static", 2), true, periods), file("", R"({"name": "particles/b.json"})"), "particle-motion:\"particles/top.json\" (a child's flags 2);"},
        {"a child by misplaced particles", file(R"(, "initializer": [{"name": "mapsequencenotknown"}])", led), file(byPoint),
         "particles:\"particles/top.json\": its mapsequencenotknown initializer;particles:\"particles/a.json\": the particles it goes by are not run;"},
        {"a child set off by misplaced particles", file(R"(, "initializer": [{"name": "mapsequencenotknown"}])", child("eventspawn")), file(""),
         "particles:\"particles/top.json\": its mapsequencenotknown initializer;particles:\"particles/a.json\": the particles that set it off are not run;"},
        {"what an unseen system leaves out, with a child set off", file(leaves, child("eventspawn"), false), file(""), "particle-motion:\"particles/top.json\" (shimmer);"},
        {"what an unseen system leaves out, with a child by its points", file(leaves, led, false), file(byPoint), "particle-motion:\"particles/top.json\" (shimmer);"},
        {"what an unseen system leaves out, nothing going by it", file(leaves, child("static"), false), file(""), ""},
    };
    for (const Case& each : cases) {
        Json scene = baseScene();
        scene["objects"][0].erase("effects");
        scene["objects"].push_back(fixture(R"({"id": 2, "particle": "particles/top.json"})"));
        const auto read = readFrom(scene, {{"materials/dot.json", R"({"passes": [{"shader": "genericparticle", "blending": "additive", "textures": ["dot"]}]})"},
                                           {"particles/top.json", each.top}, {"particles/a.json", each.a}, {"particles/b.json", file("")}});
        const std::string got = read ? listed(*read) : "refused: " + read.error();
        check(got == each.want, (std::string("list: ") + each.name).c_str());
        if (got != each.want) std::fprintf(stderr, "  got %s\n", got.c_str());
    }
}

// GOAL (P4.607): of colours, linked values, flocks and walls only what is not supported is listed for the user: every word of the documentation's that is supported lists nothing; an input, output, wave or operation that is not known, a sound
//       key, a colour of a list that follows a setting, a lifetime without its clamp and noise past the limit are listed by name; what is not known of a control point only where the wall goes by it. collisionmodelstatic is
//       listed still, and the five modules that go by another layer are not.
// WHY-THIS-SHAPE: the exact list of a whole scene for each case, so an entry too many fails as one missing does.
// CONTROL: control_batch.sh 2026-12-23 (T74b), --phase linkedLists, each restored green, backend/daemon/we_compat/particle_reader.cpp: remapped() not knowing an input (i_input), an output (i_output) or a wave (i_wave) -> "FAIL: list: every
//       input", "... every output, flock and wall" and "... every operation, wave and component"; passing over what it does not know (i_unknown; one word alone: i_unknown_output, _wave, _operation) -> "FAIL: list: an input not known" and the three after it; not telling of its unread keys (i_sound) -> "... a sound key", of the clamp
//       (i_clamp) -> "... a lifetime whose clamp is off", of its noise (i_noise) -> "... noise past the limit"; palette() not telling of a setting (i_setting) -> "... a colour that follows a setting"; wall() asking for its point always (i_point) -> "... a wall's unused
//       control point", points() never telling (i_point_used) -> "... a wall's control point"; passing over collisionmodelstatic (i_collisionmodelstatic) -> "FAIL: list: collisionmodelstatic"; not knowing one of the five (i_path_ and its name,
//       T75a) -> "FAIL: list: the modules that go by another layer".
void linkedLists()
{
    const auto file = [](const std::string& initializers, const std::string& operators, const std::string& rest = "", const std::string& emitter = "") {
        return std::format(R"({{"maxcount": 10, "material": "materials/dot.json", "emitter": [{{"name": "sphererandom"}}{}], "initializer": [{}], "operator": [{}], "renderer": [{{"name": "sprite"}}]{}}})", emitter,
                           initializers, operators, rest);
    };
    const auto remaps = [](const std::string& name, const char* key, std::initializer_list<const char*> words, const std::string& more = "") {
        std::string out;
        for (const char* word : words) out += std::format(R"({}{{"name": "{}", "{}": "{}"{}}})", out.empty() ? "" : ", ", name, key, word, more);
        return out;
    };
    const auto one = [](const std::string& body) { return R"({"name": "remapvalue", )" + body + "}"; };
    const std::string walls = R"({"name": "movement"}, {"name": "boids", "neighborthreshold": 50, "separationthreshold": 9, "separationfactor": 2, "cohesionfactor": 2, "alignmentfactor": 2, "maxspeed": 90, "flags": 1},
        {"name": "collisionplane", "plane": "0 1 0", "distance": 5, "collisionbehavior": "slide", "flags": 13, "controlpoint": 1}, {"name": "collisionquad", "origin": "0 1 0", "plane": "0 1 0", "forward": "0 0 1",
        "size": "9 9", "collisionbehavior": "stop"}, {"name": "collisionsphere", "origin": "0 1 0", "radius": 9, "bouncefactor": 0.2}, {"name": "collisionbounds", "collisionbehavior": "delete"}, )";
    const std::string colors = R"({"name": "colorlist", "colors": ["1 0 0", "0 1 0"], "huenoise": 0.1, "saturationnoise": 0.1, "valuenoise": 0.1})";
    const std::string hues = R"({"name": "hsvcolorrandom", "huemin": 0.1, "huemax": 0.5, "huesteps": 3, "saturationmin": 0.1, "saturationmax": 1, "valuemin": 0.1, "valuemax": 1}, )";
    const std::string ranges = R"(, "inputrangemin": 1, "inputrangemax": 5, "outputrangemin": "1 1 1", "outputrangemax": 5, "inputcontrolpoint0": 1, "inputcontrolpoint1": 2, "outputcontrolpoint": 1, "flags": 3)";
    const auto motion = [](const std::string& what) { return "particle-motion:\"particles/top.json\" (" + what + ");"; };
    const std::string layered = R"("transformfunction": "fbmnoise", "transformoctaves": 5)", shimmers = R"(, "controlpoint": [{"id": 1, "shimmer": 1}])";
    struct Case {
        const char* name;
        std::string top;
        std::string want;
    };
    const Case cases[] = {
        {"every input", file(hues + remaps("remapinitialvalue", "input", {"lifetime", "timeofday", "runtime", "particlesystemtime", "speed", "size", "opacity", "color", "position", "velocity", "rotation", "angularvelocity",
                                                                          "controlpoint", "distancetocontrolpoint", "distancebetweencontrolpoints"}, ranges), ""), ""},
        {"every output, flock and wall", file(colors + R"(, {"name": "remapinitialvalue", "output": "lifetime"})",
                                              walls + remaps("remapvalue", "output", {"size", "opacity", "color", "position", "velocity", "speed", "rotation", "angularvelocity", "distancetocontrolpoint"}, ranges)), ""},
        {"every operation, wave and component", file(remaps("remapinitialvalue", "inputcomponent", {"all", "x", "y", "z", "sum", "average", "max", "min"}) + ", " + remaps("remapinitialvalue", "outputcomponent", {"all", "x", "y", "z"}),
                                                     remaps("remapvalue", "operation", {"assign", "multiply", "add", "subtract"}) + ", " +
                                                         remaps("remapvalue", "transformfunction", {"none", "sine", "square", "saw", "triangle", "simplexnoise", "fbmnoise"}, R"(, "transforminputscale": 2, "transformoctaves": 3)")), ""},
        {"an input not known", file("", one(R"("input": "moonphase")")), motion("remapvalue's input moonphase")},
        {"an output not known", file("", one(R"("output": "glimmer")")), motion("remapvalue's output glimmer")},
        {"a wave not known", file("", one(R"("transformfunction": "ripple")")), motion("remapvalue's transformfunction ripple")},
        {"an operation not known", file("", one(R"("operation": "divide")")), motion("remapvalue's operation divide")},
        {"a sound key", file("", one(R"("audioprocessingmode": 3)")), motion("remapvalue's audioprocessingmode")},
        {"a colour that follows a setting", file(R"({"name": "colorlist", "colors": ["1 0 0", {"user": "tint", "value": "0 1 0"}]})", ""), motion("colorlist's changing colors")},
        {"a lifetime whose clamp is off", file(R"({"name": "remapinitialvalue", "output": "lifetime", "flags": 0})", ""), motion("remapinitialvalue's lifetime past its input range")},
        {"noise past the limit", file("", one(layered) + ", " + one(layered) + ", " + one(R"("output": "opacity")")), motion("the noise of another remapvalue")},
        {"a wall's unused control point", file("", R"({"name": "collisionplane", "controlpoint": 1})", shimmers), ""},
        {"a wall's control point", file("", R"({"name": "collisionplane", "controlpoint": 1, "flags": 1})", shimmers), motion("control point 1's shimmer")},
        {"collisionmodelstatic", file("", R"({"name": "collisionmodelstatic"})"), motion("collisionmodelstatic")},
        {"the modules that go by another layer", file("", R"({"name": "movementpath"}, {"name": "forcepath"}, {"name": "collisionmodel"})", "", R"(, {"name": "layerimage"}, {"name": "layerpath"})"), ""},
    };
    for (const Case& each : cases) {
        Json scene = baseScene();
        scene["objects"][0].erase("effects");
        scene["objects"].push_back(fixture(R"({"id": 2, "particle": "particles/top.json"})"));
        const auto read = readFrom(scene, {{"materials/dot.json", R"({"passes": [{"shader": "genericparticle", "blending": "additive", "textures": ["dot"]}]})"}, {"particles/top.json", each.top}});
        const std::string got = read ? listed(*read) : "refused: " + read.error();
        check(got == each.want, (std::string("list: ") + each.name).c_str());
        if (got != each.want) std::fprintf(stderr, "  got %s\n", got.c_str());
    }
}

// What the user is told of a scene whose particle layer has `connects` as its connections and which has `others` besides.
std::string listedOfPath(const std::string& particles, const std::string& connects, const std::vector<std::string>& others)
{
    Json scene = baseScene();
    scene["objects"][0].erase("effects");
    scene["objects"].push_back(fixture(R"({"id": 2, "particle": "particles/top.json")" + (connects.empty() ? "" : R"(, "dependencies": )" + connects) + "}"));
    for (const std::string& other : others) scene["objects"].push_back(fixture(other));
    const auto read = readFrom(scene, {{"materials/dot.json", R"({"passes": [{"shader": "genericparticle", "blending": "additive", "textures": ["dot"]}]})"}, {"particles/top.json", particles}});
    return read ? listed(*read) : "refused: " + read.error();
}
std::string pathSystem(const std::string& emitter, const std::string& operators = R"({"name": "movement"})")
{
    return std::format(R"({{"maxcount": 10, "material": "materials/dot.json", "emitter": [{}], "operator": [{}], "renderer": [{{"name": "sprite"}}]}})", emitter, operators);
}
// Nothing but the path spreads the first; the second gives nothing off without it, and the third is spread besides.
const std::string kOnPath = pathSystem(R"({"name": "sphererandom", "distancemax": 0})", R"({"name": "movementpath"})"), kStarts = pathSystem(R"({"name": "layerpath"})"), kByPath = pathSystem(R"({"name": "sphererandom", "distancemax": 300})", R"({"name": "movement"}, {"name": "forcepath"})");
const std::string kPathLayer = R"({"id": 5, "origin": "10 20 0", "path": {"closed": true, "points": [{"id": 0, "mode": 1, "position": "1 2 3", "incoming": "-4 0 0", "outgoing": "4 5 0"}, {"id": 1, "mode": 0, "position": "100 0 0", "incoming": "9 9 9", "outgoing": "9 9 9"}, {"id": 2, "position": "0 50 0"}]}})";

// GOAL (P4.617): a path layer is read as it is written: its points in order, the handles either side of each, none at a corner, and whether it closes; and a particle layer finds the path it goes by among what it is connected to,
//       the one of the lowest index.
// CONTROL: control_batch.sh 2026-12-24 (T75a), --phase pathLayers, each restored green. backend/daemon/we_compat/scene.cpp pathFields(): the handles changed about (s_handles), a corner's kept (s_corner) -> "FAIL: a path's points are read ..."; closed not read (s_closed) -> "FAIL: a path is closed where it says so";
//       connect() taking the last of them (s_index) -> "FAIL: particles go by the connected path of the lowest index".
void pathLayers()
{
    Json scene = baseScene();
    scene["objects"].push_back(fixture(kPathLayer));
    scene["objects"].push_back(fixture(R"({"id": 6, "path": {"points": [{"position": "0 0 0"}, {"position": "9 0 0"}]}})"));
    scene["objects"].push_back(fixture(R"({"id": 2, "particle": "particles/top.json", "dependencies": [{"id": 6, "type": "path", "index": 3}, {"id": 5, "type": "path", "index": 1}, {"id": 6, "type": "path", "index": 2}]})"));
    const auto read = readFrom(scene, {{"particles/top.json", kOnPath}});
    check(read.has_value(), "a scene with path layers is read");
    if (!read) return;
    const auto object = [&](std::int64_t id) { return std::ranges::find(read->objects, id, &SceneObject::id); };
    const auto* path = std::get_if<PathObject>(&object(5)->content);
    const auto* open = std::get_if<PathObject>(&object(6)->content);
    check(path && open, "an object with a path is a path layer");
    if (!path || !open) return;
    const auto is = [](const PathPoint& point, const ParticleVec& position, const ParticleVec& incoming, const ParticleVec& outgoing) {
        return point.position == position && point.incoming == incoming && point.outgoing == outgoing;
    };
    check(path->points.size() == 3 && is(path->points[0], {1, 2, 3}, {-4, 0, 0}, {4, 5, 0}) && is(path->points[1], {100, 0, 0}, {0, 0, 0}, {0, 0, 0}) && is(path->points[2], {0, 50, 0}, {0, 0, 0}, {0, 0, 0}),
          "a path's points are read with their handles, a corner without");
    check(path->closed && !open->closed, "a path is closed where it says so");
    const auto* layer = std::get_if<ParticleObject>(&object(2)->content);
    const auto lent = layer ? lenderOf(*read, *layer, ParticleLoan::Path, objectsById(*read)) : std::unexpected("");
    check(lent && *lent != nullptr && (*lent)->id == 5, "particles go by the connected path of the lowest index");
}

// GOAL (P4.617): of paths exactly what is not followed is listed, once: a system only a path spreads, whose path is missing, is not one, has no points or is connected in a way not understood, is not drawn and listed with why; one that is spread
//       without it is drawn and the reason listed as a part of it; what a path has that is not followed; an unused path; the path of an object of another kind, which is drawn. A path that works lists nothing, nor do its attachment, its parent, its movement, its "pathquality" or its points' numbers.
// WHY-THIS-SHAPE: the exact list of a whole scene for each case, so an entry too many fails as one missing does.
// CONTROL: control_batch.sh 2026-12-24 (T75a), --phase pathLists, each restored green. backend/daemon/we_compat/scene.cpp notDrawn(): the path that failed listed besides (g_twice) -> "FAIL: list: its path has no points"; what spreads it not asked (g_strays) -> "FAIL: list: its path is missing"; connect() silent on what it does not know
//       (g_type) -> "FAIL: list: a connection of a kind not known"; pathFields() silent on a mode (g_mode) or a key (g_key), or not knowing "pathquality" (g_quality) -> "FAIL: list: points of a mode not known", "... a key not known" and "... a path that works, with all it may have"; notDrawn() silent on an unused one (g_unused) and on a
//       path of an image (g_besides) -> "FAIL: list: a path nothing goes by" and "FAIL: list: an image with a path".
void pathLists()
{
    const std::string by = R"([{"id": 5, "type": "path", "index": 0}])", top = "particles/top.json", gone = "particles:\"" + top + "\": the path that spreads it: ", part = "particle-motion:\"" + top + "\" (";
    const auto path = [](const std::string& points, const std::string& rest = "", const std::string& of = "") { return R"({"id": 5, "path": {"points": )" + points + of + "}" + rest + "}"; };
    const std::string two = R"([{"position": "0 0 0"}, {"position": "9 0 0"}])";
    struct Case {
        const char* name;
        std::string particles;
        std::string connects;
        std::vector<std::string> others;
        std::string want;
    };
    const Case cases[] = {
        {"a path that works", kOnPath, by, {kPathLayer}, ""},
        {"a path that works, with all it may have", pathSystem(R"({"name": "layerpath", "placement": "sequential"})", R"({"name": "movementpath", "endbehavior": 3}, {"name": "forcepath"})"), by,
         {path(two, R"(, "name": "way", "parent": 7, "attachment": "tip", "angles": "0 0 1", "scale": "2 2 1", "pathquality": 5, "origin": {"animation": {"c0": [{"frame": 0, "value": 0}, {"frame": 30, "value": 9}], "options": {"fps": 30, "length": 30, "mode": "loop"}}, "value": "0 0 0"})"), R"({"id": 7, "origin": "1 1 0"})"}, ""},
        {"nothing connected", kOnPath, "", {}, ""},
        {"other layers named by their ids alone", kOnPath, "[1]", {}, ""},
        {"its path is missing", kOnPath, by, {}, gone + "its connected layer is not in the scene;"},
        {"its path is an image", kOnPath, R"([{"id": 1, "type": "path"}])", {}, gone + "its connected layer is of kind image;"},
        {"its path has no points", kOnPath, by, {path("[]")}, gone + "its connected path has no points that are read;"},
        {"a connection of a kind not known", kOnPath, R"([{"id": 5, "type": "curve"}])", {}, gone + "a dependency of type curve;"},
        {"a connection without an id", kOnPath, R"([{"type": "path"}])", {}, gone + "a dependency without a whole-number id and a type;"},
        {"one that starts on a path that is missing", kStarts, by, {}, part + "its path: its connected layer is not in the scene);"},
        {"one that starts on a path, nothing connected", kStarts, "", {}, ""},
        {"one spread without its path", kByPath, by, {}, part + "its path: its connected layer is not in the scene);"},
        {"points of a mode not known", kOnPath, by, {path(R"([{"position": "0 0 0", "mode": 4}, {"position": "9 0 0"}])")}, part + "a path's points of mode 4);"},
        {"a key not known", kOnPath, by, {path(two, "", R"(, "wobble": 2)")}, part + "a path's wobble);"},
        {"a changing point", kOnPath, by, {path(R"([{"position": {"script": "s", "value": "0 0 0"}}, {"position": "9 0 0"}])")}, part + "a path's changing position);"},
        {"tangentstrength", pathSystem(R"({"name": "sphererandom", "distancemax": 300})", R"({"name": "movement"}, {"name": "forcepath", "tangentstrength": 10})"), by, {kPathLayer}, part + "forcepath's tangentstrength);"},
        {"a path nothing goes by", pathSystem(R"({"name": "sphererandom", "distancemax": 300})"), "", {kPathLayer}, "unknown:path;"},
        {"an image with a path", pathSystem(R"({"name": "sphererandom", "distancemax": 300})"), "", {R"({"id": 5, "image": "models/bg.json", "size": "9 9", "path": {"points": []}})"}, "unknown:path;"},
    };
    for (const Case& each : cases) {
        const std::string got = listedOfPath(each.particles, each.connects, each.others);
        check(got == each.want, (std::string("list: ") + each.name).c_str());
        if (got != each.want) std::fprintf(stderr, "  got %s\n", got.c_str());
    }
}

// GOAL (P4.618): a crafted path costs neither the scene nor more than its share: of 100,000 points 256 are kept, one a billion billion units off is brought within a million, wrong types and lists where a word should be are passed over, and each is listed.
// CONTROL: control_batch.sh 2026-12-24 (T75a), --phase pathBounds, each restored green, backend/daemon/we_compat/scene.cpp pathFields(): no limit (b_many) -> "FAIL: a path of 100,000 points keeps 256"; no clamp (b_far) -> "FAIL: far points are brought near"; points not read put at the middle (b_wrong) ->
//       "FAIL: points of wrong types are left out".
void pathBounds()
{
    const auto pathOf = [](const Json& path) -> std::pair<PathObject, std::string> {
        Json scene = baseScene();
        scene["objects"][0].erase("effects");
        scene["objects"].push_back(Json{{"id", 5}, {"path", path}});
        scene["objects"].push_back(fixture(R"({"id": 2, "particle": "particles/top.json", "dependencies": [{"id": 5, "type": "path"}]})"));
        const auto read = readFrom(scene, {{"materials/dot.json", R"({"passes": [{"shader": "genericparticle", "blending": "additive", "textures": ["dot"]}]})"}, {"particles/top.json", kOnPath}});
        check(read.has_value(), "a crafted path does not cost the scene");
        if (!read) return {};
        const auto object = std::ranges::find(read->objects, std::int64_t(5), &SceneObject::id);
        const auto* found = object != read->objects.end() ? std::get_if<PathObject>(&object->content) : nullptr;
        check(found != nullptr, "a crafted path is a path layer");
        return {found ? *found : PathObject{}, listed(*read)};
    };
    Json many = Json::array();
    for (int i = 0; i < 100000; ++i) many.push_back(Json{{"position", "1 2 3"}});
    const auto [full, told] = pathOf(Json{{"points", many}});
    check(full.points.size() == 256, "a path of 100,000 points keeps 256");
    check(contains(told, "more than 256 points of a path"), "a path of 100,000 points is listed");

    const auto [far, listedFar] = pathOf(fixture(R"({"points": [{"position": "1e18 -1e300 0", "incoming": "1e30 0 0", "outgoing": "0 0 -1e30"}, {"position": "9 0 0"}]})"));
    const bool near = far.points.size() == 2 && far.points[0].position == ParticleVec{1e6, -1e6, 0} && far.points[0].incoming == ParticleVec{1e6, 0, 0} && far.points[0].outgoing == ParticleVec{0, 0, -1e6};
    check(near, "far points are brought near");

    const auto [wrong, listedWrong] = pathOf(fixture(R"({"closed": [1], "points": [{"position": "nan inf 0"}, {"position": [1, 2]}, {"position": {}}, 7, null, [], {}, {"position": "3 4 0", "mode": "x"}, {"position": "9 0 0", "incoming": "1e999 0 0"}]})"));
    check(wrong.points.size() == 1 && wrong.points[0].position == ParticleVec{3, 4, 0} && !wrong.closed, "points of wrong types are left out");
    if (wrong.points.size() != 1) std::fprintf(stderr, "  %zu points\n", wrong.points.size());
    check(contains(listedWrong, "a path's points") && contains(listedWrong, "the mode of a path's points") && contains(listedWrong, "a path's closed"), "wrong types in a path are listed");
    if (!contains(listedWrong, "a path's closed")) std::fprintf(stderr, "  listed: %s\n", listedWrong.c_str());

    for (const char* points : {R"("0 0 0")", "7", "{}", "null"}) {
        check(contains(pathOf(fixture(std::string(R"({"points": )") + points + "}")).second, "its connected path has no points that are read"), "a path whose points are no list is listed");
    }
}

// GOAL (P4.590): a name of a file in the list for the user is one printable line, whatever the file makes of it, and an ordinary one, accents, spaces and quotes included, stands as it is written.
// WHY-THIS-SHAPE: the same scene is read twice, with a name that breaks the line, colours a terminal and turns the direction, and with an ordinary one, put where the list takes names from by ways of
//       their own: a child, a puppet and what a layer is pinned to, the last raw. The ordinary one is held as it is written, as cleaning all alike would pass the first half.
// CONTROL: control_batch.sh 2026-12-23 (T73b), --phase listedNames, each restored green: backend/daemon/we_compat/scene.cpp makePrintable() leaving all as
//       they are (l_raw) -> "FAIL: every listed name is one printable line"; cleaning every entry again (l_twice) -> "FAIL: an ordinary name is listed as it
//       is written".
// COVERAGE-ASSERT: the names are found in 3 entries at least of either list.
void listedNames()
{
    const auto entries = [](const std::string& name) -> std::optional<std::vector<std::string>> {
        Json scene = baseScene();
        scene["objects"][0].erase("effects");
        scene["objects"].push_back(Json{{"id", 2}, {"particle", "particles/top.json"}});
        scene["objects"].push_back(Json{{"id", 3}, {"image", "models/puppet.json"}, {"origin", "960 540 0"}, {"size", "10 10"}});
        scene["objects"].push_back(Json{{"id", 4}, {"image", "models/bg.json"}, {"parent", 3}, {"attachment", name}, {"size", "10 10"}});
        Json top = fixture(R"({"maxcount": 10, "material": "materials/bg.json", "emitter": [{"name": "sphererandom"}]})");
        top["children"] = Json::array({Json{{"name", "particles/" + name + ".json"}, {"type", "eventspawn"}}});
        const Json puppet = {{"material", "materials/bg.json"}, {"puppet", "models/" + name + ".mdl"}};
        const auto read = readFrom(scene, {{"particles/top.json", top.dump()}, {"models/puppet.json", puppet.dump()}});
        check(read.has_value(), "a scene that names files not there is read");
        if (!read) return std::nullopt;
        std::vector<std::string> out;
        for (const NotDrawn& item : notDrawn(*read)) {
            if (contains(item.what, "lamp")) out.push_back(item.what);
        }
        return out;
    };
    const auto hostile = entries("lamp\n\x1b[31m\x7f\xe2\x80\xaex"), ordinary = entries("lamp \xc3\x84ste \"one\"");
    if (!hostile || !ordinary) return;
    check(hostile->size() >= 3 && ordinary->size() >= 3, "the names are listed");
    const bool printable = std::ranges::none_of(*hostile, [](const std::string& what) {
        return contains(what, "\xe2\x80\xae") || std::ranges::any_of(what, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
    });
    check(printable, "every listed name is one printable line");
    const bool written = std::ranges::all_of(*ordinary, [](const std::string& what) {
        // Where an entry has the name in quotes, its own are marked, once.
        const bool once = contains(what, R"(lamp Äste \"one\")") && !contains(what, R"(\\)");
        return once || contains(what, R"(lamp Äste "one")");
    });
    check(written, "an ordinary name is listed as it is written");
    if (!written) for (const std::string& what : *ordinary) std::fprintf(stderr, "  %s\n", what.c_str());
}

} // namespace

// No argument: the synthetic phases. "real-items": the user's items alone, a separate entry so a host
// without them skips that entry and not the synthetic one.
int main(int argc, char** argv)
{
    wallpaperx::testing::g_testName = "we_scene_test";
    using Phase = std::pair<const char*, void (*)()>;
    const std::vector<Phase> synthetic = {
        {"lookup", lookup},         {"naming", naming},     {"describes", describes}, {"builtIns", builtIns},
        {"fieldForms", fieldForms}, {"refusals", refusals}, {"numberLists", numberLists},
        {"bounds", bounds},         {"openers", openers},   {"textFields", textFields},
        {"puppets", puppets},       {"puppetAnimations", puppetAnimations}, {"sceneAir", sceneAir}, {"particles", particles}, {"particleBudget", particleBudget},
        {"childLists", childLists}, {"linkedLists", linkedLists}, {"listedNames", listedNames},
        {"pathLayers", pathLayers}, {"pathLists", pathLists}, {"pathBounds", pathBounds},
    };
    const std::vector<Phase> real = {{"realItems", realItems}};
    const bool realOnly = argc > 1 && std::string_view(argv[1]) == "real-items";
    const fs::path scratch = realOnly ? fs::path() : scratchDir();
    // GOAL: a scratch folder that cannot be made is a harness fault and no phase runs.
    // CONTROL: test side, TMPDIR set to a folder that does not exist -> "FAIL (harness): could not make
    //       a scratch folder ...", the fault summary, exit 1, no phase output. Restored.
    if (!realOnly && scratch.empty()) {
        harnessFailure("could not make a scratch folder under the temporary directory; no phase was run");
    } else {
        for (const auto& [name, run] : realOnly ? real : synthetic) {
            if (!phaseSelected(name)) continue;
            // GOAL: a fixture literal that is not JSON is a harness fault, not a failure of the reader.
            // CONTROL: test side, a brace dropped from baseScene()'s literal (fixture_typo) -> "FAIL
            //       (harness): a fixture literal is not valid JSON" and no "unexpected exception". Restored.
            try {
                guardedPhase(name, run);
            } catch (const FixtureFault&) {
            }
        }
    }
    if (!scratch.empty()) {
        std::error_code ec;
        fs::remove_all(scratch, ec);
    }
    const bool failed = wallpaperx::testing::reportCheckFailures();
    if (wallpaperx::testing::reportHarnessFaults("in we_scene_test's own fixtures or the host's files, not in the code under test")) return 1;
    if (failed) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
