// SPDX-License-Identifier: GPL-2.0-or-later

// Preloaded into the real daemon by scene_wallpaper_test: tells it that its graphics card is a discrete one whose
// own memory is WALLPAPERX_TEST_CARD_MIB, whatever the card really has. Does nothing without it. Not linked into
// anything shipped.

#include "support/real_entry_point.h"

#include <vulkan/vulkan.h>

#include <cstdlib>

namespace {

unsigned long long cardMib() {
    const char* const said = std::getenv("WALLPAPERX_TEST_CARD_MIB");
    return said == nullptr ? 0 : std::strtoull(said, nullptr, 10);
}

}  // namespace

extern "C" void vkGetPhysicalDeviceProperties(VkPhysicalDevice physical, VkPhysicalDeviceProperties* out) {
    static const auto real =
        wallpaperx::testing::realEntryPoint<PFN_vkGetPhysicalDeviceProperties>("card_memory_shim", "vkGetPhysicalDeviceProperties");
    real(physical, out);
    if (cardMib() != 0) out->deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
}

extern "C" void vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties* out) {
    static const auto real = wallpaperx::testing::realEntryPoint<PFN_vkGetPhysicalDeviceMemoryProperties>(
        "card_memory_shim", "vkGetPhysicalDeviceMemoryProperties");
    real(physical, out);
    if (cardMib() == 0) return;
    // The card's largest heap; any smaller one of its own stays smaller.
    VkMemoryHeap* largest = nullptr;
    for (uint32_t i = 0; i < out->memoryHeapCount; ++i) {
        VkMemoryHeap& heap = out->memoryHeaps[i];
        if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && (largest == nullptr || heap.size > largest->size)) largest = &heap;
    }
    if (largest != nullptr) largest->size = cardMib() << 20;
}
