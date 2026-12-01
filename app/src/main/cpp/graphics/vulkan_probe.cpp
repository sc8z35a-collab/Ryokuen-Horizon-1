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
    out.enableGpuDrivenIndirectDraw = (input.apiVersion >= vulkan13) && input.hasDrawIndirectCount;
    out.enableOptionalMeshShaders = (input.apiVersion >= vulkan13) && input.hasMeshShader;
    out.enableOptionalRayQueryReflections =
        (input.apiVersion >= vulkan13) && input.hasRayQuery &&
        input.hasAccelerationStructure && input.hasBufferDeviceAddress;
    out.enableHdr10PqOutput = input.hasHdr10PqSurface;
    out.enableAstcTextures = input.hasAstcLdr;
    out.enableGpuTimestamps = input.hasTimestampQueries;

    // Prefer TileSubpass in Phase 1 while signaling Local Read readiness for Phase 2 RenderGraph
    out.deferredPath = input.hasDynamicRenderingLocalRead
                           ? DeferredPathMode::DynamicRenderingLocalRead
                           : DeferredPathMode::TileSubpassFallback;

    char buf[256]{};
    const uint32_t major = (input.apiVersion >> 22U) & 0x7FU;
    const uint32_t minor = (input.apiVersion >> 12U) & 0x3FFU;
    std::snprintf(buf, sizeof(buf),
                  "Device=%s Vulkan=%u.%u TBDRLazy=%d LocalRead=%d Indirect=%d Mesh=%d RayQuery=%d HDR10=%d",
                  input.deviceName.empty() ? "Unknown" : input.deviceName.c_str(),
                  major, minor,
                  out.useTransientLazilyAllocatedGBuffer ? 1 : 0,
                  (out.deferredPath == DeferredPathMode::DynamicRenderingLocalRead) ? 1 : 0,
                  out.enableGpuDrivenIndirectDraw ? 1 : 0,
                  out.enableOptionalMeshShaders ? 1 : 0,
                  out.enableOptionalRayQueryReflections ? 1 : 0,
                  out.enableHdr10PqOutput ? 1 : 0);
    out.summaryReason = buf;
    return out;
}

} // namespace ryokuen::graphics
