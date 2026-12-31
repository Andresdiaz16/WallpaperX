// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A layer's picture as particles are given off in its shape: small, on the processor, a cell for each place where one may start.

#include "particles.h"
#include "texture.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace wallpaperx::we {

// Of the layer's units to a cell, either way (INFERRED).
inline constexpr std::uint32_t kUnitsACell = 4;
// Of one picture: either side, and in all; and of all the pictures of one sprite sheet, which has no more of them than this: of a longer one, as many
// evenly from first to last.
inline constexpr std::uint32_t kMostCellsASide = 512;
inline constexpr std::size_t kMostCells = std::size_t(1) << 17;
inline constexpr std::size_t kMostSheetCells = std::size_t(1) << 19;
inline constexpr std::size_t kMostSheetPictures = 64;

// What making all the pictures particles of a scene are given off by may take together, and so how much they hold: for each cell that is held these, for one
// that shows nothing those, and for what is decoded what planPicture() has it at. What one decodes may take half of what is left, and its cells half of the rest, so that
// one that takes much leaves the others some. Of a sheet that decodes more, fewer pictures are taken; any other the reader takes is within that where it is the first.
inline constexpr std::size_t kMostPictureWork = std::size_t(1) << 30;
inline constexpr std::size_t kCellWork = 512;
inline constexpr std::size_t kEmptyCellWork = 128;
// With fewer than this, unless it has no more, a picture is not taken. cellsOf() gives at least so many of twice as many.
inline constexpr std::size_t kFewestCells = 1024;

// Rows of cells from the top left, red, green, blue and alpha.
struct CellColors {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::array<std::uint8_t, 4>> colors;
};
// How many cells the picture of a layer of that size has, `most` in all.
std::array<std::uint32_t, 2> cellsOf(const std::array<double, 2>& size, std::size_t most);

// How a layer's picture is to be made, before anything of it is decoded.
struct PicturePlan {
    // Of each of so many pictures; none where it would take too much.
    std::array<std::uint32_t, 2> cells{};
    std::size_t pictures = 0;
    // Fewer than one of its size has.
    bool thinned = false;
    // Fewer than its sheet is to have.
    bool skips = false;
    // Which level of each image is decoded: the smallest that is fine enough.
    struct Read {
        std::size_t image;
        std::size_t level;
    };
    std::vector<Read> reads;
    // Of kMostPictureWork, with every cell as one that is held. Of one that is not taken, what finding that out took.
    std::size_t work = 0;
};
// Of a layer of that size, with the picture of a still texture, or with `sheet` those of a sprite sheet, else of a sheet its first; white throughout for a null
// file. `mesh`: what it is drawn on, null for its rectangle. `left`: of kMostPictureWork.
PicturePlan planPicture(const TextureFile* file, const std::array<double, 2>& size, bool sheet, const Puppet* mesh, std::size_t left);
// The plan's pictures, of the texture it was made for. An error is a phrase.
std::expected<std::vector<CellColors>, std::string> cellColors(const TextureFile& file, const PicturePlan& plan);
// Which of those a frame of the sheet is seen by.
constexpr std::size_t cellsOfFrame(std::size_t frame, std::size_t frames, std::size_t pictures) { return ((frame + 1) * pictures - 1) / frames; }
// What words are on: its colour, and where it lies, in shares of the picture's width and height from its top left.
struct PaintedBox {
    ParticleVec fill{};
    std::array<double, 2> across{};
    std::array<double, 2> down{};
};
// Of words, from the colour and opacity `words` gives of a pixel, its column and row from the top left; where the box lies the
// whole of it is seen.
CellColors cellColors(std::uint32_t width, std::uint32_t height, const std::function<std::array<double, 4>(std::size_t, std::size_t)>& words,
                      const std::array<std::uint32_t, 2>& cells, const std::optional<PaintedBox>& box);
// White throughout.
CellColors plainCells(const std::array<std::uint32_t, 2>& cells);

class ParticlePicture {
public:
    ParticlePicture() = default;
    // `rect`: the layer's rectangle, from left to right and bottom to top.
    // `mesh`: what the layer is drawn on, null for that; its parts are where the mesh has them then, with bones in the mesh's own space.
    ParticlePicture(const CellColors& colors, const std::array<double, 4>& rect, const Puppet* mesh);

    struct Cell {
        std::array<float, 3> place{};
        std::array<std::uint8_t, 4> color{};
        // Its share of the chance, with those before it.
        float until = 0;
    };
    // What bends the place of one on a mesh with bones.
    struct Bent {
        std::array<std::uint8_t, 4> bones{};
        std::array<float, 4> weights{};
    };

    // Nothing of it is seen.
    bool empty() const { return m_cells.empty(); }
    std::size_t cells() const { return m_cells.size(); }
    // By an even number from 0 to 1: the more is seen of one, the likelier (INFERRED). Not of an empty one.
    std::size_t pick(double even) const;
    const Cell& cell(std::size_t i) const { return m_cells[i]; }
    // Null for a picture that no bones bend.
    const Bent* bent(std::size_t i) const { return m_bent.empty() ? nullptr : &m_bent[i]; }

private:
    std::vector<Cell> m_cells;
    std::vector<Bent> m_bent;
};

} // namespace wallpaperx::we
