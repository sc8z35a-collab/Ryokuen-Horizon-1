#pragma once

#include "../core/math.hpp"
#include "../core/memory_budget.hpp"
#include "../world/dynamic_entities.hpp"
#include "vk_geometry_arena.hpp"
#include "vk_raytracing_plan.hpp"

#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ryokuen::graphics {

struct RtBufferSlice {
    VkBuffer buffer{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkDeviceAddress deviceAddress{0ULL};
    VkDeviceAddress alignedDeviceAddress{0ULL};
    void* mapped{nullptr};
    VkDeviceSize size{0ULL};
    VkDeviceSize allocatedBytes{0ULL};
};

// Live Vulkan 1.3 VK_KHR_ray_query + VK_KHR_acceleration_structure manager (Q55:A, Q74:A, Q139:A)
// Maintains static hero-city BLAS + vehicle BLAS + up to 9 pre-allocated per-slot async Arena BLAS
// (1-cell/frame closest-first GPU build, zero gameplay vkAllocateMemory), enforces
// minAccelerationStructureScratchOffsetAlignment, tracks all RT VRAM in GpuBudgetTracker,
// and refits the bounded 35m TLAS per frame.
class VulkanRayQueryContext {
public:
    static constexpr uint32_t kFramesInFlight = 2U;
    static constexpr uint32_t kMaxArenaBlasSlots = GeometryArenaPlanner::kSlotCount;
    static constexpr uint32_t kMaxDynamicBubbleInstances = 24U;
    static constexpr uint32_t kMaxTotalTlasInstances =
        1U + kMaxArenaBlasSlots + kMaxDynamicBubbleInstances; // 1 hero + 9 arena + 24 dynamic = 34
    static constexpr float kBubbleRadiusMeters = 35.0f;

    VulkanRayQueryContext() = default;
    ~VulkanRayQueryContext() = default;

    VulkanRayQueryContext(const VulkanRayQueryContext&) = delete;
    VulkanRayQueryContext& operator=(const VulkanRayQueryContext&) = delete;

    bool initialize(VkPhysicalDevice physDevice,
                    VkDevice device,
                    VkQueue graphicsQueue,
                    VkCommandPool commandPool,
                    VkPipelineCache pipelineCache,
                    std::span<const std::byte> rtShaderSpv,
                    VkBuffer cityVertexBuffer,
                    uint32_t cityVertexCount,
                    uint32_t cityVertexStride,
                    VkBuffer cityIndexBuffer,
                    uint32_t cityIndexCount,
                    VkBuffer vehicleVertexBuffer,
                    uint32_t vehicleVertexCount,
                    VkBuffer vehicleIndexBuffer,
                    uint32_t vehicleIndexCount,
                    VkBuffer arenaVertexBuffer = VK_NULL_HANDLE,
                    VkBuffer arenaIndexBuffer = VK_NULL_HANDLE,
                    core::MemoryBudgetManager* budget = nullptr);

    void updateDescriptorSet(VkDevice device,
                             VkSampler linearSampler,
                             VkSampler nearestSampler,
                             VkSampler skyLutSampler,
                             VkImageView hiZView,
                             VkImageView gbuf1View,
                             VkImageView ssrFallbackView,
                             VkImageView rtReflectionOutView,
                             VkImageView skyLutView,
                             const std::array<VkBuffer, kFramesInFlight>& lightBuffers,
                             VkDeviceSize lightBufferBytes);

    void recordBuildTlasAndDispatch(VkCommandBuffer cmd,
                                    uint32_t frameSlot,
                                    const math::Mat4& invViewProj,
                                    const math::Vec3& cameraPos,
                                    const math::Vec3& sunDir,
                                    const math::Vec3& sunColor,
                                    float rainWetness,
                                    uint32_t activeLightCount,
                                    uint32_t halfWidth,
                                    uint32_t halfHeight,
                                    const std::array<float, 4>& drsFullUvBounds,
                                    const std::array<float, 4>& drsHalfUvBounds,
                                    uint32_t frameIndex,
                                    bool enableRayQuery,
                                    bool enableSkyVisBounce,
                                    const world::DynamicEntitySceneSync& dynamicScene,
                                    const std::array<ArenaSlotState, kMaxArenaBlasSlots>& arenaSlots);

    void shutdown(VkDevice device) noexcept;

    [[nodiscard]] bool isReady() const noexcept { return ready_; }
    [[nodiscard]] uint32_t lastBubbleInstanceCount() const noexcept { return lastInstanceCount_; }
    [[nodiscard]] uint32_t builtArenaBlasCount() const noexcept { return arenaBlasPlanner_.builtSlotCount(); }
    [[nodiscard]] uint32_t allocatedArenaBlasSlots() const noexcept { return allocatedArenaBlasSlots_; }
    [[nodiscard]] uint64_t trackedRtVramBytes() const noexcept { return rtBudgetTracker_.trackedTotalBytes(); }
    [[nodiscard]] VkDeviceSize minScratchOffsetAlignment() const noexcept { return minScratchAlign_; }

private:
    uint32_t findMemoryType(VkPhysicalDevice physDevice,
                            uint32_t typeFilter,
                            VkMemoryPropertyFlags properties) const;
    bool createRtBuffer(VkPhysicalDevice physDevice,
                        VkDevice device,
                        VkDeviceSize size,
                        VkBufferUsageFlags usage,
                        VkMemoryPropertyFlags properties,
                        bool keepMapped,
                        RtBufferSlice& out,
                        VkDeviceSize requiredDeviceAddressAlign = 1ULL,
                        bool trackInPersistentBudget = true);
    void destroyRtBuffer(VkDevice device, RtBufferSlice& buf) noexcept;
    bool buildStaticBlas(VkPhysicalDevice physDevice,
                         VkDevice device,
                         VkQueue queue,
                         VkCommandPool cmdPool,
                         VkBuffer vertexBuffer,
                         uint32_t vertexCount,
                         uint32_t vertexStride,
                         VkBuffer indexBuffer,
                         uint32_t indexCount,
                         VkAccelerationStructureKHR& outAs,
                         RtBufferSlice& outAsBuf,
                         VkDeviceAddress& outAsAddr);
    void initializeArenaBlasPool(VkPhysicalDevice physDevice,
                                 VkDevice device,
                                 VkBuffer arenaVertexBuffer,
                                 VkBuffer arenaIndexBuffer,
                                 uint32_t vertexStride);

    core::MemoryBudgetManager* budgetRef_{nullptr};
    core::GpuBudgetTracker rtBudgetTracker_{};
    VkDeviceSize minScratchAlign_{256ULL};

    PFN_vkGetBufferDeviceAddress pfnGetBufferDeviceAddress_{nullptr};
    PFN_vkCreateAccelerationStructureKHR pfnCreateAs_{nullptr};
    PFN_vkDestroyAccelerationStructureKHR pfnDestroyAs_{nullptr};
    PFN_vkGetAccelerationStructureBuildSizesKHR pfnGetAsBuildSizes_{nullptr};
    PFN_vkGetAccelerationStructureDeviceAddressKHR pfnGetAsDeviceAddress_{nullptr};
    PFN_vkCmdBuildAccelerationStructuresKHR pfnCmdBuildAs_{nullptr};

    VkAccelerationStructureKHR cityBlas_{VK_NULL_HANDLE};
    RtBufferSlice cityBlasBuf_{};
    VkDeviceAddress cityBlasAddr_{0ULL};

    VkAccelerationStructureKHR vehicleBlas_{VK_NULL_HANDLE};
    RtBufferSlice vehicleBlasBuf_{};
    VkDeviceAddress vehicleBlasAddr_{0ULL};

    // Pre-allocated bounded per-slot async Arena BLAS pool (Q74:A)
    VkDeviceAddress arenaVbAddr_{0ULL};
    VkDeviceAddress arenaIbAddr_{0ULL};
    uint32_t arenaVertexStride_{64U};
    uint32_t allocatedArenaBlasSlots_{0U};
    std::array<VkAccelerationStructureKHR, kMaxArenaBlasSlots> arenaBlas_{};
    std::array<RtBufferSlice, kMaxArenaBlasSlots> arenaBlasBufs_{};
    std::array<VkDeviceAddress, kMaxArenaBlasSlots> arenaBlasAddrs_{};
    std::array<RtBufferSlice, kFramesInFlight> arenaBlasScratchBufs_{};
    ArenaBlasBudgetPlanner arenaBlasPlanner_{};

    // Phase 9 (Q90:A): Full kFramesInFlight double-buffering eliminates CPU/GPU WRITE_AFTER_READ hazards
    std::array<VkAccelerationStructureKHR, kFramesInFlight> tlas_{};
    std::array<RtBufferSlice, kFramesInFlight> tlasBufs_{};
    std::array<RtBufferSlice, kFramesInFlight> tlasScratchBufs_{};
    std::array<RtBufferSlice, kFramesInFlight> tlasInstancesBufs_{};
    std::array<RtBufferSlice, kFramesInFlight> rtParamsUbos_{};

    VkDescriptorSetLayout descLayout_{VK_NULL_HANDLE};
    VkDescriptorPool descPool_{VK_NULL_HANDLE};
    std::array<VkDescriptorSet, kFramesInFlight> descSets_{};
    VkPipelineLayout pipelineLayout_{VK_NULL_HANDLE};
    VkPipeline pipeline_{VK_NULL_HANDLE};

    uint32_t lastInstanceCount_{0U};
    bool ready_{false};
};

} // namespace ryokuen::graphics
