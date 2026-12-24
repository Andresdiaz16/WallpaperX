// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_picture.h"

#include "particle_math.h"
#include "texture_plan.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace wallpaperx::we {

namespace {

using Color = std::array<std::uint8_t, 4>;

// Of a cell, looked at each way.
constexpr std::uint32_t kLooks = 4;
// Less than this of one is not seen.
constexpr double kLeastAlpha = 4;

// What the install's shaders make of one and two channels.
Color pixelOf(TextureFormat format, std::span<const std::uint8_t> bytes, std::size_t pixel)
{
    const auto byte = [&](std::size_t at) { return at < bytes.size() ? bytes[at] : std::uint8_t(0); };
    if (format == TextureFormat::R8) return {255, 255, 255, byte(pixel)};
    if (format == TextureFormat::Rg8) return {byte(pixel * 2), byte(pixel * 2), byte(pixel * 2), byte(pixel * 2 + 1)};
    return {byte(pixel * 4), byte(pixel * 4 + 1), byte(pixel * 4 + 2), byte(pixel * 4 + 3)};
}

// `colorAt`: of a place in shares of the picture, from its top left.
template <class ColorAt> CellColors cellsFrom(const std::array<std::uint32_t, 2>& cells, ColorAt&& colorAt)
{
    CellColors out{cells[0], cells[1], {}};
    out.colors.reserve(std::size_t(cells[0]) * cells[1]);
    for (std::uint32_t row = 0; row < cells[1]; ++row) {
        for (std::uint32_t column = 0; column < cells[0]; ++column) {
            std::array<double, 4> sum{};
            for (std::uint32_t i = 0; i < kLooks * kLooks; ++i) {
                const Color seen = colorAt((column + (i % kLooks + 0.5) / kLooks) / cells[0], (row + (double(i / kLooks) + 0.5) / kLooks) / cells[1]);
                for (std::size_t c = 0; c < 3; ++c) sum[c] += double(seen[c]) * seen[3];
                sum[3] += seen[3];
            }
            Color& color = out.colors.emplace_back();
            if (!(sum[3] > 0)) continue;
            for (std::size_t c = 0; c < 3; ++c) color[c] = std::uint8_t(std::lround(sum[c] / sum[3]));
            color[3] = std::uint8_t(std::lround(sum[3] / (kLooks * kLooks)));
        }
    }
    return out;
}

// The pixels of a level in blocks, each block decoded as it is first asked for and held for two rows of them, as one row of cells goes over at a time.
class BlockPixels {
public:
    BlockPixels(TextureFormat format, std::span<const std::uint8_t> blocks, std::uint32_t width)
        : m_format(format), m_blocks(blocks.data()), m_blockBytes(textureLevelBytes(format, 4, 4)), m_across((width + 3) / 4), m_held(2 * m_across)
    {
    }

    const Color& at(std::size_t column, std::size_t row)
    {
        const std::size_t block = row / 4 * m_across + column / 4;
        Held& held = m_held[row / 4 % 2 * m_across + column / 4];
        if (held.block != block) held = {block, decodeBlock(m_format, m_blocks + block * m_blockBytes)};
        return held.pixels[row % 4 * 4 + column % 4];
    }

private:
    struct Held {
        std::size_t block = SIZE_MAX;
        std::array<Color, 16> pixels;
    };
    TextureFormat m_format;
    const std::uint8_t* m_blocks;
    std::size_t m_blockBytes;
    std::size_t m_across;
    std::vector<Held> m_held;
};

// The texture's frames, or the whole of it in `whole`.
std::span<const TextureFrame> framesOf(const Texture& texture, TextureFrame& whole)
{
    whole = {.ux = float(texture.pictureWidth), .vy = float(texture.pictureHeight)};
    return texture.frames ? std::span<const TextureFrame>(texture.frames->frames) : std::span<const TextureFrame>(&whole, 1);
}

// Of so many of them, evenly from first to last, one.
const TextureFrame& frameOf(std::span<const TextureFrame> frames, std::size_t i, std::size_t count) { return frames[i * frames.size() / count]; }

// The rows or columns of cells whose middles may be within a triangle.
std::array<std::int64_t, 2> cellsWithin(const std::array<const PuppetVertex*, 3>& corners, std::size_t axis, std::uint32_t side)
{
    const auto [least, most] = std::minmax({corners[0]->texCoord[axis], corners[1]->texCoord[axis], corners[2]->texCoord[axis]});
    return {std::int64_t(std::clamp(std::ceil(double(least) * side - 0.5), 0.0, double(side))),
            std::int64_t(std::clamp(std::floor(double(most) * side - 0.5) + 1, 0.0, double(side)))};
}

// Of kMostPictureWork, a cell looked at for one triangle, and a triangle; what any picture takes; a cell besides, where it is unpacked from blocks; and a byte
// that is decoded, which of a PNG or JPEG takes many times as long.
constexpr double kTryWork = 8;
constexpr double kLeastWork = 1 << 16;
constexpr double kBlocksWork = 64;
constexpr double kByteWork = 0.25;
constexpr double kEmbeddedByteWork = 1;

// How far a mesh's triangles reach over the picture, all together: by which it is known how many cells they are tried for, whatever number it has.
struct MeshReach {
    double triangles = 0;
    double wide = 0;
    double high = 0;
    double area = 0;

    explicit MeshReach(const Puppet* mesh)
    {
        if (mesh == nullptr) return;
        triangles = double(mesh->indices.size() / 3);
        for (std::size_t t = 0; t + 2 < mesh->indices.size(); t += 3) {
            std::array<double, 2> reach{};
            for (std::size_t axis = 0; axis < 2; ++axis) {
                const auto [least, most] = std::minmax({mesh->vertices[mesh->indices[t]].texCoord[axis], mesh->vertices[mesh->indices[t + 1]].texCoord[axis],
                                                        mesh->vertices[mesh->indices[t + 2]].texCoord[axis]});
                reach[axis] = std::clamp(double(most), 0.0, 1.0) - std::clamp(double(least), 0.0, 1.0);
            }
            wide += reach[0];
            high += reach[1];
            area += reach[0] * reach[1];
        }
    }
    // At most; of one picture.
    double tries(const std::array<std::uint32_t, 2>& cells) const { return 2 * triangles + wide * cells[0] + high * cells[1] + area * cells[0] * cells[1]; }
};

} // namespace

std::array<std::uint32_t, 2> cellsOf(const std::array<double, 2>& size, std::size_t most)
{
    const auto side = [](double length) { return std::uint32_t(std::clamp(std::ceil(length / kUnitsACell), 1.0, double(kMostCellsASide))); };
    std::array out{side(size[0]), side(size[1])};
    if (const double all = double(out[0]) * out[1]; all > double(most)) {
        const double by = std::sqrt(double(most) / all);
        for (std::uint32_t& each : out) each = std::max(std::uint32_t(each * by), 1u);
        // One side is 1 already: the other alone is cut.
        for (std::size_t i = 0; i < 2; ++i) out[i] = std::uint32_t(std::min<std::size_t>(out[i], std::max<std::size_t>(most / out[1 - i], 1)));
    }
    return out;
}

PicturePlan planPicture(const TextureFile* file, const std::array<double, 2>& size, bool sheet, const Puppet* mesh, std::size_t left)
{
    PicturePlan out;
    const Texture* const texture = file != nullptr ? &file->texture() : nullptr;
    TextureFrame whole;
    const std::span<const TextureFrame> frames = texture != nullptr ? framesOf(*texture, whole) : std::span<const TextureFrame>();
    std::size_t count = sheet && !frames.empty() ? std::min(frames.size(), kMostSheetPictures) : 1;
    const double most = double(left / 2), triangles = mesh != nullptr ? double(mesh->indices.size() / 3) : 0;
    if (kLeastWork + triangles * kTryWork * double(count) > most) return out;
    const MeshReach reach(mesh);
    const double begun = kLeastWork + triangles * kTryWork;
    out.work = std::size_t(begun);
    const std::array<std::uint32_t, 2> full = cellsOf(size, std::min(kMostCells, kMostSheetCells / count));
    const std::size_t asked = count;
    const double cellWork = double(kCellWork) + (texture != nullptr && isBlockFormat(texture->format) ? kBlocksWork : 0);
    const double byteWork = file != nullptr && file->embedded() ? kEmbeddedByteWork : kByteWork;
    for (std::array<std::uint32_t, 2> cells = full;;) {
        const std::size_t each = std::size_t(cells[0]) * cells[1];
        const double work = begun + double(count) * (double(each) * cellWork + reach.tries(cells) * kTryWork);
        double decoded = 0;
        std::vector<PicturePlan::Read> reads;
        for (std::size_t image = 0; texture != nullptr && image < texture->images.size(); ++image) {
            // Of all its frames the finest that one asks for.
            std::optional<std::size_t> level;
            const std::vector<TextureLevel>& levels = texture->images[image].levels;
            for (std::size_t i = 0; i < count; ++i) {
                const TextureFrame& frame = frameOf(frames, i, count);
                if (frame.image != image) continue;
                const double width = std::hypot(frame.ux, frame.uy), height = std::hypot(frame.vx, frame.vy);
                std::size_t fits = 0;
                while (fits + 1 < levels.size() && std::ldexp(width, -int(fits + 1)) >= cells[0] && std::ldexp(height, -int(fits + 1)) >= cells[1]) ++fits;
                level = std::min(level.value_or(fits), fits);
            }
            if (!level) continue;
            reads.push_back({image, *level});
            decoded += double(levels[*level].decodedBytes) * byteWork;
        }
        if (decoded <= most && work <= (double(left) - decoded) / 2) return {cells, count, cells != full, count < asked, std::move(reads), std::size_t(decoded + work)};
        // Its frames may lie on images of their own.
        if (decoded > most && count > 1) {
            count = (count + 1) / 2;
            continue;
        }
        cells = cellsOf(size, each / 2);
        if (std::size_t(cells[0]) * cells[1] < kFewestCells) return out;
    }
}

std::expected<std::vector<CellColors>, std::string> cellColors(const TextureFile& file, const PicturePlan& plan)
{
    const Texture& texture = file.texture();
    if (texture.volume()) return std::unexpected("its connected picture is a volume");
    TextureFrame whole;
    const std::span<const TextureFrame> frames = framesOf(texture, whole);
    std::vector<CellColors> out(plan.pictures);
    for (const auto& [image, level] : plan.reads) {
        const std::vector<TextureLevel>& levels = texture.images[image].levels;
        const TextureLevel& read = levels[level];
        const auto bytes = file.decode(image, level);
        if (!bytes) return std::unexpected("its connected picture does not decode: " + bytes.error());
        std::optional<BlockPixels> blocks;
        if (isBlockFormat(texture.format)) blocks.emplace(texture.format, *bytes, read.width);
        const auto within = [](double v, std::uint32_t side) { return std::size_t(std::clamp(std::floor(v), 0.0, double(side - 1))); };
        const std::array scale{double(read.width) / levels.front().width, double(read.height) / levels.front().height};
        for (std::size_t i = 0; i < out.size(); ++i) {
            const TextureFrame& frame = frameOf(frames, i, out.size());
            if (frame.image != image) continue;
            out[i] = cellsFrom(plan.cells, [&](double u, double v) {
                const std::size_t column = within((frame.x + u * frame.ux + v * frame.vx) * scale[0], read.width);
                const std::size_t row = within((frame.y + u * frame.uy + v * frame.vy) * scale[1], read.height);
                return blocks ? blocks->at(column, row) : pixelOf(texture.format, *bytes, row * read.width + column);
            });
        }
    }
    return out;
}

CellColors cellColors(std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> coverage, const std::array<std::uint32_t, 2>& cells,
                      const std::optional<PaintedBox>& box)
{
    return cellsFrom(cells, [&](double u, double v) -> Color {
        const std::size_t at = std::size_t(std::min(v * height, height - 1.0)) * width + std::size_t(std::min(u * width, width - 1.0));
        const std::uint8_t there = at < coverage.size() ? coverage[at] : std::uint8_t(0);
        if (!box) return {255, 255, 255, there};
        // The words may reach past the box.
        const bool on = u >= box->across[0] && u <= box->across[1] && v >= box->down[0] && v <= box->down[1];
        const ParticleVec color = on ? mix(box->fill, box->ink, there / 255.0) : box->ink;
        const auto byte = [](double c) { return std::uint8_t(std::lround(std::clamp(c, 0.0, 1.0) * 255)); };
        return {byte(color[0]), byte(color[1]), byte(color[2]), on ? std::uint8_t(255) : there};
    });
}

CellColors plainCells(const std::array<std::uint32_t, 2>& cells)
{
    return {cells[0], cells[1], std::vector<Color>(std::size_t(cells[0]) * cells[1], Color{255, 255, 255, 255})};
}

ParticlePicture::ParticlePicture(const CellColors& colors, const std::array<double, 4>& rect, const Puppet* mesh)
{
    double all = 0;
    const auto add = [&](const std::array<double, 3>& place, const Color& color) {
        all += color[3];
        m_cells.push_back({{float(place[0]), float(place[1]), float(place[2])}, color, float(all)});
    };
    const auto seen = [&](std::size_t i) { return colors.colors[i][3] >= kLeastAlpha; };
    if (mesh == nullptr) {
        for (std::size_t i = 0; i < colors.colors.size(); ++i) {
            const double u = (double(i % colors.width) + 0.5) / colors.width, v = (double(i / colors.width) + 0.5) / colors.height;
            if (seen(i)) add({std::lerp(rect[0], rect[1], u), std::lerp(rect[3], rect[2], v), 0}, colors.colors[i]);
        }
    } else {
        // Where triangles share a part of the picture, the first has it.
        std::vector<bool> placed(colors.colors.size());
        for (std::size_t t = 0; t + 2 < mesh->indices.size(); t += 3) {
            const PuppetVertex& a = mesh->vertices[mesh->indices[t]];
            const PuppetVertex& b = mesh->vertices[mesh->indices[t + 1]];
            const PuppetVertex& c = mesh->vertices[mesh->indices[t + 2]];
            const auto way = [](const PuppetVertex& from, const PuppetVertex& to) { return std::array{double(to.texCoord[0]) - from.texCoord[0], double(to.texCoord[1]) - from.texCoord[1]}; };
            const auto ab = way(a, b), ac = way(a, c);
            const double wide = ab[0] * ac[1] - ab[1] * ac[0];
            if (wide == 0 || !std::isfinite(wide)) continue;
            const auto columns = cellsWithin({&a, &b, &c}, 0, colors.width), rows = cellsWithin({&a, &b, &c}, 1, colors.height);
            for (std::int64_t row = rows[0]; row < rows[1]; ++row) {
                for (std::int64_t column = columns[0]; column < columns[1]; ++column) {
                    const std::size_t i = std::size_t(row) * colors.width + std::size_t(column);
                    if (placed[i] || !seen(i)) continue;
                    const double u = (double(column) + 0.5) / colors.width - a.texCoord[0], v = (double(row) + 0.5) / colors.height - a.texCoord[1];
                    const double ofB = (u * ac[1] - v * ac[0]) / wide, ofC = (ab[0] * v - ab[1] * u) / wide, ofA = 1 - ofB - ofC;
                    if (!(ofA >= 0) || !(ofB >= 0) || !(ofC >= 0)) continue;
                    placed[i] = true;
                    std::array<double, 3> place{};
                    if (mesh->bones.empty()) place = {(rect[0] + rect[1]) / 2, (rect[2] + rect[3]) / 2, 0};
                    // Of the bones of all three corners, the four that count most.
                    std::array<std::pair<double, std::uint32_t>, 12> bones{};
                    std::size_t held = 0;
                    for (const auto& [corner, share] : {std::pair(&a, ofA), std::pair(&b, ofB), std::pair(&c, ofC)}) {
                        for (std::size_t axis = 0; axis < 3; ++axis) place[axis] += corner->position[axis] * share;
                        for (std::size_t n = 0; n < 4; ++n) {
                            if (!(corner->weights[n] > 0)) continue;
                            const auto known = std::ranges::find(bones.begin(), bones.begin() + std::ptrdiff_t(held), corner->bones[n], &std::pair<double, std::uint32_t>::second);
                            if (known == bones.begin() + std::ptrdiff_t(held)) bones[held++] = {0, corner->bones[n]};
                            known->first += corner->weights[n] * share;
                        }
                    }
                    add(place, colors.colors[i]);
                    if (mesh->bones.empty()) continue;
                    std::ranges::sort(bones, std::greater{}, &std::pair<double, std::uint32_t>::first);
                    Bent& bent = m_bent.emplace_back();
                    double sum = 0;
                    for (std::size_t n = 0; n < 4; ++n) sum += bones[n].first;
                    for (std::size_t n = 0; n < 4; ++n) {
                        bent.bones[n] = std::uint8_t(bones[n].second);
                        bent.weights[n] = sum > 0 ? float(bones[n].first / sum) : float(n == 0);
                    }
                }
            }
        }
        m_bent.shrink_to_fit();
    }
    for (Cell& cell : m_cells) cell.until = float(cell.until / all);
    m_cells.shrink_to_fit();
}

std::size_t ParticlePicture::pick(double even) const
{
    const auto found = std::ranges::upper_bound(m_cells, float(even), {}, &Cell::until);
    return std::min(std::size_t(found - m_cells.begin()), m_cells.size() - 1);
}

} // namespace wallpaperx::we
