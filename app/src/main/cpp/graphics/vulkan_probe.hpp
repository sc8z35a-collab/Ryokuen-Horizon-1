#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ryokuen::graphics {

// Pure capability descriptor decoupled from VkPhysicalDevice for host unit testing
struct VulkanProbeInput {
    uint32_t apiVersion{0U};
    uint32_t vendorId{0U};
    std::string deviceName;
    bool hasLazilyAllocatedMemory{false};
    bool hasDynamicRendering{false};
    bool hasDynamicRenderingLocalRead{false};
    bool hasQcomTileShading{false};
    bool hasQcomTileMemoryHeap{false};
    bool hasVulkanMemoryModel{false};
    bool hasShaderFloatControls{false};
    bool hasHostQueryReset{false};
    bool hasRayQuery{false};
    bool hasAccelerationStructure{false};
    bool hasBufferDeviceAddress{false};
    bool hasMeshShader{false};
    bool hasDrawIndirectCount{false};
    bool hasHdr10PqSurface{false};
    bool hasAstcLdr{false};
    bool hasTimestampQueries{false};
};

enum class DeferredPathMode : uint8_t {
    TileSubpassFallback = 0,      // Standard Vulkan 1.1+ TBDR RenderPass Subpass (widest driver safety)
    DynamicRenderingLocalRead = 1 // VK_KHR_dynamic_rendering_local_read on-chip tile path (Q65:A)
};

struct VulkanCapabilityDecision {
    bool meetsMinimumBaseline{false};
    DeferredPathMode deferredPath{DeferredPathMode::TileSubpassFallback};
    bool useTransientLazilyAllocatedGBuffer{false};
    bool supportsQcomTileShading{false};
    bool supportsQcomTileMemoryHeap{false};
    bool supportsAvp2025Core{false};
    bool enableHostQueryReset{false};
    bool enableGpuDrivenIndirectDraw{false};
    bool enableOptionalMeshShaders{false};
    bool enableOptionalRayQueryReflections{false};
    bool enableHdr10PqOutput{false};
    bool enableAstcTextures{false};
    bool enableGpuTimestamps{false};
    std::string summaryReason;
};

// Runtime capability resolver enforcing safe fallbacks across Adreno / Mali / Immortalis / Xclipse drivers
VulkanCapabilityDecision evaluateVulkanCapabilities(const VulkanProbeInput& input);

} // namespace ryokuen::graphics
