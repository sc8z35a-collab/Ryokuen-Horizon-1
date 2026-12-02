#pragma once

#include "../core/math.hpp"
#include "../core/thermal_governor.hpp"
#include "../world/city_generator.hpp"
#include "../world/dynamic_entities.hpp"
#include "../world/world_streamer.hpp"
#include "vk_geometry_arena.hpp"
#include "vk_internal_structs.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace ryokuen::graphics {

struct FrustumPlanes {
    // Inward-pointing unit planes: dot(xyz, P) + w >= -radius means visible
    // Order: 0=Left, 1=Right, 2=Bottom, 3=Top, 4=Far(z>=0), 5=Near(z<=w)
    std::array<math::Vec4, 6> planes{};
};

// Extracts exact normalized 6-plane Gribb-Hartmann frustum for Vulkan Reverse-Z [0, 1] depth
// (invariant across Vulkan Pre-Rotation 0/90/180/270 deg clip transforms).
[[nodiscard]] FrustumPlanes extractVulkanReverseZFrustum(const math::Mat4& viewProj) noexcept;

[[nodiscard]] bool sphereIntersectsFrustum(const FrustumPlanes& frustum,
                                           const math::Vec3& center,
                                           float radius) noexcept;

// Transforms a world-space normal into view space using the upper 3x3 of the camera view matrix (Q71:A)
[[nodiscard]] math::Vec3 transformWorldNormalToView(const math::Mat4& view,
                                                    const math::Vec3& worldNormal) noexcept;

// Exact host mirror of shaders/sky_lut.comp inverse UV mapping (Q71:A)
[[nodiscard]] math::Vec2 skyDirToLutUvHost(const math::Vec3& dir) noexcept;

// Packs up to 9 resident GeometryArena slots into ClusterBoundsGpu entries for shaders/gpu_cull.comp (Q73:A)
[[nodiscard]] uint32_t buildArenaCullClusters(
    const std::array<ArenaSlotState, GeometryArenaPlanner::kSlotCount>& slots,
    std::array<ClusterBoundsGpu, GeometryArenaPlanner::kSlotCount>& outClusters,
    float maxVisibleDistanceMeters = 950.0f) noexcept;

// Dynamically streams up to maxLights (<= 32) highest-priority lights every frame from:
//   - Player & NPC vehicle directional headlights (-Z forward spot cone) and taillights (+Z rear cone) (Q86:A)
//   - Active 3x3 streamed district streetlamps & neon signage beacons (isotropic point lights)
//   - Hero-slice landmark lights
// Ranked by camera distance, frustum visibility, and player-vehicle priority with FP16-safe intensity clamping (Q72:A).
[[nodiscard]] uint32_t buildDynamicUrbanLightList(
    const math::Vec3& cameraPos,
    const FrustumPlanes& frustum,
    float timeOfDayHours,
    float rainWetness,
    std::span<const world::CityLightGpu> heroLights,
    std::span<const world::DynamicInstanceGpu> vehicleInstances,
    const world::WorldStreamer& streamer,
    uint32_t maxLights,
    std::array<world::CityLightGpu, 32>& outLights) noexcept;

// Smooth Hermite directional spot-cone attenuation mirror of deferred_lighting.frag / volumetric_fog.comp / rt_reflections_rq.comp (Q86:A)
[[nodiscard]] float computeSpotConeAttenuation(const math::Vec3& lightPos,
                                               const math::Vec3& spotDir,
                                               float cosOuterHalfAngle,
                                               const math::Vec3& samplePos) noexcept;

// Zero-Reallocation Dynamic Resolution Scaling (DRS) sub-rect state coupled to SGSR 2.0 / TAAU (Q84:A)
struct DrsViewportState {
    uint32_t displayWidth{1U};
    uint32_t displayHeight{1U};
    uint32_t renderWidth{1U};
    uint32_t renderHeight{1U};
    uint32_t allocHalfWidth{1U};
    uint32_t allocHalfHeight{1U};
    uint32_t halfRenderWidth{1U};
    uint32_t halfRenderHeight{1U};
    float effectiveScale{1.0f};
    float fullUvScaleX{1.0f};
    float fullUvScaleY{1.0f};
    float fullUvMaxX{1.0f};
    float fullUvMaxY{1.0f};
    float halfUvScaleX{1.0f};
    float halfUvScaleY{1.0f};
    float halfUvMaxX{1.0f};
    float halfUvMaxY{1.0f};
};

[[nodiscard]] DrsViewportState computeDrsViewport(uint32_t displayWidth,
                                                  uint32_t displayHeight,
                                                  float requestedScale) noexcept;

// Thermal-tiered policy gating dynamic vehicle & 16-bone skinned pedestrian CSM shadow casters to Cascades 0..1 (Q85:A)
[[nodiscard]] bool shouldRenderDynamicShadowsForCascade(uint32_t cascadeIndex,
                                                        core::ThermalTier tier,
                                                        bool csmEnabled) noexcept;

// Exact inverse-exponential Froxel slice coordinate mirror of shaders/volumetric_fog.comp & post_agx_hdr.frag (Q78:A)
[[nodiscard]] float computeFroxelSliceZHost(float reverseZDepth,
                                            float cameraNear,
                                            float fogNear,
                                            float fogMaxDist) noexcept;

// Exact host mirror of shaders/auto_exposure_reduce.comp 256-bin trimmed-percentile eye adaptation (Q79:A)
[[nodiscard]] ExposureStateGpu evaluateAutoExposureReduceHost(
    std::span<const uint32_t, 256> histogramBins,
    float prevAdaptedExposure,
    const ExposureReducePushGpu& params) noexcept;

// Energy-conserving Fresnel reflection blend mirror of shaders/post_agx_hdr.frag (Q80:A)
[[nodiscard]] math::Vec3 compositeEnergyConservingReflectionHost(
    const math::Vec3& sceneHdr,
    const math::Vec3& reflHdr,
    float reflConfidence,
    float roughness,
    float nDotV,
    bool isClearCoat,
    float reflectionBlendScale) noexcept;

// Android 17 App Bubbles / PiP / Rapid-Resize swapchain guard (Q82:A)
struct SwapchainResizeDecision {
    bool shouldSkipRendering{false};
    bool shouldRecreateSwapchain{false};
    uint32_t clampedWidth{0U};
    uint32_t clampedHeight{0U};
};

[[nodiscard]] SwapchainResizeDecision evaluateSwapchainResizeGuard(
    uint32_t requestedWidth,
    uint32_t requestedHeight,
    uint32_t currentWidth,
    uint32_t currentHeight,
    uint32_t consecutiveOutOfDateCount) noexcept;

} // namespace ryokuen::graphics
