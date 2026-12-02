#include "vk_memory_pool.hpp"

#include <algorithm>
#include <limits>
#include <unordered_map>

namespace ryokuen::graphics {

namespace {

bool checkedAddU64(uint64_t a, uint64_t b, uint64_t& out) noexcept {
    if (b > (std::numeric_limits<uint64_t>::max() - a)) {
        return false;
    }
    out = a + b;
    return true;
}

bool checkedAlignUp64(uint64_t value, uint64_t alignment, uint64_t& out) noexcept {
    const uint64_t a = std::max<uint64_t>(alignment, 65536ULL);
    uint64_t padded = 0ULL;
    if (!checkedAddU64(value, a - 1ULL, padded)) {
        return false;
    }
    out = (padded / a) * a;
    return true;
}

bool lifetimesOverlap(uint32_t aFirst, uint32_t aLast, uint32_t bFirst, uint32_t bLast) noexcept {
    return !(aLast < bFirst || bLast < aFirst);
}

} // namespace

PhysicalAliasPlan computePhysicalAliasPlan(const std::vector<PhysicalAliasRequest>& requests) {
    PhysicalAliasPlan plan{};
    if (requests.empty()) {
        plan.valid = true;
        return plan;
    }

    // Group requests by Vulkan memoryTypeIndex so every VkImage bound to a heap satisfies memoryTypeBits
    std::unordered_map<uint32_t, std::vector<PhysicalAliasRequest>> byMemType;
    for (const auto& r : requests) {
        if (r.sizeBytes == 0ULL || r.firstOrder > r.lastOrder) {
            return plan; // Fail-closed on invalid request
        }
        uint64_t reqAligned = 0ULL;
        if (!checkedAlignUp64(r.sizeBytes, r.alignmentBytes, reqAligned) ||
            !checkedAddU64(plan.unaliasedBytes, reqAligned, plan.unaliasedBytes)) {
            plan = PhysicalAliasPlan{};
            return plan;
        }
        byMemType[r.memoryTypeIndex].push_back(r);
    }

    // Deterministic memoryTypeIndex ordering
    std::vector<uint32_t> memTypes;
    memTypes.reserve(byMemType.size());
    for (const auto& kv : byMemType) {
        memTypes.push_back(kv.first);
    }
    std::sort(memTypes.begin(), memTypes.end());

    struct PlacedSpan {
        uint64_t start{0ULL};
        uint64_t end{0ULL};
        uint32_t firstOrder{0U};
        uint32_t lastOrder{0U};
    };

    for (uint32_t memType : memTypes) {
        auto& group = byMemType[memType];
        // Largest-first descending improves 1D interval packing density
        std::sort(group.begin(), group.end(), [](const PhysicalAliasRequest& a, const PhysicalAliasRequest& b) {
            if (a.sizeBytes != b.sizeBytes) return a.sizeBytes > b.sizeBytes;
            return a.firstOrder < b.firstOrder;
        });

        const uint32_t heapIndex = static_cast<uint32_t>(plan.heaps.size());
        std::vector<PlacedSpan> placed;
        uint64_t heapHighWater = 0ULL;

        for (const auto& req : group) {
            const uint64_t alignStep = std::max<uint64_t>(req.alignmentBytes, 65536ULL);
            uint64_t alignedSize = 0ULL;
            if (!checkedAlignUp64(req.sizeBytes, alignStep, alignedSize)) {
                plan = PhysicalAliasPlan{};
                return plan;
            }

            // Candidate offsets: 0 plus every end of an existing span (strictly aligned to alignStep)
            std::vector<uint64_t> candidates{0ULL};
            candidates.reserve(placed.size() + 1U);
            for (const auto& sp : placed) {
                uint64_t alignedCand = 0ULL;
                if (!checkedAlignUp64(sp.end, alignStep, alignedCand)) {
                    plan = PhysicalAliasPlan{};
                    return plan;
                }
                candidates.push_back(alignedCand);
            }
            std::sort(candidates.begin(), candidates.end());
            candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

            uint64_t chosenOffset = 0ULL;
            if (!checkedAlignUp64(heapHighWater, alignStep, chosenOffset)) {
                plan = PhysicalAliasPlan{};
                return plan;
            }
            for (uint64_t cand : candidates) {
                uint64_t candEnd = 0ULL;
                if (!checkedAddU64(cand, alignedSize, candEnd)) {
                    plan = PhysicalAliasPlan{};
                    return plan;
                }
                bool conflict = false;
                for (const auto& sp : placed) {
                    if (!lifetimesOverlap(req.firstOrder, req.lastOrder, sp.firstOrder, sp.lastOrder)) {
                        continue;
                    }
                    if (!(candEnd <= sp.start || cand >= sp.end)) {
                        conflict = true;
                        break;
                    }
                }
                if (!conflict) {
                    chosenOffset = cand;
                    break;
                }
            }

            uint64_t endByte = 0ULL;
            if (!checkedAddU64(chosenOffset, alignedSize, endByte)) {
                plan = PhysicalAliasPlan{};
                return plan;
            }
            placed.push_back({chosenOffset, endByte, req.firstOrder, req.lastOrder});
            heapHighWater = std::max(heapHighWater, endByte);

            PhysicalAliasBinding b{};
            b.resource = req.resource;
            b.heapIndex = heapIndex;
            b.memoryTypeIndex = memType;
            b.offsetBytes = chosenOffset;
            b.sizeBytes = alignedSize;
            b.firstOrder = req.firstOrder;
            b.lastOrder = req.lastOrder;
            plan.bindings.push_back(b);
        }

        if (!checkedAddU64(plan.aliasedBytes, heapHighWater, plan.aliasedBytes)) {
            plan = PhysicalAliasPlan{};
            return plan;
        }
        plan.heaps.push_back({heapIndex, memType, heapHighWater});
    }

    plan.valid = true;
    return plan;
}

#ifdef __ANDROID__
bool VulkanAliasedMemoryPool::allocateAndBindImages(
    VkDevice device,
    const PhysicalAliasPlan& plan,
    const std::vector<std::pair<RgResourceId, VkImage>>& images) {
    destroy(device);
    if (!plan.valid || device == VK_NULL_HANDLE) {
        return false;
    }

    heaps_.resize(plan.heaps.size(), VK_NULL_HANDLE);
    for (size_t i = 0; i < plan.heaps.size(); ++i) {
        if (plan.heaps[i].totalBytes == 0ULL) {
            continue;
        }
        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = plan.heaps[i].totalBytes;
        allocInfo.memoryTypeIndex = plan.heaps[i].memoryTypeIndex;
        if (vkAllocateMemory(device, &allocInfo, nullptr, &heaps_[i]) != VK_SUCCESS) {
            destroy(device);
            return false;
        }
        totalAllocatedBytes_ += plan.heaps[i].totalBytes;
    }

    std::unordered_map<RgResourceId, VkImage> imgMap;
    imgMap.reserve(images.size());
    for (const auto& p : images) {
        imgMap.emplace(p.first, p.second);
    }

    for (const auto& b : plan.bindings) {
        auto it = imgMap.find(b.resource);
        if (it == imgMap.end() || b.heapIndex >= heaps_.size() || heaps_[b.heapIndex] == VK_NULL_HANDLE) {
            destroy(device);
            return false;
        }
        if (vkBindImageMemory(device, it->second, heaps_[b.heapIndex], b.offsetBytes) != VK_SUCCESS) {
            destroy(device);
            return false;
        }
    }

    return true;
}

void VulkanAliasedMemoryPool::destroy(VkDevice device) noexcept {
    if (device != VK_NULL_HANDLE) {
        for (VkDeviceMemory mem : heaps_) {
            if (mem != VK_NULL_HANDLE) {
                vkFreeMemory(device, mem, nullptr);
            }
        }
    }
    heaps_.clear();
    totalAllocatedBytes_ = 0ULL;
}
#endif

} // namespace ryokuen::graphics
