// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What the scene renderers of one device hold together, so that each need not have its own: the memory of what they draw into
// only for a while, and the pictures of a package more than one of them shows.
//
// Whatever is taken here is released explicitly, once the GPU has finished with it, and never by a destructor: what a stuck GPU may
// still read is left behind, as Device::safeToFree() has it. GPU thread only. Must be gone before the Device.

#include "vulkan/memory.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace wallpaperx::we {

// Memory its holders take turns in, for what a frame writes before it reads it and no later frame reads. What one writes must be
// ordered on the GPU after all another recorded before it: submission order on one queue, and a barrier from ALL_COMMANDS.
//
// It is one block but for the time of a change. The best block for an ask is the largest that serves it and is not far larger than the
// most any holder asks; where there is none, a new one of that most, for all to come over to. A holder whose block is not its best moves:
// once that has stood for a moment, or at once where memory is short. One refused the memory for it stays as it is, tries again after
// a wait that doubles up to a limit, whatever it comes to ask meanwhile, and sooner only if its best has become another. A try made early,
// where memory is short, leaves that wait as it is. That one was refused changes nothing for the others.
class ScratchMemory {
    // A block by its number and size; number 0 is one yet to be made.
    struct Place {
        std::uint64_t block = 0;
        VkDeviceSize size = 0;
    };
    struct Move {
        Place to;
        std::chrono::steady_clock::time_point due;
        // That led to `due`, after a refusal.
        std::chrono::steady_clock::duration waited{};
    };

public:
    // One holder's. Its images are bound into `memory` as into any.
    class Share {
    public:
        AllocatedMemory memory;

    private:
        friend ScratchMemory;
        VkMemoryRequirements m_asked{};
        // While its block is not its best, as moveDue() last found.
        std::optional<Move> m_move;
    };

    explicit ScratchMemory(Memory& memory) : m_memory(memory) {}

    // In the best block for what is asked, or where there is no memory to make it, in any that serves. `instead`: the caller's share
    // that this one takes the place of, which then no longer counts as asked for.
    Share take(const VkMemoryRequirements& requirements, const Share& instead);
    // For as much as `share` asks, in its best block and no other.
    Share takeBest(const Share& share);
    // Nothing is drawn into it from now on. It is held until release(), and no longer counts as asked for.
    void leave(Share& share) noexcept;
    void release(Share& share) noexcept;

    // When the holder is to move next; nothing while it lies in its best block.
    std::optional<std::chrono::steady_clock::time_point> moveDue(Share& share);
    // takeBest(), or what came after it, was refused the memory. Said once until moved().
    void moveRefused(Share& share, const char* why);
    // It failed, for that or another reason: the next is after the wait.
    void putOffMove(Share& share);
    // The whole move succeeded.
    void moved() noexcept { m_refusalLogged = false; }

private:
    struct Block {
        std::uint64_t number = 0;
        AllocatedMemory memory;
        VkDeviceSize size = 0;
        VkDeviceSize alignment = 1;
        // By each of its holders; 0 by one that has left.
        std::vector<VkDeviceSize> asked;

        bool serves(const VkMemoryRequirements& requirements) const;
    };
    Block& blockOf(const Share& share);
    Place bestFor(const VkMemoryRequirements& requirements, const Share& instead) const;
    Share takeIn(Place place, const VkMemoryRequirements& requirements);

    Memory& m_memory;
    std::vector<Block> m_blocks;
    std::uint64_t m_lastNumber = 0;
    // Since one last moved.
    bool m_refusalLogged = false;
};

// Images nobody writes any more, each held by everyone who asked for it by its name and freed with the last.
class SharedPictures {
public:
    explicit SharedPictures(Memory& memory) : m_memory(memory) {}

    // Null while no one holds one of that name.
    AllocatedImage hold(const std::string& name);
    // Lets others hold an image whose upload the GPU has finished, the caller being its first holder.
    void offer(const std::string& name, const AllocatedImage& image);
    // Of hold() or offer(), or an image never offered, which is then the caller's alone.
    void release(AllocatedImage& image) noexcept;

private:
    struct Held {
        AllocatedImage image;
        int holders = 0;
    };

    Memory& m_memory;
    std::map<std::string, Held> m_held;
};

struct SceneSharing {
    explicit SceneSharing(Memory& memory) : scratch(memory), pictures(memory) {}

    ScratchMemory scratch;
    SharedPictures pictures;
};

} // namespace wallpaperx::we
