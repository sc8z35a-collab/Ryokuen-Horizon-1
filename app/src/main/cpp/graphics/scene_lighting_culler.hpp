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

// Phase 9 (Q90:A): Frame-slot & temporal ping-pong descriptor isolation helpers
[[nodiscard]] uint32_t computeDescriptorPingPongIndex(uint32_t frameSlot,
                                                      bool pingPongB,
                                                      uint32_t framesInFlight = 2U) noexcept;

// Phase 9 (Q91:A): Conservative Previous-Frame Hi-Z Occlusion Culling fail-open guard & host projection mirror
struct HiZOcclusionGuardInput {
    bool prevHiZValid{false};
    uint32_t currRenderWidth{0U};
    uint32_t currRenderHeight{0U};
    uint32_t prevRenderWidth{0U};
    uint32_t prevRenderHeight{0U};
    math::Vec3 prevCameraPos{0.0f, 0.0f, 0.0f};
    math::Vec3 currCameraPos{0.0f, 0.0f, 0.0f};
    math::Vec3 prevCameraForward{0.0f, 0.0f, -1.0f};
    math::Vec3 currCameraForward{0.0f, 0.0f, -1.0f};
};

[[nodiscard]] bool shouldEnableHiZOcclusionCulling(const HiZOcclusionGuardInput& input) noexcept;

struct HiZOcclusionProbeResult {
    bool testable{false};
    bool occluded{false};
    float clusterMaxReverseZ{0.0f};
    float selectedMip{0.0f};
    math::Vec2 uvMin{0.0f, 0.0f};
    math::Vec2 uvMax{0.0f, 0.0f};
};

[[nodiscard]] HiZOcclusionProbeResult evaluateConservativeHiZOcclusionHost(
    const math::Mat4& prevViewProj,
    const math::Vec3& cameraPos,
    const math::Vec3& sphereCenter,
    float sphereRadius,
    uint32_t prevHalfRenderWidth,
    uint32_t prevHalfRenderHeight,
    uint32_t maxHiZMip,
    float sampledMinOccluderReverseZ) noexcept;

// Phase 9 (Q92:A): Seamless CSM 15% border cascade blend mirror + thermal-gated Reverse-Z contact shadows
[[nodiscard]] float computeCsmCascadeBlendWeightHost(float viewDist,
                                                     const std::array<float, 4>& splits,
                                                     uint32_t& outPrimaryCascade,
                                                     uint32_t& outNextCascade) noexcept;

[[nodiscard]] float computeContactShadowStrengthHost(core::ThermalTier tier,
                                                     bool csmEnabled,
                                                     float sunElevationY) noexcept;

// Phase 9 (Q93:A): Context-driven DoF & perimeter rain lens droplet policy (packs cleanly in 128B PostPushGpu)
struct PostOpticsDecision {
    float dofFocusDepth{0.0f};
    float dofAperture{0.0f};
    float rainLensStrength{0.0f};
    uint32_t packedHdrModeAndRainPhase{0U}; // bit0=HDR10 PQ, bits 8..23=16-bit rain animation phase
};

[[nodiscard]] PostOpticsDecision computePostOpticsPolicyHost(core::ThermalTier tier,
                                                             float rainWetness,
                                                             float cameraSpeedMps,
                                                             bool scannerActive,
                                                             bool hdr10Enabled,
                                                             float elapsedSeconds) noexcept;

// Phase 10 (Q96:A): Temporal Reflection Accumulation + 3x3 Variance Clipping host mirror
struct TemporalReflectionInput {
    math::Vec3 spatialRgb{0.0f, 0.0f, 0.0f};
    float spatialConf{0.0f};
    math::Vec3 neighborhoodMean{0.0f, 0.0f, 0.0f};
    math::Vec3 neighborhoodStdDev{0.0f, 0.0f, 0.0f};
    math::Vec3 prevHistoryRgb{0.0f, 0.0f, 0.0f};
    float prevHistoryConf{0.0f};
    math::Vec2 currUv{0.5f, 0.5f};
    math::Vec2 velocityUv{0.0f, 0.0f};
    float centerRoughness{0.15f};
    float spatialWeightSum{1.0f};
    float temporalAlpha{0.14f};
    float varianceGamma{1.35f};
    bool resetHistory{false};
};

struct TemporalReflectionResult {
    math::Vec3 rgb{0.0f, 0.0f, 0.0f};
    float confidence{0.0f};
    bool usedHistory{false};
    float effectiveAlpha{1.0f};
};

[[nodiscard]] TemporalReflectionResult evaluateTemporalReflectionHost(
    const TemporalReflectionInput& input) noexcept;

// Phase 10 (Q97:A): Temporal 3D Froxel Volumetric Fog reprojection guard & host mirror
struct FroxelTemporalGuardInput {
    bool prevFroxelValid{false};
    math::Vec3 prevCameraPos{0.0f, 0.0f, 0.0f};
    math::Vec3 currCameraPos{0.0f, 0.0f, 0.0f};
    math::Vec3 prevCameraForward{0.0f, 0.0f, -1.0f};
    math::Vec3 currCameraForward{0.0f, 0.0f, -1.0f};
    float prevFogMaxDist{180.0f};
    float currFogMaxDist{180.0f};
};

[[nodiscard]] bool shouldEnableTemporalFroxelHistory(
    const FroxelTemporalGuardInput& input) noexcept;

struct FroxelReprojectionResult {
    bool valid{false};
    math::Vec3 prevUvw{0.0f, 0.0f, 0.0f};
    float prevLinearDist{0.0f};
};

[[nodiscard]] FroxelReprojectionResult evaluateTemporalFroxelReprojectionHost(
    const math::Mat4& prevViewProj,
    const math::Vec3& worldSamplePos,
    float prevFogNear,
    float prevFogMaxDist) noexcept;

// Phase 10 (Q98:A): Underpass shelter masking, depth-occluded parallax rain & HLOD horizon aerial fade mirrors
[[nodiscard]] bool isPointInsideUnderpassShelter(const math::Vec3& worldPos) noexcept;

[[nodiscard]] uint32_t evaluateParallaxRainLayerMaskHost(const math::Vec3& camPos,
                                                         const math::Vec3& rayDir,
                                                         float sceneDist,
                                                         float rainWetness) noexcept;

[[nodiscard]] float computeHlodHorizonFadeHost(float cameraDistanceMeters,
                                               float worldHeightY,
                                               float rainWetness) noexcept;

// Phase 11 (Q102:A, Q105:A): Hierarchical 5-Mip Reverse-Z Hi-Z SSR Traversal & TDR Step-Cap Host Mirror
using HiZClosestDepthFn = float (*)(math::Vec2 drsHalfUv, uint32_t mip, const void* userCtx) noexcept;

inline constexpr uint32_t kMaxHiZSsrSteps = 32U;
inline constexpr uint32_t kMinHiZSsrSteps = 4U;

struct HiZSsrTraversalInput {
    math::Vec3 rayStartUvZ{0.5f, 0.5f, 0.5f}; // xy=logicalUv [0..1], z=Reverse-Z (0..1]
    math::Vec3 rayEndUvZ{0.8f, 0.5f, 0.2f};
    uint32_t halfRenderWidth{640U};
    uint32_t halfRenderHeight{360U};
    uint32_t maxHiZMip{4U};
    float thickness{0.045f};
    math::Vec2 drsHalfUvScale{1.0f, 1.0f};
    math::Vec2 drsHalfUvMax{1.0f, 1.0f};
    float initialJitter{0.5f};
    HiZClosestDepthFn sampleClosestReverseZ{nullptr};
    const void* sampleCtx{nullptr};
    uint32_t maxSteps{kMaxHiZSsrSteps}; // Dynamic budget from RenderGraphSchedule::ssrMaxSteps, clamped [4..32] (Q107:A)
};

struct HiZSsrTraversalResult {
    bool hit{false};
    math::Vec2 hitLogicalUv{0.0f, 0.0f};
    float hitT{1.0f};
    uint32_t stepsExecuted{0U};
    uint32_t maxMipReached{0U};
    bool clampedToDrsBounds{true};
};

[[nodiscard]] HiZSsrTraversalResult evaluateHiZSsrTraversalHost(
    const HiZSsrTraversalInput& input) noexcept;

[[nodiscard]] float computeSsrRoughnessConeRadiusHost(float hitScreenDist,
                                                      float roughness) noexcept;

// Phase 11 (Q103:A): Instance-Tagged GGX Roughness-Cone Ray Query & Thermal-Gated Sky-Visibility Bounce
enum class RtInstanceMaterialClass : uint8_t {
    HeroCity = 0,
    DynamicVehicle = 1,
    DynamicPedestrian = 2,
    StreamedArenaCell = 3
};

struct RtInstanceSurfelPolicy {
    RtInstanceMaterialClass materialClass{RtInstanceMaterialClass::HeroCity};
    uint32_t districtMod{0U};
    float specBoost{1.0f};
    bool allowArchitecturalWindows{true};
};

[[nodiscard]] RtInstanceSurfelPolicy classifyRtInstanceCustomIndexHost(uint32_t customIdx) noexcept;

[[nodiscard]] bool shouldEnableRtSkyVisibilityBounce(core::ThermalTier tier,
                                                     bool rtEnabled) noexcept;

[[nodiscard]] math::Vec3 computeRtGgxReflectionRayHost(const math::Vec3& V,
                                                       const math::Vec3& N,
                                                       float roughness,
                                                       math::Vec2 xi) noexcept;

// Phase 12 (Q107:A): Bit-depth-aware Triangular-PDF OLED dithering host mirror of shaders/post_agx_hdr.frag
// Returns symmetric Triangular-PDF offset strictly within [-1/255, +1/255] (8-bit sRGB) or [-1/1023, +1/1023] (10-bit PQ).
[[nodiscard]] float computeTriangularOledDitherHost(float pixelX,
                                                    float pixelY,
                                                    uint32_t framePhase,
                                                    bool hdr10Pq) noexcept;

// Phase 12 (Q108:A): Deterministic Storm Lightning & Physically Delayed (d / 343 m/s) Thunder Scheduler
struct StormLightningState {
    float flashIntensity{0.0f};        // [0..1] fed to SkyLutUniformsGpu::weatherParams[3]
    float thunderTriggerGain{0.0f};    // [0..1] one-shot impulse when acoustic wave arrives (t >= d / 343 m/s)
    float thunderAzimuthRad{0.0f};     // world azimuth [-pi..pi]
    float thunderDistanceMeters{0.0f}; // [350..1400] m
    bool strikePendingThunder{false};
    uint32_t totalStrikes{0U};
};

class StormLightningScheduler {
public:
    static constexpr float kRainTriggerThreshold = 0.72f;
    static constexpr float kSpeedOfSoundMps = 343.0f; // 20 C air acoustic propagation (~2.92 s/km)

    StormLightningScheduler() noexcept = default;
    explicit StormLightningScheduler(uint32_t seed) noexcept : rngState_(seed != 0U ? seed : 0x51A7F00DU) {}

    void reset(uint32_t seed = 0x51A7F00DU) noexcept;

    [[nodiscard]] StormLightningState update(float dtSeconds,
                                             float rainWetness,
                                             core::ThermalTier tier) noexcept;

    [[nodiscard]] float currentFlashIntensity() const noexcept { return flashIntensity_; }
    [[nodiscard]] bool hasPendingThunder() const noexcept { return pendingThunder_; }
    [[nodiscard]] float pendingThunderDelaySeconds() const noexcept { return pendingThunderDelaySec_; }
    [[nodiscard]] uint32_t totalStrikes() const noexcept { return totalStrikes_; }

private:
    float nextUnitFloat() noexcept;

    uint32_t rngState_{0x51A7F00DU};
    float nextStrikeCooldownSec_{5.5f};
    float flashIntensity_{0.0f};
    bool pendingThunder_{false};
    float pendingThunderDelaySec_{0.0f};
    float pendingThunderDistMeters_{0.0f};
    float pendingThunderAzimuthRad_{0.0f};
    uint32_t totalStrikes_{0U};
};

// Phase 13 (Q112:A): Concrete underpass dry-asphalt shelter & zero-UBO storm lightning surface irradiance mirrors
[[nodiscard]] float computeUnderpassDryShelterHost(const math::Vec3& worldPos) noexcept;

[[nodiscard]] float computeEffectiveAsphaltWetnessHost(const math::Vec3& worldPos,
                                                       float rainWetness) noexcept;

[[nodiscard]] float computeLightningSurfaceIrradianceHost(float flashIntensity,
                                                          const math::Vec3& worldPos,
                                                          float normalY,
                                                          float rainWetness) noexcept;

// Phase 15 (Q122:A): Unified SGSR 2.0 / TAAU temporal history reset guard
// Forces history reset after swapchain resize/recreation, SGSR2 <-> TAAU fallback switch,
// save-restore / vehicle-summon camera teleports (>8m), sharp camera cuts, or non-finite poses.
struct TemporalUpscaleResetInput {
    bool prevHistoryValid{false};
    bool prevUsedSgsr2{true};
    bool currUsedSgsr2{true};
    uint32_t prevDisplayWidth{0U};
    uint32_t prevDisplayHeight{0U};
    uint32_t currDisplayWidth{0U};
    uint32_t currDisplayHeight{0U};
    math::Vec3 prevCameraPos{0.0f, 0.0f, 0.0f};
    math::Vec3 currCameraPos{0.0f, 0.0f, 0.0f};
    math::Vec3 prevCameraForward{0.0f, 0.0f, -1.0f};
    math::Vec3 currCameraForward{0.0f, 0.0f, -1.0f};
};

[[nodiscard]] bool shouldResetTemporalUpscaleHistory(const TemporalUpscaleResetInput& input) noexcept;

} // namespace ryokuen::graphics
