// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A Wallpaper Engine material pass's shader as a Vulkan program (docs/phase4/spec_shaders.md,
// spec_assets.md section 4): what the drawing asks for, what it gets back, and the bytes that carry
// both between the daemon, the compiler process and the cache. The binding layout every program
// shares is in shader_layout.h.

#include "package_name.h"
#include "shader_layout.h"
#include "texture_format.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wallpaperx::we {

// Bounds on what one program reads; the bases are in PLAN.md.
inline constexpr std::size_t kMaxShaderFileBytes = 256u << 10;
inline constexpr std::size_t kMaxProgramSourceBytes = 1u << 20;
inline constexpr std::size_t kMaxIncludeFiles = 32;
inline constexpr std::size_t kMaxIncludeDepth = 8;
// #include lines one stage may process, a file included twice counting twice.
inline constexpr std::size_t kMaxIncludesPerStage = 64;
inline constexpr std::size_t kMaxSpirvBytes = 8u << 20;

// What the player itself defines for the preprocessor (spec_assets.md 4.2), from the layer and the
// textures it binds rather than from the material.
struct ProgramSymbols {
    // The layer's colorBlendMode: BLENDMODE. Nothing for an effect's pass, whose own combo decides it.
    std::optional<std::int64_t> blendMode = 0;
    // The format of the texture bound to each slot: TEXnFORMAT. Nothing leaves it undefined.
    std::array<std::optional<TextureFormat>, shader_layout::kTextureSlots> textureFormats{};
    bool hdr = false;
    // The slot 0 texture is animated: SPRITESHEET is 1. Otherwise the material's value stands.
    bool spriteSheet = false;
    // HLSL, for the fragment stage alone: its pictures begin at the top as the drawing's do. For the stock particle shaders, which
    // else turn what they bend over at the end; their vertex stage would turn the place as well.
    bool fragmentAsHlsl = false;

    bool operator==(const ProgramSymbols&) const = default;
};

// The symbol a combo name defines: its ASCII upper case, which the shaders test.
std::string comboSymbol(std::string_view name);
// `written` into `combos` by symbol, replacing what `combos` holds under it. Within `written`, a name
// already upper case wins over another spelling of it, as translateProgram() takes a request's.
// `spellings`, if given, is kept as ProgramRequest::spellings describes for `combos`.
void addCombos(std::map<std::string, std::int64_t>& combos, const std::map<std::string, std::int64_t>& written,
               std::map<std::string, std::string>* spellings = nullptr);

struct ProgramRequest {
    // The material pass's shader: shaders/<shader>.vert and .frag.
    std::string shader;
    // As the pass (with the layer's instance overrides) writes them; names are upper-cased.
    std::map<std::string, std::int64_t> combos;
    // A combo's name as the item wrote it, under its key in `combos`, where the two differ. Only for
    // naming a combo the translator refuses: it must never change the program, since it is left out
    // of every cache identity, and a cached refusal may quote another request's spelling.
    std::map<std::string, std::string> spellings;
    // Slots the pass binds a texture to, which turns on a sampler annotation's "combo".
    std::array<bool, shader_layout::kTextureSlots> boundTextures{};
    ProgramSymbols symbols;
};

struct GlslType {
    enum class Base : std::uint8_t { Float, Int, UInt, Bool };
    Base base = Base::Float;
    // More than 1 only for a matrix.
    std::uint8_t columns = 1;
    // A vector's components, or a matrix column's.
    std::uint8_t rows = 1;

    bool operator==(const GlslType&) const = default;
};

// One member of the binding-0 uniform buffer. Bool members are 32-bit; matrix columns are 16 bytes
// apart, as std140 lays them.
struct Parameter {
    std::string name;
    GlslType type;
    // 0: not an array.
    std::uint32_t arraySize = 0;
    std::uint32_t offset = 0;
    // Between array elements; 0 when not an array.
    std::uint32_t arrayStride = 0;
    // The name materials and scenes set it by (constantshadervalues); empty for one the player
    // supplies itself, such as g_ModelViewProjectionMatrix.
    std::string material;
    // The annotation's default, one number per component; empty when it gives none.
    std::vector<double> defaultValue;
};

// The bytes a parameter covers from its offset, padding inside it included.
std::uint32_t parameterBytes(const Parameter& parameter);
// Between the elements of an array of `type`, as std140 lays them.
std::uint32_t std140ArrayStride(const GlslType& type);

struct Sampler {
    enum class Kind : std::uint8_t { Texture2D, Texture3D, Shadow2D };
    std::uint32_t slot = 0;
    Kind kind = Kind::Texture2D;
    // The annotation's texture name ("util/white", "_rt_FullFrameBuffer"), used when the pass binds
    // none to this slot; empty when it gives none.
    std::string defaultTexture;
};

// One location each: matrix and array vertex inputs are refused.
struct Attribute {
    std::string name;
    GlslType type;
    std::uint32_t location = 0;
};

struct Program {
    // SPIR-V words, entry point "main".
    std::vector<std::uint32_t> vertex;
    std::vector<std::uint32_t> fragment;
    // At least the end of the last parameter; 0 when there are none.
    std::uint32_t uniformBytes = 0;
    std::vector<Parameter> parameters;
    // Every slot the program samples, by rising slot.
    std::vector<Sampler> samplers;
    // By rising location, each below shader_layout::kMaxVertexInputLocations.
    std::vector<Attribute> attributes;
    // Interface locations between the stages, at most shader_layout::kMaxVaryingLocations; the
    // drawing still compares it with the device's limit.
    std::uint32_t varyingLocations = 0;
    // The preprocessor symbols it was compiled with.
    std::map<std::string, std::int64_t> defines;

    const Parameter* parameterFor(std::string_view material) const;
};

// What the compiler process is given: the request and every file it may read. The program is a pure
// function of these (and the compiler binary), which is what makes inputIdentity() the cache key.
struct ProgramInput {
    struct File {
        // As named: "shaders/x.vert" for a stage, the #include's own text for an include.
        std::string name;
        std::string bytes;
    };
    ProgramRequest request;
    File vertex;
    File fragment;
    // By name; each name once.
    std::vector<File> includes;
    // Includes named in the sources that could not be read, by name, with the reason; an #include
    // the preprocessor reaches fails with it.
    std::map<std::string, std::string> unavailable;
};

std::string encodeInput(const ProgramInput& input);
std::expected<ProgramInput, std::string> decodeInput(std::string_view bytes);
// encodeInput()'s bytes with the spellings left out, and its request part alone: what decides the
// program, unambiguously, for the disk cache and for a compile cache in memory.
std::string inputIdentity(const ProgramInput& input);
std::string requestIdentity(const ProgramRequest& request);
std::string encodeProgram(const Program& program);
// Checks everything a drawing relies on: SPIR-V words with the magic number, slots, offsets and
// locations in range, finite defaults, sizes within the bounds above. Every text is at most
// kMaxPackageNameBytes, a bound translateProgram() keeps to.
std::expected<Program, std::string> decodeProgram(std::string_view bytes);

} // namespace wallpaperx::we
