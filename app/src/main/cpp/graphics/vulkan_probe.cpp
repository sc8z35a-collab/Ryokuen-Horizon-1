#include "vulkan_probe.hpp"

#include <cstdio>

namespace ryokuen::graphics {

namespace {
constexpr uint32_t makeVulkanVersion(uint32_t major, uint32_t minor, uint32_t patch) noexcept {
    return (major << 22U) | (minor << 12U) | patch;
}
} // namespace

VulkanCapabilityDecision evaluateVulkanCapabilities(const VulkanProbeInput& input) {
    VulkanCapabilityDecision out{};
    const uint32_t minVulkan11 = makeVulkanVersion(1U, 1U, 0U);
    const uint32_t vulkan13 = makeVulkanVersion(1U, 3U, 0U);

    if (input.apiVersion < minVulkan11) {
        out.meetsMinimumBaseline = false;
        out.summaryReason = "Rejected: GPU reports Vulkan < 1.1";
        return out;
    }

    out.meetsMinimumBaseline = true;
    out.useTransientLazilyAllocatedGBuffer = input.hasLazilyAllocatedMemory;
    out.supportsQcomTileShading = (input.apiVersion >= vulkan13) && input.hasQcomTileShading;
    out.supportsQcomTileMemoryHeap = (input.apiVersion >= vulkan13) && input.hasQcomTileMemoryHeap;
    out.supportsAvp2025Core = (input.apiVersion >= vulkan13) &&
                              input.hasVulkanMemoryModel &&
                              input.hasShaderFloatControls &&
                              input.hasHostQueryReset;
    out.enableHostQueryReset = (input.apiVersion >= vulkan13) || input.hasHostQueryReset;
    out.enableGpuDrivenIndirectDraw = (input.apiVersion >= vulkan13) && input.hasDrawIndirectCount;
    out.enableOptionalMeshShaders = (input.apiVersion >= vulkan13) && input.hasMeshShader;
    out.enableOptionalRayQueryReflections =
        (input.apiVersion >= vulkan13) && input.hasRayQuery &&
        input.hasAccelerationStructure && input.hasBufferDeviceAddress;
    out.enableHdr10PqOutput = input.hasHdr10PqSurface;
    out.enableAstcTextures = input.hasAstcLdr;
    out.enableGpuTimestamps = input.hasTimestampQueries;

    // Enable VK_KHR_dynamic_rendering_local_read when Vulkan 1.3 dynamicRendering + local_read are verified
    const bool localReadReady =
        (input.apiVersion >= vulkan13) &&
        (input.hasDynamicRendering || input.apiVersion >= vulkan13) &&
        input.hasDynamicRenderingLocalRead;
    out.deferredPath = localReadReady
                           ? DeferredPathMode::DynamicRenderingLocalRead
                           : DeferredPathMode::TileSubpassFallback;

    char buf[352]{};
    const uint32_t major = (input.apiVersion >> 22U) & 0x7FU;
    const uint32_t minor = (input.apiVersion >> 12U) & 0x3FFU;
    std::snprintf(buf, sizeof(buf),
                  "Device=%s Vulkan=%u.%u TBDRLazy=%d LocalRead=%d QcomTile=%d QTileMem=%d AVP25=%d Indirect=%d RayQuery=%d HDR10=%d",
                  input.deviceName.empty() ? "Unknown" : input.deviceName.c_str(),
                  major, minor,
                  out.useTransientLazilyAllocatedGBuffer ? 1 : 0,
                  (out.deferredPath == DeferredPathMode::DynamicRenderingLocalRead) ? 1 : 0,
                  out.supportsQcomTileShading ? 1 : 0,
                  out.supportsQcomTileMemoryHeap ? 1 : 0,
                  out.supportsAvp2025Core ? 1 : 0,
                  out.enableGpuDrivenIndirectDraw ? 1 : 0,
                  out.enableOptionalRayQueryReflections ? 1 : 0,
                  out.enableHdr10PqOutput ? 1 : 0);
    out.summaryReason = buf;
    return out;
}

} // namespace ryokuen::graphics
