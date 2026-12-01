#pragma once

#include "render_graph.hpp"

#include <cstdint>
#include <vector>

#ifdef __ANDROID__
#include <vulkan/vulkan.h>
#endif

namespace ryokuen::graphics {

struct PhysicalAliasRequest {
    RgResourceId resource{kInvalidRgResource};
    uint32_t memoryTypeIndex{0U};
    uint64_t sizeBytes{0ULL};
    uint64_t alignmentBytes{65536ULL};
    uint32_t firstOrder{0U};
    uint32_t lastOrder{0U};
};

struct PhysicalAliasBinding {
    RgResourceId resource{kInvalidRgResource};
    uint32_t heapIndex{0U};
    uint32_t memoryTypeIndex{0U};
    uint64_t offsetBytes{0ULL};
    uint64_t sizeBytes{0ULL};
    uint32_t firstOrder{0U};
    uint32_t lastOrder{0U};
};

struct PhysicalAliasHeap {
    uint32_t heapIndex{0U};
    uint32_t memoryTypeIndex{0U};
    uint64_t totalBytes{0ULL};
};

struct PhysicalAliasPlan {
    bool valid{false};
    std::vector<PhysicalAliasHeap> heaps;
    std::vector<PhysicalAliasBinding> bindings;
    uint64_t unaliasedBytes{0ULL};
    uint64_t aliasedBytes{0ULL};
};

// Pure host-testable physical VkDeviceMemory heap packer (Q55:A)
// Groups transient resources by compatible Vulkan memoryTypeIndex, packs non-overlapping
// RenderGraph lifetimes into shared 64KB-aligned heaps, and guarantees zero live overlap.
PhysicalAliasPlan computePhysicalAliasPlan(const std::vector<PhysicalAliasRequest>& requests);

#ifdef __ANDROID__
// Live Android Vulkan shared VkDeviceMemory heap manager for Render Graph transient images (Q55:A)
class VulkanAliasedMemoryPool {
public:
    VulkanAliasedMemoryPool() = default;
    ~VulkanAliasedMemoryPool() = default;

    VulkanAliasedMemoryPool(const VulkanAliasedMemoryPool&) = delete;
    VulkanAliasedMemoryPool& operator=(const VulkanAliasedMemoryPool&) = delete;

    bool allocateAndBindImages(VkDevice device,
                               const PhysicalAliasPlan& plan,
                               const std::vector<std::pair<RgResourceId, VkImage>>& images);

    void destroy(VkDevice device) noexcept;

    [[nodiscard]] uint64_t allocatedBytes() const noexcept { return totalAllocatedBytes_; }
    [[nodiscard]] uint32_t heapCount() const noexcept { return static_cast<uint32_t>(heaps_.size()); }

private:
    std::vector<VkDeviceMemory> heaps_;
    uint64_t totalAllocatedBytes_{0ULL};
};
#endif

} // namespace ryokuen::graphics
