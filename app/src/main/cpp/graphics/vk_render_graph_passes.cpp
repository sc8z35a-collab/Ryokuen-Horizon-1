#include "vulkan_renderer.hpp"
#include "vk_internal_structs.hpp"

#include <android/log.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>
#include <vector>

namespace ryokuen::graphics {

namespace {
constexpr const char* kPassLogTag = "RyokuenVkPass";
#define RYK_PASS_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kPassLogTag, __VA_ARGS__)
} // namespace

bool VulkanTbdrRenderer::createImageHandleOnly(VkExtent3D extent, VkFormat format, VkImageUsageFlags usage,
                                               VkImageAspectFlags aspect, bool is3D, GpuImageResource& out,
                                               uint32_t mipLevels) {
    out = GpuImageResource{};
    out.format = format;
    out.extent = extent;
    out.aspect = aspect;
    out.mipLevels = std::max(mipLevels, 1U);
    out.is3D = is3D;
    out.currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = is3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = extent;
    ici.mipLevels = out.mipLevels;
    ici.arrayLayers = 1U;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return vkCreateImage(device_, &ici, nullptr, &out.image) == VK_SUCCESS;
}

bool VulkanTbdrRenderer::createImageViewForResource(GpuImageResource& img) {
    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = img.image;
    ivci.viewType = img.is3D ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = img.format;
    ivci.subresourceRange = {img.aspect, 0U, std::max(img.mipLevels, 1U), 0U, 1U};
    return vkCreateImageView(device_, &ivci, nullptr, &img.view) == VK_SUCCESS;
}

bool VulkanTbdrRenderer::createImageResource(VkExtent3D extent, VkFormat format, VkImageUsageFlags usage,
                                             VkImageAspectFlags aspect, bool lazyPreferred, bool is3D,
                                             GpuImageResource& out, uint32_t mipLevels) {
    if (!createImageHandleOnly(extent, format, usage, aspect, is3D, out, mipLevels)) {
        return false;
    }

    VkMemoryRequirements memReq{};
    vkGetImageMemoryRequirements(device_, out.image, &memReq);
    uint32_t memIdx = UINT32_MAX;
    bool usedLazy = false;
    if (lazyPreferred && caps_.useTransientLazilyAllocatedGBuffer) {
        memIdx = findMemoryType(memReq.memoryTypeBits,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
        usedLazy = (memIdx != UINT32_MAX);
    }
    if (memIdx == UINT32_MAX) {
        memIdx = findMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (memIdx == UINT32_MAX) {
        destroyImageResource(out);
        return false;
    }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, memReq.size, memIdx};
    if (vkAllocateMemory(device_, &mai, nullptr, &out.memory) != VK_SUCCESS ||
        vkBindImageMemory(device_, out.image, out.memory, 0U) != VK_SUCCESS) {
        destroyImageResource(out);
        return false;
    }
    out.allocatedBytes = usedLazy ? 0ULL : memReq.size;
    if (!createImageViewForResource(out)) {
        destroyImageResource(out);
        return false;
    }
    return true;
}

void VulkanTbdrRenderer::destroyImageResource(GpuImageResource& img) {
    if (img.view != VK_NULL_HANDLE) {
        vkDestroyImageView(device_, img.view, nullptr);
        img.view = VK_NULL_HANDLE;
    }
    if (img.image != VK_NULL_HANDLE) {
        vkDestroyImage(device_, img.image, nullptr);
        img.image = VK_NULL_HANDLE;
    }
    if (!img.aliased && img.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device_, img.memory, nullptr);
        img.memory = VK_NULL_HANDLE;
    }
    img.allocatedBytes = 0ULL;
    img.aliased = false;
    img.mipLevels = 1U;
    img.currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
}

bool VulkanTbdrRenderer::createRenderGraphImages() {
    if (budgetRef_ != nullptr) {
        swapchainBudgetTracker_.releaseAll(*budgetRef_);
    }

    const uint32_t w = swapchainExtent_.width;
    const uint32_t h = swapchainExtent_.height;
    const uint32_t halfW = std::max(w / 2U, 16U);
    const uint32_t halfH = std::max(h / 2U, 16U);
    const uint32_t quarterW = std::max(w / 4U, 8U);
    const uint32_t quarterH = std::max(h / 4U, 8U);

    // Compile declarative Render Graph DAG fail-closed before image creation
    core::RenderGraphSchedule initSched{};
    initSched.enableSelectiveRayQuery = caps_.enableOptionalRayQueryReflections;
    compiledGraph_ = buildRyokuenPhase3RenderGraph(w, h, initSched);
    if (!compiledGraph_.valid) {
        RYK_PASS_LOGE("RenderGraph DAG compilation failed: %s", compiledGraph_.diagnostic.c_str());
        return false;
    }

    const VkImageUsageFlags gbufTransient =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    const VkImageUsageFlags gbufSampled =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkImageUsageFlags storageSampled = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

    // Persistent / TBDR-tile attachments (cross-frame history, multi-frame cached LUT/Froxel, persistent Hi-Z pyramid)
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R8G8B8A8_UNORM, gbufTransient, VK_IMAGE_ASPECT_COLOR_BIT, true, false, gbuf0_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_A2B10G10R10_UNORM_PACK32, gbufSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, gbuf1_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_B10G11R11_UFLOAT_PACK32, gbufTransient, VK_IMAGE_ASPECT_COLOR_BIT, true, false, gbuf2_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, false, false, velocityTex_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, false, false, depth_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, false, false, hdrScene_)) return false;
    if (!createImageResource({192U, 108U, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, skyLutTex_)) return false;
    if (!createImageResource({160U, 90U, 32U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, true, froxelFogA_)) return false;
    if (!createImageResource({160U, 90U, 32U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, true, froxelFogB_)) return false;
    if (!createImageResource({halfW, halfH, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, reflHistoryA_)) return false;
    if (!createImageResource({halfW, halfH, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, reflHistoryB_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, historyA_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, historyB_)) return false;

    // Phase 9 (Q91:A): Persistent multi-mip RG32F Min/Max Hi-Z pyramid (kept outside PhysicalAliasPool so Bloom never clobbers prev-frame occlusion depth)
    hiZMipCount_ = 1U;
    uint32_t mw = halfW;
    uint32_t mh = halfH;
    while (hiZMipCount_ < kMaxHiZMips && mw >= 32U && mh >= 32U) {
        mw = std::max(mw / 2U, 1U);
        mh = std::max(mh / 2U, 1U);
        ++hiZMipCount_;
    }
    if (!createImageResource({halfW, halfH, 1U}, VK_FORMAT_R32G32_SFLOAT, storageSampled,
                             VK_IMAGE_ASPECT_COLOR_BIT, false, false, hiZTex_, hiZMipCount_)) {
        return false;
    }
    hiZMipViews_.fill(VK_NULL_HANDLE);
    for (uint32_t m = 0U; m < hiZMipCount_; ++m) {
        VkImageViewCreateInfo mci{};
        mci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        mci.image = hiZTex_.image;
        mci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        mci.format = hiZTex_.format;
        mci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, m, 1U, 0U, 1U};
        if (vkCreateImageView(device_, &mci, nullptr, &hiZMipViews_[m]) != VK_SUCCESS) {
            return false;
        }
    }

    // Phase 4-10 Physical Shared VkDeviceMemory Aliasing for single-frame transient Compute targets (Q55:A, Q80:A, Q92:A, Q100:A)
    // Exact intra-frame lifetimes match renderFrame() stage ordering [1..8]:
    //   1:GTAO+ContactShadow(RG8)/SSR/RT -> 2:TemporalReflDenoise/SGSR2_Conv -> 3:Upscale(SGSR2|TAAU) -> 4:BloomD0 -> 5:BloomD1 -> 6:BloomUp -> 8:Post
    struct TransientTargetSpec {
        RgResourceId id;
        GpuImageResource* target;
        VkExtent3D extent;
        VkFormat format;
        uint32_t firstOrder;
        uint32_t lastOrder;
    };
    const std::array<TransientTargetSpec, 10> transients{{
        {1U,  &gtaoTex_,         {halfW, halfH, 1U},       VK_FORMAT_R8G8_UNORM,           1U, 8U},
        {2U,  &ssrOutTex_,       {halfW, halfH, 1U},       VK_FORMAT_R16G16B16A16_SFLOAT,  1U, 2U},
        {3U,  &rtReflectionTex_, {halfW, halfH, 1U},       VK_FORMAT_R16G16B16A16_SFLOAT,  1U, 2U},
        {4U,  &denoisedReflTex_, {halfW, halfH, 1U},       VK_FORMAT_R16G16B16A16_SFLOAT,  2U, 8U},
        {5U,  &sgsrMdaTex_,      {w, h, 1U},               VK_FORMAT_R16G16B16A16_SFLOAT,  2U, 3U},
        {6U,  &sgsrYcocgTex_,    {w, h, 1U},               VK_FORMAT_R32_UINT,             2U, 3U},
        {7U,  &upscaledColor_,   {w, h, 1U},               VK_FORMAT_R16G16B16A16_SFLOAT,  3U, 8U},
        {8U,  &bloomMip0_,       {halfW, halfH, 1U},       VK_FORMAT_R16G16B16A16_SFLOAT,  4U, 5U},
        {9U,  &bloomMip1_,       {quarterW, quarterH, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT,  5U, 6U},
        {10U, &bloomUpTex_,      {halfW, halfH, 1U},       VK_FORMAT_R16G16B16A16_SFLOAT,  6U, 8U},
    }};

    std::vector<PhysicalAliasRequest> aliasReqs;
    std::vector<std::pair<RgResourceId, VkImage>> aliasImages;
    aliasReqs.reserve(transients.size());
    aliasImages.reserve(transients.size());

    for (const auto& t : transients) {
        if (!createImageHandleOnly(t.extent, t.format, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, *t.target)) {
            return false;
        }
        t.target->aliased = true;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device_, t.target->image, &req);
        const uint32_t memIdx = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (memIdx == UINT32_MAX) {
            return false;
        }
        aliasReqs.push_back({t.id, memIdx, req.size, req.alignment, t.firstOrder, t.lastOrder});
        aliasImages.emplace_back(t.id, t.target->image);
    }

    physicalAliasPlan_ = computePhysicalAliasPlan(aliasReqs);
    if (!aliasedMemoryPool_.allocateAndBindImages(device_, physicalAliasPlan_, aliasImages)) {
        RYK_PASS_LOGE("Physical shared VkDeviceMemory aliasing pool binding failed");
        return false;
    }

    for (const auto& t : transients) {
        if (!createImageViewForResource(*t.target)) {
            return false;
        }
    }

    // Phase 17 (Q134:A): Charge all persistent non-lazy RenderGraph images + PhysicalAliasPool into RenderTargets budget
    const std::array<uint64_t, 15> rgByteTerms{{
        static_cast<uint64_t>(gbuf0_.allocatedBytes),
        static_cast<uint64_t>(gbuf1_.allocatedBytes),
        static_cast<uint64_t>(gbuf2_.allocatedBytes),
        static_cast<uint64_t>(velocityTex_.allocatedBytes),
        static_cast<uint64_t>(depth_.allocatedBytes),
        static_cast<uint64_t>(hdrScene_.allocatedBytes),
        static_cast<uint64_t>(skyLutTex_.allocatedBytes),
        static_cast<uint64_t>(froxelFogA_.allocatedBytes),
        static_cast<uint64_t>(froxelFogB_.allocatedBytes),
        static_cast<uint64_t>(reflHistoryA_.allocatedBytes),
        static_cast<uint64_t>(reflHistoryB_.allocatedBytes),
        static_cast<uint64_t>(historyA_.allocatedBytes),
        static_cast<uint64_t>(historyB_.allocatedBytes),
        static_cast<uint64_t>(hiZTex_.allocatedBytes),
        aliasedMemoryPool_.allocatedBytes()
    }};
    uint64_t totalRgBytes = 0ULL;
    for (uint64_t term : rgByteTerms) {
        if (term > (UINT64_MAX - totalRgBytes)) {
            RYK_PASS_LOGE("RenderGraph RenderTargets byte total overflow");
            destroyRenderGraphImages();
            return false;
        }
        totalRgBytes += term;
    }
    if (budgetRef_ != nullptr &&
        !swapchainBudgetTracker_.tryAllocate(*budgetRef_, core::MemoryCategory::RenderTargets, totalRgBytes)) {
        RYK_PASS_LOGE("RenderGraph RenderTargets budget cap exceeded (%llu KB)",
                      static_cast<unsigned long long>(totalRgBytes / 1024ULL));
        destroyRenderGraphImages();
        return false;
    }
    return true;
}

void VulkanTbdrRenderer::destroyRenderGraphImages() {
    destroyImageResource(bloomUpTex_);
    destroyImageResource(bloomMip1_);
    destroyImageResource(bloomMip0_);
    destroyImageResource(upscaledColor_);
    destroyImageResource(historyB_);
    destroyImageResource(historyA_);
    destroyImageResource(sgsrYcocgTex_);
    destroyImageResource(sgsrMdaTex_);
    destroyImageResource(reflHistoryB_);
    destroyImageResource(reflHistoryA_);
    destroyImageResource(denoisedReflTex_);
    destroyImageResource(rtReflectionTex_);
    destroyImageResource(ssrOutTex_);
    destroyImageResource(froxelFogB_);
    destroyImageResource(froxelFogA_);
    destroyImageResource(skyLutTex_);
    destroyImageResource(gtaoTex_);
    for (VkImageView& mv : hiZMipViews_) {
        if (mv != VK_NULL_HANDLE) {
            vkDestroyImageView(device_, mv, nullptr);
            mv = VK_NULL_HANDLE;
        }
    }
    hiZMipCount_ = 1U;
    destroyImageResource(hiZTex_);
    aliasedMemoryPool_.destroy(device_);
    physicalAliasPlan_ = {};

    destroyImageResource(hdrScene_);
    destroyImageResource(depth_);
    destroyImageResource(velocityTex_);
    destroyImageResource(gbuf2_);
    destroyImageResource(gbuf1_);
    destroyImageResource(gbuf0_);

    if (budgetRef_ != nullptr) {
        swapchainBudgetTracker_.releaseAll(*budgetRef_);
    }
}

bool VulkanTbdrRenderer::buildComputePipeline(const char* spvPath,
                                              const std::vector<VkDescriptorSetLayoutBinding>& bindings,
                                              uint32_t pushConstantBytes,
                                              ComputePassPipeline& out) {
    out = ComputePassPipeline{};
    VkDescriptorSetLayoutCreateInfo lci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(bindings.size()), bindings.data()
    };
    if (vkCreateDescriptorSetLayout(device_, &lci, nullptr, &out.descLayout) != VK_SUCCESS) return false;

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0U, pushConstantBytes};
    VkPipelineLayoutCreateInfo plci{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U,
        1U, &out.descLayout,
        pushConstantBytes > 0U ? 1U : 0U,
        pushConstantBytes > 0U ? &pcr : nullptr
    };
    if (vkCreatePipelineLayout(device_, &plci, nullptr, &out.pipelineLayout) != VK_SUCCESS) {
        destroyComputePipeline(out);
        return false;
    }

    VkShaderModule mod = VK_NULL_HANDLE;
    if (!loadSpirvShaderModule(spvPath, mod)) {
        destroyComputePipeline(out);
        return false;
    }

    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    cpci.layout = out.pipelineLayout;
    const VkResult res = vkCreateComputePipelines(device_, pipelineCache_, 1U, &cpci, nullptr, &out.pipeline);
    vkDestroyShaderModule(device_, mod, nullptr);
    if (res != VK_SUCCESS) {
        destroyComputePipeline(out);
        return false;
    }

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, computeDescPool_, 1U, &out.descLayout};
    if (vkAllocateDescriptorSets(device_, &dsai, &out.descSet) != VK_SUCCESS) {
        destroyComputePipeline(out);
        return false;
    }
    return true;
}

void VulkanTbdrRenderer::destroyComputePipeline(ComputePassPipeline& cp) {
    if (cp.descSet != VK_NULL_HANDLE && computeDescPool_ != VK_NULL_HANDLE) {
        vkFreeDescriptorSets(device_, computeDescPool_, 1U, &cp.descSet);
        cp.descSet = VK_NULL_HANDLE;
    }
    if (cp.pipeline != VK_NULL_HANDLE) { vkDestroyPipeline(device_, cp.pipeline, nullptr); cp.pipeline = VK_NULL_HANDLE; }
    if (cp.pipelineLayout != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, cp.pipelineLayout, nullptr); cp.pipelineLayout = VK_NULL_HANDLE; }
    if (cp.descLayout != VK_NULL_HANDLE) { vkDestroyDescriptorSetLayout(device_, cp.descLayout, nullptr); cp.descLayout = VK_NULL_HANDLE; }
}

bool VulkanTbdrRenderer::createComputePipelines() {
    auto bUbo = [](uint32_t b) { return VkDescriptorSetLayoutBinding{b, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}; };
    auto bSsbo = [](uint32_t b) { return VkDescriptorSetLayoutBinding{b, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}; };
    auto bSamp = [](uint32_t b) { return VkDescriptorSetLayoutBinding{b, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}; };
    auto bImg = [](uint32_t b) { return VkDescriptorSetLayoutBinding{b, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}; };

    if (!buildComputePipeline("shaders/skinning.comp.spv", {bSsbo(0), bSsbo(1), bSsbo(2)}, sizeof(SkinPushGpu), skinningPipe_)) return false;
    if (!buildComputePipeline("shaders/gpu_cull.comp.spv", {bUbo(0), bSsbo(1), bSsbo(2), bSsbo(3), bSamp(4)}, 0U, gpuCullPipe_)) return false;
    if (!buildComputePipeline("shaders/sky_lut.comp.spv", {bUbo(0), bImg(1)}, 0U, skyLutPipe_)) return false;
    if (!buildComputePipeline("shaders/hiz_downsample.comp.spv", {bSamp(0), bImg(1)}, sizeof(HiZPushGpu), hiZPipe_)) return false;
    if (!buildComputePipeline("shaders/gtao_halfres.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bImg(3)}, 0U, gtaoPipe_)) return false;
    if (!buildComputePipeline("shaders/volumetric_fog.comp.spv", {bUbo(0), bUbo(1), bImg(2), bUbo(3), bSamp(4), bSamp(5)}, 0U, froxelFogPipe_)) return false;
    if (!buildComputePipeline("shaders/ssr_stochastic.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bSamp(3), bImg(4)}, 0U, ssrPipe_)) return false;
    if (!buildComputePipeline("shaders/reflection_denoise.comp.spv", {bSamp(0), bSamp(1), bSamp(2), bImg(3), bSamp(4), bSamp(5), bImg(6)}, sizeof(ReflDenoisePushGpu), reflDenoisePipe_)) return false;
    if (!buildComputePipeline("shaders/sgsr2_convert.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bSamp(3), bImg(4), bImg(5)}, 0U, sgsr2ConvertPipe_)) return false;
    if (!buildComputePipeline("shaders/sgsr2_upscale.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bSamp(3), bImg(4), bImg(5)}, 0U, sgsr2UpscalePipe_)) return false;
    if (!buildComputePipeline("shaders/taau_fallback.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bSamp(3), bImg(4), bImg(5)}, 0U, taauPipe_)) return false;
    if (!buildComputePipeline("shaders/bloom_kawase.comp.spv", {bSamp(0), bImg(1)}, sizeof(BloomPushGpu), bloomPipe_)) return false;
    if (!buildComputePipeline("shaders/auto_exposure_hist.comp.spv", {bSamp(0), bSsbo(1)}, sizeof(HistPushGpu), autoExposurePipe_)) return false;
    if (!buildComputePipeline("shaders/auto_exposure_reduce.comp.spv", {bSsbo(0), bSsbo(1)}, sizeof(ExposureReducePushGpu), autoExposureReducePipe_)) return false;

    auto allocExtra = [&](VkDescriptorSetLayout layout, VkDescriptorSet& dst) -> bool {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, computeDescPool_, 1U, &layout};
        return vkAllocateDescriptorSets(device_, &ai, &dst) == VK_SUCCESS;
    };
    if (!allocExtra(skinningPipe_.descLayout, skinningAltDescSet_)) return false;
    if (!allocExtra(gpuCullPipe_.descLayout, gpuCullAltDescSet_)) return false;
    if (!allocExtra(skyLutPipe_.descLayout, skyLutAltDescSet_)) return false;
    if (!allocExtra(gtaoPipe_.descLayout, gtaoAltDescSet_)) return false;
    if (!allocExtra(ssrPipe_.descLayout, ssrAltDescSet_)) return false;
    if (!allocExtra(sgsr2ConvertPipe_.descLayout, sgsr2ConvertAltDescSet_)) return false;
    if (!allocExtra(bloomPipe_.descLayout, bloomDown1DescSet_)) return false;
    if (!allocExtra(bloomPipe_.descLayout, bloomUpDescSet_)) return false;

    hiZExtraMipDescSets_.fill(VK_NULL_HANDLE);
    for (uint32_t m = 1U; m < hiZMipCount_; ++m) {
        if (!allocExtra(hiZPipe_.descLayout, hiZExtraMipDescSets_[m - 1U])) return false;
    }
    froxelFogExtraDescSets_.fill(VK_NULL_HANDLE);
    reflDenoiseExtraDescSets_.fill(VK_NULL_HANDLE);
    sgsr2UpscaleExtraDescSets_.fill(VK_NULL_HANDLE);
    taauExtraDescSets_.fill(VK_NULL_HANDLE);
    for (uint32_t i = 0U; i < 3U; ++i) {
        if (!allocExtra(froxelFogPipe_.descLayout, froxelFogExtraDescSets_[i])) return false;
        if (!allocExtra(reflDenoisePipe_.descLayout, reflDenoiseExtraDescSets_[i])) return false;
        if (!allocExtra(sgsr2UpscalePipe_.descLayout, sgsr2UpscaleExtraDescSets_[i])) return false;
        if (!allocExtra(taauPipe_.descLayout, taauExtraDescSets_[i])) return false;
    }

    updateComputeDescriptorSets();
    return true;
}

void VulkanTbdrRenderer::destroyComputePipelines() {
    auto freeExtra = [&](VkDescriptorSet& ds) {
        if (ds != VK_NULL_HANDLE && computeDescPool_ != VK_NULL_HANDLE) {
            vkFreeDescriptorSets(device_, computeDescPool_, 1U, &ds);
            ds = VK_NULL_HANDLE;
        }
    };
    for (VkDescriptorSet& ds : taauExtraDescSets_) freeExtra(ds);
    for (VkDescriptorSet& ds : sgsr2UpscaleExtraDescSets_) freeExtra(ds);
    for (VkDescriptorSet& ds : reflDenoiseExtraDescSets_) freeExtra(ds);
    for (VkDescriptorSet& ds : froxelFogExtraDescSets_) freeExtra(ds);
    for (VkDescriptorSet& ds : hiZExtraMipDescSets_) freeExtra(ds);
    freeExtra(bloomUpDescSet_);
    freeExtra(bloomDown1DescSet_);
    freeExtra(sgsr2ConvertAltDescSet_);
    freeExtra(ssrAltDescSet_);
    freeExtra(gtaoAltDescSet_);
    freeExtra(skyLutAltDescSet_);
    freeExtra(gpuCullAltDescSet_);
    freeExtra(skinningAltDescSet_);
    destroyComputePipeline(autoExposureReducePipe_);
    destroyComputePipeline(autoExposurePipe_);
    destroyComputePipeline(bloomPipe_);
    destroyComputePipeline(taauPipe_);
    destroyComputePipeline(sgsr2UpscalePipe_);
    destroyComputePipeline(sgsr2ConvertPipe_);
    destroyComputePipeline(reflDenoisePipe_);
    destroyComputePipeline(ssrPipe_);
    destroyComputePipeline(froxelFogPipe_);
    destroyComputePipeline(gtaoPipe_);
    destroyComputePipeline(hiZPipe_);
    destroyComputePipeline(skyLutPipe_);
    destroyComputePipeline(gpuCullPipe_);
    destroyComputePipeline(skinningPipe_);
}

void VulkanTbdrRenderer::updateComputeDescriptorSets() {
    auto writeBuf = [](VkDescriptorSet set, uint32_t binding, VkDescriptorType type, const VkDescriptorBufferInfo* bi) {
        return VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, binding, 0U, 1U, type, nullptr, bi, nullptr};
    };
    auto writeImg = [](VkDescriptorSet set, uint32_t binding, VkDescriptorType type, const VkDescriptorImageInfo* ii) {
        return VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, binding, 0U, 1U, type, ii, nullptr, nullptr};
    };

    VkDescriptorImageInfo depthRo{nearestClampSampler_, depth_.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo gbuf1Ro{nearestClampSampler_, gbuf1_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo hdrRo{linearClampSampler_, hdrScene_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo hiZRo{nearestClampSampler_, hiZTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo velRo{nearestClampSampler_, velocityTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo skyImg{VK_NULL_HANDLE, skyLutTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo gtaoOut{VK_NULL_HANDLE, gtaoTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo froxARo{linearClampSampler_, froxelFogA_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo froxBRo{linearClampSampler_, froxelFogB_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo froxAOut{VK_NULL_HANDLE, froxelFogA_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo froxBOut{VK_NULL_HANDLE, froxelFogB_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo csmImgRo{csmSampler_, csmArrayView_, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo ssrOut{VK_NULL_HANDLE, ssrOutTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mdaOut{VK_NULL_HANDLE, sgsrMdaTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ycocgOut{VK_NULL_HANDLE, sgsrYcocgTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mdaRo{linearClampSampler_, sgsrMdaTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo ycocgRo{nearestClampSampler_, sgsrYcocgTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo histARo{linearClampSampler_, historyA_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo histBRo{linearClampSampler_, historyB_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo histAOut{VK_NULL_HANDLE, historyA_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo histBOut{VK_NULL_HANDLE, historyB_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo upOut{VK_NULL_HANDLE, upscaledColor_.view, VK_IMAGE_LAYOUT_GENERAL};

    // 1. Per-frame double-buffered compute descriptor sets (Phase 9-10 Q90:A, Q97:A, Q100:A — zero WRITE_AFTER_READ hazards)
    VkDescriptorBufferInfo skinIn{pedSrcSkinnedBuffer_.buffer, 0U, pedSrcSkinnedBuffer_.size};
    VkDescriptorBufferInfo skinOut{pedSkinnedOutBuffer_.buffer, 0U, pedSkinnedOutBuffer_.size};
    VkDescriptorBufferInfo cullInd{cullIndirectBuffer_.buffer, 0U, cullIndirectBuffer_.size};
    VkDescriptorBufferInfo cullCnt{cullCountBuffer_.buffer, 0U, cullCountBuffer_.size};

    const std::array<VkDescriptorSet, kFramesInFlight> skinSets{skinningPipe_.descSet, skinningAltDescSet_};
    const std::array<VkDescriptorSet, kFramesInFlight> cullSets{gpuCullPipe_.descSet, gpuCullAltDescSet_};
    const std::array<VkDescriptorSet, kFramesInFlight> skySets{skyLutPipe_.descSet, skyLutAltDescSet_};
    const std::array<VkDescriptorSet, kFramesInFlight> gtaoSets{gtaoPipe_.descSet, gtaoAltDescSet_};
    const std::array<VkDescriptorSet, kFramesInFlight> ssrSets{ssrPipe_.descSet, ssrAltDescSet_};
    const std::array<VkDescriptorSet, kFramesInFlight> sgsrConvSets{sgsr2ConvertPipe_.descSet, sgsr2ConvertAltDescSet_};

    for (uint32_t f = 0U; f < kFramesInFlight; ++f) {
        VkDescriptorBufferInfo skinBones{pedBoneBuffers_[f].buffer, 0U, pedBoneBuffers_[f].size};
        std::array<VkWriteDescriptorSet, 3> skinW{
            writeBuf(skinSets[f], 0U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &skinIn),
            writeBuf(skinSets[f], 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &skinBones),
            writeBuf(skinSets[f], 2U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &skinOut)
        };
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(skinW.size()), skinW.data(), 0U, nullptr);

        VkDescriptorBufferInfo cullUbo{computeParamsUbos_[f].buffer, 0U * kComputeSlotStride, sizeof(CullUniformsGpu)};
        VkDescriptorBufferInfo cullClusters{cullClusterBuffers_[f].buffer, 0U, cullClusterBuffers_[f].size};
        std::array<VkWriteDescriptorSet, 5> cullW{
            writeBuf(cullSets[f], 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &cullUbo),
            writeBuf(cullSets[f], 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &cullClusters),
            writeBuf(cullSets[f], 2U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &cullInd),
            writeBuf(cullSets[f], 3U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &cullCnt),
            writeImg(cullSets[f], 4U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hiZRo)
        };
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(cullW.size()), cullW.data(), 0U, nullptr);

        VkDescriptorBufferInfo skyUbo{computeParamsUbos_[f].buffer, 1U * kComputeSlotStride, sizeof(SkyLutUniformsGpu)};
        std::array<VkWriteDescriptorSet, 2> skyW{
            writeBuf(skySets[f], 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &skyUbo),
            writeImg(skySets[f], 1U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &skyImg)
        };
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(skyW.size()), skyW.data(), 0U, nullptr);

        VkDescriptorBufferInfo gtaoUbo{computeParamsUbos_[f].buffer, 2U * kComputeSlotStride, sizeof(GtaoUniformsGpu)};
        std::array<VkWriteDescriptorSet, 4> gtaoW{
            writeBuf(gtaoSets[f], 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &gtaoUbo),
            writeImg(gtaoSets[f], 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depthRo),
            writeImg(gtaoSets[f], 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &gbuf1Ro),
            writeImg(gtaoSets[f], 3U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &gtaoOut)
        };
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(gtaoW.size()), gtaoW.data(), 0U, nullptr);

        // Temporal 3D Froxel Fog 2x2 static descriptor sets: frameSlot x dstIsB (Q97:A, Q100:A)
        VkDescriptorBufferInfo froxUbo{computeParamsUbos_[f].buffer, 3U * kComputeSlotStride, sizeof(FroxelUniformsGpu)};
        VkDescriptorBufferInfo lightBi{lightBuffers_[f].buffer, 0U, sizeof(LightUniformBufferGpu)};
        VkDescriptorBufferInfo csmBi{csmUniformBuffers_[f].buffer, 0U, sizeof(CsmUniformBufferGpu)};
        for (uint32_t dstIsB = 0U; dstIsB < 2U; ++dstIsB) {
            const uint32_t fSlotIdx = computeDescriptorPingPongIndex(f, dstIsB == 1U, kFramesInFlight);
            VkDescriptorSet froxSet = (fSlotIdx == 0U) ? froxelFogPipe_.descSet : froxelFogExtraDescSets_[fSlotIdx - 1U];
            const VkDescriptorImageInfo& froxOutInfo = (dstIsB == 1U) ? froxBOut : froxAOut;
            const VkDescriptorImageInfo& prevFroxRo = (dstIsB == 1U) ? froxARo : froxBRo;
            std::array<VkWriteDescriptorSet, 6> froxW{
                writeBuf(froxSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &froxUbo),
                writeBuf(froxSet, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &lightBi),
                writeImg(froxSet, 2U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &froxOutInfo),
                writeBuf(froxSet, 3U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &csmBi),
                writeImg(froxSet, 4U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &csmImgRo),
                writeImg(froxSet, 5U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &prevFroxRo)
            };
            vkUpdateDescriptorSets(device_, static_cast<uint32_t>(froxW.size()), froxW.data(), 0U, nullptr);
        }

        VkDescriptorBufferInfo ssrUbo{computeParamsUbos_[f].buffer, 4U * kComputeSlotStride, sizeof(SsrUniformsGpu)};
        std::array<VkWriteDescriptorSet, 5> ssrW{
            writeBuf(ssrSets[f], 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &ssrUbo),
            writeImg(ssrSets[f], 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hdrRo),
            writeImg(ssrSets[f], 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hiZRo),
            writeImg(ssrSets[f], 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &gbuf1Ro),
            writeImg(ssrSets[f], 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ssrOut)
        };
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(ssrW.size()), ssrW.data(), 0U, nullptr);

        VkDescriptorBufferInfo sgsrUbo{computeParamsUbos_[f].buffer, 5U * kComputeSlotStride, sizeof(Sgsr2UniformsGpu)};
        std::array<VkWriteDescriptorSet, 6> scW{
            writeBuf(sgsrConvSets[f], 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &sgsrUbo),
            writeImg(sgsrConvSets[f], 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hdrRo),
            writeImg(sgsrConvSets[f], 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depthRo),
            writeImg(sgsrConvSets[f], 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &velRo),
            writeImg(sgsrConvSets[f], 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &mdaOut),
            writeImg(sgsrConvSets[f], 5U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ycocgOut)
        };
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(scW.size()), scW.data(), 0U, nullptr);

        VkDescriptorBufferInfo taauUbo{computeParamsUbos_[f].buffer, 6U * kComputeSlotStride, sizeof(TaauUniformsGpu)};
        for (uint32_t pp = 0U; pp < 2U; ++pp) {
            const bool pingPongB = (pp == 1U);
            const uint32_t slotIdx = computeDescriptorPingPongIndex(f, pingPongB, kFramesInFlight);
            VkDescriptorSet sgsrUpSet = (slotIdx == 0U) ? sgsr2UpscalePipe_.descSet : sgsr2UpscaleExtraDescSets_[slotIdx - 1U];
            VkDescriptorSet taauSet = (slotIdx == 0U) ? taauPipe_.descSet : taauExtraDescSets_[slotIdx - 1U];
            const VkDescriptorImageInfo& prevHistRo = pingPongB ? histARo : histBRo;
            const VkDescriptorImageInfo& currHistOut = pingPongB ? histBOut : histAOut;

            std::array<VkWriteDescriptorSet, 6> suW{
                writeBuf(sgsrUpSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &sgsrUbo),
                writeImg(sgsrUpSet, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &prevHistRo),
                writeImg(sgsrUpSet, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mdaRo),
                writeImg(sgsrUpSet, 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ycocgRo),
                writeImg(sgsrUpSet, 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &upOut),
                writeImg(sgsrUpSet, 5U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &currHistOut)
            };
            vkUpdateDescriptorSets(device_, static_cast<uint32_t>(suW.size()), suW.data(), 0U, nullptr);

            // TAAU fallback dual-outputs BOTH uOutHistory (binding 4) and uOutUpscaled (binding 5) for full parity (Q90:A)
            std::array<VkWriteDescriptorSet, 6> taW{
                writeBuf(taauSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &taauUbo),
                writeImg(taauSet, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hdrRo),
                writeImg(taauSet, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &prevHistRo),
                writeImg(taauSet, 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &velRo),
                writeImg(taauSet, 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &currHistOut),
                writeImg(taauSet, 5U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &upOut)
            };
            vkUpdateDescriptorSets(device_, static_cast<uint32_t>(taW.size()), taW.data(), 0U, nullptr);
        }
    }

    // 2. Multi-mip RG32F Reverse-Z Hi-Z Pyramid descriptor sets (mip 0 from depth_, mip m from mip m-1, Q91:A)
    {
        VkDescriptorImageInfo hiZOut0{VK_NULL_HANDLE, hiZMipViews_[0], VK_IMAGE_LAYOUT_GENERAL};
        std::array<VkWriteDescriptorSet, 2> hizW0{
            writeImg(hiZPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depthRo),
            writeImg(hiZPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &hiZOut0)
        };
        vkUpdateDescriptorSets(device_, 2U, hizW0.data(), 0U, nullptr);

        for (uint32_t m = 1U; m < hiZMipCount_; ++m) {
            VkDescriptorImageInfo prevMipRo{nearestClampSampler_, hiZMipViews_[m - 1U], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo currMipOut{VK_NULL_HANDLE, hiZMipViews_[m], VK_IMAGE_LAYOUT_GENERAL};
            std::array<VkWriteDescriptorSet, 2> hizWm{
                writeImg(hiZExtraMipDescSets_[m - 1U], 0U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &prevMipRo),
                writeImg(hiZExtraMipDescSets_[m - 1U], 1U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &currMipOut)
            };
            vkUpdateDescriptorSets(device_, 2U, hizWm.data(), 0U, nullptr);
        }
    }

    // 3. Temporal 3x3 Joint-Bilateral Reflection Denoiser 2x2 static sets: (SSR vs RT) x (pingPongB 0/1) (Q96:A, Q100:A)
    VkDescriptorImageInfo ssrRo{linearClampSampler_, ssrOutTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo rtRo{linearClampSampler_, rtReflectionTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo denoisedOut{VK_NULL_HANDLE, denoisedReflTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo reflHistARo{linearClampSampler_, reflHistoryA_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo reflHistBRo{linearClampSampler_, reflHistoryB_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo reflHistAOut{VK_NULL_HANDLE, reflHistoryA_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo reflHistBOut{VK_NULL_HANDLE, reflHistoryB_.view, VK_IMAGE_LAYOUT_GENERAL};
    for (uint32_t useRt = 0U; useRt < 2U; ++useRt) {
        const VkDescriptorImageInfo& rawIn = (useRt == 1U) ? rtRo : ssrRo;
        for (uint32_t pp = 0U; pp < 2U; ++pp) {
            const bool pingPongB = (pp == 1U);
            const uint32_t rSlotIdx = computeDescriptorPingPongIndex(useRt, pingPongB, 2U);
            VkDescriptorSet rSet = (rSlotIdx == 0U) ? reflDenoisePipe_.descSet : reflDenoiseExtraDescSets_[rSlotIdx - 1U];
            const VkDescriptorImageInfo& prevReflRo = pingPongB ? reflHistARo : reflHistBRo;
            const VkDescriptorImageInfo& currReflOut = pingPongB ? reflHistBOut : reflHistAOut;
            std::array<VkWriteDescriptorSet, 7> rdW{
                writeImg(rSet, 0U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &rawIn),
                writeImg(rSet, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hiZRo),
                writeImg(rSet, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &gbuf1Ro),
                writeImg(rSet, 3U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &denoisedOut),
                writeImg(rSet, 4U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &velRo),
                writeImg(rSet, 5U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &prevReflRo),
                writeImg(rSet, 6U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &currReflOut)
            };
            vkUpdateDescriptorSets(device_, static_cast<uint32_t>(rdW.size()), rdW.data(), 0U, nullptr);
        }
    }

    // 4. Wire optional live VK_KHR_ray_query per-frame descriptor sets to double-buffered lightBuffers_ (Q90:A)
    if (rayQueryCtx_.isReady()) {
        const std::array<VkBuffer, VulkanRayQueryContext::kFramesInFlight> rtLightBufs{
            lightBuffers_[0].buffer, lightBuffers_[1].buffer
        };
        rayQueryCtx_.updateDescriptorSet(device_, linearClampSampler_, nearestClampSampler_, skyLutSampler_,
                                         hiZTex_.view, gbuf1_.view, ssrOutTex_.view, rtReflectionTex_.view,
                                         skyLutTex_.view, rtLightBufs, sizeof(LightUniformBufferGpu));
    }

    // 5. Dual-Kawase Bloom & Closed-Loop Auto-Exposure (both consume unified upscaledColor_ across SGSR2 & TAAU, Q90:A)
    VkDescriptorImageInfo upRo{linearClampSampler_, upscaledColor_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo bm0Out{VK_NULL_HANDLE, bloomMip0_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo bm0Ro{linearClampSampler_, bloomMip0_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo bm1Out{VK_NULL_HANDLE, bloomMip1_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo bm1Ro{linearClampSampler_, bloomMip1_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo bmUpOut{VK_NULL_HANDLE, bloomUpTex_.view, VK_IMAGE_LAYOUT_GENERAL};

    std::array<VkWriteDescriptorSet, 6> blW{
        writeImg(bloomPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &upRo),
        writeImg(bloomPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bm0Out),
        writeImg(bloomDown1DescSet_, 0U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &bm0Ro),
        writeImg(bloomDown1DescSet_, 1U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bm1Out),
        writeImg(bloomUpDescSet_, 0U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &bm1Ro),
        writeImg(bloomUpDescSet_, 1U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bmUpOut)
    };
    vkUpdateDescriptorSets(device_, 6U, blW.data(), 0U, nullptr);

    VkDescriptorBufferInfo histBi{histogramBuffer_.buffer, 0U, histogramBuffer_.size};
    VkDescriptorBufferInfo expStateBi{exposureStateBuffer_.buffer, 0U, exposureStateBuffer_.size};
    std::array<VkWriteDescriptorSet, 4> aeW{
        writeImg(autoExposurePipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &upRo),
        writeBuf(autoExposurePipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &histBi),
        writeBuf(autoExposureReducePipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &histBi),
        writeBuf(autoExposureReducePipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &expStateBi)
    };
    vkUpdateDescriptorSets(device_, static_cast<uint32_t>(aeW.size()), aeW.data(), 0U, nullptr);
}

void VulkanTbdrRenderer::updateSubpassInputDescriptors() {
    const std::array<VkImageView, 4> views{gbuf0_.view, gbuf1_.view, gbuf2_.view, depth_.view};
    const VkImageLayout colorInLayout = dynamicRenderingLocalReadActive_
        ? VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR
        : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkImageLayout depthInLayout = dynamicRenderingLocalReadActive_
        ? VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR
        : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    const std::array<VkImageLayout, 4> layouts{
        colorInLayout, colorInLayout, colorInLayout, depthInLayout
    };
    std::array<VkDescriptorImageInfo, 4> imgInfos{};
    std::array<VkWriteDescriptorSet, 4> writes{};
    for (uint32_t i = 0; i < 4U; ++i) {
        imgInfos[i] = {VK_NULL_HANDLE, views[i], layouts[i]};
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, inputDescSet_, i, 0U, 1U, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &imgInfos[i], nullptr, nullptr};
    }
    vkUpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()), writes.data(), 0U, nullptr);

    // Bind unified physical Sky LUT (set 0, binding 5) to both in-flight frame descriptor sets (Q71:A)
    VkDescriptorImageInfo skyLutInfo{skyLutSampler_, skyLutTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    std::array<VkWriteDescriptorSet, kFramesInFlight> skyWrites{};
    for (uint32_t i = 0U; i < kFramesInFlight; ++i) {
        skyWrites[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 5U, 0U, 1U,
                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &skyLutInfo, nullptr, nullptr};
    }
    vkUpdateDescriptorSets(device_, static_cast<uint32_t>(skyWrites.size()), skyWrites.data(), 0U, nullptr);
}

void VulkanTbdrRenderer::updatePostDescriptorSet() {
    // Phase 9-10 (Q90:A, Q97:A, Q100:A): 2 static post descriptor sets (froxelFogA_ vs froxelFogB_),
    // both reading unified upscaledColor_ & denoisedReflTex_. Updated strictly on init/resize after vkDeviceWaitIdle.
    const std::array<VkImageView, 2> froxViews{froxelFogA_.view, froxelFogB_.view};
    VkDescriptorBufferInfo expStateBi{exposureStateBuffer_.buffer, 0U, exposureStateBuffer_.size};
    for (uint32_t idx = 0U; idx < 2U; ++idx) {
        std::array<VkDescriptorImageInfo, 7> infos{{
            {linearClampSampler_, upscaledColor_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {linearClampSampler_, bloomUpTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {nearestClampSampler_, depth_.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL},
            {linearClampSampler_, gtaoTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {linearClampSampler_, denoisedReflTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {linearClampSampler_, froxViews[idx], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {nearestClampSampler_, gbuf1_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
        }};
        std::array<VkWriteDescriptorSet, 8> writes{};
        for (uint32_t i = 0U; i < 7U; ++i) {
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, postDescSets_[idx], i, 0U, 1U,
                         VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[i], nullptr, nullptr};
        }
        writes[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, postDescSets_[idx], 7U, 0U, 1U,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &expStateBi, nullptr};
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()), writes.data(), 0U, nullptr);
    }
}

bool VulkanTbdrRenderer::createRenderPasses() {
    std::array<VkAttachmentDescription, 6> atts{};
    atts[0].format = hdrScene_.format;
    atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    const std::array<VkFormat, 3> gFmts{gbuf0_.format, gbuf1_.format, gbuf2_.format};
    for (uint32_t i = 0; i < 3U; ++i) {
        atts[1U + i].format = gFmts[i];
        atts[1U + i].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[1U + i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        atts[1U + i].storeOp = (i == 1U) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[1U + i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[1U + i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[1U + i].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[1U + i].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    atts[4].format = velocityTex_.format;
    atts[4].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[4].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[4].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[4].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[4].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[4].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[4].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    atts[5].format = depth_.format;
    atts[5].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[5].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[5].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[5].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[5].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[5].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[5].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

    std::array<VkAttachmentReference, 4> gbufColorRefs{{
        {1U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {2U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {3U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {4U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}
    }};
    VkAttachmentReference depthRef{5U, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    std::array<VkAttachmentReference, 4> inputRefs{{
        {1U, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {2U, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {3U, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {5U, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}
    }};
    VkAttachmentReference hdrOutRef{0U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};

    std::array<VkSubpassDescription, 2> subpasses{};
    subpasses[0].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpasses[0].colorAttachmentCount = static_cast<uint32_t>(gbufColorRefs.size());
    subpasses[0].pColorAttachments = gbufColorRefs.data();
    subpasses[0].pDepthStencilAttachment = &depthRef;

    subpasses[1].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpasses[1].inputAttachmentCount = static_cast<uint32_t>(inputRefs.size());
    subpasses[1].pInputAttachments = inputRefs.data();
    subpasses[1].colorAttachmentCount = 1U;
    subpasses[1].pColorAttachments = &hdrOutRef;

    std::array<VkSubpassDependency, 3> deps{};
    deps[0] = {VK_SUBPASS_EXTERNAL, 0U,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
               VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 0U};
    deps[1] = {0U, 1U,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT};
    deps[2] = {1U, VK_SUBPASS_EXTERNAL,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_ACCESS_SHADER_READ_BIT, 0U};

    VkRenderPassCreateInfo rpci{
        VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(atts.size()), atts.data(),
        static_cast<uint32_t>(subpasses.size()), subpasses.data(),
        static_cast<uint32_t>(deps.size()), deps.data()
    };
    if (vkCreateRenderPass(device_, &rpci, nullptr, &tbdrRenderPass_) != VK_SUCCESS) return false;

    VkAttachmentDescription swapAtt{};
    swapAtt.format = swapchainFormat_;
    swapAtt.samples = VK_SAMPLE_COUNT_1_BIT;
    swapAtt.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    swapAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    swapAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    swapAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    swapAtt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    swapAtt.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference swapRef{0U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription postSub{};
    postSub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    postSub.colorAttachmentCount = 1U;
    postSub.pColorAttachments = &swapRef;

    VkSubpassDependency postDep{
        VK_SUBPASS_EXTERNAL, 0U,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_SHADER_WRITE_BIT,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        0U
    };
    VkRenderPassCreateInfo postRpci{
        VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0U,
        1U, &swapAtt, 1U, &postSub, 1U, &postDep
    };
    return vkCreateRenderPass(device_, &postRpci, nullptr, &postRenderPass_) == VK_SUCCESS;
}

bool VulkanTbdrRenderer::createFramebuffers() {
    std::array<VkImageView, 6> tbdrViews{
        hdrScene_.view, gbuf0_.view, gbuf1_.view, gbuf2_.view, velocityTex_.view, depth_.view
    };
    VkFramebufferCreateInfo tbdrFbCi{
        VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0U, tbdrRenderPass_,
        static_cast<uint32_t>(tbdrViews.size()), tbdrViews.data(),
        swapchainExtent_.width, swapchainExtent_.height, 1U
    };
    if (vkCreateFramebuffer(device_, &tbdrFbCi, nullptr, &tbdrFramebuffer_) != VK_SUCCESS) return false;

    swapchainFramebuffers_.resize(swapchainImageViews_.size());
    for (size_t i = 0; i < swapchainImageViews_.size(); ++i) {
        VkFramebufferCreateInfo fbci{
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0U, postRenderPass_,
            1U, &swapchainImageViews_[i], swapchainExtent_.width, swapchainExtent_.height, 1U
        };
        if (vkCreateFramebuffer(device_, &fbci, nullptr, &swapchainFramebuffers_[i]) != VK_SUCCESS) return false;
    }
    return true;
}

bool VulkanTbdrRenderer::createGraphicsPipelines() {
    VkShaderModule gVert = VK_NULL_HANDLE, dVert = VK_NULL_HANDLE, sVert = VK_NULL_HANDLE, gFrag = VK_NULL_HANDLE;
    VkShaderModule hVert = VK_NULL_HANDLE, hFrag = VK_NULL_HANDLE;
    VkShaderModule lVert = VK_NULL_HANDLE, lFrag = VK_NULL_HANDLE;
    VkShaderModule pVert = VK_NULL_HANDLE, pFrag = VK_NULL_HANDLE;

    auto cleanup = [&]() {
        if (gVert) vkDestroyShaderModule(device_, gVert, nullptr);
        if (dVert) vkDestroyShaderModule(device_, dVert, nullptr);
        if (sVert) vkDestroyShaderModule(device_, sVert, nullptr);
        if (gFrag) vkDestroyShaderModule(device_, gFrag, nullptr);
        if (hVert) vkDestroyShaderModule(device_, hVert, nullptr);
        if (hFrag) vkDestroyShaderModule(device_, hFrag, nullptr);
        if (lVert) vkDestroyShaderModule(device_, lVert, nullptr);
        if (lFrag) vkDestroyShaderModule(device_, lFrag, nullptr);
        if (pVert) vkDestroyShaderModule(device_, pVert, nullptr);
        if (pFrag) vkDestroyShaderModule(device_, pFrag, nullptr);
    };

    if (!loadSpirvShaderModule("shaders/gbuffer_city.vert.spv", gVert) ||
        !loadSpirvShaderModule("shaders/dynamic_entity.vert.spv", dVert) ||
        !loadSpirvShaderModule("shaders/pedestrian_skinned.vert.spv", sVert) ||
        !loadSpirvShaderModule("shaders/gbuffer_city.frag.spv", gFrag) ||
        !loadSpirvShaderModule("shaders/hlod_impostor.vert.spv", hVert) ||
        !loadSpirvShaderModule("shaders/hlod_impostor.frag.spv", hFrag) ||
        !loadSpirvShaderModule("shaders/deferred_lighting.vert.spv", lVert) ||
        !loadSpirvShaderModule("shaders/deferred_lighting.frag.spv", lFrag) ||
        !loadSpirvShaderModule("shaders/post_agx_hdr.vert.spv", pVert) ||
        !loadSpirvShaderModule("shaders/post_agx_hdr.frag.spv", pFrag)) {
        cleanup();
        return false;
    }

    VkPipelineLayoutCreateInfo gPlci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 1U, &frameDescSetLayout_, 0U, nullptr};
    if (vkCreatePipelineLayout(device_, &gPlci, nullptr, &gbufferPipelineLayout_) != VK_SUCCESS) { cleanup(); return false; }

    std::array<VkDescriptorSetLayout, 2> lSetLayouts{frameDescSetLayout_, inputDescSetLayout_};
    VkPipelineLayoutCreateInfo lPlci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 2U, lSetLayouts.data(), 0U, nullptr};
    if (vkCreatePipelineLayout(device_, &lPlci, nullptr, &lightingPipelineLayout_) != VK_SUCCESS) { cleanup(); return false; }

    VkPushConstantRange postPcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0U, sizeof(PostPushGpu)};
    VkPipelineLayoutCreateInfo pPlci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 1U, &postDescSetLayout_, 1U, &postPcr};
    if (vkCreatePipelineLayout(device_, &pPlci, nullptr, &postPipelineLayout_) != VK_SUCCESS) { cleanup(); return false; }

    VkVertexInputBindingDescription vBind{0U, sizeof(world::CityVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    std::array<VkVertexInputAttributeDescription, 5> vAttrs{{
        {0U, 0U, VK_FORMAT_R32G32B32_SFLOAT, offsetof(world::CityVertex, pos)},
        {1U, 0U, VK_FORMAT_R32G32B32_SFLOAT, offsetof(world::CityVertex, normal)},
        {2U, 0U, VK_FORMAT_R32G32_SFLOAT, offsetof(world::CityVertex, uv)},
        {3U, 0U, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(world::CityVertex, baseColor)},
        {4U, 0U, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(world::CityVertex, materialParams)}
    }};
    VkPipelineVertexInputStateCreateInfo gVi{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0U,
        1U, &vBind, static_cast<uint32_t>(vAttrs.size()), vAttrs.data()
    };

    // Instanced Octahedral HLOD Skyline vertex + per-instance attributes (Q63:A)
    std::array<VkVertexInputBindingDescription, 2> hBinds{{
        {0U, 32U, VK_VERTEX_INPUT_RATE_VERTEX},
        {1U, static_cast<uint32_t>(sizeof(HlodInstanceGpu)), VK_VERTEX_INPUT_RATE_INSTANCE}
    }};
    std::array<VkVertexInputAttributeDescription, 6> hAttrs{{
        {0U, 0U, VK_FORMAT_R32G32B32_SFLOAT, 0U},
        {1U, 0U, VK_FORMAT_R32G32B32_SFLOAT, 12U},
        {2U, 0U, VK_FORMAT_R32G32_SFLOAT, 24U},
        {3U, 1U, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HlodInstanceGpu, centerAndHalfExtent)},
        {4U, 1U, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HlodInstanceGpu, tintAndHeight)},
        {5U, 1U, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HlodInstanceGpu, octantAndDistrict)}
    }};
    VkPipelineVertexInputStateCreateInfo hVi{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(hBinds.size()), hBinds.data(),
        static_cast<uint32_t>(hAttrs.size()), hAttrs.data()
    };

    VkPipelineInputAssemblyStateCreateInfo iaCi{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0U, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkPipelineViewportStateCreateInfo vpCi{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0U, 1U, nullptr, 1U, nullptr};
    std::array<VkDynamicState, 2> dynStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynCi{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0U, 2U, dynStates.data()};

    VkPipelineRasterizationStateCreateInfo gRast{};
    gRast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    gRast.polygonMode = VK_POLYGON_MODE_FILL;
    gRast.cullMode = VK_CULL_MODE_BACK_BIT;
    gRast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    gRast.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo msCi{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0U, VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 1.0f, nullptr, VK_FALSE, VK_FALSE};
    VkPipelineDepthStencilStateCreateInfo gDepth{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, nullptr, 0U,
        VK_TRUE, VK_TRUE, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_FALSE, VK_FALSE, {}, {}, 0.0f, 1.0f
    };

    // VK_KHR_dynamic_rendering_local_read pipeline descriptors (Q65:A)
    const std::array<VkFormat, 5> dynColorFmts{
        hdrScene_.format, gbuf0_.format, gbuf1_.format, gbuf2_.format, velocityTex_.format
    };
    const std::array<uint32_t, 5> gbufLocMap{VK_ATTACHMENT_UNUSED, 0U, 1U, 2U, 3U};
    const std::array<uint32_t, 5> lightLocMap{0U, VK_ATTACHMENT_UNUSED, VK_ATTACHMENT_UNUSED, VK_ATTACHMENT_UNUSED, VK_ATTACHMENT_UNUSED};
    const std::array<uint32_t, 5> lightInputMap{VK_ATTACHMENT_UNUSED, 0U, 1U, 2U, VK_ATTACHMENT_UNUSED};
    const uint32_t depthInputIdx = 3U;

    VkRenderingAttachmentLocationInfo gbufLocInfo{};
    gbufLocInfo.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR;
    gbufLocInfo.colorAttachmentCount = static_cast<uint32_t>(gbufLocMap.size());
    gbufLocInfo.pColorAttachmentLocations = gbufLocMap.data();

    VkPipelineRenderingCreateInfo gbufDynRenderCi{};
    gbufDynRenderCi.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    gbufDynRenderCi.pNext = &gbufLocInfo;
    gbufDynRenderCi.colorAttachmentCount = static_cast<uint32_t>(dynColorFmts.size());
    gbufDynRenderCi.pColorAttachmentFormats = dynColorFmts.data();
    gbufDynRenderCi.depthAttachmentFormat = depth_.format;

    VkRenderingInputAttachmentIndexInfo lightInputInfo{};
    lightInputInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR;
    lightInputInfo.colorAttachmentCount = static_cast<uint32_t>(lightInputMap.size());
    lightInputInfo.pColorAttachmentInputIndices = lightInputMap.data();
    lightInputInfo.pDepthInputAttachmentIndex = &depthInputIdx;

    VkRenderingAttachmentLocationInfo lightLocInfo{};
    lightLocInfo.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR;
    lightLocInfo.pNext = &lightInputInfo;
    lightLocInfo.colorAttachmentCount = static_cast<uint32_t>(lightLocMap.size());
    lightLocInfo.pColorAttachmentLocations = lightLocMap.data();

    VkPipelineRenderingCreateInfo lightDynRenderCi{};
    lightDynRenderCi.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    lightDynRenderCi.pNext = &lightLocInfo;
    lightDynRenderCi.colorAttachmentCount = static_cast<uint32_t>(dynColorFmts.size());
    lightDynRenderCi.pColorAttachmentFormats = dynColorFmts.data();
    lightDynRenderCi.depthAttachmentFormat = depth_.format;

    std::array<VkPipelineColorBlendAttachmentState, 5> gBlendAtts{};
    for (auto& a : gBlendAtts) a.colorWriteMask = 0x0FU;
    VkPipelineColorBlendStateCreateInfo gBlend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0U,
        VK_FALSE, VK_LOGIC_OP_COPY,
        dynamicRenderingLocalReadActive_ ? 5U : 4U,
        gBlendAtts.data(), {0, 0, 0, 0}
    };

    std::array<VkPipelineShaderStageCreateInfo, 2> gStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, gVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, gFrag, "main", nullptr}
    }};
    VkGraphicsPipelineCreateInfo gPci{};
    gPci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gPci.pNext = dynamicRenderingLocalReadActive_ ? &gbufDynRenderCi : nullptr;
    gPci.stageCount = 2U; gPci.pStages = gStages.data();
    gPci.pVertexInputState = &gVi; gPci.pInputAssemblyState = &iaCi;
    gPci.pViewportState = &vpCi; gPci.pRasterizationState = &gRast;
    gPci.pMultisampleState = &msCi; gPci.pDepthStencilState = &gDepth;
    gPci.pColorBlendState = &gBlend; gPci.pDynamicState = &dynCi;
    gPci.layout = gbufferPipelineLayout_;
    gPci.renderPass = dynamicRenderingLocalReadActive_ ? VK_NULL_HANDLE : tbdrRenderPass_;
    gPci.subpass = 0U;
    if (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &gPci, nullptr, &gbufferPipeline_) != VK_SUCCESS) { cleanup(); return false; }

    std::array<VkPipelineShaderStageCreateInfo, 2> dStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, dVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, gFrag, "main", nullptr}
    }};
    gPci.pStages = dStages.data();
    if (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &gPci, nullptr, &dynamicEntityPipeline_) != VK_SUCCESS) { cleanup(); return false; }

    // Live 16-Bone GPU-Skinned Pedestrian pipeline (Q73:A)
    std::array<VkPipelineShaderStageCreateInfo, 2> sStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, sVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, gFrag, "main", nullptr}
    }};
    gPci.pStages = sStages.data();
    if (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &gPci, nullptr, &pedestrianSkinnedPipeline_) != VK_SUCCESS) { cleanup(); return false; }

    std::array<VkPipelineShaderStageCreateInfo, 2> hStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, hVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, hFrag, "main", nullptr}
    }};
    gPci.pStages = hStages.data();
    gPci.pVertexInputState = &hVi;
    if (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &gPci, nullptr, &hlodSkylinePipeline_) != VK_SUCCESS) { cleanup(); return false; }

    VkPipelineVertexInputStateCreateInfo fsVi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0U, 0U, nullptr, 0U, nullptr};
    VkPipelineRasterizationStateCreateInfo fsRast{};
    fsRast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    fsRast.polygonMode = VK_POLYGON_MODE_FILL;
    fsRast.cullMode = VK_CULL_MODE_NONE;
    fsRast.lineWidth = 1.0f;
    VkPipelineDepthStencilStateCreateInfo fsDepth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, nullptr, 0U, VK_FALSE, VK_FALSE, VK_COMPARE_OP_ALWAYS, VK_FALSE, VK_FALSE, {}, {}, 0.0f, 1.0f};
    std::array<VkPipelineColorBlendAttachmentState, 5> lightBlendAtts{};
    for (auto& a : lightBlendAtts) a.colorWriteMask = 0x0FU;
    VkPipelineColorBlendStateCreateInfo lightBlend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0U,
        VK_FALSE, VK_LOGIC_OP_COPY,
        dynamicRenderingLocalReadActive_ ? 5U : 1U,
        lightBlendAtts.data(), {0, 0, 0, 0}
    };
    VkPipelineColorBlendAttachmentState postBlendAtt{};
    postBlendAtt.colorWriteMask = 0x0FU;
    VkPipelineColorBlendStateCreateInfo postBlend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0U,
        VK_FALSE, VK_LOGIC_OP_COPY, 1U, &postBlendAtt, {0, 0, 0, 0}
    };

    std::array<VkPipelineShaderStageCreateInfo, 2> lStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, lVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, lFrag, "main", nullptr}
    }};
    VkGraphicsPipelineCreateInfo lPci{};
    lPci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    lPci.pNext = dynamicRenderingLocalReadActive_ ? &lightDynRenderCi : nullptr;
    lPci.stageCount = 2U; lPci.pStages = lStages.data();
    lPci.pVertexInputState = &fsVi; lPci.pInputAssemblyState = &iaCi;
    lPci.pViewportState = &vpCi; lPci.pRasterizationState = &fsRast;
    lPci.pMultisampleState = &msCi; lPci.pDepthStencilState = &fsDepth;
    lPci.pColorBlendState = &lightBlend; lPci.pDynamicState = &dynCi;
    lPci.layout = lightingPipelineLayout_;
    lPci.renderPass = dynamicRenderingLocalReadActive_ ? VK_NULL_HANDLE : tbdrRenderPass_;
    lPci.subpass = dynamicRenderingLocalReadActive_ ? 0U : 1U;
    if (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &lPci, nullptr, &lightingPipeline_) != VK_SUCCESS) { cleanup(); return false; }

    std::array<VkPipelineShaderStageCreateInfo, 2> pStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, pVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, pFrag, "main", nullptr}
    }};
    VkGraphicsPipelineCreateInfo pPci = lPci;
    pPci.pNext = nullptr;
    pPci.pStages = pStages.data();
    pPci.pColorBlendState = &postBlend;
    pPci.layout = postPipelineLayout_;
    pPci.renderPass = postRenderPass_;
    pPci.subpass = 0U;
    const bool ok = (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &pPci, nullptr, &postPipeline_) == VK_SUCCESS);
    cleanup();
    return ok;
}

} // namespace ryokuen::graphics
