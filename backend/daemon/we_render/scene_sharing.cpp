// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_sharing.h"

#include "resource_shortage.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace wallpaperx::we {
namespace {

// How much more than any holder needs a block may have, at least: for less than that it is not worth making another, which is held
// beside it meanwhile.
constexpr VkDeviceSize kSpare = 16ull << 20;
// How long another block must have been the best for a holder: a zoom being dragged changes it with every move.
constexpr std::chrono::milliseconds kSettle{300};
constexpr std::chrono::seconds kFirstWait{10};
constexpr std::chrono::minutes kLongestWait{5};
// Of every block, so that it serves whatever holder comes: more than any image asks. Images that differ in size alone may all lie in
// the same types of memory.
constexpr VkDeviceSize kAlignment = 1ull << 20;

VkDeviceSize withSpare(VkDeviceSize size) { return size + std::max(size / 4, kSpare); }

} // namespace

bool ScratchMemory::Block::serves(const VkMemoryRequirements& requirements) const
{
    return size >= requirements.size && alignment % requirements.alignment == 0 && (requirements.memoryTypeBits >> memory.type & 1) != 0;
}

ScratchMemory::Block& ScratchMemory::blockOf(const Share& share)
{
    return *std::ranges::find(m_blocks, share.memory.allocation, [](const Block& b) { return b.memory.allocation; });
}

ScratchMemory::Place ScratchMemory::bestFor(const VkMemoryRequirements& requirements, const Share& instead) const
{
    VkDeviceSize most = requirements.size;
    bool counted = instead.memory.allocation == nullptr;
    for (const Block& block : m_blocks) {
        for (const VkDeviceSize asked : block.asked) {
            if (!counted && block.memory.allocation == instead.memory.allocation && asked == instead.m_asked.size) {
                counted = true;
                continue;
            }
            most = std::max(most, asked);
        }
    }
    Place best{0, most};
    for (const Block& block : m_blocks) {
        if (!block.serves(requirements) || block.size > withSpare(most)) continue;
        if (best.block == 0 || block.size > best.size) best = {block.number, block.size};
    }
    return best;
}

ScratchMemory::Share ScratchMemory::takeIn(Place place, const VkMemoryRequirements& requirements)
{
    if (place.block == 0) {
        VkMemoryRequirements forAll = requirements;
        forAll.size = place.size;
        forAll.alignment = std::max(forAll.alignment, kAlignment);
        Block made{m_lastNumber + 1, {}, forAll.size, forAll.alignment, {}};
        // Before it is allocated, which nothing would free if adding it threw.
        made.asked.reserve(1);
        m_blocks.reserve(m_blocks.size() + 1);
        made.memory = m_memory.allocateMemory(forAll, "scene-scratch");
        m_blocks.push_back(std::move(made));
        place.block = ++m_lastNumber;
    }
    Block& block = *std::ranges::find(m_blocks, place.block, &Block::number);
    block.asked.push_back(requirements.size);
    Share share;
    share.memory = block.memory;
    share.m_asked = requirements;
    return share;
}

ScratchMemory::Share ScratchMemory::take(const VkMemoryRequirements& requirements, const Share& instead)
{
    Share taken;
    try {
        taken = takeIn(bestFor(requirements, instead), requirements);
    } catch (const ResourceExhausted&) {
        const Block* least = nullptr;
        for (const Block& block : m_blocks) {
            if (block.serves(requirements) && (least == nullptr || block.size < least->size)) least = &block;
        }
        if (least == nullptr) throw;
        taken = takeIn({least->number, least->size}, requirements);
    }
    // The holder's wait, not the share's.
    taken.m_move = instead.m_move;
    return taken;
}

ScratchMemory::Share ScratchMemory::takeBest(const Share& share)
{
    return takeIn(bestFor(share.m_asked, share), share.m_asked);
}

void ScratchMemory::leave(Share& share) noexcept
{
    if (share.memory.allocation == nullptr) return;
    std::vector<VkDeviceSize>& asked = blockOf(share).asked;
    *std::ranges::find(asked, std::exchange(share.m_asked.size, 0)) = 0;
}

void ScratchMemory::release(Share& share) noexcept
{
    if (share.memory.allocation == nullptr) return;
    Block& block = blockOf(share);
    block.asked.erase(std::ranges::find(block.asked, share.m_asked.size));
    if (block.asked.empty()) {
        m_memory.freeMemory(block.memory);
        m_blocks.erase(m_blocks.begin() + (&block - m_blocks.data()));
    }
    share = {};
}

std::optional<std::chrono::steady_clock::time_point> ScratchMemory::moveDue(Share& share)
{
    if (share.memory.allocation == nullptr) return std::nullopt;
    const Place best = bestFor(share.m_asked, share);
    if (best.block == blockOf(share).number) {
        share.m_move.reset();
        return std::nullopt;
    }
    // One yet to be made stays the same one as it grows or shrinks a little, until what was refused would no longer be the best.
    if (!share.m_move || share.m_move->to.block != best.block || share.m_move->to.size > withSpare(best.size)) {
        share.m_move = Move{best, std::chrono::steady_clock::now() + kSettle};
    }
    return share.m_move->due;
}

void ScratchMemory::moveRefused(Share& share, const char* why)
{
    if (!std::exchange(m_refusalLogged, true)) {
        std::fprintf(stderr,
                     "ScratchMemory: no memory to bring the scenes' effect canvases together; they stay where they are, and "
                     "it is tried again from time to time: %s\n",
                     why);
    }
    putOffMove(share);
}

void ScratchMemory::putOffMove(Share& share)
{
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    // One not due yet was tried early.
    if (const auto due = moveDue(share); !due || *due > now) return;
    Move& move = *share.m_move;
    move.waited = std::clamp<std::chrono::steady_clock::duration>(2 * move.waited, kFirstWait, kLongestWait);
    move.due = now + move.waited;
}

AllocatedImage SharedPictures::hold(const std::string& name)
{
    const auto held = m_held.find(name);
    if (held == m_held.end()) return {};
    ++held->second.holders;
    return held->second.image;
}

void SharedPictures::offer(const std::string& name, const AllocatedImage& image) { m_held.try_emplace(name, image, 1); }

void SharedPictures::release(AllocatedImage& image) noexcept
{
    const auto held = std::ranges::find_if(m_held, [&](const auto& entry) { return entry.second.image.image == image.image; });
    if (held != m_held.end()) {
        if (--held->second.holders > 0) {
            image = {};
            return;
        }
        m_held.erase(held);
    }
    m_memory.destroyImage(image);
}

} // namespace wallpaperx::we
