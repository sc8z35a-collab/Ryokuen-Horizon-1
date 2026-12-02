#include "vulkan_renderer.hpp"
#include "vk_internal_structs.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>

namespace ryokuen::graphics {

namespace {

uint32_t divUp(uint32_t value, uint32_t groupSize) noexcept {
    return (value + groupSize - 1U) / groupSize;
}

} // namespace

bool VulkanTbdrRenderer::renderFrame(const math::Mat4& view,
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
                                     float lightningFlashIntensity) {
    if (!initialized_ || deviceLost_) return false;
    // Android 17 App Bubbles / PiP minimized surface guard: skip frame cleanly without erroring (Q82:A)
    if (surfaceMinimized_ || swapchain_ == VK_NULL_HANDLE ||
        swapchainExtent_.width < 64U || swapchainExtent_.height < 64U) {
        return true;
    }

    const auto frameStart = std::chrono::steady_clock::now();

    vkWaitForFences(device_, 1U, &inFlightFences_[currentFrame_], VK_TRUE, UINT64_MAX);

    if (caps_.enableGpuTimestamps && timestampQueryPool_ != VK_NULL_HANDLE && totalFrameCounter_ >= kFramesInFlight) {
        uint64_t ts[2]{0ULL, 0ULL};
        if (vkGetQueryPoolResults(device_, timestampQueryPool_, currentFrame_ * kTimestampSlotsPerFrame, 2U,
                                  sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] >= ts[0]) {
            lastMeasuredGpuMs_ = static_cast<float>(static_cast<double>(ts[1] - ts[0]) * static_cast<double>(timestampPeriodNs_) * 1e-6);
        }
    }

    uint32_t imageIndex = 0U;
    VkResult acqRes = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX,
                                            imageAvailableSems_[currentFrame_], VK_NULL_HANDLE, &imageIndex);
    if (acqRes == VK_ERROR_OUT_OF_DATE_KHR) {
        ++consecutiveOutOfDateCount_;
        return resize(swapchainExtent_.width, swapchainExtent_.height);
    }
    if (acqRes == VK_ERROR_DEVICE_LOST) { deviceLost_ = true; return false; }
    if (acqRes != VK_SUCCESS && acqRes != VK_SUBOPTIMAL_KHR) return false;
    consecutiveOutOfDateCount_ = 0U;

    vkResetFences(device_, 1U, &inFlightFences_[currentFrame_]);

    const float frameDt = (totalFrameCounter_ == 0U)
        ? 0.016f
        : std::clamp(elapsedSeconds - lastRenderElapsedSec_, 0.001f, 0.1f);
    lastRenderElapsedSec_ = elapsedSeconds;

    const uint32_t w = swapchainExtent_.width;
    const uint32_t h = swapchainExtent_.height;
    const uint32_t halfW = hiZTex_.extent.width;
    const uint32_t halfH = hiZTex_.extent.height;
    const uint32_t quarterW = bloomMip1_.extent.width;
    const uint32_t quarterH = bloomMip1_.extent.height;

    // Zero-Reallocation Dynamic Resolution Scaling (DRS) sub-rect state coupled to SGSR 2.0 / TAAU (Q84:A)
    const DrsViewportState drs = computeDrsViewport(w, h, rgSchedule.effectiveDrsScale);
    const uint32_t renderW = drs.renderWidth;
    const uint32_t renderH = drs.renderHeight;
    const uint32_t halfRenderW = drs.halfRenderWidth;
    const uint32_t halfRenderH = drs.halfRenderHeight;
    const std::array<float, 4> drsFullBounds{
        drs.fullUvScaleX, drs.fullUvScaleY, drs.fullUvMaxX, drs.fullUvMaxY
    };
    const std::array<float, 4> drsHalfBounds{
        drs.halfUvScaleX, drs.halfUvScaleY, drs.halfUvMaxX, drs.halfUvMaxY
    };
    lastRenderWidth_ = renderW;
    lastRenderHeight_ = renderH;

    // Vulkan Pre-Rotation (Q56:A) + Android 17 sw>=600dp arbitrary aspect resizability clamp (Q67:A)
    const uint32_t preRotBits = static_cast<uint32_t>(surfacePreTransform_);
    const bool quarterTurn = math::isQuarterTurnTransform(preRotBits);
    const float rawAspect = quarterTurn
        ? (static_cast<float>(h) / static_cast<float>(std::max(w, 1U)))
        : (static_cast<float>(w) / static_cast<float>(std::max(h, 1U)));
    const float logicalAspect = std::clamp(rawAspect, 0.35f, 3.5f);
    const float farClip = std::clamp(thermalState.atmosphere.farVisibilityMeters, 240.0f, 1200.0f);
    const float fogMaxDist = std::min(farClip, 180.0f);
    const math::Mat4 rawProj = math::perspectiveReverseZ(70.0f * math::kDegToRad, logicalAspect, 0.12f, farClip);
    const math::Mat4 proj = math::multiply(math::preRotationClipMatrix(preRotBits), rawProj);
    math::Mat4 invProj{};
    math::invert(proj, invProj);
    const math::Mat4 vp = math::multiply(proj, view);
    math::Mat4 invVp{};
    math::invert(vp, invVp);
    const math::Mat4 clipToPrevClip = math::multiply(prevViewProj_, invVp);

    const math::Vec3 sunDir = math::sunDirectionFromTime(timeOfDayHours);
    const math::Vec2 jitter = math::haltonJitter(totalFrameCounter_, renderW, renderH);
    const FrustumPlanes frustum = extractVulkanReverseZFrustum(vp);

    // Compute physical sun/moon tint once for both deferred lighting & RT hit-point surfel shading (Q74:A)
    const float dayAmount = std::clamp((sunDir.y + 0.08f) / 0.33f, 0.0f, 1.0f);
    const float sunHigh = std::clamp((sunDir.y - 0.02f) / 0.33f, 0.0f, 1.0f);
    const math::Vec3 daySunCol{
        1.0f,
        0.52f + (0.96f - 0.52f) * sunHigh,
        0.24f + (0.90f - 0.24f) * sunHigh
    };
    const math::Vec3 sunColor{
        0.32f + (daySunCol.x - 0.32f) * dayAmount,
        0.44f + (daySunCol.y - 0.44f) * dayAmount,
        0.72f + (daySunCol.z - 0.72f) * dayAmount
    };

    const auto& vehInsts = dynamicScene.vehicleInstances();
    const auto& pedInsts = dynamicScene.pedestrianInstances();
    const uint32_t vehCount = static_cast<uint32_t>(std::min<size_t>(vehInsts.size(), world::kMaxDynamicVehicles));
    const uint32_t pedCount = static_cast<uint32_t>(std::min<size_t>(pedInsts.size(), world::kMaxDynamicPedestrians));

    // 1. Dynamic 32-Light Urban, Vehicle Directional Headlight/Taillight & District Streamer (Q72:A, Q86:A)
    std::array<world::CityLightGpu, 32> dynamicLights{};
    const uint32_t maxLightsBudget = std::min(thermalState.maxDynamicLights, 32U);
    activeDynamicLightCount_ = buildDynamicUrbanLightList(
        cameraPos, frustum, timeOfDayHours, rainWetness,
        heroCityLights_,
        std::span<const world::DynamicInstanceGpu>(vehInsts.data(), vehCount),
        worldStreamer, maxLightsBudget, dynamicLights);
    LightUniformBufferGpu lightBlock{};
    for (uint32_t i = 0U; i < activeDynamicLightCount_; ++i) {
        lightBlock.lights[i] = dynamicLights[i];
    }
    std::memcpy(lightBuffers_[currentFrame_].mapped, &lightBlock, sizeof(lightBlock));

    // 2. Upload CSM (fixed global 2.25 km^2 depth bounds, Q77:A), Frame, Dynamic Instance, Bones & Per-Frame Compute UBOs (Q90:A)
    const CsmCascadeResult csm = computeStabilizedCsmCascades(
        cameraPos, cameraForward, sunDir, 0.12f, 165.0f * thermalState.lodDistanceScale, kCsmResolution);

    CsmUniformBufferGpu csmUbo{};
    for (uint32_t c = 0U; c < kCsmCascadeCount; ++c) {
        std::memcpy(csmUbo.cascadeViewProj[c], csm.lightViewProj[c].m.data(), 64U);
        csmUbo.cascadeSplits[c] = csm.splitDistances[c];
    }
    csmUbo.shadowSettings[0] = 1.0f / static_cast<float>(kCsmResolution);
    csmUbo.shadowSettings[1] = 0.085f;
    csmUbo.shadowSettings[2] = rgSchedule.enableCsm ? 1.0f : 0.0f;
    csmUbo.shadowSettings[3] = 0.65f;
    std::memcpy(csmUniformBuffers_[currentFrame_].mapped, &csmUbo, sizeof(csmUbo));

    const float safeLightningFlash = (std::isfinite(lightningFlashIntensity) &&
                                      thermalState.tier != core::ThermalTier::Severe)
                                         ? std::clamp(lightningFlashIntensity, 0.0f, 1.0f)
                                         : 0.0f;
    const uint32_t lightningFlashBits = std::bit_cast<uint32_t>(safeLightningFlash);

    FrameUniformBufferGpu ubo{};
    std::memcpy(ubo.viewProj, vp.m.data(), sizeof(ubo.viewProj));
    std::memcpy(ubo.invViewProj, invVp.m.data(), sizeof(ubo.invViewProj));
    std::memcpy(ubo.prevViewProj, prevViewProj_.m.data(), sizeof(ubo.prevViewProj));
    ubo.cameraPosTime[0] = cameraPos.x; ubo.cameraPosTime[1] = cameraPos.y;
    ubo.cameraPosTime[2] = cameraPos.z; ubo.cameraPosTime[3] = elapsedSeconds;
    ubo.sunDirIntensity[0] = sunDir.x; ubo.sunDirIntensity[1] = sunDir.y;
    ubo.sunDirIntensity[2] = sunDir.z; ubo.sunDirIntensity[3] = 5.5f;
    ubo.weatherParams[0] = timeOfDayHours; ubo.weatherParams[1] = rainWetness;
    ubo.weatherParams[2] = fogDensity; ubo.weatherParams[3] = exposureEv;
    ubo.screenParams[0] = static_cast<float>(renderW); ubo.screenParams[1] = static_cast<float>(renderH);
    ubo.screenParams[2] = drs.effectiveScale;
    ubo.screenParams[3] = caps_.enableHdr10PqOutput ? 1.0f : 0.0f;
    ubo.jitterParams[0] = jitter.x * 0.25f; ubo.jitterParams[1] = jitter.y * 0.25f;
    ubo.jitterParams[2] = prevJitter_.x; ubo.jitterParams[3] = prevJitter_.y;
    ubo.audioReactiveParams[0] = audioReactive.rainImpactEnergy;
    ubo.audioReactiveParams[1] = audioReactive.lowFreqRumbleEnergy;
    ubo.audioReactiveParams[2] = audioReactive.engineHarmonicEnergy;
    ubo.audioReactiveParams[3] = thermalState.atmosphere.fogDensityFloor;
    ubo.activeLightCount = activeDynamicLightCount_;
    ubo.qualityFlags = static_cast<uint32_t>(thermalState.tier) | 0x100U;
    ubo.frameIndex = totalFrameCounter_;
    ubo.lightningFlashBits = lightningFlashBits;
    std::memcpy(frameUniformBuffers_[currentFrame_].mapped, &ubo, sizeof(ubo));

    auto* instDst = static_cast<world::DynamicInstanceGpu*>(dynamicInstanceBuffers_[currentFrame_].mapped);
    if (vehCount > 0U) {
        std::memcpy(instDst, vehInsts.data(), static_cast<size_t>(vehCount) * sizeof(world::DynamicInstanceGpu));
    }
    const uint32_t totalSkinnedOutVerts = pedCount * pedVertexCount_;
    const uint32_t maxSkinnedVertIdx = (totalSkinnedOutVerts > 0U) ? (totalSkinnedOutVerts - 1U) : 0U;
    for (uint32_t p = 0U; p < pedCount; ++p) {
        world::DynamicInstanceGpu pedCopy = pedInsts[p];
        pedCopy.meta[2] = p * pedVertexCount_; // Base vertex offset in pedSkinnedOutBuffer_ (Q73:A)
        pedCopy.meta[3] = maxSkinnedVertIdx;   // Bounds-clamp guard
        instDst[vehCount + p] = pedCopy;
    }

    const auto& bones = dynamicScene.pedestrianBoneMatrices();
    if (!bones.empty()) {
        const size_t maxBones = static_cast<size_t>(world::kMaxDynamicPedestrians) * world::kBonesPerPedestrian;
        std::memcpy(pedBoneBuffers_[currentFrame_].mapped, bones.data(), std::min(bones.size(), maxBones) * 64U);
    }

    auto* compBase = static_cast<uint8_t*>(computeParamsUbos_[currentFrame_].mapped);

    SkyLutUniformsGpu skyU{};
    skyU.sunDirTurbidity[0] = sunDir.x; skyU.sunDirTurbidity[1] = sunDir.y;
    skyU.sunDirTurbidity[2] = sunDir.z; skyU.sunDirTurbidity[3] = 2.2f + rainWetness * 2.5f;
    skyU.weatherParams[0] = rainWetness; skyU.weatherParams[1] = fogDensity;
    skyU.weatherParams[2] = elapsedSeconds; skyU.weatherParams[3] = safeLightningFlash;
    skyU.lutSize[0] = skyLutTex_.extent.width; skyU.lutSize[1] = skyLutTex_.extent.height;
    std::memcpy(compBase + 1U * kComputeSlotStride, &skyU, sizeof(skyU));

    // Half-res GTAO + integrated 6-tap Reverse-Z Screen-Space Contact Shadows (Q92:A)
    const math::Vec3 sunDirView = transformWorldNormalToView(view, sunDir);
    const float contactShadowStrength = computeContactShadowStrengthHost(
        thermalState.tier, rgSchedule.enableCsm, sunDir.y);
    GtaoUniformsGpu gtaoU{};
    std::memcpy(gtaoU.view, view.m.data(), 64U);
    std::memcpy(gtaoU.proj, proj.m.data(), 64U);
    std::memcpy(gtaoU.invProj, invProj.m.data(), 64U);
    gtaoU.resolutionParams[0] = static_cast<float>(halfRenderW);
    gtaoU.resolutionParams[1] = static_cast<float>(halfRenderH);
    gtaoU.resolutionParams[2] = 1.0f / static_cast<float>(halfRenderW);
    gtaoU.resolutionParams[3] = 1.0f / static_cast<float>(halfRenderH);
    gtaoU.gtaoSettings[0] = 1.35f; gtaoU.gtaoSettings[1] = 0.75f;
    gtaoU.gtaoSettings[2] = 1.15f; gtaoU.gtaoSettings[3] = static_cast<float>(totalFrameCounter_ & 63U);
    std::memcpy(gtaoU.drsUvBounds, drsFullBounds.data(), sizeof(gtaoU.drsUvBounds));
    gtaoU.sunDirViewAndContact[0] = sunDirView.x;
    gtaoU.sunDirViewAndContact[1] = sunDirView.y;
    gtaoU.sunDirViewAndContact[2] = sunDirView.z;
    gtaoU.sunDirViewAndContact[3] = contactShadowStrength;
    std::memcpy(compBase + 2U * kComputeSlotStride, &gtaoU, sizeof(gtaoU));

    // Preserve previous-frame camera direction early so Temporal Froxel & Hi-Z guards share clean orientation (Q91:A, Q97:A)
    const math::Vec3 cleanCamFwd = math::normalize(cameraForward);
    const bool enableTemporalFroxel = shouldEnableTemporalFroxelHistory({
        prevFroxelValid_,
        prevFroxelCameraPos_, cameraPos,
        prevFroxelCameraForward_, cleanCamFwd,
        prevFroxelFogMaxDist_, fogMaxDist
    });

    // Gate 4-CSM volumetric god-rays to Nominal/Light thermal tiers; auto-skip under Moderate/Severe (Q78:A, Q97:A)
    const bool enableShadowedGodRays =
        rgSchedule.enableCsm &&
        (thermalState.tier == core::ThermalTier::Nominal || thermalState.tier == core::ThermalTier::Light);
    FroxelUniformsGpu froxU{};
    std::memcpy(froxU.invViewProj, invVp.m.data(), 64U);
    std::memcpy(froxU.prevViewProj, prevFroxelViewProj_.m.data(), 64U);
    froxU.cameraPosNear[0] = cameraPos.x; froxU.cameraPosNear[1] = cameraPos.y;
    froxU.cameraPosNear[2] = cameraPos.z; froxU.cameraPosNear[3] = 0.25f;
    froxU.sunDirDensity[0] = sunDir.x; froxU.sunDirDensity[1] = sunDir.y;
    froxU.sunDirDensity[2] = sunDir.z; froxU.sunDirDensity[3] = std::max(fogDensity, 0.002f);
    froxU.weatherParams[0] = rainWetness; froxU.weatherParams[1] = 0.03f;
    froxU.weatherParams[2] = fogMaxDist; froxU.weatherParams[3] = 0.62f;
    froxU.temporalParams[0] = enableTemporalFroxel ? 0.18f : 1.0f;
    froxU.temporalParams[1] = 0.25f;
    froxU.temporalParams[2] = std::max(prevFroxelFogMaxDist_, 40.0f);
    froxU.temporalParams[3] = enableTemporalFroxel ? 1.0f : 0.0f;
    froxU.gridDimsLights[0] = froxelFogA_.extent.width; froxU.gridDimsLights[1] = froxelFogA_.extent.height;
    froxU.gridDimsLights[2] = froxelFogA_.extent.depth; froxU.gridDimsLights[3] = activeDynamicLightCount_;
    froxU.shadowFlags[0] = enableShadowedGodRays ? 1U : 0U;
    froxU.shadowFlags[1] = totalFrameCounter_;
    froxU.shadowFlags[2] = lightningFlashBits;
    froxU.shadowFlags[3] = 0U;
    std::memcpy(compBase + 3U * kComputeSlotStride, &froxU, sizeof(froxU));

    SsrUniformsGpu ssrU{};
    std::memcpy(ssrU.viewProj, vp.m.data(), 64U);
    std::memcpy(ssrU.invViewProj, invVp.m.data(), 64U);
    ssrU.cameraPosFrame[0] = cameraPos.x; ssrU.cameraPosFrame[1] = cameraPos.y;
    ssrU.cameraPosFrame[2] = cameraPos.z; ssrU.cameraPosFrame[3] = static_cast<float>(totalFrameCounter_ & 255U);
    ssrU.resRoughness[0] = static_cast<float>(halfRenderW); ssrU.resRoughness[1] = static_cast<float>(halfRenderH);
    ssrU.resRoughness[2] = 0.36f; ssrU.resRoughness[3] = 0.045f;
    std::memcpy(ssrU.drsFullUvBounds, drsFullBounds.data(), sizeof(ssrU.drsFullUvBounds));
    std::memcpy(ssrU.drsHalfUvBounds, drsHalfBounds.data(), sizeof(ssrU.drsHalfUvBounds));
    ssrU.hizParams[0] = static_cast<float>(hiZMipCount_ > 0U ? (hiZMipCount_ - 1U) : 0U);
    ssrU.hizParams[1] = static_cast<float>(halfW);
    ssrU.hizParams[2] = static_cast<float>(halfH);
    ssrU.hizParams[3] = 48.0f;
    ssrU.stepParams[0] = std::clamp(rgSchedule.ssrMaxSteps, kMinHiZSsrSteps, kMaxHiZSsrSteps);
    std::memcpy(compBase + 4U * kComputeSlotStride, &ssrU, sizeof(ssrU));

    // Phase 15 (Q122:A): Unified temporal upscaler reset guard (post-resize, SGSR2<->TAAU switch, >8m teleport, snap)
    const bool resetUpscaleHistory = shouldResetTemporalUpscaleHistory({
        prevUpscaleHistoryValid_,
        prevUsedSgsr2_,
        rgSchedule.useSgsr2Upscaler,
        prevDisplayWidth_,
        prevDisplayHeight_,
        w,
        h,
        prevCameraPos_,
        cameraPos,
        prevCameraForward_,
        cleanCamFwd
    });

    Sgsr2UniformsGpu sgsrU{};
    sgsrU.renderSize[0] = renderW; sgsrU.renderSize[1] = renderH;
    sgsrU.displaySize[0] = w; sgsrU.displaySize[1] = h;
    sgsrU.renderSizeRcp[0] = 1.0f / static_cast<float>(renderW); sgsrU.renderSizeRcp[1] = 1.0f / static_cast<float>(renderH);
    sgsrU.displaySizeRcp[0] = 1.0f / static_cast<float>(w); sgsrU.displaySizeRcp[1] = 1.0f / static_cast<float>(h);
    sgsrU.jitterOffset[0] = jitter.x * 0.25f; sgsrU.jitterOffset[1] = jitter.y * 0.25f;
    std::memcpy(sgsrU.clipToPrevClip, clipToPrevClip.m.data(), 64U);
    sgsrU.preExposure = 1.0f; sgsrU.cameraFovAngleHor = 70.0f * math::kDegToRad * logicalAspect;
    sgsrU.cameraNear = 0.12f; sgsrU.minLerpContribution = 0.08f;
    sgsrU.sameCameraFrmNum = resetUpscaleHistory ? 0U : 1U;
    sgsrU.reset = resetUpscaleHistory ? 1U : 0U;
    std::memcpy(compBase + 5U * kComputeSlotStride, &sgsrU, sizeof(sgsrU));

    TaauUniformsGpu taauU{};
    taauU.renderSize[0] = renderW; taauU.renderSize[1] = renderH;
    taauU.displaySize[0] = w; taauU.displaySize[1] = h;
    taauU.invRenderSize[0] = 1.0f / static_cast<float>(renderW); taauU.invRenderSize[1] = 1.0f / static_cast<float>(renderH);
    taauU.invDisplaySize[0] = 1.0f / static_cast<float>(w); taauU.invDisplaySize[1] = 1.0f / static_cast<float>(h);
    taauU.blendAlpha = 0.12f; taauU.varianceGamma = 1.25f;
    taauU.resetHistory = resetUpscaleHistory ? 1U : 0U;
    std::memcpy(compBase + 6U * kComputeSlotStride, &taauU, sizeof(taauU));

    // Preserve previous-frame viewProj & camera motion before overwriting prevViewProj_ (Q91:A, Q93:A)
    const math::Mat4 savedPrevViewProj = prevViewProj_;
    const float cameraSpeedMps = (totalFrameCounter_ == 0U)
        ? 0.0f
        : (math::length(cameraPos - prevCameraPos_) / frameDt);
    const bool enablePrevHiZOcclusion = shouldEnableHiZOcclusionCulling({
        prevHiZValid_ && totalFrameCounter_ > 0U,
        renderW, renderH,
        prevDrsRenderWidth_, prevDrsRenderHeight_,
        prevCameraPos_, cameraPos,
        prevCameraForward_, cleanCamFwd
    });

    prevViewProj_ = vp;
    prevJitter_ = jitter;

    const bool pingPongB = ((totalFrameCounter_ & 1U) == 0U);
    const bool useLiveRayQuery = rayQueryCtx_.isReady() && rgSchedule.enableSelectiveRayQuery && rgSchedule.enableSsr;

    // 3. Record Command Buffer with Debug/Profile APA Markers & Aliased Transient Barriers
    VkCommandBuffer cmd = commandBuffers_[currentFrame_];
    vkResetCommandBuffer(cmd, 0U);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(cmd, &cbi);

    if (caps_.enableGpuTimestamps && timestampQueryPool_ != VK_NULL_HANDLE) {
        vkCmdResetQueryPool(cmd, timestampQueryPool_, currentFrame_ * kTimestampSlotsPerFrame, kTimestampSlotsPerFrame);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timestampQueryPool_, currentFrame_ * kTimestampSlotsPerFrame);
    }

    uint32_t drawCalls = 0U;
    VkDeviceSize vbOffset = 0U;

    // [Stage 0] Ring-Buffered Zero-Stall GPU Geometry Arena DMA + HLOD Instance Pack (Q63:A)
    {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "DMA_GeometryArena_RingUpload", 0.15f, 0.85f, 0.75f);
        geometryArena_.recordUploadsAndSync(cmd, currentFrame_, worldStreamer, totalFrameCounter_);
    }

    // Build exact 9-slot arena cull clusters AFTER Stage 0 updates resident slot metadata (Q73:A, Q90:A, Q91:A)
    std::array<ClusterBoundsGpu, GeometryArenaPlanner::kSlotCount> arenaClusters{};
    const uint32_t arenaClusterCount = buildArenaCullClusters(geometryArena_.slots(), arenaClusters, 950.0f);
    if (arenaClusterCount > 0U) {
        std::memcpy(cullClusterBuffers_[currentFrame_].mapped, arenaClusters.data(),
                    static_cast<size_t>(arenaClusterCount) * sizeof(ClusterBoundsGpu));
    }
    CullUniformsGpu cullU{};
    for (int p = 0; p < 6; ++p) {
        cullU.frustumPlanes[p][0] = frustum.planes[static_cast<size_t>(p)].x;
        cullU.frustumPlanes[p][1] = frustum.planes[static_cast<size_t>(p)].y;
        cullU.frustumPlanes[p][2] = frustum.planes[static_cast<size_t>(p)].z;
        cullU.frustumPlanes[p][3] = frustum.planes[static_cast<size_t>(p)].w;
    }
    std::memcpy(cullU.prevViewProj, savedPrevViewProj.m.data(), 64U);
    cullU.cameraPosLodBias[0] = cameraPos.x; cullU.cameraPosLodBias[1] = cameraPos.y;
    cullU.cameraPosLodBias[2] = cameraPos.z; cullU.cameraPosLodBias[3] = thermalState.lodDistanceScale;
    std::memcpy(cullU.prevDrsHalfUvBounds, prevDrsHalfUvBounds_.data(), sizeof(cullU.prevDrsHalfUvBounds));
    cullU.hizParams[0] = static_cast<float>(std::max(prevDrsHalfRenderWidth_, halfRenderW));
    cullU.hizParams[1] = static_cast<float>(std::max(prevDrsHalfRenderHeight_, halfRenderH));
    cullU.hizParams[2] = static_cast<float>(hiZMipCount_ > 0U ? (hiZMipCount_ - 1U) : 0U);
    cullU.hizParams[3] = enablePrevHiZOcclusion ? 1.0f : 0.0f;
    cullU.clusterCount = arenaClusterCount;
    std::memcpy(compBase + 0U * kComputeSlotStride, &cullU, sizeof(cullU));

    // [Stage 1] Pre-Geometry Compute: Live 16-Bone GPU Skinning + 6-Plane & Prev-HiZ GPU Cull + Sky LUT
    const bool useLiveSkinnedPeds = rgSchedule.enableSkinning && pedVertexCount_ > 0U && pedCount > 0U;
    if (useLiveSkinnedPeds) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_Skinning_16Bone_Batched", 0.2f, 0.7f, 0.9f);
        SkinPushGpu sp{pedVertexCount_, pedCount, world::kBonesPerPedestrian, totalSkinnedOutVerts};
        VkDescriptorSet skinSet = (currentFrame_ == 0U) ? skinningPipe_.descSet : skinningAltDescSet_;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skinningPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skinningPipe_.pipelineLayout, 0U, 1U, &skinSet, 0U, nullptr);
        vkCmdPushConstants(cmd, skinningPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(sp), &sp);
        vkCmdDispatch(cmd, divUp(pedVertexCount_, 64U), pedCount, 1U);

        VkBufferMemoryBarrier skinBarrier{
            VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            pedSkinnedOutBuffer_.buffer, 0ULL, VK_WHOLE_SIZE
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                             0U, 0U, nullptr, 1U, &skinBarrier, 0U, nullptr);
        ++drawCalls;
    }

    const bool useGpuIndirectArena = drawIndirectCountActive_ && rgSchedule.enableGpuCull && arenaClusterCount > 0U;
    if (rgSchedule.enableGpuCull && arenaClusterCount > 0U) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_GpuFrustumAndHiZCull_9Slot", 0.25f, 0.75f, 0.85f);
        // Guarantee valid SHADER_READ_ONLY_OPTIMAL layout on binding=4 uPrevHiZ even on frame 0 / post-resize (Q91:A)
        if (hiZTex_.currentLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            transitionImage(cmd, hiZTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            0U, VK_ACCESS_SHADER_READ_BIT, true);
        }
        vkCmdFillBuffer(cmd, cullCountBuffer_.buffer, 0U, 4U, 0U);
        VkBufferMemoryBarrier fillBarrier{
            VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            cullCountBuffer_.buffer, 0ULL, 4ULL
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0U, 0U, nullptr, 1U, &fillBarrier, 0U, nullptr);

        VkDescriptorSet cullSet = (currentFrame_ == 0U) ? gpuCullPipe_.descSet : gpuCullAltDescSet_;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpuCullPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpuCullPipe_.pipelineLayout, 0U, 1U, &cullSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(arenaClusterCount, 64U), 1U, 1U);

        std::array<VkBufferMemoryBarrier, 2> indirectBarriers{{
            {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
             VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
             cullIndirectBuffer_.buffer, 0ULL, VK_WHOLE_SIZE},
            {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
             VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
             cullCountBuffer_.buffer, 0ULL, 4ULL}
        }};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                             0U, 0U, nullptr,
                             static_cast<uint32_t>(indirectBarriers.size()), indirectBarriers.data(),
                             0U, nullptr);
        ++drawCalls;
    }

    // Always populate Sky LUT on frame 0, every 2nd frame, or immediately on storm lightning flash frames (Q71:A, Q108:A)
    const bool forceLightningSkyUpdate = (safeLightningFlash > 0.01f);
    if (totalFrameCounter_ == 0U || (rgSchedule.enableSkyLut && ((totalFrameCounter_ % 2U) == 0U || forceLightningSkyUpdate))) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_SkyViewLut", 0.3f, 0.6f, 0.95f);
        const VkAccessFlags prevReadAccess = (skyLutTex_.currentLayout == VK_IMAGE_LAYOUT_UNDEFINED)
            ? 0U : VK_ACCESS_SHADER_READ_BIT;
        transitionImage(cmd, skyLutTex_, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, prevReadAccess, VK_ACCESS_SHADER_WRITE_BIT);
        VkDescriptorSet skySet = (currentFrame_ == 0U) ? skyLutPipe_.descSet : skyLutAltDescSet_;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyLutPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyLutPipe_.pipelineLayout, 0U, 1U, &skySet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(skyLutTex_.extent.width, 8U), divUp(skyLutTex_.extent.height, 8U), 1U);
        transitionImage(cmd, skyLutTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    // [Stage 2] 4-Cascade Stabilized Directional Shadow Maps (Hero Slice + GLB Beacon + 3x3 Arena + Dynamic Vehicles/Skinned Crowd C0-1, Q85:A, Q99:A)
    if (rgSchedule.enableCsm || totalFrameCounter_ == 0U) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Shadow_4CascadeCSM_WithDynamic", 0.9f, 0.65f, 0.2f);
        VkClearValue csmClear{};
        csmClear.depthStencil = {1.0f, 0U};
        for (uint32_t c = 0U; c < kCsmCascadeCount; ++c) {
            VkRenderPassBeginInfo csmRpbi{
                VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, csmRenderPass_,
                csmFramebuffers_[c], {{0, 0}, {kCsmResolution, kCsmResolution}}, 1U, &csmClear
            };
            vkCmdBeginRenderPass(cmd, &csmRpbi, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, csmPipeline_);
            vkCmdPushConstants(cmd, csmPipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0U, 64U, csm.lightViewProj[c].m.data());
            vkCmdBindVertexBuffers(cmd, 0U, 1U, &vertexBuffer_.buffer, &vbOffset);
            vkCmdBindIndexBuffer(cmd, indexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, cityIndexCount_, 1U, 0U, 0, 0U);
            ++drawCalls;
            if (beaconIndexCount_ > 0U && beaconVertexBuffer_.buffer != VK_NULL_HANDLE) {
                vkCmdBindVertexBuffers(cmd, 0U, 1U, &beaconVertexBuffer_.buffer, &vbOffset);
                vkCmdBindIndexBuffer(cmd, beaconIndexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
                vkCmdDrawIndexed(cmd, beaconIndexCount_, 1U, 0U, 0, 0U);
                ++drawCalls;
            }
            geometryArena_.recordDrawStreamedCells(cmd, drawCalls);

            // Dynamic vehicle & 16-bone GPU-skinned pedestrian shadow casters in Cascades 0..1 (0..45m, thermal-gated, Q85:A)
            if (csmDynamicPipeline_ != VK_NULL_HANDLE &&
                shouldRenderDynamicShadowsForCascade(c, thermalState.tier, rgSchedule.enableCsm)) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, csmDynamicPipeline_);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, csmDynamicPipelineLayout_,
                                        0U, 1U, &frameDescSets_[currentFrame_], 0U, nullptr);
                ShadowDynamicPushGpu dynPush{};
                std::memcpy(dynPush.lightViewProj, csm.lightViewProj[c].m.data(), 64U);
                if (vehCount > 0U && vehicleIndexCount_ > 0U) {
                    dynPush.useSkinnedVerts = 0U;
                    vkCmdPushConstants(cmd, csmDynamicPipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0U, sizeof(dynPush), &dynPush);
                    vkCmdBindVertexBuffers(cmd, 0U, 1U, &vehicleVertexBuffer_.buffer, &vbOffset);
                    vkCmdBindIndexBuffer(cmd, vehicleIndexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
                    vkCmdDrawIndexed(cmd, vehicleIndexCount_, vehCount, 0U, 0, 0U);
                    ++drawCalls;
                }
                if (pedCount > 0U && pedIndexCount_ > 0U) {
                    dynPush.useSkinnedVerts = useLiveSkinnedPeds ? 1U : 0U;
                    vkCmdPushConstants(cmd, csmDynamicPipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0U, sizeof(dynPush), &dynPush);
                    vkCmdBindVertexBuffers(cmd, 0U, 1U, &pedBaseVertexBuffer_.buffer, &vbOffset);
                    vkCmdBindIndexBuffer(cmd, pedIndexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
                    vkCmdDrawIndexed(cmd, pedIndexCount_, pedCount, 0U, 0, vehCount);
                    ++drawCalls;
                }
            }
            vkCmdEndRenderPass(cmd);
        }
    }

    // [Stage 3] On-Chip TBDR G-Buffer + Live GLB Beacon + GPU-Culled 3x3 Arena + 1-Draw HLOD Skyline + Skinned Crowd + Deferred PBR
    // Shrinks TBDR renderArea/viewport/scissor to active DRS sub-rect [renderW x renderH] with zero image reallocation (Q84:A, Q99:A)
    const VkExtent2D renderExtent{renderW, renderH};
    VkViewport renderViewport{0.0f, 0.0f, static_cast<float>(renderW), static_cast<float>(renderH), 0.0f, 1.0f};
    VkRect2D renderScissor{{0, 0}, renderExtent};
    VkViewport displayViewport{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    VkRect2D displayScissor{{0, 0}, swapchainExtent_};
    auto recordGBufferDraws = [&]() {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipelineLayout_, 0U, 1U, &frameDescSets_[currentFrame_], 0U, nullptr);
        vkCmdBindVertexBuffers(cmd, 0U, 1U, &vertexBuffer_.buffer, &vbOffset);
        vkCmdBindIndexBuffer(cmd, indexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, cityIndexCount_, 1U, 0U, 0, 0U);
        ++drawCalls;

        // Live GPU-uploaded SHA-256-verified GLB Harbor Landmark Beacon (models/ryokuen_beacon.glb, Q99:A)
        if (beaconIndexCount_ > 0U && beaconVertexBuffer_.buffer != VK_NULL_HANDLE) {
            vkCmdBindVertexBuffers(cmd, 0U, 1U, &beaconVertexBuffer_.buffer, &vbOffset);
            vkCmdBindIndexBuffer(cmd, beaconIndexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, beaconIndexCount_, 1U, 0U, 0, 0U);
            ++drawCalls;
        }

        // 3x3 Streamed 5-District Cells via GPU-driven vkCmdDrawIndexedIndirectCount (or safe CPU fallback, Q73:A)
        if (useGpuIndirectArena) {
            geometryArena_.recordDrawStreamedCellsIndirectCount(
                cmd, cullIndirectBuffer_.buffer, cullCountBuffer_.buffer,
                arenaClusterCount, pfnCmdDrawIndexedIndirectCount_, drawCalls);
        } else {
            geometryArena_.recordDrawStreamedCells(cmd, drawCalls);
        }

        // 1-Draw-Call Instanced 8-Direction Octahedral HLOD Skyline for Outer 16 Cells (Q63:A)
        geometryArena_.recordDrawHlodSkyline(cmd, currentFrame_, hlodSkylinePipeline_,
                                             gbufferPipelineLayout_, frameDescSets_[currentFrame_], drawCalls);

        if (vehCount > 0U && vehicleIndexCount_ > 0U) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dynamicEntityPipeline_);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipelineLayout_, 0U, 1U, &frameDescSets_[currentFrame_], 0U, nullptr);
            vkCmdBindVertexBuffers(cmd, 0U, 1U, &vehicleVertexBuffer_.buffer, &vbOffset);
            vkCmdBindIndexBuffer(cmd, vehicleIndexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, vehicleIndexCount_, vehCount, 0U, 0, 0U);
            ++drawCalls;
        }
        if (pedCount > 0U && pedIndexCount_ > 0U) {
            // Live 16-bone GPU-skinned pedestrian rendering when skinning enabled; static pose fallback under Emergency tier (Q73:A)
            VkPipeline pedPipe = useLiveSkinnedPeds ? pedestrianSkinnedPipeline_ : dynamicEntityPipeline_;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pedPipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipelineLayout_, 0U, 1U, &frameDescSets_[currentFrame_], 0U, nullptr);
            vkCmdBindVertexBuffers(cmd, 0U, 1U, &pedBaseVertexBuffer_.buffer, &vbOffset);
            vkCmdBindIndexBuffer(cmd, pedIndexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, pedIndexCount_, pedCount, 0U, 0, vehCount);
            ++drawCalls;
        }
    };

    if (dynamicRenderingLocalReadActive_) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Graphics_DynRenderingLocalRead_GBuffer_Deferred", 0.2f, 0.9f, 0.55f);
        transitionImage(cmd, hdrScene_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, true);
        transitionImage(cmd, velocityTex_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, true);
        transitionImage(cmd, gbuf0_, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, true);
        transitionImage(cmd, gbuf1_, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, true);
        transitionImage(cmd, gbuf2_, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, true);
        transitionImage(cmd, depth_, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, true);

        std::array<VkRenderingAttachmentInfo, 5> colorAtts{};
        for (auto& a : colorAtts) {
            a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        }
        colorAtts[0].imageView = hdrScene_.view;
        colorAtts[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAtts[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        colorAtts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        colorAtts[1].imageView = gbuf0_.view;
        colorAtts[1].imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
        colorAtts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAtts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

        colorAtts[2].imageView = gbuf1_.view;
        colorAtts[2].imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
        colorAtts[2].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAtts[2].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colorAtts[2].clearValue.color = {{0.5f, 0.5f, 1.0f, 0.0f}};

        colorAtts[3].imageView = gbuf2_.view;
        colorAtts[3].imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
        colorAtts[3].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAtts[3].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

        colorAtts[4].imageView = velocityTex_.view;
        colorAtts[4].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAtts[4].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAtts[4].storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingAttachmentInfo depthAtt{};
        depthAtt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depthAtt.imageView = depth_.view;
        depthAtt.imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR;
        depthAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depthAtt.clearValue.depthStencil = {0.0f, 0U};

        VkRenderingInfo ri{};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = renderScissor;
        ri.layerCount = 1U;
        ri.colorAttachmentCount = static_cast<uint32_t>(colorAtts.size());
        ri.pColorAttachments = colorAtts.data();
        ri.pDepthAttachment = &depthAtt;

        pfnCmdBeginRendering_(cmd, &ri);
        vkCmdSetViewport(cmd, 0U, 1U, &renderViewport);
        vkCmdSetScissor(cmd, 0U, 1U, &renderScissor);

        const std::array<uint32_t, 5> gbufLocMap{VK_ATTACHMENT_UNUSED, 0U, 1U, 2U, 3U};
        VkRenderingAttachmentLocationInfo gbufLocInfo{
            VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR, nullptr,
            static_cast<uint32_t>(gbufLocMap.size()), gbufLocMap.data()
        };
        pfnCmdSetAttachmentLocations_(cmd, &gbufLocInfo);
        recordGBufferDraws();

        // Tile-local by-region barrier inside dynamic rendering (keeps G-Buffer in Adreno on-chip GMEM)
        VkMemoryBarrier localBarrier{
            VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            VK_ACCESS_INPUT_ATTACHMENT_READ_BIT
        };
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_DEPENDENCY_BY_REGION_BIT,
                             1U, &localBarrier, 0U, nullptr, 0U, nullptr);

        const std::array<uint32_t, 5> lightLocMap{0U, VK_ATTACHMENT_UNUSED, VK_ATTACHMENT_UNUSED, VK_ATTACHMENT_UNUSED, VK_ATTACHMENT_UNUSED};
        const std::array<uint32_t, 5> lightInputMap{VK_ATTACHMENT_UNUSED, 0U, 1U, 2U, VK_ATTACHMENT_UNUSED};
        const uint32_t depthInputIdx = 3U;
        VkRenderingAttachmentLocationInfo lightLocInfo{
            VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR, nullptr,
            static_cast<uint32_t>(lightLocMap.size()), lightLocMap.data()
        };
        VkRenderingInputAttachmentIndexInfo lightInputInfo{
            VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR, nullptr,
            static_cast<uint32_t>(lightInputMap.size()), lightInputMap.data(),
            &depthInputIdx, nullptr
        };
        pfnCmdSetAttachmentLocations_(cmd, &lightLocInfo);
        pfnCmdSetInputAttachmentIndices_(cmd, &lightInputInfo);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lightingPipeline_);
        std::array<VkDescriptorSet, 2> lSets{frameDescSets_[currentFrame_], inputDescSet_};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lightingPipelineLayout_, 0U, 2U, lSets.data(), 0U, nullptr);
        vkCmdDraw(cmd, 3U, 1U, 0U, 0U);
        pfnCmdEndRendering_(cmd);
        ++drawCalls;

        transitionImage(cmd, hdrScene_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, gbuf1_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, velocityTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, depth_, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    } else {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Graphics_TBDR_GBuffer_Deferred", 0.2f, 0.85f, 0.4f);
        std::array<VkClearValue, 6> clears{};
        clears[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        clears[2].color = {{0.5f, 0.5f, 1.0f, 0.0f}};
        clears[5].depthStencil = {0.0f, 0U};

        VkRenderPassBeginInfo tbdrRpbi{
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, tbdrRenderPass_,
            tbdrFramebuffer_, renderScissor, 6U, clears.data()
        };
        vkCmdBeginRenderPass(cmd, &tbdrRpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(cmd, 0U, 1U, &renderViewport);
        vkCmdSetScissor(cmd, 0U, 1U, &renderScissor);

        recordGBufferDraws();

        vkCmdNextSubpass(cmd, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lightingPipeline_);
        std::array<VkDescriptorSet, 2> lSets{frameDescSets_[currentFrame_], inputDescSet_};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lightingPipelineLayout_, 0U, 2U, lSets.data(), 0U, nullptr);
        vkCmdDraw(cmd, 3U, 1U, 0U, 0U);
        vkCmdEndRenderPass(cmd);
        ++drawCalls;

        hdrScene_.currentLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        gbuf1_.currentLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        velocityTex_.currentLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        depth_.currentLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    }

    // [Stage 4] Persistent Multi-Mip RG32F Min/Max Hi-Z Pyramid + Half-Res GTAO & Contact Shadows + Shadowed 3D Froxel Fog (Q91:A, Q92:A)
    {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_HiZ_MinMaxPyramid", 0.4f, 0.8f, 0.7f);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hiZPipe_.pipeline);

        // Mip 0: Full-res Reverse-Z depth_ -> half-res RG32F (R=closest max, G=farthest min)
        transitionImageMip(cmd, hiZTex_.image, VK_IMAGE_ASPECT_COLOR_BIT, 0U,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                           VK_ACCESS_SHADER_WRITE_BIT);
        HiZPushGpu hp0{
            halfRenderW, halfRenderH,
            1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h),
            drs.fullUvMaxX, drs.fullUvMaxY,
            1U, 0U
        };
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hiZPipe_.pipelineLayout, 0U, 1U, &hiZPipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, hiZPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(hp0), &hp0);
        vkCmdDispatch(cmd, divUp(halfRenderW, 8U), divUp(halfRenderH, 8U), 1U);
        transitionImageMip(cmd, hiZTex_.image, VK_IMAGE_ASPECT_COLOR_BIT, 0U,
                           VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;

        // Mips 1..hiZMipCount_-1: RG32F pyramid reduction clamped to active DRS sub-rect for conservative next-frame occlusion culling
        uint32_t allocSrcW = halfW;
        uint32_t allocSrcH = halfH;
        uint32_t activeSrcW = halfRenderW;
        uint32_t activeSrcH = halfRenderH;
        for (uint32_t m = 1U; m < hiZMipCount_; ++m) {
            const uint32_t dstW = std::max(activeSrcW / 2U, 1U);
            const uint32_t dstH = std::max(activeSrcH / 2U, 1U);
            const float maxSrcU = (static_cast<float>(activeSrcW) - 0.5f) / static_cast<float>(std::max(allocSrcW, 1U));
            const float maxSrcV = (static_cast<float>(activeSrcH) - 0.5f) / static_cast<float>(std::max(allocSrcH, 1U));

            transitionImageMip(cmd, hiZTex_.image, VK_IMAGE_ASPECT_COLOR_BIT, m,
                               VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                               VK_ACCESS_SHADER_WRITE_BIT);
            HiZPushGpu hpm{
                dstW, dstH,
                1.0f / static_cast<float>(std::max(allocSrcW, 1U)),
                1.0f / static_cast<float>(std::max(allocSrcH, 1U)),
                std::clamp(maxSrcU, 0.0f, 1.0f),
                std::clamp(maxSrcV, 0.0f, 1.0f),
                0U, 0U
            };
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hiZPipe_.pipelineLayout,
                                    0U, 1U, &hiZExtraMipDescSets_[m - 1U], 0U, nullptr);
            vkCmdPushConstants(cmd, hiZPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(hpm), &hpm);
            vkCmdDispatch(cmd, divUp(dstW, 8U), divUp(dstH, 8U), 1U);
            transitionImageMip(cmd, hiZTex_.image, VK_IMAGE_ASPECT_COLOR_BIT, m,
                               VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            ++drawCalls;

            allocSrcW = std::max(allocSrcW / 2U, 1U);
            allocSrcH = std::max(allocSrcH / 2U, 1U);
            activeSrcW = dstW;
            activeSrcH = dstH;
        }
        hiZTex_.currentLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    if (rgSchedule.enableGtao || totalFrameCounter_ == 0U) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_HalfRes_GTAO_ContactShadow", 0.45f, 0.75f, 0.65f);
        transitionImage(cmd, gtaoTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        VkDescriptorSet gtaoSet = (currentFrame_ == 0U) ? gtaoPipe_.descSet : gtaoAltDescSet_;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gtaoPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gtaoPipe_.pipelineLayout, 0U, 1U, &gtaoSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(halfRenderW, 8U), divUp(halfRenderH, 8U), 1U);
        transitionImage(cmd, gtaoTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    const uint32_t fogDiv = std::max(rgSchedule.froxelUpdateDivisor, 1U);
    if ((rgSchedule.enableVolumetricFog && ((totalFrameCounter_ % fogDiv) == 0U || safeLightningFlash > 0.05f)) ||
        totalFrameCounter_ == 0U || !prevFroxelValid_) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_3D_FroxelFog_TemporalReproj", 0.55f, 0.7f, 0.9f);
        const uint32_t dstFroxIdx = prevFroxelValid_ ? (1U - activeFroxelIdx_) : 0U;
        const uint32_t prevFroxIdx = 1U - dstFroxIdx;
        GpuImageResource& prevFrox = (prevFroxIdx == 0U) ? froxelFogA_ : froxelFogB_;
        GpuImageResource& dstFrox = (dstFroxIdx == 0U) ? froxelFogA_ : froxelFogB_;
        if (prevFrox.currentLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            transitionImage(cmd, prevFrox, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            0U, VK_ACCESS_SHADER_READ_BIT, true);
        }
        const VkAccessFlags prevDstRead = (dstFrox.currentLayout == VK_IMAGE_LAYOUT_UNDEFINED) ? 0U : VK_ACCESS_SHADER_READ_BIT;
        transitionImage(cmd, dstFrox, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, prevDstRead, VK_ACCESS_SHADER_WRITE_BIT, true);
        const uint32_t froxSlotIdx = computeDescriptorPingPongIndex(currentFrame_, dstFroxIdx == 1U, kFramesInFlight);
        VkDescriptorSet froxSet = (froxSlotIdx == 0U) ? froxelFogPipe_.descSet : froxelFogExtraDescSets_[froxSlotIdx - 1U];
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, froxelFogPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, froxelFogPipe_.pipelineLayout, 0U, 1U, &froxSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(dstFrox.extent.width, 8U), divUp(dstFrox.extent.height, 8U), 1U);
        transitionImage(cmd, dstFrox, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        activeFroxelIdx_ = dstFroxIdx;
        prevFroxelViewProj_ = vp;
        prevFroxelCameraPos_ = cameraPos;
        prevFroxelCameraForward_ = cleanCamFwd;
        prevFroxelFogMaxDist_ = fogMaxDist;
        prevFroxelValid_ = true;
        ++drawCalls;
    }

    // [Stage 5] DRS Half-Res Stochastic SSR + Optional Live Double-Buffered RT + Temporal Variance-Clipped Denoiser (Q90:A, Q96:A)
    if (rgSchedule.enableSsr || totalFrameCounter_ == 0U) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_StochasticSSR", 0.3f, 0.85f, 0.95f);
        transitionImage(cmd, ssrOutTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        VkDescriptorSet ssrSet = (currentFrame_ == 0U) ? ssrPipe_.descSet : ssrAltDescSet_;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ssrPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ssrPipe_.pipelineLayout, 0U, 1U, &ssrSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(halfRenderW, 8U), divUp(halfRenderH, 8U), 1U);
        transitionImage(cmd, ssrOutTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    if (useLiveRayQuery) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_SelectiveRayQuery_ArenaBLAS_GGX_SkyVis", 0.95f, 0.35f, 0.85f);
        transitionImage(cmd, rtReflectionTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        const bool enableSkyVisBounce = shouldEnableRtSkyVisibilityBounce(thermalState.tier, true);
        rayQueryCtx_.recordBuildTlasAndDispatch(cmd, currentFrame_, invVp, cameraPos, sunDir, sunColor, rainWetness,
                                                activeDynamicLightCount_, halfRenderW, halfRenderH,
                                                drsFullBounds, drsHalfBounds, totalFrameCounter_,
                                                true, enableSkyVisBounce, dynamicScene, geometryArena_.slots());
        transitionImage(cmd, rtReflectionTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    if (rgSchedule.enableSsr || totalFrameCounter_ == 0U) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_Temporal_ReflDenoise", 0.35f, 0.9f, 0.85f);
        GpuImageResource& prevReflHist = pingPongB ? reflHistoryA_ : reflHistoryB_;
        GpuImageResource& currReflHist = pingPongB ? reflHistoryB_ : reflHistoryA_;
        if (prevReflHist.currentLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            transitionImage(cmd, prevReflHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            0U, VK_ACCESS_SHADER_READ_BIT, true);
        }
        const VkAccessFlags prevCurrReflRead = (currReflHist.currentLayout == VK_IMAGE_LAYOUT_UNDEFINED) ? 0U : VK_ACCESS_SHADER_READ_BIT;
        transitionImage(cmd, currReflHist, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        prevCurrReflRead, VK_ACCESS_SHADER_WRITE_BIT, true);
        transitionImage(cmd, denoisedReflTex_, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);

        const uint32_t resetReflHist = (!enablePrevHiZOcclusion || !prevReflHistoryValid_) ? 1U : 0U;
        ReflDenoisePushGpu rdp{
            halfRenderW, halfRenderH,
            1.0f / static_cast<float>(halfRenderW), 1.0f / static_cast<float>(halfRenderH),
            0.12f, 0.14f, 12.0f, 18.0f,
            {drs.fullUvScaleX, drs.fullUvScaleY},
            {drs.fullUvMaxX, drs.fullUvMaxY},
            {drs.halfUvScaleX, drs.halfUvScaleY},
            {drs.halfUvMaxX, drs.halfUvMaxY},
            {prevDrsHalfUvBounds_[0], prevDrsHalfUvBounds_[1]},
            {prevDrsHalfUvBounds_[2], prevDrsHalfUvBounds_[3]},
            0.14f, 1.35f, resetReflHist, 0.0f
        };
        const uint32_t reflSlotIdx = computeDescriptorPingPongIndex(useLiveRayQuery ? 1U : 0U, pingPongB, 2U);
        VkDescriptorSet denoiseSet = (reflSlotIdx == 0U) ? reflDenoisePipe_.descSet : reflDenoiseExtraDescSets_[reflSlotIdx - 1U];
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, reflDenoisePipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, reflDenoisePipe_.pipelineLayout, 0U, 1U, &denoiseSet, 0U, nullptr);
        vkCmdPushConstants(cmd, reflDenoisePipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(rdp), &rdp);
        vkCmdDispatch(cmd, divUp(halfRenderW, 8U), divUp(halfRenderH, 8U), 1U);
        transitionImage(cmd, denoisedReflTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, currReflHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        prevReflHistoryValid_ = true;
        ++drawCalls;
    } else {
        prevReflHistoryValid_ = false;
    }

    // [Stage 6] Temporal Upscaling: Qualcomm SGSR 2.0 OR TAAU Fallback — BOTH write unified upscaledColor_ (Q90:A)
    GpuImageResource& prevHist = pingPongB ? historyA_ : historyB_;
    GpuImageResource& currHist = pingPongB ? historyB_ : historyA_;
    if (prevHist.currentLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        transitionImage(cmd, prevHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0U, VK_ACCESS_SHADER_READ_BIT);
    }
    transitionImage(cmd, currHist, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    const uint32_t upSlotIdx = computeDescriptorPingPongIndex(currentFrame_, pingPongB, kFramesInFlight);

    if (rgSchedule.useSgsr2Upscaler) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_SGSR2_TemporalUpscale", 0.75f, 0.55f, 0.95f);
        transitionImage(cmd, sgsrMdaTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        transitionImage(cmd, sgsrYcocgTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        VkDescriptorSet convSet = (currentFrame_ == 0U) ? sgsr2ConvertPipe_.descSet : sgsr2ConvertAltDescSet_;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2ConvertPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2ConvertPipe_.pipelineLayout, 0U, 1U, &convSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(renderW, 8U), divUp(renderH, 8U), 1U);
        ++drawCalls;

        transitionImage(cmd, sgsrMdaTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, sgsrYcocgTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2UpscalePipe_.pipeline);
        VkDescriptorSet sgsrSet = (upSlotIdx == 0U) ? sgsr2UpscalePipe_.descSet : sgsr2UpscaleExtraDescSets_[upSlotIdx - 1U];
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2UpscalePipe_.pipelineLayout, 0U, 1U, &sgsrSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(w, 8U), divUp(h, 8U), 1U);
        ++drawCalls;

        transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, currHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    } else {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_TAAU_Fallback_DualOutput", 0.65f, 0.55f, 0.9f);
        transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, taauPipe_.pipeline);
        VkDescriptorSet taauSet = (upSlotIdx == 0U) ? taauPipe_.descSet : taauExtraDescSets_[upSlotIdx - 1U];
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, taauPipe_.pipelineLayout, 0U, 1U, &taauSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(w, 8U), divUp(h, 8U), 1U);
        ++drawCalls;
        transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, currHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }

    // [Stage 7] Closed-Loop GPU Auto-Exposure (Unified across SGSR 2.0 & TAAU, Q90:A) + Aliased Bloom
    const float cpuFallbackExposure = std::clamp(std::exp2(-exposureEv + 1.0f), 0.25f, 4.0f);
    if (rgSchedule.enableAutoExposure) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_AutoExposure_ClosedLoop", 0.95f, 0.85f, 0.3f);
        vkCmdFillBuffer(cmd, histogramBuffer_.buffer, 0U, 256U * sizeof(uint32_t), 0U);
        VkBufferMemoryBarrier histFillBarrier{
            VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            histogramBuffer_.buffer, 0ULL, 256ULL * sizeof(uint32_t)
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0U, 0U, nullptr, 1U, &histFillBarrier, 0U, nullptr);

        HistPushGpu histP{w, h, -8.0f, 1.0f / 14.0f};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, autoExposurePipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, autoExposurePipe_.pipelineLayout, 0U, 1U, &autoExposurePipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, autoExposurePipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(histP), &histP);
        vkCmdDispatch(cmd, divUp(w, 16U), divUp(h, 16U), 1U);

        VkBufferMemoryBarrier histReadBarrier{
            VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            histogramBuffer_.buffer, 0ULL, 256ULL * sizeof(uint32_t)
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0U, 0U, nullptr, 1U, &histReadBarrier, 0U, nullptr);

        ExposureReducePushGpu expP{
            -8.0f, 14.0f, frameDt,
            3.0f, 1.15f,
            0.05f, 0.95f,
            0.18f, 0.25f, 4.0f,
            cpuFallbackExposure, 1U
        };
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, autoExposureReducePipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, autoExposureReducePipe_.pipelineLayout, 0U, 1U, &autoExposureReducePipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, autoExposureReducePipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(expP), &expP);
        vkCmdDispatch(cmd, 1U, 1U, 1U);

        VkBufferMemoryBarrier expFragBarrier{
            VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            exposureStateBuffer_.buffer, 0ULL, exposureStateBuffer_.size
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0U, 0U, nullptr, 1U, &expFragBarrier, 0U, nullptr);
        drawCalls += 2U;
    }

    if (rgSchedule.enableBloom || totalFrameCounter_ == 0U) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_DualKawase_Bloom3Pass", 0.95f, 0.55f, 0.25f);
        transitionImage(cmd, bloomMip0_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        BloomPushGpu bp0{halfW, halfH, 1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h), 1.15f, 0.45f, 1.25f, 0U};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipe_.pipelineLayout, 0U, 1U, &bloomPipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, bloomPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(bp0), &bp0);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        transitionImage(cmd, bloomMip0_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

        transitionImage(cmd, bloomMip1_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        BloomPushGpu bp1{quarterW, quarterH, 1.0f / static_cast<float>(halfW), 1.0f / static_cast<float>(halfH), 0.0f, 0.0f, 1.4f, 1U};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipe_.pipelineLayout, 0U, 1U, &bloomDown1DescSet_, 0U, nullptr);
        vkCmdPushConstants(cmd, bloomPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(bp1), &bp1);
        vkCmdDispatch(cmd, divUp(quarterW, 8U), divUp(quarterH, 8U), 1U);
        transitionImage(cmd, bloomMip1_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

        transitionImage(cmd, bloomUpTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        BloomPushGpu bp2{halfW, halfH, 1.0f / static_cast<float>(quarterW), 1.0f / static_cast<float>(quarterH), 0.0f, 0.0f, 1.35f, 2U};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipe_.pipelineLayout, 0U, 1U, &bloomUpDescSet_, 0U, nullptr);
        vkCmdPushConstants(cmd, bloomPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(bp2), &bp2);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        transitionImage(cmd, bloomUpTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        drawCalls += 3U;
    } else if (bloomUpTex_.currentLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        transitionImage(cmd, bloomUpTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, true);
    }

    // [Stage 8] Final Swapchain Post-Process Composite + Context DoF & Rain Lens Optics + Visor Scanner (Q90:A, Q92:A, Q93:A, Q97:A)
    {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Graphics_PostAgxHdr_HorizonScanner", 0.95f, 0.35f, 0.35f);
        VkRenderPassBeginInfo postRpbi{
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, postRenderPass_,
            swapchainFramebuffers_[imageIndex], displayScissor, 0U, nullptr
        };
        vkCmdBeginRenderPass(cmd, &postRpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(cmd, 0U, 1U, &displayViewport);
        vkCmdSetScissor(cmd, 0U, 1U, &displayScissor);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPipelineLayout_, 0U, 1U, &postDescSets_[activeFroxelIdx_], 0U, nullptr);

        // Project nearest undecrypted civic relay node into pre-rotated clip/UV space for visor reticle
        float targetU = -1.0f;
        float targetV = -1.0f;
        if (scannerState.active) {
            const math::Vec4 tClip = math::multiply(
                vp, math::Vec4{scannerState.nearestTargetPos.x, scannerState.nearestTargetPos.y, scannerState.nearestTargetPos.z, 1.0f});
            if (tClip.w > 0.1f) {
                targetU = (tClip.x / tClip.w) * 0.5f + 0.5f;
                targetV = (tClip.y / tClip.w) * 0.5f + 0.5f;
            }
        }

        const PostOpticsDecision optics = computePostOpticsPolicyHost(
            thermalState.tier, rainWetness, cameraSpeedMps,
            scannerState.active && scannerState.pulseIntensity > 0.05f,
            caps_.enableHdr10PqOutput, elapsedSeconds);

        PostPushGpu postP{};
        postP.invResX = 1.0f / static_cast<float>(w);
        postP.invResY = 1.0f / static_cast<float>(h);
        postP.exposureScale = cpuFallbackExposure;
        postP.sharpness = 0.55f;
        postP.bloomStrength = rgSchedule.enableBloom ? (0.14f + audioReactive.engineHarmonicEnergy * 0.05f) : 0.0f;
        postP.dofFocusDepth = optics.dofFocusDepth;
        postP.dofAperture = optics.dofAperture;
        postP.hdrOutputMode = optics.packedHdrModeAndRainPhase;
        postP.maxNits = 1400.0f;
        postP.gtaoStrength = rgSchedule.enableGtao ? 0.55f : 0.0f;
        postP.reflectionBlend = rgSchedule.enableSsr ? (0.45f + rainWetness * 0.35f) : 0.0f;
        postP.fogBlend = rgSchedule.enableVolumetricFog ? 0.65f : 0.0f;
        postP.scannerParams[0] = scannerState.pulseIntensity;
        postP.scannerParams[1] = std::clamp(scannerState.pulseRadiusMeters / gameplay::MissionDirector::kMaxScanPulseRadius, 0.0f, 1.0f);
        postP.scannerParams[2] = targetU;
        postP.scannerParams[3] = targetV;
        postP.fogRangeParams[0] = 0.12f;
        postP.fogRangeParams[1] = 0.25f;
        postP.fogRangeParams[2] = fogMaxDist;
        postP.fogRangeParams[3] = rgSchedule.enableAutoExposure ? 1.0f : 0.0f;
        postP.cameraForward[0] = cleanCamFwd.x;
        postP.cameraForward[1] = cleanCamFwd.y;
        postP.cameraForward[2] = cleanCamFwd.z;
        postP.cameraForward[3] = optics.rainLensStrength;
        std::memcpy(postP.drsFullUvBounds, drsFullBounds.data(), sizeof(postP.drsFullUvBounds));
        std::memcpy(postP.drsHalfUvBounds, drsHalfBounds.data(), sizeof(postP.drsHalfUvBounds));

        vkCmdPushConstants(cmd, postPipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0U, sizeof(postP), &postP);
        vkCmdDraw(cmd, 3U, 1U, 0U, 0U);
        vkCmdEndRenderPass(cmd);
        ++drawCalls;
    }

    if (caps_.enableGpuTimestamps && timestampQueryPool_ != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestampQueryPool_, currentFrame_ * kTimestampSlotsPerFrame + 1U);
    }
    vkEndCommandBuffer(cmd);

    if (imageIndex >= renderFinishedSems_.size() || renderFinishedSems_[imageIndex] == VK_NULL_HANDLE) {
        return false;
    }
    VkSemaphore presentWaitSem = renderFinishedSems_[imageIndex];
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1U, &imageAvailableSems_[currentFrame_], &waitStage, 1U, &cmd, 1U, &presentWaitSem};
    if (vkQueueSubmit(graphicsQueue_, 1U, &si, inFlightFences_[currentFrame_]) == VK_ERROR_DEVICE_LOST) {
        deviceLost_ = true;
        return false;
    }

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1U, &presentWaitSem, 1U, &swapchain_, &imageIndex, nullptr};
    VkResult presRes = vkQueuePresentKHR(graphicsQueue_, &pi);
    if (presRes == VK_ERROR_OUT_OF_DATE_KHR || presRes == VK_SUBOPTIMAL_KHR) {
        ++consecutiveOutOfDateCount_;
        resize(w, h);
    } else if (presRes == VK_ERROR_DEVICE_LOST) {
        deviceLost_ = true;
        return false;
    }

    prevCameraPos_ = cameraPos;
    prevCameraForward_ = cleanCamFwd;
    prevDrsHalfUvBounds_ = drsHalfBounds;
    prevDrsRenderWidth_ = renderW;
    prevDrsRenderHeight_ = renderH;
    prevDrsHalfRenderWidth_ = halfRenderW;
    prevDrsHalfRenderHeight_ = halfRenderH;
    prevDisplayWidth_ = w;
    prevDisplayHeight_ = h;
    prevUsedSgsr2_ = rgSchedule.useSgsr2Upscaler;
    prevHiZValid_ = true;
    prevUpscaleHistoryValid_ = true;

    currentFrame_ = (currentFrame_ + 1U) % kFramesInFlight;
    ++totalFrameCounter_;

    const auto frameEnd = std::chrono::steady_clock::now();
    const float frameMs = std::chrono::duration<float, std::milli>(frameEnd - frameStart).count();
    telemetry.recordFrame(frameMs, lastMeasuredGpuMs_, drawCalls, usedRamBytes,
                          thermalState.lastValidHeadroom, rgSchedule.effectiveDrsScale);
    return true;
}

} // namespace ryokuen::graphics
