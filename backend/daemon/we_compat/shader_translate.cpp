// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_translate.h"

#include "json_document.h"
#include "shader_conversions.h"
#include "shader_text.h"
#include "we_numbers.h"

#include <shaderc/shaderc.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <functional>
#include <new>
#include <optional>
#include <set>
#include <utility>

namespace wallpaperx::we {

namespace {

using Json = nlohmann::ordered_json;

// Symbols one program may be compiled with, declared combos and the player's own together.
constexpr std::size_t kMaxDefines = 1024;
constexpr std::size_t kMaxShownError = 2048;

bool isIdentifier(std::string_view s)
{
    return !s.empty() && identifierStart(s[0]) && std::all_of(s.begin(), s.end(), identifierPart);
}

std::string_view trimLeft(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    return s;
}

template <class Each> void forEachLine(std::string_view text, Each&& each)
{
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        each(text.substr(0, end));
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
}

// A name the preprocessor accepts as a macro: GL_ and double underscores are reserved.
bool definable(std::string_view name)
{
    return isIdentifier(name) && !name.starts_with("GL_") && name.find("__") == std::string_view::npos && name != "defined";
}

// One of our header's macros. Combos are upper-cased, and the dialect spells CAST2(x) and
// DECLARE_SAMPLER2D_PARAMETER(name) in capitals too, so a combo can collide with one.
bool headerMacro(std::string_view name)
{
    static const std::set<std::string, std::less<>> header = [] {
        std::set<std::string, std::less<>> out;
        forEachLine(dialectHeader(), [&](std::string_view line) {
            if (!line.starts_with("#define ")) return;
            line.remove_prefix(8);
            std::size_t end = 0;
            while (end < line.size() && identifierPart(line[end])) ++end;
            out.emplace(line.substr(0, end));
        });
        return out;
    }();
    return header.contains(name);
}

// The slot of a sampler named g_TextureN, N written without a leading zero, so g_Texture01 is none.
std::optional<std::uint32_t> textureSlot(std::string_view name)
{
    if (!name.starts_with("g_Texture")) return std::nullopt;
    const std::string_view digits = name.substr(9);
    const bool canonical = !digits.empty() && digits.size() <= 2 && (digits.size() == 1 || digits[0] != '0') &&
                           std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!canonical) return std::nullopt;
    std::uint32_t slot = 0;
    for (char c : digits) slot = slot * 10 + std::uint32_t(c - '0');
    if (slot >= shader_layout::kTextureSlots) return std::nullopt;
    return slot;
}

// `json` with the zeros before a number's first other digit left out, as in "[0,01]", which JSON does
// not allow. Numbers in strings, fractions and exponents stay as they are.
std::string withoutLeadingZeros(std::string_view json)
{
    const auto digit = [&](std::size_t i) { return i < json.size() && json[i] >= '0' && json[i] <= '9'; };
    std::string out;
    out.reserve(json.size());
    bool inString = false;
    for (std::size_t i = 0; i < json.size(); ++i) {
        const char c = json[i];
        if (inString) {
            out += c;
            if (c == '\\' && i + 1 < json.size()) out += json[++i];
            inString = c != '"';
        } else if (digit(i)) {
            while (json[i] == '0' && digit(i + 1)) ++i;
            // The rest of the number at once, so that no digit after its first is taken for the start of one.
            for (; i < json.size() && (identifierPart(json[i]) || json[i] == '.' || json[i] == '+' || json[i] == '-'); ++i) out += json[i];
            --i;
        } else {
            out += c;
            inString = c == '"';
        }
    }
    return out;
}

std::optional<Json> annotation(std::string_view text)
{
    auto parsed = parseJsonDocument(text, "a shader annotation");
    if (!parsed) parsed = parseJsonDocument(withoutLeadingZeros(text), "a shader annotation");
    if (!parsed || !parsed->is_object()) return std::nullopt;
    return std::move(*parsed);
}

struct Annotations {
    // Declared combos in the order met, each name once: the first declaration's default stands.
    std::vector<std::pair<std::string, std::int64_t>> combos;
    // Uniform annotations by uniform name, the first met.
    std::map<std::string, Json> uniforms;
};

std::int64_t integerOf(const Json& value)
{
    if (value.is_number_integer()) return value.get<std::int64_t>();
    if (value.is_boolean()) return value.get<bool>() ? 1 : 0;
    return 0;
}

// `// [COMBO] {...}` lines, and `uniform ... name; // {...}` lines.
void scanAnnotations(std::string_view text, Annotations& out)
{
    forEachLine(text, [&](std::string_view line) {
        line = trimLeft(line);
        if (line.starts_with("//")) {
            const std::string_view rest = trimLeft(line.substr(2));
            for (std::string_view tag : {"[COMBO]", "[COMBO_OFF]"}) {
                if (!rest.starts_with(tag)) continue;
                const auto json = annotation(rest.substr(tag.size()));
                if (!json || !json->contains("combo") || !(*json)["combo"].is_string()) return;
                const std::string name = comboSymbol((*json)["combo"].get<std::string>());
                const bool known = std::any_of(out.combos.begin(), out.combos.end(),
                                               [&](const auto& combo) { return combo.first == name; });
                if (!known) out.combos.emplace_back(name, json->contains("default") ? integerOf((*json)["default"]) : 0);
            }
            return;
        }
        // The comment belongs to the statement it follows, the last one before it on the line.
        const std::size_t comment = line.find("//");
        if (comment == std::string_view::npos) return;
        std::string_view declaration = line.substr(0, comment);
        const std::size_t semicolon = declaration.rfind(';');
        if (semicolon == std::string_view::npos) return;
        declaration = declaration.substr(0, semicolon);
        if (const std::size_t previous = declaration.rfind(';'); previous != std::string_view::npos) {
            declaration.remove_prefix(previous + 1);
        }
        declaration = trimLeft(declaration);
        if (!declaration.starts_with("uniform") || declaration.size() == 7 || identifierPart(declaration[7])) return;
        if (const std::size_t bracket = declaration.find('['); bracket != std::string_view::npos) {
            declaration = declaration.substr(0, bracket);
        }
        while (!declaration.empty() && !identifierPart(declaration.back())) declaration.remove_suffix(1);
        std::size_t start = declaration.size();
        while (start > 0 && identifierPart(declaration[start - 1])) --start;
        const std::string name(declaration.substr(start));
        if (!isIdentifier(name) || out.uniforms.contains(name)) return;
        if (auto json = annotation(line.substr(comment + 2))) out.uniforms.emplace(name, std::move(*json));
    });
}

bool isDirective(std::string_view rest, std::string_view word)
{
    return rest.starts_with(word) && (rest.size() == word.size() || !identifierPart(rest[word.size()]));
}

// Directives no GLSL preprocessor takes, each dropped or neutralised with its line kept, so errors
// still name the right line. `#require LightingV1` (7 built-in shaders) asks the player for a module
// whose functions are only called under LIGHTING: dropped, so a lit shader fails to compile for want
// of them. An #endif closing nothing (one community shader) is dropped. `#if
// g_Texture0Resolution.x < ...` tests a uniform's member: each `name.member` in an #if or #elif
// becomes 0, as an undefined name would.
std::string prepareSource(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    std::size_t open = 0;
    forEachLine(text, [&](std::string_view line) {
        std::string_view rest = trimLeft(line);
        bool test = false;
        bool dropped = false;
        if (rest.starts_with('#')) {
            rest = trimLeft(rest.substr(1));
            test = isDirective(rest, "if") || isDirective(rest, "elif");
            if (isDirective(rest, "if") || isDirective(rest, "ifdef") || isDirective(rest, "ifndef")) ++open;
            if (isDirective(rest, "endif")) {
                dropped = open == 0;
                open -= open > 0 ? 1 : 0;
            }
            dropped = dropped || isDirective(rest, "require");
        }
        if (dropped) {
        } else if (!test) {
            out += line;
        } else {
            for (std::size_t i = 0; i < line.size();) {
                if (identifierStart(line[i]) && (i == 0 || !identifierPart(line[i - 1]))) {
                    std::size_t end = i;
                    while (end < line.size() && identifierPart(line[end])) ++end;
                    bool member = false;
                    while (end + 1 < line.size() && line[end] == '.' && identifierStart(line[end + 1])) {
                        member = true;
                        ++end;
                        while (end < line.size() && identifierPart(line[end])) ++end;
                    }
                    if (member) {
                        out += '0';
                    } else {
                        out += line.substr(i, end - i);
                    }
                    i = end;
                } else if (line[i] >= '0' && line[i] <= '9') {
                    std::size_t end = i;
                    while (end < line.size() && (identifierPart(line[end]) || line[end] == '.')) ++end;
                    out += line.substr(i, end - i);
                    i = end;
                } else {
                    out += line[i++];
                }
            }
        }
        out += '\n';
    });
    return out;
}

// ---- shaderc ---------------------------------------------------------------------------------------

struct Compiler {
    shaderc_compiler_t compiler = shaderc_compiler_initialize();
    ~Compiler() { shaderc_compiler_release(compiler); }
};

struct Options {
    shaderc_compile_options_t options = shaderc_compile_options_initialize();
    ~Options() { shaderc_compile_options_release(options); }
};

struct Result {
    shaderc_compilation_result_t result;
    ~Result() { shaderc_result_release(result); }
    shaderc_compilation_status status() const { return shaderc_result_get_compilation_status(result); }
    bool ok() const { return status() == shaderc_compilation_status_success; }
    std::string_view bytes() const { return {shaderc_result_get_bytes(result), shaderc_result_get_length(result)}; }
    // Throws std::bad_alloc for an internal error with no message.
    std::string error() const
    {
        std::string text = shaderc_result_get_error_message(result);
        if (text.size() > kMaxShownError) text = text.substr(0, kMaxShownError) + "...";
        while (!text.empty() && text.back() == '\n') text.pop_back();
        if (!text.empty()) return text;
        // How shaderc reports glslang running out of memory (PLAN.md), and perhaps other failures inside it.
        if (status() == shaderc_compilation_status_internal_error) throw std::bad_alloc();
        return std::format("shaderc failed with status {} and gave no reason", int(status()));
    }
};

struct IncludeState {
    const ProgramInput* input = nullptr;
    // The file each depth is reading, the stage's own file at 0.
    std::vector<std::string> stack;
    std::size_t processed = 0;
};

struct IncludeReply {
    shaderc_include_result result{};
    std::string name;
    std::string content;
};

shaderc_include_result* reply(std::string name, std::string content)
{
    auto* out = new IncludeReply{{}, std::move(name), std::move(content)};
    out->result.source_name = out->name.data();
    out->result.source_name_length = out->name.size();
    out->result.content = out->content.data();
    out->result.content_length = out->content.size();
    out->result.user_data = out;
    return &out->result;
}

shaderc_include_result* resolveInclude(void* data, const char* requested, int, const char*, std::size_t depth)
{
    auto& state = *static_cast<IncludeState*>(data);
    const std::string name = requested;
    if (depth > kMaxIncludeDepth) return reply("", std::format("includes nest deeper than {}", kMaxIncludeDepth));
    if (++state.processed > kMaxIncludesPerStage) {
        return reply("", std::format("more than {} #include lines are processed", kMaxIncludesPerStage));
    }
    state.stack.resize(std::min(state.stack.size(), depth));
    if (std::find(state.stack.begin(), state.stack.end(), name) != state.stack.end()) {
        return reply("", std::format("{} includes itself", name));
    }
    const auto& includes = state.input->includes;
    const auto file = std::find_if(includes.begin(), includes.end(), [&](const auto& f) { return f.name == name; });
    if (file == includes.end()) {
        const auto why = state.input->unavailable.find(name);
        return reply("", why != state.input->unavailable.end() ? why->second : std::format("{} was not found", name));
    }
    state.stack.push_back(name);
    return reply(name, prepareSource(file->bytes));
}

void releaseInclude(void*, shaderc_include_result* result) { delete static_cast<IncludeReply*>(result->user_data); }

// ---- the preprocessed text ---------------------------------------------------------------------------

std::uint32_t roundUp(std::uint32_t value, std::uint32_t to) { return (value + to - 1) / to * to; }

std::uint32_t std140Alignment(const GlslType& type, bool array)
{
    if (array || type.columns > 1 || type.rows >= 3) return 16;
    return type.rows * 4;
}

struct Declaration {
    enum class Kind { Uniform, Attribute, Varying };
    Kind kind;
    // The statement's text, its ';' included.
    std::size_t begin;
    std::size_t end;
    // In GLSL's spelling.
    std::string typeName;
    ParsedType type;
    std::string name;
    std::uint32_t arraySize = 0;
    // As written, each word followed by a space: flat, smooth, noperspective, centroid, invariant.
    // Precision words are dropped, as Vulkan GLSL ignores them.
    std::string qualifiers;
};

struct Edit {
    std::size_t begin;
    std::size_t end;
    std::string text;
};

struct Stage {
    shaderc_shader_kind kind;
    const ProgramInput::File* file;
    std::string text;
    std::vector<Token> tokens;
    std::vector<Declaration> declarations;
    std::vector<Edit> renames;
    // Where the declarations of ours go: after the leading #version and #extension lines.
    std::size_t insertAt = 0;
    // What the stage defines at file scope under a name our prologue gives an overload of: each
    // function as "name(type,type)", a variable as its bare name.
    std::set<std::string, std::less<>> ownOverloads;

    bool ownsAny(std::string_view name) const
    {
        return std::ranges::any_of(ownOverloads, [&](const std::string& signature) {
            return signature.starts_with(name) && signature.size() > name.size() && signature[name.size()] == '(';
        });
    }
};

// Overloads the dialect has and GLSL lacks, each made in a stage's prologue unless the stage defines
// that signature itself: a scalar spread over a vector (stock effects call max(0, colour)).
struct Overload {
    std::string_view signature;
    std::string_view definition;
};
constexpr Overload kScalarOverloads[] = {
    {"max(float,vec2)", "vec2 max(float a, vec2 b) { return max(vec2(a), b); }"},
    {"max(float,vec3)", "vec3 max(float a, vec3 b) { return max(vec3(a), b); }"},
    {"max(float,vec4)", "vec4 max(float a, vec4 b) { return max(vec4(a), b); }"},
    {"min(float,vec2)", "vec2 min(float a, vec2 b) { return min(vec2(a), b); }"},
    {"min(float,vec3)", "vec3 min(float a, vec3 b) { return min(vec3(a), b); }"},
    {"min(float,vec4)", "vec4 min(float a, vec4 b) { return min(vec4(a), b); }"},
    {"pow(vec2,float)", "vec2 pow(vec2 a, float b) { return pow(a, vec2(b)); }"},
    {"pow(vec3,float)", "vec3 pow(vec3 a, float b) { return pow(a, vec3(b)); }"},
    {"pow(vec4,float)", "vec4 pow(vec4 a, float b) { return pow(a, vec4(b)); }"},
};

struct Refusal {
    std::string why;
};

// Words GLSL 4.50 keeps as keywords or reserves that the dialect, written for older GLSL and HLSL,
// uses as names (`vec4 sample = ...` in 73 real shaders), and which it never uses as keywords.
std::string glslName(std::string_view name)
{
    static constexpr std::string_view kTaken[] = {
        "active",   "asm",       "atomic_uint", "buffer", "cast",     "class",  "coherent", "common",   "enum",
        "extern",   "external",  "filter",      "fixed",  "goto",     "half",   "inline",   "input",    "interface",
        "long",     "namespace", "noinline",    "output", "partition", "patch", "precise",  "public",   "readonly",
        "resource", "restrict",  "sample",      "shared", "short",    "sizeof", "static",   "subroutine", "superp",
        "template", "this",      "typedef",     "union",  "unsigned", "using",  "volatile", "writeonly",
    };
    for (std::string_view taken : kTaken) {
        if (name == taken) return "wpx_" + std::string(name);
    }
    return std::string(name);
}

bool isQualifier(std::string_view word)
{
    for (std::string_view q : {"flat", "smooth", "noperspective", "centroid", "invariant"}) {
        if (word == q) return true;
    }
    return isPrecision(word);
}

std::optional<Declaration::Kind> declarationKind(std::string_view word)
{
    if (word == "uniform") return Declaration::Kind::Uniform;
    if (word == "attribute") return Declaration::Kind::Attribute;
    if (word == "varying") return Declaration::Kind::Varying;
    return std::nullopt;
}

// A statement at file scope: a uniform, attribute or varying declaration is parsed; any other one
// naming those keywords is refused.
void parseStatement(Stage& stage, std::size_t first, std::size_t last)
{
    const auto word = [&](std::size_t i) {
        return std::string_view(stage.text).substr(stage.tokens[i].begin, stage.tokens[i].end - stage.tokens[i].begin);
    };
    const auto shown = [&] {
        std::string s(std::string_view(stage.text).substr(stage.tokens[first].begin,
                                                         stage.tokens[last].end - stage.tokens[first].begin));
        return s.size() > 120 ? s.substr(0, 120) + "..." : s;
    };
    bool named = false;
    for (std::size_t i = first; i <= last; ++i) {
        named = named || (stage.tokens[i].kind == Token::Kind::Identifier && declarationKind(word(i)));
    }
    if (!named) return;
    std::string qualifiers;
    std::size_t i = first;
    const auto skipQualifiers = [&] {
        for (; i <= last && stage.tokens[i].kind == Token::Kind::Identifier && isQualifier(word(i)); ++i) {
            if (!isPrecision(word(i))) qualifiers += std::string(word(i)) + ' ';
        }
    };
    skipQualifiers();
    const auto kind = i <= last ? declarationKind(word(i)) : std::nullopt;
    if (!kind) throw Refusal{std::format("declares something this player does not read: \"{}\"", shown())};
    ++i;
    skipQualifiers();
    Declaration d{*kind, stage.tokens[first].begin, stage.tokens[last].end, {}, {}, {}, 0, std::move(qualifiers)};
    for (std::size_t j = first; j <= last; ++j) {
        if (stage.tokens[j].kind == Token::Kind::Directive) throw Refusal{std::format("splits \"{}\" across files", shown())};
    }
    const bool shaped = i + 2 <= last && stage.tokens[i].kind == Token::Kind::Identifier &&
                        stage.tokens[i + 1].kind == Token::Kind::Identifier;
    if (!shaped) throw Refusal{std::format("has a declaration this player does not read: \"{}\"", shown())};
    d.typeName = canonicalType(word(i));
    d.name = word(i + 1);
    std::size_t j = i + 2;
    if (word(j) == "[") {
        const bool sized = j + 2 <= last && stage.tokens[j + 1].kind == Token::Kind::Number && word(j + 2) == "]";
        std::string digits(sized ? word(j + 1) : "");
        if (!digits.empty() && (digits.back() == 'u' || digits.back() == 'U')) digits.pop_back();
        const bool decimal = !digits.empty() && digits.size() <= 6 && std::all_of(digits.begin(), digits.end(), [](char c) {
            return c >= '0' && c <= '9';
        });
        if (!decimal || std::stoul(digits) == 0) {
            throw Refusal{std::format("sizes an array by something other than a whole number: \"{}\"", shown())};
        }
        d.arraySize = std::uint32_t(std::stoul(digits));
        j += 3;
    }
    if (j != last || word(j) != ";") throw Refusal{std::format("has a declaration this player does not read: \"{}\"", shown())};
    const auto type = parseType(d.typeName);
    if (!type) throw Refusal{std::format("declares {} of a type this player does not read: {}", d.name, word(i))};
    d.type = *type;
    if (!d.type.value && *kind != Declaration::Kind::Uniform) {
        throw Refusal{std::format("declares the sampler {} as other than a uniform", d.name)};
    }
    if (*kind == Declaration::Kind::Attribute) {
        if (stage.kind != shaderc_vertex_shader) throw Refusal{std::format("declares the vertex input {} outside the vertex shader", d.name)};
        // One location each, as Program::attributes describes them.
        if (d.type.value->columns > 1 || d.arraySize != 0) {
            throw Refusal{std::format("declares the vertex input {} as a matrix or an array", d.name)};
        }
    }
    stage.declarations.push_back(std::move(d));
}

// Whether the identifier at `at`, at file scope, names a function being defined: a return type
// before it, and a body after its parameter list. A call in a global initializer has neither.
bool definesFunction(const Stage& stage, std::size_t at)
{
    const auto word = [&](std::size_t i) {
        return std::string_view(stage.text).substr(stage.tokens[i].begin, stage.tokens[i].end - stage.tokens[i].begin);
    };
    if (at == 0 || stage.tokens[at - 1].kind != Token::Kind::Identifier) return false;
    if (at + 1 >= stage.tokens.size() || word(at + 1) != "(") return false;
    // A parameter list holds no ';', '{' or '}', so the walk stops there, and scans of separate names
    // at file scope never overlap.
    int parens = 0;
    for (std::size_t i = at + 1; i < stage.tokens.size(); ++i) {
        if (stage.tokens[i].kind != Token::Kind::Punct) continue;
        const std::string_view w = word(i);
        if (w == ";" || w == "{" || w == "}") return false;
        if (w == "(") ++parens;
        if (w == ")" && --parens == 0) return i + 1 < stage.tokens.size() && word(i + 1) == "{";
    }
    return false;
}

// The function definesFunction() found at `at`, as "name(type,type)": each parameter's type is its
// first word that is not a qualifier, in GLSL's spelling.
std::string signatureAt(const Stage& stage, std::size_t at)
{
    const auto word = [&](std::size_t i) {
        return std::string_view(stage.text).substr(stage.tokens[i].begin, stage.tokens[i].end - stage.tokens[i].begin);
    };
    std::string out = std::string(word(at)) + "(";
    bool typed = false;
    int parens = 0;
    for (std::size_t i = at + 1; i < stage.tokens.size(); ++i) {
        const std::string_view w = word(i);
        if (w == "(" && ++parens == 1) continue;
        if (w == ")" && --parens == 0) break;
        if (w == "," && parens == 1) {
            out += ',';
            typed = false;
            continue;
        }
        const bool qualifier = w == "in" || w == "out" || w == "inout" || w == "const" || isPrecision(w);
        if (parens == 1 && !typed && stage.tokens[i].kind == Token::Kind::Identifier && !qualifier) {
            out += canonicalType(w);
            typed = true;
        }
        // Without its size: an array is only to be told from what is none.
        if (w == "[" && parens == 1) out += "[]";
    }
    return out + ")";
}

void scanStage(Stage& stage)
{
    stage.tokens = tokenize(stage.text);
    const auto word = [&](const Token& t) { return std::string_view(stage.text).substr(t.begin, t.end - t.begin); };
    bool leading = true;
    for (const Token& t : stage.tokens) {
        if (!leading) break;
        if (t.kind != Token::Kind::Directive) {
            leading = false;
        } else if (word(t).starts_with("#version") || word(t).starts_with("#extension")) {
            stage.insertAt = t.end;
        }
    }
    int depth = 0;
    int parens = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < stage.tokens.size(); ++i) {
        const Token& t = stage.tokens[i];
        const std::string_view w = word(t);
        if (t.kind == Token::Kind::Directive) {
            if (i == start) start = i + 1;
            continue;
        }
        if (t.kind == Token::Kind::Identifier) {
            const bool overloaded = w == "inverse" || w == "max" || w == "min" || w == "pow";
            if (overloaded && depth == 0 && parens == 0) {
                if (definesFunction(stage, i)) {
                    stage.ownOverloads.insert(signatureAt(stage, i));
                } else if (i > 0 && stage.tokens[i - 1].kind == Token::Kind::Identifier &&
                           (i + 1 == stage.tokens.size() || word(stage.tokens[i + 1]) != "(")) {
                    // A variable at file scope by that name, which no function may share.
                    stage.ownOverloads.insert(std::string(w));
                }
            }
            std::string renamed = glslName(w);
            if (w == "gl_FragColor" && stage.kind == shaderc_fragment_shader) renamed = "wpx_FragColor";
            if (w == "gl_VertexID") renamed = "gl_VertexIndex";
            if (w == "gl_InstanceID") renamed = "gl_InstanceIndex";
            if (renamed != w) stage.renames.push_back({t.begin, t.end, std::move(renamed)});
            continue;
        }
        if (t.kind != Token::Kind::Punct) continue;
        if (w == "(") ++parens;
        if (w == ")") --parens;
        if (w == "{") {
            if (depth == 0 && i > start) {
                for (std::size_t j = start; j < i; ++j) {
                    if (stage.tokens[j].kind == Token::Kind::Identifier && word(stage.tokens[j]) == "uniform") {
                        throw Refusal{"declares a uniform block, which the dialect does not have"};
                    }
                }
            }
            ++depth;
        }
        if (w == "}") {
            if (--depth < 0) throw Refusal{"closes a brace it never opened"};
            if (depth == 0) start = i + 1;
        }
        if (w == ";" && depth == 0 && parens == 0) {
            if (i > start) parseStatement(stage, start, i);
            start = i + 1;
        }
    }
    // common_perspective.h defines its own mat3 inverse(mat3), which GLSL 4.50 has built in. Every
    // inverse is renamed, so the prologue forwards the built-in ones the stage does not replace.
    if (stage.ownsAny("inverse")) {
        for (const Token& t : stage.tokens) {
            if (t.kind == Token::Kind::Identifier && word(t) == "inverse") stage.renames.push_back({t.begin, t.end, "wpx_inverse"});
        }
    }
    // A declaration is moved whole, so a rename inside one would edit text that is no longer there.
    std::erase_if(stage.renames, [&](const Edit& rename) {
        return std::any_of(stage.declarations.begin(), stage.declarations.end(),
                           [&](const Declaration& d) { return rename.begin >= d.begin && rename.end <= d.end; });
    });
}

std::string preprocessSource(std::string_view text)
{
    std::string out = "#version 450\n";
    out += dialectHeader();
    out += "#line 1\n";
    out += prepareSource(text);
    return out;
}

std::vector<std::uint32_t> words(std::string_view bytes)
{
    std::vector<std::uint32_t> out(bytes.size() / 4);
    std::memcpy(out.data(), bytes.data(), out.size() * 4);
    return out;
}

std::map<std::string, std::int64_t> defines(const ProgramInput& input, const Annotations& annotations)
{
    const auto ours = [](std::string_view how, std::string_view symbol, std::string_view shown) {
        if (headerMacro(symbol)) throw Refusal{std::format("{} the combo \"{}\", which is one of the dialect's own macros", how, shown)};
    };
    std::map<std::string, std::int64_t> out;
    for (const auto& [name, value] : annotations.combos) {
        ours("declares", name, name);
        if (definable(name)) out[name] = value;
    }
    const ProgramRequest& request = input.request;
    for (const auto& [name, json] : annotations.uniforms) {
        const auto slot = textureSlot(name);
        if (!slot || !json.contains("combo") || !json["combo"].is_string()) continue;
        if (!request.boundTextures[*slot]) continue;
        const std::string combo = comboSymbol(json["combo"].get<std::string>());
        ours("declares", combo, combo);
        if (definable(combo)) out[combo] = 1;
    }
    for (const auto& [name, value] : request.combos) {
        const std::string symbol = comboSymbol(name);
        const auto spelled = request.spellings.find(name);
        const std::string_view shown = spelled != request.spellings.end() ? spelled->second : name;
        ours("is given", symbol, shown);
        if (!definable(symbol)) throw Refusal{std::format("is given the combo \"{}\", which is not a name", shown)};
    }
    addCombos(out, request.combos);
    const ProgramSymbols& symbols = request.symbols;
    out["GLSL"] = 1;
    if (symbols.blendMode) out["BLENDMODE"] = *symbols.blendMode;
    out["HDR"] = symbols.hdr ? 1 : 0;
    if (symbols.spriteSheet) out["SPRITESHEET"] = 1;
    for (std::size_t slot = 0; slot < symbols.textureFormats.size(); ++slot) {
        const auto& format = symbols.textureFormats[slot];
        if (!format) continue;
        // The .tex format numbers the shaders compare against (spec_assets.md 4.2).
        out[std::format("TEX{}FORMAT", slot)] = textureFormatNumber(*format);
    }
    if (out.size() > kMaxDefines) throw Refusal{std::format("declares more than {} combos", kMaxDefines)};
    return out;
}

std::vector<double> defaultOf(std::string_view name, const Json& json)
{
    if (!json.contains("default")) return {};
    const Json& value = json["default"];
    if (value.is_number() && std::isfinite(value.get<double>())) return {value.get<double>()};
    if (value.is_boolean()) return {value.get<bool>() ? 1.0 : 0.0};
    if (!value.is_string() && !value.is_number()) return {};
    // Rather than a parameter silently zero.
    auto numbers = value.is_string() ? numberList(value.get_ref<const std::string&>(), 16) : std::nullopt;
    if (!numbers) {
        std::string shown = value.dump(-1, ' ', false, Json::error_handler_t::replace);
        if (shown.size() > 64) shown = shown.substr(0, 64) + "...";
        throw Refusal{std::format("gives {} the default {}, which is not a list of up to 16 numbers", name, shown)};
    }
    return std::move(*numbers);
}

std::string stringOf(const Json& json, const char* key)
{
    return json.contains(key) && json[key].is_string() ? json[key].get<std::string>() : std::string();
}

std::uint32_t locationsOf(const GlslType& type, std::uint32_t arraySize)
{
    return type.columns * std::max<std::uint32_t>(arraySize, 1);
}

std::string arraySuffix(std::uint32_t arraySize) { return arraySize > 0 ? std::format("[{}]", arraySize) : std::string(); }

} // namespace

std::string_view dialectHeader()
{
    // Each a one-line meaning from spec_shaders.md; function-like where the name may also be a
    // shader's own variable, so only a call is replaced.
    return R"(#define texSample2D(s, uv) texture(s, uv)
#define texSample2DLod(s, uv, lod) textureLod(s, uv, lod)
#define texSample3D(s, uvw) texture(s, uvw)
#define texSample2DCompare(s, uv, reference) texture(s, vec3(uv, reference))
#define texSample2DBackBuffer(s, uv, size) texture(s, uv)
#define sampler2DComparison sampler2DShadow
#define sampler2DBackBuffer sampler2D
#define DECLARE_SAMPLER2D_PARAMETER(name) sampler2D name
#define MAKE_SAMPLER2D_ARGUMENT(name) name
#define mul(a, b) ((b) * (a))
#define saturate(x) clamp(x, 0.0, 1.0)
#define frac(x) fract(x)
#define lerp(a, b, t) mix(a, b, t)
#define atan2(y, x) atan(y, x)
#define fmod(x, y) ((x) - (y) * trunc((x) / (y)))
#define ddx(x) dFdx(x)
#define ddy(x) dFdy(x)
#define log10(x) (log2(x) * 0.30102999566398120)
#define CAST2(x) vec2(x)
#define CAST3(x) vec3(x)
#define CAST4(x) vec4(x)
#define CAST3X3(x) mat3(x)
#define CASTU(x) uint(x)
#define CASTF(x) float(x)
#define float2 vec2
)";
}

std::expected<Program, std::string> translateProgram(const ProgramInput& input)
{
    const std::string shader = input.request.shader;
    try {
        Annotations annotations;
        scanAnnotations(input.vertex.bytes, annotations);
        scanAnnotations(input.fragment.bytes, annotations);
        for (const auto& include : input.includes) scanAnnotations(include.bytes, annotations);

        Program program;
        program.defines = defines(input, annotations);

        Compiler compiler;
        Options preprocessing;
        shaderc_compile_options_set_target_env(preprocessing.options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
        for (const auto& [name, value] : program.defines) {
            const std::string text = std::to_string(value);
            shaderc_compile_options_add_macro_definition(preprocessing.options, name.data(), name.size(), text.data(), text.size());
        }

        Stage stages[] = {{shaderc_vertex_shader, &input.vertex, {}, {}, {}, {}, 0},
                          {shaderc_fragment_shader, &input.fragment, {}, {}, {}, {}, 0}};
        for (Stage& stage : stages) {
            IncludeState state{&input, {stage.file->name}, 0};
            shaderc_compile_options_set_include_callbacks(preprocessing.options, resolveInclude, releaseInclude, &state);
            const std::string source = preprocessSource(stage.file->bytes);
            const Result pre{shaderc_compile_into_preprocessed_text(compiler.compiler, source.data(), source.size(), stage.kind,
                                                                    stage.file->name.c_str(), "main", preprocessing.options)};
            if (!pre.ok()) throw Refusal{std::format("does not preprocess: {}", pre.error())};
            stage.text = std::string(pre.bytes());
            scanStage(stage);
        }

        // One uniform buffer for both stages, each declaring only its own members at the shared offsets.
        // By name, the parameter's index.
        std::map<std::string, std::size_t> valueIndex;
        std::map<std::uint32_t, Sampler> samplers;
        std::map<std::string, const Declaration*> varyings;
        // What each name is, so one the stages give different kinds is refused. Vertex inputs are left
        // out: one can share a name with a fragment uniform harmlessly.
        enum class Role { Varying, Value, Sampler };
        std::map<std::string, Role> roles;
        std::uint32_t uniformEnd = 0;
        for (const Stage& stage : stages) {
            for (const Declaration& d : stage.declarations) {
                if (d.kind != Declaration::Kind::Attribute) {
                    const Role role = d.kind == Declaration::Kind::Varying ? Role::Varying : d.type.value ? Role::Value : Role::Sampler;
                    if (const auto [at, added] = roles.emplace(d.name, role); !added && at->second != role) {
                        throw Refusal{std::format("gives the stages' {} different types", d.name)};
                    }
                }
                if (d.kind == Declaration::Kind::Varying) {
                    const auto [at, added] = varyings.emplace(d.name, &d);
                    const Declaration& first = *at->second;
                    const GlslType& a = *first.type.value;
                    const GlslType& b = *d.type.value;
                    // Vulkan matches interfaces per component, so a fragment input may read fewer
                    // components than the vertex output holds (a vec4 written, a vec2 read: real shaders).
                    const bool narrower = stage.kind == shaderc_fragment_shader && first.arraySize == 0 && d.arraySize == 0 &&
                                          a.columns == 1 && b.columns == 1 && a.base == b.base && b.rows <= a.rows;
                    if (!added && !narrower && (a != b || first.arraySize != d.arraySize)) {
                        throw Refusal{std::format("gives the stages' {} different types", d.name)};
                    }
                    continue;
                }
                if (d.kind != Declaration::Kind::Uniform) continue;
                if (!d.type.value) {
                    const auto slot = textureSlot(d.name);
                    // A leading zero is refused so that one slot has one name, which its combo, its
                    // binding and the material's texture all go by.
                    if (!slot) {
                        throw Refusal{std::format("declares the sampler {}, not one of g_Texture0 to g_Texture{} written "
                                                  "without a leading zero",
                                                  d.name, shader_layout::kTextureSlots - 1)};
                    }
                    if (d.arraySize != 0) throw Refusal{std::format("declares the sampler {} as an array", d.name)};
                    Sampler sampler{*slot, d.type.sampler, {}};
                    if (const auto a = annotations.uniforms.find(d.name); a != annotations.uniforms.end()) {
                        sampler.defaultTexture = stringOf(a->second, "default");
                    }
                    const auto [at, added] = samplers.emplace(*slot, sampler);
                    if (!added && at->second.kind != sampler.kind) {
                        throw Refusal{std::format("gives the stages' {} different types", d.name)};
                    }
                    continue;
                }
                if (const auto known = valueIndex.find(d.name); known != valueIndex.end()) {
                    const Parameter& first = program.parameters[known->second];
                    if (first.type != *d.type.value || first.arraySize != d.arraySize) {
                        throw Refusal{std::format("gives the stages' {} different types", d.name)};
                    }
                    continue;
                }
                const GlslType& type = *d.type.value;
                const std::uint32_t offset = roundUp(uniformEnd, std140Alignment(type, d.arraySize > 0));
                Parameter p{d.name, type, d.arraySize, offset, d.arraySize > 0 ? std140ArrayStride(type) : 0, {}, {}};
                // In 64 bits, as arraySize is up to six digits.
                const std::uint64_t end = std::uint64_t(offset) + (d.arraySize > 0 ? std::uint64_t(d.arraySize) * p.arrayStride
                                                                                    : parameterBytes(p));
                if (end > shader_layout::kMaxUniformBytes) {
                    throw Refusal{std::format("needs more than the {} bytes of parameters every device takes",
                                              shader_layout::kMaxUniformBytes)};
                }
                uniformEnd = std::uint32_t(end);
                if (const auto a = annotations.uniforms.find(d.name); a != annotations.uniforms.end()) {
                    p.material = stringOf(a->second, "material");
                    p.defaultValue = defaultOf(d.name, a->second);
                }
                valueIndex.emplace(d.name, program.parameters.size());
                program.parameters.push_back(std::move(p));
            }
        }
        program.uniformBytes = uniformEnd;
        for (auto& [slot, sampler] : samplers) program.samplers.push_back(std::move(sampler));

        std::map<std::string, std::uint32_t> varyingLocation;
        for (const auto& [name, d] : varyings) {
            varyingLocation[name] = program.varyingLocations;
            program.varyingLocations += locationsOf(*d->type.value, d->arraySize);
            if (program.varyingLocations > shader_layout::kMaxVaryingLocations) {
                throw Refusal{std::format("passes more than {} interface locations between its stages", shader_layout::kMaxVaryingLocations)};
            }
        }

        Options compiling;
        shaderc_compile_options_set_target_env(compiling.options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
        shaderc_compile_options_set_suppress_warnings(compiling.options);
        for (Stage& stage : stages) {
            const bool vertex = stage.kind == shaderc_vertex_shader;
            std::vector<Edit> edits = stage.renames;
            // Every declaration moves to the top: the dialect lets a function use a uniform declared
            // below it (common_blur.h reads g_Texture0, which 19 real shaders declare after including it).
            std::string prologue = "\n";
            if (!vertex) prologue += std::format("layout(location = {}) out vec4 wpx_FragColor;\n", shader_layout::kColorOutputLocation);
            if (stage.ownsAny("inverse")) {
                for (std::string_view type : {"mat2", "mat3", "mat4"}) {
                    if (!stage.ownOverloads.contains(std::format("inverse({})", type))) {
                        prologue += std::format("{0} wpx_inverse({0} m) {{ return inverse(m); }}\n", type);
                    }
                }
            }
            const std::size_t overloadsAt = prologue.size();
            std::string overloads;
            for (const Overload& overload : kScalarOverloads) {
                const std::string_view name = overload.signature.substr(0, overload.signature.find('('));
                if (stage.ownOverloads.contains(overload.signature) || stage.ownOverloads.contains(name)) continue;
                overloads += std::string(overload.definition) + '\n';
            }
            // By offset: GLSL refuses a member placed before the one declared ahead of it.
            std::map<std::uint32_t, std::string> members;
            for (const Declaration& d : stage.declarations) {
                const std::string name = glslName(d.name);
                switch (d.kind) {
                case Declaration::Kind::Uniform:
                    if (!d.type.value) {
                        prologue += std::format("layout(set = {}, binding = {}) uniform {} {};\n", shader_layout::kSet,
                                                shader_layout::textureBinding(*textureSlot(d.name)), d.typeName, name);
                    } else {
                        const std::uint32_t offset = program.parameters[valueIndex.at(d.name)].offset;
                        members[offset] = std::format("    layout(offset = {}) {} {}{};\n", offset, d.typeName, name,
                                                      arraySuffix(d.arraySize));
                    }
                    break;
                case Declaration::Kind::Attribute: {
                    const auto location = std::uint32_t(program.attributes.size());
                    if (location >= shader_layout::kMaxVertexInputLocations) {
                        throw Refusal{std::format("declares more than the {} vertex inputs every device has",
                                                  shader_layout::kMaxVertexInputLocations)};
                    }
                    prologue += std::format("layout(location = {}) in {} {};\n", location, d.typeName, name);
                    program.attributes.push_back({d.name, *d.type.value, location});
                    break;
                }
                case Declaration::Kind::Varying: {
                    std::string qualifiers = d.qualifiers;
                    const auto drop = [&](std::string_view word) {
                        for (std::size_t at; (at = qualifiers.find(word)) != std::string::npos;) qualifiers.erase(at, word.size());
                    };
                    // Invariant applies to outputs only.
                    if (!vertex) drop("invariant ");
                    // An integer is never interpolated, so flat replaces whatever interpolation is
                    // written, which GLSL allows only one of.
                    if (d.type.value->base != GlslType::Base::Float) {
                        drop("smooth ");
                        drop("noperspective ");
                        drop("flat ");
                        qualifiers += "flat ";
                    }
                    prologue += std::format("layout(location = {}) {}{} {} {}{};\n", varyingLocation.at(d.name), qualifiers,
                                            vertex ? "out" : "in", d.typeName, name, arraySuffix(d.arraySize));
                    break;
                }
                }
                // Its line breaks stay, so shaderc's errors name the lines the shader's author sees.
                const std::string_view moved = std::string_view(stage.text).substr(d.begin, d.end - d.begin);
                edits.push_back({d.begin, d.end, std::string(std::size_t(std::ranges::count(moved, '\n')), '\n')});
            }
            // Vulkan wants an output for every fragment input; a fragment shader may declare one its
            // vertex shader writes only under a combo that is off (flat's v_Color). It stays unwritten.
            if (vertex) {
                for (const auto& [name, d] : varyings) {
                    const bool declared = std::ranges::any_of(stage.declarations, [&](const Declaration& own) {
                        return own.kind == Declaration::Kind::Varying && own.name == name;
                    });
                    if (declared) continue;
                    const std::uint32_t location = varyingLocation.at(name);
                    prologue += std::format("layout(location = {}) {}out {} wpx_unwritten{}{};\n", location,
                                            d->type.value->base != GlslType::Base::Float ? "flat " : "", d->typeName,
                                            location, arraySuffix(d->arraySize));
                }
            }
            if (!members.empty()) {
                std::string block;
                for (const auto& [offset, member] : members) block += member;
                prologue += std::format("layout(std140, set = {}, binding = {}) uniform WpxParameters {{\n{}}};\n", shader_layout::kSet,
                                        shader_layout::kUniformBinding, block);
            }
            // Every edit lies past insertAt, which follows only leading directives.
            std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.begin < b.begin; });
            const auto assemble = [&] {
                std::string out(stage.text, 0, stage.insertAt);
                out.reserve(stage.text.size() + prologue.size() + 4096);
                out += prologue;
                std::size_t at = stage.insertAt;
                for (const Edit& e : edits) {
                    out.append(stage.text, at, e.begin - at);
                    out += e.text;
                    at = e.end;
                }
                out.append(stage.text, at);
                return out;
            };
            const auto compile = [&](const std::string& text) {
                return Result{shaderc_compile_into_spv(compiler.compiler, text.data(), text.size(), stage.kind,
                                                       stage.file->name.c_str(), "main", compiling.options)};
            };
            const auto take = [&](const Result& spirv) {
                if (spirv.bytes().size() % 4 != 0 || spirv.bytes().size() > kMaxSpirvBytes) {
                    throw Refusal{"compiles to more SPIR-V than a program may hold"};
                }
                (vertex ? program.vertex : program.fragment) = words(spirv.bytes());
            };
            prologue.insert(overloadsAt, overloads);
            const Result asWritten = compile(assemble());
            if (asWritten.ok()) {
                take(asWritten);
                continue;
            }
            if (asWritten.status() != shaderc_compilation_status_compilation_error) {
                throw Refusal{std::format("does not compile: {}", asWritten.error())};
            }
            // What stops the shader comes first, as whoever shows a refusal cuts its end; the errors it has
            // as written are mostly ones the conversions mend.
            const auto refuse = [&](std::string_view why) {
                throw Refusal{std::format("does not compile with HLSL's conversions: {}.\nAs written: {}", why, asWritten.error())};
            };
            // Without the overloads, which the conversions do not need: one hides the built-in function
            // of its name from GLSL's own int-to-float conversion.
            prologue.erase(overloadsAt, overloads.size());
            const auto converted = writeConversions(assemble());
            if (!converted) refuse("it " + converted.error());
            const Result again = compile(*converted);
            if (!again.ok()) {
                const std::string second = again.error();
                refuse(second.substr(0, second.find('\n')));
            }
            take(again);
        }
        // decodeProgram() refuses a longer text, which would make a well-formed answer unreadable.
        const auto tooLong = [](std::string_view text) { return text.size() > kMaxPackageNameBytes; };
        const bool fits =
            std::ranges::none_of(program.parameters, [&](const Parameter& p) { return tooLong(p.name) || tooLong(p.material); }) &&
            std::ranges::none_of(program.samplers, [&](const Sampler& s) { return tooLong(s.defaultTexture); }) &&
            std::ranges::none_of(program.attributes, [&](const Attribute& a) { return tooLong(a.name); }) &&
            std::ranges::none_of(program.defines, [&](const auto& define) { return tooLong(define.first); });
        if (!fits) throw Refusal{std::format("names something, or annotates it, with more than {} bytes", kMaxPackageNameBytes)};
        return program;
    } catch (const Refusal& refusal) {
        return std::unexpected(std::format("The shader {} {}.", shader, refusal.why));
    }
}

std::string answerRequest(std::string_view request)
{
    const auto input = decodeInput(request);
    if (!input) return "E" + input.error();
    const auto program = translateProgram(*input);
    return program ? "P" + encodeProgram(*program) : "E" + program.error();
}

bool prepareTranslation()
{
    static const Compiler kept;
    ProgramInput input;
    input.request.shader = "prepare";
    input.vertex = {"shaders/prepare.vert", "attribute vec3 a_Position;\nvoid main() { gl_Position = vec4(a_Position, 1.0); }\n"};
    input.fragment = {"shaders/prepare.frag", "uniform sampler2D g_Texture0;\n"
                                              "void main() { gl_FragColor = texSample2D(g_Texture0, vec2(0.5, 0.5)); }\n"};
    return translateProgram(input).has_value();
}

} // namespace wallpaperx::we
