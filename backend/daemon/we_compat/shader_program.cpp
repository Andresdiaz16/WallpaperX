// SPDX-License-Identifier: GPL-3.0-or-later

#include "shader_program.h"

#include "byte_cursor.h"

#include <bit>
#include <cmath>
#include <format>
#include <utility>

namespace wallpaperx::we {

namespace {

// Far above anything a real program declares; they bound what a decode allocates.
constexpr std::uint32_t kMaxListed = 4096;
// Why an include is unavailable: gatherProgramInput() writes a sentence around a name cut to 256.
constexpr std::size_t kMaxReasonBytes = 4096;
// Named anew with every change to the request's layout, so a compiler from another build refuses it.
constexpr std::string_view kInputMagic = "WPXSHIN3";
constexpr std::string_view kProgramMagic = "WPXSHPR1";
constexpr std::uint32_t kSpirvMagic = 0x07230203;

class Writer {
public:
    void u8(std::uint8_t v) { m_out += char(v); }
    void u32(std::uint32_t v)
    {
        for (int i = 0; i < 4; ++i) m_out += char((v >> (8 * i)) & 0xff);
    }
    void u64(std::uint64_t v)
    {
        u32(std::uint32_t(v));
        u32(std::uint32_t(v >> 32));
    }
    void text(std::string_view s)
    {
        u32(std::uint32_t(s.size()));
        m_out += s;
    }
    void raw(std::string_view s) { m_out += s; }
    std::string take() { return std::move(m_out); }

private:
    std::string m_out;
};

struct Malformed {
    std::string what;
};

class Reader {
public:
    explicit Reader(std::string_view bytes) : m_cursor(bytes) {}

    std::uint8_t u8()
    {
        const auto b = m_cursor.take(1);
        if (!b) throw Malformed{"ends early"};
        return std::uint8_t((*b)[0]);
    }
    std::uint32_t u32()
    {
        const auto v = m_cursor.u32();
        if (!v) throw Malformed{"ends early"};
        return *v;
    }
    std::uint64_t u64()
    {
        const std::uint64_t low = u32();
        return low | std::uint64_t(u32()) << 32;
    }
    std::uint32_t count(std::uint32_t limit, std::string_view what)
    {
        const std::uint32_t n = u32();
        if (n > limit) throw Malformed{std::format("lists {} {}, more than {}", n, what, limit)};
        return n;
    }
    std::string text(std::size_t limit)
    {
        const std::uint32_t n = u32();
        if (n > limit) throw Malformed{std::format("holds a text of {} bytes, more than {}", n, limit)};
        const auto bytes = m_cursor.take(n);
        if (!bytes) throw Malformed{"ends early"};
        return std::string(*bytes);
    }
    void magic(std::string_view expected)
    {
        const auto bytes = m_cursor.take(expected.size());
        if (!bytes || *bytes != expected) throw Malformed{"does not start with its magic"};
    }
    void end() const
    {
        if (!m_cursor.atEnd()) throw Malformed{"has bytes after its end"};
    }

private:
    ByteCursor m_cursor;
};

void writeType(Writer& w, const GlslType& type)
{
    w.u8(std::uint8_t(type.base));
    w.u8(type.columns);
    w.u8(type.rows);
}

// Exhaustive switches with no default, so -Werror=switch stops a new enumerator going unchecked.
bool known(GlslType::Base base)
{
    switch (base) {
    case GlslType::Base::Float:
    case GlslType::Base::Int:
    case GlslType::Base::UInt:
    case GlslType::Base::Bool: return true;
    }
    return false;
}

bool known(TextureFormat format)
{
    switch (format) {
    case TextureFormat::Rgba8:
    case TextureFormat::Rg8:
    case TextureFormat::R8:
    case TextureFormat::Bc1:
    case TextureFormat::Bc2:
    case TextureFormat::Bc3: return true;
    }
    return false;
}

bool known(Sampler::Kind kind)
{
    switch (kind) {
    case Sampler::Kind::Texture2D:
    case Sampler::Kind::Texture3D:
    case Sampler::Kind::Shadow2D: return true;
    }
    return false;
}

GlslType readType(Reader& r)
{
    GlslType type;
    type.base = GlslType::Base(r.u8());
    if (!known(type.base)) throw Malformed{"names an unknown type"};
    type.columns = r.u8();
    type.rows = r.u8();
    if (type.columns < 1 || type.columns > 4 || type.rows < 1 || type.rows > 4 ||
        (type.columns > 1 && (type.rows < 2 || type.base != GlslType::Base::Float))) {
        throw Malformed{"names an unknown type"};
    }
    return type;
}

void writeWords(Writer& w, const std::vector<std::uint32_t>& words)
{
    w.u32(std::uint32_t(words.size()));
    for (std::uint32_t word : words) w.u32(word);
}

std::vector<std::uint32_t> readSpirv(Reader& r, std::string_view stage)
{
    const std::uint32_t n = r.count(kMaxSpirvBytes / 4, "SPIR-V words");
    if (n < 5) throw Malformed{std::format("holds no {} SPIR-V module", stage)};
    std::vector<std::uint32_t> words(n);
    for (auto& word : words) word = r.u32();
    if (words[0] != kSpirvMagic) throw Malformed{std::format("holds a {} module without the SPIR-V magic number", stage)};
    return words;
}

void writeDefines(Writer& w, const std::map<std::string, std::int64_t>& defines)
{
    w.u32(std::uint32_t(defines.size()));
    for (const auto& [name, value] : defines) {
        w.text(name);
        w.u64(std::uint64_t(value));
    }
}

std::map<std::string, std::int64_t> readDefines(Reader& r)
{
    std::map<std::string, std::int64_t> out;
    const std::uint32_t n = r.count(kMaxListed, "symbols");
    for (std::uint32_t i = 0; i < n; ++i) {
        std::string name = r.text(kMaxPackageNameBytes);
        const auto value = std::int64_t(r.u64());
        if (!out.emplace(std::move(name), value).second) throw Malformed{"names a symbol twice"};
    }
    return out;
}

void writeFile(Writer& w, const ProgramInput::File& file)
{
    w.text(file.name);
    w.text(file.bytes);
}

ProgramInput::File readFile(Reader& r)
{
    ProgramInput::File file;
    file.name = r.text(kMaxPackageNameBytes);
    file.bytes = r.text(kMaxShaderFileBytes);
    return file;
}

} // namespace

std::string comboSymbol(std::string_view name)
{
    std::string out(name);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    }
    return out;
}

void addCombos(std::map<std::string, std::int64_t>& combos, const std::map<std::string, std::int64_t>& written,
               std::map<std::string, std::string>* spellings)
{
    for (bool exact : {false, true}) {
        for (const auto& [name, value] : written) {
            std::string symbol = comboSymbol(name);
            if ((symbol == name) != exact) continue;
            if (spellings && exact) {
                spellings->erase(symbol);
            } else if (spellings) {
                (*spellings)[symbol] = name;
            }
            combos[std::move(symbol)] = value;
        }
    }
}

std::uint32_t parameterBytes(const Parameter& parameter)
{
    if (parameter.arraySize > 0) return parameter.arraySize * parameter.arrayStride;
    if (parameter.type.columns > 1) return parameter.type.columns * 16u;
    return parameter.type.rows * 4u;
}

std::uint32_t std140ArrayStride(const GlslType& type) { return type.columns > 1 ? type.columns * 16u : 16u; }

const Parameter* Program::parameterFor(std::string_view material) const
{
    for (const Parameter& parameter : parameters) {
        if (!parameter.material.empty() && parameter.material == material) return &parameter;
    }
    return nullptr;
}

namespace {

// Without spellings it writes none, so a request that has none has one encoding either way.
void writeRequest(Writer& w, const ProgramRequest& request, bool withSpellings)
{
    w.text(request.shader);
    writeDefines(w, request.combos);
    w.u32(withSpellings ? std::uint32_t(request.spellings.size()) : 0);
    if (withSpellings) {
        for (const auto& [key, spelling] : request.spellings) {
            w.text(key);
            w.text(spelling);
        }
    }
    for (bool bound : request.boundTextures) w.u8(bound ? 1 : 0);
    w.u8(request.symbols.blendMode ? 1 : 0);
    w.u64(std::uint64_t(request.symbols.blendMode.value_or(0)));
    for (const auto& format : request.symbols.textureFormats) w.u8(format ? std::uint8_t(1 + int(*format)) : 0);
    w.u8(request.symbols.hdr ? 1 : 0);
    w.u8(request.symbols.spriteSheet ? 1 : 0);
    w.u8(request.symbols.fragmentAsHlsl ? 1 : 0);
}

std::string writeInput(const ProgramInput& input, bool withSpellings)
{
    Writer w;
    w.raw(kInputMagic);
    writeRequest(w, input.request, withSpellings);
    writeFile(w, input.vertex);
    writeFile(w, input.fragment);
    w.u32(std::uint32_t(input.includes.size()));
    for (const auto& file : input.includes) writeFile(w, file);
    w.u32(std::uint32_t(input.unavailable.size()));
    for (const auto& [name, reason] : input.unavailable) {
        w.text(name);
        w.text(reason);
    }
    return w.take();
}

} // namespace

std::string encodeInput(const ProgramInput& input) { return writeInput(input, true); }

std::string inputIdentity(const ProgramInput& input) { return writeInput(input, false); }

std::string requestIdentity(const ProgramRequest& request)
{
    Writer w;
    writeRequest(w, request, false);
    return w.take();
}

std::expected<ProgramInput, std::string> decodeInput(std::string_view bytes)
{
    try {
        Reader r(bytes);
        r.magic(kInputMagic);
        ProgramInput input;
        ProgramRequest& request = input.request;
        request.shader = r.text(kMaxPackageNameBytes);
        request.combos = readDefines(r);
        const std::uint32_t spellings = r.count(kMaxListed, "combo spellings");
        for (std::uint32_t i = 0; i < spellings; ++i) {
            std::string key = r.text(kMaxPackageNameBytes);
            std::string spelling = r.text(kMaxPackageNameBytes);
            if (!request.combos.contains(key) || comboSymbol(spelling) != key || spelling == key) {
                throw Malformed{"spells a combo it does not hold"};
            }
            if (!request.spellings.emplace(std::move(key), std::move(spelling)).second) throw Malformed{"spells a combo twice"};
        }
        for (bool& bound : request.boundTextures) bound = r.u8() != 0;
        const bool layerBlend = r.u8() != 0;
        const auto blend = std::int64_t(r.u64());
        request.symbols.blendMode = layerBlend ? std::optional(blend) : std::nullopt;
        for (auto& format : request.symbols.textureFormats) {
            const std::uint8_t v = r.u8();
            if (v == 0) continue;
            format = TextureFormat(v - 1);
            if (!known(*format)) throw Malformed{"names an unknown texture format"};
        }
        request.symbols.hdr = r.u8() != 0;
        request.symbols.spriteSheet = r.u8() != 0;
        request.symbols.fragmentAsHlsl = r.u8() != 0;
        input.vertex = readFile(r);
        input.fragment = readFile(r);
        const std::uint32_t includes = r.count(kMaxIncludeFiles, "include files");
        for (std::uint32_t i = 0; i < includes; ++i) input.includes.push_back(readFile(r));
        const std::uint32_t unavailable = r.count(kMaxIncludeFiles, "unavailable includes");
        for (std::uint32_t i = 0; i < unavailable; ++i) {
            std::string name = r.text(kMaxPackageNameBytes);
            input.unavailable[std::move(name)] = r.text(kMaxReasonBytes);
        }
        r.end();
        return input;
    } catch (const Malformed& m) {
        return std::unexpected("The compiler's request " + m.what + ".");
    }
}

std::string encodeProgram(const Program& program)
{
    Writer w;
    w.raw(kProgramMagic);
    writeWords(w, program.vertex);
    writeWords(w, program.fragment);
    w.u32(program.uniformBytes);
    w.u32(std::uint32_t(program.parameters.size()));
    for (const Parameter& p : program.parameters) {
        w.text(p.name);
        writeType(w, p.type);
        w.u32(p.arraySize);
        w.u32(p.offset);
        w.u32(p.arrayStride);
        w.text(p.material);
        w.u32(std::uint32_t(p.defaultValue.size()));
        for (double v : p.defaultValue) w.u64(std::bit_cast<std::uint64_t>(v));
    }
    w.u32(std::uint32_t(program.samplers.size()));
    for (const Sampler& s : program.samplers) {
        w.u32(s.slot);
        w.u8(std::uint8_t(s.kind));
        w.text(s.defaultTexture);
    }
    w.u32(std::uint32_t(program.attributes.size()));
    for (const Attribute& a : program.attributes) {
        w.text(a.name);
        writeType(w, a.type);
        w.u32(a.location);
    }
    w.u32(program.varyingLocations);
    writeDefines(w, program.defines);
    return w.take();
}

std::expected<Program, std::string> decodeProgram(std::string_view bytes)
{
    try {
        Reader r(bytes);
        r.magic(kProgramMagic);
        Program program;
        program.vertex = readSpirv(r, "vertex");
        program.fragment = readSpirv(r, "fragment");
        program.uniformBytes = r.u32();
        if (program.uniformBytes > shader_layout::kMaxUniformBytes) throw Malformed{"has too large a uniform buffer"};
        const std::uint32_t parameters = r.count(kMaxListed, "parameters");
        for (std::uint32_t i = 0; i < parameters; ++i) {
            Parameter p;
            p.name = r.text(kMaxPackageNameBytes);
            p.type = readType(r);
            p.arraySize = r.u32();
            p.offset = r.u32();
            p.arrayStride = r.u32();
            p.material = r.text(kMaxPackageNameBytes);
            const std::uint32_t components = r.count(16, "default components");
            for (std::uint32_t c = 0; c < components; ++c) {
                p.defaultValue.push_back(std::bit_cast<double>(r.u64()));
                if (!std::isfinite(p.defaultValue.back())) throw Malformed{"gives a parameter a default that is not a number"};
            }
            const bool strideRight = p.arraySize == 0 ? p.arrayStride == 0
                                                      : p.arraySize <= kMaxListed && p.arrayStride == std140ArrayStride(p.type);
            if (!strideRight || p.offset % 4 != 0 || p.offset > program.uniformBytes ||
                parameterBytes(p) > program.uniformBytes - p.offset) {
                throw Malformed{"places a parameter outside its uniform buffer"};
            }
            program.parameters.push_back(std::move(p));
        }
        const std::uint32_t samplers = r.count(shader_layout::kTextureSlots, "samplers");
        for (std::uint32_t i = 0; i < samplers; ++i) {
            Sampler s;
            s.slot = r.u32();
            s.kind = Sampler::Kind(r.u8());
            if (s.slot >= shader_layout::kTextureSlots || !known(s.kind) ||
                (!program.samplers.empty() && program.samplers.back().slot >= s.slot)) {
                throw Malformed{"lists a sampler slot out of order or range"};
            }
            s.defaultTexture = r.text(kMaxPackageNameBytes);
            program.samplers.push_back(std::move(s));
        }
        const std::uint32_t attributes = r.count(shader_layout::kMaxVertexInputLocations, "vertex inputs");
        for (std::uint32_t i = 0; i < attributes; ++i) {
            Attribute a;
            a.name = r.text(kMaxPackageNameBytes);
            a.type = readType(r);
            a.location = r.u32();
            if (a.type.columns > 1 || a.location >= shader_layout::kMaxVertexInputLocations ||
                (!program.attributes.empty() && program.attributes.back().location >= a.location)) {
                throw Malformed{"lists a vertex input out of order or range"};
            }
            program.attributes.push_back(std::move(a));
        }
        program.varyingLocations = r.u32();
        if (program.varyingLocations > shader_layout::kMaxVaryingLocations) {
            throw Malformed{"uses too many interface locations"};
        }
        program.defines = readDefines(r);
        r.end();
        return program;
    } catch (const Malformed& m) {
        return std::unexpected("The compiled program " + m.what + ".");
    }
}

} // namespace wallpaperx::we
