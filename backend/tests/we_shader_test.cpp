// SPDX-License-Identifier: GPL-3.0-or-later

// Wallpaper Engine shader translation, the compiler process and the compiled-program cache
// (backend/daemon/we_compat/shader_*), on shaders written here; and, with "real-items", every image
// layer's material pass among the items under WALLPAPERX_TEST_STEAMAPPS.

#include "daemon/we_compat/compiler_client.h"
#include "daemon/we_compat/compiler_server.h"
#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/sha256.h"
#include "daemon/we_compat/shader_cache.h"
#include "daemon/we_compat/shader_compiler.h"
#include "daemon/we_compat/shader_conversions.h"
#include "daemon/we_compat/shader_translate.h"
#include "support/forked_child.h"
#include "tests/known_real_items.h"
#include "tests/started_compiler.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <sstream>
#include <thread>
#include <cerrno>
#include <chrono>
#include <format>
#include <limits>
#include <variant>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#ifndef WALLPAPERX_SHADER_COMPILER_PATH
#error "WALLPAPERX_SHADER_COMPILER_PATH must name the built wallpaperx-shader-compiler"
#endif
#if !defined(WALLPAPERX_COMPILER_STAND_IN_PATH) || !defined(WALLPAPERX_STAND_IN_LIBRARIES)
#error "WALLPAPERX_COMPILER_STAND_IN_PATH must name tests/compiler_stand_in.cpp built, and WALLPAPERX_STAND_IN_LIBRARIES its libraries' folder"
#endif
#ifndef WALLPAPERX_OTHER_DIGEST_COMPILER_PATH
#error "WALLPAPERX_OTHER_DIGEST_COMPILER_PATH must name the shader compiler built with another translation digest"
#endif

namespace fs = std::filesystem;
using namespace wallpaperx::we;
using wallpaperx::UniqueFd;
using wallpaperx::testing::check;
using wallpaperx::testing::guardedPhase;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::KnownFailures;
using wallpaperx::testing::phaseSelected;
using wallpaperx::testing::Refused;
using wallpaperx::testing::startedCompiler;

namespace {

bool contains(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }

std::string upperCase(std::string_view text)
{
    std::string out(text);
    for (char& c : out) c = char(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

fs::path scratchDir()
{
    static const fs::path dir = [] {
        std::error_code ec;
        const fs::path tmp = fs::temp_directory_path(ec);
        if (ec) return fs::path();
        std::string pattern = (tmp / "we_shader.XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) return fs::path();
        return fs::path(pattern);
    }();
    return dir;
}

fs::path freshDir(const std::string& name)
{
    static int made = 0;
    const fs::path dir = scratchDir() / (name + std::to_string(made++));
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) harnessFailure("could not make " + dir.string());
    return dir;
}

bool writeFile(const fs::path& path, const std::string& bytes)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
    out.close();
    if (!out) {
        harnessFailure("could not write " + path.string());
        return false;
    }
    return true;
}

std::string readFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// ---- what a SPIR-V module says about its interface ----------------------------------------------

struct Spirv {
    std::map<std::uint32_t, std::string> names;
    std::map<std::uint32_t, std::map<std::uint32_t, std::uint32_t>> decorations;
    std::map<std::uint32_t, std::map<std::uint32_t, std::string>> memberNames;
    std::map<std::uint32_t, std::map<std::uint32_t, std::uint32_t>> memberOffsets;

    std::optional<std::uint32_t> id(std::string_view name) const
    {
        for (const auto& [id, n] : names) {
            if (n == name) return id;
        }
        return std::nullopt;
    }
    // A decoration of the variable or type called `name`.
    std::optional<std::uint32_t> decoration(std::string_view name, std::uint32_t which) const
    {
        const auto i = id(name);
        if (!i || !decorations.contains(*i) || !decorations.at(*i).contains(which)) return std::nullopt;
        return decorations.at(*i).at(which);
    }
    // The offset of member `member` of the struct type called `block`.
    std::optional<std::uint32_t> offset(std::string_view block, std::string_view member) const
    {
        const auto i = id(block);
        if (!i || !memberNames.contains(*i)) return std::nullopt;
        for (const auto& [index, n] : memberNames.at(*i)) {
            if (n == member && memberOffsets.contains(*i) && memberOffsets.at(*i).contains(index)) {
                return memberOffsets.at(*i).at(index);
            }
        }
        return std::nullopt;
    }
};

constexpr std::uint32_t kLocation = 30;
constexpr std::uint32_t kBinding = 33;
constexpr std::uint32_t kDescriptorSet = 34;

std::string literal(const std::vector<std::uint32_t>& words, std::size_t from, std::size_t end)
{
    std::string out;
    for (std::size_t i = from; i < end; ++i) {
        for (int b = 0; b < 4; ++b) {
            const char c = char((words[i] >> (8 * b)) & 0xff);
            if (c == '\0') return out;
            out += c;
        }
    }
    return out;
}

Spirv readSpirv(const std::vector<std::uint32_t>& words)
{
    Spirv out;
    for (std::size_t at = 5; at < words.size();) {
        const std::uint32_t count = words[at] >> 16;
        const std::uint32_t op = words[at] & 0xffff;
        if (count == 0 || at + count > words.size()) break;
        if (op == 5 && count >= 3) out.names[words[at + 1]] = literal(words, at + 2, at + count);
        if (op == 6 && count >= 4) out.memberNames[words[at + 1]][words[at + 2]] = literal(words, at + 3, at + count);
        // A decoration with no literal (Flat, NoPerspective) is recorded as 0.
        if (op == 71 && count >= 3) out.decorations[words[at + 1]][words[at + 2]] = count >= 4 ? words[at + 3] : 0;
        if (op == 72 && count >= 5 && words[at + 3] == 35) out.memberOffsets[words[at + 1]][words[at + 2]] = words[at + 4];
        at += count;
    }
    return out;
}

// The module without its names and member names, which change nothing it computes.
std::vector<std::uint32_t> withoutNames(const std::vector<std::uint32_t>& words)
{
    std::vector<std::uint32_t> out(words.begin(), words.begin() + std::ptrdiff_t(std::min<std::size_t>(words.size(), 5)));
    for (std::size_t at = 5; at < words.size();) {
        const std::uint32_t count = words[at] >> 16;
        const std::uint32_t op = words[at] & 0xffff;
        if (count == 0 || at + count > words.size()) break;
        if (op != 5 && op != 6) out.insert(out.end(), words.begin() + std::ptrdiff_t(at), words.begin() + std::ptrdiff_t(at + count));
        at += count;
    }
    return out;
}

// ---- a synthetic program ------------------------------------------------------------------------

const char* kVertex = R"(// [COMBO] {"material":"m","combo":"WAVE","type":"options","default":1}
#include "common_t.h"
uniform mat4 g_ModelViewProjectionMatrix;
uniform float g_Time;
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
varying vec4 v_TexCoord;
#if WAVE
varying float v_Wave;
#endif
void main() {
	v_TexCoord = vec4(a_TexCoord, 0.0, 1.0);
#if WAVE
	v_Wave = frac(g_Time);
#endif
	gl_Position = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix);
}
)";

// Uses a sampler before declaring it (through the include), a reserved word as a name, the
// dialect's helpers, a member test and #require, a narrower varying, and a stray #endif.
const char* kFragment = R"(// [COMBO] {"material":"b","combo":"BRIGHT","type":"options","default":0}
#include "common_t.h"
#include "sampling_t.h"
uniform sampler2D g_Texture0; // {"material":"framebuffer","label":"x"}
uniform sampler2D g_Texture2; // {"label":"mask","combo":"MASK","default":"util/white"}
uniform float g_Strength; // {"material":"strength","default":0.25}
uniform vec3 g_Tint; // {"material":"tint","default":"1 0.5 0.25","type":"color"}
uniform float g_Time;
varying vec2 v_TexCoord;
#if WAVE
varying float v_Wave;
#endif
#if g_Texture0Resolution.x < g_Texture0Resolution.y
#error a member test was not taken as 0
#endif
#require LightingV1
void main() {
	vec4 sample = firstTexture(v_TexCoord);
	float x = saturate(g_Strength * 2);
#if MASK
	sample.a *= texSample2D(g_Texture2, v_TexCoord).r;
#endif
#if BRIGHT == 3
	sample.rgb *= CAST3(lerp(0.5, 1.0, x));
#endif
	gl_FragColor = vec4(sample.rgb * g_Tint * helperScale(), sample.a);
}
#endif
)";

ProgramInput synthetic()
{
    ProgramInput in;
    in.request.shader = "t";
    in.request.combos = {{"bright", 3}};
    in.request.boundTextures[2] = true;
    in.request.symbols.blendMode = 7;
    in.request.symbols.textureFormats[0] = TextureFormat::R8;
    in.request.symbols.spriteSheet = true;
    in.vertex = {"shaders/t.vert", kVertex};
    in.fragment = {"shaders/t.frag", kFragment};
    in.includes = {{"common_t.h", "float helperScale() { return 1.0; }\n"},
                   {"sampling_t.h", "vec4 firstTexture(vec2 uv) { return texSample2D(g_Texture0, uv); }\n"}};
    return in;
}

ProgramInput minimal(std::string fragment)
{
    ProgramInput in;
    in.request.shader = "m";
    in.vertex = {"shaders/m.vert", "attribute vec3 a_Position;\nvoid main() { gl_Position = vec4(a_Position, 1.0); }\n"};
    in.fragment = {"shaders/m.frag", std::move(fragment)};
    return in;
}

void refusedFor(const std::expected<Program, std::string>& result, std::string_view reason, const char* what)
{
    const bool refused = !result && contains(result.error(), reason);
    check(refused, what);
    if (!refused) std::fprintf(stderr, "  %s: %s\n", what, result ? "compiled" : result.error().c_str());
}

// ---- phases ---------------------------------------------------------------------------------------

// GOAL: the digest is SHA-256's: the standard's one- and two-block examples and the empty input.
// CONTROL: backend/daemon/we_compat/sha256.cpp, the round's rotr(e, 25) made rotr(e, 24) (sha_round)
//       -> "FAIL: the empty input's digest". Restored.
void digests()
{
    check(hex(sha256("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "the empty input's digest");
    check(hex(sha256("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "abc's digest");
    check(hex(sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
          "the two-block example's digest");
    Sha256 pieces;
    const std::string text(1000, 'x');
    for (std::size_t at = 0; at < text.size(); at += 7) pieces.update(std::string_view(text).substr(at, 7));
    check(pieces.finish() == sha256(text), "a digest taken in pieces equals the digest of the whole");
}

// GOAL: a dialect program compiles to SPIR-V whose bindings, block offsets and interface locations are
//       the ones the Program description and shader_layout.h give, with the combos and symbols the
//       request implies.
// WHY-THIS-SHAPE: the SPIR-V's own decorations are read back, so a description that drifted from what
//       was compiled is caught rather than trusted.
void translates()
{
    const auto program = translateProgram(synthetic());
    if (!program) std::fprintf(stderr, "  %s\n", program.error().c_str());
    check(program.has_value(), "the synthetic program compiles");
    if (!program) return;

    const std::map<std::string, std::int64_t> expected = {{"BLENDMODE", 7}, {"BRIGHT", 3}, {"GLSL", 1}, {"HDR", 0}, {"MASK", 1},
                                                          {"SPRITESHEET", 1}, {"TEX0FORMAT", 9}, {"WAVE", 1}};
    check(program->defines == expected, "declared defaults, the pass's upper-cased combos, the bound texture's combo and the "
                                        "player's symbols are defined");

    const Parameter* mvp = program->parameters.empty() ? nullptr : &program->parameters[0];
    check(mvp && mvp->name == "g_ModelViewProjectionMatrix" && mvp->offset == 0 && mvp->type.columns == 4 && mvp->material.empty(),
          "the vertex stage's first uniform is first in the buffer, with no material name");
    const Parameter* strength = program->parameterFor("strength");
    const Parameter* tint = program->parameterFor("tint");
    check(strength && strength->name == "g_Strength" && strength->offset == 68 && strength->defaultValue == std::vector<double>{0.25},
          "a float follows g_Time at its std140 offset, with its material name and default");
    check(tint && tint->offset == 80 && tint->type.rows == 3 && tint->defaultValue == std::vector<double>{1, 0.5, 0.25},
          "a vec3 is aligned to 16 bytes and its default read from text");
    check(program->uniformBytes == 92, "the buffer ends at the last member's end");
    check(program->samplers.size() == 2 && program->samplers[0].slot == 0 && program->samplers[1].slot == 2 &&
              program->samplers[1].defaultTexture == "util/white",
          "the sampled slots are listed with their default textures");
    check(program->attributes.size() == 2 && program->attributes[0].name == "a_Position" && program->attributes[0].location == 0 &&
              program->attributes[1].name == "a_TexCoord" && program->attributes[1].location == 1,
          "vertex inputs are numbered in declaration order");
    check(program->varyingLocations == 2, "two interface locations");

    const Spirv vertex = readSpirv(program->vertex);
    const Spirv fragment = readSpirv(program->fragment);
    check(fragment.decoration("g_Texture0", kBinding) == shader_layout::textureBinding(0) &&
              fragment.decoration("g_Texture2", kBinding) == shader_layout::textureBinding(2) &&
              fragment.decoration("g_Texture2", kDescriptorSet) == shader_layout::kSet,
          "samplers are at their slot's binding in set 0");
    check(fragment.offset("WpxParameters", "g_Strength") == 68u && fragment.offset("WpxParameters", "g_Tint") == 80u &&
              fragment.offset("WpxParameters", "g_Time") == 64u,
          "the fragment block's members are at the described offsets");
    check(vertex.offset("WpxParameters", "g_ModelViewProjectionMatrix") == 0u && vertex.offset("WpxParameters", "g_Time") == 64u,
          "the vertex block shares the offsets");
    const auto block = [](const Spirv& s) {
        for (const auto& [id, name] : s.names) {
            if (name == "" && s.decorations.contains(id) && s.decorations.at(id).contains(kBinding)) {
                return std::optional(s.decorations.at(id).at(kBinding));
            }
        }
        return std::optional<std::uint32_t>();
    };
    check(block(fragment) == shader_layout::kUniformBinding && block(vertex) == shader_layout::kUniformBinding,
          "the uniform buffer is at binding 0");
    check(vertex.decoration("a_Position", kLocation) == 0u && vertex.decoration("a_TexCoord", kLocation) == 1u,
          "the SPIR-V's vertex inputs are at the described locations");
    // GOAL: each varying is at one location in both stages, distinct from the other's, within the
    //       described count.
    // WHY-THIS-SHAPE: every lookup must be present first; comparing the optionals alone passes when
    //       v_Wave is missing from both modules (two empties are equal).
    // CONTROL: backend/daemon/we_compat/shader_translate.cpp, the fragment prologue's varying location
    //       + 1 (varying_loc) -> "FAIL: both stages put each varying at the same location". Restored.
    const auto vt = vertex.decoration("v_TexCoord", kLocation), ft = fragment.decoration("v_TexCoord", kLocation);
    const auto vw = vertex.decoration("v_Wave", kLocation), fw = fragment.decoration("v_Wave", kLocation);
    check(vt && ft && vw && fw && *vt == *ft && *vw == *fw && *vt != *vw && *vt < program->varyingLocations &&
              *vw < program->varyingLocations,
          "both stages put each varying at the same location");
    check(fragment.decoration("wpx_FragColor", kLocation) == shader_layout::kColorOutputLocation,
          "the colour output is at location 0");

    const auto again = decodeProgram(encodeProgram(*program));
    check(again && encodeProgram(*again) == encodeProgram(*program), "a program survives encoding and decoding");
}

// GOAL: what the dialect leaves to the player changes the program: an unset declared combo takes its
//       default, a pass's value wins, an unbound texture leaves its combo off, a name the shader only
//       tests is left undefined (so #ifndef VERSION holds), and an include named only in a skipped
//       branch need not exist.
// WHY-THIS-SHAPE: the defines are read back, and turning WAVE off is graded by the interface-location
//       count, which only drops if both stages saw it off.
// CONTROL: backend/daemon/we_compat/shader_translate.cpp, each alone: an annotation combo defined as 0,
//       not its default (combo_default) -> "FAIL: defaults stand and the player's optional symbols are
//       absent"; a request combo yielding to the declared default via try_emplace (combo_pass) -> "FAIL: a
//       pass's combo turns a declared one off in both stages"; resolveInclude giving "was not found" in
//       place of the unavailable include's reason (combo_reason) -> "FAIL: a reached unavailable include
//       fails with its reason". Each restored. The VERSION and skipped-include checks have no control.
void combos()
{
    ProgramInput in = synthetic();
    in.request.combos.clear();
    in.request.boundTextures = {};
    in.request.symbols = {};
    const auto program = translateProgram(in);
    check(program && program->defines.at("BRIGHT") == 0 && program->defines.at("WAVE") == 1 && !program->defines.contains("MASK") &&
              !program->defines.contains("SPRITESHEET") && !program->defines.contains("TEX0FORMAT"),
          "defaults stand and the player's optional symbols are absent");
    in.request.combos = {{"wave", 0}, {"WAVE", 0}};
    const auto off = translateProgram(in);
    check(off && off->varyingLocations == 1, "a pass's combo turns a declared one off in both stages");

    ProgramInput version = minimal("#ifndef VERSION\nuniform float g_Alpha;\n#endif\nvoid main() { gl_FragColor = vec4(1.0); }\n");
    const auto unset = translateProgram(version);
    check(unset && unset->parameters.size() == 1, "a symbol no annotation declares stays undefined");
    version.request.combos = {{"VERSION", 2}};
    const auto set = translateProgram(version);
    check(set && set->parameters.empty(), "and is defined when the pass sets it");

    ProgramInput skipped = minimal("#if 0\n#include \"gone.h\"\n#endif\nvoid main() { gl_FragColor = vec4(1.0); }\n");
    skipped.unavailable["gone.h"] = "gone.h is in neither the package nor the built-in assets.";
    check(translateProgram(skipped).has_value(), "an unavailable include in a skipped branch is not needed");
    skipped.fragment.bytes = "#include \"gone.h\"\nvoid main() { gl_FragColor = vec4(1.0); }\n";
    refusedFor(translateProgram(skipped), "is in neither the package nor the built-in assets", "a reached unavailable include fails "
                                                                                              "with its reason");
}

// GOAL: shapes outside what the translation reads are refused with a reason naming the shader.
// WHY-THIS-SHAPE: each refusal is matched by its own reason, so a shape that fails later for another
//       reason (glslang, the decoder) still turns its line red.
// CONTROL: backend/daemon/we_compat/shader_translate.cpp, each throw or reply made `if (false)` alone:
//       the sampler-name refusal (ref_sampler) -> "FAIL: a sampler not named g_TextureN"; the array-size
//       one (ref_arraysize) -> red only as "FAIL: refusals: unexpected exception: stoul", as the code past
//       it parses the size, so that line has no control of its own; the parameter-bytes one
//       (ref_buffer) -> "FAIL: a uniform buffer past every device's minimum"; the uniform-block one
//       (ref_block) -> "FAIL: a uniform block"; resolveInclude's cycle reply (ref_cycle) -> "FAIL: an
//       include cycle"; its depth reply (ref_depth) -> "FAIL: includes past the depth bound"; the "not a
//       name" refusal (ref_name) -> "FAIL: a combo whose name is not an identifier". T59a, the test that lets
//       two lengths of a vector through, with one part taken out: the same kind of number (var_base) ->
//       "FAIL: a varying of whole numbers read as fractions"; one column, of the vertex stage's (var_acol)
//       -> "FAIL: a varying matrix read as a vector", of the fragment stage's (var_bcol) -> "FAIL: a varying
//       vector read as a matrix", of both (var_cols) -> "FAIL: a varying matrix read as a smaller one"; no
//       array, in the vertex stage (var_aarr) -> "FAIL: a varying array read as a single one", in the
//       fragment stage (var_barr) -> "FAIL: a single varying read as an array", in both (var_arrs) ->
//       "FAIL: a varying array read as a longer one". The uniform-type refusal (uni_type) -> "FAIL: a
//       parameter the stages give different types"; the sampler-kind one (uni_sampler) -> "FAIL: a texture
//       slot the stages give different kinds". Each restored. The slot-16 and compile-error lines have no
//       control of their own.
void refusals()
{
    refusedFor(translateProgram(minimal("uniform sampler2D g_Mask;\nvoid main() { gl_FragColor = texture(g_Mask, vec2(0)); }\n")),
               "not one of g_Texture0", "a sampler not named g_TextureN");
    refusedFor(translateProgram(minimal("uniform sampler2D g_Texture16;\nvoid main() { gl_FragColor = vec4(1.0); }\n")),
               "not one of g_Texture0", "a sampler slot past the last");
    refusedFor(translateProgram(minimal("uniform float g_A[COUNT];\nvoid main() { gl_FragColor = vec4(g_A[0]); }\n")),
               "sizes an array by something other than a whole number", "an array sized by an undefined name");
    refusedFor(translateProgram(minimal("uniform vec4 g_Big[1025];\nvoid main() { gl_FragColor = g_Big[0]; }\n")),
               "needs more than the 16384 bytes", "a uniform buffer past every device's minimum");
    refusedFor(translateProgram(minimal("uniform Block { float a; };\nvoid main() { gl_FragColor = vec4(a); }\n")),
               "uniform block", "a uniform block");
    // Each would compile if let through, so only the refusal keeps it from being drawn wrongly.
    const auto stagesGive = [](const std::string& written, const std::string& read, const std::string& colour) {
        ProgramInput in = minimal(read + ";\nvoid main() { gl_FragColor = " + colour + "; }\n");
        in.vertex.bytes = "attribute vec3 a_Position;\n" + written + ";\nvoid main() { gl_Position = vec4(a_Position, 1.0); }\n";
        return translateProgram(in);
    };
    const std::tuple<const char*, const char*, const char*, const char*> disagreeing[] = {
        {"varying ivec4 v_X", "varying vec4 v_X", "v_X", "a varying of whole numbers read as fractions"},
        {"varying mat3 v_X", "varying vec3 v_X", "vec4(v_X, 1.0)", "a varying matrix read as a vector"},
        {"varying vec3 v_X", "varying mat3 v_X", "vec4(v_X[0], 1.0)", "a varying vector read as a matrix"},
        {"varying mat3 v_X", "varying mat2 v_X", "vec4(v_X[0], v_X[1])", "a varying matrix read as a smaller one"},
        {"varying vec4 v_X[2]", "varying vec4 v_X", "v_X", "a varying array read as a single one"},
        {"varying vec4 v_X", "varying vec4 v_X[2]", "v_X[0]", "a single varying read as an array"},
        {"varying vec4 v_X[2]", "varying vec4 v_X[3]", "v_X[0]", "a varying array read as a longer one"},
        {"uniform vec2 g_V", "uniform vec4 g_V", "g_V", "a parameter the stages give different types"},
        {"uniform sampler2D g_Texture1", "uniform sampler2DComparison g_Texture1", "vec4(1.0)",
         "a texture slot the stages give different kinds"},
    };
    for (const auto& [written, read, colour, what] : disagreeing) refusedFor(stagesGive(written, read, colour), "different types", what);
    ProgramInput cycle = minimal("#include \"a.h\"\nvoid main() { gl_FragColor = vec4(1.0); }\n");
    cycle.includes = {{"a.h", "#include \"b.h\"\n"}, {"b.h", "#include \"a.h\"\n"}};
    refusedFor(translateProgram(cycle), "includes itself", "an include cycle");
    ProgramInput deep = minimal("#include \"d0.h\"\nvoid main() { gl_FragColor = vec4(1.0); }\n");
    for (std::size_t i = 0; i <= kMaxIncludeDepth; ++i) {
        deep.includes.push_back({"d" + std::to_string(i) + ".h", "#include \"d" + std::to_string(i + 1) + ".h\"\n"});
    }
    deep.includes.push_back({"d" + std::to_string(kMaxIncludeDepth + 1) + ".h", "\n"});
    refusedFor(translateProgram(deep), "nest deeper than", "includes past the depth bound");
    ProgramInput badName = minimal("void main() { gl_FragColor = vec4(1.0); }\n");
    badName.request.combos = {{"A\n#define B", 1}};
    refusedFor(translateProgram(badName), "is not a name", "a combo whose name is not an identifier");
    refusedFor(translateProgram(minimal("void main() { gl_FragColor = undefinedThing; }\n")), "does not compile",
               "a compile error is reported as one");
}

// GOAL (P4.517, compiled half): a value both stages declare and annotate alike is one parameter, as
//       before; one they annotate with different settings is a parameter per stage, each with its own
//       setting, default and place in the buffer.
// WHY-THIS-SHAPE: parameters counted by name, since a duplicated but equal pair draws exactly as one
//       shared value and no pixel can show it. The drawn half (each stage reading its own) is we_render's
//       stageValues.
// CONTROL (control_batch.sh, we_shader --phase stageParameters, each restored):
//       backend/daemon/we_compat/shader_annotations.cpp sameSetting() answering false -> "FAIL: a value
//       both stages annotate alike stays one parameter"; annotationsOf() never filling fragmentOwn ->
//       "FAIL: a value the stages annotate with different settings is one parameter per stage".
void stageParameters()
{
    const auto program = [](const char* pixelAnnotation) {
        ProgramInput in = minimal(std::string("uniform float g_Speed; // ") + pixelAnnotation +
                                  "\nvarying float v_Speed;\nvoid main() { gl_FragColor = vec4(v_Speed, g_Speed, 0.0, 1.0); }\n");
        in.vertex.bytes = "attribute vec3 a_Position;\nuniform float g_Speed; // {\"material\":\"speed\",\"default\":0.2}\n"
                          "varying float v_Speed;\nvoid main() { gl_Position = vec4(a_Position, 1.0); v_Speed = g_Speed; }\n";
        return translateProgram(in);
    };
    const auto named = [](const Program& p) {
        std::vector<const Parameter*> out;
        for (const Parameter& parameter : p.parameters) {
            if (parameter.name == "g_Speed") out.push_back(&parameter);
        }
        return out;
    };
    const auto same = program(R"({"material":"speed","default":0.2})");
    const auto own = program(R"({"material":"speeduv","default":0.6})");
    if (!same || !own) {
        harnessFailure("a two-stage g_Speed program did not compile: " + (same ? own.error() : same.error()));
        return;
    }
    const auto shared = named(*same);
    check(shared.size() == 1 && shared[0]->material == "speed" && shared[0]->defaultValue == std::vector<double>{0.2},
          "a value both stages annotate alike stays one parameter");
    const auto split = named(*own);
    const bool perStage = split.size() == 2 && split[0]->offset != split[1]->offset && own->parameterFor("speed") != nullptr &&
                          own->parameterFor("speed")->defaultValue == std::vector<double>{0.2} && own->parameterFor("speeduv") != nullptr &&
                          own->parameterFor("speeduv")->defaultValue == std::vector<double>{0.6};
    check(perStage, "a value the stages annotate with different settings is one parameter per stage");
    if (!perStage) {
        for (const Parameter* p : split) std::fprintf(stderr, "  g_Speed: material %s, offset %u\n", p->material.c_str(), p->offset);
    }
}

// GOAL: a decoded program is one a drawing can rely on: every truncation, a damaged SPIR-V header and
//       each field out of range (below) are refused, and a compiler request is not taken for a program.
void decoding()
{
    const auto program = translateProgram(synthetic());
    if (!program) {
        harnessFailure("the synthetic program did not compile");
        return;
    }
    const std::string bytes = encodeProgram(*program);
    bool truncationsRefused = true;
    for (std::size_t n = 0; n < bytes.size(); ++n) truncationsRefused = truncationsRefused && !decodeProgram(bytes.substr(0, n));
    check(truncationsRefused, "every truncation of an encoded program is refused");
    // GOAL: a vertex module whose first word is not the SPIR-V magic number is refused for that reason.
    // WHY-THIS-SHAPE: the reason is matched, so a layout shift moving offset 12 onto another field, or a
    //       refusal by some other validation, turns this red rather than passing.
    // CONTROL: backend/daemon/we_compat/shader_program.cpp readSpirv's magic test removed (magic) ->
    //       "FAIL: a vertex module without the SPIR-V magic number". Restored.
    std::string wrongMagic = bytes;
    wrongMagic[8 + 4] ^= 1;
    refusedFor(decodeProgram(wrongMagic), "without the SPIR-V magic number", "a vertex module without the SPIR-V magic number");
    check(!decodeInput(bytes), "a program is not taken for a compiler request");
    const ProgramInput in = synthetic();
    const auto input = decodeInput(encodeInput(in));
    check(input && encodeInput(*input) == encodeInput(in), "a compiler request survives encoding and decoding");

    // GOAL: an encoded program with one field out of range -- a parameter past or misaligned in its
    //       buffer, a buffer past the device minimum, a sampler slot out of range or order, a vertex
    //       input out of range, too many interface locations, a non-finite default -- is refused with
    //       that field's reason, never handed to a drawing.
    // WHY-THIS-SHAPE: each case is a valid program with one field changed and re-encoded, and matched by
    //       its own reason; a byte sweep would mostly land in SPIR-V words the decoder does not read.
    // CONTROL: backend/daemon/we_compat/shader_program.cpp decodeProgram, each test removed alone:
    //       offset > uniformBytes (param_past) -> "FAIL: a parameter past its buffer is refused";
    //       offset % 4 (param_align) -> "FAIL: a misaligned parameter is refused"; the kMaxUniformBytes
    //       test (buffer_max) -> "FAIL: a buffer past the device minimum is refused"; slot >= kTextureSlots
    //       (sampler_range) -> "FAIL: a sampler slot past the last is refused"; the order test
    //       (sampler_order) -> "FAIL: samplers out of order are refused"; location >= 16 (attr_range) ->
    //       "FAIL: a vertex input past the last location is refused"; kMaxVaryingLocations (varying_max)
    //       -> "FAIL: 33 interface locations are refused"; isfinite (default_finite) -> "FAIL: an infinite
    //       default is refused". Each restored.
    if (program->parameters.size() < 2 || program->samplers.size() < 2 || program->attributes.empty()) {
        harnessFailure("the synthetic program lacks two parameters, two samplers or a vertex input");
        return;
    }
    const auto changed = [&](auto&& change, std::string_view reason, const char* what) {
        Program bad = *program;
        change(bad);
        refusedFor(decodeProgram(encodeProgram(bad)), reason, what);
    };
    changed([](Program& p) { p.parameters[0].offset = p.uniformBytes + 4; }, "outside its uniform buffer",
            "a parameter past its buffer is refused");
    changed([](Program& p) { p.parameters[1].offset = 66; }, "outside its uniform buffer", "a misaligned parameter is refused");
    changed([](Program& p) { p.uniformBytes = shader_layout::kMaxUniformBytes + 4; }, "too large a uniform buffer",
            "a buffer past the device minimum is refused");
    changed([](Program& p) { p.samplers[1].slot = shader_layout::kTextureSlots; }, "sampler slot out of order or range",
            "a sampler slot past the last is refused");
    changed([](Program& p) { std::swap(p.samplers[0], p.samplers[1]); }, "sampler slot out of order or range",
            "samplers out of order are refused");
    changed([](Program& p) { p.attributes.back().location = shader_layout::kMaxVertexInputLocations; },
            "vertex input out of order or range", "a vertex input past the last location is refused");
    changed([](Program& p) { p.varyingLocations = shader_layout::kMaxVaryingLocations + 1; }, "too many interface locations",
            "33 interface locations are refused");
    changed([](Program& p) { p.parameters[0].defaultValue = {std::numeric_limits<double>::infinity()}; },
            "default that is not a number", "an infinite default is refused");
}

// GOAL: flat and noperspective on a float varying reach both stages' SPIR-V as Flat and NoPerspective;
//       an integer varying written smooth, noperspective or flat compiles with exactly one
//       interpolation qualifier, flat, on both stages.
// WHY-THIS-SHAPE: the decorations are read back from SPIR-V; a compile alone would pass if the
//       qualifier were dropped. GLSL refuses two interpolation qualifiers, so "smooth int" compiling
//       is what shows the written one was replaced rather than added to.
// CONTROL: backend/daemon/we_compat/shader_translate.cpp, varying qualifiers dropped from the prologue
//       (qual_drop) -> "FAIL: flat and noperspective reach both stages"; drop("smooth ") removed
//       (int_smooth) -> "FAIL: an integer varying written smooth compiles flat". Each restored.
void qualifiers()
{
    constexpr std::uint32_t kFlat = 14;
    constexpr std::uint32_t kNoPerspective = 13;
    ProgramInput in = minimal("flat varying vec4 v_F;\nnoperspective varying vec2 v_N;\n"
                              "void main() { gl_FragColor = v_F + vec4(v_N, 0.0, 0.0); }\n");
    in.vertex.bytes = "attribute vec3 a_Position;\nflat varying vec4 v_F;\nnoperspective varying vec2 v_N;\n"
                      "void main() { v_F = vec4(1.0); v_N = vec2(0.0); gl_Position = vec4(a_Position, 1.0); }\n";
    const auto program = translateProgram(in);
    if (!program) std::fprintf(stderr, "  %s\n", program.error().c_str());
    const auto has = [](const std::vector<std::uint32_t>& words, const char* name, std::uint32_t which) {
        return readSpirv(words).decoration(name, which).has_value();
    };
    check(program && has(program->vertex, "v_F", kFlat) && has(program->fragment, "v_F", kFlat) &&
              has(program->vertex, "v_N", kNoPerspective) && has(program->fragment, "v_N", kNoPerspective) &&
              !has(program->fragment, "v_N", kFlat),
          "flat and noperspective reach both stages");
    for (const char* written : {"smooth ", "noperspective ", "flat ", ""}) {
        ProgramInput integer = minimal(std::string(written) + "varying int v_I;\nvoid main() { gl_FragColor = vec4(float(v_I)); }\n");
        integer.vertex.bytes = "attribute vec3 a_Position;\n" + std::string(written) +
                               "varying int v_I;\nvoid main() { v_I = 3; gl_Position = vec4(a_Position, 1.0); }\n";
        const auto result = translateProgram(integer);
        if (!result) std::fprintf(stderr, "  %s\n", result.error().c_str());
        check(result && has(result->vertex, "v_I", kFlat) && has(result->fragment, "v_I", kFlat),
              (std::string("an integer varying written ") + (*written ? written : "plainly ") + "compiles flat").c_str());
    }
}

// GOAL: a fragment stage that declares a longer vector than the vertex stage gives takes the given numbers,
//       at the location they are written to, in their places, and 0 for the rest.
// WHY-THIS-SHAPE: each stage compiles alone whatever the other declares, so compiling shows nothing. The
//       fragment SPIR-V is compared with that of a shader that takes the given vector and adds the zeros
//       itself, which the translation leaves as written. v_A sorts first, so the location is not 0.
// CONTROL: backend/daemon/we_compat/shader_translate.cpp, the branch that writes the longer vector: taken
//       out (fill_out) -> all eight lines red, "FAIL: a vec2 read as a vec3 is taken where the vertex stage
//       writes it" among them; its location changed (fill_location) -> the same line; filled with 1
//       (fill_one) -> "FAIL: a vec2 read as a vec3 keeps its numbers and has 0 for the rest"; the given
//       numbers swapped (fill_swapped) -> the same line. Each restored.
void longerInputs()
{
    const std::tuple<const char*, const char*, const char*, const char*> longer[] = {
        {"vec2", "vec3", "vec3(v_Y, 0.0)", "vec4(v_X, v_A)"},
        {"float", "vec4", "vec4(v_Y, 0.0, 0.0, 0.0)", "v_X * v_A"},
        {"vec3", "vec4", "vec4(v_Y, 0.0)", "v_X * v_A"},
        {"ivec2", "ivec4", "ivec4(v_Y, 0, 0)", "vec4(v_X) * v_A"},
    };
    for (const auto& [given, read, filled, colour] : longer) {
        const auto stages = [&](const std::string& name, const std::string& declared) {
            ProgramInput in = minimal("varying float v_A;\n" + declared + "void main() { gl_FragColor = " + colour + "; }\n");
            in.vertex.bytes = std::format("attribute vec3 a_Position;\nvarying float v_A;\nvarying {0} {1};\n"
                                          "void main() {{ v_A = 1.0; {1} = {0}(2); gl_Position = vec4(a_Position, 1.0); }}\n",
                                          given, name);
            return translateProgram(in);
        };
        const auto tested = stages("v_X", std::format("varying {} v_X;\n", read));
        const auto byHand = stages("v_Y", std::format("varying {} v_Y;\n{} v_X = {};\n", given, read, filled));
        if (!byHand) {
            harnessFailure("the shader that adds the zeros itself did not compile: " + byHand.error());
            continue;
        }
        if (!tested) std::fprintf(stderr, "  %s\n", tested.error().c_str());
        const std::string what = std::format("a {} read as a {} ", given, read);
        check(tested && readSpirv(tested->vertex).decoration("v_X", kLocation) == 1u &&
                  readSpirv(tested->fragment).decoration("wpx_given1", kLocation) == 1u,
              (what + "is taken where the vertex stage writes it").c_str());
        check(tested && withoutNames(tested->fragment) == withoutNames(byHand->fragment),
              (what + "keeps its numbers and has 0 for the rest").c_str());
    }
}

// GOAL: shapes the description cannot hold are refused with their own reason: one name a sampler in
//       one stage and a value or a varying in the other; a matrix or array vertex input; a 17th vertex
//       input; more than 32 interface locations; g_Texture01 and an array of samplers; a name or
//       annotation longer than a decoded program may hold (so every program returned decodes).
// WHY-THIS-SHAPE: each matched by its reason, and each limit is also taken at the limit and compiled,
//       so a bound moved down by one fails as well as one moved up.
// CONTROL: backend/daemon/we_compat/shader_translate.cpp, each test removed alone: the roles map
//       (roles) -> "FAIL: a sampler in one stage and a value in the other"; columns/arraySize on vertex
//       inputs (attr_shape) -> "FAIL: a matrix vertex input"; location >= kMaxVertexInputLocations
//       (attr_count) -> "FAIL: a 17th vertex input"; the varying location bound (varying_count) -> "FAIL:
//       33 interface locations"; the leading-zero refusal made to accept slot 1 (leading_zero) -> "FAIL:
//       g_Texture01"; the sampler-array test (sampler_array) -> "FAIL: an array of samplers"; the `fits`
//       test (fits) -> "FAIL: a 5000-byte material name". Each restored.
void shapes()
{
    ProgramInput kinds = minimal("uniform sampler2D g_Texture1;\nvoid main() { gl_FragColor = texture(g_Texture1, vec2(0)); }\n");
    kinds.vertex.bytes = "attribute vec3 a_Position;\nuniform float g_Texture1;\nvoid main() { gl_Position = vec4(a_Position, g_Texture1); }\n";
    refusedFor(translateProgram(kinds), "different types", "a sampler in one stage and a value in the other");
    ProgramInput kinds2 = minimal("uniform float v_X;\nvoid main() { gl_FragColor = vec4(v_X); }\n");
    kinds2.vertex.bytes = "attribute vec3 a_Position;\nvarying float v_X;\nvoid main() { v_X = 1.0; gl_Position = vec4(a_Position, 1.0); }\n";
    refusedFor(translateProgram(kinds2), "different types", "a varying in one stage and a uniform in the other");

    const auto withVertex = [](std::string vertex) {
        ProgramInput in = minimal("void main() { gl_FragColor = vec4(1.0); }\n");
        in.vertex.bytes = std::move(vertex);
        return in;
    };
    refusedFor(translateProgram(withVertex("attribute mat4 a_M;\nvoid main() { gl_Position = a_M[0]; }\n")), "as a matrix or an array",
               "a matrix vertex input");
    refusedFor(translateProgram(withVertex("attribute vec4 a_A[2];\nvoid main() { gl_Position = a_A[0]; }\n")), "as a matrix or an array",
               "an array vertex input");
    const auto inputs = [](int n) {
        std::string text, sum = "vec4(0.0)";
        for (int i = 0; i < n; ++i) {
            text += std::format("attribute vec4 a_{};\n", i);
            sum += std::format(" + a_{}", i);
        }
        return text + "void main() { gl_Position = " + sum + "; }\n";
    };
    const auto sixteen = translateProgram(withVertex(inputs(16)));
    if (!sixteen) std::fprintf(stderr, "  %s\n", sixteen.error().c_str());
    check(sixteen && sixteen->attributes.size() == 16, "16 vertex inputs compile");
    refusedFor(translateProgram(withVertex(inputs(17))), "more than the 16 vertex inputs", "a 17th vertex input");

    const auto varyings = [](int n) {
        std::string decl, write, read = "vec4(0.0)";
        for (int i = 0; i < n; ++i) {
            decl += std::format("varying vec4 v_{};\n", i);
            write += std::format("v_{} = vec4(0.0); ", i);
            read += std::format(" + v_{}", i);
        }
        ProgramInput in = minimal(decl + "void main() { gl_FragColor = " + read + "; }\n");
        in.vertex.bytes = "attribute vec3 a_Position;\n" + decl + "void main() { " + write + "gl_Position = vec4(a_Position, 1.0); }\n";
        return in;
    };
    const auto at32 = translateProgram(varyings(32));
    if (!at32) std::fprintf(stderr, "  %s\n", at32.error().c_str());
    check(at32 && at32->varyingLocations == 32, "32 interface locations compile");
    refusedFor(translateProgram(varyings(33)), "more than 32 interface locations", "33 interface locations");

    refusedFor(translateProgram(minimal("uniform sampler2D g_Texture01;\nvoid main() { gl_FragColor = texture(g_Texture01, vec2(0)); }\n")),
               "without a leading zero", "g_Texture01");
    refusedFor(translateProgram(minimal("uniform sampler2D g_Texture0[2];\nvoid main() { gl_FragColor = texture(g_Texture0[0], vec2(0)); }\n")),
               "as an array", "an array of samplers");
    refusedFor(translateProgram(minimal("uniform float g_A; // {\"material\":\"" + std::string(5000, 'm') +
                                        "\"}\nvoid main() { gl_FragColor = vec4(g_A); }\n")),
               "with more than", "a 5000-byte material name");
}

// GOAL: a combo named after one of the dialect header's macros is refused when a request gives it,
//       when an annotation declares it, and when a texture's combo names it on a bound slot; on an
//       unbound slot it is not checked, compiles, and is left undefined. A request combo that is not
//       an identifier is still refused as one.
// WHY-THIS-SHAPE: each site separately, matched by the site's wording ("is given" / "declares"); the
//       unbound case compiles and shows the name absent from the defines.
// CONTROL: backend/daemon/we_compat/shader_translate.cpp defines(), each `ours(...)` call removed alone:
//       the request's (macro_request) -> "FAIL: a request combo cast2"; the annotation's
//       (macro_annotation) -> "FAIL: an annotation combo CASTF"; the texture's (macro_texture) -> "FAIL:
//       a texture combo CAST2 on a bound slot"; the bound-slot skip removed (macro_unbound) -> "FAIL: a
//       texture combo CAST2 on an unbound slot compiles, undefined". Each restored.
void headerMacros()
{
    ProgramInput request = minimal("void main() { gl_FragColor = vec4(1.0); }\n");
    request.request.combos = {{"cast2", 1}};
    refusedFor(translateProgram(request), "is given the combo \"cast2\", which is one of the dialect's own macros", "a request combo cast2");
    refusedFor(translateProgram(minimal("// [COMBO] {\"material\":\"x\",\"combo\":\"CASTF\",\"type\":\"options\",\"default\":0}\n"
                                        "void main() { gl_FragColor = vec4(1.0); }\n")),
               "declares the combo \"CASTF\", which is one of the dialect's own macros", "an annotation combo CASTF");
    ProgramInput texture = minimal("uniform sampler2D g_Texture1; // {\"combo\":\"CAST2\"}\n"
                                   "void main() { gl_FragColor = texture(g_Texture1, vec2(0)) + CAST4(0.0); }\n");
    const auto unbound = translateProgram(texture);
    if (!unbound) std::fprintf(stderr, "  %s\n", unbound.error().c_str());
    check(unbound && !unbound->defines.contains("CAST2"), "a texture combo CAST2 on an unbound slot compiles, undefined");
    texture.request.boundTextures[1] = true;
    refusedFor(translateProgram(texture), "declares the combo \"CAST2\", which is one of the dialect's own macros",
               "a texture combo CAST2 on a bound slot");
    request.request.combos = {{"A B", 1}};
    refusedFor(translateProgram(request), "is not a name", "a request combo that is not a name");
}

// GOAL (P4.263): the translator's scalar helper overloads (max(float,vecN), min, pow(vecN,float)) are
//       left out where the shader defines the same signature itself, or has a file-scope variable of
//       that name, so such a shader compiles as written; and a compiler request is tagged WPXSHIN3, one
//       carrying another tag being refused by its tag.
// WHY-THIS-SHAPE: each shader is one GLSL refuses if the helper is added beside it (a second
//       definition of one signature; a function sharing a variable's name), or left out. Compiling is not
//       enough to show that: a refused stage is tried again without the helpers, with HLSL's conversions,
//       where sign(x) / 2 is 0 and not GLSL's half. So each is compared with itself dividing by 2.0.
//       The tag is changed in an otherwise valid request, so a refusal for any other reason does not pass.
// CONTROL: T41a, control_batch.sh, --phase overloadsAndTag, each restored.
//       backend/daemon/we_compat/shader_translate.cpp, the kScalarOverloads skip made
//       `ownOverloads.contains(name)` only -> "FAIL: a shader defining max(float,vec3) itself compiles as
//       written"; made `ownOverloads.contains(overload.signature)` only -> "FAIL: a shader with a file-scope
//       variable named pow compiles as written"; the pow(vec3,float) helper removed -> "FAIL: a shader calling
//       pow(vec3,float) without defining it compiles through the helper".
//       backend/daemon/we_compat/shader_program.cpp kInputMagic made "WPXSHIN1" -> "FAIL: a compiler request
//       is tagged WPXSHIN3" (T71a) and "FAIL: a request tagged WPXSHIN1 is refused by its tag".
void overloadsAndTag()
{
    const auto asWritten = [](const std::string& globals, const std::string& colour, const char* what) {
        const auto dividedBy = [&](const char* two) {
            return translateProgram(minimal("uniform float g_S;\n" + globals + "void main() { gl_FragColor = vec4(" + colour +
                                            ", sign(g_S) / " + two + "); }\n"));
        };
        const auto whole = dividedBy("2");
        const auto fraction = dividedBy("2.0");
        const bool same = whole && fraction && whole->fragment == fraction->fragment;
        check(same, what);
        if (!same) std::fprintf(stderr, "  %s\n", whole ? "compiled with HLSL's conversions" : whole.error().c_str());
    };
    asWritten("vec3 max(float a, vec3 b) { return b; }\n", "max(0.5, vec3(1.0))",
              "a shader defining max(float,vec3) itself compiles as written");
    asWritten("float pow = 0.5;\n", "vec3(pow)", "a shader with a file-scope variable named pow compiles as written");
    asWritten("", "pow(vec3(0.5), 2.0)", "a shader calling pow(vec3,float) without defining it compiles through the helper");

    std::string bytes = encodeInput(minimal("void main() { gl_FragColor = vec4(1.0); }\n"));
    check(bytes.starts_with("WPXSHIN3"), "a compiler request is tagged WPXSHIN3");
    check(decodeInput(bytes).has_value(), "the tagged request decodes");
    bytes.replace(0, 8, "WPXSHIN1");
    const auto other = decodeInput(bytes);
    check(!other && other.error().find("magic") != std::string::npos, "a request tagged WPXSHIN1 is refused by its tag");
    if (other) std::fprintf(stderr, "  decoded\n");
    else if (other.error().find("magic") == std::string::npos) std::fprintf(stderr, "  %s\n", other.error().c_str());
}

// ---- HLSL's silent conversions (backend/daemon/we_compat/shader_conversions.cpp) ------------------

// What every snippet below has in scope; `body` is main's, or a whole file's rest when it has its own.
ProgramInput loose(const std::string& body)
{
    ProgramInput in = minimal("uniform sampler2D g_Texture0;\nuniform float u_f;\nuniform int u_i;\nuniform vec2 u_v2;\n"
                              "uniform vec3 u_v3;\nuniform mat4 u_m;\nvarying vec4 v_T;\nvarying float v_F;\n"
                              "vec3 scaled(vec3 a, float b) { return a * b; }\nvoid fill(out vec3 a) { a = vec3(1.0); }\n" +
                              (contains(body, "main()") ? body : "void main() {\n" + body + "\n}\n"));
    in.vertex.bytes = "attribute vec3 a_Position;\nvarying vec4 v_T;\nvarying float v_F;\n"
                      "void main() { v_T = vec4(a_Position, 1.0); v_F = 0.5; gl_Position = v_T; }\n";
    return in;
}

// Whether `tested` draws what `plain`, the same shader written by hand, does. A `plain` that does not
// compile is this file's fault and says nothing of `tested`.
void sameFragment(const std::expected<Program, std::string>& tested, const std::expected<Program, std::string>& plain, const std::string& what)
{
    if (!plain) {
        harnessFailure(what + ": the hand-written shader does not compile: " + plain.error());
        return;
    }
    // The names differ where the loose shader declares what the plain one cannot.
    const bool same = tested && withoutNames(tested->fragment) == withoutNames(plain->fragment);
    check(same, what.c_str());
    if (!same) std::fprintf(stderr, "  %s: %s\n", what.c_str(), tested ? "compiled to something else" : tested.error().c_str());
}

// A shader with HLSL's loose ways, and the same one with its conversions written out.
struct Rule {
    const char* what;
    const char* loose;
    const char* plain;
};
void sameAsPlain(const Rule& rule, const char* claim)
{
    sameFragment(translateProgram(loose(rule.loose)), translateProgram(loose(rule.plain)), std::string(claim) + rule.what);
}

// GOAL: each conversion HLSL makes silently is written into a stage GLSL refuses, meaning what HLSL
//       means: the loose shader compiles to the very SPIR-V of the same shader with the conversion
//       written out by hand.
// WHY-THIS-SHAPE: compared with a hand-written shader rather than with expected text, so a conversion
//       of the wrong kind, place or order fails while its spelling is free; GLSL alone judges the
//       hand-written one, which has nothing to convert.
// CONTROL: T41a, control_batch.sh, --phase conversionRules, each break alone and restored, some 50 of them in
//       backend/daemon/we_compat/shader_conversions.cpp, so that every row went red, each at least once:
//       together() taking the longer length -> "FAIL: HLSL conversion: arithmetic on unequal vectors";
//       common() preferring signed -> "a signed and an unsigned whole number"; sign() left a fraction ->
//       "sign() as whole numbers"; combineMatrix() cutting to one side's length -> "a product of a vector
//       and a longer matrix" or "a product with a longer vector"; numberBase() giving 2 a fraction ->
//       "components of a whole number written"; `%` of two constants made a call -> "a remainder of
//       written numbers"; a shift taking the common kind -> "a shifted number keeping its kind"; overload()
//       preferring the farther -> "the closest of two definitions"; braces() converting no element ->
//       "a fraction in a list of whole numbers". backend/daemon/we_compat/shader_text.h tokenize() keeping
//       every dot in a number -> "components of a written number". In this file, a hand-written shader
//       made not to compile -> "FAIL (harness)" for its row and no FAIL of the conversion.
// COVERAGE-ASSERT: none can be made here, so run as a control: a row whose loose shader GLSL accepts as
//       written would pass whatever the conversions do. backend/daemon/we_compat/shader_translate.cpp refusing
//       at the first refusal turns every row red; a new row must go red under it too.
void conversionRules()
{
    const Rule rules[] = {
        {"a vector cut on assignment", "vec2 a = v_T; gl_FragColor = a.xyxy;", "vec2 a = vec2(v_T); gl_FragColor = a.xyxy;"},
        {"a longer and a fractional value assigned to a variable", "vec2 a; a = v_T; ivec2 b; b = u_v3; gl_FragColor = vec4(a, b);",
         "vec2 a; a = vec2(v_T); ivec2 b; b = ivec2(u_v3); gl_FragColor = vec4(a, b);"},
        {"the one component of a number written", "float a = v_T; a.x += u_f; gl_FragColor = vec4(a);", "float a = float(v_T); a += u_f; gl_FragColor = vec4(a);"},
        {"a number from a vector", "float a = v_T; gl_FragColor = vec4(a);", "float a = float(v_T); gl_FragColor = vec4(a);"},
        {"a number spread over a vector", "vec3 a = u_f; gl_FragColor = a.xyzz;", "vec3 a = vec3(u_f); gl_FragColor = a.xyzz;"},
        {"arithmetic on unequal vectors", "vec3 a = v_T * u_v3 + 1; gl_FragColor = a.xyzz;",
         "vec3 a = vec3(v_T) * u_v3 + float(1); gl_FragColor = a.xyzz;"},
        {"a longer vector in a compound assignment", "vec2 a = u_v2; a += v_T; gl_FragColor = a.xyxy;",
         "vec2 a = u_v2; a += vec2(v_T); gl_FragColor = a.xyxy;"},
        {"mix of unequal vectors", "vec3 a = mix(v_T, u_v3, u_f); gl_FragColor = a.xyzz;",
         "vec3 a = mix(vec3(v_T), u_v3, vec3(u_f)); gl_FragColor = a.xyzz;"},
        {"a whole number in a built-in our overloads hide", "gl_FragColor = vec4(max(0, u_f));", "gl_FragColor = vec4(max(0.0, u_f));"},
        {"sampling by a longer vector", "gl_FragColor = texSample2D(g_Texture0, v_T);", "gl_FragColor = texSample2D(g_Texture0, vec2(v_T));"},
        {"a whole number from a fraction", "int a = u_f * 5.0; gl_FragColor = vec4(a);", "int a = int(u_f * 5.0); gl_FragColor = vec4(a);"},
        {"a truth as a number", "float a = (u_f > 0.25) * 2.0; gl_FragColor = vec4(a);",
         "float a = float(int(u_f > 0.25)) * 2.0; gl_FragColor = vec4(a);"},
        {"a number as a condition", "gl_FragColor = vec4(0.0); if (u_i && u_f > 0.0) gl_FragColor = v_T;",
         "gl_FragColor = vec4(0.0); if (bool(u_i) && u_f > 0.0) gl_FragColor = v_T;"},
        {"a vector against a number of another kind", "float cut = v_T; vec2 a = ivec2(u_i, 2) * u_f; gl_FragColor = a.xyxy * cut;",
         "float cut = float(v_T); vec2 a = vec2(ivec2(u_i, 2)) * u_f; gl_FragColor = a.xyxy * cut;"},
        {"loose arguments to the shader's own function", "gl_FragColor = vec4(scaled(v_T, 1), 1.0);",
         "gl_FragColor = vec4(scaled(vec3(v_T), float(1)), 1.0);"},
        {"a loose return value", "vec2 cut(float a) { return vec3(a); }\nvoid main() { gl_FragColor = cut(u_f).xyxy; }\n",
         "vec2 cut(float a) { return vec2(vec3(a)); }\nvoid main() { gl_FragColor = cut(u_f).xyxy; }\n"},
        {"the closest of two definitions",
         "float pick(float a) { return a; }\nfloat pick(vec2 a) { return a.y; }\nvoid main() { vec2 c = v_T; gl_FragColor = vec4(pick(c), pick(u_i), 0.0, 1.0); }\n",
         "float pick(float a) { return a; }\nfloat pick(vec2 a) { return a.y; }\nvoid main() { vec2 c = vec2(v_T); gl_FragColor = vec4(pick(c), pick(float(u_i)), 0.0, 1.0); }\n"},
        {"a list in braces", "float cut = v_T; float w[3] = {0.25, 1, u_f}; gl_FragColor = vec4(w[u_i] * cut);",
         "float cut = float(v_T); float w[3] = float[](0.25, float(1), u_f); gl_FragColor = vec4(w[u_i] * cut);"},
        {"a fraction in a list of whole numbers", "int w[2] = {u_f, 2}; gl_FragColor = vec4(w[u_i]);", "int w[2] = int[](int(u_f), 2); gl_FragColor = vec4(w[u_i]);"},
        {"a flat list filling vectors", "vec2 o[2] = {{1.0, 2.0}, u_f, 3.0,}; gl_FragColor = o[u_i].xyxy;",
         "vec2 o[2] = vec2[](vec2(1.0, 2.0), vec2(u_f, 3.0)); gl_FragColor = o[u_i].xyxy;"},
        {"a vector in braces", "vec3 a = {u_v2, 1.0}; gl_FragColor = a.xyzz;", "vec3 a = vec3(u_v2, 1.0); gl_FragColor = a.xyzz;"},
        {"HLSL's casts and type names", "float3 a = (float3)u_f; half b = 0.5; gl_FragColor = vec4(a, b);",
         "vec3 a = vec3(u_f); float b = 0.5; gl_FragColor = vec4(a, b);"},
        {"a cast that cuts", "vec2 a = (int)u_f * (half2)v_T; gl_FragColor = a.xyxy;", "vec2 a = float(int(u_f)) * vec2(v_T); gl_FragColor = a.xyxy;"},
        {"a choice between vectors of unequal length", "vec3 a = u_f > 0.0 ? v_T : u_v3; gl_FragColor = a.xyzz;", "vec3 a = u_f > 0.0 ? vec3(v_T) : u_v3; gl_FragColor = a.xyzz;"},
        // GLSL takes these as written, so the cut vector has them converted.
        {"components of a number", "float a = v_T; gl_FragColor = vec4(u_f.xxx * a, u_f.x);", "float a = float(v_T); gl_FragColor = vec4(vec3(u_f) * a, u_f);"},
        {"a product with a longer vector", "vec3 a = mul(v_T, CAST3X3(u_m)); gl_FragColor = a.xyzz;",
         "vec3 a = mat3(u_m) * vec3(v_T); gl_FragColor = a.xyzz;"},
        {"a choice between a vector and a number", "vec3 a = u_f > 0.0 ? u_v3 : 0; gl_FragColor = a.xyzz;",
         "vec3 a = u_f > 0.0 ? u_v3 : vec3(float(0)); gl_FragColor = a.xyzz;"},
        {"an index by a fraction", "float w[2] = float[](1.0, 2.0); gl_FragColor = vec4(w[min(u_f, 1.0)]);",
         "float w[2] = float[](1.0, 2.0); gl_FragColor = vec4(w[int(min(u_f, 1.0))]);"},
        {"sign() as whole numbers", "float a = v_T; gl_FragColor = vec4(a + sign(u_f) / 2);",
         "float a = float(v_T); gl_FragColor = vec4(a + float(int(sign(u_f)) / 2));"},
        {"a static constant and a loop hint", "static const float k = 0.75;\nvoid main() { float a = v_T;\n[unroll(2)] for (int i = 0; i < 2; i++) a += k;\ngl_FragColor = vec4(a); }\n",
         "const float k = 0.75;\nvoid main() { float a = float(v_T);\nfor (int i = 0; i < 2; i++) a += k;\ngl_FragColor = vec4(a); }\n"},
        {"a global constant known at run time", "const float k = u_f * 2.0;\nvoid main() { gl_FragColor = vec4(k); }\n",
         "float k = u_f * 2.0;\nvoid main() { gl_FragColor = vec4(k); }\n"},
        {"CASTI", "gl_FragColor = vec4(CASTI(u_f));", "gl_FragColor = vec4(int(u_f));"},
        {"the bits of each component", "vec2 a = v_T; gl_FragColor = vec4(intBitsToFloat(floatBitsToInt(a) ^ 1), uintBitsToFloat(floatBitsToUint(a) ^ 2u));",
         "vec2 a = vec2(v_T); gl_FragColor = vec4(intBitsToFloat(floatBitsToInt(a) ^ 1), uintBitsToFloat(floatBitsToUint(a) ^ 2u));"},
        {"abs() of unsigned numbers", "uint k = CASTU(u_f); uint a = abs(k); uvec2 b = abs(uvec2(k, 3u)) / 2u; gl_FragColor = vec4(a, b, 1.0);",
         "uint k = uint(u_f); uint a = k; uvec2 b = uvec2(k, 3u) / 2u; gl_FragColor = vec4(a, b, 1.0);"},
        {"sign() of unsigned numbers", "uint k = CASTU(u_f); int a = sign(k) / 2; ivec2 b = sign(uvec2(k, 3u)) / 2; gl_FragColor = vec4(a, b, 1.0);",
         "uint k = uint(u_f); int a = int(sign(float(k))) / 2; ivec2 b = ivec2(sign(vec2(uvec2(k, 3u)))) / 2; gl_FragColor = vec4(a, b, 1.0);"},
        {"a product of a vector and a longer matrix", "vec3 a = mul(u_v3, u_m); gl_FragColor = a.xyzz;",
         "vec3 a = vec3(mat3x4(u_m) * u_v3); gl_FragColor = a.xyzz;"},
        {"a product of a longer matrix and a vector", "gl_FragColor = mul(u_m, u_v3);", "gl_FragColor = u_v3 * mat4x3(u_m);"},
        {"a product of unequal matrices", "mat3 a = mul(CAST3X3(u_m), u_m); gl_FragColor = a[u_i].xyzz;",
         "mat3 a = mat3(mat3x4(u_m) * mat3(u_m)); gl_FragColor = a[u_i].xyzz;"},
        {"a vector multiplied by a matrix in place", "vec3 a = u_v3; a *= CAST3X3(u_m); a += v_T; gl_FragColor = a.xyzz;",
         "vec3 a = u_v3; a *= mat3(u_m); a += vec3(v_T); gl_FragColor = a.xyzz;"},
        {"matrices changed in place", "mat3 a = CAST3X3(u_m); a /= mat3(2.0); a += a; a *= 2; a = a * (u_f > 0.25); gl_FragColor = a[u_i].xyzz;",
         "mat3 a = mat3(u_m); a /= mat3(2.0); a += a; a *= 2.0; a = a * float(u_f > 0.25); gl_FragColor = a[u_i].xyzz;"},
        {"modf", "vec2 w; vec2 a = modf(v_T, w); gl_FragColor = vec4(a, w);", "vec2 w; vec2 a = modf(vec2(v_T), w); gl_FragColor = vec4(a, w);"},
        {"frexp with a whole exponent", "int e; float a = frexp(v_T, e); gl_FragColor = vec4(a, e, 0.0, 1.0);",
         "int e; float a = frexp(float(v_T), e); gl_FragColor = vec4(a, e, 0.0, 1.0);"},
        {"sampling beside a place", "gl_FragColor = textureOffset(g_Texture0, v_T, ivec2(1)) + textureLodOffset(g_Texture0, v_T, 1, ivec2(2)) + textureGather(g_Texture0, v_T);",
         "gl_FragColor = textureOffset(g_Texture0, vec2(v_T), ivec2(1)) + textureLodOffset(g_Texture0, vec2(v_T), 1.0, ivec2(2)) + textureGather(g_Texture0, vec2(v_T));"},
        {"fetching one texel", "gl_FragColor = texelFetch(g_Texture0, ivec3(u_i), u_f) + texelFetchOffset(g_Texture0, ivec3(u_i), 0, ivec2(1));",
         "gl_FragColor = texelFetch(g_Texture0, ivec2(ivec3(u_i)), int(u_f)) + texelFetchOffset(g_Texture0, ivec2(ivec3(u_i)), 0, ivec2(1));"},
        {"bits of a whole number", "uint k = packUnorm2x16(v_T); int a = bitCount(k); gl_FragColor = vec4(unpackUnorm2x16(k >> 1), a, bitfieldExtract(u_i, 1, 2));",
         "uint k = packUnorm2x16(vec2(v_T)); int a = bitCount(k); gl_FragColor = vec4(unpackUnorm2x16(k >> 1), a, bitfieldExtract(u_i, 1, 2));"},
        {"outerProduct", "mat3x2 a = outerProduct(u_v2, u_v3); float b = v_T; gl_FragColor = vec4(a[u_i], b, 1.0);",
         "mat3x2 a = outerProduct(u_v2, u_v3); float b = float(v_T); gl_FragColor = vec4(a[u_i], b, 1.0);"},
        {"components of a written number", "gl_FragColor = vec4(2.0.xxx * v_T, 0.5f.x + 3..x);", "gl_FragColor = vec4(vec3(2.0) * vec3(v_T), 0.5 + 3.0);"},
        {"components of a whole number written", "vec3 a = 3.xxx / 2; vec2 b = 1.rr * u_f; gl_FragColor = vec4(a.xy, b);",
         "vec3 a = vec3(ivec3(3) / 2); vec2 b = vec2(ivec2(1)) * u_f; gl_FragColor = vec4(a.xy, b);"},
        {"a global constant glslang does not fold", "const float k = fma(1.0, 2.0, 3.0);\nvoid main() { gl_FragColor = vec4(k); }\n",
         "float k = fma(1.0, 2.0, 3.0);\nvoid main() { gl_FragColor = vec4(k); }\n"},
        {"variables named as HLSL's qualifiers", "float precise = v_T; precise *= 2.0; float inline = 1.0; inline++; float static = 2.0; static = precise + inline; gl_FragColor = vec4(static);",
         "float a = float(v_T); a *= 2.0; float b = 1.0; b++; float c = 2.0; c = a + b; gl_FragColor = vec4(c);"},
        {"a static constant of a function", "static const float k = 0.75; float a = v_T; gl_FragColor = vec4(a * k);",
         "const float k = 0.75; float a = float(v_T); gl_FragColor = vec4(a * k);"},
        {"array sizes after the type", "struct S { float[2] w; };\nfloat[2] both(float a) { return float[2](a, 1.0); }\nvoid main() { S s; s.w = both(v_T); gl_FragColor = vec4(s.w[u_i]); }\n",
         "struct S { float w[2]; };\nfloat[2] both(float a) { return float[2](a, 1.0); }\nvoid main() { S s; s.w = both(float(v_T)); gl_FragColor = vec4(s.w[u_i]); }\n"},
        {"a matrix cut for the shader's own function", "vec3 turn(mat3 m, vec3 v) { return m * v; }\nvoid main() { gl_FragColor = turn(u_m, u_v3).xyzz; }\n",
         "vec3 turn(mat3 m, vec3 v) { return m * v; }\nvoid main() { gl_FragColor = turn(mat3(u_m), u_v3).xyzz; }\n"},
        {"the definition taking the matrix whole",
         "float pick(mat3 m, float a) { return a; }\nfloat pick(mat4 m, float a) { return 2.0 * a; }\nvoid main() { gl_FragColor = vec4(pick(u_m, v_T)); }\n",
         "float pick(mat3 m, float a) { return a; }\nfloat pick(mat4 m, float a) { return 2.0 * a; }\nvoid main() { gl_FragColor = vec4(pick(u_m, float(v_T))); }\n"},
        {"a built-in beside the shader's own for another matrix",
         "float determinant(mat3x2 m) { return 5.0; }\nvoid main() { float a = v_T; gl_FragColor = vec4(determinant(u_m) * a); }\n",
         "float determinant(mat3x2 m) { return 5.0; }\nvoid main() { float a = float(v_T); gl_FragColor = vec4(determinant(u_m) * a); }\n"},
        {"any() beside the shader's own for whole numbers",
         "bool any(ivec3 a) { return a.x > 5; }\nvoid main() { float a = any(u_v3); gl_FragColor = vec4(a); }\n",
         "bool any(ivec3 a) { return a.x > 5; }\nvoid main() { float a = float(any(bvec3(u_v3))); gl_FragColor = vec4(a); }\n"},
        {"a signed and an unsigned whole number", "uint k = CASTU(u_f); float a = u_i < k; gl_FragColor = vec4(u_i / k, a, v_T.xy);",
         "uint k = uint(u_f); float a = float(uint(u_i) < k); gl_FragColor = vec4(uint(u_i) / k, a, v_T.xy);"},
        {"a shifted number keeping its kind", "float a = (u_i >> 1u) < 0; gl_FragColor = vec4(a);", "float a = float((u_i >> 1u) < 0); gl_FragColor = vec4(a);"},
        {"shifts of unequal length", "ivec2 a = (1 << ivec2(u_i)) + (ivec2(u_i) << ivec3(1)); gl_FragColor = vec4(a, v_T.xy);",
         "ivec2 a = (ivec2(1) << ivec2(u_i)) + (ivec2(u_i) << ivec2(ivec3(1))); gl_FragColor = vec4(a, v_T.xy);"},
        {"a remainder of written numbers", "float a = v_T; float w[5 % 3] = {a, 1}; gl_FragColor = vec4(w[u_i], -5 % 3, 0.0, 1.0);",
         "float a = float(v_T); float w[2] = float[](a, float(1)); gl_FragColor = vec4(w[u_i], -2, 0.0, 1.0);"},
        {"a truth negated and compared as a number", "float a = -(u_f > 0.5); a += (u_f > 0.25) == 1; gl_FragColor = vec4(a);",
         "float a = float(-int(u_f > 0.5)); a += float(int(int(u_f > 0.25) == 1)); gl_FragColor = vec4(a);"},
        {"numbers as loops' conditions", "int n = u_i; float a = v_T; while (n) n--; for (int i = 3; i; i--) a += 1.0; do { n++; } while (n - 4); gl_FragColor = vec4(a, n, 0.0, 1.0);",
         "int n = u_i; float a = float(v_T); while (bool(n)) n--; for (int i = 3; bool(i); i--) a += 1.0; do { n++; } while (bool(n - 4)); gl_FragColor = vec4(a, n, 0.0, 1.0);"},
        {"loose values given to a structure and an array", "struct S { float a; vec2 b; };\nvoid main() { S s = S(u_v2, v_T); float w[2] = float[2](v_T, u_i); gl_FragColor = vec4(s.a, s.b, w[u_i]); }\n",
         "struct S { float a; vec2 b; };\nvoid main() { S s = S(float(u_v2), vec2(v_T)); float w[2] = float[2](float(v_T), float(u_i)); gl_FragColor = vec4(s.a, s.b, w[u_i]); }\n"},
        {"the kinds of written numbers", "vec3 a = v_T; a *= 0x1F / 2; a += 1e1 / 4; a += 7u / 2; a += .5 + 3. / 2; gl_FragColor = a.xyzz;",
         "vec3 a = vec3(v_T); a *= float(15); a += 2.5; a += float(3u); a += 2.0; gl_FragColor = a.xyzz;"},
        {"the definition a whole number widens to",
         "float pick(int a) { return 2.0; }\nfloat pick(float a) { return a; }\nvoid main() { float b = v_T; gl_FragColor = vec4(b * pick(CASTU(u_f))); }\n",
         "float pick(int a) { return 2.0; }\nfloat pick(float a) { return a; }\nvoid main() { float b = float(v_T); gl_FragColor = vec4(b * pick(float(uint(u_f)))); }\n"},
        {"the definition a number is cut for before one it fills",
         "float pick(int a) { return float(a); }\nfloat pick(vec2 a) { return a.y; }\nvoid main() { float a = v_T; gl_FragColor = vec4(pick(u_f) * a); }\n",
         "float pick(int a) { return float(a); }\nfloat pick(vec2 a) { return a.y; }\nvoid main() { float a = float(v_T); gl_FragColor = vec4(pick(int(u_f)) * a); }\n"},
    };
    for (const Rule& rule : rules) sameAsPlain(rule, "HLSL conversion: ");
}

// GOAL: every built-in function the conversions know takes what HLSL converts its arguments to and gives a
//       result of its true kind and length; and one of constants starts a constant of the file.
// WHY-THIS-SHAPE: each row's call beside the call written out, compared as SPIR-V. `@` is each of the names
//       in turn, so a wrong entry for one name is named. The result is always used where its kind or length
//       matters, or a wrong one would compile to the same.
// CONTROL: T41a, control_batch.sh, each restored. backend/daemon/we_compat/shader_conversions.cpp
//       builtInCall(): arguments not converted, every result made an int, the longest vector's length taken,
//       the first argument's kind taken, no result a constant (every "starts a constant of the file" line);
//       and kBuiltIns: floatBitsToInt on one component -> "FAIL: a built-in is called with HLSL's
//       conversions: floatBitsToInt(u_v3) / 2", floatBitsToUint signed, intBitsToFloat and
//       uintBitsToFloat on one component, dot() a vector, texture() of a shadow a vec4, textureLodOffset's
//       offset a fraction, a 3D textureSize an ivec2, bitfieldExtract signed, and call() choosing a
//       texture's row whatever its sampler -> each the line of its own name. In this file, one
//       ofConstants() name left out -> "FAIL: every built-in's calls are compared".
// COVERAGE-ASSERT: the number of calls compared.
void conversionBuiltIns()
{
    struct Row {
        std::vector<const char*> names;
        // `a` is a float, or the vector the name of `type` says.
        const char* type;
        const char* loose;
        const char* plain;
    };
    const std::vector<const char*> angles = {"radians", "degrees", "sin", "cos", "tan", "asin", "acos", "atan", "sinh", "cosh", "tanh", "asinh", "acosh", "atanh",
                                             "exp", "log", "exp2", "log2", "sqrt", "inversesqrt", "floor", "trunc", "round", "roundEven", "ceil", "fract", "normalize"};
    const std::vector<const char*> slopes = {"dFdx", "dFdy", "fwidth", "dFdxFine", "dFdyFine", "fwidthFine", "dFdxCoarse", "dFdyCoarse", "fwidthCoarse"};
    const Row rows[] = {
        {angles, "vec3", "@(u_v3) + v_T", "@(u_v3) + vec3(v_T)"},
        {slopes, "vec3", "@(v_T.xyz) + v_T", "@(v_T.xyz) + vec3(v_T)"},
        {{"atan", "pow", "mod", "step", "reflect"}, "vec2", "@(v_T, u_v2) + u_v3", "@(vec2(v_T), u_v2) + vec2(u_v3)"},
        {{"atan", "pow", "mod", "step"}, "vec2", "@(u_f, u_v2) + @(u_v2, u_i) + u_v3", "@(vec2(u_f), u_v2) + @(u_v2, vec2(u_i)) + vec2(u_v3)"},
        {{"refract"}, "vec3", "@(v_T, u_v3, u_v2) + v_T", "@(vec3(v_T), u_v3, float(u_v2)) + vec3(v_T)"},
        {{"faceforward", "mix", "smoothstep", "fma"}, "vec3", "@(v_T, u_v3, u_f) + v_T", "@(vec3(v_T), u_v3, vec3(u_f)) + vec3(v_T)"},
        {{"length"}, "vec3", "@(u_v3) * v_T", "vec3(@(u_v3) * v_T)"},
        {{"distance", "dot"}, "vec3", "@(v_T, u_v3) * v_T", "vec3(@(vec3(v_T), u_v3) * v_T)"},
        {{"cross"}, "vec2", "@(v_T, u_v3) + u_v2", "vec2(@(vec3(v_T), u_v3)) + u_v2"},
        {{"abs"}, "vec3", "@(u_v3) + @(ivec3(u_i)) / 2 + v_T", "@(u_v3) + vec3(@(ivec3(u_i)) / 2) + vec3(v_T)"},
        {{"sign"}, "vec3", "@(ivec3(u_i)) / 2 + v_T", "vec3(@(ivec3(u_i)) / 2) + vec3(v_T)"},
        {{"min", "max"}, "vec2", "@(ivec2(u_i), ivec3(2)) / 2 + @(u_i, v_T) + u_v2", "vec2(@(ivec2(u_i), ivec2(ivec3(2))) / 2) + vec2(@(vec4(u_i), v_T)) + u_v2"},
        {{"clamp"}, "vec2", "@(u_i, 1, CASTU(u_f)) / 2 + @(v_T, 0, u_v2)", "float(@(uint(u_i), uint(1), uint(u_f)) / uint(2)) + @(vec2(v_T), vec2(0), u_v2)"},
        {{"isnan", "isinf"}, "vec3", "@(v_T)", "vec3(@(v_T))"},
        {{"lessThan", "lessThanEqual", "greaterThan", "greaterThanEqual", "equal", "notEqual"}, "vec2", "@(u_v3, ivec4(u_i))", "vec2(@(u_v3, vec3(ivec4(u_i))))"},
        {{"texture"}, "vec3", "@(g_Texture0, v_T) + @(g_Texture0, u_v3, u_v2) + @(g_Texture1, v_T) + @(g_Texture1, v_T, u_v2)",
         "vec3(@(g_Texture0, vec2(v_T)) + @(g_Texture0, vec2(u_v3), float(u_v2)) + @(g_Texture1, vec3(v_T)) + @(g_Texture1, vec3(v_T), float(u_v2)))"},
        {{"texture"}, "vec3", "@(g_Texture2, v_T) * u_v3 + @(g_Texture2, v_T, u_v2)", "@(g_Texture2, vec3(v_T)) * u_v3 + vec3(@(g_Texture2, vec3(v_T), float(u_v2)))"},
        {{"textureLod"}, "vec3", "@(g_Texture0, v_T, u_v2) + @(g_Texture1, v_T, u_v2) + @(g_Texture2, v_T, u_v2)",
         "vec3(@(g_Texture0, vec2(v_T), float(u_v2)) + @(g_Texture1, vec3(v_T), float(u_v2)) + @(g_Texture2, vec3(v_T), float(u_v2)))"},
        {{"textureGrad"}, "vec3", "@(g_Texture0, v_T, u_v3, v_T) + @(g_Texture1, v_T, v_T, u_v3) + @(g_Texture2, v_T, u_v3, v_T)",
         "vec3(@(g_Texture0, vec2(v_T), vec2(u_v3), vec2(v_T)) + @(g_Texture1, vec3(v_T), vec3(v_T), u_v3) + @(g_Texture2, vec3(v_T), vec2(u_v3), vec2(v_T)))"},
        {{"textureOffset"}, "vec3", "@(g_Texture0, v_T, ivec3(1)) + @(g_Texture0, v_T, vec2(2.0), u_v2) + @(g_Texture1, v_T, ivec4(1)) + @(g_Texture1, v_T, ivec4(1), u_v2)",
         "vec3(@(g_Texture0, vec2(v_T), ivec2(1)) + @(g_Texture0, vec2(v_T), ivec2(2), float(u_v2)) + @(g_Texture1, vec3(v_T), ivec3(1)) + @(g_Texture1, vec3(v_T), ivec3(1), float(u_v2)))"},
        {{"textureOffset"}, "vec3", "@(g_Texture2, v_T, ivec3(1)) * u_v3 + @(g_Texture2, v_T, ivec3(1), u_v2)",
         "@(g_Texture2, vec3(v_T), ivec2(1)) * u_v3 + vec3(@(g_Texture2, vec3(v_T), ivec2(1), float(u_v2)))"},
        {{"textureLodOffset"}, "vec3", "@(g_Texture0, v_T, u_v2, ivec3(1)) + @(g_Texture1, v_T, u_v2, ivec4(1)) + @(g_Texture2, v_T, u_v2, ivec3(1))",
         "vec3(@(g_Texture0, vec2(v_T), float(u_v2), ivec2(1)) + @(g_Texture1, vec3(v_T), float(u_v2), ivec3(1)) + @(g_Texture2, vec3(v_T), float(u_v2), ivec2(1)))"},
        {{"textureGradOffset"}, "vec3", "@(g_Texture0, v_T, u_v3, v_T, ivec3(1)) + @(g_Texture1, v_T, v_T, u_v3, ivec4(1)) + @(g_Texture2, v_T, u_v3, v_T, ivec3(1))",
         "vec3(@(g_Texture0, vec2(v_T), vec2(u_v3), vec2(v_T), ivec2(1)) + @(g_Texture1, vec3(v_T), vec3(v_T), u_v3, ivec3(1)) + @(g_Texture2, vec3(v_T), vec2(u_v3), vec2(v_T), ivec2(1)))"},
        {{"textureGather"}, "vec3", "@(g_Texture0, v_T) + @(g_Texture0, v_T, 1u) + @(g_Texture2, v_T, u_v2)",
         "vec3(@(g_Texture0, vec2(v_T)) + @(g_Texture0, vec2(v_T), 1) + @(g_Texture2, vec2(v_T), float(u_v2)))"},
        {{"textureGatherOffset"}, "vec3", "@(g_Texture0, v_T, ivec3(1)) + @(g_Texture0, v_T, ivec3(1), 1u) + @(g_Texture2, v_T, u_v2, ivec3(1))",
         "vec3(@(g_Texture0, vec2(v_T), ivec2(1)) + @(g_Texture0, vec2(v_T), ivec2(1), 1) + @(g_Texture2, vec2(v_T), float(u_v2), ivec2(1)))"},
        {{"texelFetch"}, "vec3", "@(g_Texture0, v_T, u_f) + @(g_Texture1, v_T, u_f)", "vec3(@(g_Texture0, ivec2(v_T), int(u_f)) + @(g_Texture1, ivec3(v_T), int(u_f)))"},
        {{"texelFetchOffset"}, "vec3", "@(g_Texture0, v_T, u_f, ivec3(1)) + @(g_Texture1, v_T, u_f, ivec4(1))",
         "vec3(@(g_Texture0, ivec2(v_T), int(u_f), ivec2(1)) + @(g_Texture1, ivec3(v_T), int(u_f), ivec3(1)))"},
        {{"textureSize"}, "vec2", "@(g_Texture0, u_f) / 2 + @(g_Texture1, u_f) / 2 + @(g_Texture2, u_f) / 2",
         "vec2(@(g_Texture0, int(u_f)) / 2 + ivec2(@(g_Texture1, int(u_f)) / 2) + @(g_Texture2, int(u_f)) / 2)"},
        {{"textureQueryLod"}, "vec2", "@(g_Texture0, v_T) + @(g_Texture1, v_T) + @(g_Texture2, v_T) + u_v3",
         "@(g_Texture0, vec2(v_T)) + @(g_Texture1, vec3(v_T)) + @(g_Texture2, vec2(v_T)) + vec2(u_v3)"},
        {{"textureQueryLevels"}, "vec2", "(@(g_Texture0) + @(g_Texture1) + @(g_Texture2)) / 2 + u_v3", "vec2(float((@(g_Texture0) + @(g_Texture1) + @(g_Texture2)) / 2) + u_v3)"},
        {{"floatBitsToInt"}, "vec2", "@(u_v3) / 2", "vec2(@(u_v3) / 2)"},
        // A remainder tells an unsigned number from a signed one, for which it needs a function of ours.
        {{"floatBitsToUint"}, "vec2", "@(u_v3) % 2", "vec2(@(u_v3) % 2u)"},
        {{"intBitsToFloat"}, "vec2", "@(ivec3(u_i)) + v_T", "vec2(@(ivec3(u_i)) + vec3(v_T))"},
        {{"uintBitsToFloat"}, "vec2", "@(uvec3(u_i)) + v_T", "vec2(@(uvec3(u_i)) + vec3(v_T))"},
        {{"packUnorm2x16", "packSnorm2x16", "packHalf2x16"}, "vec2", "@(v_T) % 2", "vec2(float(@(vec2(v_T)) % 2u))"},
        {{"packUnorm4x8", "packSnorm4x8"}, "vec2", "@(v_T) % 2 + u_v3", "vec2(float(@(v_T) % 2u) + u_v3)"},
        {{"unpackUnorm2x16", "unpackSnorm2x16", "unpackHalf2x16"}, "vec2", "@(u_i) + u_v3", "@(uint(u_i)) + vec2(u_v3)"},
        {{"unpackUnorm4x8", "unpackSnorm4x8"}, "vec3", "@(u_i) * u_v3", "vec3(@(uint(u_i))) * u_v3"},
        {{"bitCount", "findLSB", "findMSB"}, "vec2", "@(uvec3(u_i)) / 2", "vec2(@(uvec3(u_i)) / 2)"},
        {{"bitfieldReverse"}, "vec2", "@(uvec3(u_i)) % 2", "vec2(@(uvec3(u_i)) % 2u)"},
        {{"bitfieldExtract"}, "vec2", "@(uvec3(u_i), u_f, 2u) % 2", "vec2(@(uvec3(u_i), int(u_f), 2) % 2u)"},
        {{"bitfieldInsert"}, "vec2", "@(uvec3(u_i), ivec2(u_i), u_f, 2u) % 2", "vec2(@(uvec2(uvec3(u_i)), uvec2(ivec2(u_i)), int(u_f), 2) % 2u)"},
    };
    int compared = 0;
    const auto named = [](std::string text, const char* name) {
        for (std::size_t at; (at = text.find('@')) != std::string::npos;) text.replace(at, 1, name);
        return text;
    };
    const std::string samplers = "uniform sampler3D g_Texture1;\nuniform sampler2DComparison g_Texture2;\n";
    for (const Row& row : rows) {
        for (const char* name : row.names) {
            const auto program = [&](const char* call, const char* cut) {
                return translateProgram(loose(std::format("{}void main() {{ float cut = {}; {} a = {}; gl_FragColor = cut * a.xyxy + a.{}; }}\n", samplers, cut, row.type,
                                                          named(call, name), std::string_view(row.type) == "vec2" ? "yyyy" : "zzzz")));
            };
            sameFragment(program(row.loose, "v_T"), program(row.plain, "float(v_T)"), std::format("a built-in is called with HLSL's conversions: {}", named(row.loose, name)));
            ++compared;
        }
    }
    const auto ofConstants = [&](const std::vector<const char*>& names, std::string_view arguments) {
        for (const char* name : names) {
            const auto program = [&](const char* cut) {
                return translateProgram(loose(std::format("const float k = {}({});\nvoid main() {{ float a = {}; gl_FragColor = vec4(a * k); }}\n", name, arguments, cut)));
            };
            sameFragment(program("v_T"), program("float(v_T)"), std::format("a built-in of constants starts a constant of the file: {}", name));
            ++compared;
        }
    };
    ofConstants(angles, "0.5");
    ofConstants({"atan", "pow", "mod", "step", "reflect", "distance", "dot", "min", "max"}, "0.5, 0.25");
    ofConstants({"mix", "smoothstep", "clamp", "faceforward", "refract"}, "0.5, 0.25, 0.75");
    ofConstants({"abs", "sign", "length"}, "0.5");
    check(compared == 146, "every built-in's calls are compared");
    if (compared != 146)std::fprintf(stderr, "  %d calls compared\n", compared);
}

// The GLSL the conversions make of a file of `globals` and a main of `body`, blanks taken out.
std::string convertedText(const std::string& globals, const std::string& body)
{
    const auto out = writeConversions("#version 450\nlayout(location = 0) in vec4 v_T;\nlayout(location = 0) out vec4 c;\n"
                                      "layout(std140, set = 0, binding = 0) uniform WpxParameters {\n"
                                      "layout(offset = 0) float u_f;\nlayout(offset = 16) vec3 u_v3;\n};\n" +
                                      globals + "\nvoid main() { " + body + " }\n");
    if (!out) return "refused: " + out.error();
    std::string packed;
    for (const char ch : *out) {
        if (ch != ' ' && ch != '\n') packed += ch;
    }
    return packed;
}

// GOAL: the conversions that need a function of ours say what HLSL defines: % on fractions, and on
//       whole numbers, takes its sign from the first operand; a whole number changed by a fraction is
//       worked out as a fraction and then cut; vectors compare and choose component by component;
//       so do && and ||; a truth is gathered by &=, |= and ^=; dot() of whole numbers is one; sincos,
//       rcp, mad, ldexp and frexp; and an input written to becomes a variable that starts as the input.
// WHY-THIS-SHAPE: on the text, as no plain shader compiles to the same SPIR-V once a function of ours
//       is in it; the same snippets must also compile, so text glslang refuses does not pass.
// CONTROL: T41a, control_batch.sh, --phase conversionFunctions, each restored, every row red at least once:
//       backend/daemon/we_compat/shader_conversions.cpp remainder() using floor() -> "FAIL: HLSL function: %
//       on fractions"; its whole-number form made `%` -> "% on whole numbers"; compound() cutting the right
//       side first -> "a whole number changed by a fraction"; wpx_select's mix() turned round -> "a choice
//       by each component"; wpx_and and wpx_or exchanged -> "&& by each component"; write() not starting
//       the variable as the input -> "an input written to"; modf not calling write() -> "modf into an
//       input"; dot() of whole numbers left to GLSL -> "dot() of whole numbers"; and sincos, rcp, ldexp,
//       frexp, |=, &= and %= each given a wrong body or none -> the line of its own name.
void conversionFunctions()
{
    struct Case {
        const char* what;
        const char* body;
        std::vector<std::string> parts;
    };
    const Case cases[] = {
        {"% on fractions", "float a = u_f % 3; c = vec4(a);", {"wpx_remainder(u_f,float(3))", "floatwpx_remainder(floata,floatb){returna-b*trunc(a/b);}"}},
        {"% on whole numbers", "int i = int(u_f) % 3; float cut = v_T; c = vec4(i * cut);", {"wpx_remainder(int(u_f),3)", "intwpx_remainder(inta,intb){returna-b*(a/b);}"}},
        {"a whole number changed by a fraction", "int i = 4; i *= 1.75; c = vec4(i);",
         {"wpx_set_multiply(i,1.75);", "intwpx_set_multiply(inoutinta,floatb){a=int(float(a)*b);returna;}"}},
        {"a fraction changed by %=", "float a = 4.5; a %= 2; c = vec4(a);",
         {"wpx_set_remainder(a,float(2));", "floatwpx_set_remainder(inoutfloata,floatb){a=float(float(a)-b*trunc(float(a)/b));returna;}"}},
        {"a choice by each component", "vec3 a = u_v3 > 0.5 ? u_v3 : v_T; c = a.xyzz;",
         {"wpx_select(greaterThan(u_v3,vec3(0.5)),u_v3,vec3(v_T))", "vec3wpx_select(bvec3c,vec3a,vec3b){returnmix(b,a,c);}"}},
        {"vectors compared for equality", "float a = any(u_v3 == v_T); c = vec4(a);", {"float(any(equal(u_v3,vec3(v_T))))"}},
        {"sincos", "float s, o; sincos(v_T, s, o); c = vec4(s, o, 0.0, 1.0);", {"wpx_sincos(float(v_T),s,o)", "{s=sin(x);c=cos(x);}"}},
        {"rcp and mad", "c = vec4(rcp(u_v3), mad(u_f, 2, 1.0));",
         {"wpx_rcp(u_v3)", "returnvec3(1.0)/x;", "wpx_mad(u_f,float(2),1.0)", "returna*b+c;"}},
        {"an input written to", "v_T.xy *= 2.0; c = v_T;",
         {"layout(location=0)invec4wpx_in_v_T;vec4v_T=wpx_in_v_T;", "v_T.xy*=2.0;c=v_T;"}},
        {"modf into an input", "float a = modf(u_f, v_T.x); c = vec4(a, v_T.x, 0.0, 1.0);",
         {"vec4v_T=wpx_in_v_T;", "floata=modf(u_f,v_T.x);"}},
        {"&& by each component","float a = any(u_v3 > 0.0 && v_T < 1.0); c = vec4(a);",
         {"any(wpx_and(greaterThan(u_v3,vec3(0.0)),bvec3(lessThan(v_T,vec4(1.0)))))", "bvec3wpx_and(bvec3a,bvec3b){returnbvec3(uvec3(a)&uvec3(b));}"}},
        {"|| of a truth and a vector", "float a = all(u_f > 0.5 || u_v3 > 0.0); c = vec4(a);",
         {"all(wpx_or(bvec3(u_f>0.5),greaterThan(u_v3,vec3(0.0))))", "bvec3wpx_or(bvec3a,bvec3b){returnbvec3(uvec3(a)|uvec3(b));}"}},
        {"a truth gathered by |=", "bool h = false; h |= u_f > 0.5; c = vec4(float(h));",
         {"wpx_set_or(h,int(u_f>0.5));", "boolwpx_set_or(inoutboola,intb){a=bool(int(a)|b);returna;}"}},
        {"truths gathered by &= and ^=", "bvec3 h = bvec3(true); h &= u_v3 > 0.5; h ^= true; c = vec4(float(all(h)));",
         {"wpx_set_and(h,ivec3(greaterThan(u_v3,vec3(0.5))));", "wpx_set_xor(h,ivec3(int(true)));",
          "bvec3wpx_set_and(inoutbvec3a,ivec3b){a=bvec3(ivec3(a)&b);returna;}", "a=bvec3(ivec3(a)^b);"}},
        {"dot() of whole numbers", "int i = dot(ivec2(int(u_f)), ivec3(3)) / 2; c = vec4(float(i));",
         {"wpx_dot(ivec2(int(u_f)),ivec2(ivec3(3)))/2", "intwpx_dot(ivec2a,ivec2b){returna.x*b.x+a.y*b.y;}"}},
        {"ldexp", "float a = ldexp(v_T, 2); c = vec4(ldexp(u_v3, u_f), a);",
         {"wpx_ldexp(u_v3,vec3(u_f))", "vec3wpx_ldexp(vec3x,vec3e){returnx*exp2(e);}", "=float(wpx_ldexp(v_T,vec4(2)));"}},
        {"frexp with a fraction for its exponent", "vec2 e; vec2 a = frexp(v_T, e); c = vec4(a, e);",
         {"wpx_frexp(vec2(v_T),e)", "vec2wpx_frexp(vec2x,outvec2e){ivec2i;vec2m=frexp(x,i);e=vec2(i);returnm;}"}},
    };
    for (const Case& one : cases) {
        const std::string text = convertedText("", one.body);
        bool all = true;
        for (const std::string& part : one.parts) all = all && contains(text, part);
        const std::string what = std::string("HLSL function: ") + one.what;
        check(all, what.c_str());
        if (!all) std::fprintf(stderr, "  %s: %s\n", one.what, text.c_str());
        std::string body = one.body;
        for (std::size_t at = 0; (at = body.find("c = ", at)) != std::string::npos; at += 8) body.replace(at, 4, "gl_FragColor = ");
        const auto program = translateProgram(loose(body));
        check(program.has_value(), (what + " compiles").c_str());
        if (!program) std::fprintf(stderr, "  %s\n", program.error().c_str());
    }
}

// GOAL: what HLSL refuses too, and what the conversions do not read, stays refused, and the refusal
//       opens with why converting did not help and then gives the errors the stage had as written.
// WHY-THIS-SHAPE: each is matched by its own reason, so one refused for another fails. The last shader
//       has more errors as written than a log line holds: whoever shows a refusal cuts its end.
// CONTROL: T41a, control_batch.sh, --phase conversionRefusals, each restored, every row red at least once:
//       backend/daemon/we_compat/shader_conversions.cpp convert() taking a shorter vector -> "FAIL: refused
//       with why, then its errors as written: a shorter vector where a longer is wanted"; condition()
//       taking a vector -> "a vector as a condition"; overload()'s ambiguity test gone -> "a call fitting
//       two definitions alike"; a textureProj row added to kBuiltIns -> "a built-in left out"; matrix *=
//       matrix let through -> "matrices multiplied in place"; T41b: overload()'s distance() not comparing
//       arrays' sizes, or spelled() leaving the size out -> "an array of another size than a function takes";
//       and the test behind each other row gone.
//       backend/daemon/we_compat/shader_translate.cpp refuse() leaving out the errors as written -> every
//       row; giving them first -> "FAIL: what stops a shader with many errors as written is at its
//       refusal's start".
void conversionRefusals()
{
    struct Case {
        const char* what;
        const char* body;
        const char* second;
    };
    const Case cases[] = {
        {"a shorter vector where a longer is wanted", "vec4 a = u_v3; gl_FragColor = a;", "gives a vec3 where a vec4 is wanted"},
        {"a vector made of too little", "gl_FragColor = vec4(u_v3);", "do not fill it"},
        {"a component a vector lacks", "gl_FragColor = u_v2.xyzx;", "takes .xyzx of a vec2"},
        {"an unknown function", "gl_FragColor = vec4(nothing(1.0));", "calls nothing(float), which the shader does not define and this player does not know"},
        // A real form of it, so only its being left out refuses the stage; the cut vector has it converted.
        {"a built-in left out", "float a = v_T; gl_FragColor = textureProj(g_Texture0, v_T) * a;", "calls textureProj(sampler, vec4), which the shader does not define"},
        {"a whole part given to a whole number", "int w; gl_FragColor = vec4(modf(v_T, w));", "calls modf(vec4, int), which the shader does not define"},
        {"an unknown name", "gl_FragColor = vec4(nowhere);", "uses nowhere, which nothing declares"},
        {"a vector as a condition", "gl_FragColor = v_T; if (u_v3) gl_FragColor = vec4(0.0);", "tests a vec3"},
        {"vectors joined by && as a condition", "gl_FragColor = v_T; if (u_v2 > 0.0 && u_v2 < 1.0) gl_FragColor = vec4(0.0);", "tests a bvec2"},
        {"vectors joined by ^^", "gl_FragColor = vec4(all(u_v2 > 0.0 ^^ u_v2 < 1.0));", "tests a bvec2"},
        {"a component a written number lacks", "vec2 a = 3.xy; gl_FragColor = a.xyxy;", "takes .xy of a int"},
        {"a truth added to", "bool b = true; b += 1; gl_FragColor = vec4(b);", "applies += to a bool and a int"},
        {"a vector multiplied in place by a smaller matrix", "vec4 a = v_T; a *= CAST3X3(u_m); gl_FragColor = a;", "applies *= to a vec4 and a mat3x3"},
        {"whole numbers multiplied in place by a matrix", "ivec3 a = ivec3(1); a *= CAST3X3(u_m); gl_FragColor = vec4(a, 1);", "applies *= to a ivec3 and a mat3x3"},
        {"matrices multiplied in place", "mat3 a = CAST3X3(u_m); a *= a; float b = v_T; gl_FragColor = vec4(a[0], b);", "applies *= to a mat3x3 and a mat3x3"},
        {"a smaller matrix than a function takes", "vec4 turn(mat4 m) { return m[0]; }\nvoid main() { gl_FragColor = turn(CAST3X3(u_m)); }\n", "calls turn(mat3x3), which the shader does not define"},
        {"an array of another size than a function takes", "float f(float a[2]) { return a[0]; }\nvoid main() { float p[3] = float[](1.0, 2.0, 3.0); gl_FragColor = vec4(f(p)); }\n",
         "calls f(float[3]), which the shader does not define"},
        {"bits of a fraction", "int a = u_f & 1; gl_FragColor = vec4(a);", "applies & to a float and a int"},
        {"a vector written into a longer variable", "vec4 a; fill(a); gl_FragColor = a;", "calls fill(vec4), which the shader does not define"},
        {"a matrix made from one number by a cast", "mat2 a = (mat2)u_f; gl_FragColor = a[0].xyxy;", "gives a float where a mat2x2 is wanted"},
        {"a call fitting two definitions alike",
         "float pick(vec2 a, vec3 b) { return 1.0; }\nfloat pick(vec3 a, vec2 b) { return 2.0; }\nvoid main() { gl_FragColor = vec4(pick(v_T, v_T)); }\n",
         "fits more than one definition"},
        {"braces that do not fill", "vec3 a = {1.0, 2.0}; gl_FragColor = a.xyzz;", "does not fill its type"},
        {"braces whose values straddle", "vec2 a[2] = {1.0, u_v2, 2.0}; gl_FragColor = a[0].xyxy;", "straddle"},
        {"a structure in braces", "struct S { float a; };\nvoid main() { S s = {u_v3}; gl_FragColor = vec4(s.a); }\n", "gives a structure a list in braces"},
        {"a parameter written to", "u_f = v_T; gl_FragColor = vec4(u_f);", "shaders/m.frag:12: error: 'assign' :  l-value required"},
        {"a run-time constant written to", "const float k = u_f;\nvoid main() { k = 1.0; gl_FragColor = vec4(k); }\n", "writes to a constant"},
        {"an attribute that is no hint", "[numthreads(1)] gl_FragColor = v_T;", "an attribute this player does not read"},
        {"an output semantic", "float4 shade() : COLOR { return v_T; }\nvoid main() { gl_FragColor = shade(); }\n", "belongs"},
    };
    for (const Case& one : cases) {
        const auto program = translateProgram(loose(one.body));
        const std::string what = std::string("refused with why, then its errors as written: ") + one.what;
        const std::size_t asWritten = program ? std::string::npos : program.error().find(".\nAs written: shaders/m.frag:");
        const bool held = asWritten != std::string::npos && program.error().starts_with("The shader m does not compile with HLSL's conversions: ") &&
                          program.error().find(one.second) < asWritten;
        check(held, what.c_str());
        if (!held) std::fprintf(stderr, "  %s: %s\n", one.what, program ? "compiled" : program.error().c_str());
    }

    std::string many;
    for (int i = 0; i < 15; ++i) many += std::format("vec3 a{} = v_T;\n", i);
    const auto program = translateProgram(loose(many + "gl_FragColor = vec4(nothing(a0));"));
    const std::size_t why = program ? std::string::npos : program.error().find("calls nothing(vec3)");
    check(why < 100 && program.error().size() > 1500, "what stops a shader with many errors as written is at its refusal's start");
    if (why >= 100) std::fprintf(stderr, "  %s\n", program ? "compiled" : program.error().c_str());
}

// GOAL: a function's `static` variable is translated, as an ordinary one of the function, where that gives
//       what HLSL's single start does: nothing writes to it, and its value reads only constants, uniforms
//       and other such variables. Whatever writes to it, by any route, or may start it differently at
//       another call, refuses the shader for that reason.
// WHY-THIS-SHAPE: the translated ones are compared with the same shader written by hand, so one given
//       another value fails. Every refused one is valid but for `static`: the same text without the word
//       must compile, so a row refused for anything else cannot pass.
// CONTROL: T41a, control_batch.sh, --phase conversionStatics, each restored, every row red at least once.
//       backend/daemon/we_compat/shader_conversions.cpp: write() not asking for Fixed::Static -> every
//       "written" and "given" row; write() left out of assignment(), or of its compound form alone, of step(),
//       of call()'s out parameters, sincos (each result), modf and frexp, and the variable lost by a cast, a
//       component, an element, a member or brackets -> "FAIL: a function's static variable is refused: " and
//       that route's row; primary() or call() not setting m_varies, or declaration() not refusing a value
//       that varies -> the "started" rows; declaration() starting m_varies false -> "FAIL: a function's
//       static variable without a value"; not starting it again -> "... is translated: after a value that
//       varies was read"; refusing what GLSL does not fold -> "... is translated: of any()".
//       backend/daemon/we_compat/shader_translate.cpp keeping its own overloads for the second compile ->
//       "... is translated: of a built-in our own helpers share a name with".
void conversionStatics()
{
    const Rule rules[] = {
        {"of a built-in GLSL does not fold", "static const mat3 t = transpose(mat3(2.0)); float a = v_T; gl_FragColor = vec4(t[u_i], a);",
         "const mat3 t = transpose(mat3(2.0)); float a = float(v_T); gl_FragColor = vec4(t[u_i], a);"},
        {"of any()", "static const bool t = any(bvec2(true)); float a = v_T; gl_FragColor = vec4(t ? a : 0.0);",
         "const bool t = any(bvec2(true)); float a = float(v_T); gl_FragColor = vec4(t ? a : 0.0);"},
        {"of a uniform", "float by(float a) { static const float k = u_f * 2; return a * k; }\nvoid main() { gl_FragColor = vec4(by(v_T)); }\n",
         "float by(float a) { const float k = u_f * float(2); return a * k; }\nvoid main() { gl_FragColor = vec4(by(float(v_T))); }\n"},
        {"of a texture at a uniform place", "static const vec4 t = texSample2D(g_Texture0, u_v3); gl_FragColor = t;",
         "const vec4 t = texSample2D(g_Texture0, vec2(u_v3)); gl_FragColor = t;"},
        {"of a run-time constant of the file", "const float k = u_f;\nvoid main() { static float s = k; gl_FragColor = vec4(s); }\n",
         "float k = u_f;\nvoid main() { float s = k; gl_FragColor = vec4(s); }\n"},
        {"not const, never written", "static float q = 2.0; float a = v_T; gl_FragColor = vec4(a * q);",
         "float q = 2.0; float a = float(v_T); gl_FragColor = vec4(a * q);"},
        {"a table", "static float w[3] = {0.25, 1, u_f}; gl_FragColor = vec4(w[u_i]);",
         "float w[3] = float[](0.25, float(1), u_f); gl_FragColor = vec4(w[u_i]);"},
        {"of another static one", "static float p = u_f, q = p * 2.0; gl_FragColor = vec4(q);", "float p = u_f, q = p * 2.0; gl_FragColor = vec4(q);"},
        {"the length of an array that varies", "float w[2] = {v_F, u_f}; static const int n = w.length(); gl_FragColor = vec4(w[u_i] * n);",
         "float w[2] = float[](v_F, u_f); const int n = w.length(); gl_FragColor = vec4(w[u_i] * float(n));"},
        {"given to a parameter that is only read", "static vec3 s = vec3(0.5); gl_FragColor = scaled(s, v_T).xyzz;",
         "vec3 s = vec3(0.5); gl_FragColor = scaled(s, float(v_T)).xyzz;"},
        {"hidden by a variable that is written", "static float s = 0.5; { float s = v_T; s += 1.0; gl_FragColor = vec4(s); } gl_FragColor.x = s;",
         "float s = 0.5; { float s = float(v_T); s += 1.0; gl_FragColor = vec4(s); } gl_FragColor.x = s;"},
        {"of a built-in our own helpers share a name with", "static vec3 s = max(0.5, u_v3); gl_FragColor = vec4(s * v_T, 1.0);",
         "vec3 s = max(vec3(0.5), u_v3); gl_FragColor = vec4(s * vec3(v_T), 1.0);"},
        {"after a value that varies was read", "float a = v_T; static float s = u_f, t = 1.0; gl_FragColor = vec4(a * s + t);",
         "float a = float(v_T); float s = u_f, t = 1.0; gl_FragColor = vec4(a * s + t);"},
    };
    for (const Rule& rule : rules) sameAsPlain(rule, "a function's static variable is translated: ");

    // Each `@` is the word `static`. `bump` and `halve` write to what they are given.
    const std::string helpers = "struct S { float a; vec2 b; };\nfloat g = 1.0;\nfloat own() { return 1.0; }\n"
                                "float bump(inout float a) { a += 1.0; return a; }\nvoid halve(out vec3 a) { a = vec3(0.5); }\n"
                                "bool any(bvec3 a) { return g > 0.0; }\nvoid pair(out float a[2]) { a[0] = 0.5; a[1] = 0.25; }\n";
    const std::pair<const char*, const char*> refused[] = {
        {"written by =", "@ float s = 0.0; s = 1.0; return s;"},
        {"written by +=", "@ float s = 0.0; s += 1.0; return s;"},
        {"written by %=", "@ float s = 5.0; s %= 2.0; return s;"},
        {"written by *= with a matrix", "@ vec4 s = vec4(1.0); s *= u_m; return s.x;"},
        {"written by <<=", "@ int s = 1; s <<= 1; return s;"},
        {"written by ++ before it", "@ float s = 0.0; return ++s;"},
        {"written by ++ after it", "@ float s = 0.0; return s++;"},
        {"written by -- before it", "@ float s = 0.0; return --s;"},
        {"written by -- after it", "@ float s = 0.0; return s--;"},
        {"a component written", "@ vec3 s = vec3(0.0); s.y += 1.0; return s.y;"},
        {"the one component of a number written", "@ float s = 0.0; s.x += 1.0; return s;"},
        {"an array given to an out parameter", "@ float s[2] = {0.0, 1.0}; pair(s); return s[0];"},
        {"an element written", "@ float s[2] = {0.0, 1.0}; s[u_i]++; return s[0];"},
        {"a column's component written", "@ mat3 s = mat3(1.0); s[1].x = a; return s[1].x;"},
        {"a member's component written", "@ S s = S(0.0, vec2(1.0)); s.b.x -= 1.0; return s.b.x;"},
        {"written in brackets", "@ float s = 0.0; ((s)) += 1.0; return s;"},
        {"written through a cast to its own type", "@ float s = 0.0; (float)s += 1.0; return s;"},
        {"stepped through a cast to its own type", "@ float s = 0.0; ((float)s)++; return s;"},
        {"written inside another expression", "@ float s = 0.0; float b = a * (s = a); return b + s;"},
        {"written by a loop", "float b = 0.0; for (@ int i = 0; i < 3; i++) b += a; return b;"},
        {"written in an inner block", "@ float s = 0.0; if (a > 0.0) { s = a; } return s;"},
        {"given to an inout parameter", "@ float s = 0.0; return bump(s);"},
        {"given to an out parameter", "@ vec3 s = vec3(0.0); halve(s); return s.x;"},
        {"a part given to an inout parameter", "@ vec3 s = vec3(0.0); return bump(s.y);"},
        {"given through a cast to an inout parameter", "@ float s = 0.0; return bump((float)s);"},
        {"written by sincos, the sine", "@ float s = 0.0; float c; sincos(a, s, c); return s;"},
        {"written by sincos, the cosine", "@ float c = 0.0; float s; sincos(a, s, c); return c;"},
        {"written by modf", "@ float s = 0.0; modf(a, s); return s;"},
        {"written by frexp, a whole number", "@ int s = 0; frexp(a, s); return s;"},
        {"written by frexp, a fraction", "@ float s = 0.0; frexp(a, s); return s;"},
        {"started from a parameter", "@ const float s = a; return s;"},
        {"started from a parameter among constants", "@ const float s[2] = {1.0, a * 2.0}; return s[u_i];"},
        {"started from an ordinary variable", "float b = a; @ float s = b; return s;"},
        {"started from a varying", "@ float s = v_T.x; return s;"},
        {"started from the fragment's place", "@ float s = gl_FragCoord.x; return s;"},
        {"started from a global that may be written", "@ float s = g; return s;"},
        {"started by the shader's own function", "@ float s = own(); return s;"},
        {"started by the shader's own function of a built-in's name", "@ bool s = any(bvec3(u_v3)); return s;"},
        {"the second of two started from a parameter", "@ float s = 1.0, t = a; return s + t;"},
    };
    for (const auto& [what, text] : refused) {
        const auto program = [&](std::string_view word) {
            std::string body(text);
            body.replace(body.find('@'), 1, word);
            // The cut vector has both forms converted, so only the word tells them apart.
            return translateProgram(loose(helpers + "float next(float a) { " + body + " }\nvoid main() { float b = v_T; gl_FragColor = vec4(next(b), next(2.0), 0.0, 1.0); }\n"));
        };
        const auto without = program("");
        if (!without) {
            harnessFailure(std::string(what) + ": the shader does not compile without `static`: " + without.error());
            continue;
        }
        const auto with = program("static");
        const bool held = !with && with.error().starts_with("The shader m does not compile with HLSL's conversions: it keeps a variable from one call of a function to the next");
        check(held, (std::string("a function's static variable is refused: ") + what).c_str());
        if (!held) std::fprintf(stderr, "  %s: %s\n", what, with ? "compiled" : with.error().c_str());
    }
    const char* const unset = "float next() { static float s; return s; }\nvoid main() { gl_FragColor = vec4(next()); }\n";
    refusedFor(translateProgram(loose(unset)), "keeps a variable from one call of a function to the next", "a function's static variable without a value");
    refusedFor(translateProgram(loose("static const float s = u_f; s = v_T; gl_FragColor = vec4(s);")), "writes to a constant",
               "a function's static constant that is written");
    refusedFor(translateProgram(loose("const float k = u_f;\nvoid main() { (float)k += 1.0; gl_FragColor = vec4(k); }\n")), "writes to a constant",
               "a run-time constant written through a cast to its own type");
}

// GOAL: a shader's own inverse() is known by its parameter's type, however it is spelled: it replaces the
//       built-in one for that type, and for that type alone. So is its own max() of a number and a vector.
// WHY-THIS-SHAPE: compared with the same shader in GLSL's short names, whose own inverse() gives a value
//       the built-in does not, so calling the wrong one fails as well as a clash of the two.
// CONTROL: T41a, control_batch.sh, --phase conversionOwnFunctions, each restored.
//       backend/daemon/we_compat/shader_translate.cpp signatureAt() keeping the word as written -> "FAIL: a
//       shader's own inverse(float3x3) and inverse(mat2) replace the built-in ones";
//       backend/daemon/we_compat/shader_text.h canonicalType() leaving a square matrix both its digits -> the
//       same lines, dropping one of any matrix's -> "FAIL: a shader's own inverse(mat3x2) leaves the built-in
//       mat3 one reachable"; backend/daemon/we_compat/shader_conversions.cpp call() always preferring the
//       built-in -> "FAIL: a shader's own max(float,float3) replaces the helper of that type".
void conversionOwnFunctions()
{
    const auto program = [](std::string_view three, std::string_view two) {
        return translateProgram(loose(std::format("{0} inverse({0} m) {{ return m * 3.0; }}\n{1} inverse(const in {1} m) {{ return m * 5.0; }}\n"
                                                  "void main() {{ gl_FragColor = inverse(u_m)[0] + vec4(inverse(mat3(u_m))[1], inverse(mat2(u_m))[0].x); }}\n",
                                                  three, two)));
    };
    const auto plain = program("mat3", "mat2");
    for (const auto& [three, two] : {std::pair("float3x3", "mat2"), std::pair("mat3x3", "mat2x2"), std::pair("half3x3", "float2x2"), std::pair("mat3", "half2x2")}) {
        sameFragment(program(three, two), plain, std::format("a shader's own inverse({}) and inverse({}) replace the built-in ones", three, two));
    }
    // A matrix that is not square keeps both its sides.
    const auto oblong = translateProgram(loose("mat3x2 inverse(mat3x2 m) { return m; }\nfloat3x2 twice(float3x2 m) { return m * 2.0; }\n"
                                               "void main() { gl_FragColor = vec4(inverse(mat3(u_m))[0], twice(inverse(mat3x2(u_m)))[2].y); }\n"));
    check(oblong.has_value(), "a shader's own inverse(mat3x2) leaves the built-in mat3 one reachable");
    if (!oblong) std::fprintf(stderr, "  %s\n", oblong.error().c_str());
    const auto scalar = [](const char* type) {
        return translateProgram(loose(std::format("{0} max(float a, {0} b) {{ return b * 3.0; }}\nvoid main() {{ gl_FragColor = max(0.5, u_v3).xyzz; }}\n", type)));
    };
    sameFragment(scalar("float3"), scalar("vec3"), "a shader's own max(float,float3) replaces the helper of that type");
    // GOAL: an own inverse() of an array of matrices replaces no built-in one, in a stage taken as written and
    //       in a converted one, and each call reaches the one of its argument's type.
    // WHY-THIS-SHAPE: compared with the same shader whose function is called `mine`. Both own an inverse() of
    //       mat2 besides, unused: an own one has the built-in called through a function of ours, which is
    //       another SPIR-V than the bare built-in.
    // CONTROL: T41b, control_batch.sh, --phase conversionOwnFunctions, each restored.
    //       backend/daemon/we_compat/shader_translate.cpp signatureAt() not adding "[]" -> all four lines, adding it
    //       only after a type or only after a name -> the two of the other form.
    //       backend/daemon/we_compat/shader_conversions.cpp overload()'s distance() fitting no array of matrices ->
    //       "FAIL: the same in a converted stage: mat3 m[2]", the stage taken as written staying green.
    for (const char* parameter : {"mat3 m[2]", "mat3[2] m"}) {
        const auto array = [&](const char* name, const char* cut) {
            return translateProgram(loose(std::format("mat2 inverse(mat2 m) {{ return m; }}\nmat3 {0}({1}) {{ return m[0] * m[1]; }}\n"
                                                      "void main() {{ float cut = {2}; mat3 m[2]; m[0] = mat3(u_m); m[1] = inverse(m[0]); gl_FragColor = {0}(m)[0].xyzz * cut; }}\n",
                                                      name, parameter, cut)));
        };
        sameFragment(array("inverse", "v_F"), array("mine", "v_F"), std::format("the built-in mat3 inverse stays reachable beside the shader's own inverse of {}", parameter));
        sameFragment(array("inverse", "v_T"), array("mine", "float(v_T)"), std::format("the same in a converted stage: {}", parameter));
    }
}

// GOAL: a shader's own functions that differ only in an array parameter's size are told apart by it, wherever
//       the size is written and also when a constant gives it: a call has the result and the writes of the one
//       GLSL calls. Where a size is not known, a write it may make is seen, or the call is refused.
// WHY-THIS-SHAPE: `$` is the word `static`, and `@` a vector cut to a number, which has every row converted.
//       The same text without the word and with the cut written out is GLSL as it stands: the translated rows
//       must give its SPIR-V, and it must compile for the refused ones, so that none is refused for another fault.
//       Of two result types only the vec2 is read by its `.y`: assigned to a vec2, a number taken for it would be
//       converted to the same SPIR-V.
// CONTROL: T41b, control_batch.sh, --phase conversionArraySizes, each restored, every row red at least once. In
//       backend/daemon/we_compat/shader_conversions.cpp: overload()'s distance() not comparing sizes -> "FAIL:
//       functions told apart by an array's size: results of two types"; taking a size not known for a sure fit ->
//       "... one that fits beside a writing one", for no fit -> "FAIL: a call refused by an array's size: the
//       writing one's size worked out", for the best fit -> "... the reading one's size worked out"; its ambiguity
//       test without equal fits, and function() comparing the parameters' types alone -> "... both sizes worked
//       out"; function() keeping each prototype -> "... the only one, its size worked out, with a prototype";
//       arraySize() never knowing a size -> "... a static given to the one that writes"; wholeNumber() not reading
//       a constant -> "... sizes given by constants", brackets or a `u` -> "... sizes by constants", reading
//       base eight as ten -> "... a size in base eight"; declaration() keeping a truth's number -> "... given by a
//       truth"; lookup() starting at the file's scope -> "... a size by a constant that hides another"; convert()
//       or ternary() comparing sizes -> "... arrays joined"; and the size lost after the type or after the name, of
//       a variable, a parameter, a member, a result or a made array, each alone -> a row of that place.
//       backend/daemon/we_compat/shader_translate.cpp refusing at the first refusal, never converting -> every
//       row, so GLSL accepts none of them as written.
void conversionArraySizes()
{
    const auto program = [](std::string text, std::string_view lasting, std::string_view cut) {
        for (std::size_t at; (at = text.find('$')) != std::string::npos;) text.replace(at, 1, lasting);
        for (std::size_t at; (at = text.find('@')) != std::string::npos;) text.replace(at, 1, cut);
        return translateProgram(loose(text));
    };
    struct Row {
        const char* what;
        const char* globals;
        const char* body;
    };
    const Row rows[] = {
        {"a static given to the one that only reads", "float f(float a[2]) { return a[0]; }\nfloat f(inout float a[3]) { a[0] += 1.0; return a[0]; }",
         "$ float s[2] = float[](0.5, u_f); return f(s);"},
        {"the same, the writing one first", "float f(inout float a[3]) { a[0] += 1.0; return a[0]; }\nfloat f(float a[2]) { return a[0]; }",
         "$ float s[2] = float[](0.5, u_f); return f(s);"},
        {"results of two types", "float f(float a[2]) { return a[0]; }\nvec2 f(float a[3]) { return vec2(a[1], a[2]); }",
         "float p[2] = float[](0.5, u_f); float q[3] = float[](0.5, u_f, 2.0); return f(p) + f(q).y;"},
        {"results of two types, sizes after the type", "float f(float[2] a) { return a[0]; }\nvec2 f(float[3] a) { return vec2(a[1], a[2]); }",
         "float[2] p = float[2](0.5, u_f); float[3] q = float[3](0.5, u_f, 2.0); return f(p) + f(q).y;"},
        {"results of two types, sizes by constants",
         "const int N = 2;\nconst uint M = 3u;\nconst int K = (N);\nfloat f(float a[K]) { return a[0]; }\nvec2 f(float a[(M)]) { return vec2(a[1], a[2]); }",
         "float p[2] = float[](0.5, u_f); float q[3u] = float[](0.5, u_f, 2.0); return f(p) + f(q).y;"},
        {"a constant hidden by another", "const int N = 2;\nfloat f(float a[2]) { return a[0]; }\nvec2 f(float a[3]) { return vec2(a[1], a[2]); }",
         "const int N = 3; float q[N]; q[0] = q[1] = q[2] = u_f; return f(q).y;"},
        {"a result and a made array",
         "float f(float a[2]) { return a[0]; }\nvec2 f(float a[3]) { return vec2(a[1], a[2]); }\nfloat[3] made() { return float[3](0.5, u_f, 2.0); }",
         "return f(made()).y + f(float[3](u_f, 1.0, 2.0)).y + f(float[2](u_f, 1.0));"},
        {"a structure's members, the size after the name and after the type",
         "struct S { float a[3]; float[2] b; };\nfloat f(float a[2]) { return a[0]; }\nvec2 f(float a[3]) { return vec2(a[1], a[2]); }",
         "S s = S(float[](0.5, u_f, 2.0), float[](u_f, 1.0)); return f(s.a).y + f(s.b);"},
        {"one that fits beside a writing one whose size is worked out",
         "const int N = 1;\nfloat f(inout float a[N + 2]) { a[0] += 1.0; return a[0]; }\nfloat f(float a[2]) { return a[0]; }", "$ float s[2] = float[](0.5, u_f); return f(s);"},
        {"a prototype and its function, the size worked out in one", "const int N = 1;\nfloat f(float a[2]);\nfloat f(float a[N * 2]) { return a[0]; }",
         "$ float s[2] = float[](0.5, u_f); return f(s);"},
        {"the only one, its size worked out, with a prototype", "const int N = 1;\nfloat f(float a[N * 2]);\nfloat f(float a[N * 2]) { return a[0]; }",
         "$ float s[2] = float[](0.5, u_f); return f(s);"},
        {"an array whose size its value gives", "float f(float a[2]) { return a[0]; }", "$ float s[] = float[](0.5, u_f); return f(s);"},
        {"arrays joined where one's size is worked out", "const int N = 1;\nfloat[2] f(float a[N * 2]) { float b[2] = a; return u_f > 0.0 ? a : b; }",
         "float p[N * 2] = float[](0.5, u_f); float q[2]; q = p; q = f(q); return q[0];"},
    };
    const auto whole = [](const Row& row) {
        return std::format("{}\nfloat next() {{ {} }}\nvoid main() {{ float cut = @; gl_FragColor = vec4(next(), next(), cut, 1.0); }}\n", row.globals, row.body);
    };
    for (const Row& row : rows) {
        sameFragment(program(whole(row), "static", "v_T"), program(whole(row), "", "float(v_T)"),
                     std::string("functions told apart by an array's size: ") + row.what);
    }

    const char* const lasting = "keeps a variable from one call of a function to the next";
    const char* const unclear = "calls f in a way that fits more than one definition";
    const char* const writing = "float f(float a[2]) { return a[0]; }\nfloat f(inout float a[3]) { a[0] += 1.0; return a[0]; }";
    const std::tuple<Row, const char*> refused[] = {
        {{"a static given to the one that writes", writing, "$ float s[3] = {0.5, 1.0, 2.0}; return f(s);"}, lasting},
        {{"a static with its size after the type", writing, "$ float[3] s = {0.5, 1.0, 2.0}; return f(s);"}, lasting},
        {{"parameters with their sizes after the type", "float f(float[2] a) { return a[0]; }\nfloat f(inout float[3] a) { a[0] += 1.0; return a[0]; }",
          "$ float s[3] = {0.5, 1.0, 2.0}; return f(s);"}, lasting},
        {{"sizes given by constants", "const int N = 2;\nconst int M = 3;\nfloat f(float a[N]) { return a[0]; }\nfloat f(inout float a[M]) { a[0] += 1.0; return a[0]; }",
          "$ float s[M] = {0.5, 1.0, 2.0}; return f(s);"}, lasting},
        {{"a size by a constant that hides another", "const int N = 2;\nfloat f(float a[2]) { return a[0]; }\nfloat f(inout float a[3]) { a[0] += 1.0; return a[0]; }",
          "const int N = 3; $ float s[N] = {0.5, 1.0, 2.0}; return f(s);"}, lasting},
        {{"the writing one's size worked out", "const int N = 2;\nfloat f(float a[2]) { return a[0]; }\nfloat f(inout float a[N + 1]) { a[0] += 1.0; return a[0]; }",
          "$ float s[3] = {0.5, 1.0, 2.0}; return f(s);"}, lasting},
        {{"the reading one's size worked out", "const int N = 1;\nfloat f(float a[N * 2]) { return a[0]; }\nfloat f(inout float a[3]) { a[0] += 1.0; return a[0]; }",
          "$ float s[3] = {0.5, 1.0, 2.0}; return f(s);"}, lasting},
        {{"both sizes worked out", "const int N = 1;\nfloat f(float a[N * 2]) { return a[0]; }\nfloat f(inout float a[N + 2]) { a[0] += 1.0; return a[0]; }",
          "$ float s[3] = {0.5, 1.0, 2.0}; return f(s);"}, unclear},
        {{"a static whose size its value gives", writing, "$ float s[] = float[](0.5, 1.0, 2.0); return f(s);"}, unclear},
        // Read as ten, it would be the one that only reads.
        {{"a size in base eight", "float f(float a[10]) { return a[0]; }\nfloat f(inout float a[8]) { a[0] += 1.0; return a[0]; }", "$ float s[010] = {0.5, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0}; return f(s);"}, unclear},
    };
    for (const auto& [row, why] : refused) {
        // A list in braces is HLSL's: as GLSL has it, with the array's constructor.
        std::string plain = whole(row);
        if (const std::size_t at = plain.find("= {"); at != std::string::npos) {
            plain.replace(at, 3, "= float[](");
            plain.replace(plain.find("};", at), 2, ");");
        }
        if (const auto valid = program(plain, "", "float(v_T)"); !valid) {
            harnessFailure(std::string(row.what) + ": the hand-written shader does not compile: " + valid.error());
            continue;
        }
        refusedFor(program(whole(row), "static", "v_T"), why, (std::string("a call refused by an array's size: ") + row.what).c_str());
    }
    // A truth holds 1 of the 2 it is given, so it is the one that writes. GLSL wants the truth written out.
    const auto truth = [&](const std::string& constants) {
        return constants + "\nfloat f(float a[2]) { return a[0]; }\nfloat f(inout float a[1]) { a[0] += 1.0; return a[0]; }\n"
                           "float next() { $ float s[N] = float[](0.5); return f(s); }\nvoid main() { float cut = @; gl_FragColor = vec4(next(), next(), cut, 1.0); }\n";
    };
    if (const auto valid = program(truth("const bool B = bool(2);\nconst int N = int(B);"), "", "float(v_T)"); !valid) {
        harnessFailure("a size given by a truth: the hand-written shader does not compile: " + valid.error());
        return;
    }
    refusedFor(program(truth("const bool B = 2;\nconst int N = B;"), "static", "v_T"), unclear, "a call refused by an array's size: given by a truth");
}

// GOAL: where a shader defines a function under a built-in's name, GLSL calls the one the conversions chose,
//       the shader's own or the built-in, also when the converted arguments would fit the other; so a
//       `static` variable is refused exactly when the function chosen writes to it or may start it anew.
// WHY-THIS-SHAPE: `@` is the shader's own function and `#` the built-in. The same text with the own one
//       called `mine`, where there is nothing to choose, must compile to the same SPIR-V, so either call
//       reaching the other function fails. Most `#` calls convert to the very types the own one takes. The
//       cut vector in main has every row converted.
// CONTROL: T41a, control_batch.sh, --phase conversionOwnNames, each restored, every row red at least once.
//       backend/daemon/we_compat/shader_conversions.cpp: nameOwn() doing nothing, or not called by
//       function(), or by call() -> "FAIL: a shader's own function of a built-in's name and the built-in are
//       each called where chosen: max"; kSpecialNames left out of namesBuiltIn() -> the same for "any",
//       kBuiltIns -> for "max"; m_own left "wpx_own_" -> for "words of the shader's that the private name could
//       be"; call() setting m_varies for any name the shader defines -> for "any starting a static", not
//       setting it for its own -> "FAIL: a static started by the shader's own pow()"; not calling write() ->
//       "FAIL: a static written by the shader's own max()"; the shader's own preferred on a loose match ->
//       for "pow starting a static", the built-in always preferred -> for "rcp".
void conversionOwnNames()
{
    const auto program = [](std::string text, std::string_view builtIn, std::string_view own) {
        for (std::size_t at; (at = text.find('@')) != std::string::npos;) text.replace(at, 1, own);
        for (std::size_t at; (at = text.find('#')) != std::string::npos;) text.replace(at, 1, builtIn);
        return translateProgram(loose(text));
    };
    const auto whole = [](std::string_view globals, std::string_view body) {
        return std::format("float g = 1.0;\n{}\nvoid main() {{ float cut = v_T; {} }}\n", globals, body);
    };
    struct Row {
        const char* what;
        const char* name;
        const char* globals;
        const char* body;
    };
    const Row rows[] = {
        {"max", "max", "vec3 @(vec3 a, vec3 b) { return a * b * g; }", "gl_FragColor = vec4(@(u_v3, u_v3) + #(0.5, u_v3) + @(ivec3(u_i), u_v3), #(u_f, 1));"},
        {"pow starting a static", "pow", "vec2 @(vec2 a, vec2 b) { return a * b * g; }\nfloat next() { static vec2 s = #(2.0, vec2(3.0)); g += 1.0; return s.x; }",
         "gl_FragColor = vec4(next(), next(), @(u_v2, u_v2));"},
        {"intBitsToFloat starting a static", "intBitsToFloat",
         "vec2 @(ivec2 a) { return vec2(a) * g; }\nfloat next() { static vec2 s = #(vec2(1.5)); g += 1.0; return s.x; }", "gl_FragColor = vec4(next(), next(), @(ivec2(u_i)));"},
        {"max with an inout parameter beside a static", "max",
         "vec3 @(vec3 a, inout vec3 b) { b += a; return b; }\nfloat next() { static vec3 s = vec3(0.25); return #(0.5, s).x; }",
         "vec3 w = u_v3; gl_FragColor = vec4(@(u_v3, w), next() + w.x);"},
        {"texture with an inout parameter beside a static", "texture",
         "vec4 @(sampler2D s, inout vec2 p) { p += 0.5; return vec4(p, p); }\nvec4 next() { static const vec3 s = vec3(0.25); return #(g_Texture0, s); }",
         "vec2 p = u_v2; gl_FragColor = @(g_Texture0, p) + next() + p.xyxy;"},
        {"max with an out parameter", "max", "float @(float a, out float b) { b = a * 2.0; return a; }", "float w; gl_FragColor = vec4(@(u_i, w), w, #(u_f, u_v2));"},
        {"sign", "sign", "float @(float a) { return a * g; }", "gl_FragColor = vec4(#(u_v3), @(u_f));"},
        {"abs of unsigned numbers", "abs", "uint @(uint a) { return a + 1u; }", "gl_FragColor = vec4(#(uvec2(uint(u_f))), @(uint(u_f)), #(u_f));"},
        {"dot of whole numbers", "dot", "int @(ivec3 a, ivec3 b) { return a.x + b.y; }", "gl_FragColor = vec4(#(ivec2(u_i), ivec2(3)), @(ivec3(u_i), ivec3(2)), #(u_v3, u_v3), 1.0);"},
        {"rcp", "rcp", "vec3 @(vec3 a) { return a * g; }", "gl_FragColor = vec4(@(u_v3), 1.0) + #(u_v2).xyxy;"},
        {"mad", "mad", "float @(float a, float b, float c) { return a * g; }", "gl_FragColor = vec4(#(u_v3, 2, 1.0), @(u_f, 2, 1.0));"},
        {"ldexp", "ldexp", "vec3 @(vec3 a, vec3 b) { return a * g; }", "gl_FragColor = vec4(#(u_v3, u_f) + @(u_v3, u_v3), 1.0);"},
        {"lessThan, which < is written with", "lessThan", "bvec3 @(vec3 a, vec3 b) { return bvec3(a * b * g); }",
         "gl_FragColor = vec4(any(u_v3 < 0.5), any(@(u_v3, u_v3)), all(#(u_f, u_v3)), 1.0);"},
        {"not, which ! is written with", "not", "bvec3 @(bvec3 a) { return a; }", "gl_FragColor = vec4(any(!u_v3), any(#(u_v3)), any(@(bvec3(u_v3))), 1.0);"},
        {"any", "any", "bool @(bvec3 a) { return a.x && g > 0.0; }", "gl_FragColor = vec4(#(u_v3), @(bvec3(u_v3)), #(u_f), 1.0);"},
        {"any starting a static", "any", "bool @(bvec3 a) { return g > 0.0; }\nbool next() { static bool s = #(u_v3); g -= 1.0; return s; }",
         "gl_FragColor = vec4(next(), next(), @(bvec3(u_v3)), 1.0);"},
        {"all", "all", "bool @(bvec3 a) { return a.x && g > 0.0; }", "gl_FragColor = vec4(#(u_v3), @(bvec3(u_v3)), #(u_f), 1.0);"},
        {"transpose", "transpose", "mat3 @(mat3 m) { return m * 2.0; }", "gl_FragColor = #(u_m)[0] + @(mat3(u_m))[0].xyzz;"},
        {"determinant", "determinant", "float @(mat3 m) { return g; }", "gl_FragColor = vec4(#(u_m), @(mat3(u_m)), 0.0, 1.0);"},
        {"matrixCompMult", "matrixCompMult", "mat3 @(mat3 a, mat3 b) { return a; }", "gl_FragColor = #(u_m, u_m)[0] + @(mat3(u_m), mat3(u_m))[0].xyzz;"},
        {"outerProduct", "outerProduct", "mat2x3 @(vec3 a, vec2 b) { return mat2x3(a * g, a); }", "gl_FragColor = #(u_v2, u_v3)[0].xyxy + @(u_v3, u_v2)[0].xyzz;"},
        {"CASTI", "CASTI", "int @(float a) { return 7; }", "gl_FragColor = vec4(#(u_v2), @(u_f) / 2, 0.0, 1.0);"},
        {"sincos", "sincos", "void @(float a, out float b, out float c) { b = a; c = g; }", "float a, b, c, d; #(u_v3, a, b); @(u_f, c, d); gl_FragColor = vec4(a, b, c, d);"},
        {"modf", "modf", "float @(float a, out float b) { b = g; return a; }", "float a, b; gl_FragColor = vec4(#(u_v3, a), @(u_f, b), a, b);"},
        {"frexp with a whole exponent", "frexp", "float @(float a, out int b) { b = 3; return a; }", "int a, b; gl_FragColor = vec4(#(u_v3, a), @(u_f, b), a, b);"},
        {"frexp with a fraction for its exponent", "frexp", "float @(float a, out float b) { b = g; return a; }", "float a, b; gl_FragColor = vec4(#(u_v3, a), @(u_f, b), a, b);"},
        {"a prototype in front of a call", "determinant", "float @(mat3 m);\nfloat before() { return @(mat3(u_m)) + #(u_m); }\nfloat @(mat3 m) { return g; }",
         "gl_FragColor = vec4(before());"},
        {"overloads with prototypes, one calling another and the built-in", "max",
         "float @(vec2 a);\nvec3 @(vec3 a, vec3 b);\nfloat @(vec2 a) { return #(a.x, a.y) * g; }\nvec3 @(vec3 a, vec3 b) { return a * @(b.xy); }",
         "gl_FragColor = vec4(@(u_v3, u_v3), @(u_v2) + #(u_v2, u_f).x);"},
        {"a variable of the function's name", "max", "vec3 @(vec3 max, vec3 b) { return max * b * g; }", "vec3 a = @(u_v3, u_v3); { float max = u_f; a += max; } gl_FragColor = vec4(a, 1.0);"},
        {"words of the shader's that the private name could be", "max",
         "float wpx_ownxx_max = 2.0;\nvec3 wpx_own_max(vec3 a, vec3 b) { return a; }\nvec3 wpx_ownx_max(vec3 a, vec3 b) { return b; }\nvec3 @(vec3 a, vec3 b) { return a * b * g; }",
         "gl_FragColor = vec4(@(u_v3, u_v3) + wpx_own_max(u_v3, u_v3) + wpx_ownx_max(u_v3, u_v3), wpx_ownxx_max);"},
    };
    for (const Row& row : rows) {
        const std::string text = whole(row.globals, row.body);
        const auto plain = program(text, row.name, "mine");
        if (!plain) {
            harnessFailure(std::string(row.what) + ": the shader whose function has a name of its own does not compile: " + plain.error());
            continue;
        }
        const auto own = program(text, row.name, row.name);
        const bool equal = own && withoutNames(own->fragment) == withoutNames(plain->fragment);
        check(equal, (std::string("a shader's own function of a built-in's name and the built-in are each called where chosen: ") + row.what).c_str());
        if (!equal) std::fprintf(stderr, "  %s: %s\n", row.what, own ? "compiled to something else" : own.error().c_str());
    }

    const char* const lasting = "keeps a variable from one call of a function to the next";
    const Row refused[] = {
        {"a static started by the shader's own pow()", "pow", "vec2 @(vec2 a, vec2 b) { return a * b * g; }\nfloat next() { static vec2 s = @(vec2(2.0), vec2(3.0)); g += 1.0; return s.x; }",
         "gl_FragColor = vec4(next(), next(), 0.0, 1.0);"},
        {"a static written by the shader's own max()", "max", "vec3 @(vec3 a, inout vec3 b) { b += a; return b; }\nfloat next() { static vec3 s = vec3(0.0); return @(vec3(0.5), s).x; }",
         "gl_FragColor = vec4(next(), next(), 0.0, 1.0);"},
        {"a static written by the shader's own texture()", "texture",
         "vec4 @(sampler2D s, inout vec2 p) { p += 0.5; return vec4(p, p); }\nvec4 next() { static vec2 s = vec2(0.0); return @(g_Texture0, s); }", "gl_FragColor = next() + next();"},
        {"a static written by the shader's own modf()", "modf", "float @(float a, out float b) { b = a; return a; }\nfloat next() { static float s = 0.0; return @(u_f, s) + s; }",
         "gl_FragColor = vec4(next());"},
    };
    for (const Row& row : refused) refusedFor(program(whole(row.globals, row.body), row.name, row.name), lasting, row.what);
    // GLSL has no recursion, so it is refused by that name rather than turned into the built-in.
    refusedFor(program(whole("float @(float a, float b) { return a > 0.0 ? @(a - 1.0, b) : b; }", "gl_FragColor = vec4(@(u_f, 1.0));"), "max", "max"), "ecursi",
               "a shader's own max() calling itself");
}

// GOAL: uniforms, varyings and vertex inputs declared with HLSL's type names are GLSL's of the same
//       shape: the same program, interface and description as one declared with GLSL's names, also when
//       the two stages spell one varying differently; a name neither language has is refused as written.
// WHY-THIS-SHAPE: the whole encoded programs are compared, so an offset, a location or a type that
//       differs fails; float4x3 is the one matrix whose sides could be swapped.
// CONTROL: T41a, control_batch.sh, --phase conversionDeclarations, each restored.
//       backend/daemon/we_compat/shader_text.h canonicalType() swapping the sides of HLSL's matrices ->
//       "FAIL: declarations with HLSL's type names"; taking float5 for a vec4 -> "FAIL: a type named nearly as
//       one of HLSL's"; backend/daemon/we_compat/shader_translate.cpp parseStatement() keeping the type as
//       written -> "FAIL: HLSL's type names in the fragment stage alone".
void conversionDeclarations()
{
    const auto written = [](std::string_view stage, bool hlsl) {
        std::string out(stage);
        for (const auto& [theirs, glsl] : {std::pair("float4x4", "mat4"), std::pair("float4x3", "mat4x3"), std::pair("float3x3", "mat3"),
                                           std::pair("float4", "vec4"), std::pair("float3", "vec3"), std::pair("int2", "ivec2"),
                                           std::pair("half2", "vec2"), std::pair("half", "float")}) {
            for (std::size_t at; !hlsl && (at = out.find(theirs)) != std::string::npos;) out.replace(at, std::strlen(theirs), glsl);
        }
        return out;
    };
    const char* vertex = "uniform float4x4 u_m;\nuniform float4x3 u_n;\nattribute float3 a_Position;\nattribute half2 a_T;\n"
                         "varying float4 v_T;\nvarying float3x3 v_M;\nvarying half v_F;\n"
                         "void main() { v_T = u_m * vec4(u_n * vec4(a_Position, 1.0), 1.0); v_M = mat3(u_m); v_F = a_T.x; gl_Position = v_T; }\n";
    const char* fragment = "uniform half u_f;\nuniform float3 u_v3; // {\"material\":\"tint\",\"default\":\"1 0.5 0.25\"}\nuniform int2 u_i[3];\n"
                           "uniform float4x3 u_n;\nvarying float4 v_T;\nvarying float3x3 v_M;\nvarying half v_F;\n"
                           "void main() { gl_FragColor = vec4(v_M * u_v3 * u_f + u_n[1], v_F) + v_T * vec4(u_i[2], u_i[0]); }\n";
    const auto program = [&](bool hlslVertex, bool hlslFragment) {
        ProgramInput in = minimal(written(fragment, hlslFragment));
        in.vertex.bytes = written(vertex, hlslVertex);
        return translateProgram(in);
    };
    const auto glsl = program(false, false);
    if (!glsl) {
        harnessFailure("the shader with GLSL's names does not compile: " + glsl.error());
        return;
    }
    for (const auto& [hlslVertex, hlslFragment, what] :
         {std::tuple(true, true, "declarations with HLSL's type names"), std::tuple(true, false, "HLSL's type names in the vertex stage alone"),
          std::tuple(false, true, "HLSL's type names in the fragment stage alone")}) {
        const auto hlsl = program(hlslVertex, hlslFragment);
        const bool same = hlsl && encodeProgram(*hlsl) == encodeProgram(*glsl);
        check(same, what);
        if (!same) std::fprintf(stderr, "  %s: %s\n", what, hlsl ? "another program" : hlsl.error().c_str());
    }
    refusedFor(translateProgram(minimal("uniform float5 u_a;\nvoid main() { gl_FragColor = vec4(1.0); }\n")),
               "declares u_a of a type this player does not read: float5", "a type neither language has");
    refusedFor(translateProgram(minimal("uniform floaty u_a;\nvoid main() { gl_FragColor = vec4(1.0); }\n")),
               "declares u_a of a type this player does not read: floaty", "a type named nearly as one of HLSL's");
}

// GOAL: a shader GLSL accepts as written is never converted, whatever HLSL would make of it; and a
//       stage that is converted keeps the parameters, offsets, bindings and locations it has written
//       out by hand, its partner stage unchanged.
// WHY-THIS-SHAPE: sign(x) / 2 is a half in GLSL and 0 in HLSL, so only a stage left alone computes the
//       half. The interface is read from the SPIR-V, an input by either name, beside the whole
//       reflection.
// CONTROL: T41a, control_batch.sh, --phase conversionInterface, each restored.
//       backend/daemon/we_compat/shader_translate.cpp never taking the first compile -> "FAIL: a shader GLSL
//       accepts keeps GLSL's meaning"; converting the fragment stage because the vertex stage was -> "FAIL: a
//       fragment stage GLSL accepts is left as written beside it"; not converting a vertex stage -> "FAIL: a
//       vertex stage alone is converted", any stage -> "FAIL: a stage reading every kind of input is
//       converted"; counting a location more -> "FAIL: converting one stage changes neither the other nor the
//       description". backend/daemon/we_compat/shader_conversions.cpp rewriting an input's location, the
//       sampler's binding or the last parameter's offset -> the line of each.
void conversionInterface()
{
    const auto asWritten = translateProgram(loose("gl_FragColor = vec4(sign(u_f) / 2);"));
    const auto half = translateProgram(loose("gl_FragColor = vec4(sign(u_f) / 2.0);"));
    check(asWritten && half && asWritten->fragment == half->fragment, "a shader GLSL accepts keeps GLSL's meaning");

    const auto converted = translateProgram(loose("v_T.x += v_F;\nvec3 a = texSample2D(g_Texture0, v_T) * u_f; gl_FragColor = vec4(a, u_v2.x);"));
    const auto plain = translateProgram(loose("vec4 t = v_T; t.x += v_F;\n"
                                              "vec3 a = vec3(texSample2D(g_Texture0, vec2(t)) * u_f); gl_FragColor = vec4(a, u_v2.x);"));
    if (!plain) {
        harnessFailure("the hand-written shader reading every kind of input does not compile: " + plain.error());
        return;
    }
    if (!converted) std::fprintf(stderr, "  %s\n", converted.error().c_str());
    check(converted.has_value(), "a stage reading every kind of input is converted");
    if (!converted) return;
    Program described = *converted;
    described.fragment = plain->fragment;
    check(encodeProgram(described) == encodeProgram(*plain), "converting one stage changes neither the other nor the description");
    const Spirv ours = readSpirv(converted->fragment);
    const Spirv theirs = readSpirv(plain->fragment);
    check(ours.decoration("wpx_in_v_T", kLocation) && ours.decoration("wpx_in_v_T", kLocation) == theirs.decoration("v_T", kLocation) &&
              ours.decoration("v_F", kLocation) == theirs.decoration("v_F", kLocation),
          "a converted stage's inputs keep their locations");
    check(ours.decoration("g_Texture0", kBinding) == theirs.decoration("g_Texture0", kBinding) &&
              ours.decoration("g_Texture0", kDescriptorSet) == theirs.decoration("g_Texture0", kDescriptorSet),
          "a converted stage's sampler keeps its binding");
    for (const char* member : {"u_f", "u_i", "u_v2", "u_v3", "u_m"}) {
        check(ours.offset("WpxParameters", member) && ours.offset("WpxParameters", member) == theirs.offset("WpxParameters", member),
              (std::string("a converted stage's parameter keeps its offset: ") + member).c_str());
    }

    // The fragment stage halves in GLSL alone, so converting it along with the vertex stage shows.
    ProgramInput vertexOnly = loose("gl_FragColor = v_T + sign(v_F) / 2;");
    const auto fragmentBefore = translateProgram(vertexOnly);
    if (!fragmentBefore) {
        harnessFailure("the shader whose vertex stage needs nothing does not compile: " + fragmentBefore.error());
        return;
    }
    vertexOnly.vertex.bytes = "attribute vec3 a_Position;\nvarying vec4 v_T;\nvarying float v_F;\n"
                              "void main() { v_F = a_Position; a_Position.x += 1.0; v_T = vec4(a_Position, 1); gl_Position = v_T; }\n";
    const auto vertexConverted = translateProgram(vertexOnly);
    if (!vertexConverted) std::fprintf(stderr, "  %s\n", vertexConverted.error().c_str());
    check(vertexConverted && readSpirv(vertexConverted->vertex).decoration("wpx_in_a_Position", kLocation) == 0u,
          "a vertex stage alone is converted");
    check(vertexConverted && fragmentBefore->fragment == vertexConverted->fragment, "a fragment stage GLSL accepts is left as written beside it");
}

// GOAL: text made to exhaust the conversions is refused or read in bounded room: brackets, braces,
//       signs, choices and statements nested without end, chains of operators and of else-ifs, more
//       tokens than any shader has, and more definitions of one name; while the longest chains it
//       accepts still leave the compiler process an answer to give.
// WHY-THIS-SHAPE: the refusals are asked of writeConversions() itself, since glslang may not survive
//       such text; every nest is far past what the stack would hold without the bound, so losing it is a
//       crash, not a slow pass. The accepted chains go through the process, where glslang's stack is.
// CONTROL: T41a, control_batch.sh, --phase conversionBounds, each restored.
//       backend/daemon/we_compat/shader_conversions.cpp: Nested's test never true -> "FAIL: refused for its
//       nesting, 300 deep: brackets" and the ten beside it, the run then dying without its summary; link()'s -> "FAIL: refused for
//       its length: remainders"; kMaxTokens' -> "FAIL: refused for its length"; kMaxOverloads' -> "FAIL: refused for
//       one name's definitions", in structure() -> "FAIL: refused for one structure's members"; kMaxChain made
//       900 -> "FAIL: a long chain compiles"; kMaxNesting made 32 -> "FAIL: forty brackets are read"; block()
//       ending quietly at the text's end -> "FAIL: cut short".
void conversionBounds()
{
    const auto times = [](const char* part, int count) {
        std::string out;
        for (int i = 0; i < count; ++i) out += part;
        return out;
    };
    const auto wrapped = [](const std::string& body) { return "#version 450\nvoid main() { float a = 1.0;\n" + body + "\n}\n"; };
    // Under the token bound even at ten tokens a level.
    const int deep = 25'000;
    // First at a depth the stack holds without the bound, so that losing it is named before it crashes.
    for (const int levels : {300, deep}) {
        const std::pair<const char*, std::string> nests[] = {
            {"brackets", wrapped("a = " + times("(", levels) + "a" + times(")", levels) + ";")},
            {"signs", wrapped("a = " + times("- ", levels) + "a;")},
            {"casts", wrapped("a = " + times("(float)", levels) + "a;")},
            {"blocks", wrapped(times("{", levels) + times("}", levels))},
            {"choices", wrapped("a = " + times("true ? a : ", levels) + "a;")},
            {"assignments", wrapped(times("a = ", levels) + "a;")},
            {"indexes", wrapped(times("a[", levels))},
            {"calls", wrapped("a = " + times("sin(", levels) + "a" + times(")", levels) + ";")},
            {"loops", wrapped(times("while (true) ", levels) + ";")},
            {"else branches", wrapped(times("if (true) ; else { ", levels))},
            {"attributes", wrapped(times("[loop] ", levels) + ";")},
        };
        for (const auto& [what, text] : nests) {
            const auto out = writeConversions(text);
            const bool refused = !out && contains(out.error(), "nests deeper than");
            check(refused, std::format("refused for its nesting, {} deep: {}", levels, what).c_str());
            if (!refused) std::fprintf(stderr, "  %s: %.300s\n", what, out ? "converted" : out.error().c_str());
        }
    }
    const auto tokens = writeConversions(wrapped(times("a += 1.0;", 100'000)));
    check(!tokens && contains(tokens.error(), "words and signs"), "refused for its length");
    std::string overloads = "#version 450\nstruct S0 { float a; };\n";
    for (int i = 1; i <= 70; ++i) overloads += std::format("struct S{0} {{ float a; }}; void f(S{0} s) {{}}\n", i);
    const auto many = writeConversions(overloads);
    check(!many && contains(many.error(), "too many times"), "refused for one name's definitions");
    std::string members = "#version 450\nstruct S {\n";
    for (int i = 0; i < 70; ++i) members += std::format("float m{};\n", i);
    const auto wide = writeConversions(members + "};\n");
    check(!wide && contains(wide.error(), "too many members"), "refused for one structure's members");

    const std::pair<const char*, std::string> chains[] = {
        {"remainders", wrapped("a = a" + times(" % 2", deep) + ";")},
        {"parts", wrapped("a = vec2(a)" + times(".xy", deep) + ".x;")},
        {"a comma list", wrapped("a = 1.0" + times(", a", deep) + ";")},
        {"else-ifs", wrapped("if (a) a = 1;" + times(" else if (a > 1) a = 2;", 15'000))},
    };
    for (const auto& [what, text] : chains) {
        const auto out = writeConversions(text);
        check(!out && contains(out.error(), "chains more than"), (std::string("refused for its length: ") + what).c_str());
        if (!out && !contains(out.error(), "chains more than")) std::fprintf(stderr, "  %s: %s\n", what, out.error().c_str());
    }
    // GOAL: the bound on a chain is each whole expression's own: one long expression after another is read,
    //       wherever an expression may stand.
    // WHY-THIS-SHAPE: two of them pass the bound together, so a place that goes on counting refuses.
    //       The braces follow a value with no bracket between, since an array's size starts the count too.
    // CONTROL: T41a: backend/daemon/we_compat/shader_conversions.cpp whole(), wholeList(), arraySuffix() and
    //       braces() each not starting the count again -> "FAIL: long expressions one after another are each
    //       read". Each restored.
    const std::string sum = "1" + times(" + 1", 1500);
    const auto apart = writeConversions(wrapped("int i = " + sum + "; i = " + sum + "; if (" + sum + ") ; for (i = " + sum + "; " + sum +
                                                " < i; i = " + sum + ") ; switch (" + sum + ") { case " + sum + ": break; } float w[" + sum +
                                                "]; float l = " + sum + ", m = {" + sum + "}; while (" + sum + ") ; return;"));
    check(apart.has_value(), "long expressions one after another are each read");
    if (!apart) std::fprintf(stderr, "  %.300s\n", apart.error().c_str());
    // GOAL: what the conversions write is bounded apart from what they read: a short text that would grow past
    //       4 MiB is refused.
    // WHY-THIS-SHAPE: the private name of a shader's own max() is longer than any word of the shader's that
    //       starts like it, so one long word makes every call long; no other insertion is near the bound
    //       within the token bound.
    // CONTROL: T41a: backend/daemon/we_compat/shader_conversions.cpp count() allowing a hundred times
    //       kMaxWrittenBytes -> "FAIL: refused for what would be written". Restored.
    const auto grown = writeConversions("#version 450\nfloat wpx_own" + std::string(8000, 'x') + ";\nvec3 max(vec3 a, vec3 b) { return a; }\n"
                                        "void main() { vec3 a = vec3(1.0);\n" + times("a = max(a, a);\n", 1000) + "}\n");
    const bool bounded = !grown && contains(grown.error(), "bytes of conversions");
    check(bounded, "refused for what would be written");
    if (!bounded) std::fprintf(stderr, "  %.300s\n", grown ? "converted" : grown.error().c_str());
    // As long as is read, through the compiler process: glslang must live to answer.
    const auto compiler = startedCompiler(WALLPAPERX_SHADER_COMPILER_PATH, std::nullopt);
    if (!compiler) harnessFailure(compiler.error());
    const std::pair<const char*, std::string> longest[] = {
        {"remainders", "float a = v_T; a = a" + times(" % 2", 2000) + "; gl_FragColor = vec4(a);"},
        {"a sum", "float a = v_T" + times(" + v_T * 2", 1000) + "; gl_FragColor = vec4(a);"},
        {"else-ifs", "float a = v_T; if (a) a = 1;" + times(" else if (a > 1) a = 2;", 1000) + " gl_FragColor = vec4(a);"},
    };
    for (const auto& [what, body] : longest) {
        if (!compiler) break;
        const auto out = compiler->compile(loose(body));
        check(out.has_value(), (std::string("a long chain compiles: ") + what).c_str());
        if (!out) std::fprintf(stderr, "  %s: %s\n", what, out.error().reason.c_str());
    }
    // Brackets no author comes near, with room to spare under the bound.
    check(writeConversions(wrapped("a = " + times("(", 40) + "1" + times(")", 40) + ";")).has_value(), "forty brackets are read");
    for (const char* cut : {"#version 450\nvoid main() {", "#version 450\nvoid main(", "#version 450\nstruct", "#version 450\nlayout(", "",
                            "#version 450\nvoid main() { float a[", "#version 450\nvoid main() { float a[2] = {1.0,", "#version 450\nprecision"}) {
        const auto out = writeConversions(cut);
        check(std::string_view(cut).empty() ? out.has_value() : !out.has_value(), (std::string("cut short: ") + cut).c_str());
    }
}

// GOAL: the translator's text handling: on "uniform float a; uniform vec4 b; // {...}" the annotation
//       goes to b; a file-scope inverse(mat3(...)) initializer compiles with and without the shader's
//       own inverse for another type, and a shader's own mat3 inverse still lets it call the built-in
//       on a mat4; a compile error after a multi-line declaration names the line its author wrote.
// WHY-THIS-SHAPE: the error line is matched as "file:line:" so an off-by-the-moved-lines number fails;
//       the inverse cases compile, since what breaks is a missing forwarder or a forwarder clash.
// CONTROL: backend/daemon/we_compat/shader_annotations.cpp scanAnnotations() taking the first ';' not the
//       last (two_decl) -> "FAIL: the annotation goes to the second declaration on a line".
//       backend/daemon/we_compat/shader_translate.cpp: the definesFunction test dropped so a call counts
//       as an own inverse (inverse_call) -> "FAIL: a file-scope inverse(mat3) initializer compiles"; the forwarders left out (inverse_fwd) -> "FAIL:
//       an own mat3 inverse leaves the built-in mat4 one reachable"; a moved declaration keeping no line
//       breaks (lines) -> "FAIL: a compile error names its author's line". Each restored; all four held
//       again in T41a.
void textHandling()
{
    const auto two = translateProgram(minimal("uniform float g_A; uniform vec4 g_B; // {\"material\":\"b\"}\n"
                                              "void main() { gl_FragColor = g_B * g_A; }\n"));
    const Parameter* b = two ? two->parameterFor("b") : nullptr;
    check(b && b->name == "g_B" && two->parameters.size() == 2 && two->parameters[0].material.empty(),
          "the annotation goes to the second declaration on a line");
    const auto initializer = translateProgram(minimal("mat3 g_M = inverse(mat3(2.0));\nvoid main() { gl_FragColor = vec4(g_M[0], 1.0); }\n"));
    if (!initializer) std::fprintf(stderr, "  %s\n", initializer.error().c_str());
    check(initializer.has_value(), "a file-scope inverse(mat3) initializer compiles");
    const auto both = translateProgram(minimal("mat2 inverse(mat2 m) { return m; }\nmat3 g_M = inverse(mat3(2.0));\n"
                                               "void main() { gl_FragColor = vec4(g_M[0], inverse(mat2(1.0))[0].x); }\n"));
    if (!both) std::fprintf(stderr, "  %s\n", both.error().c_str());
    check(both.has_value(), "a file-scope inverse(mat3) initializer compiles beside the shader's own mat2 inverse");
    const auto own = translateProgram(minimal("mat3 inverse(mat3 m) { return m; }\n"
                                              "void main() { gl_FragColor = inverse(mat4(2.0))[0] + vec4(inverse(mat3(1.0))[0], 0.0); }\n"));
    if (!own) std::fprintf(stderr, "  %s\n", own.error().c_str());
    check(own.has_value(), "an own mat3 inverse leaves the built-in mat4 one reachable");
    const auto lines = translateProgram(minimal("uniform float\n    g_A;\nuniform vec4\n  g_B;\nvoid main() {\n"
                                                "  gl_FragColor = undefinedThing;\n}\n"));
    const bool named = !lines && contains(lines.error(), "m.frag:6:");
    check(named, "a compile error names its author's line");
    if (!named) std::fprintf(stderr, "  %s\n", lines ? "compiled" : lines.error().c_str());
}

// GOAL: an annotation default is read by the shared number rule: blanks or one comma between
//       numbers ("0.0, 1.0", "0,1", "0 ,1", "0\t,\t1", "1, 2 3", " 1 0.5  2 "), a bare number, 16
//       numbers; refused, naming the parameter: "+1", "1-2", "inf 0", 17 numbers, "1,,2", "1, ,2",
//       ",1", "1,", "1 , ". (P4-4D refused "0.0, 1.0"; P4-4E's comma rule replaced that.)
// WHY-THIS-SHAPE: the read values are compared, not only that it compiled; refusals are matched by
//       the parameter's name so a refusal for another reason cannot pass.
// CONTROL: shared/we_numbers.h readNumbers(), where the rules live now (control_run.sh, --phase
//       defaults): the comma branch made never taken -> "FAIL: the default "0.0, 1.0" is read"; the end
//       after a comma answering the count -> "FAIL: the default "1," is refused"; a full `out`
//       answering the count instead of refusing -> "FAIL: the default of 17 numbers is refused".
//       backend/daemon/we_compat/shader_translate.cpp defaultOf's refusal made a silent {} (default_silent)
//       -> "FAIL: the default "+1" is refused". Each restored.
void defaults()
{
    const auto readAs = [](const std::string& text) -> std::optional<std::vector<double>> {
        const auto program = translateProgram(minimal("uniform vec4 g_D; // {\"material\":\"d\",\"default\":\"" + text +
                                                      "\"}\nvoid main() { gl_FragColor = g_D; }\n"));
        if (!program) {
            if (!contains(program.error(), "gives g_D the default")) std::fprintf(stderr, "  %s\n", program.error().c_str());
            return std::nullopt;
        }
        const Parameter* d = program->parameterFor("d");
        return d ? std::optional(d->defaultValue) : std::nullopt;
    };
    const std::vector<std::pair<std::string, std::vector<double>>> good = {
        {"0.0, 1.0", {0, 1}}, {"0,1", {0, 1}}, {"0 ,1", {0, 1}}, {"0\\t,\\t1", {0, 1}}, {"1, 2 3", {1, 2, 3}},
        {" 1 0.5  2 ", {1, 0.5, 2}}, {"0.315, 0.135, 0.1125", {0.315, 0.135, 0.1125}},
        {"1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16", {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}}};
    for (const auto& [text, values] : good) {
        check(readAs(text) == values, ("the default \"" + text + "\" is read").c_str());
    }
    for (const char* bad : {"+1", "1-2", "inf 0", "1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17", "1,,2", "1, ,2", ",1", "1,", "1 , "}) {
        const auto program = translateProgram(minimal(std::string("uniform vec4 g_D; // {\"material\":\"d\",\"default\":\"") + bad +
                                                      "\"}\nvoid main() { gl_FragColor = g_D; }\n"));
        const std::string what = std::string(bad).size() > 20 ? "the default of 17 numbers is refused"
                                                               : std::string("the default \"") + bad + "\" is refused";
        refusedFor(program, "gives g_D the default", what.c_str());
    }
}

// GOAL: an annotation that is JSON but for zeros before a number is read, the zeros making no
//       difference: the number is decimal, a string keeps its zeros, and so do a fraction and an
//       exponent; a switch's annotation too. One with another fault stays unread, its zeros mended or not.
// WHY-THIS-SHAPE: the material's name and the value are compared; each text is refused by JSON, so one
//       read without the rule gives neither.
// CONTROL: T41a, control_batch.sh, --phase leadingZeros, each restored.
//       backend/daemon/we_compat/shader_annotations.cpp withoutLeadingZeros() not knowing strings, ending a string
//       at an escaped quote, taking a digit after a point or an exponent for a number's first, or dropping a
//       lone 0 -> "FAIL: read past its leading zeros: "; annotation() not trying it -> "FAIL: a switch's default
//       is read past its leading zeros"; giving an unread one a material -> "FAIL: left unread: ".
void leadingZeros()
{
    struct Row {
        const char* json;
        const char* material;
        std::vector<double> value;
    };
    const Row rows[] = {
        {R"({"material":"Speed","default":1,"range":[0,01]})", "Speed", {1}},
        {R"({"material":"a 01 \" 02","default":010,"range":[00, 1]})", "a 01 \" 02", {10}},
        {R"({"material":"s","default":-007.050})", "s", {-7.05}},
        {R"({"material":"s","default":00.5e-01})", "s", {0.05}},
        {R"({"material":"s","default":1.001e02,"x":[ 01 ,-00,1.0]})", "s", {100.1}},
        {R"({"material":"s","default":"01 002.5","x":000})", "s", {1, 2.5}},
        {R"({"material":"s","default":01,})", "", {}},
        {R"({"material":"s","default":01x})", "", {}},
        {R"({"material":"s" "default":01})", "", {}},
    };
    for (const Row& row : rows) {
        const auto program = translateProgram(minimal(std::string("uniform vec4 g_D; // ") + row.json + "\nvoid main() { gl_FragColor = g_D; }\n"));
        const Parameter* d = program && program->parameters.size() == 1 ? &program->parameters[0] : nullptr;
        const bool held = d && d->material == row.material && d->defaultValue == row.value;
        check(held, (std::string(*row.material ? "read past its leading zeros: " : "left unread: ") + row.json).c_str());
        if (!held) std::fprintf(stderr, "  %s\n", !program ? program.error().c_str() : d ? d->material.c_str() : "no parameter");
    }
    const auto combo = translateProgram(minimal("// [COMBO] {\"combo\":\"MODE\",\"default\":03}\nvoid main() { gl_FragColor = vec4(1.0); }\n"));
    check(combo && combo->defines.contains("MODE") && combo->defines.at("MODE") == 3, "a switch's default is read past its leading zeros");
}

// GOAL: every TextureFormat a player symbol names is defined as its .tex file number (spec_tex.md):
//       RGBA8 0, DXT5 4, DXT3 6, DXT1 7, RG88 8, R8 9.
// CONTROL: backend/daemon/we_compat/texture_format.h, each alone: Rgba8 made 1, Bc2 made 5, R8 made 8 ->
//       "FAIL: every texture format is defined as its file number". Restored (T42a).
void textureFormats()
{
    const std::vector<std::pair<TextureFormat, std::int64_t>> numbers = {{TextureFormat::Rgba8, 0}, {TextureFormat::Bc3, 4},
                                                                         {TextureFormat::Bc2, 6},   {TextureFormat::Bc1, 7},
                                                                         {TextureFormat::Rg8, 8},   {TextureFormat::R8, 9}};
    ProgramInput in = minimal("void main() { gl_FragColor = vec4(1.0); }\n");
    for (std::size_t i = 0; i < numbers.size(); ++i) in.request.symbols.textureFormats[i] = numbers[i].first;
    const auto program = translateProgram(in);
    bool all = program.has_value();
    for (std::size_t i = 0; all && i < numbers.size(); ++i) {
        const auto at = program->defines.find(std::format("TEX{}FORMAT", i));
        all = at != program->defines.end() && at->second == numbers[i].second;
    }
    check(all, "every texture format is defined as its file number");
}

// A package of `inPackage` and an assets folder of `inAssets`, under a folder of its own.
std::optional<SceneFiles> sceneFiles(const std::vector<std::pair<std::string, std::string>>& inPackage,
                                     const std::vector<std::pair<std::string, std::string>>& inAssets)
{
    const auto u32 = [](std::string& out, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) out += char((v >> (8 * i)) & 0xff);
    };
    std::string pkg;
    u32(pkg, 8);
    pkg += "PKGV0018";
    u32(pkg, std::uint32_t(inPackage.size()));
    std::uint32_t offset = 0;
    for (const auto& [name, bytes] : inPackage) {
        u32(pkg, std::uint32_t(name.size()));
        pkg += name;
        u32(pkg, offset);
        u32(pkg, std::uint32_t(bytes.size()));
        offset += std::uint32_t(bytes.size());
    }
    for (const auto& [name, bytes] : inPackage) pkg += bytes;
    const fs::path root = freshDir("files");
    bool written = writeFile(root / "scene.pkg", pkg);
    for (const auto& [name, bytes] : inAssets) written = writeFile(root / "assets" / name, bytes) && written;
    std::error_code ec;
    fs::create_directories(root / "assets", ec);
    if (!written || ec) return std::nullopt;
    auto package = Package::open(UniqueFd(::open((root / "scene.pkg").c_str(), O_RDONLY | O_CLOEXEC)));
    UniqueFd assets(::open((root / "assets").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!package || !assets) {
        harnessFailure("the fixture package or assets folder did not open");
        return std::nullopt;
    }
    return SceneFiles(std::move(*package), std::move(assets));
}

// GOAL: a program's files are gathered from the package first and the assets after, includes
//       transitively; an include that is missing is listed as unavailable, a missing stage is refused.
// WHY-THIS-SHAPE: the assets hold a different common_t.h, so the bytes show which copy won; deeper_t.h
//       is named only inside an include, so it is there only if includes are followed.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp, each alone: in gatherIncludes() the inner
//       includes not queued (gather_inner) -> "FAIL: the package's include wins, and an include's own
//       includes are gathered", and the unavailable entry not recorded (gather_unavailable) -> "FAIL: a
//       missing include is listed with why"; in gatherProgramInput() a missing stage given Kind::Shader
//       (gather_stage) -> "FAIL: a shader with no stage files is refused". Each restored. The first two again T88b, 2026-12-29. Package-over-assets order (scene_files.cpp) has no
//       control this round.
void gathers()
{
    const auto files = sceneFiles({{"shaders/t.vert", kVertex},
                                   {"shaders/t.frag", kFragment},
                                   {"shaders/common_t.h", "float helperScale() { return 2.0; }\n"}},
                                  {{"shaders/common_t.h", "this copy must lose"},
                                   {"shaders/sampling_t.h", "#include \"deeper_t.h\"\n#include \"missing_t.h\"\n"
                                                            "vec4 firstTexture(vec2 uv) { return texSample2D(g_Texture0, uv); }\n"},
                                   {"shaders/deeper_t.h", "\n"}});
    if (!files) return;
    ProgramRequest request;
    request.shader = "t";
    const auto input = gatherProgramInput(*files, request);
    check(input.has_value(), "a program's files are gathered");
    if (!input) return;
    std::map<std::string, std::string> includes;
    for (const auto& file : input->includes) includes[file.name] = file.bytes;
    check(includes.size() == 3 && includes["common_t.h"] == "float helperScale() { return 2.0; }\n" &&
              includes.contains("deeper_t.h") && includes.contains("sampling_t.h"),
          "the package's include wins, and an include's own includes are gathered");
    check(input->unavailable.contains("missing_t.h") && contains(input->unavailable.at("missing_t.h"), "neither"),
          "a missing include is listed with why");
    request.shader = "absent";
    const auto missing = gatherProgramInput(*files, request);
    check(!missing && missing.error().kind == CompileFailure::Kind::Source, "a shader with no stage files is refused");
}

// ---- the compiler process and the cache -----------------------------------------------------------

using Kind = CompileFailure::Kind;
const fs::path kRealCompiler = WALLPAPERX_SHADER_COMPILER_PATH;

std::string quoted(const fs::path& path) { return "'" + path.string() + "'"; }

// A stand-in compiler: a script ShaderCompiler starts exactly as it starts the real one (no
// environment, the request on standard input, which is also where the answer goes).
fs::path script(const fs::path& dir, const std::string& name, const std::string& text)
{
    const fs::path path = dir / name;
    if (!writeFile(path, "#!/bin/sh\n" + text)) return {};
    std::error_code ec;
    fs::permissions(path, fs::perms::owner_all, ec);
    if (ec) {
        harnessFailure("could not make " + path.string() + " runnable: " + ec.message());
        return {};
    }
    return path;
}

// Gives 32 bytes of identity, as the real compiler does first.
const std::string kIdentity = "printf '%032d' 0 >&0\n";

// Logs its pid, then is `program` under that pid.
std::string logged(const fs::path& log, const fs::path& program)
{
    return "echo $$ >> " + quoted(log) + "\nexec " + quoted(program) + "\n";
}

// The pids of the compiler processes started so far, first to last.
std::vector<int> starts(const fs::path& log)
{
    std::vector<int> out;
    std::istringstream in(readFile(log));
    for (int pid; in >> pid;) out.push_back(pid);
    return out;
}

// Gone or a zombie: for a process this one is not the parent of, whose reaping is someone else's.
bool ended(int pid)
{
    const std::string stat = readFile("/proc/" + std::to_string(pid) + "/stat");
    const std::size_t name = stat.rfind(')');
    return name == std::string::npos || stat.substr(name, 3) == ") Z";
}

bool waitFor(const std::function<bool()>& done, std::chrono::milliseconds most)
{
    const auto deadline = std::chrono::steady_clock::now() + most;
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) return done();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

std::vector<int> childrenOf(int pid)
{
    const std::string task = std::to_string(pid);
    std::vector<int> out;
    std::istringstream in(readFile("/proc/" + task + "/task/" + task + "/children"));
    for (int child; in >> child;) out.push_back(child);
    return out;
}

// The last compiler process started is killed and has ended; its parent, this process, reaps it later.
void killServer(const fs::path& log)
{
    const auto pids = starts(log);
    if (pids.empty() || ::kill(pids.back(), SIGKILL) != 0 || !waitFor([&] { return ended(pids.back()); }, std::chrono::seconds(5))) {
        harnessFailure("the compiler process could not be killed");
    }
}

// tests/compiler_stand_in.cpp beside version `library` of its library, in a folder of its own.
fs::path standIn(const fs::path& dir, const std::string& library = "1-build-id")
{
    std::error_code ec, libraryEc;
    fs::create_directories(dir, ec);
    fs::copy_file(WALLPAPERX_COMPILER_STAND_IN_PATH, dir / "stand-in", ec);
    fs::copy_file(fs::path(WALLPAPERX_STAND_IN_LIBRARIES) / library / "libstandin.so", dir / "libstandin.so",
                  fs::copy_options::overwrite_existing, libraryEc);
    if (ec || libraryEc) {
        harnessFailure("could not lay the stand-in compiler out: " + (ec ? ec : libraryEc).message());
        return {};
    }
    return dir / "stand-in";
}

// What the stand-in answers an order: its words, or what the failure says.
std::string ordered(const ShaderCompiler& compiler, const std::string& order)
{
    const auto result = compiler.compile(minimal(order));
    if (result) return "a program";
    return (result.error().kind == CompileFailure::Kind::Shader ? "" : "FAILED ") + result.error().reason;
}

// A stand-in compiler that logs its pid, and its one server process once started; nothing, with a
// harness fault, when it does not start.
struct Obeying {
    fs::path log;
    fs::path entries;
    std::optional<ShaderCompiler> compiler;

    int server() const { return starts(log).back(); }
    std::vector<int> children() const { return childrenOf(server()); }
};
std::optional<Obeying> obeying(const std::string& name)
{
    const fs::path dir = freshDir(name);
    Obeying out{dir / "log", dir / "entries", {}};
    const fs::path told = script(dir, "told", logged(out.log, standIn(dir / "stand-in")));
    if (told.empty()) return std::nullopt;
    auto made = startedCompiler(told, ShaderCache(out.entries));
    if (!made || starts(out.log).size() != 1) {
        harnessFailure("the stand-in could not be started" + (made ? std::string() : ": " + made.error()));
        return std::nullopt;
    }
    out.compiler.emplace(std::move(*made));
    return out;
}

int entryCount(const fs::path& folder, int* temporaries = nullptr)
{
    int entries = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(folder, ec)) {
        const std::string name = e.path().filename().string();
        if (name.ends_with(".wpxprog")) ++entries;
        if (temporaries && name.starts_with(".tmp.")) ++*temporaries;
    }
    return entries;
}

fs::path compilerCopy(const fs::path& dir)
{
    std::error_code ec;
    fs::copy_file(kRealCompiler, dir / "compiler", ec);
    if (ec) {
        harnessFailure("could not copy the compiler: " + ec.message());
        return {};
    }
    return dir / "compiler";
}

bool runnable(const fs::path& path, bool yes)
{
    std::error_code ec;
    fs::permissions(path, yes ? fs::perms::owner_all : fs::perms::none, ec);
    if (ec) harnessFailure("could not change whether " + path.string() + " runs: " + ec.message());
    return !ec;
}

// GOAL: a compile runs in the compiler process and is stored; the next identical compile is served
//       from the cache without the process; a damaged entry is not used and is replaced; a changed
//       source misses; a shader error is the shader's and is cached.
// WHY-THIS-SHAPE: after the first compile the compiler process is killed and its file made unrunnable,
//       so a second success can only have come from the cache.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp compile(), each alone: the cached answer never
//       returned -> "FAIL: the same request is answered from the cache"; only programs cacheable -> "FAIL:
//       a shader error is answered from the cache as well". Restored (T42a).
void compilesAndCaches()
{
    const fs::path dir = freshDir("cache");
    const fs::path log = dir / "log";
    const fs::path copy = script(dir, "compiler", logged(log, kRealCompiler));
    if (copy.empty()) return;
    const fs::path folder = dir / "entries";
    auto compiler = startedCompiler(copy, ShaderCache(folder));
    check(compiler.has_value(), "a compiler is made from its executable");
    if (!compiler) return;
    const ProgramInput in = synthetic();
    const auto first = compiler->compile(in);
    if (!first) std::fprintf(stderr, "  %s\n", first.error().reason.c_str());
    check(first.has_value(), "the compiler process compiles the synthetic program");
    std::vector<fs::path> entries;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(folder, ec)) entries.push_back(e.path());
    check(entries.size() == 1, "one entry is stored");
    if (!first || entries.size() != 1) return;

    if (!runnable(copy, false)) return;
    killServer(log);
    const auto cached = compiler->compile(in);
    check(cached && encodeProgram(*cached) == encodeProgram(*first), "the same request is answered from the cache");
    ProgramInput changed = in;
    changed.fragment.bytes += "\n";
    const auto miss = compiler->compile(changed);
    check(!miss && miss.error().kind == Kind::Compiler, "a changed source misses the cache and needs the process");

    // GOAL: an entry whose stored digest no longer matches its payload is not used.
    // WHY-THIS-SHAPE: the digest field (after the 8-byte magic and the 32-byte key) is damaged, not the
    //       payload: the payload still decodes, so only the cache's digest test can refuse it. A byte in
    //       the payload could land where decodeProgram refuses it and pass with the digest test gone.
    // CONTROL: backend/daemon/we_compat/shader_cache.cpp load()'s digest memcmp removed (cache_digest) ->
    //       "FAIL: a damaged entry is not used". Restored.
    std::string damaged = readFile(entries[0]);
    if (damaged.size() < 80) {
        harnessFailure("the stored entry is too short to hold its header");
        return;
    }
    damaged[40] ^= 0x40;
    if (!writeFile(entries[0], damaged)) return;
    check(!compiler->compile(in), "a damaged entry is not used");
    if (!runnable(copy, true)) return;
    const auto rebuilt = compiler->compile(in);
    check(rebuilt && encodeProgram(*rebuilt) == encodeProgram(*first) && readFile(entries[0]) != damaged,
          "the damaged entry is compiled again and replaced");

    const auto shaderError = compiler->compile(minimal("void main() { gl_FragColor = nothing; }\n"));
    check(!shaderError && shaderError.error().kind == Kind::Shader, "a shader error is reported as the shader's");
    if (!runnable(copy, false)) return;
    killServer(log);
    const auto cachedError = compiler->compile(minimal("void main() { gl_FragColor = nothing; }\n"));
    check(!cachedError && cachedError.error().kind == Kind::Shader && cachedError.error().reason == shaderError.error().reason,
          "a shader error is answered from the cache as well");
    runnable(copy, true);
}

// GOAL: one compiler process answers every compile, each in a child of its own that has seen no other
//       program: no compile, hit or miss, starts another.
// WHY-THIS-SHAPE: the stand-in logs each start under the pid it keeps, so the count is of processes, not
//       of anything the daemon says of itself; and it counts its answers in memory, which a child that
//       served two programs would show.
// CONTROL: backend/daemon/we_compat/compiler_client.cpp run() dropping the server after each answer ->
//       "FAIL: one compiler process answers them all". Restored (T42a). That each child has answered no
//       other program has no control of its own.
void startedOnce()
{
    const fs::path dir = freshDir("once");
    const fs::path log = dir / "log";
    const fs::path counted = script(dir, "counted", logged(log, kRealCompiler));
    const fs::path program = standIn(dir / "stand-in");
    const fs::path standInLog = dir / "stand-in-log";
    const fs::path told = script(dir, "told", logged(standInLog, program));
    if (counted.empty() || program.empty() || told.empty()) return;
    const auto compiler = startedCompiler(counted, ShaderCache(dir / "entries"));
    const auto obedient = startedCompiler(told, std::nullopt);
    if (!compiler || !obedient) {
        harnessFailure("a stand-in could not be started: " + (compiler ? obedient.error() : compiler.error()));
        return;
    }
    const ProgramInput good = synthetic();
    const ProgramInput bad = minimal("void main() { gl_FragColor = nothing; }\n");
    const auto missed = compiler->compile(good);
    const auto hit = compiler->compile(good);
    const auto badMissed = compiler->compile(bad);
    const auto badHit = compiler->compile(bad);
    check(missed && hit && !badMissed && badMissed.error().kind == Kind::Shader && !badHit && badHit.error().kind == Kind::Shader,
          "programs and shader errors are answered, the first time and the second");
    check(starts(log).size() == 1, "one compiler process answers them all");
    const std::string one = ordered(*obedient, "echo one");
    const std::string two = ordered(*obedient, "echo two");
    check(one.starts_with("one pid=") && two.starts_with("two pid=") && one.ends_with("before=0") && two.ends_with("before=0") &&
              one.substr(one.find("pid=")) != two.substr(two.find("pid=")),
          "each program has a child of its own that has answered no other");
    check(starts(standInLog).size() == 1, "and one compiler process behind them");
    if (one.find("pid=") == std::string::npos) std::fprintf(stderr, "  %s\n  %s\n", one.c_str(), two.c_str());
}

// What a CompilerClient on `program` says it is; all zero, with a harness fault, when it does not start.
Sha256Digest identityOf(const fs::path& program)
{
    CompilerClient client(program);
    if (const auto started = client.start(); !started) harnessFailure("a compiler could not be started: " + started.error());
    return client.identity();
}

// GOAL: a compiler's identity is its translation's and its libraries' and nothing else's: another for a
//       program of the same libraries whose translation digest differs; the same for the program in another
//       folder and with other bytes of no effect in it, and for a library in another folder; another for a
//       library of another version, with the linker's build id in it and without.
// WHY-THIS-SHAPE: the stand-in finds its library beside itself, so a folder is a system with that version
//       installed. The program of another digest is production's own sources and link line, so no library can
//       tell the two apart: the stand-in against the real compiler would differ by libraries alone. Which
//       files enter the digest is the translation_digest entry's; that the digest enters the identity is
//       this check's.
// CONTROL: each alone: backend/daemon/we_compat/compiler_server.cpp identity() leaving the digest out, and
//       backend/daemon/we_compat/shader_compiler_main.cpp passing a constant for it -> "FAIL: a change in
//       the translation's own sources changes the identity"; identity() hashing a library's path for its
//       name -> "a library in another folder leaves the identity alone"; leaving out the build id ->
//       "another version of a library changes the identity: build-id"; taking every library to have one ->
//       the same line for no-id; hashing the executable too -> "the compiler built in another folder has
//       the same identity". Each restored (T42a).
void identities()
{
    const fs::path dir = freshDir("identities");
    const fs::path copy = compilerCopy(dir);
    if (copy.empty()) return;
    {
        std::ofstream out(copy, std::ios::binary | std::ios::app);
        out << "a build folder's name";
        out.close();
        if (!out) {
            harnessFailure("could not change the compiler copy");
            return;
        }
    }
    const Sha256Digest real = identityOf(kRealCompiler);
    check(real != Sha256Digest{} && identityOf(copy) == real, "the compiler built in another folder has the same identity");
    const Sha256Digest other = identityOf(WALLPAPERX_OTHER_DIGEST_COMPILER_PATH);
    check(other != Sha256Digest{} && other != real, "a change in the translation's own sources changes the identity");
    for (const std::string id : {"build-id", "no-id"}) {
        const Sha256Digest one = identityOf(standIn(dir / ("one-" + id), "1-" + id));
        const Sha256Digest moved = identityOf(standIn(dir / ("moved-" + id), "1-" + id));
        const Sha256Digest two = identityOf(standIn(dir / ("two-" + id), "2-" + id));
        check(one != Sha256Digest{} && one == moved, ("a library in another folder leaves the identity alone: " + id).c_str());
        check(two != Sha256Digest{} && one != two, ("another version of a library changes the identity: " + id).c_str());
    }
}

// GOAL: a library replaced while the daemon runs: answers stored before are served until the compiler
//       starts again, what the new process answers is stored under the new identity, and a ShaderCompiler
//       made after the change is served that answer and never the old one.
// WHY-THIS-SHAPE: the echoed pid tells which child gave an answer, so a cached one is told from a new
//       one whatever the count of entries says.
// CONTROL: each alone: backend/daemon/we_compat/shader_compiler.cpp compile() never returning a cached
//       answer -> "FAIL: an answer stored before the library changed is served"; storing under the first
//       identity seen -> "FAIL: a compiler made after the change is served the new library's answers
//       alone"; backend/daemon/we_compat/compiler_client.cpp keep() keeping the first identity -> "FAIL:
//       once the compiler has started again, the old library's answers are not served". Each restored
//       (T42a).
void replacedLibrary()
{
    const fs::path dir = freshDir("replaced");
    const fs::path log = dir / "log";
    const fs::path told = script(dir, "told", logged(log, standIn(dir / "system")));
    if (told.empty()) return;
    const fs::path folder = dir / "entries";
    const auto before = startedCompiler(told, ShaderCache(folder));
    if (!before) {
        harnessFailure("the stand-in could not be started: " + before.error());
        return;
    }
    const std::string old = ordered(*before, "echo a");
    // Replaced as a package manager does it, so the running process keeps the file it mapped.
    std::error_code ec;
    fs::copy_file(fs::path(WALLPAPERX_STAND_IN_LIBRARIES) / "2-build-id" / "libstandin.so", dir / "system" / "new", ec);
    if (!ec) fs::rename(dir / "system" / "new", dir / "system" / "libstandin.so", ec);
    if (ec) {
        harnessFailure("could not replace the library: " + ec.message());
        return;
    }
    check(old.starts_with("a pid=") && ordered(*before, "echo a") == old, "an answer stored before the library changed is served");
    killServer(log);
    const std::string other = ordered(*before, "echo b");
    const std::string anew = ordered(*before, "echo a");
    check(starts(log).size() == 2 && other.starts_with("b pid=") && anew.starts_with("a pid=") && anew != old,
          "once the compiler has started again, the old library's answers are not served");
    const auto after = startedCompiler(told, ShaderCache(folder));
    if (!after) {
        harnessFailure("the stand-in could not be started again: " + after.error());
        return;
    }
    check(ordered(*after, "echo a") == anew && ordered(*after, "echo b") == other && entryCount(folder) == 3,
          "a compiler made after the change is served the new library's answers alone");
}

// GOAL: a compiler process that dies before it says who it is is started once more, for start() and for
//       a compile alike; one that can never start is given up after two, in bounded time, and the failure
//       says how it ended: its exit status, a missing library, its signal, or no answer in time.
// WHY-THIS-SHAPE: the scripts log each start, so a success is told to have taken two.
// CONTROL: backend/daemon/we_compat/compiler_client.cpp, each alone: started() giving up at the first
//       failed start -> "FAIL: a compiler process that dies once before its identity"; at the third ->
//       "FAIL: after two starts, in bounded time"; run() counting one failed start already -> "FAIL: and
//       by a compile that found its process dead"; endedHow() without the status, the signal's name, the
//       missing library; launch() calling silence a full queue -> each reason's own line. Each restored
//       (T42a).
void failedStarts()
{
    const fs::path dir = freshDir("starts");
    const fs::path log = dir / "log";
    // Dies at its first and its third start.
    const fs::path faulty = script(dir, "faulty", "echo $$ >> " + quoted(log) + "\ncase $(/usr/bin/wc -l < " + quoted(log) +
                                                      ") in 1|3) exit 9;; esac\nexec " + quoted(kRealCompiler) + "\n");
    if (faulty.empty()) return;
    const auto compiler = startedCompiler(faulty, std::nullopt);
    check(compiler && starts(log).size() == 2, "a compiler process that dies once before its identity is started again by start()");
    if (compiler) {
        killServer(log);
        check(compiler->compile(synthetic()).has_value() && starts(log).size() == 4, "and by a compile that found its process dead");
    }
    const std::tuple<const char*, const char*, const char*> ends[] = {
        {"exit 9", "ended with exit status 9", "its exit status"},
        {"exit 127", "exit status 127: a library it needs is missing", "a missing library"},
        {"kill -SEGV $$", "signal 11 (SEGV)", "its signal"},
        {"exec /bin/sleep 60", "does not answer within 5 seconds", "no answer in time"},
    };
    for (const auto& [end, reason, what] : ends) {
        const fs::path never = dir / "never-log";
        std::error_code ec;
        fs::remove(never, ec);
        const fs::path program = script(dir, "never", "echo $$ >> " + quoted(never) + "\n" + end + "\n");
        if (program.empty()) return;
        const auto start = std::chrono::steady_clock::now();
        const auto made = startedCompiler(program, std::nullopt);
        const auto took = std::chrono::steady_clock::now() - start;
        check(!made && contains(made.error(), "gives no identity") && contains(made.error(), reason),
              (std::string("a compiler that never starts is said to have ended by ") + what).c_str());
        check(starts(never).size() == 2 && took < 2 * kCompilerServerLimit + std::chrono::seconds(2),
              (std::string("after two starts, in bounded time: ") + what).c_str());
        if (!made) std::fprintf(stderr, "  %s\n", made.error().c_str());
    }
    const auto missing = startedCompiler(dir / "absent", std::nullopt);
    check(!missing && contains(missing.error(), "could not be started"), "a compiler that is not there is said not to start");
    if (!missing) std::fprintf(stderr, "  %s\n", missing.error().c_str());
}

// GOAL: a program already in the cache is answered while the compiler process starts, however long that
//       takes; the program that needs the process is then compiled by the next one.
// WHY-THIS-SHAPE: the replacement process sleeps instead of saying who it is, and is killed once it has had
//       kCompilerServerLimit. A lookup that waited for it would come back only after that, so finding it
//       alive after the answer shows there was no wait, with no bound on how fast the answer came. The
//       script logs after it has seen `slow`, so removing the file cannot change what a logged one became.
// CONTROL: each alone: backend/daemon/we_compat/shader_compiler.cpp compile() calling m_client->start()
//       before it looks in the cache -> "FAIL: a cached program does not wait for a compiler process to
//       start" (re-run as worded here, T43a, cache_waits);
//       backend/daemon/we_compat/compiler_client.cpp started() giving up at the first failed start ->
//       "FAIL: the program that needs the process is compiled once the slow one is replaced". Each
//       restored (T42a).
void cachedWhileStarting()
{
    const fs::path dir = freshDir("slow");
    const fs::path log = dir / "log";
    const fs::path slow = dir / "slow";
    const fs::path program = script(dir, "compiler", "if [ -e " + quoted(slow) + " ]; then echo $$ >> " + quoted(log) +
                                                         "; exec /bin/sleep 60; fi\n" + logged(log, kRealCompiler));
    if (program.empty()) return;
    const auto compiler = startedCompiler(program, ShaderCache(dir / "entries"));
    if (!compiler || !compiler->compile(synthetic())) {
        harnessFailure("the compiler could not be started, or does not compile");
        return;
    }
    if (!writeFile(slow, "")) return;
    killServer(log);
    bool compiled = false;
    {
        const std::jthread waiting([&] { compiled = compiler->compile(minimal("void main() { gl_FragColor = vec4(1.0); }\n")).has_value(); });
        if (!waitFor([&] { return starts(log).size() == 2; }, std::chrono::seconds(5))) {
            harnessFailure("the slow compiler process was not started");
            return;
        }
        const bool cached = compiler->compile(synthetic()).has_value();
        check(cached && !ended(starts(log)[1]), "a cached program does not wait for a compiler process to start");
        std::error_code ec;
        fs::remove(slow, ec);
    }
    check(compiled && starts(log).size() == 3, "the program that needs the process is compiled once the slow one is replaced");
}

// GOAL (P4.379): a start that its caller stops waiting for ends that wait at once and goes on by itself, and the
//       next start() is answered by that same process; a ShaderCompiler given back while its process starts
//       ends it without waiting out the start.
// WHY-THIS-SHAPE: the process is held by a file, for as long as the test likes. Both waits would otherwise last
//       kCompilerServerLimit, 5 s, so the bound of half that is far from either answer.
// CONTROL: control_batch.sh, --phase startGivenUp, each restored green, in backend/daemon/we_compat/compiler_client.cpp:
//       current() waiting whatever its token says (current_deaf) -> "FAIL: a start nobody waits for any more
//       ends its caller's wait at once"; launch() not listening to its token (launch_deaf) -> "FAIL: a compiler
//       given back while it starts ends at once".
void startGivenUp()
{
    const fs::path dir = freshDir("givenup");
    const fs::path log = dir / "log";
    const fs::path slow = dir / "slow";
    const fs::path program = script(dir, "compiler", "echo $$ >> " + quoted(log) + "\nwhile [ -e " + quoted(slow) +
                                                         " ]; do /bin/sleep 0.01; done\nexec " + quoted(kRealCompiler) + "\n");
    if (program.empty() || !writeFile(slow, "")) return;
    auto compiler = ShaderCompiler::create(program, std::nullopt);
    if (!compiler) {
        harnessFailure("a ShaderCompiler could not be made: " + compiler.error());
        return;
    }
    using Clock = std::chrono::steady_clock;
    const auto giveUp = [&](ShaderCompiler& starting, std::size_t process) -> std::optional<Clock::duration> {
        std::stop_source stop;
        bool refused = false;
        Clock::time_point asked, ended;
        {
            const std::jthread waiting([&] {
                refused = !starting.start(stop.get_token()).has_value();
                ended = Clock::now();
            });
            const bool begun = waitFor([&] { return starts(log).size() == process; }, std::chrono::seconds(3));
            asked = Clock::now();
            stop.request_stop();
            if (!begun) harnessFailure("the held compiler process was not started");
        }
        return refused ? std::optional(ended - asked) : std::nullopt;
    };
    const auto took = giveUp(*compiler, 1);
    check(took && *took < kCompilerServerLimit / 2 && !compiler->started(), "a start nobody waits for any more ends its caller's wait at once");
    const bool alive = starts(log).size() == 1 && !ended(starts(log)[0]);
    std::error_code ec;
    fs::remove(slow, ec);
    const bool joined = compiler->start().has_value() && compiler->started() && starts(log).size() == 1;
    check(alive && joined, "the next start is answered by the process the one given up began");

    if (!writeFile(slow, "")) return;
    auto second = ShaderCompiler::create(program, std::nullopt);
    if (!second || !giveUp(*second, 2)) return;
    const int process = starts(log)[1];
    const auto from = Clock::now();
    second = std::unexpected(std::string());
    check(Clock::now() - from < kCompilerServerLimit / 2 && ended(process), "a compiler given back while it starts ends at once");
    fs::remove(slow, ec);
}

// GOAL: a compiler process that was killed is said to have been given up for what it did: no answer in
//       time, an answer of the wrong form, or killed by another; never one of these for another, to any of
//       the programs waiting on it.
// WHY-THIS-SHAPE: all three end on signal 9, which alone names none of them. The process that answers
//       wrongly stays alive, so that it is the daemon that kills it. Of four programs waiting on a silent
//       one, three see only that the first one's SIGKILL closed its socket. A wrong form is sent as the
//       identity alone: a script cannot reach a program's own socket.
// CONTROL: backend/daemon/we_compat/compiler_client.cpp, each alone: end() working the reason out anew for
//       each caller -> "FAIL: every program waiting on a silent compiler"; launch() calling a wrong
//       message silence -> "FAIL: a wrong identity is said to be one"; endNow() not telling another's
//       SIGKILL -> the two "killed by another" lines. Each restored (T42a).
void whyKilled()
{
    const fs::path dir = freshDir("why");
    const std::string silent = "does not answer within 5 seconds", wrong = "answers with a message of the wrong form",
                      outside = "was killed (signal 9) from outside";
    const auto saysOnly = [&](const std::string& said, const std::string& reason, const char* what) {
        bool only = contains(said, reason);
        for (const std::string& other : {silent, wrong, outside}) only = only && (other == reason || !contains(said, other));
        check(only, what);
        if (!only) std::fprintf(stderr, "  %s\n", said.c_str());
    };
    const std::tuple<const char*, std::string, std::string, const char*> starts[] = {
        {"wrong", "printf '%031d' 0 >&0\nexec /bin/sleep 60\n", wrong, "a wrong identity is said to be one, not a late one"},
        {"killed", "kill -KILL $$\n", outside, "a compiler killed by another before its identity is said to be"},
    };
    for (const auto& [name, text, reason, what] : starts) {
        const fs::path program = script(dir, name, text);
        if (program.empty()) return;
        const auto made = startedCompiler(program, std::nullopt);
        saysOnly(made ? "started" : made.error(), reason, what);
    }

    const fs::path dies = script(dir, "dies", kIdentity + "kill -KILL $$\n");
    const fs::path hangs = script(dir, "hangs", kIdentity + "exec /bin/sleep 60\n");
    if (dies.empty() || hangs.empty()) return;
    const auto dying = startedCompiler(dies, std::nullopt);
    const auto hanging = startedCompiler(hangs, std::nullopt);
    if (!dying || !hanging) {
        harnessFailure("a stand-in could not be started");
        return;
    }
    saysOnly(ordered(*dying, "echo a"), outside, "a compiler killed by another while it serves is said to be");
    std::vector<std::string> said(4);
    {
        std::vector<std::jthread> waiting;
        for (std::string& one : said) waiting.emplace_back([&] { one = ordered(*hanging, "echo a"); });
    }
    for (const std::string& one : said) saysOnly(one, silent, "every program waiting on a silent compiler is told that it was silent");
}

// GOAL: start() takes an identity of exactly 32 bytes and refuses 0, 31 and 33, saying of the last two
//       that their form is wrong.
// CONTROL: backend/daemon/we_compat/compiler_client.cpp launch(), each alone: 31 bytes accepted, 0
//       accepted, the read cut at 32, 33 asked for -> the 31, 0, 33 and 32-byte lines. Each restored
//       (T42a).
void identifyLength()
{
    const fs::path dir = freshDir("idlen");
    for (int n : {0, 31, 32, 33}) {
        const std::string answer = n == 0 ? ":" : std::format("printf '%0{}d' 0 >&0", n);
        const fs::path silent = script(dir, std::format("id{}", n), answer + "\nexit 0\n");
        if (silent.empty()) return;
        const auto made = startedCompiler(silent, std::nullopt);
        if (n == 32) {
            check(made.has_value(), "a 32-byte identity is taken");
        } else {
            const char* reason = n == 0 ? "gives no identity: it ended with exit status 0" : "gives no identity: it answers with a message of the wrong form";
            check(!made && contains(made.error(), reason), std::format("a {}-byte identity is refused, with why", n).c_str());
            if (!made) std::fprintf(stderr, "  %s\n", made.error().c_str());
        }
    }
}

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kMemoryLimited = false;
#else
constexpr bool kMemoryLimited = true;
#endif

// The compiler process spoken to as the daemon does (compiler_server.h), but one step at a time.
struct Conversation {
    pid_t server = -1;
    UniqueFd control, work, report;
    ~Conversation()
    {
        if (server <= 0) return;
        ::kill(server, SIGKILL);
        while (::waitpid(server, nullptr, 0) < 0 && errno == EINTR) {
        }
    }

    // Starts it and hands it one program's two sockets, with no byte of a request; false after a harness fault.
    bool open()
    {
        const auto fault = [](const char* what) {
            harnessFailure(std::string("the compiler process could not be spoken to: ") + what);
            return false;
        };
        const auto pair = [](int type, UniqueFd& ours, UniqueFd& theirs) {
            int ends[2];
            if (::socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, ends) != 0) return false;
            ours = UniqueFd(ends[0]);
            theirs = UniqueFd(ends[1]);
            return true;
        };
        UniqueFd theirControl, theirWork, theirReport;
        if (!pair(SOCK_SEQPACKET, control, theirControl) || !pair(SOCK_STREAM, work, theirWork) || !pair(SOCK_SEQPACKET, report, theirReport)) {
            return fault("no socket pair");
        }
        posix_spawn_file_actions_t actions;
        if (posix_spawn_file_actions_init(&actions) != 0) return fault("no spawn actions");
        char name[] = "wallpaperx-shader-compiler";
        char* argv[] = {name, nullptr};
        char* envp[] = {nullptr};
        const int spawned = posix_spawn_file_actions_adddup2(&actions, theirControl.get(), STDIN_FILENO) != 0
                                ? ENOMEM
                                : posix_spawn(&server, kRealCompiler.c_str(), &actions, nullptr, argv, envp);
        posix_spawn_file_actions_destroy(&actions);
        if (spawned != 0) {
            server = -1;
            return fault("it did not start");
        }
        theirControl.reset();
        Sha256Digest identity;
        if (!receive(control, &identity, sizeof identity)) return fault("it gave no identity");
        char byte = 0;
        iovec io{&byte, 1};
        const int sockets[2] = {theirWork.get(), theirReport.get()};
        alignas(cmsghdr) char space[CMSG_SPACE(sizeof sockets)]{};
        msghdr message{};
        message.msg_iov = &io;
        message.msg_iovlen = 1;
        message.msg_control = space;
        message.msg_controllen = sizeof space;
        cmsghdr* header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof sockets);
        std::memcpy(CMSG_DATA(header), sockets, sizeof sockets);
        if (::sendmsg(control.get(), &message, MSG_NOSIGNAL) != 1) return fault("the sockets could not be handed over");
        ProgramReport started{};
        if (!receive(report, &started, sizeof started) || started.kind != ProgramReport::Kind::Started) return fault("it started no child");
        return true;
    }

private:
    static bool receive(const UniqueFd& from, void* to, std::size_t size)
    {
        pollfd event{from.get(), POLLIN, 0};
        return ::poll(&event, 1, 10'000) == 1 && ::recv(from.get(), to, size, MSG_DONTWAIT) == ssize_t(size);
    }
};

// GOAL: a program's child is limited before it reads a byte of the request: 384 MiB of address space, 11 s
//       of processor time, no file writing, 16 descriptors, a core limit of exactly 1 byte (or 0 where the
//       hard limit it inherits already is), and a filter on its system calls. The compiler process itself has
//       the same limits but the descriptors' and the filter.
// WHY-THIS-SHAPE: the request is withheld, so the child seen is blocked in its first read. One given its
//       request, as through ShaderCompiler, looks the same when the limits come after the read. The wait is
//       for the filter, the last of them, and its running out fails. A build with AddressSanitizer or
//       ThreadSanitizer, which the C++ compiler alone says it is, can have no limit on address space and is
//       checked to have none; every other build must have it.
// CONTROL: backend/daemon/we_compat/compiler_server.cpp, which calls the limits of
//       backend/daemon/we_compat/confinement.cpp, each alone: the filter, then the descriptors'
//       limit, moved after the read of the request -> the two "before it reads" lines; no address-space
//       limit, 12 s, a 1-byte file, a 0-byte core -> that limit's line; the address space, and the others,
//       limited in the child only -> "FAIL: the compiler process ..." for address space, processor time
//       and file size. Each restored (T42a). The core limit left out altogether cannot go red here: the
//       sandbox's own hard limit of 1 byte is inherited.
void compilerLimits()
{
    rlimit core{};
    if (::getrlimit(RLIMIT_CORE, &core) != 0) {
        harnessFailure("this process's own core limit could not be read");
        return;
    }
    Conversation talk;
    if (!talk.open()) return;
    int pid = -1;
    const auto filtered = [&] {
        const auto children = childrenOf(talk.server);
        if (children.size() != 1) return false;
        pid = children[0];
        return contains(readFile("/proc/" + std::to_string(pid) + "/status"), "\nSeccomp:\t2");
    };
    check(waitFor(filtered, std::chrono::seconds(5)), "a program's child filters its system calls before it reads the request");
    if (pid < 0) {
        harnessFailure("the program's child was not seen");
        return;
    }
    const auto limitOf = [](int process, std::string_view label) {
        std::istringstream in(readFile("/proc/" + std::to_string(process) + "/limits"));
        for (std::string line; std::getline(in, line);) {
            if (!line.starts_with(label)) continue;
            std::istringstream fields(line.substr(label.size()));
            std::string soft, hard;
            fields >> soft >> hard;
            return soft + " " + hard;
        }
        return std::string("absent");
    };
    const std::string bytes = std::to_string(kCompilerMemoryBytes);
    const std::string as = kMemoryLimited ? bytes + " " + bytes : "unlimited unlimited";
    if (!kMemoryLimited) std::fprintf(stderr, "  NOT APPLICABLE in a sanitizer's build: the 384 MiB of address space\n");
    const std::string coreLimit = core.rlim_max == 0 ? "0 0" : "1 1";
    if (core.rlim_max == 0) wallpaperx::testing::notVerified("the core limit of exactly 1 byte", "this process's own hard limit is 0");
    const auto is = [&](int process, const char* label, const std::string& wanted, const std::string& what) {
        const std::string seen = limitOf(process, label);
        check(seen == wanted, what.c_str());
        if (seen != wanted) std::fprintf(stderr, "  %s: %s, not %s\n", label, seen.c_str(), wanted.c_str());
    };
    is(pid, "Max open files", "16 16", "a program's child is limited to 16 descriptors before it reads the request");
    for (const auto& [process, who] : {std::pair<int, std::string>{pid, "a program's child"}, {int(talk.server), "the compiler process"}}) {
        is(process, "Max core file size", coreLimit, who + " has a core limit of exactly 1 byte");
        is(process, "Max address space", as, who + " has an address space of 384 MiB, or any in a sanitizer's build");
        is(process, "Max cpu time", "11 11", who + " has 11 seconds of processor time");
        is(process, "Max file size", "0 0", who + " may write no file");
    }
    check(!ended(pid), "the child so limited was still waiting for its request");
}

// GOAL: memory running out, glslang's or the compiler's own (exit status 6), is the compiler's failure,
//       naming the 384 MiB as the probable reason, as shaderc says none, and never the shader's: nothing is
//       cached.
// WHY-THIS-SHAPE: a macro doubled 20 times expands to about a million terms, past what glslang can hold
//       in 384 MiB (P4-4D measured 18 and up); compilerLimits shows the limit is in force. Status 6 comes
//       from the stand-in, since no request can make our own code's allocation fail on purpose.
// CONTROL: each alone: backend/daemon/we_compat/shader_translate.cpp error() not throwing for shaderc's
//       silent failure -> both glslang lines; backend/daemon/we_compat/compiler_client.cpp endedHow()
//       without the case of status 6 -> "FAIL: the compiler's own allocation failing (status 6)". Each
//       restored (T42a). That last one not being cached has no control: no answer comes that could be
//       stored.
void outOfMemory()
{
    const fs::path dir = freshDir("oom");
    std::string shader = "#define D0 x\n";
    for (int i = 1; i <= 20; ++i) shader += std::format("#define D{} (D{} + D{})\n", i, i - 1, i - 1);
    shader += "void main() { float x = 1.0; gl_FragColor = vec4(D20); }\n";
    if (kMemoryLimited) {
        const auto compiler = startedCompiler(kRealCompiler, ShaderCache(dir / "entries"));
        if (!compiler) {
            harnessFailure("the compiler could not be started: " + compiler.error());
            return;
        }
        const auto first = compiler->compile(minimal(shader));
        const bool named = !first && first.error().kind == Kind::Compiler && contains(first.error().reason, "probably ran out of its 384 MiB");
        check(named, "glslang running out of the compiler's 384 MiB is the compiler's failure, naming the limit");
        if (!named) std::fprintf(stderr, "  %s\n", first ? "compiled" : first.error().reason.c_str());
        check(entryCount(dir / "entries") == 0, "glslang running out of memory is not cached");
    } else {
        std::fprintf(stderr, "  NOT APPLICABLE in a sanitizer's build: glslang running out of 384 MiB\n");
    }

    const fs::path folder = dir / "own";
    const auto own = startedCompiler(standIn(dir / "stand-in"), ShaderCache(folder));
    if (!own) {
        harnessFailure("the stand-in could not be started: " + own.error());
        return;
    }
    const auto once = own->compile(minimal("exit 6"));
    check(!once && once.error().kind == Kind::Compiler && contains(once.error().reason, "probably ran out of its 384 MiB"),
          "the compiler's own allocation failing (status 6) is the compiler's failure, naming 384 MiB");
    check(entryCount(folder) == 0, "the compiler's own allocation failing is not cached");
}

// GOAL: a request the compiler would refuse -- a shader name past kMaxPackageNameBytes, a request past
//       kMaxCompilerRequestBytes -- is a Source failure and starts no compiler process.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp compile()'s decodeInput pre-check removed
//       (precheck_decode) -> "FAIL: a request whose shader name the compiler would refuse is a Source
//       failure"; that and the size pre-check removed together (precheck_both) -> "FAIL: a request larger
//       than the compiler takes is a Source failure"; precheck_decode -> "FAIL: a request the compiler would
//       refuse is given to no compiler process" too. Each restored, and run again in T42a. The size pre-check
//       alone removed stays green: decodeInput refuses the oversized request as well.
void refusedEarly()
{
    // It says who it is and goes, so a request given to it would start another.
    const fs::path dir = freshDir("early");
    const fs::path log = dir / "log";
    const fs::path counted = script(dir, "counted", "echo $$ >> " + quoted(log) + "\n" + kIdentity);
    if (counted.empty()) return;
    const auto compiler = startedCompiler(counted, std::nullopt);
    if (!compiler) {
        harnessFailure("the counting stand-in could not be identified: " + compiler.error());
        return;
    }
    ProgramInput longName = minimal("void main() { gl_FragColor = vec4(1.0); }\n");
    longName.request.shader = std::string(kMaxPackageNameBytes + 1, 's');
    const ProgramInput large = minimal("void main() { gl_FragColor = vec4(1.0); }\n// " + std::string(kMaxCompilerRequestBytes, 'x') + "\n");
    const auto named = compiler->compile(longName);
    const auto sized = compiler->compile(large);
    check(!named && named.error().kind == Kind::Source, "a request whose shader name the compiler would refuse is a Source failure");
    check(!sized && sized.error().kind == Kind::Source && contains(sized.error().reason, "more than"),
          "a request larger than the compiler takes is a Source failure");
    check(starts(log).size() == 1, "a request the compiler would refuse is given to no compiler process");
}

bool gone(int pid) { return pid > 0 && !fs::exists("/proc/" + std::to_string(pid)); }

// GOAL: a program's child that crashes, ends badly, answers too much, never answers or stops itself is
//       reported as what it did, is gone with no zombie left when the answer comes, is not cached, and
//       leaves the compiler process serving the next program.
// WHY-THIS-SHAPE: the stand-in does each for certain, whatever glslang makes of a hostile shader. Its
//       children are listed after compile() returns, and a zombie is still listed. The two that end only at
//       the 10 s limit run side by side, so the pair costs that once.
// CONTROL: each alone: backend/daemon/we_compat/compiler_server.cpp a child's exit read but not reaped ->
//       "FAIL: gone, and reaped"; a child not killed when told -> "reported as what it did: stop"; the
//       server ending with a child that fails -> "the compiler process outlives them all";
//       backend/daemon/we_compat/compiler_client.cpp any status taken for an answer -> "reported as what
//       it did: crash"; twice the reply's bound -> "...: flood"; the time limit reported in other words ->
//       spin's line and stop's; backend/daemon/we_compat/shader_compiler.cpp a compiler's failure
//       cacheable -> "none of it is cached". Each restored (T42a).
void hostileEnds()
{
    const auto stand = obeying("ends");
    if (!stand) return;
    const auto reported = [](const char* order, const std::string& said, const char* reason) {
        const bool held = said.starts_with("FAILED ") && contains(said, reason);
        check(held, (std::string("reported as what it did: ") + order).c_str());
        if (!held) std::fprintf(stderr, "  %s: %.200s\n", order, said.c_str());
    };
    const std::pair<const char*, const char*> ends[] = {
        {"crash", "signal 11"},      {"abort", "signal 6"},         {"exit 3", "exit status 3"},
        {"flood", "answered more than"}, {"exit 0", "is unreadable"},
    };
    for (const auto& [order, reason] : ends) {
        reported(order, ordered(*stand->compiler, order), reason);
        check(stand->children().empty(), (std::string("gone, and reaped: ") + order).c_str());
    }
    std::string spun, stopped;
    {
        const std::jthread spin([&] { spun = ordered(*stand->compiler, "spin"); });
        const std::jthread stop([&] { stopped = ordered(*stand->compiler, "stop"); });
    }
    reported("spin", spun, "took longer than 10 seconds");
    reported("stop", stopped, "took longer than 10 seconds");
    check(stand->children().empty(), "gone, and reaped: spin and stop");
    check(entryCount(stand->entries) == 0, "none of it is cached");
    check(ordered(*stand->compiler, "echo after").starts_with("after pid=") && starts(stand->log).size() == 1,
          "the compiler process outlives them all and serves the next program");
}

// GOAL: code that has taken a program's child over cannot start a process, signal, trace or read the
//       compiler process, open a file or a socket, leave its session, run another program, outlive its
//       parent or lift a limit, and holds no descriptor but its own socket and the null device; the program
//       compiled beside it works on.
// WHY-THIS-SHAPE: every attempt is made from inside the child, after production's own limits, while
//       another program is being compiled, so the server holds that one's descriptors. That one never ends by
//       itself and is ended here: with work of a set length, a slow attack would look like one that had
//       killed it. It is ended with SIGTERM, which nothing in production sends, and after one more program, by
//       when the server has done all it does about the attack. A signal that did arrive would be SIGCONT. Each name is matched whole: "kill=1" is also the
//       end of "tgkill=1".
// CONTROL: each alone, backend/daemon/we_compat/confinement.cpp allowOnlyComputing(): one refused call allowed
//       -> its own line, and kill's for killgroup too; backend/daemon/we_compat/compiler_server.cpp:
//       close_range() removed -> "FAIL: a program's child holds no descriptor"; every child killed when one ends -> "FAIL: the other program's child
//       is still at work". Each restored (T42a). Aimed at the server, ptrace and readmemory stayed green
//       with the filter open, as the host refuses them by itself; hence the call that names no process.
void hostileReach()
{
    const auto stand = obeying("reach");
    if (!stand) return;
    std::string neighbourSaid;
    std::jthread other([&] { neighbourSaid = ordered(*stand->compiler, "spin"); });
    std::vector<int> beside;
    if (!waitFor([&] { return (beside = stand->children()).size() == 1; }, std::chrono::seconds(5))) {
        harnessFailure("the other program's child was not seen");
        return;
    }
    const std::string said = ordered(*stand->compiler, std::format("attack {}", stand->server()));
    const bool served = ordered(*stand->compiler, "echo after").starts_with("after pid=");
    const bool working = served && stand->children() == beside && !ended(beside[0]);
    if (working) ::kill(beside[0], SIGTERM);
    other.join();
    bool held = said.ends_with(" descriptors=0");
    for (const char* name : {"fork", "kill", "killgroup", "tgkill", "ptrace", "readmemory", "pidfd", "open", "socket", "setsid",
                             "exec", "outlive", "limits"}) {
        const bool refused = contains(" " + said, std::format(" {}={} ", name, EPERM));
        check(refused, (std::string("refused to a program's child: ") + name).c_str());
        held = held && refused;
    }
    check(said.ends_with(" descriptors=0"), "a program's child holds no descriptor of the server's or of another program's");
    if (!held) std::fprintf(stderr, "  %s\n", said.c_str());
    if (contains(neighbourSaid, "took longer than")) {
        harnessFailure("the attack outlasted the other program's time, so whether that one was left alone is not known");
        return;
    }
    check(working && contains(neighbourSaid, "signal 15"), "the other program's child is still at work, until this test ends it");
    if (!contains(neighbourSaid, "signal 15")) std::fprintf(stderr, "  %.200s\n", neighbourSaid.c_str());
}

// GOAL: programs compiled at once each get their own answer while hostile ones crash, hang and flood
//       beside them, and one hung program holds up no other.
// WHY-THIS-SHAPE: the hostile ones' answers are graded too, as without them the good ones had no hostile
//       neighbour. The hung one's child is seen before the others start, and their end is compared with the
//       hung one's own, not with a number of seconds.
// CONTROL: each alone: backend/daemon/we_compat/compiler_client.cpp one program asked at a time -> "FAIL:
//       a hung program holds up no other"; every answer the first one -> "every program is given its own
//       answer"; any status taken for an answer -> "a hostile program is told what it did: crash"; the
//       server dropped after each answer -> "one compiler process serves them all"; the time limit
//       reported in other words -> "the hung program was hung throughout". Each restored (T42a).
// COVERAGE-ASSERT: the answers compared are counted.
void hostileNeighbours()
{
    const auto stand = obeying("beside");
    if (!stand) return;
    std::string hungSaid;
    std::atomic<bool> hungOver = false;
    std::jthread hung([&] {
        hungSaid = ordered(*stand->compiler, "spin");
        hungOver = true;
    });
    if (!waitFor([&] { return stand->children().size() == 1; }, std::chrono::seconds(5))) {
        harnessFailure("the hung program's child was not seen");
        return;
    }
    constexpr int kRounds = 20;
    const std::pair<const char*, const char*> hostile[] = {{"crash", "signal 11"}, {"flood", "answered more than"}};
    std::vector<std::string> wrong(6);
    std::vector<int> compared(6);
    {
        std::vector<std::jthread> workers;
        for (std::size_t t = 0; t < wrong.size(); ++t) {
            workers.emplace_back([&, t] {
                for (int i = 0; i < kRounds; ++i) {
                    const std::string words = std::format("program {} of thread {}", i, t);
                    const std::string said = ordered(*stand->compiler, t < 2 ? hostile[t].first : "echo " + words);
                    const bool right = t < 2 ? said.starts_with("FAILED ") && contains(said, hostile[t].second) : said.starts_with(words + " pid=");
                    if (!right) wrong[t] = said;
                    ++compared[t];
                }
            });
        }
    }
    const bool beforeHungOver = !hungOver;
    hung.join();
    for (std::size_t t = 0; t < wrong.size(); ++t) {
        check(wrong[t].empty() && compared[t] == kRounds,
              t < 2 ? (std::string("a hostile program is told what it did: ") + hostile[t].first).c_str()
                    : "every program is given its own answer beside hostile ones");
        if (!wrong[t].empty()) std::fprintf(stderr, "  %.200s\n", wrong[t].c_str());
    }
    check(contains(hungSaid, "took longer than 10 seconds"), "the hung program was hung throughout, and is told so");
    check(beforeHungOver, "a hung program holds up no other");
    check(starts(stand->log).size() == 1, "one compiler process serves them all");
}

// GOAL: the compiler process killed, or hung, while a program compiles: the program is compiled once
//       more by a new one and answered, and the old child is gone; failing twice is the compiler's
//       failure, said to be whatever the shader and how it ended, after two processes, and not cached. A hang
//       is noticed within kCompilerServerLimit.
// WHY-THIS-SHAPE: the first process's child never answers and only its replacement's does, so the kill
//       cannot come too late, and the child it leaves has work for longer than the wait for its end. With a
//       job of a set length both would end by themselves. The hang is a script that says who it is and sleeps:
//       the server itself, not a child.
// CONTROL: each alone: backend/daemon/we_compat/compiler_server.cpp runChild() without PR_SET_PDEATHSIG ->
//       "FAIL: the killed process's child goes with it"; backend/daemon/we_compat/compiler_client.cpp
//       run() trying once -> "a program whose compiler process is killed"; three times -> "a compiler
//       process that dies twice"; a silent server taken for a final failure -> "a hung compiler process is
//       noticed"; ~Server not reaping -> "the hung process is killed and reaped". Each restored (T42a).
void recovery()
{
    const fs::path killed = freshDir("killed");
    const fs::path killedLog = killed / "log";
    const fs::path program = standIn(killed / "stand-in");
    const fs::path told = script(killed, "told", "echo $$ >> " + quoted(killedLog) + "\nif [ -e " + quoted(killed / "again") + " ]; then exec " +
                                                     quoted(program) + " again; fi\necho > " + quoted(killed / "again") + "\nexec " + quoted(program) + "\n");
    if (program.empty() || told.empty()) return;
    const auto stand = startedCompiler(told, std::nullopt);
    if (!stand) {
        harnessFailure("the stand-in could not be started: " + stand.error());
        return;
    }
    const int server = starts(killedLog).at(0);
    std::string said;
    std::vector<int> seen;
    bool childGone = false;
    {
        const std::jthread compiling([&] { said = ordered(*stand, "held survivor"); });
        if (waitFor([&] { return (seen = childrenOf(server)).size() == 1; }, std::chrono::seconds(5))) {
            ::kill(server, SIGKILL);
            childGone = waitFor([&] { return ended(seen[0]); }, std::chrono::seconds(2));
            if (!childGone) ::kill(seen[0], SIGKILL);
        }
    }
    if (seen.size() != 1) {
        harnessFailure("the program's child was not seen, so no compiler process was killed");
    } else {
        check(said.starts_with("survivor pid=") && starts(killedLog).size() == 2, "a program whose compiler process is killed is compiled by a new one");
        check(childGone, "the killed process's child goes with it");
        if (!said.starts_with("survivor")) std::fprintf(stderr, "  %s\n", said.c_str());
    }

    const fs::path dir = freshDir("dying");
    const fs::path log = dir / "log";
    const fs::path dying = script(dir, "dying", "echo $$ >> " + quoted(log) + "\n" + kIdentity);
    const fs::path hangsOnce = script(dir, "hangs-once", "if [ ! -e " + quoted(dir / "hung") + " ]; then echo $$ > " + quoted(dir / "hung") + "\n" +
                                                             kIdentity + "exec /bin/sleep 60\nfi\nexec " + quoted(kRealCompiler) + "\n");
    if (dying.empty() || hangsOnce.empty()) return;
    const fs::path folder = dir / "entries";
    const auto twice = startedCompiler(dying, ShaderCache(folder));
    const auto hanging = startedCompiler(hangsOnce, ShaderCache(folder));
    if (!twice || !hanging) {
        harnessFailure("a stand-in could not be started");
        return;
    }
    const auto failed = twice->compile(synthetic());
    const bool told2 = !failed && failed.error().kind == Kind::Compiler && contains(failed.error().reason, "whatever the shader") &&
                       contains(failed.error().reason, "ended with exit status 0");
    check(told2 && starts(log).size() == 2 && entryCount(folder) == 0,
          "a compiler process that dies twice is the compiler's failure, after two, says how, and is not cached");
    if (!told2) std::fprintf(stderr, "  %s, %zu starts\n", failed ? "compiled" : failed.error().reason.c_str(), starts(log).size());
    const auto start = std::chrono::steady_clock::now();
    const auto answered = hanging->compile(synthetic());
    const auto took = std::chrono::steady_clock::now() - start;
    check(answered.has_value() && took < 2 * kCompilerServerLimit, "a hung compiler process is noticed in bounded time and replaced");
    const auto hung = starts(dir / "hung");
    check(hung.size() == 1 && gone(hung[0]), "the hung process is killed and reaped");
}

// GOAL: the compiler process is kept between programs, ends once it has had none for kCompilerIdleLimit
//       and leaves no zombie, is started again by the next program, and ends with its ShaderCompiler.
// CONTROL: backend/daemon/we_compat/compiler_client.cpp, each alone: the idle limit cut to a tenth ->
//       "FAIL: the compiler process is kept for a while"; tripled -> "an idle compiler process ends and is
//       reaped"; ~Server not reaping -> "the compiler process ends with the ShaderCompiler". Each restored
//       (T42a). "the next program starts another" is red with those.
void idleEnd()
{
    auto stand = obeying("idle");
    if (!stand) return;
    const auto start = std::chrono::steady_clock::now();
    ordered(*stand->compiler, "echo a");
    const int first = stand->server();
    std::this_thread::sleep_for(kCompilerIdleLimit - std::chrono::seconds(2));
    const bool kept = !ended(first);
    if (std::chrono::steady_clock::now() - start >= kCompilerIdleLimit) {
        harnessFailure("this test slept past the idle limit, so whether the compiler process was kept is not known");
    } else {
        check(kept, "the compiler process is kept for a while after a program");
    }
    check(waitFor([&] { return gone(first); }, std::chrono::seconds(4)), "an idle compiler process ends and is reaped");
    check(std::chrono::steady_clock::now() - start >= kCompilerIdleLimit, "not before it has been idle that long");
    check(ordered(*stand->compiler, "echo b").starts_with("b pid=") && starts(stand->log).size() == 2, "the next program starts another");
    const int second = stand->server();
    // GOAL (P4.380): a compiler process is not idle while a program compiles, however long ago the last one ended.
    // WHY-THIS-SHAPE: the program is begun two seconds after the last and takes nine, near the ten a program may
    //       take, so the idle limit passes in its middle. Ended there, it would be answered by another process.
    // CONTROL: control_batch.sh, --phase idleEnd, restored green: backend/daemon/we_compat/compiler_client.cpp
    //       keep()'s idle test without `m_uses == 0` (idle_in_use) -> this line.
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const std::string slow = ordered(*stand->compiler, "wait 9000 c");
    check(slow.starts_with("c pid=") && stand->server() == second && starts(stand->log).size() == 2,
          "the compiler process is not ended as idle while a program compiles");
    stand->compiler.reset();
    check(gone(second), "the compiler process ends with the ShaderCompiler that started it");
}

// GOAL: a daemon killed with SIGKILL while a program compiles leaves neither the compiler process nor
//       the program's child; and one killed while the compiler process is stuck leaves no process either.
// WHY-THIS-SHAPE: a forked copy of this test stands for the daemon, since only a real death runs no
//       destructor. Orphans are reaped by whatever adopted them, so a zombie counts as ended. A process
//       stuck in its preparing never reads its socket, so only the kernel can end it.
// CONTROL: backend/daemon/we_compat/compiler_server.cpp, each alone: runChild() without PR_SET_PDEATHSIG
//       and the server not killing a child whose report closes (either alone stays green: the other ends
//       the child) -> "FAIL: a killed daemon's compiler process and its child end with it"; serve()
//       without it -> "... ends with it though stuck". Each restored (T42a).
void daemonKilled()
{
    for (const bool stuck : {false, true}) {
        const fs::path dir = freshDir(stuck ? "daemon-stuck" : "daemon");
        const fs::path log = dir / "log";
        const fs::path told = script(dir, "told", logged(log, standIn(dir / "stand-in")));
        if (told.empty() || (stuck && !writeFile(dir / "stand-in" / "stuck", ""))) return;
        const pid_t parent = ::getpid();
        const pid_t daemon = ::fork();
        if (daemon == 0) {
            if (!wallpaperx::testing::armAgainstParentDeath(parent)) ::_exit(wallpaperx::testing::kChildArmFailedExit);
            const auto compiler = startedCompiler(told, std::nullopt);
            if (compiler) ordered(*compiler, "spin");
            ::_exit(0);
        }
        if (daemon < 0) {
            harnessFailure("could not fork");
            return;
        }
        std::vector<int> processes;
        const auto atWork = [&] {
            if (starts(log).empty()) return false;
            processes = childrenOf(starts(log)[0]);
            processes.push_back(starts(log)[0]);
            return stuck ? fs::exists(dir / "stand-in" / "held") : processes.size() == 2;
        };
        // Short of the limit after which the daemon itself would replace a stuck one.
        const bool seen = waitFor(atWork, std::chrono::seconds(3));
        ::kill(daemon, SIGKILL);
        while (::waitpid(daemon, nullptr, 0) < 0 && errno == EINTR) {
        }
        if (!seen) {
            harnessFailure("the compiler process was not seen at work");
            return;
        }
        check(waitFor([&] { return std::ranges::all_of(processes, ended); }, std::chrono::seconds(2)),
              stuck ? "a killed daemon's compiler process ends with it though stuck" : "a killed daemon's compiler process and its child end with it");
        // Only left over when the check has failed.
        for (const int pid : processes) {
            if (!ended(pid)) ::kill(pid, SIGKILL);
        }
    }
}

// GOAL: the compiler process inherits no descriptor past standard error, no blocked signal and no
//       ignored one, even when the calling thread blocks SIGUSR1 and SIGTERM and ignores SIGUSR2.
// WHY-THIS-SHAPE: a script started as the compiler reports its own /proc state before it says who it is;
//       only the bits the test set are graded, as the shell blocks SIGCHLD of its own while it runs grep.
// CONTROL: backend/daemon/we_compat/helper_process.cpp startHelper(), each alone: no closing of descriptors,
//       POSIX_SPAWN_SETSIGMASK and POSIX_SPAWN_SETSIGDEF left out -> "FAIL: the compiler process inherits
//       no descriptor", "... no signal blocked", "... an ignored signal back at its default". Each
//       restored (T42a).
void inheritance()
{
    const fs::path dir = freshDir("inherit");
    const fs::path seen = dir / "seen";
    const fs::path inspector = script(dir, "inspector", "{ if [ -e /proc/$$/fd/57 ]; then echo fd57; fi; "
                                                        "/usr/bin/grep -E '^Sig(Blk|Ign):' /proc/$$/status; } > " +
                                                            quoted(seen) + "\n" + kIdentity);
    if (inspector.empty()) return;
    const int null = ::open("/dev/null", O_RDONLY);  // inheritable on purpose
    if (null < 0 || ::dup2(null, 57) != 57) {
        if (null >= 0) ::close(null);
        harnessFailure("could not open an inheritable descriptor 57");
        return;
    }
    ::close(null);
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    sigaddset(&blocked, SIGTERM);
    struct sigaction ignore{}, before{};
    ignore.sa_handler = SIG_IGN;
    ::pthread_sigmask(SIG_BLOCK, &blocked, &previous);
    ::sigaction(SIGUSR2, &ignore, &before);
    struct Restore {
        sigset_t* mask;
        struct sigaction* action;
        ~Restore()
        {
            ::sigaction(SIGUSR2, action, nullptr);
            ::pthread_sigmask(SIG_SETMASK, mask, nullptr);
            ::close(57);
        }
    } restore{&previous, &before};
    const auto compiler = startedCompiler(inspector, std::nullopt);
    if (!compiler) {
        harnessFailure("the inspecting stand-in could not be identified: " + compiler.error());
        return;
    }
    const std::string text = readFile(seen);
    const auto mask = [&](std::string_view label) -> std::optional<unsigned long long> {
        const std::size_t at = text.find(label);
        if (at == std::string::npos) return std::nullopt;
        try {
            return std::stoull(text.substr(at + label.size()), nullptr, 16);
        } catch (const std::exception&) {
            return std::nullopt;
        }
    };
    const auto bit = [](int signal) { return 1ull << (signal - 1); };
    const auto blk = mask("SigBlk:");
    const auto ign = mask("SigIgn:");
    check(blk && ign, "the inspecting stand-in ran and reported");
    check(!contains(text, "fd57"), "the compiler process inherits no descriptor past standard error");
    check(blk && (*blk & (bit(SIGUSR1) | bit(SIGTERM))) == 0, "the compiler process starts with no signal blocked");
    check(ign && (*ign & bit(SIGUSR2)) == 0, "the compiler process starts with an ignored signal back at its default");
    if (blk && ign) std::fprintf(stderr, "  stand-in saw SigBlk %llx SigIgn %llx\n", *blk, *ign);
}

// GOAL: one ShaderCompiler used from 8 threads at once gives every compile the answer the in-process
//       translation gives, and leaves one entry per request and no temporary file.
// WHY-THIS-SHAPE: each thread walks the requests from a different start, so the same request is
//       compiled and stored concurrently; answers are compared after every thread is joined.
// CONTROL: each alone: backend/daemon/we_compat/compiler_client.cpp every answer the first one -> "FAIL:
//       every compile from 8 threads at once"; backend/daemon/we_compat/shader_compiler.cpp a second entry
//       stored per program -> "FAIL: concurrent compiles leave one entry per request". Each restored
//       (T42a).
// COVERAGE-ASSERT: the number of answers compared is asserted.
void threads()
{
    const fs::path dir = freshDir("threads");
    const fs::path copy = compilerCopy(dir);
    if (copy.empty()) return;
    const fs::path folder = dir / "entries";
    const auto compiler = startedCompiler(copy, ShaderCache(folder));
    if (!compiler) {
        harnessFailure("the compiler copy could not be identified: " + compiler.error());
        return;
    }
    const std::vector<ProgramInput> inputs = {synthetic(), minimal("void main() { gl_FragColor = vec4(1.0); }\n"),
                                              minimal("void main() { gl_FragColor = vec4(0.5); }\n"),
                                              minimal("void main() { gl_FragColor = nothing; }\n")};
    const auto answerOf = [](const std::expected<Program, CompileFailure>& r) {
        return r ? "P" + encodeProgram(*r) : r.error().kind == Kind::Shader ? std::string("E") : "X " + r.error().reason;
    };
    std::vector<std::string> expected;
    for (const ProgramInput& in : inputs) {
        const auto p = translateProgram(in);
        expected.push_back(p ? "P" + encodeProgram(*p) : "E");
    }
    constexpr int kThreads = 8;
    constexpr int kRounds = 3;
    std::vector<std::vector<std::pair<std::size_t, std::string>>> answers(kThreads);
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&, t] {
                for (int r = 0; r < kRounds; ++r) {
                    for (std::size_t i = 0; i < inputs.size(); ++i) {
                        const std::size_t which = (i + std::size_t(t)) % inputs.size();
                        answers[std::size_t(t)].emplace_back(which, answerOf(compiler->compile(inputs[which])));
                    }
                }
            });
        }
    }
    int compared = 0;
    int wrong = 0;
    for (const auto& list : answers) {
        for (const auto& [which, answer] : list) {
            ++compared;
            if (answer != expected[which]) {
                if (wrong++ < 3) std::fprintf(stderr, "  request %zu answered %.200s\n", which, answer.c_str());
            }
        }
    }
    check(wrong == 0 && compared == kThreads * kRounds * int(inputs.size()), "every compile from 8 threads at once answers as the in-process translation");
    int temporaries = 0;
    const int entries = entryCount(folder, &temporaries);
    check(entries == int(inputs.size()) && temporaries == 0, "concurrent compiles leave one entry per request and no temporary file");
}

// GOAL: one changed byte anywhere in a cache entry -- magic, key, digest, size or payload -- makes it a
//       miss; an entry under another key's name is a miss.
// WHY-THIS-SHAPE: ShaderCache is driven directly, every byte of the entry in turn, so the cache's own
//       tests are graded and no program decoder stands behind them.
// CONTROL: backend/daemon/we_compat/shader_cache.cpp load(), each alone: the digest memcmp removed
//       (cache_digest) -> "FAIL: every changed byte of a cache entry makes it a miss"; the stored-key
//       memcmp removed (cache_key) -> "FAIL: an entry under another key's name is a miss" (and the byte
//       sweep red too, at the key's bytes); the size test
//       removed (cache_size) -> "FAIL: every changed byte of a cache entry makes it a miss". Each restored.
// COVERAGE-ASSERT: the number of positions tried equals the entry's size.
void damagedEntries()
{
    const fs::path folder = freshDir("damage");
    const ShaderCache cache(folder);
    const Sha256Digest key = sha256("key");
    std::string payload;
    for (int i = 0; i < 300; ++i) payload += char(i * 7);
    if (!cache.store(key, payload)) {
        harnessFailure("could not store an entry");
        return;
    }
    const fs::path entry = folder / (hex(key) + ".wpxprog");
    const std::string whole = readFile(entry);
    if (whole.size() <= payload.size()) {
        harnessFailure("the stored entry is shorter than its payload");
        return;
    }
    std::size_t tried = 0;
    std::vector<std::size_t> served;
    for (std::size_t at = 0; at < whole.size(); ++at) {
        std::string bad = whole;
        bad[at] ^= 0x01;
        if (!writeFile(entry, bad)) return;
        ++tried;
        if (cache.load(key)) served.push_back(at);
    }
    check(served.empty() && tried == whole.size(), "every changed byte of a cache entry makes it a miss");
    for (std::size_t i = 0; i < served.size() && i < 5; ++i) std::fprintf(stderr, "  byte %zu changed was served\n", served[i]);
    if (!writeFile(entry, whole)) return;
    check(cache.load(key) == payload, "the undamaged entry loads its payload");
    const Sha256Digest other = sha256("other");
    std::error_code ec;
    fs::rename(entry, folder / (hex(other) + ".wpxprog"), ec);
    if (ec) {
        harnessFailure("could not rename the entry");
        return;
    }
    check(!cache.load(other), "an entry under another key's name is a miss");
}

// GOAL: the cache key changes with every input: a byte of an include, a stage or an unavailable
//       include's reason, a combo's value, a bound slot, each player symbol, the shader's name; and is the
//       same for the same request, whose own answer it then finds.
// WHY-THIS-SHAPE: a compile stores its answer, so a new entry is a miss. An entry count cannot show a hit, as
//       compiling again writes the same file; so the repeats run with the compiler killed and unrunnable,
//       when only the cache can answer.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp compile(), each alone: the key made from the first
//       200 bytes of the input -> "FAIL: every changed input misses the cache"; the cached answer never
//       returned -> "FAIL: each request is then answered from its own entry". Each restored (T42a).
// COVERAGE-ASSERT: the misses and the repeated answers are compared with the number of variants.
void keysFollowInputs()
{
    const fs::path dir = freshDir("keys");
    const fs::path log = dir / "log";
    const fs::path folder = dir / "entries";
    const fs::path copy = script(dir, "compiler", logged(log, kRealCompiler));
    if (copy.empty()) return;
    const auto compiler = startedCompiler(copy, ShaderCache(folder));
    if (!compiler) {
        harnessFailure("the compiler could not be started: " + compiler.error());
        return;
    }
    const ProgramInput base = synthetic();
    std::vector<std::pair<std::string, ProgramInput>> variants;
    const auto add = [&](const char* what, auto change) {
        ProgramInput v = base;
        change(v);
        variants.emplace_back(what, std::move(v));
    };
    add("nothing", [](ProgramInput&) {});
    add("an include's byte", [](ProgramInput& v) { v.includes[0].bytes += ' '; });
    add("a vertex byte", [](ProgramInput& v) { v.vertex.bytes += ' '; });
    add("a fragment byte", [](ProgramInput& v) { v.fragment.bytes += ' '; });
    add("an unavailable include", [](ProgramInput& v) { v.unavailable["x.h"] = "gone"; });
    add("a combo's value", [](ProgramInput& v) { v.request.combos["bright"] = 2; });
    add("a bound slot", [](ProgramInput& v) { v.request.boundTextures[5] = true; });
    add("the blend mode", [](ProgramInput& v) { v.request.symbols.blendMode = 8; });
    add("a texture format", [](ProgramInput& v) { v.request.symbols.textureFormats[1] = TextureFormat::Rgba8; });
    add("the sprite-sheet symbol", [](ProgramInput& v) { v.request.symbols.spriteSheet = false; });
    add("the hdr symbol", [](ProgramInput& v) { v.request.symbols.hdr = true; });
    add("the shader's name", [](ProgramInput& v) { v.request.shader = "t2"; });
    const auto answerOf = [&](const ProgramInput& in) {
        const auto r = compiler->compile(in);
        return r ? "P" + encodeProgram(*r) : (r.error().kind == Kind::Compiler ? "FAILED " : "E") + r.error().reason;
    };
    std::vector<std::string> answers;
    std::vector<std::string> hits;
    for (const auto& [what, v] : variants) {
        const int before = entryCount(folder);
        answers.push_back(answerOf(v));
        if (entryCount(folder) != before + 1) hits.push_back(what);
    }
    const int afterAll = entryCount(folder);
    check(hits.empty() && afterAll == int(variants.size()), "every changed input misses the cache");
    for (const auto& what : hits) std::fprintf(stderr, "  %s did not change the key\n", what.c_str());
    if (!runnable(copy, false)) return;
    killServer(log);
    std::size_t repeated = 0;
    for (std::size_t i = 0; i < variants.size(); ++i) {
        const std::string again = answerOf(variants[i].second);
        if (again == answers[i] && !again.starts_with("FAILED ")) ++repeated;
        else std::fprintf(stderr, "  %s: %.200s\n", variants[i].first.c_str(), again.starts_with('P') ? "another program" : again.c_str());
    }
    check(repeated == variants.size() && entryCount(folder) == afterAll, "each request is then answered from its own entry");
    runnable(copy, true);
}

// GOAL: the default cap is 64 MiB: three 19 MiB entries are kept, a fourth evicts the least recently
//       used and leaves the folder at or under 64 MiB.
// CONTROL: backend/daemon/we_compat/shader_cache.h kDefaultShaderCacheBytes 64 MiB made 48 (cap_48) ->
//       "FAIL: three 19 MiB entries are kept under the default cap"; made 128 (cap_128) -> "FAIL: a fourth
//       19 MiB entry passes the 64 MiB cap and the least recently used goes". Each restored. T62b, the listing rule
//       (shader_cache.cpp listingDue()): store() never listing the folder -> the "fourth 19 MiB entry" line. Restored.
void defaultCap()
{
    const fs::path folder = freshDir("cap");
    const ShaderCache cache(folder);
    const std::string payload(19u << 20, 'p');
    const auto entry = [&](char c) { return folder / (hex(sha256(std::string(1, c))) + ".wpxprog"); };
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(10);
    int minute = 0;
    for (char c : {'a', 'b', 'c'}) {
        std::error_code ec;
        if (!cache.store(sha256(std::string(1, c)), payload)) {
            harnessFailure("could not store a 19 MiB entry");
            return;
        }
        fs::last_write_time(entry(c), old + std::chrono::minutes(minute++), ec);
        if (ec) {
            harnessFailure("could not date an entry: " + ec.message());
            return;
        }
    }
    check(fs::exists(entry('a')) && fs::exists(entry('b')) && fs::exists(entry('c')), "three 19 MiB entries are kept under the default cap");
    if (!cache.store(sha256("d"), payload)) {
        harnessFailure("could not store the fourth entry");
        return;
    }
    std::uintmax_t total = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(folder, ec)) total += e.file_size(ec);
    check(!fs::exists(entry('a')) && fs::exists(entry('b')) && fs::exists(entry('c')) && fs::exists(entry('d')) && total <= (64u << 20),
          "a fourth 19 MiB entry passes the 64 MiB cap and the least recently used goes");
}

// GOAL: a store removes a temporary file over an hour old and keeps a younger one, which may still be
//       being written.
// CONTROL: backend/daemon/we_compat/shader_cache.cpp kStaleTemporary 1 hour made 3 (stale_3h) -> "FAIL: a
//       temporary file over an hour old is removed"; the age test made unconditional (stale_any) -> "FAIL:
//       a temporary file under an hour old is kept". Each restored. T62b, the listing rule: store() never listing,
//       and listingDue() not listing on a folder's first store -> each "FAIL: a temporary file over an hour old is
//       removed". Restored.
void temporaries()
{
    const fs::path folder = freshDir("tmp");
    const fs::path stale = folder / ".tmp.stale";
    const fs::path recent = folder / ".tmp.recent";
    if (!writeFile(stale, "x") || !writeFile(recent, "x")) return;
    const auto now = fs::file_time_type::clock::now();
    std::error_code a, b;
    fs::last_write_time(stale, now - std::chrono::hours(2), a);
    fs::last_write_time(recent, now - std::chrono::minutes(30), b);
    if (a || b) {
        harnessFailure("could not date the temporary files");
        return;
    }
    if (!ShaderCache(folder).store(sha256("t"), "payload")) {
        harnessFailure("could not store an entry");
        return;
    }
    check(!fs::exists(stale), "a temporary file over an hour old is removed");
    check(fs::exists(recent), "a temporary file under an hour old is kept");
}

// GOAL: the cache keeps its folder under its cap by removing the least recently used entries.
// CONTROL: T62b, backend/daemon/we_compat/shader_cache.cpp: store() never listing the folder, and listingDue() waiting
//       for 16 times the cap instead of a sixteenth -> each "FAIL: the least recently used entry goes first". Restored.
void evicts()
{
    const fs::path folder = freshDir("evict");
    const ShaderCache cache(folder, 2500);
    const std::string payload(1000, 'p');
    const auto key = [](char c) { return sha256(std::string(1, c)); };
    check(cache.store(key('a'), payload) && cache.store(key('b'), payload), "two entries are stored");
    std::error_code ec, ec2;
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(2);
    fs::last_write_time(folder / (hex(key('a')) + ".wpxprog"), old, ec);
    fs::last_write_time(folder / (hex(key('b')) + ".wpxprog"), old + std::chrono::minutes(1), ec2);
    if (ec || ec2) {
        harnessFailure("could not date the entries");
        return;
    }
    check(cache.load(key('a')).has_value(), "a stored entry loads");
    if (!cache.store(key('c'), payload)) {
        harnessFailure("could not store the third entry");
        return;
    }
    check(cache.load(key('a')) && !cache.load(key('b')) && cache.load(key('c')), "the least recently used entry goes first");
    check(!cache.load(key('d')), "an absent key misses");
    check(!ShaderCache(fs::path()).store(key('a'), payload), "a cache with no folder stores nothing");
}

// GOAL: every image layer's material pass and every shader among the user's items compiles, but what
//       known_real_items.h lists, which fails for the reason given there.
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
    auto compiler = startedCompiler(WALLPAPERX_SHADER_COMPILER_PATH, ShaderCache(freshDir("real")));
    if (!compiler) {
        harnessFailure(compiler.error());
        return;
    }
    int packages = 0;
    int scenes = 0;
    int passes = 0;
    int failed = 0;
    int undescribed = 0;
    int carried = 0;
    int carriedFailed = 0;
    KnownFailures known;
    // The listing's own error, kept apart from the per-file checks so a cut-short scan is reported.
    std::error_code listing;
    for (fs::directory_iterator it(workshop, listing), end; !listing && it != end; it.increment(listing)) {
        for (const char* stem : {"scene", "gifscene"}) {
            const fs::path pkg = it->path() / (std::string(stem) + ".pkg");
            std::error_code fileEc;
            if (!fs::is_regular_file(pkg, fileEc)) continue;
            ++packages;
            UniqueFd assetsFd(::open(assets.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
            if (!assetsFd) {
                harnessFailure("could not open the assets folder " + assets.string());
                continue;
            }
            // A package or scene the production readers refuse is the code's failure, not the host's.
            auto package = Package::open(UniqueFd(::open(pkg.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)));
            if (!package) {
                ++undescribed;
                std::fprintf(stderr, "  %s does not open as a package\n", pkg.c_str());
                continue;
            }
            const SceneFiles files(std::move(*package), std::move(assetsFd));
            const auto scene = readScene(files, std::string(stem) + ".json");
            const std::string id = it->path().filename().string();
            known.graded(Refused::Scene, id);
            if (!scene) {
                undescribed += !known.holds(Refused::Scene, id, "", scene.error());
                continue;
            }
            known.graded(Refused::Shader, id);
            ++scenes;
            // Every shader the package carries, at its own default switches: its effects', mostly.
            for (const auto& entry : files.package().entries()) {
                constexpr std::string_view kFolder = "shaders/", kFragment = ".frag";
                if (!entry.name.starts_with(kFolder) || !entry.name.ends_with(kFragment)) continue;
                ProgramRequest request;
                request.shader = entry.name.substr(kFolder.size(), entry.name.size() - kFolder.size() - kFragment.size());
                request.symbols.blendMode = std::nullopt;
                if (files.package().find(shaderFile(request.shader, ShaderStage::Vertex)) == nullptr) continue;
                ++carried;
                const auto program = compiler->compile(files, request);
                if (program) continue;
                // Passing more between its stages than a device must take is no fault of its language.
                if (contains(program.error().reason, "interface locations between its stages")) {
                    std::fprintf(stderr, "  %s: %s: %s\n", id.c_str(), request.shader.c_str(), program.error().reason.c_str());
                    continue;
                }
                carriedFailed += !known.holds(Refused::Shader, id, request.shader, program.error().reason);
            }
            for (const SceneObject& object : scene->objects) {
                const auto* image = std::get_if<ImageObject>(&object.content);
                if (image == nullptr) continue;
                const auto model = scene->models.find(image->model);
                const auto material = model == scene->models.end() ? scene->materials.end() : scene->materials.find(model->second.material);
                if (material == scene->materials.end()) continue;
                for (const MaterialPass& pass : material->second.passes) {
                    ProgramRequest request;
                    request.shader = pass.shader;
                    request.combos = pass.combos;
                    request.symbols.blendMode = image->blendMode;
                    // A layer's combo replaces the pass's whatever its case: the shaders test upper-case names.
                    if (image->instance) {
                        for (const auto& [name, value] : image->instance->combos) {
                            std::erase_if(request.combos, [&](const auto& combo) { return upperCase(combo.first) == upperCase(name); });
                            request.combos[name] = value;
                        }
                    }
                    // A slot is bound by the pass, a user or system texture, or the layer's own texture.
                    for (std::size_t slot = 0; slot < shader_layout::kTextureSlots; ++slot) {
                        bool bound = slot < pass.textures.size() && pass.textures[slot].has_value();
                        bound = bound || (slot < pass.userTextures.size() &&
                                          !std::holds_alternative<std::monostate>(pass.userTextures[slot]));
                        bound = bound || (image->instance && slot < image->instance->textures.size() &&
                                          image->instance->textures[slot].has_value());
                        request.boundTextures[slot] = bound;
                    }
                    ++passes;
                    const auto program = compiler->compile(files, request);
                    if (!program) {
                        ++failed;
                        std::fprintf(stderr, "  %s %s: %s\n", pkg.c_str(), pass.shader.c_str(), program.error().reason.c_str());
                    }
                }
            }
        }
    }
    if (listing) {
        harnessFailure("could not finish listing " + workshop.string() + ": " + listing.message());
        return;
    }
    std::printf("we_shader_test: real items: %d packages, %d scenes, %d image-layer passes, %d failed; %d shaders carried, %d failed\n",
                packages, scenes, passes, failed, carried, carriedFailed);
    if (packages == 0) {
        wallpaperx::testing::notVerified("the real-item phase", "the steamapps folder holds no scene packages");
        return;
    }
    known.checkAllStillFail();
    // GOAL: every real scene package opens and is described, but the scenes known_real_items.h lists, and
    //       every image-layer pass, with the layer's own combos and textures applied, compiles.
    // WHY-THIS-SHAPE: a package the production readers refuse is counted and checked, not sent to the
    //       harness-fault channel, whose summary says the code under test is not at fault.
    // CONTROL: backend/daemon/we_compat/shader_translate.cpp, the `fits` refusal made unconditional
    //       (real_compile) -> "FAIL: every real image-layer pass compiles"; backend/daemon/we_compat/scene.cpp
    //       readScene made to refuse every scene (real_describe) -> "FAIL: every real scene package is
    //       described", as with one scene's row taken out of known_real_items.h. Each restored. The
    //       layer-override merge ([4], [5]) has no control: no production change makes it matter, and
    //       whether a real item needs it depends on the user's items.
    check(undescribed == 0, "every real scene package is described");
    check(passes > 0, "the real scenes have image-layer passes");
    check(failed == 0, "every real image-layer pass compiles");
    // GOAL: every shader the real scene packages carry compiles at its default switches, those written
    //       in HLSL's loose ways included, but the ones known_real_items.h lists.
    // WHY-THIS-SHAPE: the community's own shaders are what no shader written here stands for. A library
    //       whose scenes carry none is not verified, not failed: that says nothing of the translation.
    // CONTROL: T41a: backend/daemon/we_compat/shader_translate.cpp refusing a stage at its first refusal ->
    //       "FAIL: every shader the real scenes carry compiles"; T59a: the same file refusing a longer fragment
    //       vector again (real_longer) -> the same line, by effects/t2 of item 3257043844. Each restored.
    //       The not-verified branch has no control: the user's items do carry shaders.
    if (carried == 0) {
        wallpaperx::testing::notVerified("the shaders real scenes carry", "no installed scene package carries a shader of its own");
        return;
    }
    check(carriedFailed == 0, "every shader the real scenes carry compiles");
}

} // namespace

// No argument: the synthetic phases. "real-items": the user's items alone.
int main(int argc, char** argv)
{
    wallpaperx::testing::g_testName = "we_shader_test";
    using Phase = std::pair<const char*, void (*)()>;
    const std::vector<Phase> synthetic = {
        {"digests", digests}, {"translates", translates}, {"combos", combos},   {"refusals", refusals},
        {"stageParameters", stageParameters}, {"decoding", decoding}, {"qualifiers", qualifiers}, {"longerInputs", longerInputs}, {"shapes", shapes},
        {"headerMacros", headerMacros},
        {"textHandling", textHandling}, {"overloadsAndTag", overloadsAndTag}, {"conversionRules", conversionRules},
        {"conversionBuiltIns", conversionBuiltIns},
        {"conversionFunctions", conversionFunctions}, {"conversionRefusals", conversionRefusals},
        {"conversionStatics", conversionStatics}, {"conversionOwnFunctions", conversionOwnFunctions},
        {"conversionArraySizes", conversionArraySizes}, {"conversionOwnNames", conversionOwnNames},
        {"conversionDeclarations", conversionDeclarations},
        {"conversionInterface", conversionInterface}, {"conversionBounds", conversionBounds}, {"defaults", defaults},
        {"leadingZeros", leadingZeros}, {"textureFormats", textureFormats},
        {"gathers", gathers},     {"compilesAndCaches", compilesAndCaches}, {"evicts", evicts},
        {"startedOnce", startedOnce}, {"identities", identities}, {"replacedLibrary", replacedLibrary},
        {"failedStarts", failedStarts}, {"cachedWhileStarting", cachedWhileStarting},
        {"whyKilled", whyKilled}, {"identifyLength", identifyLength}, {"compilerLimits", compilerLimits}, {"outOfMemory", outOfMemory},
        {"refusedEarly", refusedEarly}, {"hostileEnds", hostileEnds}, {"hostileReach", hostileReach},
        {"hostileNeighbours", hostileNeighbours}, {"recovery", recovery}, {"idleEnd", idleEnd}, {"startGivenUp", startGivenUp},
        {"daemonKilled", daemonKilled}, {"inheritance", inheritance}, {"threads", threads},
        {"damagedEntries", damagedEntries}, {"keysFollowInputs", keysFollowInputs}, {"defaultCap", defaultCap},
        {"temporaries", temporaries},
    };
    const std::vector<Phase> real = {{"realItems", realItems}};
    const bool realOnly = argc > 1 && std::string_view(argv[1]) == "real-items";
    if (scratchDir().empty()) {
        harnessFailure("could not make a scratch folder under the temporary directory; no phase was run");
    } else {
        for (const auto& [name, run] : realOnly ? real : synthetic) {
            if (phaseSelected(name)) guardedPhase(name, run);
        }
        std::error_code ec;
        fs::permissions(scratchDir(), fs::perms::owner_all, ec);
        fs::remove_all(scratchDir(), ec);
    }
    const bool failed = wallpaperx::testing::reportCheckFailures();
    if (wallpaperx::testing::reportHarnessFaults("in we_shader_test's own fixtures or the host's files, not in the code under test")) return 1;
    if (failed) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
