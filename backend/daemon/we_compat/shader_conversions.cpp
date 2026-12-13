// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_conversions.h"

#include "shader_text.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace wallpaperx::we {

namespace {

using Base = GlslType::Base;

// More than real shaders need, yet so little that reading any text stays within the compiler
// process's stack, time and memory.
constexpr std::size_t kMaxTokens = 1u << 18;
constexpr int kMaxNesting = 128;
// Operators in one expression, or else-ifs in one chain: read here without recursion, but glslang
// walks them as a tree that deep, and overflows its stack at some thousands.
constexpr int kMaxChain = 2048;
constexpr std::size_t kMaxWrittenBytes = 4u << 20;
constexpr std::size_t kMaxOverloads = 64;
constexpr std::size_t kMaxShownText = 80;

struct Unread {
    std::string why;
};

struct Type {
    enum class Kind : std::uint8_t { Void, Number, Matrix, Sampler, Struct };
    Kind kind = Kind::Void;
    // Number: a scalar or a vector, `rows` long. Matrix: both.
    GlslType value;
    // A Sampler::Kind, or the structure's place in m_structs.
    std::size_t index = 0;
    // An array's size, 0 while it is not known here.
    std::optional<std::size_t> array;

    bool operator==(const Type&) const = default;
    // Equal but for an array's size, which GLSL checks itself wherever one array becomes another.
    bool alike(const Type& other) const
    {
        Type sized = other;
        if (array && other.array) sized.array = array;
        return *this == sized;
    }
    bool number() const { return kind == Kind::Number && !array; }
    bool matrix() const { return kind == Kind::Matrix && !array; }
    bool scalar() const { return number() && value.rows == 1; }
};

Type number(Base base, std::uint8_t rows = 1) { return {Type::Kind::Number, {base, 1, rows}}; }
Type matrix(std::uint8_t columns, std::uint8_t rows) { return {Type::Kind::Matrix, {Base::Float, columns, rows}}; }

std::string spelled(const Type& type)
{
    const auto one = [&]() -> std::string {
        switch (type.kind) {
        case Type::Kind::Void:
            return "void";
        case Type::Kind::Sampler:
            return "sampler";
        case Type::Kind::Struct:
            return "structure";
        case Type::Kind::Matrix:
            return std::format("mat{}x{}", type.value.columns, type.value.rows);
        case Type::Kind::Number:
            break;
        }
        static_assert(std::size(kBaseNames) == std::size_t(Base::Bool) + 1, "every base has a name");
        const BaseName& name = *std::ranges::find(kBaseNames, type.value.base, &BaseName::base);
        return type.value.rows == 1 ? std::string(name.scalar) : std::format("{}{}", name.vector, type.value.rows);
    };
    return one() + (!type.array ? "" : *type.array == 0 ? "[]" : std::format("[{}]", *type.array));
}

// The type HLSL gives two operands together: fractions over whole numbers, unsigned over signed.
Base common(Base a, Base b)
{
    if (a == Base::Float || b == Base::Float) return Base::Float;
    if (a == Base::UInt || b == Base::UInt) return Base::UInt;
    return a == Base::Int || b == Base::Int ? Base::Int : Base::Bool;
}

// A built-in function taking what HLSL converts its arguments to. Each letter is one parameter, the
// result one more: G a vector of fractions and N one of any numbers, all of one call as long as its
// shortest vector argument (a number alone is spread over it); B the same of truths, S of whole numbers
// and U of unsigned ones; f, i, u a single number and n one of the call's base; 2, 3, 4 a vec; j, k an
// ivec2, ivec3; s, t, h a 2D, 3D or shadow sampler. What GLSL lacks for one base of N it refuses
// itself, or builtInCall() makes. Left out, so refused: textureProj and its like, whose forms differ by
// a coordinate's length alone, and what takes an array or an input itself or gives two results.
struct BuiltIn {
    std::string_view name;
    std::string_view parameters;
    char result;
    // For a name GLSL lacks, its definition over the type T under the name wpx_<name>.
    std::string_view body = {};
    // Whether glslang takes it, of constants, for a constant.
    bool constant = body.empty();
};

constexpr BuiltIn kBuiltIns[] = {
    {"radians", "G", 'G'}, {"degrees", "G", 'G'}, {"sin", "G", 'G'}, {"cos", "G", 'G'}, {"tan", "G", 'G'},
    {"asin", "G", 'G'}, {"acos", "G", 'G'}, {"atan", "G", 'G'}, {"atan", "GG", 'G'}, {"sinh", "G", 'G'},
    {"cosh", "G", 'G'}, {"tanh", "G", 'G'}, {"asinh", "G", 'G'}, {"acosh", "G", 'G'}, {"atanh", "G", 'G'},
    {"exp", "G", 'G'}, {"log", "G", 'G'}, {"exp2", "G", 'G'}, {"log2", "G", 'G'}, {"sqrt", "G", 'G'},
    {"inversesqrt", "G", 'G'}, {"floor", "G", 'G'}, {"trunc", "G", 'G'}, {"round", "G", 'G'}, {"roundEven", "G", 'G'},
    {"ceil", "G", 'G'}, {"fract", "G", 'G'}, {"normalize", "G", 'G'}, {"dFdx", "G", 'G'}, {"dFdy", "G", 'G'},
    {"fwidth", "G", 'G'}, {"dFdxFine", "G", 'G'}, {"dFdyFine", "G", 'G'}, {"fwidthFine", "G", 'G'},
    {"dFdxCoarse", "G", 'G'}, {"dFdyCoarse", "G", 'G'}, {"fwidthCoarse", "G", 'G'},
    {"pow", "GG", 'G'}, {"mod", "GG", 'G'}, {"step", "GG", 'G'}, {"reflect", "GG", 'G'}, {"refract", "GGf", 'G'},
    {"faceforward", "GGG", 'G'}, {"mix", "GGG", 'G'}, {"smoothstep", "GGG", 'G'}, {"fma", "GGG", 'G', {}, false},
    {"length", "G", 'f'}, {"distance", "GG", 'f'}, {"dot", "NN", 'n'}, {"cross", "33", '3'},
    {"abs", "N", 'N'}, {"sign", "N", 'S'}, {"min", "NN", 'N'}, {"max", "NN", 'N'}, {"clamp", "NNN", 'N'},
    {"isnan", "G", 'B'}, {"isinf", "G", 'B'}, {"lessThan", "NN", 'B'}, {"lessThanEqual", "NN", 'B'},
    {"greaterThan", "NN", 'B'}, {"greaterThanEqual", "NN", 'B'}, {"equal", "NN", 'B'}, {"notEqual", "NN", 'B'},
    {"texture", "s2", '4'}, {"texture", "s2f", '4'}, {"texture", "t3", '4'}, {"texture", "t3f", '4'}, {"texture", "h3", 'f'},
    {"texture", "h3f", 'f'}, {"textureLod", "s2f", '4'}, {"textureLod", "t3f", '4'}, {"textureLod", "h3f", 'f'},
    {"textureGrad", "s222", '4'}, {"textureGrad", "t333", '4'}, {"textureGrad", "h322", 'f'},
    {"textureOffset", "s2j", '4'}, {"textureOffset", "s2jf", '4'}, {"textureOffset", "t3k", '4'}, {"textureOffset", "t3kf", '4'},
    {"textureOffset", "h3j", 'f'}, {"textureOffset", "h3jf", 'f'},
    {"textureLodOffset", "s2fj", '4'}, {"textureLodOffset", "t3fk", '4'}, {"textureLodOffset", "h3fj", 'f'},
    {"textureGradOffset", "s222j", '4'}, {"textureGradOffset", "t333k", '4'}, {"textureGradOffset", "h322j", 'f'},
    {"textureGather", "s2", '4'}, {"textureGather", "s2i", '4'}, {"textureGather", "h2f", '4'},
    {"textureGatherOffset", "s2j", '4'}, {"textureGatherOffset", "s2ji", '4'}, {"textureGatherOffset", "h2fj", '4'},
    {"texelFetch", "sji", '4'}, {"texelFetch", "tki", '4'}, {"texelFetchOffset", "sjij", '4'}, {"texelFetchOffset", "tkik", '4'},
    {"textureSize", "si", 'j'}, {"textureSize", "ti", 'k'}, {"textureSize", "hi", 'j'},
    {"textureQueryLod", "s2", '2'}, {"textureQueryLod", "t3", '2'}, {"textureQueryLod", "h2", '2'},
    {"textureQueryLevels", "s", 'i'}, {"textureQueryLevels", "t", 'i'}, {"textureQueryLevels", "h", 'i'},
    {"floatBitsToInt", "G", 'S'}, {"floatBitsToUint", "G", 'U'}, {"intBitsToFloat", "S", 'G'}, {"uintBitsToFloat", "U", 'G'},
    {"packUnorm2x16", "2", 'u', {}, false}, {"packSnorm2x16", "2", 'u', {}, false}, {"packHalf2x16", "2", 'u', {}, false},
    {"packUnorm4x8", "4", 'u', {}, false}, {"packSnorm4x8", "4", 'u', {}, false},
    {"unpackUnorm2x16", "u", '2', {}, false}, {"unpackSnorm2x16", "u", '2', {}, false}, {"unpackHalf2x16", "u", '2', {}, false},
    {"unpackUnorm4x8", "u", '4', {}, false}, {"unpackSnorm4x8", "u", '4', {}, false},
    {"bitCount", "N", 'S', {}, false}, {"findLSB", "N", 'S', {}, false}, {"findMSB", "N", 'S', {}, false},
    {"bitfieldReverse", "N", 'N', {}, false}, {"bitfieldExtract", "Nii", 'N', {}, false},
    {"bitfieldInsert", "NNii", 'N', {}, false},
    {"rcp", "G", 'G', "T wpx_rcp(T x) { return T(1.0) / x; } "},
    {"ldexp", "GG", 'G', "T wpx_ldexp(T x, T e) { return x * exp2(e); } "},
    {"mad", "NNN", 'N', "T wpx_mad(T a, T b, T c) { return a * b + c; } "},
};

// Those no row above can describe: specialOf() takes no other.
constexpr std::string_view kSpecialNames[] = {"any", "all", "not", "transpose", "determinant", "inverse", "matrixCompMult", "outerProduct",
                                              "CASTI", "sincos", "modf", "frexp"};

bool namesBuiltIn(std::string_view name)
{
    return std::ranges::find(kBuiltIns, name, &BuiltIn::name) != std::end(kBuiltIns) ||
           std::ranges::find(kSpecialNames, name) != std::end(kSpecialNames);
}

bool perComponent(char letter) { return letter == 'G' || letter == 'N' || letter == 'S' || letter == 'U'; }

std::optional<Sampler::Kind> samplerOf(char letter)
{
    if (letter == 's') return Sampler::Kind::Texture2D;
    if (letter == 't') return Sampler::Kind::Texture3D;
    if (letter == 'h') return Sampler::Kind::Shadow2D;
    return std::nullopt;
}

// A letter's type in a call whose vectors are `base`, `rows` long.
Type letterType(char letter, Base base, std::uint8_t rows)
{
    if (const auto sampler = samplerOf(letter)) return {Type::Kind::Sampler, {}, std::size_t(*sampler)};
    switch (letter) {
    case 'G':
        return number(Base::Float, rows);
    case 'B':
        return number(Base::Bool, rows);
    case 'S':
        return number(Base::Int, rows);
    case 'U':
        return number(Base::UInt, rows);
    case 'f':
        return number(Base::Float);
    case 'i':
        return number(Base::Int);
    case 'u':
        return number(Base::UInt);
    case 'n':
        return number(base);
    case 'j':
        return number(Base::Int, 2);
    case 'k':
        return number(Base::Int, 3);
    case '2':
    case '3':
    case '4':
        return number(Base::Float, std::uint8_t(letter - '0'));
    default:
        return number(base, rows);
    }
}

// How tightly an operator binds, or -1 for anything else.
int precedence(std::string_view op)
{
    static constexpr std::pair<std::string_view, int> kLevels[] = {
        {"||", 0}, {"^^", 1}, {"&&", 2}, {"|", 3}, {"^", 4}, {"&", 5}, {"==", 6}, {"!=", 6}, {"<", 7}, {">", 7},
        {"<=", 7}, {">=", 7}, {"<<", 8}, {">>", 8}, {"+", 9}, {"-", 9}, {"*", 10}, {"/", 10}, {"%", 10}};
    for (const auto& [name, level] : kLevels) {
        if (op == name) return level;
    }
    return -1;
}

bool assigns(std::string_view op)
{
    for (std::string_view known : {"=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="}) {
        if (op == known) return true;
    }
    return false;
}

// Reads the whole stage once, front to back, and notes what to write where. The text is changed only
// by insertions around whole expressions and by single tokens replaced, so what is not converted stays
// as it was and the output grows by a bounded amount a token.
class Conversions {
public:
    explicit Conversions(std::string_view text) : m_text(text)
    {
        m_scopes.emplace_back();
        const std::pair<std::string_view, Type> given[] = {
            {"gl_Position", number(Base::Float, 4)},  {"gl_PointSize", number(Base::Float)},
            {"gl_VertexIndex", number(Base::Int)},    {"gl_InstanceIndex", number(Base::Int)},
            {"gl_FragCoord", number(Base::Float, 4)}, {"gl_PointCoord", number(Base::Float, 2)},
            {"gl_FrontFacing", number(Base::Bool)},   {"gl_FragDepth", number(Base::Float)}};
        for (const auto& [name, type] : given) m_scopes[0].emplace(name, Variable{type});
    }

    std::string run()
    {
        readTokens();
        while (m_at < m_tokens.size()) global();
        return written();
    }

private:
    // Why a variable keeps one value all through a run of the shader.
    enum class Fixed : std::uint8_t {
        // It may not.
        No,
        Uniform,
        // Written const, though its value may be known only at run time.
        Const,
        // A function's `static`, as long as nothing writes to it.
        Static,
    };

    struct Variable {
        Type type;
        // Usable where GLSL wants a constant expression.
        bool constant = false;
        Fixed fixed = Fixed::No;
        // An input's name and ';' in its declaration, while nothing has written to it.
        std::optional<std::pair<std::size_t, std::size_t>> input;
        // A whole constant's value, which may size an array; 0 while it is not known here.
        std::size_t whole = 0;
    };

    // An expression read: the tokens it covers, both ends included.
    struct Expr {
        Type type;
        std::size_t first = 0;
        std::size_t last = 0;
        bool constant = false;
        // The variable a write to it would change; nothing for a value.
        Variable* root = nullptr;
    };

    struct Parameter {
        Type type;
        bool out = false;

        bool operator==(const Parameter&) const = default;
    };
    struct Function {
        Type result;
        std::vector<Parameter> parameters;

        bool operator==(const Function&) const = default;
    };

    struct Insertion {
        std::size_t token;
        std::size_t order;
        std::string text;
    };

    class Nested {
    public:
        explicit Nested(Conversions& owner) : m_owner(owner)
        {
            if (++m_owner.m_nesting > kMaxNesting) throw Unread{std::format("nests deeper than {}", kMaxNesting)};
        }
        ~Nested() { --m_owner.m_nesting; }
        Nested(const Nested&) = delete;
        Nested& operator=(const Nested&) = delete;

    private:
        Conversions& m_owner;
    };

    static void link(int& chain)
    {
        if (++chain > kMaxChain) throw Unread{std::format("chains more than {} operators or branches", kMaxChain)};
    }

    // ---- tokens --------------------------------------------------------------------------------

    // Without the directives, and with each operator's signs as one token.
    void readTokens()
    {
        m_tokens = tokenize(m_text, kMaxTokens);
        if (m_tokens.size() > kMaxTokens) throw Unread{std::format("holds more than {} words and signs", kMaxTokens)};
        std::size_t kept = 0;
        std::size_t longest = 0;
        for (const Token t : m_tokens) {
            if (t.kind == Token::Kind::Directive) continue;
            // One x more than any word of the shader's has there.
            if (const std::string_view w = m_text.substr(t.begin, t.end - t.begin); w.starts_with(m_own)) {
                longest = std::max(longest, std::min(w.find_first_not_of('x', m_own.size()), w.size()) - m_own.size() + 1);
            }
            if (t.kind == Token::Kind::Punct && kept > 0) {
                Token& previous = m_tokens[kept - 1];
                if (previous.kind == Token::Kind::Punct && previous.end == t.begin) {
                    const std::string_view joined = m_text.substr(previous.begin, t.end - previous.begin);
                    if (precedence(joined) >= 0 || assigns(joined) || joined == "++" || joined == "--") {
                        previous.end = t.end;
                        continue;
                    }
                }
            }
            m_tokens[kept++] = t;
        }
        m_tokens.resize(kept);
        m_own += std::string(longest, 'x') + '_';
    }

    // Empty past the end.
    std::string_view word(std::size_t at) const
    {
        return at < m_tokens.size() ? m_text.substr(m_tokens[at].begin, m_tokens[at].end - m_tokens[at].begin) : std::string_view();
    }
    std::string_view word() const { return word(m_at); }
    bool identifier(std::size_t at) const { return at < m_tokens.size() && m_tokens[at].kind == Token::Kind::Identifier; }

    [[noreturn]] void fail(std::string what) const
    {
        std::string near;
        for (std::size_t i = m_at - std::min<std::size_t>(m_at, 8); i < std::min(m_at + 4, m_tokens.size()); ++i) {
            near += (near.empty() ? "" : " ") + std::string(word(i).substr(0, kMaxShownText));
        }
        throw Unread{std::format("{}, near \"{}\"", what, near)};
    }
    [[noreturn]] void refuseOperands(std::string_view op, const Type& l, const Type& r) const
    {
        fail(std::format("applies {} to a {} and a {}", op, spelled(l), spelled(r)));
    }
    [[noreturn]] void refuseLasting() const { fail("keeps a variable from one call of a function to the next"); }

    bool take(std::string_view expected)
    {
        if (word() != expected) return false;
        ++m_at;
        return true;
    }
    // The token taken.
    std::size_t expect(std::string_view expected)
    {
        if (!take(expected)) fail(std::format("has \"{}\" where \"{}\" belongs", word().substr(0, kMaxShownText), expected));
        return m_at - 1;
    }
    std::size_t expectName()
    {
        if (!identifier(m_at)) fail("lacks a name");
        return m_at++;
    }

    // ---- what is written -----------------------------------------------------------------------

    void count(std::size_t bytes)
    {
        m_bytes += bytes;
        if (m_bytes > kMaxWrittenBytes) throw Unread{std::format("needs more than {} bytes of conversions", kMaxWrittenBytes)};
    }
    void before(std::size_t token, std::string text)
    {
        count(text.size() + 1);
        m_before.push_back({token, m_before.size(), std::move(text)});
    }
    void after(std::size_t token, std::string text)
    {
        count(text.size());
        m_after.push_back({token, m_after.size(), std::move(text)});
    }
    void replace(std::size_t token, std::string text)
    {
        count(text.size());
        m_replaced.insert_or_assign(token, std::move(text));
    }
    // `at` names a function of the shader's own. Under a built-in's name GLSL would choose between the two
    // again, from the converted arguments, so there it is written under a name that is only its own.
    void nameOwn(std::size_t at)
    {
        if (namesBuiltIn(word(at))) replace(at, m_own + std::string(word(at)));
    }
    void wrap(const Expr& e, const std::string& function)
    {
        before(e.first, function + "(");
        after(e.last, ")");
    }
    // A function of ours the stage now calls, defined once, on one line, ahead of everything.
    void define(const std::string& definition)
    {
        if (!m_defined.insert(definition).second) return;
        count(definition.size());
        m_definitions += definition;
    }

    std::string written()
    {
        if (m_tokens.empty()) return std::string(m_text);
        // Later insertions are round earlier ones: outermost first before a token, last after it.
        std::ranges::sort(m_before, [](const auto& a, const auto& b) { return std::tie(a.token, b.order) < std::tie(b.token, a.order); });
        std::ranges::sort(m_after, {}, [](const auto& i) { return std::tie(i.token, i.order); });
        std::string out;
        out.reserve(m_text.size() + m_bytes);
        out += m_text.substr(0, m_tokens[0].begin);
        out += m_definitions;
        auto next = m_before.begin();
        auto tail = m_after.begin();
        auto changed = m_replaced.begin();
        for (std::size_t i = 0; i < m_tokens.size(); ++i) {
            // The space: "return(float3)x" becomes "return vec3(x)".
            for (; next != m_before.end() && next->token == i; ++next) (out += ' ') += next->text;
            if (changed != m_replaced.end() && changed->first == i) {
                out += (changed++)->second;
            } else {
                out += word(i);
            }
            for (; tail != m_after.end() && tail->token == i; ++tail) out += tail->text;
            const std::size_t end = i + 1 < m_tokens.size() ? m_tokens[i + 1].begin : m_text.size();
            out += m_text.substr(m_tokens[i].end, end - m_tokens[i].end);
        }
        return out;
    }

    // ---- conversions ---------------------------------------------------------------------------

    void convert(Expr& e, const Type& wanted)
    {
        if (e.type.alike(wanted)) return;
        const GlslType& from = e.type.value;
        const GlslType& to = wanted.value;
        const bool numbers = e.type.number() && wanted.number() && (from.rows == 1 || from.rows >= to.rows);
        const bool matrices = e.type.matrix() && wanted.matrix() && from.columns >= to.columns && from.rows >= to.rows;
        if (!numbers && !matrices) fail(std::format("gives a {} where a {} is wanted", spelled(e.type), spelled(wanted)));
        wrap(e, spelled(wanted));
        e.type = wanted;
        e.root = nullptr;
    }
    void convertBase(Expr& e, Base base) { convert(e, number(base, e.type.value.rows)); }

    // A truth counts as 0 or 1 in arithmetic.
    void countable(Expr& e)
    {
        if (e.type.number() && e.type.value.base == Base::Bool) convertBase(e, Base::Int);
    }
    void condition(Expr& e)
    {
        if (!e.type.scalar()) fail(std::format("tests a {}", spelled(e.type)));
        convert(e, number(Base::Bool));
    }
    // Two numbers of one base, and of one length or one of them single.
    void together(Expr& l, Expr& r)
    {
        const Base base = common(l.type.value.base, r.type.value.base);
        const std::uint8_t n = l.type.value.rows;
        const std::uint8_t m = r.type.value.rows;
        const std::uint8_t most = n == 1 || m == 1 ? std::max(n, m) : std::min(n, m);
        convert(l, number(base, std::min(n, most)));
        convert(r, number(base, std::min(m, most)));
    }
    void write(Expr& e)
    {
        if (e.root == nullptr) return;
        if (e.root->fixed == Fixed::Const) fail("writes to a constant");
        if (e.root->fixed == Fixed::Static) refuseLasting();
        if (!e.root->input) return;
        // GLSL's inputs are read only: the shader's name becomes a variable that starts as the input.
        const auto [name, semicolon] = *e.root->input;
        e.root->input.reset();
        const std::string given(word(name));
        const std::string_view rest = m_text.substr(m_tokens[name].end, m_tokens[semicolon].begin - m_tokens[name].end);
        Type element = e.root->type;
        element.array.reset();
        replace(name, "wpx_in_" + given);
        after(semicolon, std::format(" {} {}{} = wpx_in_{};", spelled(element), given, rest, given));
    }

    // ---- expressions ---------------------------------------------------------------------------

    // Where a whole expression starts, and the count of its operators.
    Expr whole()
    {
        m_operators = 0;
        return assignment();
    }
    void wholeList()
    {
        m_operators = 0;
        sequence();
    }

    // With the comma operator, whose result no conversion may be wrapped around without brackets.
    Expr sequence()
    {
        Expr e = assignment();
        while (take(",")) {
            link(m_operators);
            const Expr next = assignment();
            e = {next.type, e.first, next.last};
        }
        return e;
    }

    Expr assignment()
    {
        const Nested nested(*this);
        Expr l = ternary();
        if (!assigns(word())) return l;
        const std::size_t op = m_at++;
        Expr r = assignment();
        write(l);
        if (word(op) == "=") {
            convert(r, l.type);
        } else {
            compound(l, op, r);
        }
        return {l.type, l.first, r.last};
    }

    static std::string remainder(std::string_view a, Base base)
    {
        // The first operand's sign, as HLSL's: GLSL leaves a negative one undefined for whole numbers,
        // and has none for fractions.
        return base == Base::Float ? std::format("{0} - b * trunc({0} / b)", a) : std::format("{0} - b * ({0} / b)", a);
    }

    void compound(Expr& l, std::size_t at, Expr& r)
    {
        const std::string_view op = word(at).substr(0, word(at).size() - 1);
        const Type target = l.type;
        const auto refuse = [&, value = r.type] { refuseOperands(word(at), target, value); };
        countable(r);
        if (target.matrix() || r.type.matrix()) {
            // Between matrices HLSL's is by component and GLSL's the matrix product. Unlike `*`, it never
            // stands for the dialect's mul(), so which is meant is not known.
            if (op == "*" && target.matrix() && r.type.matrix()) refuse();
            const Type result = combineMatrix(l, op, r);
            // Nor may the target itself have been cut or converted.
            if (result != target || l.type != target) refuse();
            return;
        }
        const bool shift = op == "<<" || op == ">>";
        const bool bits = op == "&" || op == "|" || op == "^";
        if (!l.type.number() || !r.type.number() || (l.type.value.base == Base::Bool && !bits)) refuse();
        const std::uint8_t rows = l.type.value.rows;
        if (r.type.value.rows > rows) convert(r, number(r.type.value.base, rows));
        if (r.type.value.rows != 1 && r.type.value.rows != rows) refuse();
        const Base base = common(l.type.value.base, r.type.value.base);
        if ((shift || bits) && base == Base::Float) refuse();
        if (shift) return;
        const bool rem = op == "%" && base != Base::UInt;
        if (!rem && base == l.type.value.base) {
            convertBase(r, base);
            return;
        }
        // Worked out in the wider type and cut back, by a function so that the target is read once.
        static constexpr std::pair<std::string_view, std::string_view> kNames[] = {
            {"+", "add"}, {"-", "subtract"}, {"*", "multiply"}, {"/", "divide"},
            {"%", "remainder"}, {"&", "and"}, {"|", "or"}, {"^", "xor"}};
        const std::string name = std::format("wpx_set_{}", std::ranges::find(kNames, op, &std::pair<std::string_view, std::string_view>::first)->second);
        const Type wide = number(base, rows);
        convert(r, wide);
        const std::string a = std::format("{}(a)", spelled(wide));
        define(std::format("{0} {1}(inout {0} a, {2} b) {{ a = {0}({3}); return a; }} ", spelled(l.type), name, spelled(wide),
                           rem ? remainder(a, base) : std::format("{} {} b", a, op)));
        asCall(l, at, r, name);
    }

    Expr ternary()
    {
        Expr c = binary(0);
        const std::size_t question = m_at;
        if (!take("?")) return c;
        Expr a = assignment();
        const std::size_t colon = expect(":");
        Expr b = assignment();
        if (!a.type.alike(b.type) || !c.type.scalar()) {
            if (!a.type.number() || !b.type.number() || !c.type.number()) {
                fail(std::format("chooses between a {} and a {} by a {}", spelled(a.type), spelled(b.type), spelled(c.type)));
            }
            together(a, b);
            std::uint8_t rows = std::max(a.type.value.rows, b.type.value.rows);
            // A vector of truths chooses component by component.
            if (const std::uint8_t tests = c.type.value.rows; tests > 1) {
                if (rows != 1 && rows != tests) fail(std::format("chooses {} components by {}", rows, tests));
                rows = tests;
            }
            convert(a, number(a.type.value.base, rows));
            convert(b, number(b.type.value.base, rows));
        }
        Expr out{a.type, c.first, b.last, a.constant && b.constant && c.constant};
        if (c.type.scalar()) {
            condition(c);
            return out;
        }
        convertBase(c, Base::Bool);
        define(std::format("{0} wpx_select({1} c, {0} a, {0} b) {{ return mix(b, a, c); }} ", spelled(a.type), spelled(c.type)));
        before(c.first, "wpx_select(");
        replace(question, ",");
        replace(colon, ",");
        after(b.last, ")");
        out.constant = false;
        return out;
    }

    Expr binary(int level)
    {
        Expr l = unary();
        for (int p = precedence(word()); p >= level; p = precedence(word())) {
            const std::size_t op = m_at++;
            link(m_operators);
            Expr r = binary(p + 1);
            l = combine(l, op, r);
        }
        return l;
    }

    // Written as a call of `function`, the operator its comma.
    void asCall(const Expr& l, std::size_t op, const Expr& r, const std::string& function)
    {
        before(l.first, function + "(");
        replace(op, ",");
        after(r.last, ")");
    }

    Expr combine(Expr l, std::size_t at, Expr r)
    {
        const std::string_view op = word(at);
        const auto refuse = [&, left = l.type, right = r.type] { refuseOperands(op, left, right); };
        const auto made = [&](const Type& type) { return Expr{type, l.first, r.last, l.constant && r.constant}; };
        if (op == "&&" || op == "||" || op == "^^") {
            const bool vectors = l.type.number() && r.type.number() && !(l.type.scalar() && r.type.scalar());
            if (!vectors || op == "^^") {
                condition(l);
                condition(r);
                return made(number(Base::Bool));
            }
            // HLSL joins vectors component by component, working both sides out.
            convertBase(l, Base::Bool);
            convertBase(r, Base::Bool);
            together(l, r);
            const Type truths = number(Base::Bool, std::max(l.type.value.rows, r.type.value.rows));
            convert(l, truths);
            convert(r, truths);
            const std::string_view joined = op == "&&" ? "and" : "or";
            define(std::format("{0} wpx_{1}({0} a, {0} b) {{ return {0}({2}(a) {3} {2}(b)); }} ", spelled(truths), joined,
                               spelled(number(Base::UInt, truths.value.rows)), op.substr(1)));
            asCall(l, at, r, std::format("wpx_{}", joined));
            Expr out = made(truths);
            out.constant = false;
            return out;
        }
        if (l.type.matrix() || r.type.matrix()) return made(combineMatrix(l, op, r));
        if (!l.type.number() || !r.type.number()) refuse();
        const bool same = op == "==" || op == "!=";
        if (same || op == "<" || op == ">" || op == "<=" || op == ">=") {
            if (!same || l.type.value.base != Base::Bool || r.type.value.base != Base::Bool) {
                countable(l);
                countable(r);
            }
            together(l, r);
            const std::uint8_t rows = std::max(l.type.value.rows, r.type.value.rows);
            const Type truths = number(Base::Bool, rows);
            if (rows == 1) return made(truths);
            // HLSL compares vectors component by component.
            const Type vectors = number(l.type.value.base, rows);
            convert(l, vectors);
            convert(r, vectors);
            asCall(l, at, r, op == "==" ? "equal" : op == "!=" ? "notEqual" : op == "<" ? "lessThan" : op == ">" ? "greaterThan"
                             : op == "<=" ? "lessThanEqual" : "greaterThanEqual");
            return made(truths);
        }
        countable(l);
        countable(r);
        const bool shift = op == "<<" || op == ">>";
        const bool whole = common(l.type.value.base, r.type.value.base) != Base::Float;
        if ((shift || op == "|" || op == "&" || op == "^") && !whole) refuse();
        if (shift) {
            // The shifted number keeps its own base.
            const std::uint8_t n = l.type.value.rows;
            const std::uint8_t m = r.type.value.rows;
            const std::uint8_t rows = n == 1 ? m : m == 1 ? n : std::min(n, m);
            convert(l, number(l.type.value.base, rows));
            if (m > rows) convert(r, number(r.type.value.base, rows));
            return made(l.type);
        }
        together(l, r);
        const Type type = number(l.type.value.base, std::max(l.type.value.rows, r.type.value.rows));
        // Two constants stay an expression GLSL can size an array by.
        if (op == "%" && type.value.base != Base::UInt && (!whole || !l.constant || !r.constant)) {
            convert(l, type);
            convert(r, type);
            define(std::format("{0} wpx_remainder({0} a, {0} b) {{ return {1}; }} ", spelled(type), remainder("a", type.value.base)));
            asCall(l, at, r, "wpx_remainder");
            Expr out = made(type);
            out.constant = false;
            return out;
        }
        return made(type);
    }

    // `*` is the matrix product, as GLSL's and as the dialect's mul(), which is written with it. Its
    // two sides are cut to the length they share, as HLSL's mul() cuts them.
    Type combineMatrix(Expr& l, std::string_view op, Expr& r)
    {
        const auto refuse = [&] { refuseOperands(op, l.type, r.type); };
        const bool arithmetic = op == "+" || op == "-" || op == "/" || op == "*";
        if (!arithmetic) refuse();
        const GlslType a = l.type.value;
        const GlslType b = r.type.value;
        if (l.type.matrix() && r.type.matrix()) {
            if (op != "*") {
                if (l.type != r.type) refuse();
                return l.type;
            }
            const std::uint8_t shared = std::min(a.columns, b.rows);
            convert(l, matrix(shared, a.rows));
            convert(r, matrix(b.columns, shared));
            return matrix(b.columns, a.rows);
        }
        const bool left = l.type.matrix();
        Expr& other = left ? r : l;
        if (!other.type.number()) refuse();
        if (other.type.scalar()) {
            convert(other, number(Base::Float));
            return left ? l.type : r.type;
        }
        if (op != "*") refuse();
        const std::uint8_t shared = std::min(left ? a.columns : a.rows, b.rows);
        convert(l, left ? matrix(shared, a.rows) : number(Base::Float, shared));
        convert(r, left ? number(Base::Float, shared) : matrix(b.columns, shared));
        return number(Base::Float, left ? a.rows : b.columns);
    }

    // `++` or `--`.
    void step(Expr& e, std::string_view op)
    {
        if (!e.type.matrix() && (!e.type.number() || e.type.value.base == Base::Bool)) fail(std::format("applies {} to a {}", op, spelled(e.type)));
        write(e);
    }

    Expr unary()
    {
        const Nested nested(*this);
        const std::string_view op = word();
        const std::size_t at = m_at;
        if (op == "-" || op == "+" || op == "!" || op == "~" || op == "++" || op == "--") {
            ++m_at;
            Expr e = unary();
            const auto refuse = [&] { fail(std::format("applies {} to a {}", op, spelled(e.type))); };
            if (op == "!") {
                if (!e.type.number()) refuse();
                convertBase(e, Base::Bool);
                if (!e.type.scalar()) {
                    replace(at, "not(");
                    after(e.last, ")");
                }
            } else if (op == "~") {
                if (!e.type.number() || (e.type.value.base != Base::Int && e.type.value.base != Base::UInt)) refuse();
            } else if (op == "++" || op == "--") {
                step(e, op);
                return {e.type, at, e.last};
            } else {
                if (!e.type.matrix() && !e.type.number()) refuse();
                countable(e);
            }
            return {e.type, at, e.last, e.constant};
        }
        if (op == "(" && word(m_at + 2) == ")") {
            if (const auto type = typeAt(m_at + 1)) {
                for (std::size_t i = at; i < at + 3; ++i) replace(i, "");
                m_at += 3;
                Expr e = unary();
                convert(e, *type);
                // A cast to its own type leaves the variable itself, which may be written to.
                return {e.type, at, e.last, e.constant, e.root};
            }
        }
        return postfix();
    }

    Expr postfix()
    {
        Expr e = primary();
        for (;; link(m_operators)) {
            if (take("[")) {
                Expr k = assignment();
                if (!k.type.scalar()) fail(std::format("indexes by a {}", spelled(k.type)));
                if (k.type.value.base != Base::UInt) convert(k, number(Base::Int));
                if (e.type.array) {
                    e.type.array.reset();
                } else if (e.type.matrix()) {
                    e.type = number(Base::Float, e.type.value.rows);
                } else if (e.type.number() && !e.type.scalar()) {
                    e.type = number(e.type.value.base);
                } else {
                    fail(std::format("indexes a {}", spelled(e.type)));
                }
                e.last = expect("]");
                e.constant = e.constant && k.constant;
            } else if (take(".")) {
                member(e);
            } else if (word() == "++" || word() == "--") {
                step(e, word());
                e = {e.type, e.first, m_at++};
            } else {
                return e;
            }
        }
    }

    // The part of `e` after the '.' just taken.
    void member(Expr& e)
    {
        const std::size_t dot = m_at - 1;
        const std::size_t at = expectName();
        const std::string_view name = word(at);
        e.last = at;
        if (e.type.array) {
            if (name != "length") fail("takes a part of an array");
            expect("(");
            e = {number(Base::Int), e.first, expect(")"), true};
            return;
        }
        if (e.type.kind == Type::Kind::Struct) {
            const auto& members = m_structs[e.type.index];
            const auto found = std::ranges::find(members, name, &std::pair<std::string_view, Type>::first);
            if (found == members.end()) fail(std::format("reads a member {} its structure lacks", name));
            e.type = found->second;
            return;
        }
        if (!e.type.number() || name.size() > 4) fail(std::format("takes .{} of a {}", name.substr(0, kMaxShownText), spelled(e.type)));
        for (const char c : name) {
            std::size_t place = 4;
            for (std::string_view set : {"xyzw", "rgba", "stpq"}) place = std::min(place, std::min<std::size_t>(set.find(c), 4));
            if (place >= e.type.value.rows) fail(std::format("takes .{} of a {}", name, spelled(e.type)));
        }
        const Type part = number(e.type.value.base, std::uint8_t(name.size()));
        // GLSL takes no component of a single number.
        if (e.type.scalar()) {
            const bool spread = !part.scalar();
            if (spread) before(e.first, spelled(part) + "(");
            replace(dot, spread ? ")" : "");
            replace(at, "");
            if (spread) e.root = nullptr;
        }
        e.type = part;
    }

    Expr primary()
    {
        const std::size_t at = m_at;
        if (at >= m_tokens.size()) fail("ends early");
        if (m_tokens[at].kind == Token::Kind::Number) {
            ++m_at;
            return {number(numberBase(at)), at, at, true};
        }
        if (take("(")) {
            Expr e = sequence();
            e.first = at;
            e.last = expect(")");
            return e;
        }
        if (!identifier(at)) fail("has no value where one belongs");
        const std::string_view name = word(at);
        if (name == "true" || name == "false") {
            ++m_at;
            return {number(Base::Bool), at, at, true};
        }
        if (word(at + 1) == "(" && m_functions.contains(name)) return call();
        if (const auto type = typeAt(at)) {
            ++m_at;
            return construct(at, *type);
        }
        if (word(at + 1) == "(") return call();
        Variable* variable = lookup(name);
        if (variable == nullptr) fail(std::format("uses {}, which nothing declares", name.substr(0, kMaxShownText)));
        ++m_at;
        m_varies = m_varies || (!variable->constant && variable->fixed == Fixed::No);
        return {variable->type, at, at, variable->constant, variable};
    }

    Base numberBase(std::size_t at)
    {
        std::string_view s = word(at);
        const auto digits = [](std::string_view t) { return !t.empty() && std::ranges::all_of(t, [](char c) { return c >= '0' && c <= '9'; }); };
        const bool isUnsigned = s.ends_with('u') || s.ends_with('U');
        const std::string_view plain = isUnsigned ? s.substr(0, s.size() - 1) : s;
        const bool hexadecimal = (plain.starts_with("0x") || plain.starts_with("0X")) && plain.size() > 2 &&
                                 std::ranges::all_of(plain.substr(2), [](char c) {
                                     return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                                 });
        if (digits(plain) || hexadecimal) return isUnsigned ? Base::UInt : Base::Int;
        if (s.ends_with('f') || s.ends_with('F')) s.remove_suffix(1);
        // Its exact form is GLSL's to judge.
        const bool fraction = s.find_first_of(".eE") != std::string_view::npos && s.find_first_not_of("0123456789.eE+-") == std::string_view::npos;
        if (!fraction) fail(std::format("has the number {}", word(at).substr(0, kMaxShownText)));
        return Base::Float;
    }

    std::vector<Expr> arguments()
    {
        std::vector<Expr> out;
        expect("(");
        if (word() == "void" && word(m_at + 1) == ")") ++m_at;
        if (take(")")) return out;
        do {
            out.push_back(assignment());
        } while (take(","));
        expect(")");
        return out;
    }

    // The type at `at`, just taken, used as a function.
    Expr construct(std::size_t at, Type type)
    {
        spellType(at, type);
        if (word() == "[") type.array = arraySize();
        Type element = type;
        element.array.reset();
        std::vector<Expr> given = arguments();
        Expr out{type, at, m_at - 1, true};
        for (const Expr& e : given) out.constant = out.constant && e.constant;
        const auto refuse = [&] { fail(std::format("makes a {} of {} values that do not fill it", spelled(type), given.size())); };
        if (given.empty()) refuse();
        if (type.array) {
            for (Expr& e : given) convert(e, element);
            return out;
        }
        if (type.kind == Type::Kind::Struct) {
            const auto& members = m_structs[type.index];
            if (members.size() != given.size()) refuse();
            for (std::size_t i = 0; i < given.size(); ++i) convert(given[i], members[i].second);
            return out;
        }
        const GlslType& value = type.value;
        if (given.size() == 1 && given[0].type.matrix()) {
            if (!type.matrix() || given[0].type.value.columns < value.columns || given[0].type.value.rows < value.rows) refuse();
            return out;
        }
        std::size_t held = 0;
        for (const Expr& e : given) {
            if (!e.type.number()) refuse();
            held += e.type.value.rows;
        }
        if (type.kind != Type::Kind::Number && type.kind != Type::Kind::Matrix) refuse();
        // One number fills a vector, and a matrix's diagonal.
        if (given.size() == 1 && held == 1) return out;
        const std::size_t wanted = std::size_t(value.columns) * value.rows;
        if (type.matrix() ? held != wanted : held < wanted) refuse();
        return out;
    }

    Expr call()
    {
        const std::size_t at = m_at++;
        const std::string_view name = word(at);
        std::vector<Expr> given = arguments();
        Expr out{{}, at, m_at - 1};
        const BuiltIn* builtIn = nullptr;
        for (const BuiltIn& b : kBuiltIns) {
            if (b.name != name || b.parameters.size() != given.size()) continue;
            const auto sampler = samplerOf(b.parameters[0]);
            if (sampler && given[0].type != letterType(b.parameters[0], Base::Float, 1)) continue;
            builtIn = &b;
            break;
        }
        const Special special = builtIn != nullptr ? Special::None : specialOf(name, given);
        // A built-in wins over the shader's own function of its name where that would need a length or a
        // fraction changed.
        if (const Function* own = overload(name, given, builtIn != nullptr || special != Special::None)) {
            nameOwn(at);
            // It may read anything.
            m_varies = true;
            for (std::size_t i = 0; i < given.size(); ++i) {
                if (own->parameters[i].out) write(given[i]);
                convert(given[i], own->parameters[i].type);
            }
            out.type = own->result;
            return out;
        }
        if (builtIn != nullptr) {
            builtInCall(*builtIn, at, given, out);
            return out;
        }
        switch (special) {
        case Special::None: {
            std::string types;
            for (std::size_t i = 0; i < std::min<std::size_t>(given.size(), 8); ++i) types += (i == 0 ? "" : ", ") + spelled(given[i].type);
            fail(std::format("calls {}({}), which the shader does not define and this player does not know",
                             name.substr(0, kMaxShownText), types));
        }
        case Special::AnyAll:
            // HLSL's take a single number too.
            if (given[0].type.scalar()) {
                replace(at, "bool");
            } else {
                convertBase(given[0], Base::Bool);
            }
            out.type = number(Base::Bool);
            break;
        case Special::Not:
            convertBase(given[0], Base::Bool);
            out.type = given[0].type;
            break;
        case Special::Transpose:
            out.type = matrix(given[0].type.value.rows, given[0].type.value.columns);
            break;
        case Special::Determinant:
            out.type = number(Base::Float);
            break;
        case Special::SameMatrix:
            out.type = given[0].type;
            break;
        case Special::OuterProduct:
            for (Expr& e : given) convertBase(e, Base::Float);
            out.type = matrix(given[1].type.value.rows, given[0].type.value.rows);
            break;
        case Special::CastI:
            replace(at, "int");
            out.type = number(Base::Int);
            out.constant = given[0].constant;
            break;
        case Special::SinCos:
            convert(given[0], given[1].type);
            write(given[1]);
            write(given[2]);
            replace(at, "wpx_sincos");
            define(std::format("void wpx_sincos({0} x, out {0} s, out {0} c) {{ s = sin(x); c = cos(x); }} ", spelled(given[1].type)));
            break;
        case Special::Modf:
            convert(given[0], given[1].type);
            write(given[1]);
            out.type = given[1].type;
            break;
        case Special::Frexp: {
            const std::uint8_t rows = given[1].type.value.rows;
            out.type = number(Base::Float, rows);
            convert(given[0], out.type);
            write(given[1]);
            if (given[1].type.value.base == Base::Int) break;
            // HLSL's exponent is a fraction, GLSL's a whole number.
            replace(at, "wpx_frexp");
            define(std::format("{0} wpx_frexp({0} x, out {0} e) {{ {1} i; {0} m = frexp(x, i); e = {0}(i); return m; }} ",
                               spelled(out.type), spelled(number(Base::Int, rows))));
            break;
        }
        }
        return out;
    }

    // The functions of kSpecialNames, by what a call of one needs.
    enum class Special : std::uint8_t {
        None,
        AnyAll,
        Not,
        Transpose,
        Determinant,
        SameMatrix,
        OuterProduct,
        CastI,
        SinCos,
        Modf,
        Frexp,
    };
    // Only where the arguments are ones it takes.
    static Special specialOf(std::string_view name, std::span<const Expr> given)
    {
        if (std::ranges::find(kSpecialNames, name) == std::end(kSpecialNames)) return Special::None;
        const auto all = [&](std::size_t count, bool (Type::*is)() const) {
            return given.size() == count && std::ranges::all_of(given, [&](const Expr& e) { return (e.type.*is)(); });
        };
        const auto base = [&](std::size_t i) { return given[i].type.value.base; };
        if ((name == "any" || name == "all") && all(1, &Type::number)) return Special::AnyAll;
        if (name == "not" && all(1, &Type::number) && !given[0].type.scalar()) return Special::Not;
        if (name == "transpose" && all(1, &Type::matrix)) return Special::Transpose;
        if (name == "determinant" && all(1, &Type::matrix)) return Special::Determinant;
        if (name == "inverse" && all(1, &Type::matrix)) return Special::SameMatrix;
        if (name == "matrixCompMult" && all(2, &Type::matrix) && given[0].type == given[1].type) return Special::SameMatrix;
        if (name == "outerProduct" && all(2, &Type::number) && !given[0].type.scalar() && !given[1].type.scalar()) return Special::OuterProduct;
        if (name == "CASTI" && all(1, &Type::number)) return Special::CastI;
        if (name == "sincos" && all(3, &Type::number) && given[1].type == given[2].type && base(1) == Base::Float) return Special::SinCos;
        if (name == "modf" && all(2, &Type::number) && base(1) == Base::Float) return Special::Modf;
        if (name == "frexp" && all(2, &Type::number) && (base(1) == Base::Float || base(1) == Base::Int)) return Special::Frexp;
        return Special::None;
    }

    // The shader's own function a call means, or nothing. `exactLengths`: only one whose arguments
    // need no more than a whole number made another kind of number.
    const Function* overload(std::string_view name, std::span<const Expr> given, bool exactLengths)
    {
        const auto known = m_functions.find(name);
        if (known == m_functions.end()) return nullptr;
        // How far an argument is from a parameter, in HLSL's order of preference; nothing when it cannot go there.
        const auto distance = [](const Expr& e, const Parameter& p) -> std::optional<int> {
            if (e.type.alike(p.type)) {
                if (!e.type.array) return 0;
                // With either size not known it may be this one: further than one that surely is.
                if (*e.type.array == 0 || *p.type.array == 0) return 1;
                return e.type == p.type ? std::optional(0) : std::nullopt;
            }
            if (p.out) return std::nullopt;
            const GlslType& from = e.type.value;
            const GlslType& to = p.type.value;
            if (e.type.matrix() && p.type.matrix()) {
                return from.columns >= to.columns && from.rows >= to.rows ? std::optional(4) : std::nullopt;
            }
            if (!e.type.number() || !p.type.number()) return std::nullopt;
            if (from.rows == to.rows) return from.base != Base::Float && common(from.base, to.base) == to.base ? 1 : 2;
            if (from.rows == 1) return 3;
            return from.rows > to.rows ? std::optional(4) : std::nullopt;
        };
        std::vector<std::pair<const Function*, std::vector<int>>> fitting;
        for (const Function& f : known->second) {
            if (f.parameters.size() != given.size()) continue;
            std::vector<int> steps;
            for (std::size_t i = 0; i < given.size(); ++i) {
                const auto d = distance(given[i], f.parameters[i]);
                if (!d || (exactLengths && *d > 1)) break;
                steps.push_back(*d);
            }
            if (steps.size() == given.size()) fitting.emplace_back(&f, std::move(steps));
        }
        if (fitting.empty()) return nullptr;
        // At least as close as every other in every argument; anything less clear is not guessed at.
        const auto closer = [](const std::vector<int>& a, const std::vector<int>& b) { return std::ranges::equal(a, b, std::less_equal<>()); };
        const auto* best = &fitting[0];
        for (const auto& f : fitting) {
            if (closer(f.second, best->second)) best = &f;
        }
        for (const auto& f : fitting) {
            if (&f != best && (!closer(best->second, f.second) || f.second == best->second)) {
                fail(std::format("calls {} in a way that fits more than one definition", name.substr(0, kMaxShownText)));
            }
        }
        return best->first;
    }

    // Gives the call `out` its type and whether it is a constant.
    void builtInCall(const BuiltIn& f, std::size_t at, std::vector<Expr>& given, Expr& out)
    {
        std::uint8_t rows = 1;
        std::optional<Base> base;
        for (std::size_t i = 0; i < given.size(); ++i) {
            if (samplerOf(f.parameters[i])) continue;
            countable(given[i]);
            if (!given[i].type.number()) fail(std::format("calls {} with a {}", f.name, spelled(given[i].type)));
            if (!perComponent(f.parameters[i])) continue;
            const GlslType& value = given[i].type.value;
            if (value.rows > 1) rows = rows == 1 ? value.rows : std::min(rows, value.rows);
            base = base ? common(*base, value.base) : value.base;
        }
        const Base vectors = base.value_or(Base::Float);
        for (std::size_t i = 0; i < given.size(); ++i) convert(given[i], letterType(f.parameters[i], vectors, rows));
        const Type result = letterType(f.result, vectors, rows);
        out.constant = f.constant && std::ranges::all_of(given, &Expr::constant);
        if (!f.body.empty()) {
            std::string body(f.body);
            for (std::size_t t = 0; (t = body.find('T', t)) != std::string::npos;) {
                body.replace(t, 1, spelled(result));
                t += 1;
            }
            define(body);
            replace(at, std::format("wpx_{}", f.name));
        } else if (f.name == "sign" && vectors != Base::Int) {
            // HLSL's gives whole numbers, so its half is 0. GLSL's takes an unsigned number as a fraction.
            wrap(out, spelled(result));
        } else if (f.name == "abs" && vectors == Base::UInt) {
            // GLSL has none: the number itself.
            replace(at, spelled(result));
        } else if (f.name == "dot" && vectors != Base::Float) {
            // GLSL's gives a fraction, HLSL's a whole number.
            std::string sum = rows == 1 ? "a * b" : "a.x * b.x";
            for (std::size_t i = 1; i < rows; ++i) sum += std::format(" + a.{0} * b.{0}", "xyzw"[i]);
            define(std::format("{0} wpx_dot({1} a, {1} b) {{ return {2}; }} ", spelled(result), spelled(number(vectors, rows)), sum));
            replace(at, "wpx_dot");
            out.constant = false;
        }
        out.type = result;
    }

    // ---- names ---------------------------------------------------------------------------------

    Variable* lookup(std::string_view name)
    {
        for (auto scope = m_scopes.rbegin(); scope != m_scopes.rend(); ++scope) {
            if (const auto found = scope->find(name); found != scope->end()) return &found->second;
        }
        return nullptr;
    }
    Variable& declare(std::size_t name, Variable variable)
    {
        // A second one of its name in a scope is GLSL's to refuse.
        return m_scopes.back().insert_or_assign(word(name), std::move(variable)).first->second;
    }

    // The type the word at `at` names, unless a variable hides it.
    std::optional<Type> typeAt(std::size_t at)
    {
        if (!identifier(at)) return std::nullopt;
        const std::string_view name = word(at);
        if (name == "void") return Type{};
        if (lookup(name) != nullptr) return std::nullopt;
        if (const auto known = m_structNames.find(name); known != m_structNames.end()) return Type{Type::Kind::Struct, {}, known->second};
        const auto parsed = parseType(canonicalType(name));
        if (!parsed) return std::nullopt;
        if (!parsed->value) return Type{Type::Kind::Sampler, {}, std::size_t(parsed->sampler)};
        return Type{parsed->value->columns > 1 ? Type::Kind::Matrix : Type::Kind::Number, *parsed->value};
    }
    void spellType(std::size_t at, const Type& type)
    {
        if ((type.number() || type.matrix()) && !parseType(word(at))) replace(at, spelled(type));
    }

    // ---- statements ----------------------------------------------------------------------------

    struct Qualifiers {
        std::optional<std::size_t> constant;
        bool in = false;
        bool out = false;
        bool lasting = false;
    };
    Qualifiers qualifiers()
    {
        Qualifiers q;
        for (;; ++m_at) {
            const std::string_view w = word();
            if (w == "const") {
                q.constant = m_at;
            } else if (w == "in") {
                q.in = true;
            } else if (w == "out") {
                q.out = true;
            } else if (w == "inout") {
                q.in = q.out = true;
            } else if (w == "wpx_static" || w == "wpx_inline" || w == "wpx_precise") {
                // HLSL's, renamed as GLSL reserves them. Only `static` can change a result, and only on a
                // variable of a function, which declaration() and write() see to.
                q.lasting = q.lasting || w == "wpx_static";
                replace(m_at, "");
            } else if (!qualifies(w)) {
                return q;
            }
        }
    }
    static bool qualifies(std::string_view w)
    {
        for (std::string_view known : {"const", "in", "out", "inout", "uniform", "flat", "smooth", "noperspective", "centroid", "invariant",
                                       "wpx_static", "wpx_inline", "wpx_precise"}) {
            if (w == known) return true;
        }
        return isPrecision(w);
    }

    Type takeType()
    {
        const auto type = typeAt(m_at);
        if (!type) fail("has no type this player reads");
        spellType(m_at, *type);
        ++m_at;
        return *type;
    }

    // What the tokens from `first` up to `last` are when that is one decimal numeral or one constant's
    // name, in brackets or not; 0, not known, for any other expression.
    std::size_t wholeNumber(std::size_t first, std::size_t last)
    {
        for (; last - first > 2 && word(first) == "(" && word(last - 1) == ")"; --last) ++first;
        if (last - first != 1) return 0;
        if (identifier(first)) {
            const Variable* constant = lookup(word(first));
            return constant == nullptr ? 0 : constant->whole;
        }
        std::string_view s = word(first);
        // An octal one.
        if (s.starts_with('0')) return 0;
        if (s.ends_with('u') || s.ends_with('U')) s.remove_suffix(1);
        std::size_t value = 0;
        const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value);
        return error == std::errc() && end == s.data() + s.size() ? value : 0;
    }

    // The size, 0 when it is left out or not known here.
    std::size_t arraySize()
    {
        expect("[");
        if (take("]")) return 0;
        const std::size_t first = m_at;
        const Expr size = assignment();
        if (!size.type.scalar() || (size.type.value.base != Base::Int && size.type.value.base != Base::UInt)) fail("sizes an array by a fraction");
        return wholeNumber(first, expect("]"));
    }
    void arraySuffix(Type& type)
    {
        if (word() != "[") return;
        if (type.array) fail("has an array of arrays");
        m_operators = 0;
        type.array = arraySize();
    }

    // `{a, {b, c}}` as a declared value of `type`: HLSL runs the braces together and fills the type's
    // elements in turn. Whether every value in it is a constant.
    bool braces(const Type& type)
    {
        Type element = type;
        element.array.reset();
        if (!element.number()) fail(std::format("gives a {} a list in braces", spelled(type)));
        // Written as one constructor, so counted as one expression.
        m_operators = 0;
        const std::string made = spelled(element);
        replace(m_at, type.array ? made + "[](" : made + "(");
        ++m_at;
        bool constant = true;
        std::size_t elements = 0;
        std::size_t filled = 0;
        std::size_t start = 0;
        for (int depth = 1; depth > 0;) {
            if (word() == "{") {
                replace(m_at++, "");
                ++depth;
                continue;
            }
            Expr e = assignment();
            if (!e.type.number()) fail(std::format("has a {} in a list in braces", spelled(e.type)));
            constant = constant && e.constant;
            if (filled == 0) start = e.first;
            filled += e.type.value.rows;
            if (filled > element.value.rows) fail("has a list in braces whose values straddle its elements");
            if (filled == element.value.rows) {
                filled = 0;
                ++elements;
                if (type.array && start != e.first) {
                    before(start, made + "(");
                    after(e.last, ")");
                } else if (type.array) {
                    convert(e, element);
                }
            }
            while (depth > 0) {
                const std::size_t comma = m_at;
                const bool separated = take(",");
                if (word() != "}") break;
                // A comma before a closing brace separates nothing.
                if (separated) replace(comma, "");
                --depth;
                replace(m_at++, depth == 0 ? ")" : "");
            }
            if (depth > 0 && word(m_at - 1) != ",") fail("has a list in braces this player does not read");
        }
        if (filled != 0 || elements == 0 || (!type.array && elements != 1)) fail("has a list in braces that does not fill its type");
        return constant;
    }

    enum class Place : std::uint8_t { File, ParameterBlock, Function };

    // `const vec2 a = b, c[2] = {...};`, its ';' included.
    void declaration(Place place)
    {
        const bool atFileScope = place == Place::File;
        const Qualifiers q = qualifiers();
        Type base = takeType();
        if (base.kind == Type::Kind::Void) fail("declares a void");
        arraySuffix(base);
        std::vector<Variable*> made;
        bool constant = true;
        for (;;) {
            const std::size_t name = expectName();
            Variable variable{base};
            arraySuffix(variable.type);
            bool known = false;
            // Without a value HLSL starts it at zero, GLSL anywhere.
            m_varies = word() != "=";
            if (take("=")) {
                if (word() == "{") {
                    known = braces(variable.type);
                } else {
                    const std::size_t first = m_at;
                    Expr e = whole();
                    convert(e, variable.type);
                    known = e.constant;
                    const bool sizes = variable.type.scalar() && (variable.type.value.base == Base::Int || variable.type.value.base == Base::UInt);
                    if (q.constant && sizes) variable.whole = wholeNumber(first, m_at);
                }
            }
            constant = constant && known;
            variable.constant = q.constant && known;
            // GLSL takes a sampler only as a uniform or a function's parameter.
            if (place == Place::ParameterBlock || base.kind == Type::Kind::Sampler) variable.fixed = Fixed::Uniform;
            if (place == Place::Function && q.lasting) {
                // HLSL gives it its value once, for all calls: giving it again at each must change nothing.
                if (!known && m_varies) refuseLasting();
                variable.fixed = q.constant ? Fixed::Const : Fixed::Static;
            }
            if (atFileScope && q.in) variable.input = {name, m_at};
            made.push_back(&declare(name, std::move(variable)));
            if (!take(",")) break;
        }
        expect(";");
        // HLSL works such a constant out when the shader runs; GLSL takes none at file scope.
        if (atFileScope && q.constant && !constant) {
            replace(*q.constant, "");
            for (Variable* variable : made) {
                variable->constant = false;
                variable->fixed = Fixed::Const;
            }
        }
    }

    // Past the type at `at` and the array size after it, if any.
    std::size_t afterType(std::size_t at) const
    {
        if (word(++at) != "[") return at;
        while (at < m_tokens.size() && word(at) != "]" && word(at) != ";") ++at;
        return at + 1;
    }

    bool declares()
    {
        // A variable may be named as one of HLSL's qualifiers; no word follows it.
        if (qualifies(word()) && identifier(m_at + 1)) return true;
        return typeAt(m_at) && identifier(afterType(m_at));
    }

    // A declaration or an expression, its ';' included.
    void simple()
    {
        if (take(";")) return;
        if (declares()) {
            declaration(Place::Function);
            return;
        }
        wholeList();
        expect(";");
    }

    void test()
    {
        expect("(");
        Expr e = whole();
        condition(e);
        expect(")");
    }

    void scoped()
    {
        m_scopes.emplace_back();
        statement();
        m_scopes.pop_back();
    }

    void block()
    {
        expect("{");
        m_scopes.emplace_back();
        while (!take("}")) {
            if (m_at >= m_tokens.size()) fail("never closes a brace");
            statement();
        }
        m_scopes.pop_back();
    }

    void statement()
    {
        const Nested nested(*this);
        const std::string_view w = word();
        if (w == "{") return block();
        if (w == "[") return attribute();
        if (take("if")) {
            // Counted along the way down to here: a chain in a branch of another is deeper still.
            const int outer = m_branches;
            for (;;) {
                test();
                scoped();
                if (!take("else")) break;
                link(m_branches);
                if (!take("if")) {
                    scoped();
                    break;
                }
            }
            m_branches = outer;
            return;
        }
        if (take("while")) {
            test();
            return scoped();
        }
        if (take("do")) {
            scoped();
            expect("while");
            test();
            expect(";");
            return;
        }
        if (take("for")) {
            expect("(");
            m_scopes.emplace_back();
            simple();
            if (word() != ";") {
                Expr e = whole();
                condition(e);
            }
            expect(";");
            if (word() != ")") wholeList();
            expect(")");
            scoped();
            m_scopes.pop_back();
            return;
        }
        if (take("return")) {
            if (take(";")) return;
            Expr e = whole();
            convert(e, m_result);
            expect(";");
            return;
        }
        if (take("break") || take("continue") || take("discard")) {
            expect(";");
            return;
        }
        if (take("switch")) {
            expect("(");
            const Expr e = whole();
            if (!e.type.scalar() || (e.type.value.base != Base::Int && e.type.value.base != Base::UInt)) fail("switches on a fraction");
            expect(")");
            return block();
        }
        if (take("case")) {
            whole();
            expect(":");
            return;
        }
        if (take("default")) {
            expect(":");
            return;
        }
        simple();
    }

    // `[unroll]` and the like before a statement: hints to HLSL's compiler that change no result.
    void attribute()
    {
        const std::size_t start = m_at;
        expect("[");
        const std::string_view name = word(expectName());
        if (name != "unroll" && name != "loop" && name != "branch" && name != "flatten") fail("has an attribute this player does not read");
        if (take("(")) {
            ++m_at;
            expect(")");
        }
        expect("]");
        for (std::size_t i = start; i < m_at; ++i) replace(i, "");
        statement();
    }

    // ---- file scope ----------------------------------------------------------------------------

    void global()
    {
        if (take(";")) return;
        if (take("precision")) {
            while (!take(";")) {
                if (m_at++ >= m_tokens.size()) fail("ends early");
            }
            return;
        }
        if (word() == "struct") return structure();
        layout();
        std::size_t at = m_at;
        while (qualifies(word(at))) ++at;
        if (word(at + 1) == "{") return parameterBlock();
        if (typeAt(at)) {
            const std::size_t name = afterType(at);
            if (identifier(name) && word(name + 1) == "(") return function();
        }
        declaration(Place::File);
    }

    void layout()
    {
        if (!take("layout")) return;
        expect("(");
        while (!take(")")) {
            if (m_at++ >= m_tokens.size()) fail("ends early");
        }
    }

    // The one the translation makes; GLSL keeps its members from being written.
    void parameterBlock()
    {
        qualifiers();
        expectName();
        expect("{");
        while (!take("}")) {
            layout();
            declaration(Place::ParameterBlock);
        }
        expect(";");
    }

    void structure()
    {
        expect("struct");
        const std::size_t name = expectName();
        std::vector<std::pair<std::string_view, Type>> members;
        expect("{");
        while (!take("}")) {
            qualifiers();
            Type base = takeType();
            arraySuffix(base);
            do {
                Type type = base;
                const std::size_t member = expectName();
                arraySuffix(type);
                members.emplace_back(word(member), type);
            } while (take(","));
            expect(";");
        }
        expect(";");
        // A member is found by looking through them all.
        if (members.size() > kMaxOverloads) fail("has a structure of too many members");
        m_structs.push_back(std::move(members));
        m_structNames.insert_or_assign(word(name), m_structs.size() - 1);
    }

    void function()
    {
        qualifiers();
        Function f;
        f.result = takeType();
        arraySuffix(f.result);
        const std::size_t name = expectName();
        nameOwn(name);
        expect("(");
        std::map<std::string_view, Variable> parameters;
        if (word() == "void" && word(m_at + 1) == ")") ++m_at;
        if (!take(")")) {
            do {
                const Qualifiers q = qualifiers();
                Parameter p{takeType(), q.out};
                arraySuffix(p.type);
                std::optional<std::size_t> given;
                if (identifier(m_at)) given = m_at++;
                arraySuffix(p.type);
                if (given) parameters.insert_or_assign(word(*given), Variable{p.type});
                f.parameters.push_back(p);
            } while (take(","));
            expect(")");
        }
        auto& overloads = m_functions[word(name)];
        // Whole, as two whose sizes are not known may be two functions; GLSL refuses one written two ways.
        const bool known = std::ranges::find(overloads, f) != overloads.end();
        if (!known && overloads.size() == kMaxOverloads) fail("defines one name too many times");
        m_result = f.result;
        if (!known) overloads.push_back(std::move(f));
        if (take(";")) return;
        m_scopes.push_back(std::move(parameters));
        block();
        m_scopes.pop_back();
    }

    std::string_view m_text;
    std::vector<Token> m_tokens;
    // Opens the names nameOwn() gives; readTokens() makes it one no word of the shader's starts with.
    std::string m_own = "wpx_own";
    std::size_t m_at = 0;
    int m_nesting = 0;
    // In the whole expression being read; and the else-ifs that lead to the statement being read.
    int m_operators = 0;
    int m_branches = 0;
    // Whether the value being read for a variable may differ from one call of its function to the next.
    bool m_varies = false;

    // Innermost last; the first is the file's. A Variable keeps its place while its scope stands.
    std::vector<std::map<std::string_view, Variable>> m_scopes;
    std::map<std::string_view, std::vector<Function>> m_functions;
    std::vector<std::vector<std::pair<std::string_view, Type>>> m_structs;
    std::map<std::string_view, std::size_t> m_structNames;
    // What the function being read returns.
    Type m_result;

    std::size_t m_bytes = 0;
    std::vector<Insertion> m_before;
    std::vector<Insertion> m_after;
    std::map<std::size_t, std::string> m_replaced;
    std::set<std::string> m_defined;
    std::string m_definitions;
};

} // namespace

std::expected<std::string, std::string> writeConversions(std::string_view glsl)
{
    try {
        return Conversions(glsl).run();
    } catch (const Unread& unread) {
        return std::unexpected(unread.why);
    }
}

} // namespace wallpaperx::we
