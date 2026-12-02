#include "vulkan_renderer.hpp"
#include "vk_internal_structs.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace ryokuen::graphics {

bool VulkanTbdrRenderer::createSamplers() {
    VkSamplerCreateInfo lin{};
    lin.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    lin.magFilter = VK_FILTER_LINEAR;
    lin.minFilter = VK_FILTER_LINEAR;
    lin.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    lin.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    lin.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    lin.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    lin.maxLod = 1.0f;
    if (vkCreateSampler(device_, &lin, nullptr, &linearClampSampler_) != VK_SUCCESS) return false;

    VkSamplerCreateInfo skySci = lin;
    skySci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT; // Seamless 360-degree azimuth wrap for Sky LUT (Q71:A)
    skySci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(device_, &skySci, nullptr, &skyLutSampler_) != VK_SUCCESS) return false;

    VkSamplerCreateInfo nearSci = lin;
    nearSci.magFilter = VK_FILTER_NEAREST;
    nearSci.minFilter = VK_FILTER_NEAREST;
    nearSci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    nearSci.maxLod = VK_LOD_CLAMP_NONE; // Required for multi-mip Reverse-Z Hi-Z pyramid sampling (Q91:A)
    if (vkCreateSampler(device_, &nearSci, nullptr, &nearestClampSampler_) != VK_SUCCESS) return false;

    VkSamplerCreateInfo repSci = lin;
    repSci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    repSci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    repSci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    repSci.maxLod = VK_LOD_CLAMP_NONE; // Multi-mip ASTC 4x4 / RGBA8 asphalt detail tiling (Q99:A)
    return vkCreateSampler(device_, &repSci, nullptr, &repeatLinearSampler_) == VK_SUCCESS;
}

bool VulkanTbdrRenderer::createStaticCityBuffers(const world::CityMeshData& cityData,
                                                 const world::DynamicRigAssets& dynamicRigs,
                                                 core::MemoryBudgetManager& budget) {
    if (cityData.vertices.empty() || cityData.indices.empty()) return false;
    const VkDeviceSize vbSize = static_cast<VkDeviceSize>(cityData.vertices.size()) * sizeof(world::CityVertex);
    const VkDeviceSize ibSize = static_cast<VkDeviceSize>(cityData.indices.size()) * sizeof(uint32_t);
    const VkDeviceSize vehVbSize = static_cast<VkDeviceSize>(std::max<size_t>(dynamicRigs.vehicleVertices.size(), 1U)) * sizeof(world::CityVertex);
    const VkDeviceSize vehIbSize = static_cast<VkDeviceSize>(std::max<size_t>(dynamicRigs.vehicleIndices.size(), 1U)) * sizeof(uint32_t);
    const VkDeviceSize pedSrcSize = static_cast<VkDeviceSize>(std::max<size_t>(dynamicRigs.pedestrianSkinnedVertices.size(), 1U)) * sizeof(world::SkinnedInputVertexGpu);
    // Allocate distinct skinned output slots for all kMaxDynamicPedestrians (48 * 168 * 32B = 252 KB, Q73:A)
    const VkDeviceSize pedOutSize = static_cast<VkDeviceSize>(std::max<size_t>(dynamicRigs.pedestrianSkinnedVertices.size(), 1U)) *
                                    static_cast<VkDeviceSize>(world::kMaxDynamicPedestrians) * 32U;
    const VkDeviceSize pedIbSize = static_cast<VkDeviceSize>(std::max<size_t>(dynamicRigs.pedestrianIndices.size(), 1U)) * sizeof(uint32_t);
    const VkDeviceSize lbSize = sizeof(LightUniformBufferGpu) * kFramesInFlight;

    if (!budgetTracker_.tryAllocate(budget, core::MemoryCategory::Geometry,
                                    vbSize + ibSize + vehVbSize + vehIbSize + pedSrcSize + pedOutSize + pedIbSize + lbSize)) {
        return false;
    }

    const VkMemoryPropertyFlags hostFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkBufferUsageFlags rtGeoExtra = caps_.enableOptionalRayQueryReflections
        ? (VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)
        : 0U;

    if (!createBufferResource(vbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | rtGeoExtra, hostFlags, true, vertexBuffer_)) return false;
    std::memcpy(vertexBuffer_.mapped, cityData.vertices.data(), static_cast<size_t>(vbSize));
    cityVertexCount_ = static_cast<uint32_t>(cityData.vertices.size());

    if (!createBufferResource(ibSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | rtGeoExtra, hostFlags, true, indexBuffer_)) return false;
    std::memcpy(indexBuffer_.mapped, cityData.indices.data(), static_cast<size_t>(ibSize));
    cityIndexCount_ = static_cast<uint32_t>(cityData.indices.size());

    if (!createBufferResource(vehVbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | rtGeoExtra, hostFlags, true, vehicleVertexBuffer_)) return false;
    if (!dynamicRigs.vehicleVertices.empty()) {
        std::memcpy(vehicleVertexBuffer_.mapped, dynamicRigs.vehicleVertices.data(), static_cast<size_t>(vehVbSize));
    }
    vehicleVertexCount_ = static_cast<uint32_t>(dynamicRigs.vehicleVertices.size());

    if (!createBufferResource(vehIbSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | rtGeoExtra, hostFlags, true, vehicleIndexBuffer_)) return false;
    if (!dynamicRigs.vehicleIndices.empty()) {
        std::memcpy(vehicleIndexBuffer_.mapped, dynamicRigs.vehicleIndices.data(), static_cast<size_t>(vehIbSize));
    }
    vehicleIndexCount_ = static_cast<uint32_t>(dynamicRigs.vehicleIndices.size());

    if (!createBufferResource(pedSrcSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostFlags, true, pedSrcSkinnedBuffer_)) return false;
    if (!dynamicRigs.pedestrianSkinnedVertices.empty()) {
        std::memcpy(pedSrcSkinnedBuffer_.mapped, dynamicRigs.pedestrianSkinnedVertices.data(), static_cast<size_t>(pedSrcSize));
    }
    const VkDeviceSize pedBaseVbSize = static_cast<VkDeviceSize>(std::max<size_t>(dynamicRigs.pedestrianBaseTemplateVertices.size(), 1U)) * sizeof(world::CityVertex);
    if (!createBufferResource(pedBaseVbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, hostFlags, true, pedBaseVertexBuffer_)) return false;
    if (!dynamicRigs.pedestrianBaseTemplateVertices.empty()) {
        std::memcpy(pedBaseVertexBuffer_.mapped, dynamicRigs.pedestrianBaseTemplateVertices.data(), static_cast<size_t>(pedBaseVbSize));
    }
    if (!createBufferResource(pedOutSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, pedSkinnedOutBuffer_)) return false;
    if (!createBufferResource(pedIbSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, hostFlags, true, pedIndexBuffer_)) return false;
    if (!dynamicRigs.pedestrianIndices.empty()) {
        std::memcpy(pedIndexBuffer_.mapped, dynamicRigs.pedestrianIndices.data(), static_cast<size_t>(pedIbSize));
    }
    pedVertexCount_ = static_cast<uint32_t>(dynamicRigs.pedestrianSkinnedVertices.size());
    pedIndexCount_ = static_cast<uint32_t>(dynamicRigs.pedestrianIndices.size());

    heroCityLights_ = cityData.lights;
    LightUniformBufferGpu lightBlock{};
    cityLightCount_ = static_cast<uint32_t>(std::min<size_t>(cityData.lights.size(), 32U));
    activeDynamicLightCount_ = cityLightCount_;
    for (uint32_t i = 0; i < cityLightCount_; ++i) {
        lightBlock.lights[i] = cityData.lights[i];
    }

    if (!createBufferResource(sizeof(VkDrawIndexedIndirectCommand) * 64U,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                              hostFlags, true, cullIndirectBuffer_)) return false;
    if (!createBufferResource(64U,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                              hostFlags, true, cullCountBuffer_)) return false;
    if (!createBufferResource(256U * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, hostFlags, true, histogramBuffer_)) return false;
    std::memset(histogramBuffer_.mapped, 0, 256U * sizeof(uint32_t));

    // Closed-loop GPU auto-exposure state buffer initialized cleanly before frame 0 (Q79:A)
    if (!createBufferResource(64U, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostFlags, true, exposureStateBuffer_)) return false;
    ExposureStateGpu initExp{1.0f, 0.18f, 1.0f, 0.0f};
    std::memset(exposureStateBuffer_.mapped, 0, 64U);
    std::memcpy(exposureStateBuffer_.mapped, &initExp, sizeof(initExp));

    const VkDeviceSize maxInstBytes = static_cast<VkDeviceSize>(world::kMaxDynamicVehicles + world::kMaxDynamicPedestrians) *
                                      sizeof(world::DynamicInstanceGpu);
    const VkDeviceSize maxBoneBytes = static_cast<VkDeviceSize>(world::kMaxDynamicPedestrians) *
                                      world::kBonesPerPedestrian * 64U;

    // Phase 9 (Q90:A): Full kFramesInFlight double-buffering of ALL CPU-updated UBOs & cull SSBOs
    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        if (!createBufferResource(sizeof(FrameUniformBufferGpu), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, true, frameUniformBuffers_[i])) return false;
        if (!createBufferResource(sizeof(LightUniformBufferGpu), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, true, lightBuffers_[i])) return false;
        std::memcpy(lightBuffers_[i].mapped, &lightBlock, sizeof(lightBlock));
        if (!createBufferResource(sizeof(CsmUniformBufferGpu), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, true, csmUniformBuffers_[i])) return false;
        if (!createBufferResource(maxInstBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostFlags, true, dynamicInstanceBuffers_[i])) return false;
        if (!createBufferResource(maxBoneBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostFlags, true, pedBoneBuffers_[i])) return false;
        if (!createBufferResource(sizeof(ClusterBoundsGpu) * 64U, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostFlags, true, cullClusterBuffers_[i])) return false;
        std::memset(cullClusterBuffers_[i].mapped, 0, sizeof(ClusterBoundsGpu) * 64U);
        if (!createBufferResource(kComputeSlotStride * 8U, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, true, computeParamsUbos_[i])) return false;
    }
    return true;
}

bool VulkanTbdrRenderer::createBundledAssetGpuResources(core::MemoryBudgetManager& budget) {
    // 1. Upload verified GLB landmark beacon mesh (models/ryokuen_beacon.glb, Q99:A, Q100:A)
    if (bundledBeaconMesh_.vertices.empty() || bundledBeaconMesh_.indices.empty()) {
        return false;
    }
    std::vector<world::CityVertex> placedBeacon = bundledBeaconMesh_.vertices;
    for (auto& v : placedBeacon) {
        // Place scaled landmark beacon at the central harbor plaza (-26m along boulevard)
        v.pos[0] = v.pos[0] * 2.2f;
        v.pos[1] = v.pos[1] * 2.2f;
        v.pos[2] = v.pos[2] * 2.2f - 26.0f;
        v.baseColor[0] = 0.14f;
        v.baseColor[1] = 0.72f;
        v.baseColor[2] = 0.85f;
        v.baseColor[3] = 1.0f;
        v.materialParams[0] = 0.78f; // metallic
        v.materialParams[1] = 0.18f; // roughness
        v.materialParams[2] = 1.0f;  // ClearCoat metallic sheen
        v.materialParams[3] = (v.pos[1] > 2.0f) ? 2.4f : 0.65f; // glowing crown tip
    }

    const VkDeviceSize bVbSize = static_cast<VkDeviceSize>(placedBeacon.size()) * sizeof(world::CityVertex);
    const VkDeviceSize bIbSize = static_cast<VkDeviceSize>(bundledBeaconMesh_.indices.size()) * sizeof(uint32_t);
    if (!budgetTracker_.tryAllocate(budget, core::MemoryCategory::Geometry, bVbSize + bIbSize)) {
        return false;
    }
    const VkMemoryPropertyFlags hostFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (!createBufferResource(bVbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, hostFlags, true, beaconVertexBuffer_)) return false;
    std::memcpy(beaconVertexBuffer_.mapped, placedBeacon.data(), static_cast<size_t>(bVbSize));
    beaconVertexCount_ = static_cast<uint32_t>(placedBeacon.size());

    if (!createBufferResource(bIbSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, hostFlags, true, beaconIndexBuffer_)) return false;
    std::memcpy(beaconIndexBuffer_.mapped, bundledBeaconMesh_.indices.data(), static_cast<size_t>(bIbSize));
    beaconIndexCount_ = static_cast<uint32_t>(bundledBeaconMesh_.indices.size());

    // 2. Upload verified multi-mip KTX2 ASTC 4x4 UNORM (textures/asphalt_wet_astc4x4.ktx2) or RGBA8 fallback (Q99:A, Q100:A)
    if (bundledAsphaltKtx2_.mips.empty() || bundledAsphaltKtx2Bytes_.empty()) {
        return false;
    }
    VkFormatProperties fmtProps{};
    vkGetPhysicalDeviceFormatProperties(physicalDevice_, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, &fmtProps);
    const bool useAstc = caps_.enableAstcTextures &&
                         (bundledAsphaltKtx2_.header.vkFormat == static_cast<uint32_t>(VK_FORMAT_ASTC_4x4_UNORM_BLOCK)) &&
                         ((fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0U);

    VkFormat texFormat = VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t texW = 16U;
    uint32_t texH = 16U;
    uint32_t texMips = 3U;
    std::vector<uint8_t> stagingBytes;
    std::vector<VkBufferImageCopy> copyRegions;

    if (useAstc) {
        texFormat = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
        texW = bundledAsphaltKtx2_.header.pixelWidth;
        texH = bundledAsphaltKtx2_.header.pixelHeight;
        texMips = static_cast<uint32_t>(bundledAsphaltKtx2_.mips.size());
        for (const auto& mip : bundledAsphaltKtx2_.mips) {
            // Strict re-check against CPU buffer bounds before copy
            if (mip.byteOffset > bundledAsphaltKtx2Bytes_.size() ||
                mip.byteLength > (bundledAsphaltKtx2Bytes_.size() - mip.byteOffset)) {
                return false;
            }
            while ((stagingBytes.size() % 16U) != 0U) {
                stagingBytes.push_back(0U);
            }
            const VkDeviceSize off = static_cast<VkDeviceSize>(stagingBytes.size());
            const auto* src = reinterpret_cast<const uint8_t*>(bundledAsphaltKtx2Bytes_.data() + mip.byteOffset);
            stagingBytes.insert(stagingBytes.end(), src, src + mip.byteLength);

            VkBufferImageCopy reg{};
            reg.bufferOffset = off;
            reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip.mipLevel, 0U, 1U};
            reg.imageExtent = {mip.width, mip.height, 1U};
            copyRegions.push_back(reg);
        }
    } else {
        // Safe non-ASTC GPU fallback: deterministic 3-mip 16x16 -> 8x8 -> 4x4 RGBA8 wet-asphalt detail pyramid
        for (uint32_t m = 0U; m < texMips; ++m) {
            const uint32_t mw = std::max(texW >> m, 1U);
            const uint32_t mh = std::max(texH >> m, 1U);
            while ((stagingBytes.size() % 16U) != 0U) {
                stagingBytes.push_back(0U);
            }
            const VkDeviceSize off = static_cast<VkDeviceSize>(stagingBytes.size());
            for (uint32_t y = 0U; y < mh; ++y) {
                for (uint32_t x = 0U; x < mw; ++x) {
                    const auto shade = static_cast<uint8_t>(0x24U + (((x * 5U + y * 7U + m * 3U) % 11U) * 2U));
                    stagingBytes.push_back(shade);
                    stagingBytes.push_back(static_cast<uint8_t>(shade + 2U));
                    stagingBytes.push_back(static_cast<uint8_t>(shade + 6U));
                    stagingBytes.push_back(0xFFU);
                }
            }
            VkBufferImageCopy reg{};
            reg.bufferOffset = off;
            reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0U, 1U};
            reg.imageExtent = {mw, mh, 1U};
            copyRegions.push_back(reg);
        }
    }

    if (stagingBytes.empty() || copyRegions.empty() ||
        !budgetTracker_.tryAllocate(budget, core::MemoryCategory::Textures, static_cast<uint64_t>(stagingBytes.size()))) {
        return false;
    }

    if (!createImageResource({texW, texH, 1U}, texFormat,
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             VK_IMAGE_ASPECT_COLOR_BIT, false, false, asphaltDetailTex_, texMips)) {
        return false;
    }

    GpuBufferResource stagingBuf{};
    if (!createBufferResource(static_cast<VkDeviceSize>(stagingBytes.size()),
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT, hostFlags, true, stagingBuf)) {
        destroyImageResource(asphaltDetailTex_);
        return false;
    }
    std::memcpy(stagingBuf.mapped, stagingBytes.data(), stagingBytes.size());

    VkCommandBuffer uploadCmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbAi{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, commandPool_, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1U
    };
    if (vkAllocateCommandBuffers(device_, &cbAi, &uploadCmd) != VK_SUCCESS) {
        destroyBufferResource(stagingBuf);
        destroyImageResource(asphaltDetailTex_);
        return false;
    }

    VkCommandBufferBeginInfo bi{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr
    };
    vkBeginCommandBuffer(uploadCmd, &bi);
    transitionImage(uploadCmd, asphaltDetailTex_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0U, VK_ACCESS_TRANSFER_WRITE_BIT, true);
    vkCmdCopyBufferToImage(uploadCmd, stagingBuf.buffer, asphaltDetailTex_.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           static_cast<uint32_t>(copyRegions.size()), copyRegions.data());
    transitionImage(uploadCmd, asphaltDetailTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    vkEndCommandBuffer(uploadCmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0U, nullptr, nullptr, 1U, &uploadCmd, 0U, nullptr};
    const VkResult subRes = vkQueueSubmit(graphicsQueue_, 1U, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(graphicsQueue_);
    vkFreeCommandBuffers(device_, commandPool_, 1U, &uploadCmd);
    destroyBufferResource(stagingBuf);
    if (subRes != VK_SUCCESS) {
        destroyImageResource(asphaltDetailTex_);
        return false;
    }

    asphaltDetailIsAstc_ = useAstc;
    // Release transient startup CPU staging memory now that GPU copies are resident
    bundledAsphaltKtx2Bytes_.clear();
    bundledAsphaltKtx2Bytes_.shrink_to_fit();
    bundledBeaconMesh_.vertices.clear();
    bundledBeaconMesh_.indices.clear();
    return true;
}

void VulkanTbdrRenderer::destroyBundledAssetGpuResources() {
    destroyImageResource(asphaltDetailTex_);
    destroyBufferResource(beaconIndexBuffer_);
    destroyBufferResource(beaconVertexBuffer_);
    beaconVertexCount_ = 0U;
    beaconIndexCount_ = 0U;
    asphaltDetailIsAstc_ = false;
    bundledAsphaltKtx2Bytes_.clear();
    bundledAsphaltKtx2_ = {};
    bundledBeaconMesh_ = {};
}

bool VulkanTbdrRenderer::createCsmResources(core::MemoryBudgetManager& budget) {
    const uint64_t approxCsmBytes = static_cast<uint64_t>(kCsmResolution) * kCsmResolution * kCsmCascadeCount * 4ULL;
    if (!budgetTracker_.tryAllocate(budget, core::MemoryCategory::RenderTargets, approxCsmBytes)) return false;

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_D32_SFLOAT;
    ici.extent = {kCsmResolution, kCsmResolution, 1U};
    ici.mipLevels = 1U;
    ici.arrayLayers = kCsmCascadeCount;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &ici, nullptr, &csmImage_) != VK_SUCCESS) return false;

    VkMemoryRequirements memReq{};
    vkGetImageMemoryRequirements(device_, csmImage_, &memReq);
    const uint32_t memIdx = findMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (memIdx == UINT32_MAX) return false;

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, memReq.size, memIdx};
    if (vkAllocateMemory(device_, &mai, nullptr, &csmMemory_) != VK_SUCCESS ||
        vkBindImageMemory(device_, csmImage_, csmMemory_, 0U) != VK_SUCCESS) {
        return false;
    }

    VkImageViewCreateInfo arrViewCi{};
    arrViewCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    arrViewCi.image = csmImage_;
    arrViewCi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    arrViewCi.format = VK_FORMAT_D32_SFLOAT;
    arrViewCi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0U, 1U, 0U, kCsmCascadeCount};
    if (vkCreateImageView(device_, &arrViewCi, nullptr, &csmArrayView_) != VK_SUCCESS) return false;

    for (uint32_t i = 0; i < kCsmCascadeCount; ++i) {
        VkImageViewCreateInfo layerCi = arrViewCi;
        layerCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        layerCi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0U, 1U, i, 1U};
        if (vkCreateImageView(device_, &layerCi, nullptr, &csmLayerViews_[i]) != VK_SUCCESS) return false;
    }

    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.compareEnable = VK_TRUE;
    sci.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    if (vkCreateSampler(device_, &sci, nullptr, &csmSampler_) != VK_SUCCESS) return false;

    VkAttachmentDescription depthAtt{};
    depthAtt.format = VK_FORMAT_D32_SFLOAT;
    depthAtt.samples = VK_SAMPLE_COUNT_1_BIT;
    depthAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depthAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depthAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    depthAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depthAtt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    depthAtt.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

    VkAttachmentReference depthRef{0U, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.pDepthStencilAttachment = &depthRef;

    std::array<VkSubpassDependency, 2> deps{};
    deps[0] = {VK_SUBPASS_EXTERNAL, 0U,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
               VK_ACCESS_SHADER_READ_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0U};
    deps[1] = {0U, VK_SUBPASS_EXTERNAL,
               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_ACCESS_SHADER_READ_BIT, 0U};

    VkRenderPassCreateInfo rpci{
        VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0U, 1U, &depthAtt, 1U, &sub, 2U, deps.data()
    };
    if (vkCreateRenderPass(device_, &rpci, nullptr, &csmRenderPass_) != VK_SUCCESS) return false;

    for (uint32_t i = 0; i < kCsmCascadeCount; ++i) {
        VkFramebufferCreateInfo fbci{
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0U, csmRenderPass_,
            1U, &csmLayerViews_[i], kCsmResolution, kCsmResolution, 1U
        };
        if (vkCreateFramebuffer(device_, &fbci, nullptr, &csmFramebuffers_[i]) != VK_SUCCESS) return false;
    }

    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT, 0U, 64U};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 0U, nullptr, 1U, &pcr};
    if (vkCreatePipelineLayout(device_, &plci, nullptr, &csmPipelineLayout_) != VK_SUCCESS) return false;

    VkShaderModule shadowVert = VK_NULL_HANDLE;
    if (!loadSpirvShaderModule("shaders/shadow_csm.vert.spv", shadowVert)) return false;

    VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, shadowVert, "main", nullptr};
    VkVertexInputBindingDescription vBind{0U, sizeof(world::CityVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription vAttr{0U, 0U, VK_FORMAT_R32G32B32_SFLOAT, offsetof(world::CityVertex, pos)};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0U, 1U, &vBind, 1U, &vAttr};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0U, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkViewport vp{0.0f, 0.0f, static_cast<float>(kCsmResolution), static_cast<float>(kCsmResolution), 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, {kCsmResolution, kCsmResolution}};
    VkPipelineViewportStateCreateInfo vpState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0U, 1U, &vp, 1U, &sc};

    VkPipelineRasterizationStateCreateInfo rast{};
    rast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rast.polygonMode = VK_POLYGON_MODE_FILL;
    rast.cullMode = VK_CULL_MODE_BACK_BIT;
    rast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rast.depthBiasEnable = VK_TRUE;
    rast.depthBiasConstantFactor = 1.6f;
    rast.depthBiasSlopeFactor = 1.8f;
    rast.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0U, VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 1.0f, nullptr, VK_FALSE, VK_FALSE};
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, nullptr, 0U, VK_TRUE, VK_TRUE, VK_COMPARE_OP_LESS_OR_EQUAL, VK_FALSE, VK_FALSE, {}, {}, 0.0f, 1.0f};
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0U, VK_FALSE, VK_LOGIC_OP_COPY, 0U, nullptr, {0, 0, 0, 0}};

    VkGraphicsPipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.stageCount = 1U; pci.pStages = &st; pci.pVertexInputState = &vi; pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vpState; pci.pRasterizationState = &rast; pci.pMultisampleState = &ms;
    pci.pDepthStencilState = &ds; pci.pColorBlendState = &cb;
    pci.layout = csmPipelineLayout_; pci.renderPass = csmRenderPass_;

    const bool ok = (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &pci, nullptr, &csmPipeline_) == VK_SUCCESS);
    vkDestroyShaderModule(device_, shadowVert, nullptr);
    return ok;
}

bool VulkanTbdrRenderer::createDynamicCsmPipeline() {
    if (csmRenderPass_ == VK_NULL_HANDLE || frameDescSetLayout_ == VK_NULL_HANDLE) {
        return false;
    }

    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT, 0U, sizeof(ShadowDynamicPushGpu)};
    VkPipelineLayoutCreateInfo plci{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U,
        1U, &frameDescSetLayout_, 1U, &pcr
    };
    if (vkCreatePipelineLayout(device_, &plci, nullptr, &csmDynamicPipelineLayout_) != VK_SUCCESS) {
        return false;
    }

    VkShaderModule dynShadowVert = VK_NULL_HANDLE;
    if (!loadSpirvShaderModule("shaders/shadow_csm_dynamic.vert.spv", dynShadowVert)) {
        return false;
    }

    VkPipelineShaderStageCreateInfo st{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U,
        VK_SHADER_STAGE_VERTEX_BIT, dynShadowVert, "main", nullptr
    };
    VkVertexInputBindingDescription vBind{0U, sizeof(world::CityVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription vAttr{0U, 0U, VK_FORMAT_R32G32B32_SFLOAT, offsetof(world::CityVertex, pos)};
    VkPipelineVertexInputStateCreateInfo vi{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0U, 1U, &vBind, 1U, &vAttr
    };
    VkPipelineInputAssemblyStateCreateInfo ia{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0U,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE
    };
    VkViewport vp{0.0f, 0.0f, static_cast<float>(kCsmResolution), static_cast<float>(kCsmResolution), 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, {kCsmResolution, kCsmResolution}};
    VkPipelineViewportStateCreateInfo vpState{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0U, 1U, &vp, 1U, &sc
    };

    VkPipelineRasterizationStateCreateInfo rast{};
    rast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rast.polygonMode = VK_POLYGON_MODE_FILL;
    rast.cullMode = VK_CULL_MODE_BACK_BIT;
    rast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rast.depthBiasEnable = VK_TRUE;
    rast.depthBiasConstantFactor = 1.6f;
    rast.depthBiasSlopeFactor = 1.8f;
    rast.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0U,
        VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 1.0f, nullptr, VK_FALSE, VK_FALSE
    };
    VkPipelineDepthStencilStateCreateInfo ds{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, nullptr, 0U,
        VK_TRUE, VK_TRUE, VK_COMPARE_OP_LESS_OR_EQUAL, VK_FALSE, VK_FALSE, {}, {}, 0.0f, 1.0f
    };
    VkPipelineColorBlendStateCreateInfo cb{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0U,
        VK_FALSE, VK_LOGIC_OP_COPY, 0U, nullptr, {0, 0, 0, 0}
    };

    VkGraphicsPipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.stageCount = 1U; pci.pStages = &st; pci.pVertexInputState = &vi; pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vpState; pci.pRasterizationState = &rast; pci.pMultisampleState = &ms;
    pci.pDepthStencilState = &ds; pci.pColorBlendState = &cb;
    pci.layout = csmDynamicPipelineLayout_; pci.renderPass = csmRenderPass_;

    const bool ok = (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &pci, nullptr, &csmDynamicPipeline_) == VK_SUCCESS);
    vkDestroyShaderModule(device_, dynShadowVert, nullptr);
    return ok;
}

void VulkanTbdrRenderer::destroyCsmResources() {
    if (csmDynamicPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, csmDynamicPipeline_, nullptr); csmDynamicPipeline_ = VK_NULL_HANDLE; }
    if (csmDynamicPipelineLayout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, csmDynamicPipelineLayout_, nullptr); csmDynamicPipelineLayout_ = VK_NULL_HANDLE; }
    if (csmPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, csmPipeline_, nullptr); csmPipeline_ = VK_NULL_HANDLE; }
    if (csmPipelineLayout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, csmPipelineLayout_, nullptr); csmPipelineLayout_ = VK_NULL_HANDLE; }
    for (uint32_t i = 0; i < kCsmCascadeCount; ++i) {
        if (csmFramebuffers_[i] != VK_NULL_HANDLE) { vkDestroyFramebuffer(device_, csmFramebuffers_[i], nullptr); csmFramebuffers_[i] = VK_NULL_HANDLE; }
        if (csmLayerViews_[i] != VK_NULL_HANDLE) { vkDestroyImageView(device_, csmLayerViews_[i], nullptr); csmLayerViews_[i] = VK_NULL_HANDLE; }
    }
    if (csmRenderPass_ != VK_NULL_HANDLE) { vkDestroyRenderPass(device_, csmRenderPass_, nullptr); csmRenderPass_ = VK_NULL_HANDLE; }
    if (csmSampler_ != VK_NULL_HANDLE) { vkDestroySampler(device_, csmSampler_, nullptr); csmSampler_ = VK_NULL_HANDLE; }
    if (csmArrayView_ != VK_NULL_HANDLE) { vkDestroyImageView(device_, csmArrayView_, nullptr); csmArrayView_ = VK_NULL_HANDLE; }
    if (csmImage_ != VK_NULL_HANDLE) { vkDestroyImage(device_, csmImage_, nullptr); csmImage_ = VK_NULL_HANDLE; }
    if (csmMemory_ != VK_NULL_HANDLE) { vkFreeMemory(device_, csmMemory_, nullptr); csmMemory_ = VK_NULL_HANDLE; }
}

bool VulkanTbdrRenderer::createDescriptorSetLayoutsAndPool() {
    std::array<VkDescriptorSetLayoutBinding, 8> frameBindings{};
    frameBindings[0] = {0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[1] = {1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[2] = {2U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[3] = {3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[4] = {4U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    frameBindings[5] = {5U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[6] = {6U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    frameBindings[7] = {7U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo frameLci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(frameBindings.size()), frameBindings.data()
    };
    if (vkCreateDescriptorSetLayout(device_, &frameLci, nullptr, &frameDescSetLayout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayoutBinding, 4> inputBindings{};
    for (uint32_t i = 0; i < 4U; ++i) inputBindings[i] = {i, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo inputLci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U, 4U, inputBindings.data()};
    if (vkCreateDescriptorSetLayout(device_, &inputLci, nullptr, &inputDescSetLayout_) != VK_SUCCESS) return false;

    // 7 samplers (Scene, Bloom, Depth, GTAO, DenoisedRefl, FroxelFog, Gbuf1) + 1 readonly ExposureState SSBO (Q79:A, Q80:A, Q97:A)
    std::array<VkDescriptorSetLayoutBinding, 8> postBindings{};
    for (uint32_t i = 0; i < 7U; ++i) postBindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    postBindings[7] = {7U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo postLci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(postBindings.size()), postBindings.data()
    };
    if (vkCreateDescriptorSetLayout(device_, &postLci, nullptr, &postDescSetLayout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorPoolSize, 4> poolSizes{{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kFramesInFlight * 4U},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kFramesInFlight * 3U + 16U},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 4U},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kFramesInFlight * 3U + 6U}
    }};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0U, kFramesInFlight + 6U, 4U, poolSizes.data()};
    if (vkCreateDescriptorPool(device_, &dpci, nullptr, &descriptorPool_) != VK_SUCCESS) return false;

    std::array<VkDescriptorPoolSize, 4> compPoolSizes{{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 64U},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 128U},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 80U},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 48U}
    }};
    VkDescriptorPoolCreateInfo cdpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 80U, 4U, compPoolSizes.data()};
    if (vkCreateDescriptorPool(device_, &cdpci, nullptr, &computeDescPool_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayout, kFramesInFlight> frameLayouts{frameDescSetLayout_, frameDescSetLayout_};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, kFramesInFlight, frameLayouts.data()};
    if (vkAllocateDescriptorSets(device_, &dsai, frameDescSets_.data()) != VK_SUCCESS) return false;

    VkDescriptorSetAllocateInfo inputAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, 1U, &inputDescSetLayout_};
    if (vkAllocateDescriptorSets(device_, &inputAi, &inputDescSet_) != VK_SUCCESS) return false;

    // 2 static post descriptor sets (postDescSets_[0]=froxelFogA_, postDescSets_[1]=froxelFogB_, zero per-frame vkUpdateDescriptorSets, Q97:A, Q100:A)
    std::array<VkDescriptorSetLayout, 2> postLayouts{postDescSetLayout_, postDescSetLayout_};
    VkDescriptorSetAllocateInfo postAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, 2U, postLayouts.data()};
    if (vkAllocateDescriptorSets(device_, &postAi, postDescSets_.data()) != VK_SUCCESS) return false;

    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        VkDescriptorBufferInfo frameBi{frameUniformBuffers_[i].buffer, 0U, sizeof(FrameUniformBufferGpu)};
        VkDescriptorBufferInfo lightBi{lightBuffers_[i].buffer, 0U, sizeof(LightUniformBufferGpu)};
        VkDescriptorBufferInfo csmBi{csmUniformBuffers_[i].buffer, 0U, sizeof(CsmUniformBufferGpu)};
        VkDescriptorImageInfo csmImg{csmSampler_, csmArrayView_, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo dynBi{dynamicInstanceBuffers_[i].buffer, 0U, dynamicInstanceBuffers_[i].size};
        VkDescriptorBufferInfo skinOutBi{pedSkinnedOutBuffer_.buffer, 0U, pedSkinnedOutBuffer_.size};
        VkDescriptorImageInfo asphaltImg{repeatLinearSampler_, asphaltDetailTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

        std::array<VkWriteDescriptorSet, 7> writes{{
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 0U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &frameBi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 1U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &lightBi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 2U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &csmBi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 3U, 0U, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &csmImg, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 4U, 0U, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dynBi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 6U, 0U, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &skinOutBi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 7U, 0U, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &asphaltImg, nullptr, nullptr}
        }};
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()), writes.data(), 0U, nullptr);
    }
    return true;
}

} // namespace ryokuen::graphics
