#include "vulkan_renderer.hpp"
#include "vk_internal_structs.hpp"

#include "../core/checked_reader.hpp"

#include <android/log.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace ryokuen::graphics {

namespace {

constexpr const char* kLogTag = "RyokuenVk";

#ifndef NDEBUG
#define RYK_LOGI(...) __android_log_print(ANDROID_LOG_INFO, kLogTag, __VA_ARGS__)
#else
#define RYK_LOGI(...) ((void)0)
#endif
#define RYK_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kLogTag, __VA_ARGS__)

constexpr uint32_t kSpirvMagic = 0x07230203U;
constexpr size_t kMaxShaderBytes = 4U * 1024U * 1024U;
constexpr size_t kMaxAssetBytes = 32U * 1024U * 1024U;
constexpr size_t kMaxPsoCacheBytes = 16U * 1024U * 1024U;
constexpr size_t kMaxManifestBytes = 128U * 1024U;

bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

#if !defined(NDEBUG) || defined(RYOKUEN_ENABLE_VK_VALIDATION)
bool hasLayer(const std::vector<VkLayerProperties>& layers, const char* name) {
    for (const auto& l : layers) {
        if (std::strcmp(l.layerName, name) == 0) {
            return true;
        }
    }
    return false;
}
#endif

uint32_t divUp(uint32_t value, uint32_t groupSize) noexcept {
    return (value + groupSize - 1U) / groupSize;
}

} // namespace

VulkanTbdrRenderer::~VulkanTbdrRenderer() {
    shutdown();
}

bool VulkanTbdrRenderer::loadIntegrityManifest() {
    AAsset* asset = AAssetManager_open(assetManager_, "integrity.sha256", AASSET_MODE_BUFFER);
    if (!asset) {
        RYK_LOGE("Startup integrity failure: missing unified integrity.sha256");
        return false;
    }
    const off64_t len = AAsset_getLength64(asset);
    if (len <= 0 || static_cast<size_t>(len) > kMaxManifestBytes) {
        AAsset_close(asset);
        RYK_LOGE("Startup integrity failure: invalid manifest size");
        return false;
    }
    std::string text(static_cast<size_t>(len), '\0');
    const int64_t readBytes = AAsset_read(asset, text.data(), static_cast<size_t>(len));
    AAsset_close(asset);
    if (readBytes != len || !integrityManifest_.parseManifestText(text)) {
        RYK_LOGE("Startup integrity failure: manifest parse error");
        return false;
    }
    return true;
}

bool VulkanTbdrRenderer::loadVerifiedAssetBytes(const char* assetPath,
                                                std::vector<std::byte>& outBytes) const {
    outBytes.clear();
    if (!security::CheckedBufferReader::isSafeRelativeAssetPath(assetPath)) {
        RYK_LOGE("Rejected unsafe relative asset path: %s", assetPath);
        return false;
    }
    AAsset* asset = AAssetManager_open(assetManager_, assetPath, AASSET_MODE_BUFFER);
    if (!asset) {
        RYK_LOGE("Failed to open asset: %s", assetPath);
        return false;
    }
    const off64_t len = AAsset_getLength64(asset);
    if (len <= 0 || static_cast<size_t>(len) > kMaxAssetBytes) {
        AAsset_close(asset);
        return false;
    }
    outBytes.resize(static_cast<size_t>(len));
    const int64_t readBytes = AAsset_read(asset, outBytes.data(), static_cast<size_t>(len));
    AAsset_close(asset);
    if (readBytes != len) {
        outBytes.clear();
        return false;
    }
    if (!integrityManifest_.verifyAsset(assetPath, outBytes)) {
        RYK_LOGE("SHA-256 integrity mismatch (fail-closed) for asset: %s", assetPath);
        outBytes.clear();
        return false;
    }
    return true;
}

bool VulkanTbdrRenderer::verifyAndAuditBundledAssets() {
    std::vector<std::byte> glbBytes;
    if (!loadVerifiedAssetBytes("models/ryokuen_beacon.glb", glbBytes)) {
        return false;
    }
    assets::LoadedGltfMesh glbMesh{};
    if (!assets::loadGltfFromMemoryStrict(glbBytes, glbMesh)) {
        RYK_LOGE("Bundled GLB strict validation failed: %s", glbMesh.diagnostic.c_str());
        return false;
    }

    std::vector<std::byte> ktx2Bytes;
    if (!loadVerifiedAssetBytes("textures/asphalt_wet_astc4x4.ktx2", ktx2Bytes)) {
        return false;
    }
    assets::Ktx2HeaderInfo ktxInfo{};
    if (!assets::parseKtx2Header(ktx2Bytes, ktxInfo) || !ktxInfo.isAstcLdr) {
        RYK_LOGE("Bundled KTX2 ASTC header validation failed");
        return false;
    }

    std::vector<std::byte> rtSpvBytes;
    if (!loadVerifiedAssetBytes("shaders/rt_reflections_rq.comp.spv", rtSpvBytes)) {
        return false;
    }

    bundledAssetsVerified_ = true;
    return true;
}

bool VulkanTbdrRenderer::initialize(ANativeWindow* window,
                                    AAssetManager* assetManager,
                                    const std::string& cacheDir,
                                    const world::CityMeshData& cityData,
                                    const world::DynamicRigAssets& dynamicRigs,
                                    core::MemoryBudgetManager& budget) {
    shutdown();
    if (!window || !assetManager) {
        return false;
    }
    window_ = window;
    assetManager_ = assetManager;
    cacheDir_ = cacheDir;
    deviceLost_ = false;
    bundledAssetsVerified_ = false;

    if (!loadIntegrityManifest()) return false;
    if (!verifyAndAuditBundledAssets()) return false;
    if (!createInstance()) return false;
    if (!selectPhysicalDevice()) return false;
    if (!createLogicalDevice()) return false;
    if (!createCommandAndSyncObjects()) return false;
    if (!createSamplers()) return false;
    if (!createStaticCityBuffers(cityData, dynamicRigs, budget)) return false;
    if (!geometryArena_.initialize(physicalDevice_, device_, budget, caps_.enableOptionalRayQueryReflections)) {
        RYK_LOGE("VulkanGeometryArena pre-allocation failed");
        return false;
    }
    if (!loadOrCreatePipelineCache()) return false;

    // Optional live VK_KHR_ray_query + 35m dynamic bubble + 9-slot async Arena BLAS initialization (Q55:A, Q74:A)
    if (caps_.enableOptionalRayQueryReflections) {
        std::vector<std::byte> rtSpvBytes;
        if (loadVerifiedAssetBytes("shaders/rt_reflections_rq.comp.spv", rtSpvBytes)) {
            if (!rayQueryCtx_.initialize(physicalDevice_, device_, graphicsQueue_, commandPool_, pipelineCache_,
                                         rtSpvBytes,
                                         vertexBuffer_.buffer, cityVertexCount_, sizeof(world::CityVertex),
                                         indexBuffer_.buffer, cityIndexCount_,
                                         vehicleVertexBuffer_.buffer, vehicleVertexCount_,
                                         vehicleIndexBuffer_.buffer, vehicleIndexCount_,
                                         geometryArena_.vertexBuffer(), geometryArena_.indexBuffer())) {
                caps_.enableOptionalRayQueryReflections = false;
            }
        } else {
            caps_.enableOptionalRayQueryReflections = false;
        }
    }

    if (!createCsmResources(budget)) return false;
    if (!createDescriptorSetLayoutsAndPool()) return false;
    if (!createSwapchainResources()) return false;

    initialized_ = true;
    RYK_LOGI("Phase 6 Vulkan RenderGraph ready (%zu passes, aliased=%llu KB / %llu KB, Arena=%llu KB, LocalRead=%d, IndCount=%d, QcomTile=%d, RT=%d [ArenaBLAS=%u], preRot=0x%x): %s",
             compiledGraph_.executionOrder.size(),
             static_cast<unsigned long long>(aliasedMemoryPool_.allocatedBytes() / 1024ULL),
             static_cast<unsigned long long>(physicalAliasPlan_.unaliasedBytes / 1024ULL),
             static_cast<unsigned long long>(geometryArena_.totalArenaBytes() / 1024ULL),
             dynamicRenderingLocalReadActive_ ? 1 : 0,
             drawIndirectCountActive_ ? 1 : 0,
             caps_.supportsQcomTileShading ? 1 : 0,
             rayQueryCtx_.isReady() ? 1 : 0,
             rayQueryCtx_.allocatedArenaBlasSlots(),
             static_cast<unsigned int>(surfacePreTransform_),
             caps_.summaryReason.c_str());
    return true;
}

void VulkanTbdrRenderer::shutdown() {
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        savePipelineCache();
        destroySwapchainResources();
        rayQueryCtx_.shutdown(device_);
        geometryArena_.shutdown(device_);
        destroyCsmResources();

        if (timestampQueryPool_ != VK_NULL_HANDLE) {
            vkDestroyQueryPool(device_, timestampQueryPool_, nullptr);
            timestampQueryPool_ = VK_NULL_HANDLE;
        }
        if (pipelineCache_ != VK_NULL_HANDLE) {
            vkDestroyPipelineCache(device_, pipelineCache_, nullptr);
            pipelineCache_ = VK_NULL_HANDLE;
        }
        if (computeDescPool_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(device_, computeDescPool_, nullptr);
            computeDescPool_ = VK_NULL_HANDLE;
        }
        if (descriptorPool_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(device_, descriptorPool_, nullptr);
            descriptorPool_ = VK_NULL_HANDLE;
        }
        if (postDescSetLayout_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device_, postDescSetLayout_, nullptr);
            postDescSetLayout_ = VK_NULL_HANDLE;
        }
        if (inputDescSetLayout_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device_, inputDescSetLayout_, nullptr);
            inputDescSetLayout_ = VK_NULL_HANDLE;
        }
        if (frameDescSetLayout_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device_, frameDescSetLayout_, nullptr);
            frameDescSetLayout_ = VK_NULL_HANDLE;
        }
        if (skyLutSampler_ != VK_NULL_HANDLE) {
            vkDestroySampler(device_, skyLutSampler_, nullptr);
            skyLutSampler_ = VK_NULL_HANDLE;
        }
        if (linearClampSampler_ != VK_NULL_HANDLE) {
            vkDestroySampler(device_, linearClampSampler_, nullptr);
            linearClampSampler_ = VK_NULL_HANDLE;
        }
        if (nearestClampSampler_ != VK_NULL_HANDLE) {
            vkDestroySampler(device_, nearestClampSampler_, nullptr);
            nearestClampSampler_ = VK_NULL_HANDLE;
        }

        for (uint32_t i = 0; i < kFramesInFlight; ++i) {
            destroyBufferResource(pedBoneBuffers_[i]);
            destroyBufferResource(dynamicInstanceBuffers_[i]);
            destroyBufferResource(csmUniformBuffers_[i]);
            destroyBufferResource(frameUniformBuffers_[i]);
            if (imageAvailableSems_[i] != VK_NULL_HANDLE) {
                vkDestroySemaphore(device_, imageAvailableSems_[i], nullptr);
                imageAvailableSems_[i] = VK_NULL_HANDLE;
            }
            if (renderFinishedSems_[i] != VK_NULL_HANDLE) {
                vkDestroySemaphore(device_, renderFinishedSems_[i], nullptr);
                renderFinishedSems_[i] = VK_NULL_HANDLE;
            }
            if (inFlightFences_[i] != VK_NULL_HANDLE) {
                vkDestroyFence(device_, inFlightFences_[i], nullptr);
                inFlightFences_[i] = VK_NULL_HANDLE;
            }
        }

        destroyBufferResource(computeParamsUbo_);
        destroyBufferResource(histogramBuffer_);
        destroyBufferResource(cullCountBuffer_);
        destroyBufferResource(cullIndirectBuffer_);
        destroyBufferResource(cullClusterBuffer_);
        destroyBufferResource(lightBuffer_);
        destroyBufferResource(pedIndexBuffer_);
        destroyBufferResource(pedSkinnedOutBuffer_);
        destroyBufferResource(pedBaseVertexBuffer_);
        destroyBufferResource(pedSrcSkinnedBuffer_);
        destroyBufferResource(vehicleIndexBuffer_);
        destroyBufferResource(vehicleVertexBuffer_);
        destroyBufferResource(indexBuffer_);
        destroyBufferResource(vertexBuffer_);

        if (commandPool_ != VK_NULL_HANDLE) {
            vkDestroyCommandPool(device_, commandPool_, nullptr);
            commandPool_ = VK_NULL_HANDLE;
        }
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }

    if (surface_ != VK_NULL_HANDLE && instance_ != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    if (instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }
    initialized_ = false;
    validationLayerActive_ = false;
}

bool VulkanTbdrRenderer::createInstance() {
    uint32_t instExtCount = 0U;
    vkEnumerateInstanceExtensionProperties(nullptr, &instExtCount, nullptr);
    std::vector<VkExtensionProperties> availableExts(instExtCount);
    vkEnumerateInstanceExtensionProperties(nullptr, &instExtCount, availableExts.data());

    std::vector<const char*> enabledExts{
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };
    if (hasExtension(availableExts, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) {
        enabledExts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    }

    std::vector<const char*> enabledLayers;
    validationLayerActive_ = false;
#if !defined(NDEBUG) || defined(RYOKUEN_ENABLE_VK_VALIDATION) || defined(RYOKUEN_ENABLE_APA_MARKERS)
    if (hasExtension(availableExts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        enabledExts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }
#endif
#if !defined(NDEBUG) || defined(RYOKUEN_ENABLE_VK_VALIDATION)
    uint32_t layerCount = 0U;
    vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
    if (layerCount > 0U) {
        std::vector<VkLayerProperties> layers(layerCount);
        vkEnumerateInstanceLayerProperties(&layerCount, layers.data());
        if (hasLayer(layers, "VK_LAYER_KHRONOS_validation")) {
            enabledLayers.push_back("VK_LAYER_KHRONOS_validation");
            validationLayerActive_ = true;
        }
    }
#endif

    uint32_t apiVersion = VK_API_VERSION_1_1;
    if (vkEnumerateInstanceVersion(&apiVersion) == VK_SUCCESS) {
        apiVersion = std::min(apiVersion, VK_API_VERSION_1_3);
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "RyokuenHorizon";
    appInfo.applicationVersion = VK_MAKE_VERSION(0, 4, 0);
    appInfo.pEngineName = "RyokuenTBDR";
    appInfo.engineVersion = VK_MAKE_VERSION(0, 4, 0);
    appInfo.apiVersion = apiVersion;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;
    ci.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
    ci.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
    ci.enabledExtensionCount = static_cast<uint32_t>(enabledExts.size());
    ci.ppEnabledExtensionNames = enabledExts.data();

    if (vkCreateInstance(&ci, nullptr, &instance_) != VK_SUCCESS) {
        RYK_LOGE("vkCreateInstance failed");
        return false;
    }

    debugMarkers_.load(instance_);

    VkAndroidSurfaceCreateInfoKHR surfaceCi{};
    surfaceCi.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    surfaceCi.window = window_;
    if (vkCreateAndroidSurfaceKHR(instance_, &surfaceCi, nullptr, &surface_) != VK_SUCCESS) {
        RYK_LOGE("vkCreateAndroidSurfaceKHR failed");
        return false;
    }
    return true;
}

bool VulkanTbdrRenderer::selectPhysicalDevice() {
    uint32_t gpuCount = 0U;
    vkEnumeratePhysicalDevices(instance_, &gpuCount, nullptr);
    if (gpuCount == 0U) return false;
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vkEnumeratePhysicalDevices(instance_, &gpuCount, gpus.data());

    for (VkPhysicalDevice gpu : gpus) {
        uint32_t qfCount = 0U;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qfCount, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qfCount);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qfCount, qfs.data());
        for (uint32_t i = 0; i < qfCount; ++i) {
            VkBool32 presentSupport = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(gpu, i, surface_, &presentSupport);
            const VkQueueFlags reqFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if (((qfs[i].queueFlags & reqFlags) == reqFlags) && presentSupport == VK_TRUE) {
                physicalDevice_ = gpu;
                graphicsQueueFamily_ = i;
                break;
            }
        }
        if (physicalDevice_ != VK_NULL_HANDLE) break;
    }
    if (physicalDevice_ == VK_NULL_HANDLE) return false;

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physicalDevice_, &props);
    VkPhysicalDeviceFeatures feats{};
    vkGetPhysicalDeviceFeatures(physicalDevice_, &feats);
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &memProps);

    uint32_t extCount = 0U;
    vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> devExts(extCount);
    vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extCount, devExts.data());

    uint32_t fmtCount = 0U;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &fmtCount, nullptr);
    std::vector<VkSurfaceFormatKHR> surfFmts(fmtCount);
    if (fmtCount > 0U) {
        vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &fmtCount, surfFmts.data());
    }

    VulkanProbeInput probe{};
    probe.apiVersion = props.apiVersion;
    probe.vendorId = props.vendorID;
    probe.deviceName = props.deviceName;
    probe.hasAstcLdr = (feats.textureCompressionASTC_LDR == VK_TRUE);
    probe.hasTimestampQueries = (props.limits.timestampComputeAndGraphics == VK_TRUE && props.limits.timestampPeriod > 0.0f);
    timestampPeriodNs_ = props.limits.timestampPeriod;

    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) != 0U) {
            probe.hasLazilyAllocatedMemory = true;
            break;
        }
    }
    VkPhysicalDeviceVulkan12Features v12Query{};
    v12Query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceFeatures2 feats2{};
    feats2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    feats2.pNext = (props.apiVersion >= VK_API_VERSION_1_2) ? &v12Query : nullptr;
    vkGetPhysicalDeviceFeatures2(physicalDevice_, &feats2);

    probe.hasDynamicRendering = (props.apiVersion >= VK_API_VERSION_1_3) ||
                                hasExtension(devExts, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    probe.hasDynamicRenderingLocalRead = hasExtension(devExts, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);
    probe.hasQcomTileShading = hasExtension(devExts, VK_QCOM_TILE_SHADING_EXTENSION_NAME);
    probe.hasVulkanMemoryModel = (v12Query.vulkanMemoryModel == VK_TRUE) ||
                                 hasExtension(devExts, VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME);
    probe.hasShaderFloatControls = (props.apiVersion >= VK_API_VERSION_1_2) ||
                                   hasExtension(devExts, VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME);
    probe.hasHostQueryReset = (v12Query.hostQueryReset == VK_TRUE) ||
                              hasExtension(devExts, VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME);
    probe.hasRayQuery = hasExtension(devExts, VK_KHR_RAY_QUERY_EXTENSION_NAME);
    probe.hasAccelerationStructure =
        hasExtension(devExts, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
        hasExtension(devExts, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    probe.hasBufferDeviceAddress = (v12Query.bufferDeviceAddress == VK_TRUE) ||
                                   hasExtension(devExts, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    probe.hasMeshShader = hasExtension(devExts, "VK_EXT_mesh_shader");
    probe.hasDrawIndirectCount = (v12Query.drawIndirectCount == VK_TRUE) ||
                                 hasExtension(devExts, VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME);

    for (const auto& sf : surfFmts) {
        if (sf.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
            sf.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
            probe.hasHdr10PqSurface = true;
            break;
        }
    }

    caps_ = evaluateVulkanCapabilities(probe);
    return caps_.meetsMinimumBaseline;
}

bool VulkanTbdrRenderer::createLogicalDevice() {
    dynamicRenderingLocalReadActive_ = false;
    drawIndirectCountActive_ = false;
    pfnCmdBeginRendering_ = nullptr;
    pfnCmdEndRendering_ = nullptr;
    pfnCmdSetAttachmentLocations_ = nullptr;
    pfnCmdSetInputAttachmentIndices_ = nullptr;
    pfnCmdDrawIndexedIndirectCount_ = nullptr;

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = graphicsQueueFamily_;
    qci.queueCount = 1U;
    qci.pQueuePriorities = &priority;

    std::vector<const char*> deviceExts{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    const void* nextChain = nullptr;

    // Unified Vulkan 1.2 feature struct avoids VUID-VkDeviceCreateInfo-pNext-02830 conflicts
    VkPhysicalDeviceVulkan12Features v12Feat{};
    v12Feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    bool needV12Chain = false;
    if (caps_.enableOptionalRayQueryReflections) {
        v12Feat.bufferDeviceAddress = VK_TRUE;
        needV12Chain = true;
    }
    if (caps_.enableGpuDrivenIndirectDraw) {
        v12Feat.drawIndirectCount = VK_TRUE;
        needV12Chain = true;
    }
    if (caps_.enableHostQueryReset) {
        v12Feat.hostQueryReset = VK_TRUE;
        needV12Chain = true;
    }
    if (needV12Chain) {
        v12Feat.pNext = const_cast<void*>(nextChain);
        nextChain = &v12Feat;
    }

    VkPhysicalDeviceDynamicRenderingFeatures dynRenderFeat{};
    dynRenderFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
    dynRenderFeat.dynamicRendering = VK_TRUE;

    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR localReadFeat{};
    localReadFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR;
    localReadFeat.dynamicRenderingLocalRead = VK_TRUE;

    if (caps_.deferredPath == DeferredPathMode::DynamicRenderingLocalRead) {
        deviceExts.push_back(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);
        dynRenderFeat.pNext = const_cast<void*>(nextChain);
        localReadFeat.pNext = &dynRenderFeat;
        nextChain = &localReadFeat;
    }

    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeat{};
    asFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    asFeat.accelerationStructure = VK_TRUE;

    VkPhysicalDeviceRayQueryFeaturesKHR rqFeat{};
    rqFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
    rqFeat.rayQuery = VK_TRUE;

    if (caps_.enableOptionalRayQueryReflections) {
        deviceExts.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        deviceExts.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        deviceExts.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
        asFeat.pNext = const_cast<void*>(nextChain);
        rqFeat.pNext = &asFeat;
        nextChain = &rqFeat;
    }

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = nextChain;
    dci.queueCreateInfoCount = 1U;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(deviceExts.size());
    dci.ppEnabledExtensionNames = deviceExts.data();

    if (vkCreateDevice(physicalDevice_, &dci, nullptr, &device_) != VK_SUCCESS) {
        // Graceful fallback to strict Vulkan 1.3 baseline if any optional extension activation fails
        caps_.enableOptionalRayQueryReflections = false;
        caps_.enableGpuDrivenIndirectDraw = false;
        caps_.deferredPath = DeferredPathMode::TileSubpassFallback;
        deviceExts.resize(1U);
        dci.pNext = nullptr;
        dci.enabledExtensionCount = 1U;
        dci.ppEnabledExtensionNames = deviceExts.data();
        if (vkCreateDevice(physicalDevice_, &dci, nullptr, &device_) != VK_SUCCESS) {
            return false;
        }
    }

    if (caps_.deferredPath == DeferredPathMode::DynamicRenderingLocalRead) {
        pfnCmdBeginRendering_ = reinterpret_cast<PFN_vkCmdBeginRendering>(
            vkGetDeviceProcAddr(device_, "vkCmdBeginRendering"));
        pfnCmdEndRendering_ = reinterpret_cast<PFN_vkCmdEndRendering>(
            vkGetDeviceProcAddr(device_, "vkCmdEndRendering"));
        pfnCmdSetAttachmentLocations_ = reinterpret_cast<PFN_vkCmdSetRenderingAttachmentLocationsKHR>(
            vkGetDeviceProcAddr(device_, "vkCmdSetRenderingAttachmentLocationsKHR"));
        pfnCmdSetInputAttachmentIndices_ = reinterpret_cast<PFN_vkCmdSetRenderingInputAttachmentIndicesKHR>(
            vkGetDeviceProcAddr(device_, "vkCmdSetRenderingInputAttachmentIndicesKHR"));
        if (pfnCmdBeginRendering_ != nullptr && pfnCmdEndRendering_ != nullptr &&
            pfnCmdSetAttachmentLocations_ != nullptr && pfnCmdSetInputAttachmentIndices_ != nullptr) {
            dynamicRenderingLocalReadActive_ = true;
        } else {
            caps_.deferredPath = DeferredPathMode::TileSubpassFallback;
            dynamicRenderingLocalReadActive_ = false;
        }
    }

    if (caps_.enableGpuDrivenIndirectDraw) {
        pfnCmdDrawIndexedIndirectCount_ = reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCount>(
            vkGetDeviceProcAddr(device_, "vkCmdDrawIndexedIndirectCount"));
        if (pfnCmdDrawIndexedIndirectCount_ == nullptr) {
            pfnCmdDrawIndexedIndirectCount_ = reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCount>(
                vkGetDeviceProcAddr(device_, "vkCmdDrawIndexedIndirectCountKHR"));
        }
        drawIndirectCountActive_ = (pfnCmdDrawIndexedIndirectCount_ != nullptr);
    }

    vkGetDeviceQueue(device_, graphicsQueueFamily_, 0U, &graphicsQueue_);
    return true;
}

bool VulkanTbdrRenderer::createCommandAndSyncObjects() {
    VkCommandPoolCreateInfo poolCi{};
    poolCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolCi.queueFamilyIndex = graphicsQueueFamily_;
    if (vkCreateCommandPool(device_, &poolCi, nullptr, &commandPool_) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = commandPool_;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = kFramesInFlight;
    if (vkAllocateCommandBuffers(device_, &allocInfo, commandBuffers_.data()) != VK_SUCCESS) return false;

    VkSemaphoreCreateInfo semCi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0U};
    VkFenceCreateInfo fenceCi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};

    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        if (vkCreateSemaphore(device_, &semCi, nullptr, &imageAvailableSems_[i]) != VK_SUCCESS ||
            vkCreateSemaphore(device_, &semCi, nullptr, &renderFinishedSems_[i]) != VK_SUCCESS ||
            vkCreateFence(device_, &fenceCi, nullptr, &inFlightFences_[i]) != VK_SUCCESS) {
            return false;
        }
    }

    if (caps_.enableGpuTimestamps) {
        VkQueryPoolCreateInfo qpci{};
        qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpci.queryCount = kFramesInFlight * kTimestampSlotsPerFrame;
        if (vkCreateQueryPool(device_, &qpci, nullptr, &timestampQueryPool_) != VK_SUCCESS) {
            timestampQueryPool_ = VK_NULL_HANDLE;
            caps_.enableGpuTimestamps = false;
        }
    }
    return true;
}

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
    return vkCreateSampler(device_, &nearSci, nullptr, &nearestClampSampler_) == VK_SUCCESS;
}

uint32_t VulkanTbdrRenderer::findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) const {
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((typeFilter & (1U << i)) != 0U &&
            (memProps.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool VulkanTbdrRenderer::createBufferResource(VkDeviceSize size, VkBufferUsageFlags usage,
                                              VkMemoryPropertyFlags properties, bool keepMapped,
                                              GpuBufferResource& out) {
    out = GpuBufferResource{};
    out.size = size;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bci, nullptr, &out.buffer) != VK_SUCCESS) return false;

    VkMemoryRequirements memReq{};
    vkGetBufferMemoryRequirements(device_, out.buffer, &memReq);
    const uint32_t memIdx = findMemoryType(memReq.memoryTypeBits, properties);
    if (memIdx == UINT32_MAX) {
        destroyBufferResource(out);
        return false;
    }

    VkMemoryAllocateFlagsInfo flagsInfo{
        VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0U
    };
    VkMemoryAllocateInfo mai{
        VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        ((usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0U) ? &flagsInfo : nullptr,
        memReq.size, memIdx
    };
    if (vkAllocateMemory(device_, &mai, nullptr, &out.memory) != VK_SUCCESS ||
        vkBindBufferMemory(device_, out.buffer, out.memory, 0U) != VK_SUCCESS) {
        destroyBufferResource(out);
        return false;
    }
    if (keepMapped) {
        if (vkMapMemory(device_, out.memory, 0U, size, 0U, &out.mapped) != VK_SUCCESS) {
            destroyBufferResource(out);
            return false;
        }
    }
    return true;
}

void VulkanTbdrRenderer::destroyBufferResource(GpuBufferResource& buf) {
    if (buf.mapped != nullptr && buf.memory != VK_NULL_HANDLE) {
        vkUnmapMemory(device_, buf.memory);
        buf.mapped = nullptr;
    }
    if (buf.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device_, buf.buffer, nullptr);
        buf.buffer = VK_NULL_HANDLE;
    }
    if (buf.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device_, buf.memory, nullptr);
        buf.memory = VK_NULL_HANDLE;
    }
    buf.size = 0U;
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
    const VkDeviceSize lbSize = sizeof(LightUniformBufferGpu);

    if (!budget.tryAllocate(core::MemoryCategory::Geometry,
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

    if (!createBufferResource(lbSize, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, true, lightBuffer_)) return false;
    heroCityLights_ = cityData.lights;
    LightUniformBufferGpu lightBlock{};
    cityLightCount_ = static_cast<uint32_t>(std::min<size_t>(cityData.lights.size(), 32U));
    activeDynamicLightCount_ = cityLightCount_;
    for (uint32_t i = 0; i < cityLightCount_; ++i) {
        lightBlock.lights[i] = cityData.lights[i];
    }
    std::memcpy(lightBuffer_.mapped, &lightBlock, sizeof(lightBlock));

    if (!createBufferResource(sizeof(ClusterBoundsGpu) * 64U, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostFlags, true, cullClusterBuffer_)) return false;
    std::memset(cullClusterBuffer_.mapped, 0, sizeof(ClusterBoundsGpu) * 64U);

    if (!createBufferResource(sizeof(VkDrawIndexedIndirectCommand) * 64U,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                              hostFlags, true, cullIndirectBuffer_)) return false;
    if (!createBufferResource(64U,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                              hostFlags, true, cullCountBuffer_)) return false;
    if (!createBufferResource(256U * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, hostFlags, true, histogramBuffer_)) return false;
    std::memset(histogramBuffer_.mapped, 0, 256U * sizeof(uint32_t));

    if (!createBufferResource(kComputeSlotStride * 8U, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, true, computeParamsUbo_)) return false;

    const VkDeviceSize maxInstBytes = static_cast<VkDeviceSize>(world::kMaxDynamicVehicles + world::kMaxDynamicPedestrians) *
                                      sizeof(world::DynamicInstanceGpu);
    const VkDeviceSize maxBoneBytes = static_cast<VkDeviceSize>(world::kMaxDynamicPedestrians) *
                                      world::kBonesPerPedestrian * 64U;

    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        if (!createBufferResource(sizeof(FrameUniformBufferGpu), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, true, frameUniformBuffers_[i])) return false;
        if (!createBufferResource(sizeof(CsmUniformBufferGpu), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, true, csmUniformBuffers_[i])) return false;
        if (!createBufferResource(maxInstBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostFlags, true, dynamicInstanceBuffers_[i])) return false;
        if (!createBufferResource(maxBoneBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostFlags, true, pedBoneBuffers_[i])) return false;
    }
    return true;
}

bool VulkanTbdrRenderer::createCsmResources(core::MemoryBudgetManager& budget) {
    const uint64_t approxCsmBytes = static_cast<uint64_t>(kCsmResolution) * kCsmResolution * kCsmCascadeCount * 4ULL;
    if (!budget.tryAllocate(core::MemoryCategory::RenderTargets, approxCsmBytes)) return false;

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
    deps[0] = {VK_SUBPASS_EXTERNAL, 0U, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_DEPENDENCY_BY_REGION_BIT};
    deps[1] = {0U, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_ACCESS_SHADER_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT};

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

void VulkanTbdrRenderer::destroyCsmResources() {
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
    std::array<VkDescriptorSetLayoutBinding, 7> frameBindings{};
    frameBindings[0] = {0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[1] = {1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[2] = {2U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[3] = {3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[4] = {4U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    frameBindings[5] = {5U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[6] = {6U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo frameLci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(frameBindings.size()), frameBindings.data()
    };
    if (vkCreateDescriptorSetLayout(device_, &frameLci, nullptr, &frameDescSetLayout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayoutBinding, 4> inputBindings{};
    for (uint32_t i = 0; i < 4U; ++i) inputBindings[i] = {i, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo inputLci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U, 4U, inputBindings.data()};
    if (vkCreateDescriptorSetLayout(device_, &inputLci, nullptr, &inputDescSetLayout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayoutBinding, 6> postBindings{};
    for (uint32_t i = 0; i < 6U; ++i) postBindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo postLci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U, 6U, postBindings.data()};
    if (vkCreateDescriptorSetLayout(device_, &postLci, nullptr, &postDescSetLayout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorPoolSize, 4> poolSizes{{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kFramesInFlight * 4U},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kFramesInFlight * 2U + 8U},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 4U},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kFramesInFlight * 3U}
    }};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0U, kFramesInFlight + 4U, 4U, poolSizes.data()};
    if (vkCreateDescriptorPool(device_, &dpci, nullptr, &descriptorPool_) != VK_SUCCESS) return false;

    std::array<VkDescriptorPoolSize, 4> compPoolSizes{{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 24U},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 48U},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 32U},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32U}
    }};
    VkDescriptorPoolCreateInfo cdpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 32U, 4U, compPoolSizes.data()};
    if (vkCreateDescriptorPool(device_, &cdpci, nullptr, &computeDescPool_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayout, kFramesInFlight> frameLayouts{frameDescSetLayout_, frameDescSetLayout_};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, kFramesInFlight, frameLayouts.data()};
    if (vkAllocateDescriptorSets(device_, &dsai, frameDescSets_.data()) != VK_SUCCESS) return false;

    VkDescriptorSetAllocateInfo inputAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, 1U, &inputDescSetLayout_};
    if (vkAllocateDescriptorSets(device_, &inputAi, &inputDescSet_) != VK_SUCCESS) return false;

    VkDescriptorSetAllocateInfo postAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, 1U, &postDescSetLayout_};
    if (vkAllocateDescriptorSets(device_, &postAi, &postDescSet_) != VK_SUCCESS) return false;

    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        VkDescriptorBufferInfo frameBi{frameUniformBuffers_[i].buffer, 0U, sizeof(FrameUniformBufferGpu)};
        VkDescriptorBufferInfo lightBi{lightBuffer_.buffer, 0U, sizeof(LightUniformBufferGpu)};
        VkDescriptorBufferInfo csmBi{csmUniformBuffers_[i].buffer, 0U, sizeof(CsmUniformBufferGpu)};
        VkDescriptorImageInfo csmImg{csmSampler_, csmArrayView_, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo dynBi{dynamicInstanceBuffers_[i].buffer, 0U, dynamicInstanceBuffers_[i].size};
        VkDescriptorBufferInfo skinOutBi{pedSkinnedOutBuffer_.buffer, 0U, pedSkinnedOutBuffer_.size};

        std::array<VkWriteDescriptorSet, 6> writes{{
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 0U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &frameBi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 1U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &lightBi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 2U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &csmBi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 3U, 0U, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &csmImg, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 4U, 0U, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dynBi, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 6U, 0U, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &skinOutBi, nullptr}
        }};
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()), writes.data(), 0U, nullptr);
    }
    return true;
}

bool VulkanTbdrRenderer::loadOrCreatePipelineCache() {
    std::vector<char> initialData;
    if (!cacheDir_.empty()) {
        const std::string path = cacheDir_ + "/ryokuen_pso_v6.cache";
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (ifs.is_open()) {
            const auto sz = ifs.tellg();
            if (sz > 0 && static_cast<size_t>(sz) <= kMaxPsoCacheBytes) {
                initialData.resize(static_cast<size_t>(sz));
                ifs.seekg(0, std::ios::beg);
                ifs.read(initialData.data(), sz);
            }
        }
    }
    VkPipelineCacheCreateInfo pcci{};
    pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    pcci.initialDataSize = initialData.size();
    pcci.pInitialData = initialData.empty() ? nullptr : initialData.data();
    return vkCreatePipelineCache(device_, &pcci, nullptr, &pipelineCache_) == VK_SUCCESS;
}

void VulkanTbdrRenderer::savePipelineCache() const {
    if (device_ == VK_NULL_HANDLE || pipelineCache_ == VK_NULL_HANDLE || cacheDir_.empty()) return;
    size_t dataSize = 0U;
    if (vkGetPipelineCacheData(device_, pipelineCache_, &dataSize, nullptr) != VK_SUCCESS ||
        dataSize == 0U || dataSize > kMaxPsoCacheBytes) return;
    std::vector<char> bytes(dataSize);
    if (vkGetPipelineCacheData(device_, pipelineCache_, &dataSize, bytes.data()) != VK_SUCCESS) return;
    const std::string tmpPath = cacheDir_ + "/ryokuen_pso_v6.cache.tmp";
    const std::string finalPath = cacheDir_ + "/ryokuen_pso_v6.cache";
    std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
    if (ofs.is_open()) {
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        ofs.flush();
        ofs.close();
        std::rename(tmpPath.c_str(), finalPath.c_str());
    }
}

bool VulkanTbdrRenderer::loadSpirvShaderModule(const char* assetPath, VkShaderModule& outModule) const {
    std::vector<std::byte> bytes;
    if (!loadVerifiedAssetBytes(assetPath, bytes)) return false;
    if (bytes.size() <= 16U || bytes.size() > kMaxShaderBytes || (bytes.size() % 4U) != 0U) return false;
    std::vector<uint32_t> code(bytes.size() / 4U);
    std::memcpy(code.data(), bytes.data(), bytes.size());
    if (code[0] != kSpirvMagic) return false;
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0U, bytes.size(), code.data()};
    return vkCreateShaderModule(device_, &smci, nullptr, &outModule) == VK_SUCCESS;
}

bool VulkanTbdrRenderer::createSwapchainResources() {
    VkSurfaceCapabilitiesKHR surfCaps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice_, surface_, &surfCaps) != VK_SUCCESS) return false;
    if (surfCaps.currentExtent.width == 0U || surfCaps.currentExtent.height == 0U) return false;
    swapchainExtent_ = surfCaps.currentExtent;
    surfacePreTransform_ = surfCaps.currentTransform;

    uint32_t fmtCount = 0U;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &fmtCount, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fmtCount);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &fmtCount, formats.data());

    VkSurfaceFormatKHR chosen = formats[0];
    bool chosenHdr10 = false;
    if (caps_.enableHdr10PqOutput) {
        for (const auto& f : formats) {
            if (f.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
                f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
                chosen = f;
                chosenHdr10 = true;
                break;
            }
        }
    }
    if (!chosenHdr10) {
        caps_.enableHdr10PqOutput = false;
        for (const auto& f : formats) {
            if ((f.format == VK_FORMAT_R8G8B8A8_SRGB || f.format == VK_FORMAT_B8G8R8A8_SRGB) &&
                f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                chosen = f;
                break;
            }
        }
    }
    swapchainFormat_ = chosen.format;
    swapchainColorSpace_ = chosen.colorSpace;

    uint32_t imageCount = std::max(3U, surfCaps.minImageCount);
    if (surfCaps.maxImageCount > 0U && imageCount > surfCaps.maxImageCount) imageCount = surfCaps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((surfCaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) != 0U &&
        (surfCaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) == 0U) {
        compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    }

    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface_;
    sci.minImageCount = imageCount;
    sci.imageFormat = swapchainFormat_;
    sci.imageColorSpace = swapchainColorSpace_;
    sci.imageExtent = swapchainExtent_;
    sci.imageArrayLayers = 1U;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // Vulkan Pre-Rotation (Q56:A): match OS currentTransform so SurfaceFlinger skips software rotation pass
    sci.preTransform = surfacePreTransform_;
    sci.compositeAlpha = compositeAlpha;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sci.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(device_, &sci, nullptr, &swapchain_) != VK_SUCCESS) return false;

    uint32_t actualImages = 0U;
    vkGetSwapchainImagesKHR(device_, swapchain_, &actualImages, nullptr);
    swapchainImages_.resize(actualImages);
    vkGetSwapchainImagesKHR(device_, swapchain_, &actualImages, swapchainImages_.data());

    swapchainImageViews_.resize(actualImages);
    for (uint32_t i = 0; i < actualImages; ++i) {
        VkImageViewCreateInfo ivci{
            VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0U,
            swapchainImages_[i], VK_IMAGE_VIEW_TYPE_2D, swapchainFormat_,
            {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0U, 1U, 0U, 1U}
        };
        if (vkCreateImageView(device_, &ivci, nullptr, &swapchainImageViews_[i]) != VK_SUCCESS) return false;
    }

    if (!createRenderGraphImages()) return false;
    updateSubpassInputDescriptors();
    if (!createRenderPasses()) return false;
    if (!createFramebuffers()) return false;
    if (!createGraphicsPipelines()) return false;
    if (!createComputePipelines()) return false;
    updatePostDescriptorSet(true, true, false);
    return true;
}

void VulkanTbdrRenderer::destroySwapchainResources() {
    destroyComputePipelines();
    if (postPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, postPipeline_, nullptr); postPipeline_ = VK_NULL_HANDLE; }
    if (postPipelineLayout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, postPipelineLayout_, nullptr); postPipelineLayout_ = VK_NULL_HANDLE; }
    if (lightingPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, lightingPipeline_, nullptr); lightingPipeline_ = VK_NULL_HANDLE; }
    if (lightingPipelineLayout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, lightingPipelineLayout_, nullptr); lightingPipelineLayout_ = VK_NULL_HANDLE; }
    if (hlodSkylinePipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, hlodSkylinePipeline_, nullptr); hlodSkylinePipeline_ = VK_NULL_HANDLE; }
    if (pedestrianSkinnedPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, pedestrianSkinnedPipeline_, nullptr); pedestrianSkinnedPipeline_ = VK_NULL_HANDLE; }
    if (dynamicEntityPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, dynamicEntityPipeline_, nullptr); dynamicEntityPipeline_ = VK_NULL_HANDLE; }
    if (gbufferPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, gbufferPipeline_, nullptr); gbufferPipeline_ = VK_NULL_HANDLE; }
    if (gbufferPipelineLayout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, gbufferPipelineLayout_, nullptr); gbufferPipelineLayout_ = VK_NULL_HANDLE; }
    for (VkFramebuffer fb : swapchainFramebuffers_) vkDestroyFramebuffer(device_, fb, nullptr);
    swapchainFramebuffers_.clear();
    if (tbdrFramebuffer_ != VK_NULL_HANDLE) { vkDestroyFramebuffer(device_, tbdrFramebuffer_, nullptr); tbdrFramebuffer_ = VK_NULL_HANDLE; }
    if (postRenderPass_ != VK_NULL_HANDLE) { vkDestroyRenderPass(device_, postRenderPass_, nullptr); postRenderPass_ = VK_NULL_HANDLE; }
    if (tbdrRenderPass_ != VK_NULL_HANDLE) { vkDestroyRenderPass(device_, tbdrRenderPass_, nullptr); tbdrRenderPass_ = VK_NULL_HANDLE; }
    destroyRenderGraphImages();
    for (VkImageView iv : swapchainImageViews_) vkDestroyImageView(device_, iv, nullptr);
    swapchainImageViews_.clear();
    swapchainImages_.clear();
    if (swapchain_ != VK_NULL_HANDLE) { vkDestroySwapchainKHR(device_, swapchain_, nullptr); swapchain_ = VK_NULL_HANDLE; }
}

void VulkanTbdrRenderer::transitionImage(VkCommandBuffer cmd,
                                         GpuImageResource& img,
                                         VkImageLayout newLayout,
                                         VkPipelineStageFlags srcStage,
                                         VkPipelineStageFlags dstStage,
                                         VkAccessFlags srcAccess,
                                         VkAccessFlags dstAccess,
                                         bool discardPreviousContents) const {
    if (img.image == VK_NULL_HANDLE) return;
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = discardPreviousContents ? VK_IMAGE_LAYOUT_UNDEFINED : img.currentLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = img.image;
    barrier.subresourceRange = {img.aspect, 0U, 1U, 0U, 1U};
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0U, 0U, nullptr, 0U, nullptr, 1U, &barrier);
    img.currentLayout = newLayout;
}

bool VulkanTbdrRenderer::resize(uint32_t /*width*/, uint32_t /*height*/) {
    if (!initialized_ || device_ == VK_NULL_HANDLE) return false;
    vkDeviceWaitIdle(device_);
    destroySwapchainResources();
    return createSwapchainResources();
}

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
                                     uint64_t usedRamBytes) {
    if (!initialized_ || deviceLost_) return false;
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
    if (acqRes == VK_ERROR_OUT_OF_DATE_KHR) return resize(swapchainExtent_.width, swapchainExtent_.height);
    if (acqRes == VK_ERROR_DEVICE_LOST) { deviceLost_ = true; return false; }
    if (acqRes != VK_SUCCESS && acqRes != VK_SUBOPTIMAL_KHR) return false;

    vkResetFences(device_, 1U, &inFlightFences_[currentFrame_]);

    const uint32_t w = swapchainExtent_.width;
    const uint32_t h = swapchainExtent_.height;
    const uint32_t halfW = hiZTex_.extent.width;
    const uint32_t halfH = hiZTex_.extent.height;
    const uint32_t quarterW = bloomMip1_.extent.width;
    const uint32_t quarterH = bloomMip1_.extent.height;

    // Vulkan Pre-Rotation (Q56:A) + Android 17 sw>=600dp arbitrary aspect resizability clamp (Q67:A)
    const uint32_t preRotBits = static_cast<uint32_t>(surfacePreTransform_);
    const bool quarterTurn = math::isQuarterTurnTransform(preRotBits);
    const float rawAspect = quarterTurn
        ? (static_cast<float>(h) / static_cast<float>(std::max(w, 1U)))
        : (static_cast<float>(w) / static_cast<float>(std::max(h, 1U)));
    const float logicalAspect = std::clamp(rawAspect, 0.35f, 3.5f);
    const float farClip = std::clamp(thermalState.atmosphere.farVisibilityMeters, 240.0f, 1200.0f);
    const math::Mat4 rawProj = math::perspectiveReverseZ(70.0f * math::kDegToRad, logicalAspect, 0.12f, farClip);
    const math::Mat4 proj = math::multiply(math::preRotationClipMatrix(preRotBits), rawProj);
    math::Mat4 invProj{};
    math::invert(proj, invProj);
    const math::Mat4 vp = math::multiply(proj, view);
    math::Mat4 invVp{};
    math::invert(vp, invVp);
    const math::Mat4 clipToPrevClip = math::multiply(prevViewProj_, invVp);

    const math::Vec3 sunDir = math::sunDirectionFromTime(timeOfDayHours);
    const math::Vec2 jitter = math::haltonJitter(totalFrameCounter_, w, h);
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

    // 1. Dynamic 32-Light Urban, Vehicle Headlight/Taillight & District Streamer (Q72:A)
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
    std::memcpy(lightBuffer_.mapped, &lightBlock, sizeof(lightBlock));

    // 2. Upload CSM, Frame, Dynamic Instance, Double-Buffered Bone Palette & Compute Uniforms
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
    ubo.screenParams[0] = static_cast<float>(w); ubo.screenParams[1] = static_cast<float>(h);
    ubo.screenParams[2] = rgSchedule.effectiveDrsScale;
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

    auto* compBase = static_cast<uint8_t*>(computeParamsUbo_.mapped);

    SkyLutUniformsGpu skyU{};
    skyU.sunDirTurbidity[0] = sunDir.x; skyU.sunDirTurbidity[1] = sunDir.y;
    skyU.sunDirTurbidity[2] = sunDir.z; skyU.sunDirTurbidity[3] = 2.2f + rainWetness * 2.5f;
    skyU.weatherParams[0] = rainWetness; skyU.weatherParams[1] = fogDensity; skyU.weatherParams[2] = elapsedSeconds;
    skyU.lutSize[0] = skyLutTex_.extent.width; skyU.lutSize[1] = skyLutTex_.extent.height;
    std::memcpy(compBase + 1U * kComputeSlotStride, &skyU, sizeof(skyU));

    GtaoUniformsGpu gtaoU{};
    std::memcpy(gtaoU.view, view.m.data(), 64U);
    std::memcpy(gtaoU.proj, proj.m.data(), 64U);
    std::memcpy(gtaoU.invProj, invProj.m.data(), 64U);
    gtaoU.resolutionParams[0] = static_cast<float>(halfW); gtaoU.resolutionParams[1] = static_cast<float>(halfH);
    gtaoU.resolutionParams[2] = 1.0f / static_cast<float>(halfW); gtaoU.resolutionParams[3] = 1.0f / static_cast<float>(halfH);
    gtaoU.gtaoSettings[0] = 1.35f; gtaoU.gtaoSettings[1] = 0.75f;
    gtaoU.gtaoSettings[2] = 1.15f; gtaoU.gtaoSettings[3] = static_cast<float>(totalFrameCounter_ & 63U);
    std::memcpy(compBase + 2U * kComputeSlotStride, &gtaoU, sizeof(gtaoU));

    FroxelUniformsGpu froxU{};
    std::memcpy(froxU.invViewProj, invVp.m.data(), 64U);
    froxU.cameraPosNear[0] = cameraPos.x; froxU.cameraPosNear[1] = cameraPos.y;
    froxU.cameraPosNear[2] = cameraPos.z; froxU.cameraPosNear[3] = 0.25f;
    froxU.sunDirDensity[0] = sunDir.x; froxU.sunDirDensity[1] = sunDir.y;
    froxU.sunDirDensity[2] = sunDir.z; froxU.sunDirDensity[3] = std::max(fogDensity, 0.002f);
    froxU.weatherParams[0] = rainWetness; froxU.weatherParams[1] = 0.03f;
    froxU.weatherParams[2] = std::min(farClip, 180.0f); froxU.weatherParams[3] = 0.62f;
    froxU.gridDimsLights[0] = froxelFogTex_.extent.width; froxU.gridDimsLights[1] = froxelFogTex_.extent.height;
    froxU.gridDimsLights[2] = froxelFogTex_.extent.depth; froxU.gridDimsLights[3] = activeDynamicLightCount_;
    std::memcpy(compBase + 3U * kComputeSlotStride, &froxU, sizeof(froxU));

    SsrUniformsGpu ssrU{};
    std::memcpy(ssrU.viewProj, vp.m.data(), 64U);
    std::memcpy(ssrU.invViewProj, invVp.m.data(), 64U);
    ssrU.cameraPosFrame[0] = cameraPos.x; ssrU.cameraPosFrame[1] = cameraPos.y;
    ssrU.cameraPosFrame[2] = cameraPos.z; ssrU.cameraPosFrame[3] = static_cast<float>(totalFrameCounter_ & 255U);
    ssrU.resRoughness[0] = static_cast<float>(halfW); ssrU.resRoughness[1] = static_cast<float>(halfH);
    ssrU.resRoughness[2] = 0.36f; ssrU.resRoughness[3] = 0.045f;
    std::memcpy(compBase + 4U * kComputeSlotStride, &ssrU, sizeof(ssrU));

    Sgsr2UniformsGpu sgsrU{};
    sgsrU.renderSize[0] = w; sgsrU.renderSize[1] = h;
    sgsrU.displaySize[0] = w; sgsrU.displaySize[1] = h;
    sgsrU.renderSizeRcp[0] = 1.0f / static_cast<float>(w); sgsrU.renderSizeRcp[1] = 1.0f / static_cast<float>(h);
    sgsrU.displaySizeRcp[0] = sgsrU.renderSizeRcp[0]; sgsrU.displaySizeRcp[1] = sgsrU.renderSizeRcp[1];
    sgsrU.jitterOffset[0] = jitter.x * 0.25f; sgsrU.jitterOffset[1] = jitter.y * 0.25f;
    std::memcpy(sgsrU.clipToPrevClip, clipToPrevClip.m.data(), 64U);
    sgsrU.preExposure = 1.0f; sgsrU.cameraFovAngleHor = 70.0f * math::kDegToRad * logicalAspect;
    sgsrU.cameraNear = 0.12f; sgsrU.minLerpContribution = 0.08f;
    sgsrU.sameCameraFrmNum = (totalFrameCounter_ == 0U) ? 0U : 1U;
    sgsrU.reset = (totalFrameCounter_ == 0U) ? 1U : 0U;
    std::memcpy(compBase + 5U * kComputeSlotStride, &sgsrU, sizeof(sgsrU));

    TaauUniformsGpu taauU{};
    taauU.renderSize[0] = w; taauU.renderSize[1] = h;
    taauU.displaySize[0] = w; taauU.displaySize[1] = h;
    taauU.invRenderSize[0] = 1.0f / static_cast<float>(w); taauU.invRenderSize[1] = 1.0f / static_cast<float>(h);
    taauU.invDisplaySize[0] = taauU.invRenderSize[0]; taauU.invDisplaySize[1] = taauU.invRenderSize[1];
    taauU.blendAlpha = 0.12f; taauU.varianceGamma = 1.25f;
    taauU.resetHistory = (totalFrameCounter_ == 0U) ? 1U : 0U;
    std::memcpy(compBase + 6U * kComputeSlotStride, &taauU, sizeof(taauU));

    prevViewProj_ = vp;
    prevJitter_ = jitter;

    const bool pingPongB = ((totalFrameCounter_ & 1U) == 0U);
    const bool useLiveRayQuery = rayQueryCtx_.isReady() && rgSchedule.enableSelectiveRayQuery && rgSchedule.enableSsr;
    updatePostDescriptorSet(rgSchedule.useSgsr2Upscaler, pingPongB, useLiveRayQuery);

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

    // Build exact 9-slot arena cull clusters AFTER Stage 0 updates resident slot metadata (Q73:A)
    std::array<ClusterBoundsGpu, GeometryArenaPlanner::kSlotCount> arenaClusters{};
    const uint32_t arenaClusterCount = buildArenaCullClusters(geometryArena_.slots(), arenaClusters, 950.0f);
    if (arenaClusterCount > 0U) {
        std::memcpy(cullClusterBuffer_.mapped, arenaClusters.data(),
                    static_cast<size_t>(arenaClusterCount) * sizeof(ClusterBoundsGpu));
    }
    CullUniformsGpu cullU{};
    for (int p = 0; p < 6; ++p) {
        cullU.frustumPlanes[p][0] = frustum.planes[static_cast<size_t>(p)].x;
        cullU.frustumPlanes[p][1] = frustum.planes[static_cast<size_t>(p)].y;
        cullU.frustumPlanes[p][2] = frustum.planes[static_cast<size_t>(p)].z;
        cullU.frustumPlanes[p][3] = frustum.planes[static_cast<size_t>(p)].w;
    }
    cullU.cameraPosLodBias[0] = cameraPos.x; cullU.cameraPosLodBias[1] = cameraPos.y;
    cullU.cameraPosLodBias[2] = cameraPos.z; cullU.cameraPosLodBias[3] = thermalState.lodDistanceScale;
    cullU.clusterCount = arenaClusterCount;
    std::memcpy(compBase + 0U * kComputeSlotStride, &cullU, sizeof(cullU));

    // [Stage 1] Pre-Geometry Compute: Live 16-Bone GPU Skinning + 6-Plane GPU Frustum Cull + Sky LUT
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
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_GpuFrustumCull_9Slot", 0.25f, 0.75f, 0.85f);
        vkCmdFillBuffer(cmd, cullCountBuffer_.buffer, 0U, 4U, 0U);
        VkBufferMemoryBarrier fillBarrier{
            VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            cullCountBuffer_.buffer, 0ULL, 4ULL
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0U, 0U, nullptr, 1U, &fillBarrier, 0U, nullptr);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpuCullPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpuCullPipe_.pipelineLayout, 0U, 1U, &gpuCullPipe_.descSet, 0U, nullptr);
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

    // Always populate Sky LUT on frame 0 (or every 2nd frame) so deferred_lighting & RT always sample valid layout (Q71:A)
    if (totalFrameCounter_ == 0U || (rgSchedule.enableSkyLut && (totalFrameCounter_ % 2U) == 0U)) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_SkyViewLut", 0.3f, 0.6f, 0.95f);
        const VkAccessFlags prevReadAccess = (skyLutTex_.currentLayout == VK_IMAGE_LAYOUT_UNDEFINED)
            ? 0U : VK_ACCESS_SHADER_READ_BIT;
        transitionImage(cmd, skyLutTex_, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, prevReadAccess, VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyLutPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyLutPipe_.pipelineLayout, 0U, 1U, &skyLutPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(skyLutTex_.extent.width, 8U), divUp(skyLutTex_.extent.height, 8U), 1U);
        transitionImage(cmd, skyLutTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    // [Stage 2] 4-Cascade Stabilized Directional Shadow Maps (Hero Slice + 3x3 Streamed Arena Cells)
    if (rgSchedule.enableCsm) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Shadow_4CascadeCSM", 0.9f, 0.65f, 0.2f);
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
            geometryArena_.recordDrawStreamedCells(cmd, drawCalls);
            vkCmdEndRenderPass(cmd);
        }
    }

    // [Stage 3] On-Chip TBDR G-Buffer + GPU-Culled 3x3 Arena + 1-Draw HLOD Skyline + Skinned Crowd + Deferred PBR
    VkViewport viewport{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, swapchainExtent_};
    auto recordGBufferDraws = [&]() {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipelineLayout_, 0U, 1U, &frameDescSets_[currentFrame_], 0U, nullptr);
        vkCmdBindVertexBuffers(cmd, 0U, 1U, &vertexBuffer_.buffer, &vbOffset);
        vkCmdBindIndexBuffer(cmd, indexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, cityIndexCount_, 1U, 0U, 0, 0U);
        ++drawCalls;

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
        ri.renderArea = {{0, 0}, swapchainExtent_};
        ri.layerCount = 1U;
        ri.colorAttachmentCount = static_cast<uint32_t>(colorAtts.size());
        ri.pColorAttachments = colorAtts.data();
        ri.pDepthAttachment = &depthAtt;

        pfnCmdBeginRendering_(cmd, &ri);
        vkCmdSetViewport(cmd, 0U, 1U, &viewport);
        vkCmdSetScissor(cmd, 0U, 1U, &scissor);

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
            tbdrFramebuffer_, {{0, 0}, swapchainExtent_}, 6U, clears.data()
        };
        vkCmdBeginRenderPass(cmd, &tbdrRpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(cmd, 0U, 1U, &viewport);
        vkCmdSetScissor(cmd, 0U, 1U, &scissor);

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

    // [Stage 4] Aliased Hi-Z Reverse-Z Downsample + Half-Res GTAO + 3D Froxel Volumetric Fog
    {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_HiZ_Downsample", 0.4f, 0.8f, 0.7f);
        // Aliased target: discardPreviousContents=true (oldLayout=UNDEFINED) for Vulkan aliasing compliance
        transitionImage(cmd, hiZTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        HiZPushGpu hp{halfW, halfH, 1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h)};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hiZPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hiZPipe_.pipelineLayout, 0U, 1U, &hiZPipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, hiZPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(hp), &hp);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        transitionImage(cmd, hiZTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    if (rgSchedule.enableGtao || totalFrameCounter_ == 0U) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_HalfRes_GTAO", 0.45f, 0.75f, 0.65f);
        transitionImage(cmd, gtaoTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gtaoPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gtaoPipe_.pipelineLayout, 0U, 1U, &gtaoPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        transitionImage(cmd, gtaoTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    const uint32_t fogDiv = std::max(rgSchedule.froxelUpdateDivisor, 1U);
    if ((rgSchedule.enableVolumetricFog && (totalFrameCounter_ % fogDiv) == 0U) || totalFrameCounter_ == 0U) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_3D_FroxelFog", 0.55f, 0.7f, 0.9f);
        transitionImage(cmd, froxelFogTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, froxelFogPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, froxelFogPipe_.pipelineLayout, 0U, 1U, &froxelFogPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(froxelFogTex_.extent.width, 8U), divUp(froxelFogTex_.extent.height, 8U), 1U);
        transitionImage(cmd, froxelFogTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    // [Stage 5] Half-Res Stochastic SSR + Optional Live 35m Bubble + Arena BLAS VK_KHR_ray_query (Q55:A, Q74:A)
    if (rgSchedule.enableSsr || totalFrameCounter_ == 0U) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_StochasticSSR", 0.3f, 0.85f, 0.95f);
        transitionImage(cmd, ssrOutTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ssrPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ssrPipe_.pipelineLayout, 0U, 1U, &ssrPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        transitionImage(cmd, ssrOutTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    if (useLiveRayQuery) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_SelectiveRayQuery_ArenaBLAS_Surfel", 0.95f, 0.35f, 0.85f);
        transitionImage(cmd, rtReflectionTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        rayQueryCtx_.recordBuildTlasAndDispatch(cmd, invVp, cameraPos, sunDir, sunColor, rainWetness,
                                                activeDynamicLightCount_, halfW, halfH, totalFrameCounter_,
                                                true, dynamicScene, geometryArena_.slots());
        transitionImage(cmd, rtReflectionTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    // [Stage 6] Temporal Upscaling: Qualcomm SGSR 2.0 (2-pass) OR TAAU Fallback (aliased transient scratch)
    GpuImageResource& prevHist = pingPongB ? historyA_ : historyB_;
    GpuImageResource& currHist = pingPongB ? historyB_ : historyA_;
    if (prevHist.currentLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        transitionImage(cmd, prevHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0U, VK_ACCESS_SHADER_READ_BIT);
    }
    transitionImage(cmd, currHist, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);

    if (rgSchedule.useSgsr2Upscaler) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_SGSR2_TemporalUpscale", 0.75f, 0.55f, 0.95f);
        transitionImage(cmd, sgsrMdaTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        transitionImage(cmd, sgsrYcocgTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2ConvertPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2ConvertPipe_.pipelineLayout, 0U, 1U, &sgsr2ConvertPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(w, 8U), divUp(h, 8U), 1U);
        ++drawCalls;

        transitionImage(cmd, sgsrMdaTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, sgsrYcocgTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT, true);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2UpscalePipe_.pipeline);
        VkDescriptorSet sgsrSet = pingPongB ? sgsr2UpscalePipe_.descSet : sgsr2UpscaleAltDescSet_;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2UpscalePipe_.pipelineLayout, 0U, 1U, &sgsrSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(w, 8U), divUp(h, 8U), 1U);
        ++drawCalls;

        transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, currHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    } else {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_TAAU_Fallback", 0.65f, 0.55f, 0.9f);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, taauPipe_.pipeline);
        VkDescriptorSet taauSet = pingPongB ? taauPipe_.descSet : taauAltDescSet_;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, taauPipe_.pipelineLayout, 0U, 1U, &taauSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(w, 8U), divUp(h, 8U), 1U);
        ++drawCalls;
        transitionImage(cmd, currHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        if (upscaledColor_.currentLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0U, VK_ACCESS_SHADER_READ_BIT, true);
        }
    }

    // [Stage 7] Auto-Exposure Histogram + Aliased 3-Pass Dual-Kawase Bloom
    if (rgSchedule.enableAutoExposure) {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Compute_AutoExposure_256Bin", 0.95f, 0.85f, 0.3f);
        vkCmdFillBuffer(cmd, histogramBuffer_.buffer, 0U, 256U * sizeof(uint32_t), 0U);
        HistPushGpu histP{w, h, -8.0f, 1.0f / 14.0f};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, autoExposurePipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, autoExposurePipe_.pipelineLayout, 0U, 1U, &autoExposurePipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, autoExposurePipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(histP), &histP);
        vkCmdDispatch(cmd, divUp(w, 16U), divUp(h, 16U), 1U);
        ++drawCalls;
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

    // [Stage 8] Final Swapchain Post-Process Composite + Diegetic Horizon-Log Visor Scanner (Q58:A)
    {
        ScopedDebugPassLabel lbl(cmd, debugMarkers_, "Graphics_PostAgxHdr_HorizonScanner", 0.95f, 0.35f, 0.35f);
        VkRenderPassBeginInfo postRpbi{
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, postRenderPass_,
            swapchainFramebuffers_[imageIndex], {{0, 0}, swapchainExtent_}, 0U, nullptr
        };
        vkCmdBeginRenderPass(cmd, &postRpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(cmd, 0U, 1U, &viewport);
        vkCmdSetScissor(cmd, 0U, 1U, &scissor);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPipelineLayout_, 0U, 1U, &postDescSet_, 0U, nullptr);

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

        PostPushGpu postP{};
        postP.invResX = 1.0f / static_cast<float>(w);
        postP.invResY = 1.0f / static_cast<float>(h);
        postP.exposureScale = std::exp2(-exposureEv + 1.0f);
        postP.sharpness = 0.55f;
        postP.bloomStrength = rgSchedule.enableBloom ? (0.14f + audioReactive.engineHarmonicEnergy * 0.05f) : 0.0f;
        postP.dofFocusDepth = 0.0f;
        postP.dofAperture = 0.0f;
        postP.hdrOutputMode = caps_.enableHdr10PqOutput ? 1U : 0U;
        postP.maxNits = 1400.0f;
        postP.gtaoStrength = rgSchedule.enableGtao ? 0.55f : 0.0f;
        postP.reflectionBlend = rgSchedule.enableSsr ? (0.45f + rainWetness * 0.35f) : 0.0f;
        postP.fogBlend = rgSchedule.enableVolumetricFog ? 0.52f : 0.0f;
        postP.scannerParams[0] = scannerState.pulseIntensity;
        postP.scannerParams[1] = std::clamp(scannerState.pulseRadiusMeters / gameplay::MissionDirector::kMaxScanPulseRadius, 0.0f, 1.0f);
        postP.scannerParams[2] = targetU;
        postP.scannerParams[3] = targetV;

        vkCmdPushConstants(cmd, postPipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0U, sizeof(postP), &postP);
        vkCmdDraw(cmd, 3U, 1U, 0U, 0U);
        vkCmdEndRenderPass(cmd);
        ++drawCalls;
    }

    if (caps_.enableGpuTimestamps && timestampQueryPool_ != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestampQueryPool_, currentFrame_ * kTimestampSlotsPerFrame + 1U);
    }
    vkEndCommandBuffer(cmd);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1U, &imageAvailableSems_[currentFrame_], &waitStage, 1U, &cmd, 1U, &renderFinishedSems_[currentFrame_]};
    if (vkQueueSubmit(graphicsQueue_, 1U, &si, inFlightFences_[currentFrame_]) == VK_ERROR_DEVICE_LOST) {
        deviceLost_ = true;
        return false;
    }

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1U, &renderFinishedSems_[currentFrame_], 1U, &swapchain_, &imageIndex, nullptr};
    VkResult presRes = vkQueuePresentKHR(graphicsQueue_, &pi);
    if (presRes == VK_ERROR_OUT_OF_DATE_KHR || presRes == VK_SUBOPTIMAL_KHR) {
        resize(w, h);
    } else if (presRes == VK_ERROR_DEVICE_LOST) {
        deviceLost_ = true;
        return false;
    }

    currentFrame_ = (currentFrame_ + 1U) % kFramesInFlight;
    ++totalFrameCounter_;

    const auto frameEnd = std::chrono::steady_clock::now();
    const float frameMs = std::chrono::duration<float, std::milli>(frameEnd - frameStart).count();
    telemetry.recordFrame(frameMs, lastMeasuredGpuMs_, drawCalls, usedRamBytes,
                          thermalState.lastValidHeadroom, rgSchedule.effectiveDrsScale);
    return true;
}

} // namespace ryokuen::graphics
