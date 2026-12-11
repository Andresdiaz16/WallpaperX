// SPDX-License-Identifier: GPL-2.0-or-later

// Wallpaper Engine shader translation, the compiler process and the compiled-program cache
// (backend/daemon/we_compat/shader_*), on shaders written here; and, with "real-items", every image
// layer's material pass among the items under WALLPAPERX_TEST_STEAMAPPS.

#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/sha256.h"
#include "daemon/we_compat/shader_cache.h"
#include "daemon/we_compat/shader_compiler.h"
#include "daemon/we_compat/shader_translate.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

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
#include <vector>

#ifndef WALLPAPERX_SHADER_COMPILER_PATH
#error "WALLPAPERX_SHADER_COMPILER_PATH must name the built wallpaperx-shader-compiler"
#endif

namespace fs = std::filesystem;
using namespace wallpaperx::we;
using wallpaperx::UniqueFd;
using wallpaperx::testing::check;
using wallpaperx::testing::guardedPhase;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::phaseSelected;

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
//       (ref_block) -> "FAIL: a uniform block"; the four "different types" ones (ref_types) -> "FAIL: a
//       fragment input wider than the vertex output"; resolveInclude's cycle reply (ref_cycle) -> "FAIL: an
//       include cycle"; its depth reply (ref_depth) -> "FAIL: includes past the depth bound"; the "not a
//       name" refusal (ref_name) -> "FAIL: a combo whose name is not an identifier". Each restored. The
//       slot-16 and compile-error lines have no control of their own.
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
    ProgramInput wider = minimal("varying vec4 v_X;\nvoid main() { gl_FragColor = v_X; }\n");
    wider.vertex.bytes = "attribute vec3 a_Position;\nvarying vec2 v_X;\nvoid main() { v_X = vec2(0); gl_Position = vec4(a_Position, 1.0); }\n";
    refusedFor(translateProgram(wider), "different types", "a fragment input wider than the vertex output");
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
//       that name, so such a shader compiles; and a compiler request is tagged WPXSHIN2, one carrying
//       another tag being refused by its tag.
// WHY-THIS-SHAPE: each shader is one GLSL refuses if the helper is added beside it (a second
//       definition of one signature; a function sharing a variable's name), so "compiles" is exactly
//       "the helper was skipped". The tag is changed in an otherwise valid request, so a refusal for
//       any other reason does not pass.
// CONTROL: backend/daemon/we_compat/shader_translate.cpp, the kScalarOverloads skip made
//       `ownOverloads.contains(name)` only -> "FAIL: a shader defining max(float,vec3) itself compiles";
//       made `ownOverloads.contains(overload.signature)` only -> "FAIL: a shader with a file-scope
//       variable named pow compiles"; backend/daemon/we_compat/shader_program.cpp kInputMagic made
//       "WPXSHIN1" -> "FAIL: a compiler request is tagged WPXSHIN2" and "FAIL: a request tagged WPXSHIN1
//       is refused by its tag". Each through control_batch.sh, we_shader --phase overloadsAndTag (T36a),
//       restored green.
void overloadsAndTag()
{
    const auto own = translateProgram(minimal("vec3 max(float a, vec3 b) { return b; }\n"
                                              "void main() { gl_FragColor = vec4(max(0.5, vec3(1.0)), 1.0); }\n"));
    if (!own) std::fprintf(stderr, "  %s\n", own.error().c_str());
    check(own.has_value(), "a shader defining max(float,vec3) itself compiles");
    const auto variable = translateProgram(minimal("float pow = 0.5;\nvoid main() { gl_FragColor = vec4(pow); }\n"));
    if (!variable) std::fprintf(stderr, "  %s\n", variable.error().c_str());
    check(variable.has_value(), "a shader with a file-scope variable named pow compiles");
    const auto helper = translateProgram(minimal("void main() { gl_FragColor = vec4(pow(vec3(0.5), 2.0), 1.0); }\n"));
    check(helper.has_value(), "a shader calling pow(vec3,float) without defining it compiles through the helper");

    std::string bytes = encodeInput(minimal("void main() { gl_FragColor = vec4(1.0); }\n"));
    check(bytes.starts_with("WPXSHIN2"), "a compiler request is tagged WPXSHIN2");
    check(decodeInput(bytes).has_value(), "the tagged request decodes");
    bytes.replace(0, 8, "WPXSHIN1");
    const auto other = decodeInput(bytes);
    check(!other && other.error().find("magic") != std::string::npos, "a request tagged WPXSHIN1 is refused by its tag");
    if (other) std::fprintf(stderr, "  decoded\n");
    else if (other.error().find("magic") == std::string::npos) std::fprintf(stderr, "  %s\n", other.error().c_str());
}

// GOAL: the translator's text handling: on "uniform float a; uniform vec4 b; // {...}" the annotation
//       goes to b; a file-scope inverse(mat3(...)) initializer compiles with and without the shader's
//       own inverse for another type, and a shader's own mat3 inverse still lets it call the built-in
//       on a mat4; a compile error after a multi-line declaration names the line its author wrote.
// WHY-THIS-SHAPE: the error line is matched as "file:line:" so an off-by-the-moved-lines number fails;
//       the inverse cases compile, since what breaks is a missing forwarder or a forwarder clash.
// CONTROL: backend/daemon/we_compat/shader_translate.cpp: scanAnnotations taking the first ';' not the
//       last (two_decl) -> "FAIL: the annotation goes to the second declaration on a line"; the
//       definesFunction test dropped so a call counts as an own inverse (inverse_call) -> "FAIL: a
//       file-scope inverse(mat3) initializer compiles"; the forwarders left out (inverse_fwd) -> "FAIL:
//       an own mat3 inverse leaves the built-in mat4 one reachable"; a moved declaration keeping no line
//       breaks (lines) -> "FAIL: a compile error names its author's line". Each restored. Re-run T36a
//       after ownInverse became ownOverloads: definesFunction() test made `true` and the inverse
//       forwarders' `ownsAny("inverse")` made `false` each held, with the lines above.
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

// GOAL: every TextureFormat a player symbol names is defined as its .tex file number (spec_tex.md):
//       RGBA8 0, DXT5 4, DXT3 6, DXT1 7, RG88 8, R8 9.
// CONTROL: backend/daemon/we_compat/texture.cpp kRawFormats, Rg8's number 8 made 5 (format_number) ->
//       "FAIL: every texture format is defined as its file number". Restored.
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
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp gatherProgramInput(), each alone: the inner
//       includes not queued (gather_inner) -> "FAIL: the package's include wins, and an include's own
//       includes are gathered"; the unavailable entry not recorded (gather_unavailable) -> "FAIL: a missing
//       include is listed with why"; a missing stage given Kind::Shader (gather_stage) -> "FAIL: a shader
//       with no stage files is refused". Each restored. Package-over-assets order (scene_files.cpp) has no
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

// Answers --identify with 32 bytes, as the real compiler does.
const std::string kAnswersIdentity = "if [ \"$1\" = --identify ]; then printf '%032d' 0 >&0; exit 0; fi\n";

// Logs every start, --identify ones included, then is the real compiler.
std::string counting(const fs::path& log)
{
    return "echo \"run $*\" >> " + quoted(log) + "\nexec " + quoted(kRealCompiler) + " \"$@\"\n";
}

struct Starts {
    int identify = 0;
    int compile = 0;
};
Starts starts(const fs::path& log)
{
    Starts out;
    std::istringstream in(readFile(log));
    for (std::string line; std::getline(in, line);) {
        if (line == "run --identify") ++out.identify;
        if (line == "run ") ++out.compile;
    }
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
// WHY-THIS-SHAPE: the compiler is a copy that is made unrunnable after the first compile, so a
//       second success can only have come from the cache.
void compilesAndCaches()
{
    const fs::path dir = freshDir("cache");
    const fs::path copy = compilerCopy(dir);
    if (copy.empty()) return;
    const fs::path folder = dir / "entries";
    auto compiler = ShaderCompiler::create(copy, ShaderCache(folder));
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
    const auto cachedError = compiler->compile(minimal("void main() { gl_FragColor = nothing; }\n"));
    check(!cachedError && cachedError.error().kind == Kind::Shader && cachedError.error().reason == shaderError.error().reason,
          "a shader error is answered from the cache as well");
    runnable(copy, true);
}

// GOAL: the compiler's identity is measured once, by create(): no compile -- a hit, a miss, a program
//       or a shader error -- starts the compiler with --identify.
// WHY-THIS-SHAPE: a stand-in logs each start and then is the real compiler, so the count is of
//       processes started, not of anything the daemon says about itself.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp compile() keying on an identity it measures
//       itself with Mode::Identify (reidentify) -> "FAIL: the identity is measured once, at create(): no
//       compile, hit or miss, starts --identify". Restored.
void identityOnce()
{
    const fs::path dir = freshDir("once");
    const fs::path log = dir / "log";
    const fs::path counted = script(dir, "counted", counting(log));
    if (counted.empty()) return;
    const auto compiler = ShaderCompiler::create(counted, ShaderCache(dir / "entries"));
    if (!compiler) {
        harnessFailure("the counting stand-in could not be identified: " + compiler.error());
        return;
    }
    const ProgramInput good = synthetic();
    const ProgramInput bad = minimal("void main() { gl_FragColor = nothing; }\n");
    const auto missed = compiler->compile(good);
    const auto hit = compiler->compile(good);
    const auto badMissed = compiler->compile(bad);
    const auto badHit = compiler->compile(bad);
    check(missed && hit && !badMissed && badMissed.error().kind == Kind::Shader && !badHit && badHit.error().kind == Kind::Shader,
          "the counting stand-in answers as the real compiler");
    const Starts s = starts(log);
    check(s.identify == 1 && s.compile == 2, "the identity is measured once, at create(): no compile, hit or miss, starts --identify");
    if (s.identify != 1 || s.compile != 2) std::fprintf(stderr, "  %d --identify starts, %d compile starts\n", s.identify, s.compile);
}

// GOAL: a compiler whose executable changes after create() keeps serving the answers cached under the
//       identity it measured; a ShaderCompiler made after the change has a new identity, whose key
//       misses the old entries.
// WHY-THIS-SHAPE: the stand-in's identity is a file the test rewrites, so "changed" is certain; starts
//       are counted, since a success alone cannot tell a cache hit from a compile.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp compile() keying on an identity it measures
//       itself (reidentify_b) -> "FAIL: a compiler made before its executable changed keeps serving the answers
//       cached under its identity"; the key's hash.update(m_identity) removed (key_identity) -> "FAIL: a
//       compiler made after the change misses the old entries and stores its own". Each restored.
void replacedIdentity()
{
    const fs::path dir = freshDir("replaced");
    const fs::path log = dir / "log";
    const fs::path idFile = dir / "identity";
    if (!writeFile(idFile, std::string(32, 'a'))) return;
    const fs::path standIn = script(dir, "replaceable",
                                    "if [ \"$1\" = --identify ]; then cat " + quoted(idFile) + " >&0; exit 0; fi\n" + counting(log));
    if (standIn.empty()) return;
    const fs::path folder = dir / "entries";
    const auto before = ShaderCompiler::create(standIn, ShaderCache(folder));
    if (!before) {
        harnessFailure("the replaceable stand-in could not be identified: " + before.error());
        return;
    }
    const ProgramInput in = synthetic();
    const bool first = before->compile(in).has_value();
    if (!writeFile(idFile, std::string(32, 'b'))) return;
    const bool kept = before->compile(in).has_value();
    const int startsKept = starts(log).compile;
    const auto after = ShaderCompiler::create(standIn, ShaderCache(folder));
    if (!after) {
        harnessFailure("the replaced stand-in could not be identified: " + after.error());
        return;
    }
    const bool fresh = after->compile(in).has_value();
    const int startsFresh = starts(log).compile;
    check(first && kept && startsKept == 1, "a compiler made before its executable changed keeps serving the answers cached under its identity");
    check(fresh && startsFresh == 2 && entryCount(folder) == 2, "a compiler made after the change misses the old entries and stores its own");
    if (startsKept != 1 || startsFresh != 2) std::fprintf(stderr, "  compile starts: %d after the change, %d after the new compiler\n", startsKept, startsFresh);
}

// GOAL: the real compiler's identity covers its own executable: one byte appended to it gives a new
//       ShaderCompiler a key that misses the entry the old one stored.
// WHY-THIS-SHAPE: the entry count is the observation -- a second entry exists only if the key changed.
// CONTROL: backend/daemon/we_compat/shader_compiler_main.cpp identity() starting from no files instead
//       of /proc/self/exe (exe_identity) -> "FAIL: the real compiler's identity changes with its
//       executable". Restored.
void replacedExecutable()
{
    const fs::path dir = freshDir("rebuilt");
    const fs::path copy = compilerCopy(dir);
    if (copy.empty()) return;
    const fs::path folder = dir / "entries";
    const auto before = ShaderCompiler::create(copy, ShaderCache(folder));
    if (!before) {
        harnessFailure("the compiler copy could not be identified: " + before.error());
        return;
    }
    const ProgramInput in = synthetic();
    const bool first = before->compile(in).has_value();
    {
        std::ofstream out(copy, std::ios::binary | std::ios::app);
        out << '\0';
        out.close();
        if (!out) {
            harnessFailure("could not change the compiler copy");
            return;
        }
    }
    const auto after = ShaderCompiler::create(copy, ShaderCache(folder));
    if (!after) {
        harnessFailure("the changed compiler copy could not be identified: " + after.error());
        return;
    }
    const bool again = after->compile(in).has_value();
    check(first && again && entryCount(folder) == 2,
          "the real compiler's identity changes with its executable: a new compiler on the changed file misses the old entry");
}

// GOAL: create() takes an identify reply of exactly 32 bytes and refuses 0, 31 and 33.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp create()'s `!=` size test made `<`
//       (identify_len) -> "FAIL: a 33-byte identity reply is refused". Restored.
void identifyLength()
{
    const fs::path dir = freshDir("idlen");
    for (int n : {0, 31, 32, 33}) {
        const std::string answer = n == 0 ? ":" : std::format("printf '%0{}d' 0 >&0", n);
        const fs::path standIn = script(dir, std::format("id{}", n), "if [ \"$1\" = --identify ]; then " + answer + "; exit 0; fi\nexit 1\n");
        if (standIn.empty()) return;
        const auto made = ShaderCompiler::create(standIn, std::nullopt);
        if (n == 32) {
            check(made.has_value(), "a 32-byte identity reply is taken");
        } else {
            check(!made && contains(made.error(), "gives no identity"), std::format("a {}-byte identity reply is refused", n).c_str());
        }
    }
}

// GOAL: the compiler process holds itself to its limits before it reads a request: 384 MiB of address
//       space, 11 s of processor time, no file writing, 16 descriptors.
// WHY-THIS-SHAPE: the real compiler is started with a request socket the test never closes, so it
//       waits in its first read, and its limits are read from /proc while it waits. The crash and
//       out-of-memory checks rest on these limits; this checks they are applied rather than assuming it.
//       The wait is for the last limit set; a compiler that never sets it fails the check at 5 s.
// CONTROL: backend/daemon/we_compat/shader_compiler_main.cpp main()'s RLIMIT_AS limit removed (rlimit_as)
//       -> "FAIL: the compiler process limits its address space to 384 MiB". Restored.
void compilerLimits()
{
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
        harnessFailure("no socket pair");
        return;
    }
    const UniqueFd ours(pair[0]);
    UniqueFd theirs(pair[1]);
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        harnessFailure("no spawn actions");
        return;
    }
    posix_spawn_file_actions_adddup2(&actions, theirs.get(), STDIN_FILENO);
    char name[] = "wallpaperx-shader-compiler";
    char* argv[] = {name, nullptr};
    char* envp[] = {nullptr};
    pid_t pid = -1;
    const int spawned = posix_spawn(&pid, kRealCompiler.c_str(), &actions, nullptr, argv, envp);
    posix_spawn_file_actions_destroy(&actions);
    theirs.reset();
    if (spawned != 0) {
        harnessFailure("could not start the compiler: " + std::string(std::strerror(spawned)));
        return;
    }
    struct Reap {
        pid_t pid;
        ~Reap()
        {
            ::kill(pid, SIGKILL);
            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
        }
    } reap{pid};
    const fs::path limits = "/proc/" + std::to_string(pid) + "/limits";
    const auto limitOf = [&](std::string_view label) {
        std::istringstream in(readFile(limits));
        for (std::string line; std::getline(in, line);) {
            if (!line.starts_with(label)) continue;
            std::istringstream fields(line.substr(label.size()));
            std::string soft, hard;
            fields >> soft >> hard;
            return soft + " " + hard;
        }
        return std::string("absent");
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (limitOf("Max open files") != "16 16" && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const std::string as = std::to_string(kCompilerMemoryBytes);
    check(limitOf("Max open files") == "16 16", "the compiler process limits itself to 16 descriptors before reading");
    check(limitOf("Max address space") == as + " " + as, "the compiler process limits its address space to 384 MiB");
    check(limitOf("Max cpu time") == "11 11", "the compiler process limits its processor time to 11 seconds");
    check(limitOf("Max file size") == "0 0", "the compiler process may write no file");
    std::fprintf(stderr, "  limits seen: address space %s, cpu %s, file size %s, descriptors %s\n", limitOf("Max address space").c_str(),
                 limitOf("Max cpu time").c_str(), limitOf("Max file size").c_str(), limitOf("Max open files").c_str());
}

// GOAL: glslang running out of the compiler's 384 MiB is answered as the shader's refusal, naming the
//       limit, and is cached; the compiler's own allocation failing (exit status 6) is the compiler's
//       failure, also naming 384 MiB, and is not cached.
// WHY-THIS-SHAPE: a macro doubled 20 times expands to about a million terms, past what glslang can hold
//       in 384 MiB (P4-4D measured 18 and up); compilerLimits shows the limit is in force. Status 6 comes
//       from a stand-in, since no request can make our own code's allocation fail on purpose.
// CONTROL: backend/daemon/we_compat/shader_translate.cpp's internal-error sentence given `>> 10` for
//       `>> 20` (oom_words) -> "FAIL: glslang running out of the compiler's 384 MiB is the shader's
//       refusal, naming the limit"; backend/daemon/we_compat/shader_compiler.cpp's `cacheable` made
//       `result.has_value()` (cache_shader) -> "FAIL: glslang running out of memory is answered from the
//       cache"; run()'s status-6 branch answering "E" (status6_cached) -> "FAIL: the compiler's own
//       allocation failing is not cached". Each restored.
void outOfMemory()
{
    const fs::path dir = freshDir("oom");
    const fs::path copy = compilerCopy(dir);
    if (copy.empty()) return;
    std::string shader = "#define D0 x\n";
    for (int i = 1; i <= 20; ++i) shader += std::format("#define D{} (D{} + D{})\n", i, i - 1, i - 1);
    shader += "void main() { float x = 1.0; gl_FragColor = vec4(D20); }\n";
    const auto compiler = ShaderCompiler::create(copy, ShaderCache(dir / "entries"));
    if (!compiler) {
        harnessFailure("the compiler copy could not be identified: " + compiler.error());
        return;
    }
    const auto first = compiler->compile(minimal(shader));
    const bool named = !first && first.error().kind == Kind::Shader && contains(first.error().reason, "384 MiB");
    check(named, "glslang running out of the compiler's 384 MiB is the shader's refusal, naming the limit");
    if (!named) std::fprintf(stderr, "  %s\n", first ? "compiled" : first.error().reason.c_str());
    if (!runnable(copy, false)) return;
    const auto cached = compiler->compile(minimal(shader));
    check(!first && !cached && cached.error().kind == Kind::Shader && cached.error().reason == first.error().reason,
          "glslang running out of memory is answered from the cache");
    runnable(copy, true);

    const fs::path log = dir / "log";
    const fs::path exhausted = script(dir, "exhausted", kAnswersIdentity + "echo \"run $*\" >> " + quoted(log) + "\nexit 6\n");
    if (exhausted.empty()) return;
    const fs::path folder = dir / "own";
    const auto own = ShaderCompiler::create(exhausted, ShaderCache(folder));
    if (!own) {
        harnessFailure("the exhausted stand-in could not be identified: " + own.error());
        return;
    }
    const auto once = own->compile(synthetic());
    const auto twice = own->compile(synthetic());
    check(!once && once.error().kind == Kind::Compiler && contains(once.error().reason, "ran out of its 384 MiB"),
          "the compiler's own allocation failing (status 6) is the compiler's failure, naming 384 MiB");
    check(!twice && starts(log).compile == 2 && entryCount(folder) == 0, "the compiler's own allocation failing is not cached");
}

// GOAL: a request the compiler would refuse -- a shader name past kMaxPackageNameBytes, a request past
//       kMaxCompilerRequestBytes -- is a Source failure and starts no compiler process.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp compile()'s decodeInput pre-check removed
//       (precheck_decode) -> "FAIL: a request whose shader name the compiler would refuse is a Source
//       failure"; that and the size pre-check removed together (precheck_both) -> "FAIL: a request larger
//       than the compiler takes is a Source failure". Each restored. The size pre-check alone removed
//       stays green: decodeInput refuses the oversized request as well.
void refusedEarly()
{
    const fs::path dir = freshDir("early");
    const fs::path log = dir / "log";
    const fs::path counted = script(dir, "counted", counting(log));
    if (counted.empty()) return;
    const auto compiler = ShaderCompiler::create(counted, std::nullopt);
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
    check(starts(log).compile == 0, "a request the compiler would refuse starts no compiler process");
}

int pidIn(const fs::path& file)
{
    try {
        return std::stoi(readFile(file));
    } catch (const std::exception&) {
        return -1;
    }
}

bool gone(int pid) { return pid > 0 && !fs::exists("/proc/" + std::to_string(pid)); }

// GOAL: a compiler that crashes is reported as stopped on its signal, is reaped (no zombie) and is not
//       cached; one past the time limit is reported as such, killed and reaped.
// WHY-THIS-SHAPE: the crash and the hang are stand-ins, so they happen for certain, whatever glslang
//       does with a hostile shader. /proc/<pid> is checked after compile() returns: it exists for a
//       running process and for a zombie alike, so its absence means killed and reaped.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp: run()'s WIFSIGNALED branch removed
//       (crash_signal) -> "FAIL: a compiler that crashes is reported as stopped on its signal"; run()'s
//       waitpid replaced by a made-up status (signal 11 for an empty reply) and ~Child() emptied
//       (crash_reap2) -> "FAIL: a
//       crashed compiler process is reaped, not left a zombie"; ~Child() emptied (child_kill) -> "FAIL: a
//       compiler past its time limit is killed and reaped". Each restored.
void leftovers()
{
    const fs::path dir = freshDir("left");
    const fs::path log = dir / "log";
    const fs::path pidFile = dir / "pid";
    const fs::path crasher = script(dir, "crasher", kAnswersIdentity + "echo \"run $*\" >> " + quoted(log) + "\necho $$ > " +
                                                        quoted(pidFile) + "\nkill -SEGV $$\n");
    const fs::path sleeper = script(dir, "sleeper", kAnswersIdentity + "echo $$ > " + quoted(pidFile) + "\nexec /bin/sleep 60\n");
    if (crasher.empty() || sleeper.empty()) return;
    const fs::path folder = dir / "entries";
    const auto crashing = ShaderCompiler::create(crasher, ShaderCache(folder));
    const auto hanging = ShaderCompiler::create(sleeper, ShaderCache(folder));
    if (!crashing || !hanging) {
        harnessFailure("a stand-in could not be identified");
        return;
    }
    const auto crashed = crashing->compile(synthetic());
    const int crashedPid = pidIn(pidFile);
    check(!crashed && crashed.error().kind == Kind::Compiler && contains(crashed.error().reason, "signal 11"),
          "a compiler that crashes is reported as stopped on its signal");
    check(gone(crashedPid), "a crashed compiler process is reaped, not left a zombie");
    const auto again = crashing->compile(synthetic());
    check(!again && again.error().kind == Kind::Compiler && starts(log).compile == 2 && entryCount(folder) == 0, "a crash is not cached");

    std::error_code ec;
    fs::remove(pidFile, ec);
    const auto hung = hanging->compile(synthetic());
    const int hungPid = pidIn(pidFile);
    check(!hung && hung.error().kind == Kind::Compiler && contains(hung.error().reason, "took longer than 10 seconds"),
          "a compiler past its time limit is reported as timed out");
    check(gone(hungPid), "a compiler past its time limit is killed and reaped");
    if (!gone(hungPid) && hungPid > 0) ::kill(hungPid, SIGKILL);
}

// GOAL: the compiler process inherits no descriptor past standard error, no blocked signal and no
//       ignored one, even when the calling thread blocks SIGUSR1 and SIGTERM and ignores SIGUSR2.
// WHY-THIS-SHAPE: the stand-in reports its own /proc state; only the bits the test set are graded, as
//       the shell blocks SIGCHLD of its own while it runs grep.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp run(): the addclosefrom_np action removed
//       (closefrom) -> "FAIL: the compiler process inherits no descriptor past standard error";
//       POSIX_SPAWN_SETSIGMASK dropped (sigmask) -> "FAIL: the compiler process starts with no signal
//       blocked"; POSIX_SPAWN_SETSIGDEF dropped (sigdef) -> "FAIL: the compiler process starts with an
//       ignored signal back at its default". Each restored.
void inheritance()
{
    const fs::path dir = freshDir("inherit");
    const fs::path seen = dir / "seen";
    const fs::path inspector = script(dir, "inspector", kAnswersIdentity + "{ if [ -e /proc/$$/fd/57 ]; then echo fd57; fi; "
                                                                           "/usr/bin/grep -E '^Sig(Blk|Ign):' /proc/$$/status; } > " +
                                                            quoted(seen) + "\nprintf 'Eseen' >&0\n");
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
    const auto compiler = ShaderCompiler::create(inspector, std::nullopt);
    if (!compiler) {
        harnessFailure("the inspecting stand-in could not be identified: " + compiler.error());
        return;
    }
    const auto answered = compiler->compile(synthetic());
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
    check(!answered && answered.error().kind == Kind::Shader && blk && ign, "the inspecting stand-in ran and reported");
    check(!contains(text, "fd57"), "the compiler process inherits no descriptor past standard error");
    check(blk && (*blk & (bit(SIGUSR1) | bit(SIGTERM))) == 0, "the compiler process starts with no signal blocked");
    check(ign && (*ign & bit(SIGUSR2)) == 0, "the compiler process starts with an ignored signal back at its default");
    if (blk && ign) std::fprintf(stderr, "  stand-in saw SigBlk %llx SigIgn %llx\n", *blk, *ign);
}

// GOAL: one ShaderCompiler used from 8 threads at once gives every compile the answer the in-process
//       translation gives, and leaves one entry per request and no temporary file.
// WHY-THIS-SHAPE: each thread walks the requests from a different start, so the same request is
//       compiled and stored concurrently; answers are compared after every thread is joined.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp run()'s `Child child` made static, shared by
//       every thread (shared_child) -> "FAIL: every compile from 8 threads at once answers as the
//       in-process translation". Restored.
// COVERAGE-ASSERT: the number of answers compared is asserted.
void threads()
{
    const fs::path dir = freshDir("threads");
    const fs::path copy = compilerCopy(dir);
    if (copy.empty()) return;
    const fs::path folder = dir / "entries";
    const auto compiler = ShaderCompiler::create(copy, ShaderCache(folder));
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
//       include's reason, a combo's value, a bound slot, each player symbol, the shader's name.
// WHY-THIS-SHAPE: a counting stand-in shows which compiles started a process; a hit on a changed
//       request would be served the base's answer and start nothing. Each request is then compiled
//       again and must start nothing, so the keys are also stable.
// CONTROL: backend/daemon/we_compat/shader_compiler.cpp compile()'s key over the request's first 64
//       bytes only (key_prefix) -> "FAIL: every changed input misses the cache". Restored.
// COVERAGE-ASSERT: the miss count is compared with the number of variants.
void keysFollowInputs()
{
    const fs::path dir = freshDir("keys");
    const fs::path log = dir / "log";
    const fs::path counted = script(dir, "counted", counting(log));
    if (counted.empty()) return;
    const auto compiler = ShaderCompiler::create(counted, ShaderCache(dir / "entries"));
    if (!compiler) {
        harnessFailure("the counting stand-in could not be identified: " + compiler.error());
        return;
    }
    const ProgramInput base = synthetic();
    std::vector<std::pair<std::string, ProgramInput>> variants;
    const auto add = [&](const char* what, auto change) {
        ProgramInput v = base;
        change(v);
        variants.emplace_back(what, std::move(v));
    };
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
    compiler->compile(base);
    std::vector<std::string> hits;
    for (const auto& [what, v] : variants) {
        const int before = starts(log).compile;
        compiler->compile(v);
        if (starts(log).compile != before + 1) hits.push_back(what);
    }
    check(hits.empty() && starts(log).compile == 1 + int(variants.size()), "every changed input misses the cache");
    for (const auto& what : hits) std::fprintf(stderr, "  %s did not change the key\n", what.c_str());
    const int afterAll = starts(log).compile;
    compiler->compile(base);
    for (const auto& [what, v] : variants) compiler->compile(v);
    check(starts(log).compile == afterAll, "each request is then answered from its own entry");
}

// GOAL: the default cap is 64 MiB: three 19 MiB entries are kept, a fourth evicts the least recently
//       used and leaves the folder at or under 64 MiB.
// CONTROL: backend/daemon/we_compat/shader_cache.h kDefaultShaderCacheBytes 64 MiB made 48 (cap_48) ->
//       "FAIL: three 19 MiB entries are kept under the default cap"; made 128 (cap_128) -> "FAIL: a fourth
//       19 MiB entry passes the 64 MiB cap and the least recently used goes". Each restored.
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
//       a temporary file under an hour old is kept". Each restored.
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

// GOAL: every image layer's material pass among the user's items compiles.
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
    auto compiler = ShaderCompiler::create(WALLPAPERX_SHADER_COMPILER_PATH, ShaderCache(freshDir("real")));
    if (!compiler) {
        harnessFailure(compiler.error());
        return;
    }
    int packages = 0;
    int scenes = 0;
    int passes = 0;
    int failed = 0;
    int undescribed = 0;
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
            if (!scene) {
                ++undescribed;
                std::fprintf(stderr, "  %s is not described: %s\n", pkg.c_str(), scene.error().c_str());
                continue;
            }
            ++scenes;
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
    std::printf("we_shader_test: real items: %d packages, %d scenes, %d image-layer passes, %d failed\n", packages, scenes, passes,
                failed);
    if (packages == 0) {
        wallpaperx::testing::notVerified("the real-item phase", "the steamapps folder holds no scene packages");
        return;
    }
    // GOAL: every real scene package opens and is described, and every image-layer pass, with the
    //       layer's own combos and textures applied, compiles.
    // WHY-THIS-SHAPE: a package the production readers refuse is counted and checked, not sent to the
    //       harness-fault channel, whose summary says the code under test is not at fault.
    // CONTROL: backend/daemon/we_compat/shader_translate.cpp, the `fits` refusal made unconditional
    //       (real_compile) -> "FAIL: every real image-layer pass compiles"; backend/daemon/we_compat/scene.cpp
    //       readScene made to refuse every scene (real_describe) -> "FAIL: every real scene package is
    //       described". Each restored. The layer-override merge ([4], [5]) has no control: no production
    //       change makes it matter, and whether a real item needs it depends on the user's items.
    check(undescribed == 0, "every real scene package is described");
    check(passes > 0, "the real scenes have image-layer passes");
    check(failed == 0, "every real image-layer pass compiles");
}

} // namespace

// No argument: the synthetic phases. "real-items": the user's items alone.
int main(int argc, char** argv)
{
    wallpaperx::testing::g_testName = "we_shader_test";
    using Phase = std::pair<const char*, void (*)()>;
    const std::vector<Phase> synthetic = {
        {"digests", digests}, {"translates", translates}, {"combos", combos},   {"refusals", refusals},
        {"decoding", decoding}, {"qualifiers", qualifiers}, {"shapes", shapes}, {"headerMacros", headerMacros},
        {"textHandling", textHandling}, {"overloadsAndTag", overloadsAndTag},{"defaults", defaults}, {"textureFormats", textureFormats},
        {"gathers", gathers},     {"compilesAndCaches", compilesAndCaches}, {"evicts", evicts},
        {"identityOnce", identityOnce}, {"replacedIdentity", replacedIdentity}, {"replacedExecutable", replacedExecutable},
        {"identifyLength", identifyLength}, {"compilerLimits", compilerLimits}, {"outOfMemory", outOfMemory},
        {"refusedEarly", refusedEarly}, {"leftovers", leftovers}, {"inheritance", inheritance}, {"threads", threads},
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
