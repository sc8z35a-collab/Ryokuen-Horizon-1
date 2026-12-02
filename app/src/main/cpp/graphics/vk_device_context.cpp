#include "vulkan_renderer.hpp"
#include "vk_internal_structs.hpp"

#include "../core/checked_reader.hpp"

#include <android/log.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace ryokuen::graphics {

namespace {

constexpr const char* kCtxLogTag = "RyokuenVkCtx";

#ifndef NDEBUG
#define RYK_CTX_LOGI(...) __android_log_print(ANDROID_LOG_INFO, kCtxLogTag, __VA_ARGS__)
#else
#define RYK_CTX_LOGI(...) ((void)0)
#endif
#define RYK_CTX_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kCtxLogTag, __VA_ARGS__)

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

} // namespace

VulkanTbdrRenderer::~VulkanTbdrRenderer() {
    shutdown();
}

bool VulkanTbdrRenderer::loadIntegrityManifest() {
    AAsset* asset = AAssetManager_open(assetManager_, "integrity.sha256", AASSET_MODE_BUFFER);
    if (!asset) {
        RYK_CTX_LOGE("Startup integrity failure: missing unified integrity.sha256");
        return false;
    }
    const off64_t len = AAsset_getLength64(asset);
    if (len <= 0 || static_cast<size_t>(len) > kMaxManifestBytes) {
        AAsset_close(asset);
        RYK_CTX_LOGE("Startup integrity failure: invalid manifest size");
        return false;
    }
    std::string text(static_cast<size_t>(len), '\0');
    const int64_t readBytes = AAsset_read(asset, text.data(), static_cast<size_t>(len));
    AAsset_close(asset);
    if (readBytes != len || !integrityManifest_.parseManifestText(text)) {
        RYK_CTX_LOGE("Startup integrity failure: manifest parse error");
        return false;
    }
    return true;
}

bool VulkanTbdrRenderer::loadVerifiedAssetBytes(const char* assetPath,
                                                std::vector<std::byte>& outBytes) const {
    outBytes.clear();
    if (!security::CheckedBufferReader::isSafeRelativeAssetPath(assetPath)) {
        RYK_CTX_LOGE("Rejected unsafe relative asset path: %s", assetPath);
        return false;
    }
    AAsset* asset = AAssetManager_open(assetManager_, assetPath, AASSET_MODE_BUFFER);
    if (!asset) {
        RYK_CTX_LOGE("Failed to open asset: %s", assetPath);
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
        RYK_CTX_LOGE("SHA-256 integrity mismatch (fail-closed) for asset: %s", assetPath);
        outBytes.clear();
        return false;
    }
    return true;
}

bool VulkanTbdrRenderer::verifyAndAuditBundledAssets() {
    bundledBeaconMesh_ = {};
    bundledAsphaltKtx2Bytes_.clear();
    bundledAsphaltKtx2_ = {};

    std::vector<std::byte> glbBytes;
    if (!loadVerifiedAssetBytes("models/ryokuen_beacon.glb", glbBytes)) {
        return false;
    }
    if (!assets::loadGltfFromMemoryStrict(glbBytes, bundledBeaconMesh_)) {
        RYK_CTX_LOGE("Bundled GLB strict validation failed: %s", bundledBeaconMesh_.diagnostic.c_str());
        return false;
    }

    if (!loadVerifiedAssetBytes("textures/asphalt_wet_astc4x4.ktx2", bundledAsphaltKtx2Bytes_)) {
        return false;
    }
    if (!assets::parseKtx2ImageStrict(bundledAsphaltKtx2Bytes_, bundledAsphaltKtx2_) ||
        !bundledAsphaltKtx2_.header.isAstcLdr) {
        RYK_CTX_LOGE("Bundled KTX2 ASTC strict multi-mip validation failed");
        bundledAsphaltKtx2Bytes_.clear();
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
    budgetRef_ = &budget;
    deviceLost_ = false;
    surfaceMinimized_ = false;
    consecutiveOutOfDateCount_ = 0U;
    lastRenderElapsedSec_ = 0.0f;
    bundledAssetsVerified_ = false;
    prevHiZValid_ = false;
    prevReflHistoryValid_ = false;
    prevFroxelValid_ = false;
    prevUpscaleHistoryValid_ = false;
    prevDisplayWidth_ = 0U;
    prevDisplayHeight_ = 0U;
    activeFroxelIdx_ = 0U;

    auto failInit = [&]() -> bool {
        shutdown();
        return false;
    };

    if (!loadIntegrityManifest()) return failInit();
    if (!verifyAndAuditBundledAssets()) return failInit();
    if (!createInstance()) return failInit();
    if (!selectPhysicalDevice()) return failInit();
    if (!createLogicalDevice()) return failInit();
    if (!createCommandAndSyncObjects()) return failInit();
    if (!createSamplers()) return failInit();
    if (!createStaticCityBuffers(cityData, dynamicRigs, budget)) return failInit();
    if (!createBundledAssetGpuResources(budget)) {
        RYK_CTX_LOGE("Bundled GLB/KTX2 GPU resource upload failed");
        return failInit();
    }
    if (!geometryArena_.initialize(physicalDevice_, device_, budget, caps_.enableOptionalRayQueryReflections)) {
        RYK_CTX_LOGE("VulkanGeometryArena pre-allocation failed");
        return failInit();
    }
    if (!loadOrCreatePipelineCache()) return failInit();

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
                                         geometryArena_.vertexBuffer(), geometryArena_.indexBuffer(),
                                         &budget)) {
                caps_.enableOptionalRayQueryReflections = false;
            }
        } else {
            caps_.enableOptionalRayQueryReflections = false;
        }
    }

    if (!createCsmResources(budget)) return failInit();
    if (!createDescriptorSetLayoutsAndPool()) return failInit();
    if (!createDynamicCsmPipeline()) return failInit();
    if (!createSwapchainResources()) return failInit();

    initialized_ = true;
    RYK_CTX_LOGI("Phase 18 Vulkan RenderGraph ready (%zu passes, rgTracked=%llu KB, rtTracked=%llu KB, aliased=%llu KB / %llu KB, HiZMips=%u, ASTC=%d, BeaconIdx=%u, Arena=%llu KB, LocalRead=%d, IndCount=%d, QcomTile=%d, QTileMem=%d, RT=%d [ArenaBLAS=%u], preRot=0x%x): %s",
                 compiledGraph_.executionOrder.size(),
                 static_cast<unsigned long long>(swapchainBudgetTracker_.trackedCategoryBytes(core::MemoryCategory::RenderTargets) / 1024ULL),
                 static_cast<unsigned long long>(rayQueryCtx_.trackedRtVramBytes() / 1024ULL),
                 static_cast<unsigned long long>(aliasedMemoryPool_.allocatedBytes() / 1024ULL),
                 static_cast<unsigned long long>(physicalAliasPlan_.unaliasedBytes / 1024ULL),
                 hiZMipCount_,
                 asphaltDetailIsAstc_ ? 1 : 0,
                 beaconIndexCount_,
                 static_cast<unsigned long long>(geometryArena_.totalArenaBytes() / 1024ULL),
                 dynamicRenderingLocalReadActive_ ? 1 : 0,
                 drawIndirectCountActive_ ? 1 : 0,
                 caps_.supportsQcomTileShading ? 1 : 0,
                 caps_.supportsQcomTileMemoryHeap ? 1 : 0,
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
        destroyBundledAssetGpuResources();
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
        if (repeatLinearSampler_ != VK_NULL_HANDLE) {
            vkDestroySampler(device_, repeatLinearSampler_, nullptr);
            repeatLinearSampler_ = VK_NULL_HANDLE;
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
            destroyBufferResource(computeParamsUbos_[i]);
            destroyBufferResource(cullClusterBuffers_[i]);
            destroyBufferResource(pedBoneBuffers_[i]);
            destroyBufferResource(dynamicInstanceBuffers_[i]);
            destroyBufferResource(csmUniformBuffers_[i]);
            destroyBufferResource(lightBuffers_[i]);
            destroyBufferResource(frameUniformBuffers_[i]);
            if (imageAvailableSems_[i] != VK_NULL_HANDLE) {
                vkDestroySemaphore(device_, imageAvailableSems_[i], nullptr);
                imageAvailableSems_[i] = VK_NULL_HANDLE;
            }
            if (inFlightFences_[i] != VK_NULL_HANDLE) {
                vkDestroyFence(device_, inFlightFences_[i], nullptr);
                inFlightFences_[i] = VK_NULL_HANDLE;
            }
        }

        destroyBufferResource(exposureStateBuffer_);
        destroyBufferResource(histogramBuffer_);
        destroyBufferResource(cullCountBuffer_);
        destroyBufferResource(cullIndirectBuffer_);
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

    rayQueryCtx_.shutdown(device_);
    geometryArena_.shutdown(device_);
    if (budgetRef_ != nullptr) {
        swapchainBudgetTracker_.releaseAll(*budgetRef_);
        budgetTracker_.releaseAll(*budgetRef_);
        budgetRef_ = nullptr;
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
    surfaceMinimized_ = false;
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
    appInfo.applicationVersion = VK_MAKE_VERSION(0, 18, 0);
    appInfo.pEngineName = "RyokuenTBDR";
    appInfo.engineVersion = VK_MAKE_VERSION(0, 18, 0);
    appInfo.apiVersion = apiVersion;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;
    ci.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
    ci.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
    ci.enabledExtensionCount = static_cast<uint32_t>(enabledExts.size());
    ci.ppEnabledExtensionNames = enabledExts.data();

    if (vkCreateInstance(&ci, nullptr, &instance_) != VK_SUCCESS) {
        RYK_CTX_LOGE("vkCreateInstance failed");
        return false;
    }

    debugMarkers_.load(instance_);

    VkAndroidSurfaceCreateInfoKHR surfaceCi{};
    surfaceCi.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    surfaceCi.window = window_;
    if (vkCreateAndroidSurfaceKHR(instance_, &surfaceCi, nullptr, &surface_) != VK_SUCCESS) {
        RYK_CTX_LOGE("vkCreateAndroidSurfaceKHR failed");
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
    deviceCacheId_.vendorId = props.vendorID;
    deviceCacheId_.deviceId = props.deviceID;
    static_assert(sizeof(props.pipelineCacheUUID) == sizeof(deviceCacheId_.pipelineCacheUuid),
                  "VK_UUID_SIZE must match 16-byte pipelineCacheUuid");
    std::memcpy(deviceCacheId_.pipelineCacheUuid.data(), props.pipelineCacheUUID, sizeof(props.pipelineCacheUUID));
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
    probe.hasQcomTileMemoryHeap = hasExtension(devExts, "VK_QCOM_tile_memory_heap");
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

    VkPhysicalDeviceFeatures enabledCoreFeats{};
    if (caps_.enableAstcTextures) {
        enabledCoreFeats.textureCompressionASTC_LDR = VK_TRUE;
    }

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = nextChain;
    dci.queueCreateInfoCount = 1U;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(deviceExts.size());
    dci.ppEnabledExtensionNames = deviceExts.data();
    dci.pEnabledFeatures = &enabledCoreFeats;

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
            // Final fallback disabling ASTC feature flag (triggers safe RGBA8 fallback texture path)
            caps_.enableAstcTextures = false;
            enabledCoreFeats.textureCompressionASTC_LDR = VK_FALSE;
            if (vkCreateDevice(physicalDevice_, &dci, nullptr, &device_) != VK_SUCCESS) {
                return false;
            }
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

bool VulkanTbdrRenderer::loadOrCreatePipelineCache() {
    std::vector<std::byte> rawEnvelope;
    std::span<const std::byte> verifiedPayload{};
    if (!cacheDir_.empty()) {
        // Clean up legacy unverified versioned cache filename if present
        const std::string legacyPath = cacheDir_ + "/ryokuen_pso_v14.cache";
        std::remove(legacyPath.c_str());

        const std::string path = cacheDir_ + "/ryokuen_pso.cache";
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (ifs.is_open()) {
            const auto sz = ifs.tellg();
            constexpr size_t kMaxEnvelopeBytes =
                security::PsoCacheEnvelope::kEnvelopeHeaderBytes + security::PsoCacheEnvelope::kMaxPayloadBytes;
            if (sz > 0 && static_cast<size_t>(sz) <= kMaxEnvelopeBytes) {
                rawEnvelope.resize(static_cast<size_t>(sz));
                ifs.seekg(0, std::ios::beg);
                ifs.read(reinterpret_cast<char*>(rawEnvelope.data()), sz);
                ifs.close();
                if (!security::PsoCacheEnvelope::unpackAndVerify(
                        rawEnvelope, integrityManifest_.manifestDigest(), deviceCacheId_, verifiedPayload)) {
                    RYK_CTX_LOGE("Rejected stale/corrupt RYKPSO1 pipeline cache (fail-closed); regenerating clean cache");
                    std::remove(path.c_str());
                    verifiedPayload = {};
                }
            } else {
                ifs.close();
                std::remove(path.c_str());
            }
        }
    }
    VkPipelineCacheCreateInfo pcci{};
    pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    pcci.initialDataSize = verifiedPayload.size();
    pcci.pInitialData = verifiedPayload.empty() ? nullptr : verifiedPayload.data();
    return vkCreatePipelineCache(device_, &pcci, nullptr, &pipelineCache_) == VK_SUCCESS;
}

void VulkanTbdrRenderer::savePipelineCache() const {
    if (device_ == VK_NULL_HANDLE || pipelineCache_ == VK_NULL_HANDLE || cacheDir_.empty()) return;
    size_t dataSize = 0U;
    if (vkGetPipelineCacheData(device_, pipelineCache_, &dataSize, nullptr) != VK_SUCCESS ||
        dataSize < security::PsoCacheEnvelope::kVkHeaderV1Bytes || dataSize > kMaxPsoCacheBytes) return;
    std::vector<std::byte> rawBytes(dataSize);
    if (vkGetPipelineCacheData(device_, pipelineCache_, &dataSize, rawBytes.data()) != VK_SUCCESS) return;
    rawBytes.resize(dataSize);

    const std::vector<std::byte> envelope = security::PsoCacheEnvelope::pack(
        rawBytes, integrityManifest_.manifestDigest(), deviceCacheId_);
    if (envelope.empty()) {
        RYK_CTX_LOGE("Skipped saving PSO cache: driver blob failed VkPipelineCacheHeaderVersionOne check");
        return;
    }

    const std::string tmpPath = cacheDir_ + "/ryokuen_pso.cache.tmp";
    const std::string finalPath = cacheDir_ + "/ryokuen_pso.cache";
    std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
    if (ofs.is_open()) {
        ofs.write(reinterpret_cast<const char*>(envelope.data()), static_cast<std::streamsize>(envelope.size()));
        ofs.flush();
        ofs.close();
        std::rename(tmpPath.c_str(), finalPath.c_str());
    }
}

void VulkanTbdrRenderer::flushPipelineCache() const {
    savePipelineCache();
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
    const SwapchainResizeDecision guard = evaluateSwapchainResizeGuard(
        surfCaps.currentExtent.width, surfCaps.currentExtent.height, 0U, 0U, 0U);
    if (guard.shouldSkipRendering) {
        surfaceMinimized_ = true;
        swapchainExtent_ = {0U, 0U};
        return true;
    }
    surfaceMinimized_ = false;
    prevHiZValid_ = false;
    prevReflHistoryValid_ = false;
    prevFroxelValid_ = false;
    prevUpscaleHistoryValid_ = false;
    activeFroxelIdx_ = 0U;
    swapchainExtent_ = {guard.clampedWidth, guard.clampedHeight};
    surfacePreTransform_ = surfCaps.currentTransform;

    uint32_t fmtCount = 0U;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &fmtCount, nullptr);
    if (fmtCount == 0U) return false;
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

    // Phase 15 (Q122:A): Allocate one render-finished semaphore per swapchain image (Khronos Swapchain Semaphore Reuse)
    renderFinishedSems_.assign(actualImages, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semCi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0U};
    for (uint32_t i = 0U; i < actualImages; ++i) {
        if (vkCreateSemaphore(device_, &semCi, nullptr, &renderFinishedSems_[i]) != VK_SUCCESS) {
            return false;
        }
    }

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
    updatePostDescriptorSet();
    return true;
}

void VulkanTbdrRenderer::destroySwapchainResources() {
    prevHiZValid_ = false;
    prevReflHistoryValid_ = false;
    prevFroxelValid_ = false;
    prevUpscaleHistoryValid_ = false;
    activeFroxelIdx_ = 0U;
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
    for (VkSemaphore sem : renderFinishedSems_) {
        if (sem != VK_NULL_HANDLE) {
            vkDestroySemaphore(device_, sem, nullptr);
        }
    }
    renderFinishedSems_.clear();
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
    barrier.subresourceRange = {img.aspect, 0U, std::max(img.mipLevels, 1U), 0U, 1U};
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0U, 0U, nullptr, 0U, nullptr, 1U, &barrier);
    img.currentLayout = newLayout;
}

void VulkanTbdrRenderer::transitionImageMip(VkCommandBuffer cmd,
                                            VkImage image,
                                            VkImageAspectFlags aspect,
                                            uint32_t mipLevel,
                                            VkImageLayout oldLayout,
                                            VkImageLayout newLayout,
                                            VkPipelineStageFlags srcStage,
                                            VkPipelineStageFlags dstStage,
                                            VkAccessFlags srcAccess,
                                            VkAccessFlags dstAccess) const {
    if (image == VK_NULL_HANDLE) return;
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, mipLevel, 1U, 0U, 1U};
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0U, 0U, nullptr, 0U, nullptr, 1U, &barrier);
}

bool VulkanTbdrRenderer::resize(uint32_t width, uint32_t height) {
    if (!initialized_ || device_ == VK_NULL_HANDLE) return false;

    // Android 17 App Bubbles / PiP / Rapid-Resize fail-safe guard (Q82:A)
    const SwapchainResizeDecision decision = evaluateSwapchainResizeGuard(
        width, height, swapchainExtent_.width, swapchainExtent_.height, consecutiveOutOfDateCount_);
    if (decision.shouldSkipRendering) {
        surfaceMinimized_ = true;
        return true;
    }
    if (!decision.shouldRecreateSwapchain && !surfaceMinimized_ && swapchain_ != VK_NULL_HANDLE) {
        return true;
    }

    vkDeviceWaitIdle(device_);
    destroySwapchainResources();
    return createSwapchainResources();
}

} // namespace ryokuen::graphics
