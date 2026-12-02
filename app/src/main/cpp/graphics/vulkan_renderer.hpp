#pragma once

#include "../assets/asset_loader.hpp"
#include "../audio/spatial_audio_engine.hpp"
#include "../core/asset_integrity.hpp"
#include "../core/math.hpp"
#include "../core/memory_budget.hpp"
#include "../core/pso_cache_envelope.hpp"
#include "../core/render_graph_governor.hpp"
#include "../core/telemetry.hpp"
#include "../core/thermal_governor.hpp"
#include "../gameplay/mission_director.hpp"
#include "../world/city_generator.hpp"
#include "../world/dynamic_entities.hpp"
#include "../world/world_streamer.hpp"
#include "csm_calculator.hpp"
#include "render_graph.hpp"
#include "scene_lighting_culler.hpp"
#include "vk_debug_markers.hpp"
#include "vk_geometry_arena.hpp"
#include "vk_memory_pool.hpp"
#include "vk_raytracing.hpp"
#include "vulkan_probe.hpp"

#include <android/asset_manager.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ryokuen::graphics {

struct FrameUniformBufferGpu {
    float viewProj[16];
    float invViewProj[16];
    float prevViewProj[16];
    float cameraPosTime[4];
    float sunDirIntensity[4];
    float weatherParams[4];
    float screenParams[4];
    float jitterParams[4];
    float audioReactiveParams[4]; // x=rainImpact, y=lowFreqRumble, z=engineHarmonic, w=thermalFogFloor
    uint32_t activeLightCount;
    uint32_t qualityFlags;        // bit 0x100 = RenderGraph linear HDR post path
    uint32_t frameIndex;
    uint32_t lightningFlashBits;  // IEEE-754 float bits of safeLightningFlash [0..1] (zero-UBO expansion, Q112:A)
};
static_assert(sizeof(FrameUniformBufferGpu) == 304U, "FrameUniformBufferGpu must match FrameUniforms std140");

struct LightUniformBufferGpu {
    world::CityLightGpu lights[32];
};

struct CsmUniformBufferGpu {
    float cascadeViewProj[kCsmCascadeCount][16];
    float cascadeSplits[4];
    float shadowSettings[4]; // x=texelSize, y=normalBias, z=enableCsm(0/1), w=contactShadowStrength
};

struct PostPushGpu {
    float invResX;
    float invResY;
    float exposureScale;
    float sharpness;
    float bloomStrength;
    float dofFocusDepth;
    float dofAperture;
    uint32_t hdrOutputMode;
    float maxNits;
    float gtaoStrength;
    float reflectionBlend;
    float fogBlend;
    float scannerParams[4];    // x=pulseIntensity, y=pulseRadiusNorm, zw=targetScreenUv
    float fogRangeParams[4];   // x=cameraNear(0.12), y=fogNear(0.25), z=fogMaxDist(180.0), w=gpuAutoExposureBlend(0..1)
    float cameraForward[4];    // xyz=worldCameraForward, w=rainLensStrength(0..0.65) (Q93:A)
    float drsFullUvBounds[4];  // xy=fullUvScale, zw=fullUvMax for uDepthTex & uGbuf1 (Q84:A)
    float drsHalfUvBounds[4];  // xy=halfUvScale, zw=halfUvMax for uGtaoTex & uReflectionTex (Q84:A)
};
static_assert(sizeof(PostPushGpu) == 128U, "PostPushGpu must match post_agx_hdr.frag push_constant layout (==128B)");

struct GpuImageResource {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
    VkFormat format{VK_FORMAT_UNDEFINED};
    VkExtent3D extent{1U, 1U, 1U};
    VkImageAspectFlags aspect{VK_IMAGE_ASPECT_COLOR_BIT};
    VkImageLayout currentLayout{VK_IMAGE_LAYOUT_UNDEFINED};
    VkDeviceSize allocatedBytes{0ULL};
    uint32_t mipLevels{1U};
    bool is3D{false};
    bool aliased{false};
};

struct GpuBufferResource {
    VkBuffer buffer{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    void* mapped{nullptr};
    VkDeviceSize size{0U};
};

struct ComputePassPipeline {
    VkDescriptorSetLayout descLayout{VK_NULL_HANDLE};
    VkPipelineLayout pipelineLayout{VK_NULL_HANDLE};
    VkPipeline pipeline{VK_NULL_HANDLE};
    VkDescriptorSet descSet{VK_NULL_HANDLE};
};

class VulkanTbdrRenderer {
public:
    static constexpr uint32_t kFramesInFlight = 2U;
    static constexpr uint32_t kCsmResolution = 1024U;
    static constexpr uint32_t kTimestampSlotsPerFrame = 2U;
    static constexpr VkDeviceSize kComputeSlotStride = 512U;
    static constexpr uint32_t kMaxHiZMips = 5U;

    VulkanTbdrRenderer() = default;
    ~VulkanTbdrRenderer();

    VulkanTbdrRenderer(const VulkanTbdrRenderer&) = delete;
    VulkanTbdrRenderer& operator=(const VulkanTbdrRenderer&) = delete;

    bool initialize(ANativeWindow* window,
                    AAssetManager* assetManager,
                    const std::string& cacheDir,
                    const world::CityMeshData& cityData,
                    const world::DynamicRigAssets& dynamicRigs,
                    core::MemoryBudgetManager& budget);

    void shutdown();

    bool resize(uint32_t width, uint32_t height);

    void flushPipelineCache() const;

    bool renderFrame(const math::Mat4& view,
                     const math::Vec3& cameraPos,
                     const math::Vec3& cameraForward,
                     float elapsedSeconds,
                     float timeOfDayHours,
                     float rainWetness,
                     float fogDensity,
                     float exposureEv,
                     const core::QualityControlState& thermalState,
                     const core::RenderGraphSchedule& rgSchedule,
                     const audio::AudioReactiveSnapshot& audioReactive,
                     const world::DynamicEntitySceneSync& dynamicScene,
                     const world::WorldStreamer& worldStreamer,
                     const gameplay::ScannerRenderState& scannerState,
                     core::FrameTelemetry& telemetry,
                     uint64_t usedRamBytes,
                     float lightningFlashIntensity = 0.0f);

    [[nodiscard]] bool isInitialized() const noexcept { return initialized_; }
    [[nodiscard]] bool isDeviceLost() const noexcept { return deviceLost_; }
    [[nodiscard]] bool isSurfaceMinimized() const noexcept { return surfaceMinimized_; }
    [[nodiscard]] float lastMeasuredGpuMs() const noexcept { return lastMeasuredGpuMs_; }
    [[nodiscard]] const VulkanCapabilityDecision& capabilities() const noexcept { return caps_; }
    [[nodiscard]] const CompiledRenderGraph& compiledRenderGraph() const noexcept { return compiledGraph_; }
    [[nodiscard]] uint32_t verifiedAssetCount() const noexcept { return static_cast<uint32_t>(integrityManifest_.entryCount()); }
    [[nodiscard]] bool isRayQueryLive() const noexcept { return rayQueryCtx_.isReady(); }
    [[nodiscard]] bool isDynamicRenderingLocalReadActive() const noexcept { return dynamicRenderingLocalReadActive_; }
    [[nodiscard]] bool isDrawIndirectCountActive() const noexcept { return drawIndirectCountActive_; }
    [[nodiscard]] bool isQcomTileShadingSupported() const noexcept { return caps_.supportsQcomTileShading; }
    [[nodiscard]] bool isQcomTileMemoryHeapSupported() const noexcept { return caps_.supportsQcomTileMemoryHeap; }
    [[nodiscard]] uint32_t builtArenaBlasCount() const noexcept { return rayQueryCtx_.builtArenaBlasCount(); }
    [[nodiscard]] uint32_t activeDynamicLightCount() const noexcept { return activeDynamicLightCount_; }
    [[nodiscard]] uint32_t geometryArenaResidentSlots() const noexcept { return geometryArena_.residentSlotCount(); }
    [[nodiscard]] uint32_t geometryArenaHlodCount() const noexcept { return geometryArena_.activeHlodCount(); }
    [[nodiscard]] bool geometryArenaHasPendingUploads() const noexcept { return geometryArena_.hasPendingUploads(); }
    [[nodiscard]] uint64_t physicalAliasedPoolBytes() const noexcept { return aliasedMemoryPool_.allocatedBytes(); }
    [[nodiscard]] uint64_t physicalUnaliasedBytes() const noexcept { return physicalAliasPlan_.unaliasedBytes; }
    [[nodiscard]] uint64_t trackedRenderTargetBytes() const noexcept {
        return swapchainBudgetTracker_.trackedCategoryBytes(core::MemoryCategory::RenderTargets);
    }
    [[nodiscard]] uint32_t lastDrsRenderWidth() const noexcept { return lastRenderWidth_; }
    [[nodiscard]] uint32_t lastDrsRenderHeight() const noexcept { return lastRenderHeight_; }
    [[nodiscard]] bool isAstcDetailTextureLive() const noexcept { return asphaltDetailIsAstc_; }
    [[nodiscard]] uint32_t bundledBeaconIndexCount() const noexcept { return beaconIndexCount_; }

private:
    bool loadIntegrityManifest();
    bool loadVerifiedAssetBytes(const char* assetPath, std::vector<std::byte>& outBytes) const;
    bool verifyAndAuditBundledAssets();

    bool createInstance();
    bool selectPhysicalDevice();
    bool createLogicalDevice();
    bool createCommandAndSyncObjects();
    bool createStaticCityBuffers(const world::CityMeshData& cityData,
                                 const world::DynamicRigAssets& dynamicRigs,
                                 core::MemoryBudgetManager& budget);
    bool createBundledAssetGpuResources(core::MemoryBudgetManager& budget);
    void destroyBundledAssetGpuResources();
    bool createCsmResources(core::MemoryBudgetManager& budget);
    bool createDynamicCsmPipeline();
    void destroyCsmResources();
    bool createSamplers();
    bool createDescriptorSetLayoutsAndPool();
    bool loadOrCreatePipelineCache();
    void savePipelineCache() const;

    bool createSwapchainResources();
    void destroySwapchainResources();
    bool createRenderGraphImages();
    void destroyRenderGraphImages();
    bool createComputePipelines();
    void destroyComputePipelines();
    void updateComputeDescriptorSets();

    bool createImageHandleOnly(VkExtent3D extent, VkFormat format, VkImageUsageFlags usage,
                               VkImageAspectFlags aspect, bool is3D, GpuImageResource& out,
                               uint32_t mipLevels = 1U);
    bool createImageViewForResource(GpuImageResource& img);
    bool createImageResource(VkExtent3D extent, VkFormat format, VkImageUsageFlags usage,
                             VkImageAspectFlags aspect, bool lazyPreferred, bool is3D,
                             GpuImageResource& out, uint32_t mipLevels = 1U);
    void destroyImageResource(GpuImageResource& img);

    bool createBufferResource(VkDeviceSize size, VkBufferUsageFlags usage,
                              VkMemoryPropertyFlags properties, bool keepMapped,
                              GpuBufferResource& out);
    void destroyBufferResource(GpuBufferResource& buf);

    bool createRenderPasses();
    bool createFramebuffers();
    bool createGraphicsPipelines();
    void updateSubpassInputDescriptors();
    void updatePostDescriptorSet();

    uint32_t findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) const;
    bool loadSpirvShaderModule(const char* assetPath, VkShaderModule& outModule) const;
    bool buildComputePipeline(const char* spvPath,
                              const std::vector<VkDescriptorSetLayoutBinding>& bindings,
                              uint32_t pushConstantBytes,
                              ComputePassPipeline& out);
    void destroyComputePipeline(ComputePassPipeline& cp);

    void transitionImage(VkCommandBuffer cmd,
                         GpuImageResource& img,
                         VkImageLayout newLayout,
                         VkPipelineStageFlags srcStage,
                         VkPipelineStageFlags dstStage,
                         VkAccessFlags srcAccess,
                         VkAccessFlags dstAccess,
                         bool discardPreviousContents = false) const;
    void transitionImageMip(VkCommandBuffer cmd,
                            VkImage image,
                            VkImageAspectFlags aspect,
                            uint32_t mipLevel,
                            VkImageLayout oldLayout,
                            VkImageLayout newLayout,
                            VkPipelineStageFlags srcStage,
                            VkPipelineStageFlags dstStage,
                            VkAccessFlags srcAccess,
                            VkAccessFlags dstAccess) const;

    ANativeWindow* window_{nullptr};
    AAssetManager* assetManager_{nullptr};
    std::string cacheDir_;
    core::MemoryBudgetManager* budgetRef_{nullptr};
    core::GpuBudgetTracker budgetTracker_{};
    core::GpuBudgetTracker swapchainBudgetTracker_{};
    security::AssetIntegrityManifest integrityManifest_{};
    VulkanCapabilityDecision caps_{};
    CompiledRenderGraph compiledGraph_{};
    PhysicalAliasPlan physicalAliasPlan_{};
    VulkanAliasedMemoryPool aliasedMemoryPool_{};
    VulkanGeometryArena geometryArena_{};
    VulkanRayQueryContext rayQueryCtx_{};
    DebugMarkerFunctions debugMarkers_{};

    VkInstance instance_{VK_NULL_HANDLE};
    VkSurfaceKHR surface_{VK_NULL_HANDLE};
    VkPhysicalDevice physicalDevice_{VK_NULL_HANDLE};
    VkDevice device_{VK_NULL_HANDLE};
    VkQueue graphicsQueue_{VK_NULL_HANDLE};
    uint32_t graphicsQueueFamily_{0U};
    float timestampPeriodNs_{0.0f};
    bool validationLayerActive_{false};
    bool dynamicRenderingLocalReadActive_{false};
    bool drawIndirectCountActive_{false};
    PFN_vkCmdBeginRendering pfnCmdBeginRendering_{nullptr};
    PFN_vkCmdEndRendering pfnCmdEndRendering_{nullptr};
    PFN_vkCmdSetRenderingAttachmentLocationsKHR pfnCmdSetAttachmentLocations_{nullptr};
    PFN_vkCmdSetRenderingInputAttachmentIndicesKHR pfnCmdSetInputAttachmentIndices_{nullptr};
    PFN_vkCmdDrawIndexedIndirectCount pfnCmdDrawIndexedIndirectCount_{nullptr};

    VkSwapchainKHR swapchain_{VK_NULL_HANDLE};
    VkFormat swapchainFormat_{VK_FORMAT_UNDEFINED};
    VkColorSpaceKHR swapchainColorSpace_{VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    VkExtent2D swapchainExtent_{0U, 0U};
    VkSurfaceTransformFlagBitsKHR surfacePreTransform_{VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR};
    std::vector<VkImage> swapchainImages_;
    std::vector<VkImageView> swapchainImageViews_;

    VkSampler linearClampSampler_{VK_NULL_HANDLE};
    VkSampler nearestClampSampler_{VK_NULL_HANDLE};
    VkSampler skyLutSampler_{VK_NULL_HANDLE};
    VkSampler repeatLinearSampler_{VK_NULL_HANDLE};

    // TBDR G-Buffer + Motion Vector + Reverse-Z Depth + Linear HDR Scene
    GpuImageResource gbuf0_;
    GpuImageResource gbuf1_;
    GpuImageResource gbuf2_;
    GpuImageResource velocityTex_;
    GpuImageResource depth_;
    GpuImageResource hdrScene_;

    // Phase 4-10 Render Graph Compute Targets (hiZTex_, froxelFogA_/B_, reflHistoryA_/B_ persistent outside PhysicalAliasPool, Q91:A, Q96:A, Q97:A, Q100:A)
    GpuImageResource hiZTex_;
    std::array<VkImageView, kMaxHiZMips> hiZMipViews_{};
    uint32_t hiZMipCount_{1U};
    GpuImageResource gtaoTex_;
    GpuImageResource skyLutTex_;
    GpuImageResource froxelFogA_;
    GpuImageResource froxelFogB_;
    GpuImageResource ssrOutTex_;
    GpuImageResource rtReflectionTex_;
    GpuImageResource denoisedReflTex_;
    GpuImageResource reflHistoryA_;
    GpuImageResource reflHistoryB_;
    GpuImageResource sgsrMdaTex_;
    GpuImageResource sgsrYcocgTex_;
    GpuImageResource historyA_;
    GpuImageResource historyB_;
    GpuImageResource upscaledColor_;
    GpuImageResource bloomMip0_;
    GpuImageResource bloomMip1_;
    GpuImageResource bloomUpTex_;

    // Phase 10 (Q99:A, Q100:A): Live GPU-uploaded verified GLB beacon mesh & 3-mip KTX2 ASTC 4x4 (or RGBA8 fallback) detail texture
    assets::LoadedGltfMesh bundledBeaconMesh_{};
    std::vector<std::byte> bundledAsphaltKtx2Bytes_;
    assets::ParsedKtx2Image bundledAsphaltKtx2_{};
    GpuBufferResource beaconVertexBuffer_{};
    GpuBufferResource beaconIndexBuffer_{};
    uint32_t beaconVertexCount_{0U};
    uint32_t beaconIndexCount_{0U};
    GpuImageResource asphaltDetailTex_{};
    bool asphaltDetailIsAstc_{false};

    // 4-Cascade Stabilized Shadow Map Array
    VkImage csmImage_{VK_NULL_HANDLE};
    VkDeviceMemory csmMemory_{VK_NULL_HANDLE};
    VkImageView csmArrayView_{VK_NULL_HANDLE};
    std::array<VkImageView, kCsmCascadeCount> csmLayerViews_{};
    VkSampler csmSampler_{VK_NULL_HANDLE};
    VkRenderPass csmRenderPass_{VK_NULL_HANDLE};
    std::array<VkFramebuffer, kCsmCascadeCount> csmFramebuffers_{};
    VkPipelineLayout csmPipelineLayout_{VK_NULL_HANDLE};
    VkPipeline csmPipeline_{VK_NULL_HANDLE};
    VkPipelineLayout csmDynamicPipelineLayout_{VK_NULL_HANDLE};
    VkPipeline csmDynamicPipeline_{VK_NULL_HANDLE};

    // Main TBDR 2-Subpass RenderPass (writes linear RGBA16F hdrScene_) + Final PostAgx Swapchain Pass
    VkRenderPass tbdrRenderPass_{VK_NULL_HANDLE};
    VkFramebuffer tbdrFramebuffer_{VK_NULL_HANDLE};
    VkRenderPass postRenderPass_{VK_NULL_HANDLE};
    std::vector<VkFramebuffer> swapchainFramebuffers_;

    VkDescriptorSetLayout frameDescSetLayout_{VK_NULL_HANDLE};
    VkDescriptorSetLayout inputDescSetLayout_{VK_NULL_HANDLE};
    VkDescriptorSetLayout postDescSetLayout_{VK_NULL_HANDLE};
    VkDescriptorPool descriptorPool_{VK_NULL_HANDLE};
    VkDescriptorPool computeDescPool_{VK_NULL_HANDLE};
    std::array<VkDescriptorSet, kFramesInFlight> frameDescSets_{};
    VkDescriptorSet inputDescSet_{VK_NULL_HANDLE};
    std::array<VkDescriptorSet, 2> postDescSets_{};

    VkPipelineCache pipelineCache_{VK_NULL_HANDLE};
    VkPipelineLayout gbufferPipelineLayout_{VK_NULL_HANDLE};
    VkPipeline gbufferPipeline_{VK_NULL_HANDLE};
    VkPipeline dynamicEntityPipeline_{VK_NULL_HANDLE};
    VkPipeline pedestrianSkinnedPipeline_{VK_NULL_HANDLE};
    VkPipeline hlodSkylinePipeline_{VK_NULL_HANDLE};
    VkPipelineLayout lightingPipelineLayout_{VK_NULL_HANDLE};
    VkPipeline lightingPipeline_{VK_NULL_HANDLE};
    VkPipelineLayout postPipelineLayout_{VK_NULL_HANDLE};
    VkPipeline postPipeline_{VK_NULL_HANDLE};

    // All 14 active non-RT Compute Pipelines (plus live rt_reflections_rq inside rayQueryCtx_)
    ComputePassPipeline skinningPipe_{};
    ComputePassPipeline gpuCullPipe_{};
    ComputePassPipeline skyLutPipe_{};
    ComputePassPipeline hiZPipe_{};
    ComputePassPipeline gtaoPipe_{};
    ComputePassPipeline froxelFogPipe_{};
    ComputePassPipeline ssrPipe_{};
    ComputePassPipeline reflDenoisePipe_{};
    ComputePassPipeline sgsr2ConvertPipe_{};
    ComputePassPipeline sgsr2UpscalePipe_{};
    ComputePassPipeline taauPipe_{};
    ComputePassPipeline bloomPipe_{};
    ComputePassPipeline autoExposurePipe_{};
    ComputePassPipeline autoExposureReducePipe_{};

    // Phase 9-10 (Q90:A, Q91:A, Q96:A, Q97:A, Q100:A): Static per-frame, multi-mip & 2x2 ping-pong compute descriptor sets
    VkDescriptorSet skinningAltDescSet_{VK_NULL_HANDLE};
    VkDescriptorSet gpuCullAltDescSet_{VK_NULL_HANDLE};
    VkDescriptorSet skyLutAltDescSet_{VK_NULL_HANDLE};
    VkDescriptorSet gtaoAltDescSet_{VK_NULL_HANDLE};
    VkDescriptorSet ssrAltDescSet_{VK_NULL_HANDLE};
    VkDescriptorSet sgsr2ConvertAltDescSet_{VK_NULL_HANDLE};
    VkDescriptorSet bloomDown1DescSet_{VK_NULL_HANDLE};
    VkDescriptorSet bloomUpDescSet_{VK_NULL_HANDLE};
    std::array<VkDescriptorSet, kMaxHiZMips - 1U> hiZExtraMipDescSets_{};
    std::array<VkDescriptorSet, 3> froxelFogExtraDescSets_{};
    std::array<VkDescriptorSet, 3> reflDenoiseExtraDescSets_{};
    std::array<VkDescriptorSet, 3> sgsr2UpscaleExtraDescSets_{};
    std::array<VkDescriptorSet, 3> taauExtraDescSets_{};

    // Geometry, Lighting, Dynamic Entities & Compute Buffers
    GpuBufferResource vertexBuffer_{};
    GpuBufferResource indexBuffer_{};
    uint32_t cityVertexCount_{0U};
    uint32_t cityIndexCount_{0U};

    GpuBufferResource vehicleVertexBuffer_{};
    GpuBufferResource vehicleIndexBuffer_{};
    uint32_t vehicleVertexCount_{0U};
    uint32_t vehicleIndexCount_{0U};

    GpuBufferResource pedSrcSkinnedBuffer_{};
    GpuBufferResource pedBaseVertexBuffer_{};
    GpuBufferResource pedSkinnedOutBuffer_{};
    GpuBufferResource pedIndexBuffer_{};
    uint32_t pedVertexCount_{0U};
    uint32_t pedIndexCount_{0U};

    std::vector<world::CityLightGpu> heroCityLights_;
    uint32_t cityLightCount_{0U};
    uint32_t activeDynamicLightCount_{0U};

    GpuBufferResource cullIndirectBuffer_{};
    GpuBufferResource cullCountBuffer_{};
    GpuBufferResource histogramBuffer_{};
    GpuBufferResource exposureStateBuffer_{};

    // Phase 9 (Q90:A): All CPU-updated per-frame UBOs and SSBOs fully double-buffered across kFramesInFlight
    std::array<GpuBufferResource, kFramesInFlight> frameUniformBuffers_{};
    std::array<GpuBufferResource, kFramesInFlight> lightBuffers_{};
    std::array<GpuBufferResource, kFramesInFlight> csmUniformBuffers_{};
    std::array<GpuBufferResource, kFramesInFlight> dynamicInstanceBuffers_{};
    std::array<GpuBufferResource, kFramesInFlight> pedBoneBuffers_{};
    std::array<GpuBufferResource, kFramesInFlight> cullClusterBuffers_{};
    std::array<GpuBufferResource, kFramesInFlight> computeParamsUbos_{};

    VkCommandPool commandPool_{VK_NULL_HANDLE};
    std::array<VkCommandBuffer, kFramesInFlight> commandBuffers_{};
    std::array<VkSemaphore, kFramesInFlight> imageAvailableSems_{};
    std::vector<VkSemaphore> renderFinishedSems_; // Per-swapchain-image (Khronos Swapchain Semaphore Reuse, Q122:A)
    std::array<VkFence, kFramesInFlight> inFlightFences_{};
    VkQueryPool timestampQueryPool_{VK_NULL_HANDLE};
    security::VulkanDeviceCacheIdentity deviceCacheId_{};

    math::Mat4 prevViewProj_{};
    math::Vec2 prevJitter_{0.0f, 0.0f};
    math::Vec3 prevCameraPos_{0.0f, 0.0f, 0.0f};
    math::Vec3 prevCameraForward_{0.0f, 0.0f, -1.0f};
    std::array<float, 4> prevDrsHalfUvBounds_{1.0f, 1.0f, 1.0f, 1.0f};
    uint32_t prevDrsRenderWidth_{0U};
    uint32_t prevDrsRenderHeight_{0U};
    uint32_t prevDrsHalfRenderWidth_{0U};
    uint32_t prevDrsHalfRenderHeight_{0U};
    uint32_t prevDisplayWidth_{0U};
    uint32_t prevDisplayHeight_{0U};
    bool prevHiZValid_{false};
    bool prevReflHistoryValid_{false};
    bool prevFroxelValid_{false};
    bool prevUpscaleHistoryValid_{false};
    bool prevUsedSgsr2_{true};
    uint32_t activeFroxelIdx_{0U};
    math::Mat4 prevFroxelViewProj_{};
    math::Vec3 prevFroxelCameraPos_{0.0f, 0.0f, 0.0f};
    math::Vec3 prevFroxelCameraForward_{0.0f, 0.0f, -1.0f};
    float prevFroxelFogMaxDist_{180.0f};
    uint32_t currentFrame_{0U};
    uint32_t totalFrameCounter_{0U};
    uint32_t consecutiveOutOfDateCount_{0U};
    uint32_t lastRenderWidth_{0U};
    uint32_t lastRenderHeight_{0U};
    float lastRenderElapsedSec_{0.0f};
    float lastMeasuredGpuMs_{0.0f};
    bool initialized_{false};
    bool deviceLost_{false};
    bool surfaceMinimized_{false};
    bool bundledAssetsVerified_{false};
};

} // namespace ryokuen::graphics
