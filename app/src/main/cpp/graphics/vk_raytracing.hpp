#pragma once

#include "../core/math.hpp"
#include "../world/dynamic_entities.hpp"
#include "vk_raytracing_plan.hpp"

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ryokuen::graphics {

struct RtBufferSlice {
    VkBuffer buffer{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkDeviceAddress deviceAddress{0ULL};
    void* mapped{nullptr};
    VkDeviceSize size{0ULL};
};

// Live Vulkan 1.3 VK_KHR_ray_query + VK_KHR_acceleration_structure manager (Q55:A)
// Builds a one-time static city BLAS + vehicle BLAS and refits a bounded 35m dynamic bubble TLAS
// per frame, dispatching shaders/rt_reflections_rq.comp only when ThermalTier::Nominal.
class VulkanRayQueryContext {
public:
    static constexpr uint32_t kMaxDynamicBubbleInstances = 24U;
    static constexpr uint32_t kMaxTotalTlasInstances = 1U + kMaxDynamicBubbleInstances; // 1 static city + 24 dynamic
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
                    uint32_t vehicleIndexCount);

    void updateDescriptorSet(VkDevice device,
                             VkSampler linearSampler,
                             VkSampler nearestSampler,
                             VkImageView hiZView,
                             VkImageView gbuf1View,
                             VkImageView ssrFallbackView,
                             VkImageView rtReflectionOutView);

    void recordBuildTlasAndDispatch(VkCommandBuffer cmd,
                                    const math::Mat4& invViewProj,
                                    const math::Vec3& cameraPos,
                                    const math::Vec3& sunDir,
                                    float rainWetness,
                                    uint32_t halfWidth,
                                    uint32_t halfHeight,
                                    uint32_t frameIndex,
                                    bool enableRayQuery,
                                    const world::DynamicEntitySceneSync& dynamicScene);

    void shutdown(VkDevice device) noexcept;

    [[nodiscard]] bool isReady() const noexcept { return ready_; }
    [[nodiscard]] uint32_t lastBubbleInstanceCount() const noexcept { return lastInstanceCount_; }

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
                        RtBufferSlice& out);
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

    VkAccelerationStructureKHR tlas_{VK_NULL_HANDLE};
    RtBufferSlice tlasBuf_{};
    RtBufferSlice tlasScratchBuf_{};
    RtBufferSlice tlasInstancesBuf_{};
    RtBufferSlice rtParamsUbo_{};

    VkDescriptorSetLayout descLayout_{VK_NULL_HANDLE};
    VkDescriptorPool descPool_{VK_NULL_HANDLE};
    VkDescriptorSet descSet_{VK_NULL_HANDLE};
    VkPipelineLayout pipelineLayout_{VK_NULL_HANDLE};
    VkPipeline pipeline_{VK_NULL_HANDLE};

    uint32_t lastInstanceCount_{0U};
    bool ready_{false};
};

} // namespace ryokuen::graphics
