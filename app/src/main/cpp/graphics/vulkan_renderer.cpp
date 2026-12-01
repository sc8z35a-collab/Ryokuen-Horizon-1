#include "vulkan_renderer.hpp"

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
constexpr VkDeviceSize kComputeSlotStride = 256U;

struct alignas(16) CullUniformsGpu {
    float frustumPlanes[6][4];
    float cameraPosLodBias[4];
    uint32_t clusterCount;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};

struct alignas(16) SkyLutUniformsGpu {
    float sunDirTurbidity[4];
    float weatherParams[4];
    uint32_t lutSize[2];
    uint32_t pad0[2];
};

struct alignas(16) GtaoUniformsGpu {
    float proj[16];
    float invProj[16];
    float resolutionParams[4];
    float gtaoSettings[4];
};

struct alignas(16) FroxelUniformsGpu {
    float invViewProj[16];
    float cameraPosNear[4];
    float sunDirDensity[4];
    float weatherParams[4];
    uint32_t gridDimsLights[4];
};

struct alignas(16) SsrUniformsGpu {
    float viewProj[16];
    float invViewProj[16];
    float cameraPosFrame[4];
    float resRoughness[4];
};

struct alignas(16) Sgsr2UniformsGpu {
    uint32_t renderSize[2];
    uint32_t displaySize[2];
    float renderSizeRcp[2];
    float displaySizeRcp[2];
    float jitterOffset[2];
    float padBeforeMat[2]; // Aligns clipToPrevClip to std140 16-byte boundary (offset 48)
    float clipToPrevClip[16];
    float preExposure;
    float cameraFovAngleHor;
    float cameraNear;
    float minLerpContribution;
    uint32_t sameCameraFrmNum;
    uint32_t reset;
    uint32_t padTail[2];
};

struct alignas(16) TaauUniformsGpu {
    uint32_t renderSize[2];
    uint32_t displaySize[2];
    float invRenderSize[2];
    float invDisplaySize[2];
    float blendAlpha;
    float varianceGamma;
    uint32_t resetHistory;
    uint32_t pad0;
};

struct SkinPushGpu {
    uint32_t vertexCount;
    uint32_t boneOffset;
    uint32_t dstOffset;
    uint32_t maxBoneCount;
};

struct HiZPushGpu {
    uint32_t dstWidth;
    uint32_t dstHeight;
    float invSrcW;
    float invSrcH;
};

struct BloomPushGpu {
    uint32_t dstWidth;
    uint32_t dstHeight;
    float invSrcW;
    float invSrcH;
    float threshold;
    float knee;
    float filterRadius;
    uint32_t passMode;
};

struct HistPushGpu {
    uint32_t width;
    uint32_t height;
    float minLogLum;
    float invLogLumRange;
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
};

struct ClusterBoundsGpu {
    float sphereCenterRadius[4];
    uint32_t indexCount;
    uint32_t firstIndex;
    int32_t vertexOffset;
    uint32_t lodMaxDistancePacked;
};

bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

#if defined(RYOKUEN_ENABLE_VK_VALIDATION)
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
        RYK_LOGE("SHA-256 asset integrity mismatch for %s; refusing load", assetPath);
        outBytes.clear();
        return false;
    }
    return true;
}

bool VulkanTbdrRenderer::verifyAndAuditBundledAssets() {
    // Verify and parse bundled GLB & KTX2/ASTC binary assets at startup (fail-closed)
    std::vector<std::byte> glbBytes;
    if (!loadVerifiedAssetBytes("models/ryokuen_beacon.glb", glbBytes)) {
        return false;
    }
    assets::LoadedGltfMesh parsedGlb{};
    if (!assets::loadGltfFromMemoryStrict(glbBytes, parsedGlb)) {
        RYK_LOGE("Bundled GLB strict parse failed: %s", parsedGlb.diagnostic.c_str());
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

    // Also verify optional Ray Query shader integrity even if device lacks HW RT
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
    if (!loadOrCreatePipelineCache()) return false;
    if (!createCsmResources(budget)) return false;
    if (!createDescriptorSetLayoutsAndPool()) return false;
    if (!createSwapchainResources()) return false;

    initialized_ = true;
    RYK_LOGI("Phase 3 Vulkan RenderGraph initialized (%zu passes, %zu verified assets, validation=%d): %s",
             compiledGraph_.executionOrder.size(), integrityManifest_.entryCount(),
             validationLayerActive_ ? 1 : 0, caps_.summaryReason.c_str());
    return true;
}

void VulkanTbdrRenderer::shutdown() {
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        savePipelineCache();
        destroySwapchainResources();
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
#if !defined(NDEBUG) || defined(RYOKUEN_ENABLE_VK_VALIDATION)
    // Debug-only automatic VK_LAYER_KHRONOS_validation enablement (Q53:A); disabled in Release builds
    uint32_t layerCount = 0U;
    vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
    if (layerCount > 0U) {
        std::vector<VkLayerProperties> layers(layerCount);
        vkEnumerateInstanceLayerProperties(&layerCount, layers.data());
        if (hasLayer(layers, "VK_LAYER_KHRONOS_validation")) {
            enabledLayers.push_back("VK_LAYER_KHRONOS_validation");
            validationLayerActive_ = true;
            if (hasExtension(availableExts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
                enabledExts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            }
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
    appInfo.applicationVersion = VK_MAKE_VERSION(0, 3, 0);
    appInfo.pEngineName = "RyokuenTBDR";
    appInfo.engineVersion = VK_MAKE_VERSION(0, 3, 0);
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
    probe.hasDynamicRenderingLocalRead = hasExtension(devExts, "VK_KHR_dynamic_rendering_local_read");
    probe.hasRayQuery = hasExtension(devExts, VK_KHR_RAY_QUERY_EXTENSION_NAME);
    probe.hasAccelerationStructure = hasExtension(devExts, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
    probe.hasBufferDeviceAddress = (props.apiVersion >= VK_API_VERSION_1_2) ||
                                   hasExtension(devExts, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    probe.hasMeshShader = hasExtension(devExts, "VK_EXT_mesh_shader");
    probe.hasDrawIndirectCount = (props.apiVersion >= VK_API_VERSION_1_2) ||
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
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = graphicsQueueFamily_;
    qci.queueCount = 1U;
    qci.pQueuePriorities = &priority;

    std::vector<const char*> deviceExts{VK_KHR_SWAPCHAIN_EXTENSION_NAME};

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1U;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(deviceExts.size());
    dci.ppEnabledExtensionNames = deviceExts.data();

    if (vkCreateDevice(physicalDevice_, &dci, nullptr, &device_) != VK_SUCCESS) {
        return false;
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

    VkSemaphoreCreateInfo semCi{};
    semCi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fenceCi{};
    fenceCi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceCi.flags = VK_FENCE_CREATE_SIGNALED_BIT;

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
    if (vkCreateSampler(device_, &lin, nullptr, &linearClampSampler_) != VK_SUCCESS) return false;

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

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, memReq.size, memIdx};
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

bool VulkanTbdrRenderer::createImageResource(VkExtent3D extent, VkFormat format, VkImageUsageFlags usage,
                                             VkImageAspectFlags aspect, bool lazyPreferred, bool is3D,
                                             GpuImageResource& out) {
    out = GpuImageResource{};
    out.format = format;
    out.extent = extent;
    out.aspect = aspect;
    out.is3D = is3D;
    out.currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = is3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = extent;
    ici.mipLevels = 1U;
    ici.arrayLayers = 1U;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &ici, nullptr, &out.image) != VK_SUCCESS) return false;

    VkMemoryRequirements memReq{};
    vkGetImageMemoryRequirements(device_, out.image, &memReq);
    uint32_t memIdx = UINT32_MAX;
    if (lazyPreferred && caps_.useTransientLazilyAllocatedGBuffer) {
        memIdx = findMemoryType(memReq.memoryTypeBits,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
    }
    if (memIdx == UINT32_MAX) {
        memIdx = findMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (memIdx == UINT32_MAX) { destroyImageResource(out); return false; }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, memReq.size, memIdx};
    if (vkAllocateMemory(device_, &mai, nullptr, &out.memory) != VK_SUCCESS ||
        vkBindImageMemory(device_, out.image, out.memory, 0U) != VK_SUCCESS) {
        destroyImageResource(out);
        return false;
    }

    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = out.image;
    ivci.viewType = is3D ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange = {aspect, 0U, 1U, 0U, 1U};
    if (vkCreateImageView(device_, &ivci, nullptr, &out.view) != VK_SUCCESS) {
        destroyImageResource(out);
        return false;
    }
    return true;
}

void VulkanTbdrRenderer::destroyImageResource(GpuImageResource& img) {
    if (img.view != VK_NULL_HANDLE) { vkDestroyImageView(device_, img.view, nullptr); img.view = VK_NULL_HANDLE; }
    if (img.image != VK_NULL_HANDLE) { vkDestroyImage(device_, img.image, nullptr); img.image = VK_NULL_HANDLE; }
    if (img.memory != VK_NULL_HANDLE) { vkFreeMemory(device_, img.memory, nullptr); img.memory = VK_NULL_HANDLE; }
    img.currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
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
    const VkDeviceSize pedOutSize = static_cast<VkDeviceSize>(std::max<size_t>(dynamicRigs.pedestrianSkinnedVertices.size(), 1U)) * 32U; // OutputVertex = 2x vec4 = 32B
    const VkDeviceSize pedIbSize = static_cast<VkDeviceSize>(std::max<size_t>(dynamicRigs.pedestrianIndices.size(), 1U)) * sizeof(uint32_t);
    const VkDeviceSize lbSize = sizeof(LightUniformBufferGpu);

    if (!budget.tryAllocate(core::MemoryCategory::Geometry,
                            vbSize + ibSize + vehVbSize + vehIbSize + pedSrcSize + pedOutSize + pedIbSize + lbSize)) {
        return false;
    }

    const VkMemoryPropertyFlags hostFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (!createBufferResource(vbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, hostFlags, true, vertexBuffer_)) return false;
    std::memcpy(vertexBuffer_.mapped, cityData.vertices.data(), static_cast<size_t>(vbSize));

    if (!createBufferResource(ibSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, hostFlags, true, indexBuffer_)) return false;
    std::memcpy(indexBuffer_.mapped, cityData.indices.data(), static_cast<size_t>(ibSize));
    cityIndexCount_ = static_cast<uint32_t>(cityData.indices.size());

    // Dynamic Sports GT Vehicle Mesh
    if (!createBufferResource(vehVbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, hostFlags, true, vehicleVertexBuffer_)) return false;
    if (!dynamicRigs.vehicleVertices.empty()) {
        std::memcpy(vehicleVertexBuffer_.mapped, dynamicRigs.vehicleVertices.data(), static_cast<size_t>(vehVbSize));
    }
    if (!createBufferResource(vehIbSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, hostFlags, true, vehicleIndexBuffer_)) return false;
    if (!dynamicRigs.vehicleIndices.empty()) {
        std::memcpy(vehicleIndexBuffer_.mapped, dynamicRigs.vehicleIndices.data(), static_cast<size_t>(vehIbSize));
    }
    vehicleIndexCount_ = static_cast<uint32_t>(dynamicRigs.vehicleIndices.size());

    // GPU-Skinned Pedestrian Rig buffers (driven by skinning.comp) + template VB for instanced G-Buffer draw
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

    // City Lights UBO
    if (!createBufferResource(lbSize, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, true, lightBuffer_)) return false;
    LightUniformBufferGpu lightBlock{};
    cityLightCount_ = static_cast<uint32_t>(std::min<size_t>(cityData.lights.size(), 32U));
    for (uint32_t i = 0; i < cityLightCount_; ++i) {
        lightBlock.lights[i] = cityData.lights[i];
    }
    std::memcpy(lightBuffer_.mapped, &lightBlock, sizeof(lightBlock));

    // GPU Culling cluster bounds, indirect commands, draw count, and 256-bin exposure histogram
    ClusterBoundsGpu singleCityCluster{};
    singleCityCluster.sphereCenterRadius[0] = 0.0f;
    singleCityCluster.sphereCenterRadius[1] = 20.0f;
    singleCityCluster.sphereCenterRadius[2] = 0.0f;
    singleCityCluster.sphereCenterRadius[3] = 240.0f;
    singleCityCluster.indexCount = cityIndexCount_;
    singleCityCluster.firstIndex = 0U;
    singleCityCluster.vertexOffset = 0;
    const float maxVis = 900.0f;
    std::memcpy(&singleCityCluster.lodMaxDistancePacked, &maxVis, sizeof(float));

    if (!createBufferResource(sizeof(ClusterBoundsGpu) * 64U, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, hostFlags, true, cullClusterBuffer_)) return false;
    std::memcpy(cullClusterBuffer_.mapped, &singleCityCluster, sizeof(singleCityCluster));

    if (!createBufferResource(20U * 64U, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                              hostFlags, true, cullIndirectBuffer_)) return false;
    if (!createBufferResource(64U, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              hostFlags, true, cullCountBuffer_)) return false;
    if (!createBufferResource(256U * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              hostFlags, true, histogramBuffer_)) return false;
    std::memset(histogramBuffer_.mapped, 0, 256U * sizeof(uint32_t));

    // Unified compute parameters UBO (8 x 256-byte aligned slots)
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
    const uint64_t approxBytes = static_cast<uint64_t>(kCsmResolution) * kCsmResolution * 4ULL * kCsmCascadeCount;
    if (!budget.tryAllocate(core::MemoryCategory::RenderTargets, approxBytes)) {
        return false;
    }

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

    VkImageViewCreateInfo arrVi{};
    arrVi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    arrVi.image = csmImage_;
    arrVi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    arrVi.format = VK_FORMAT_D32_SFLOAT;
    arrVi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0U, 1U, 0U, kCsmCascadeCount};
    if (vkCreateImageView(device_, &arrVi, nullptr, &csmArrayView_) != VK_SUCCESS) return false;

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
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.pDepthStencilAttachment = &depthRef;

    std::array<VkSubpassDependency, 2> deps{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0U;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    deps[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0U;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkRenderPassCreateInfo rpci{};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 1U;
    rpci.pAttachments = &depthAtt;
    rpci.subpassCount = 1U;
    rpci.pSubpasses = &subpass;
    rpci.dependencyCount = static_cast<uint32_t>(deps.size());
    rpci.pDependencies = deps.data();
    if (vkCreateRenderPass(device_, &rpci, nullptr, &csmRenderPass_) != VK_SUCCESS) return false;

    for (uint32_t layer = 0U; layer < kCsmCascadeCount; ++layer) {
        VkImageViewCreateInfo lvi{};
        lvi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        lvi.image = csmImage_;
        lvi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        lvi.format = VK_FORMAT_D32_SFLOAT;
        lvi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0U, 1U, layer, 1U};
        if (vkCreateImageView(device_, &lvi, nullptr, &csmLayerViews_[layer]) != VK_SUCCESS) return false;

        VkFramebufferCreateInfo fbci{
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0U, csmRenderPass_,
            1U, &csmLayerViews_[layer], kCsmResolution, kCsmResolution, 1U
        };
        if (vkCreateFramebuffer(device_, &fbci, nullptr, &csmFramebuffers_[layer]) != VK_SUCCESS) return false;
    }

    VkShaderModule shadowVert = VK_NULL_HANDLE;
    if (!loadSpirvShaderModule("shaders/shadow_csm.vert.spv", shadowVert)) return false;

    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT, 0U, 64U};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 0U, nullptr, 1U, &pcr};
    if (vkCreatePipelineLayout(device_, &plci, nullptr, &csmPipelineLayout_) != VK_SUCCESS) {
        vkDestroyShaderModule(device_, shadowVert, nullptr);
        return false;
    }

    VkPipelineShaderStageCreateInfo stage{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U,
        VK_SHADER_STAGE_VERTEX_BIT, shadowVert, "main", nullptr
    };
    VkVertexInputBindingDescription vBind{0U, sizeof(world::CityVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription posAttr{0U, 0U, VK_FORMAT_R32G32B32_SFLOAT, offsetof(world::CityVertex, pos)};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0U, 1U, &vBind, 1U, &posAttr};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0U, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkViewport vp{0.0f, 0.0f, static_cast<float>(kCsmResolution), static_cast<float>(kCsmResolution), 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, {kCsmResolution, kCsmResolution}};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0U, 1U, &vp, 1U, &sc};

    VkPipelineRasterizationStateCreateInfo rast{};
    rast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rast.polygonMode = VK_POLYGON_MODE_FILL;
    rast.cullMode = VK_CULL_MODE_BACK_BIT;
    rast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rast.depthBiasEnable = VK_TRUE;
    rast.depthBiasConstantFactor = 1.75f;
    rast.depthBiasSlopeFactor = 2.25f;
    rast.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0U, VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 0.0f, nullptr, VK_FALSE, VK_FALSE};
    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = VK_TRUE;
    ds.depthWriteEnable = VK_TRUE;
    ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkGraphicsPipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.stageCount = 1U; pci.pStages = &stage;
    pci.pVertexInputState = &vi; pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vps; pci.pRasterizationState = &rast;
    pci.pMultisampleState = &ms; pci.pDepthStencilState = &ds;
    pci.layout = csmPipelineLayout_; pci.renderPass = csmRenderPass_; pci.subpass = 0U;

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
    // Set 0: Frame UBO (0), City Lights UBO (1), CSM UBO (2), CSM Shadow Array Sampler (3), Dynamic Instances SSBO (4)
    std::array<VkDescriptorSetLayoutBinding, 5> frameBindings{};
    frameBindings[0] = {0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[1] = {1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[2] = {2U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[3] = {3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[4] = {4U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo frameLci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(frameBindings.size()), frameBindings.data()
    };
    if (vkCreateDescriptorSetLayout(device_, &frameLci, nullptr, &frameDescSetLayout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayoutBinding, 4> inputBindings{};
    for (uint32_t i = 0; i < 4U; ++i) {
        inputBindings[i] = {i, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo inputLci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(inputBindings.size()), inputBindings.data()
    };
    if (vkCreateDescriptorSetLayout(device_, &inputLci, nullptr, &inputDescSetLayout_) != VK_SUCCESS) return false;

    // Post-process set: HdrScene (0), Bloom (1), Depth (2), GTAO (3), Reflection (4), FroxelFog 3D (5)
    std::array<VkDescriptorSetLayoutBinding, 6> postBindings{};
    for (uint32_t i = 0; i < 6U; ++i) {
        postBindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo postLci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(postBindings.size()), postBindings.data()
    };
    if (vkCreateDescriptorSetLayout(device_, &postLci, nullptr, &postDescSetLayout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorPoolSize, 4> poolSizes{{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kFramesInFlight * 4U},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kFramesInFlight + 8U},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 4U},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kFramesInFlight * 2U}
    }};
    VkDescriptorPoolCreateInfo dpci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0U,
        kFramesInFlight + 4U, static_cast<uint32_t>(poolSizes.size()), poolSizes.data()
    };
    if (vkCreateDescriptorPool(device_, &dpci, nullptr, &descriptorPool_) != VK_SUCCESS) return false;

    // Dedicated pool for all 12 Phase 3 compute passes + ping-pong variants
    std::array<VkDescriptorPoolSize, 4> compPoolSizes{{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 24U},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 48U},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 32U},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 24U}
    }};
    VkDescriptorPoolCreateInfo cdpci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        32U, static_cast<uint32_t>(compPoolSizes.size()), compPoolSizes.data()
    };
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

        std::array<VkWriteDescriptorSet, 5> writes{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 0U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &frameBi, nullptr};
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 1U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &lightBi, nullptr};
        writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 2U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &csmBi, nullptr};
        writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 3U, 0U, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &csmImg, nullptr, nullptr};
        writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 4U, 0U, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dynBi, nullptr};
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()), writes.data(), 0U, nullptr);
    }
    return true;
}

bool VulkanTbdrRenderer::loadOrCreatePipelineCache() {
    std::vector<char> initialData;
    if (!cacheDir_.empty()) {
        const std::string path = cacheDir_ + "/ryokuen_pso_v3.cache";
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
    const std::string tmpPath = cacheDir_ + "/ryokuen_pso_v3.cache.tmp";
    const std::string finalPath = cacheDir_ + "/ryokuen_pso_v3.cache";
    std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
    if (ofs.is_open()) {
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        ofs.flush();
        ofs.close();
        std::rename(tmpPath.c_str(), finalPath.c_str());
    }
}

bool VulkanTbdrRenderer::createRenderGraphImages() {
    const uint32_t w = swapchainExtent_.width;
    const uint32_t h = swapchainExtent_.height;
    const uint32_t halfW = std::max(w / 2U, 16U);
    const uint32_t halfH = std::max(h / 2U, 16U);
    const uint32_t quarterW = std::max(w / 4U, 8U);
    const uint32_t quarterH = std::max(h / 4U, 8U);

    // Compile declarative Phase 3 Render Graph DAG fail-closed before image creation
    core::RenderGraphSchedule initSched{};
    initSched.enableSelectiveRayQuery = caps_.enableOptionalRayQueryReflections;
    compiledGraph_ = buildRyokuenPhase3RenderGraph(w, h, initSched);
    if (!compiledGraph_.valid) {
        RYK_LOGE("RenderGraph DAG compilation failed: %s", compiledGraph_.diagnostic.c_str());
        return false;
    }

    const VkImageUsageFlags gbufTransient = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    const VkImageUsageFlags gbufSampled = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkImageUsageFlags storageSampled = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

    if (!createImageResource({w, h, 1U}, VK_FORMAT_R8G8B8A8_UNORM, gbufTransient, VK_IMAGE_ASPECT_COLOR_BIT, true, false, gbuf0_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_A2B10G10R10_UNORM_PACK32, gbufSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, gbuf1_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_B10G11R11_UFLOAT_PACK32, gbufTransient, VK_IMAGE_ASPECT_COLOR_BIT, true, false, gbuf2_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, false, false, velocityTex_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, false, false, depth_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, false, false, hdrScene_)) return false;

    if (!createImageResource({halfW, halfH, 1U}, VK_FORMAT_R32_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, hiZTex_)) return false;
    if (!createImageResource({halfW, halfH, 1U}, VK_FORMAT_R8_UNORM, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, gtaoTex_)) return false;
    if (!createImageResource({192U, 108U, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, skyLutTex_)) return false;
    if (!createImageResource({160U, 90U, 32U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, true, froxelFogTex_)) return false;
    if (!createImageResource({halfW, halfH, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, ssrOutTex_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, sgsrMdaTex_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R32_UINT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, sgsrYcocgTex_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, historyA_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, historyB_)) return false;
    if (!createImageResource({w, h, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, upscaledColor_)) return false;
    if (!createImageResource({halfW, halfH, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, bloomMip0_)) return false;
    if (!createImageResource({quarterW, quarterH, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, bloomMip1_)) return false;
    if (!createImageResource({halfW, halfH, 1U}, VK_FORMAT_R16G16B16A16_SFLOAT, storageSampled, VK_IMAGE_ASPECT_COLOR_BIT, false, false, bloomUpTex_)) return false;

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
    destroyImageResource(ssrOutTex_);
    destroyImageResource(froxelFogTex_);
    destroyImageResource(skyLutTex_);
    destroyImageResource(gtaoTex_);
    destroyImageResource(hiZTex_);
    destroyImageResource(hdrScene_);
    destroyImageResource(depth_);
    destroyImageResource(velocityTex_);
    destroyImageResource(gbuf2_);
    destroyImageResource(gbuf1_);
    destroyImageResource(gbuf0_);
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
    if (!buildComputePipeline("shaders/gpu_cull.comp.spv", {bUbo(0), bSsbo(1), bSsbo(2), bSsbo(3)}, 0U, gpuCullPipe_)) return false;
    if (!buildComputePipeline("shaders/sky_lut.comp.spv", {bUbo(0), bImg(1)}, 0U, skyLutPipe_)) return false;
    if (!buildComputePipeline("shaders/hiz_downsample.comp.spv", {bSamp(0), bImg(1)}, sizeof(HiZPushGpu), hiZPipe_)) return false;
    if (!buildComputePipeline("shaders/gtao_halfres.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bImg(3)}, 0U, gtaoPipe_)) return false;
    if (!buildComputePipeline("shaders/volumetric_fog.comp.spv", {bUbo(0), bUbo(1), bImg(2)}, 0U, froxelFogPipe_)) return false;
    if (!buildComputePipeline("shaders/ssr_stochastic.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bSamp(3), bImg(4)}, 0U, ssrPipe_)) return false;
    if (!buildComputePipeline("shaders/sgsr2_convert.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bSamp(3), bImg(4), bImg(5)}, 0U, sgsr2ConvertPipe_)) return false;
    if (!buildComputePipeline("shaders/sgsr2_upscale.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bSamp(3), bImg(4), bImg(5)}, 0U, sgsr2UpscalePipe_)) return false;
    if (!buildComputePipeline("shaders/taau_fallback.comp.spv", {bUbo(0), bSamp(1), bSamp(2), bSamp(3), bImg(4)}, 0U, taauPipe_)) return false;
    if (!buildComputePipeline("shaders/bloom_kawase.comp.spv", {bSamp(0), bImg(1)}, sizeof(BloomPushGpu), bloomPipe_)) return false;
    if (!buildComputePipeline("shaders/auto_exposure_hist.comp.spv", {bSamp(0), bSsbo(1)}, sizeof(HistPushGpu), autoExposurePipe_)) return false;

    // Extra descriptor sets for multi-pass bloom & temporal ping-pong
    auto allocExtra = [&](VkDescriptorSetLayout layout, VkDescriptorSet& dst) -> bool {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, computeDescPool_, 1U, &layout};
        return vkAllocateDescriptorSets(device_, &ai, &dst) == VK_SUCCESS;
    };
    if (!allocExtra(bloomPipe_.descLayout, bloomDown1DescSet_)) return false;
    if (!allocExtra(bloomPipe_.descLayout, bloomUpDescSet_)) return false;
    if (!allocExtra(sgsr2UpscalePipe_.descLayout, sgsr2UpscaleAltDescSet_)) return false;
    if (!allocExtra(taauPipe_.descLayout, taauAltDescSet_)) return false;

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
    freeExtra(taauAltDescSet_);
    freeExtra(sgsr2UpscaleAltDescSet_);
    freeExtra(bloomUpDescSet_);
    freeExtra(bloomDown1DescSet_);
    destroyComputePipeline(autoExposurePipe_);
    destroyComputePipeline(bloomPipe_);
    destroyComputePipeline(taauPipe_);
    destroyComputePipeline(sgsr2UpscalePipe_);
    destroyComputePipeline(sgsr2ConvertPipe_);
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

    // 1. Skinning
    VkDescriptorBufferInfo skinIn{pedSrcSkinnedBuffer_.buffer, 0U, pedSrcSkinnedBuffer_.size};
    VkDescriptorBufferInfo skinBones{pedBoneBuffers_[0].buffer, 0U, pedBoneBuffers_[0].size};
    VkDescriptorBufferInfo skinOut{pedSkinnedOutBuffer_.buffer, 0U, pedSkinnedOutBuffer_.size};
    std::array<VkWriteDescriptorSet, 3> skinW{
        writeBuf(skinningPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &skinIn),
        writeBuf(skinningPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &skinBones),
        writeBuf(skinningPipe_.descSet, 2U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &skinOut)
    };
    vkUpdateDescriptorSets(device_, 3U, skinW.data(), 0U, nullptr);

    // 2. GPU Cull
    VkDescriptorBufferInfo cullUbo{computeParamsUbo_.buffer, 0U * kComputeSlotStride, sizeof(CullUniformsGpu)};
    VkDescriptorBufferInfo cullClusters{cullClusterBuffer_.buffer, 0U, cullClusterBuffer_.size};
    VkDescriptorBufferInfo cullInd{cullIndirectBuffer_.buffer, 0U, cullIndirectBuffer_.size};
    VkDescriptorBufferInfo cullCnt{cullCountBuffer_.buffer, 0U, cullCountBuffer_.size};
    std::array<VkWriteDescriptorSet, 4> cullW{
        writeBuf(gpuCullPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &cullUbo),
        writeBuf(gpuCullPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &cullClusters),
        writeBuf(gpuCullPipe_.descSet, 2U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &cullInd),
        writeBuf(gpuCullPipe_.descSet, 3U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &cullCnt)
    };
    vkUpdateDescriptorSets(device_, 4U, cullW.data(), 0U, nullptr);

    // 3. Sky LUT
    VkDescriptorBufferInfo skyUbo{computeParamsUbo_.buffer, 1U * kComputeSlotStride, sizeof(SkyLutUniformsGpu)};
    VkDescriptorImageInfo skyImg{VK_NULL_HANDLE, skyLutTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 2> skyW{
        writeBuf(skyLutPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &skyUbo),
        writeImg(skyLutPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &skyImg)
    };
    vkUpdateDescriptorSets(device_, 2U, skyW.data(), 0U, nullptr);

    // 4. Hi-Z Downsample
    VkDescriptorImageInfo depthRo{nearestClampSampler_, depth_.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo hiZOut{VK_NULL_HANDLE, hiZTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 2> hizW{
        writeImg(hiZPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depthRo),
        writeImg(hiZPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &hiZOut)
    };
    vkUpdateDescriptorSets(device_, 2U, hizW.data(), 0U, nullptr);

    // 5. Half-Res GTAO
    VkDescriptorBufferInfo gtaoUbo{computeParamsUbo_.buffer, 2U * kComputeSlotStride, sizeof(GtaoUniformsGpu)};
    VkDescriptorImageInfo gbuf1Ro{nearestClampSampler_, gbuf1_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo gtaoOut{VK_NULL_HANDLE, gtaoTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 4> gtaoW{
        writeBuf(gtaoPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &gtaoUbo),
        writeImg(gtaoPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depthRo),
        writeImg(gtaoPipe_.descSet, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &gbuf1Ro),
        writeImg(gtaoPipe_.descSet, 3U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &gtaoOut)
    };
    vkUpdateDescriptorSets(device_, 4U, gtaoW.data(), 0U, nullptr);

    // 6. Volumetric Froxel Fog
    VkDescriptorBufferInfo froxUbo{computeParamsUbo_.buffer, 3U * kComputeSlotStride, sizeof(FroxelUniformsGpu)};
    VkDescriptorBufferInfo lightBi{lightBuffer_.buffer, 0U, sizeof(LightUniformBufferGpu)};
    VkDescriptorImageInfo froxOut{VK_NULL_HANDLE, froxelFogTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 3> froxW{
        writeBuf(froxelFogPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &froxUbo),
        writeBuf(froxelFogPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &lightBi),
        writeImg(froxelFogPipe_.descSet, 2U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &froxOut)
    };
    vkUpdateDescriptorSets(device_, 3U, froxW.data(), 0U, nullptr);

    // 7. Stochastic SSR
    VkDescriptorBufferInfo ssrUbo{computeParamsUbo_.buffer, 4U * kComputeSlotStride, sizeof(SsrUniformsGpu)};
    VkDescriptorImageInfo hdrRo{linearClampSampler_, hdrScene_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo hiZRo{nearestClampSampler_, hiZTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo ssrOut{VK_NULL_HANDLE, ssrOutTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 5> ssrW{
        writeBuf(ssrPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &ssrUbo),
        writeImg(ssrPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hdrRo),
        writeImg(ssrPipe_.descSet, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hiZRo),
        writeImg(ssrPipe_.descSet, 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &gbuf1Ro),
        writeImg(ssrPipe_.descSet, 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ssrOut)
    };
    vkUpdateDescriptorSets(device_, 5U, ssrW.data(), 0U, nullptr);

    // 8. SGSR 2.0 Convert & Upscale (ping-pong A/B)
    VkDescriptorBufferInfo sgsrUbo{computeParamsUbo_.buffer, 5U * kComputeSlotStride, sizeof(Sgsr2UniformsGpu)};
    VkDescriptorImageInfo velRo{nearestClampSampler_, velocityTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo mdaOut{VK_NULL_HANDLE, sgsrMdaTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ycocgOut{VK_NULL_HANDLE, sgsrYcocgTex_.view, VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkWriteDescriptorSet, 6> scW{
        writeBuf(sgsr2ConvertPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &sgsrUbo),
        writeImg(sgsr2ConvertPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hdrRo),
        writeImg(sgsr2ConvertPipe_.descSet, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depthRo),
        writeImg(sgsr2ConvertPipe_.descSet, 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &velRo),
        writeImg(sgsr2ConvertPipe_.descSet, 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &mdaOut),
        writeImg(sgsr2ConvertPipe_.descSet, 5U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ycocgOut)
    };
    vkUpdateDescriptorSets(device_, 6U, scW.data(), 0U, nullptr);

    VkDescriptorImageInfo mdaRo{linearClampSampler_, sgsrMdaTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo ycocgRo{nearestClampSampler_, sgsrYcocgTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo histARo{linearClampSampler_, historyA_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo histBRo{linearClampSampler_, historyB_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo histAOut{VK_NULL_HANDLE, historyA_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo histBOut{VK_NULL_HANDLE, historyB_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo upOut{VK_NULL_HANDLE, upscaledColor_.view, VK_IMAGE_LAYOUT_GENERAL};

    std::array<VkWriteDescriptorSet, 6> suW0{
        writeBuf(sgsr2UpscalePipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &sgsrUbo),
        writeImg(sgsr2UpscalePipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &histARo),
        writeImg(sgsr2UpscalePipe_.descSet, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mdaRo),
        writeImg(sgsr2UpscalePipe_.descSet, 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ycocgRo),
        writeImg(sgsr2UpscalePipe_.descSet, 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &upOut),
        writeImg(sgsr2UpscalePipe_.descSet, 5U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &histBOut)
    };
    vkUpdateDescriptorSets(device_, 6U, suW0.data(), 0U, nullptr);

    std::array<VkWriteDescriptorSet, 6> suW1{
        writeBuf(sgsr2UpscaleAltDescSet_, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &sgsrUbo),
        writeImg(sgsr2UpscaleAltDescSet_, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &histBRo),
        writeImg(sgsr2UpscaleAltDescSet_, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mdaRo),
        writeImg(sgsr2UpscaleAltDescSet_, 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ycocgRo),
        writeImg(sgsr2UpscaleAltDescSet_, 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &upOut),
        writeImg(sgsr2UpscaleAltDescSet_, 5U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &histAOut)
    };
    vkUpdateDescriptorSets(device_, 6U, suW1.data(), 0U, nullptr);

    // 9. TAAU Fallback (ping-pong A/B)
    VkDescriptorBufferInfo taauUbo{computeParamsUbo_.buffer, 6U * kComputeSlotStride, sizeof(TaauUniformsGpu)};
    std::array<VkWriteDescriptorSet, 5> taW0{
        writeBuf(taauPipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &taauUbo),
        writeImg(taauPipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hdrRo),
        writeImg(taauPipe_.descSet, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &histARo),
        writeImg(taauPipe_.descSet, 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &velRo),
        writeImg(taauPipe_.descSet, 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &histBOut)
    };
    vkUpdateDescriptorSets(device_, 5U, taW0.data(), 0U, nullptr);

    std::array<VkWriteDescriptorSet, 5> taW1{
        writeBuf(taauAltDescSet_, 0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &taauUbo),
        writeImg(taauAltDescSet_, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hdrRo),
        writeImg(taauAltDescSet_, 2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &histBRo),
        writeImg(taauAltDescSet_, 3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &velRo),
        writeImg(taauAltDescSet_, 4U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &histAOut)
    };
    vkUpdateDescriptorSets(device_, 5U, taW1.data(), 0U, nullptr);

    // 10. Dual-Kawase Bloom (Down0: upscaled -> mip0, Down1: mip0 -> mip1, Up: mip1 -> bloomUp)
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

    // 11. 256-Bin Log-Luminance Auto-Exposure Histogram
    VkDescriptorBufferInfo histBi{histogramBuffer_.buffer, 0U, histogramBuffer_.size};
    std::array<VkWriteDescriptorSet, 2> aeW{
        writeImg(autoExposurePipe_.descSet, 0U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &upRo),
        writeBuf(autoExposurePipe_.descSet, 1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &histBi)
    };
    vkUpdateDescriptorSets(device_, 2U, aeW.data(), 0U, nullptr);
}

void VulkanTbdrRenderer::updateSubpassInputDescriptors() {
    const std::array<VkImageView, 4> views{gbuf0_.view, gbuf1_.view, gbuf2_.view, depth_.view};
    const std::array<VkImageLayout, 4> layouts{
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
    };
    std::array<VkDescriptorImageInfo, 4> imgInfos{};
    std::array<VkWriteDescriptorSet, 4> writes{};
    for (uint32_t i = 0; i < 4U; ++i) {
        imgInfos[i] = {VK_NULL_HANDLE, views[i], layouts[i]};
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, inputDescSet_, i, 0U, 1U, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &imgInfos[i], nullptr, nullptr};
    }
    vkUpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()), writes.data(), 0U, nullptr);
}

void VulkanTbdrRenderer::updatePostDescriptorSet(bool useSgsr2, bool useHistoryB) {
    VkImageView sceneView = useSgsr2 ? upscaledColor_.view : (useHistoryB ? historyB_.view : historyA_.view);
    std::array<VkDescriptorImageInfo, 6> infos{{
        {linearClampSampler_, sceneView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {linearClampSampler_, bloomUpTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {nearestClampSampler_, depth_.view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL},
        {linearClampSampler_, gtaoTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {linearClampSampler_, ssrOutTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {linearClampSampler_, froxelFogTex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
    }};
    std::array<VkWriteDescriptorSet, 6> writes{};
    for (uint32_t i = 0; i < 6U; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, postDescSet_, i, 0U, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[i], nullptr, nullptr};
    }
    vkUpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()), writes.data(), 0U, nullptr);
}

bool VulkanTbdrRenderer::createRenderPasses() {
    // 1. TBDR 2-Subpass Render Pass -> writes linear HDRScene (att0) + stores Gbuf1, Velocity, Depth for compute graph
    std::array<VkAttachmentDescription, 6> atts{};
    // 0: HdrScene (Subpass 1 output -> SHADER_READ_ONLY_OPTIMAL)
    atts[0].format = hdrScene_.format;
    atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    // 1..3: Gbuf0 (transient), Gbuf1 (stored for GTAO/SSR), Gbuf2 (transient)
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

    // 4: Velocity R16G16_SFLOAT (stored for SGSR2/TAAU)
    atts[4].format = velocityTex_.format;
    atts[4].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[4].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[4].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[4].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[4].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[4].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[4].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    // 5: Depth D32_SFLOAT Reverse-Z (stored for Hi-Z / GTAO / SSR / SGSR2 / DoF)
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
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0U;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0U;
    deps[1].dstSubpass = 1U;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
    deps[1].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

    deps[2].srcSubpass = 1U;
    deps[2].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[2].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[2].dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[2].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[2].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkRenderPassCreateInfo rpci{
        VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0U,
        static_cast<uint32_t>(atts.size()), atts.data(),
        static_cast<uint32_t>(subpasses.size()), subpasses.data(),
        static_cast<uint32_t>(deps.size()), deps.data()
    };
    if (vkCreateRenderPass(device_, &rpci, nullptr, &tbdrRenderPass_) != VK_SUCCESS) return false;

    // 2. Final Post-Process Swapchain Render Pass (AgX + CAS + DoF + Bloom + HDR10 PQ -> PRESENT_SRC_KHR)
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

    VkSubpassDependency postDep{};
    postDep.srcSubpass = VK_SUBPASS_EXTERNAL;
    postDep.dstSubpass = 0U;
    postDep.srcStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    postDep.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    postDep.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    postDep.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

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

bool VulkanTbdrRenderer::loadSpirvShaderModule(const char* assetPath, VkShaderModule& outModule) const {
    std::vector<std::byte> bytes;
    if (!loadVerifiedAssetBytes(assetPath, bytes)) {
        return false;
    }
    if (bytes.size() <= 16U || bytes.size() > kMaxShaderBytes || (bytes.size() % 4U) != 0U) {
        return false;
    }
    std::vector<uint32_t> code(bytes.size() / 4U);
    std::memcpy(code.data(), bytes.data(), bytes.size());
    if (code[0] != kSpirvMagic) {
        return false;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0U, bytes.size(), code.data()};
    return vkCreateShaderModule(device_, &smci, nullptr, &outModule) == VK_SUCCESS;
}

bool VulkanTbdrRenderer::createGraphicsPipelines() {
    VkShaderModule gVert = VK_NULL_HANDLE, dVert = VK_NULL_HANDLE, gFrag = VK_NULL_HANDLE;
    VkShaderModule lVert = VK_NULL_HANDLE, lFrag = VK_NULL_HANDLE;
    VkShaderModule pVert = VK_NULL_HANDLE, pFrag = VK_NULL_HANDLE;

    auto cleanup = [&]() {
        if (gVert) vkDestroyShaderModule(device_, gVert, nullptr);
        if (dVert) vkDestroyShaderModule(device_, dVert, nullptr);
        if (gFrag) vkDestroyShaderModule(device_, gFrag, nullptr);
        if (lVert) vkDestroyShaderModule(device_, lVert, nullptr);
        if (lFrag) vkDestroyShaderModule(device_, lFrag, nullptr);
        if (pVert) vkDestroyShaderModule(device_, pVert, nullptr);
        if (pFrag) vkDestroyShaderModule(device_, pFrag, nullptr);
    };

    if (!loadSpirvShaderModule("shaders/gbuffer_city.vert.spv", gVert) ||
        !loadSpirvShaderModule("shaders/dynamic_entity.vert.spv", dVert) ||
        !loadSpirvShaderModule("shaders/gbuffer_city.frag.spv", gFrag) ||
        !loadSpirvShaderModule("shaders/deferred_lighting.vert.spv", lVert) ||
        !loadSpirvShaderModule("shaders/deferred_lighting.frag.spv", lFrag) ||
        !loadSpirvShaderModule("shaders/post_agx_hdr.vert.spv", pVert) ||
        !loadSpirvShaderModule("shaders/post_agx_hdr.frag.spv", pFrag)) {
        cleanup();
        return false;
    }

    VkPipelineLayoutCreateInfo gPlci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 1U, &frameDescSetLayout_, 0U, nullptr};
    if (vkCreatePipelineLayout(device_, &gPlci, nullptr, &gbufferPipelineLayout_) != VK_SUCCESS) { cleanup(); return false; }

    std::array<VkDescriptorSetLayout, 2> lLayouts{frameDescSetLayout_, inputDescSetLayout_};
    VkPipelineLayoutCreateInfo lPlci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 2U, lLayouts.data(), 0U, nullptr};
    if (vkCreatePipelineLayout(device_, &lPlci, nullptr, &lightingPipelineLayout_) != VK_SUCCESS) { cleanup(); return false; }

    VkPushConstantRange postPcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0U, sizeof(PostPushGpu)};
    VkPipelineLayoutCreateInfo pPlci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 1U, &postDescSetLayout_, 1U, &postPcr};
    if (vkCreatePipelineLayout(device_, &pPlci, nullptr, &postPipelineLayout_) != VK_SUCCESS) { cleanup(); return false; }

    std::array<VkDynamicState, 2> dynStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynCi{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0U, 2U, dynStates.data()};
    VkPipelineViewportStateCreateInfo vpCi{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0U, 1U, nullptr, 1U, nullptr};
    VkPipelineMultisampleStateCreateInfo msCi{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0U, VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 0.0f, nullptr, VK_FALSE, VK_FALSE};
    VkPipelineInputAssemblyStateCreateInfo iaCi{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0U, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};

    // Subpass 0: Static City G-Buffer + Motion Vector (4 color attachments)
    std::array<VkPipelineShaderStageCreateInfo, 2> gStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, gVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, gFrag, "main", nullptr}
    }};
    VkVertexInputBindingDescription vBind{0U, sizeof(world::CityVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    std::array<VkVertexInputAttributeDescription, 5> vAttrs{{
        {0U, 0U, VK_FORMAT_R32G32B32_SFLOAT, offsetof(world::CityVertex, pos)},
        {1U, 0U, VK_FORMAT_R32G32B32_SFLOAT, offsetof(world::CityVertex, normal)},
        {2U, 0U, VK_FORMAT_R32G32_SFLOAT, offsetof(world::CityVertex, uv)},
        {3U, 0U, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(world::CityVertex, baseColor)},
        {4U, 0U, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(world::CityVertex, materialParams)}
    }};
    VkPipelineVertexInputStateCreateInfo gVi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0U, 1U, &vBind, 5U, vAttrs.data()};
    VkPipelineRasterizationStateCreateInfo gRast{};
    gRast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    gRast.polygonMode = VK_POLYGON_MODE_FILL;
    gRast.cullMode = VK_CULL_MODE_BACK_BIT;
    gRast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    gRast.lineWidth = 1.0f;

    VkPipelineDepthStencilStateCreateInfo gDepth{};
    gDepth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    gDepth.depthTestEnable = VK_TRUE;
    gDepth.depthWriteEnable = VK_TRUE;
    gDepth.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;

    std::array<VkPipelineColorBlendAttachmentState, 4> gBlendAtts{};
    for (auto& a : gBlendAtts) a.colorWriteMask = 0x0FU;
    VkPipelineColorBlendStateCreateInfo gBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0U, VK_FALSE, VK_LOGIC_OP_COPY, 4U, gBlendAtts.data(), {0, 0, 0, 0}};

    VkGraphicsPipelineCreateInfo gPci{};
    gPci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gPci.stageCount = 2U; gPci.pStages = gStages.data();
    gPci.pVertexInputState = &gVi; gPci.pInputAssemblyState = &iaCi;
    gPci.pViewportState = &vpCi; gPci.pRasterizationState = &gRast;
    gPci.pMultisampleState = &msCi; gPci.pDepthStencilState = &gDepth;
    gPci.pColorBlendState = &gBlend; gPci.pDynamicState = &dynCi;
    gPci.layout = gbufferPipelineLayout_; gPci.renderPass = tbdrRenderPass_; gPci.subpass = 0U;
    if (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &gPci, nullptr, &gbufferPipeline_) != VK_SUCCESS) { cleanup(); return false; }

    // Subpass 0: Instanced Dynamic Entity Pipeline (Vehicles + Crowd with per-object motion vectors)
    std::array<VkPipelineShaderStageCreateInfo, 2> dStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, dVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, gFrag, "main", nullptr}
    }};
    gPci.pStages = dStages.data();
    if (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &gPci, nullptr, &dynamicEntityPipeline_) != VK_SUCCESS) { cleanup(); return false; }

    // Fullscreen shared states
    VkPipelineVertexInputStateCreateInfo fsVi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0U, 0U, nullptr, 0U, nullptr};
    VkPipelineRasterizationStateCreateInfo fsRast{};
    fsRast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    fsRast.polygonMode = VK_POLYGON_MODE_FILL;
    fsRast.cullMode = VK_CULL_MODE_NONE;
    fsRast.lineWidth = 1.0f;
    VkPipelineDepthStencilStateCreateInfo fsDepth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, nullptr, 0U, VK_FALSE, VK_FALSE, VK_COMPARE_OP_ALWAYS, VK_FALSE, VK_FALSE, {}, {}, 0.0f, 1.0f};
    VkPipelineColorBlendAttachmentState fsBlendAtt{};
    fsBlendAtt.colorWriteMask = 0x0FU;
    VkPipelineColorBlendStateCreateInfo fsBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0U, VK_FALSE, VK_LOGIC_OP_COPY, 1U, &fsBlendAtt, {0, 0, 0, 0}};

    // Subpass 1: Tile-Local Deferred PBR -> Linear RGBA16F
    std::array<VkPipelineShaderStageCreateInfo, 2> lStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, lVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, lFrag, "main", nullptr}
    }};
    VkGraphicsPipelineCreateInfo lPci{};
    lPci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    lPci.stageCount = 2U; lPci.pStages = lStages.data();
    lPci.pVertexInputState = &fsVi; lPci.pInputAssemblyState = &iaCi;
    lPci.pViewportState = &vpCi; lPci.pRasterizationState = &fsRast;
    lPci.pMultisampleState = &msCi; lPci.pDepthStencilState = &fsDepth;
    lPci.pColorBlendState = &fsBlend; lPci.pDynamicState = &dynCi;
    lPci.layout = lightingPipelineLayout_; lPci.renderPass = tbdrRenderPass_; lPci.subpass = 1U;
    if (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &lPci, nullptr, &lightingPipeline_) != VK_SUCCESS) { cleanup(); return false; }

    // Final Swapchain Pass: Post AgX HDR10 + GTAO + Reflections + Froxel Fog + Dual-Kawase Bloom + DoF + CAS
    std::array<VkPipelineShaderStageCreateInfo, 2> pStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, pVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, pFrag, "main", nullptr}
    }};
    VkGraphicsPipelineCreateInfo pPci = lPci;
    pPci.pStages = pStages.data();
    pPci.layout = postPipelineLayout_;
    pPci.renderPass = postRenderPass_;
    pPci.subpass = 0U;
    const bool ok = (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &pPci, nullptr, &postPipeline_) == VK_SUCCESS);
    cleanup();
    return ok;
}

bool VulkanTbdrRenderer::createSwapchainResources() {
    VkSurfaceCapabilitiesKHR surfCaps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice_, surface_, &surfCaps) != VK_SUCCESS) return false;
    if (surfCaps.currentExtent.width == 0U || surfCaps.currentExtent.height == 0U) return false;
    swapchainExtent_ = surfCaps.currentExtent;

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
    if (surfCaps.maxImageCount > 0U && imageCount > surfCaps.maxImageCount) {
        imageCount = surfCaps.maxImageCount;
    }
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
    sci.preTransform = surfCaps.currentTransform;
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
    updatePostDescriptorSet(true, true);
    return true;
}

void VulkanTbdrRenderer::destroySwapchainResources() {
    destroyComputePipelines();
    if (postPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, postPipeline_, nullptr); postPipeline_ = VK_NULL_HANDLE; }
    if (postPipelineLayout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, postPipelineLayout_, nullptr); postPipelineLayout_ = VK_NULL_HANDLE; }
    if (lightingPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, lightingPipeline_, nullptr); lightingPipeline_ = VK_NULL_HANDLE; }
    if (lightingPipelineLayout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, lightingPipelineLayout_, nullptr); lightingPipelineLayout_ = VK_NULL_HANDLE; }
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
                                         VkAccessFlags dstAccess) const {
    if (img.image == VK_NULL_HANDLE) return;
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = img.currentLayout;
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

    const float aspect = static_cast<float>(w) / static_cast<float>(std::max(h, 1U));
    const float farClip = std::clamp(thermalState.atmosphere.farVisibilityMeters, 180.0f, 900.0f);
    const math::Mat4 proj = math::perspectiveReverseZ(70.0f * math::kDegToRad, aspect, 0.12f, farClip);
    math::Mat4 invProj{};
    math::invert(proj, invProj);
    const math::Mat4 vp = math::multiply(proj, view);
    math::Mat4 invVp{};
    math::invert(vp, invVp);
    const math::Mat4 clipToPrevClip = math::multiply(prevViewProj_, invVp);

    const math::Vec3 sunDir = math::sunDirectionFromTime(timeOfDayHours);
    const math::Vec2 jitter = math::haltonJitter(totalFrameCounter_, w, h);

    // 1. Upload CSM, Frame, Dynamic Instance, Bone Palette & Compute Uniforms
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
    ubo.weatherParams[0] = timeOfDayHours;
    ubo.weatherParams[1] = rainWetness;
    ubo.weatherParams[2] = fogDensity;
    ubo.weatherParams[3] = exposureEv;
    ubo.screenParams[0] = static_cast<float>(w);
    ubo.screenParams[1] = static_cast<float>(h);
    ubo.screenParams[2] = rgSchedule.effectiveDrsScale;
    ubo.screenParams[3] = caps_.enableHdr10PqOutput ? 1.0f : 0.0f;
    ubo.jitterParams[0] = jitter.x * 0.25f; ubo.jitterParams[1] = jitter.y * 0.25f;
    ubo.jitterParams[2] = prevJitter_.x; ubo.jitterParams[3] = prevJitter_.y;
    ubo.audioReactiveParams[0] = audioReactive.rainImpactEnergy;
    ubo.audioReactiveParams[1] = audioReactive.lowFreqRumbleEnergy;
    ubo.audioReactiveParams[2] = audioReactive.engineHarmonicEnergy;
    ubo.audioReactiveParams[3] = thermalState.atmosphere.fogDensityFloor;
    ubo.activeLightCount = std::min(cityLightCount_, thermalState.maxDynamicLights);
    ubo.qualityFlags = static_cast<uint32_t>(thermalState.tier) | 0x100U; // Bit 0x100: linear HDR RenderGraph path
    ubo.frameIndex = totalFrameCounter_;
    std::memcpy(frameUniformBuffers_[currentFrame_].mapped, &ubo, sizeof(ubo));

    // Upload dynamic vehicle & pedestrian instance transforms + bone palettes
    const auto& vehInsts = dynamicScene.vehicleInstances();
    const auto& pedInsts = dynamicScene.pedestrianInstances();
    const uint32_t vehCount = static_cast<uint32_t>(std::min<size_t>(vehInsts.size(), world::kMaxDynamicVehicles));
    const uint32_t pedCount = static_cast<uint32_t>(std::min<size_t>(pedInsts.size(), world::kMaxDynamicPedestrians));
    auto* instDst = static_cast<world::DynamicInstanceGpu*>(dynamicInstanceBuffers_[currentFrame_].mapped);
    if (vehCount > 0U) {
        std::memcpy(instDst, vehInsts.data(), static_cast<size_t>(vehCount) * sizeof(world::DynamicInstanceGpu));
    }
    if (pedCount > 0U) {
        std::memcpy(instDst + vehCount, pedInsts.data(), static_cast<size_t>(pedCount) * sizeof(world::DynamicInstanceGpu));
    }
    const auto& bones = dynamicScene.pedestrianBoneMatrices();
    if (!bones.empty()) {
        const size_t maxBones = static_cast<size_t>(world::kMaxDynamicPedestrians) * world::kBonesPerPedestrian;
        const size_t copyBones = std::min(bones.size(), maxBones);
        std::memcpy(pedBoneBuffers_[0].mapped, bones.data(), copyBones * 64U);
    }

    // Populate all 7 Compute UBO slots in computeParamsUbo_
    auto* compBase = static_cast<uint8_t*>(computeParamsUbo_.mapped);
    CullUniformsGpu cullU{};
    for (int p = 0; p < 6; ++p) { cullU.frustumPlanes[p][3] = 1000.0f; }
    cullU.cameraPosLodBias[0] = cameraPos.x; cullU.cameraPosLodBias[1] = cameraPos.y;
    cullU.cameraPosLodBias[2] = cameraPos.z; cullU.cameraPosLodBias[3] = thermalState.lodDistanceScale;
    cullU.clusterCount = 1U;
    std::memcpy(compBase + 0U * kComputeSlotStride, &cullU, sizeof(cullU));

    SkyLutUniformsGpu skyU{};
    skyU.sunDirTurbidity[0] = sunDir.x; skyU.sunDirTurbidity[1] = sunDir.y;
    skyU.sunDirTurbidity[2] = sunDir.z; skyU.sunDirTurbidity[3] = 2.2f + rainWetness * 2.5f;
    skyU.weatherParams[0] = rainWetness; skyU.weatherParams[1] = fogDensity; skyU.weatherParams[2] = elapsedSeconds;
    skyU.lutSize[0] = skyLutTex_.extent.width; skyU.lutSize[1] = skyLutTex_.extent.height;
    std::memcpy(compBase + 1U * kComputeSlotStride, &skyU, sizeof(skyU));

    GtaoUniformsGpu gtaoU{};
    std::memcpy(gtaoU.proj, proj.m.data(), 64U);
    std::memcpy(gtaoU.invProj, invProj.m.data(), 64U);
    gtaoU.resolutionParams[0] = static_cast<float>(halfW);
    gtaoU.resolutionParams[1] = static_cast<float>(halfH);
    gtaoU.resolutionParams[2] = 1.0f / static_cast<float>(halfW);
    gtaoU.resolutionParams[3] = 1.0f / static_cast<float>(halfH);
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
    froxU.gridDimsLights[0] = froxelFogTex_.extent.width;
    froxU.gridDimsLights[1] = froxelFogTex_.extent.height;
    froxU.gridDimsLights[2] = froxelFogTex_.extent.depth;
    froxU.gridDimsLights[3] = ubo.activeLightCount;
    std::memcpy(compBase + 3U * kComputeSlotStride, &froxU, sizeof(froxU));

    SsrUniformsGpu ssrU{};
    std::memcpy(ssrU.viewProj, vp.m.data(), 64U);
    std::memcpy(ssrU.invViewProj, invVp.m.data(), 64U);
    ssrU.cameraPosFrame[0] = cameraPos.x; ssrU.cameraPosFrame[1] = cameraPos.y;
    ssrU.cameraPosFrame[2] = cameraPos.z; ssrU.cameraPosFrame[3] = static_cast<float>(totalFrameCounter_ & 255U);
    ssrU.resRoughness[0] = static_cast<float>(halfW);
    ssrU.resRoughness[1] = static_cast<float>(halfH);
    ssrU.resRoughness[2] = 0.36f;
    ssrU.resRoughness[3] = 0.045f;
    std::memcpy(compBase + 4U * kComputeSlotStride, &ssrU, sizeof(ssrU));

    Sgsr2UniformsGpu sgsrU{};
    sgsrU.renderSize[0] = w; sgsrU.renderSize[1] = h;
    sgsrU.displaySize[0] = w; sgsrU.displaySize[1] = h;
    sgsrU.renderSizeRcp[0] = 1.0f / static_cast<float>(w); sgsrU.renderSizeRcp[1] = 1.0f / static_cast<float>(h);
    sgsrU.displaySizeRcp[0] = sgsrU.renderSizeRcp[0]; sgsrU.displaySizeRcp[1] = sgsrU.renderSizeRcp[1];
    sgsrU.jitterOffset[0] = jitter.x * 0.25f; sgsrU.jitterOffset[1] = jitter.y * 0.25f;
    std::memcpy(sgsrU.clipToPrevClip, clipToPrevClip.m.data(), 64U);
    sgsrU.preExposure = 1.0f;
    sgsrU.cameraFovAngleHor = 70.0f * math::kDegToRad * aspect;
    sgsrU.cameraNear = 0.12f;
    sgsrU.minLerpContribution = 0.08f;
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
    updatePostDescriptorSet(rgSchedule.useSgsr2Upscaler, pingPongB);

    // 2. Record Command Buffer following the compiled Phase 3 Render Graph DAG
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

    // [RG Stage 1] Pre-Geometry Compute: GPU Skinning + GPU Frustum/LOD Cull + Sky-View LUT
    if (rgSchedule.enableSkinning && pedVertexCount_ > 0U && pedCount > 0U) {
        SkinPushGpu sp{pedVertexCount_, 0U, 0U, world::kBonesPerPedestrian};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skinningPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skinningPipe_.pipelineLayout, 0U, 1U, &skinningPipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, skinningPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(sp), &sp);
        vkCmdDispatch(cmd, divUp(pedVertexCount_, 64U), 1U, 1U);
        ++drawCalls;
    }
    if (rgSchedule.enableGpuCull) {
        vkCmdFillBuffer(cmd, cullCountBuffer_.buffer, 0U, 4U, 0U);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpuCullPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gpuCullPipe_.pipelineLayout, 0U, 1U, &gpuCullPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, 1U, 1U, 1U);
        ++drawCalls;
    }
    if (rgSchedule.enableSkyLut && ((totalFrameCounter_ % 2U) == 0U || totalFrameCounter_ == 0U)) {
        transitionImage(cmd, skyLutTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyLutPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyLutPipe_.pipelineLayout, 0U, 1U, &skyLutPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(skyLutTex_.extent.width, 8U), divUp(skyLutTex_.extent.height, 8U), 1U);
        transitionImage(cmd, skyLutTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    // [RG Stage 2] 4-Cascade Stabilized Directional Shadow Maps
    if (rgSchedule.enableCsm) {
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
            vkCmdEndRenderPass(cmd);
            ++drawCalls;
        }
    }

    // [RG Stage 3] On-Chip TBDR 2-Subpass Deferred PBR + Motion Vectors + Dynamic Vehicles -> Linear HDRScene
    std::array<VkClearValue, 6> clears{};
    clears[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    clears[1].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    clears[2].color = {{0.5f, 0.5f, 1.0f, 0.0f}};
    clears[3].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    clears[4].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    clears[5].depthStencil = {0.0f, 0U};

    VkRenderPassBeginInfo tbdrRpbi{
        VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, tbdrRenderPass_,
        tbdrFramebuffer_, {{0, 0}, swapchainExtent_}, static_cast<uint32_t>(clears.size()), clears.data()
    };
    vkCmdBeginRenderPass(cmd, &tbdrRpbi, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, swapchainExtent_};
    vkCmdSetViewport(cmd, 0U, 1U, &viewport);
    vkCmdSetScissor(cmd, 0U, 1U, &scissor);

    // Static city geometry
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipelineLayout_, 0U, 1U, &frameDescSets_[currentFrame_], 0U, nullptr);
    vkCmdBindVertexBuffers(cmd, 0U, 1U, &vertexBuffer_.buffer, &vbOffset);
    vkCmdBindIndexBuffer(cmd, indexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cmd, cityIndexCount_, 1U, 0U, 0, 0U);
    ++drawCalls;

    // Instanced dynamic vehicles (player Sports GT + 8 AI traffic cars with per-object motion vectors)
    if (vehCount > 0U && vehicleIndexCount_ > 0U) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dynamicEntityPipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipelineLayout_, 0U, 1U, &frameDescSets_[currentFrame_], 0U, nullptr);
        vkCmdBindVertexBuffers(cmd, 0U, 1U, &vehicleVertexBuffer_.buffer, &vbOffset);
        vkCmdBindIndexBuffer(cmd, vehicleIndexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, vehicleIndexCount_, vehCount, 0U, 0, 0U);
        ++drawCalls;
    }

    // Instanced dynamic pedestrians (36 umbrella-aware agents with per-object motion vectors)
    if (pedCount > 0U && pedIndexCount_ > 0U) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dynamicEntityPipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipelineLayout_, 0U, 1U, &frameDescSets_[currentFrame_], 0U, nullptr);
        vkCmdBindVertexBuffers(cmd, 0U, 1U, &pedBaseVertexBuffer_.buffer, &vbOffset);
        vkCmdBindIndexBuffer(cmd, pedIndexBuffer_.buffer, 0U, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, pedIndexCount_, pedCount, 0U, 0, vehCount);
        ++drawCalls;
    }

    // Subpass 1: Tile-Local Deferred PBR -> linear RGBA16F hdrScene_
    vkCmdNextSubpass(cmd, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lightingPipeline_);
    std::array<VkDescriptorSet, 2> lSets{frameDescSets_[currentFrame_], inputDescSet_};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lightingPipelineLayout_, 0U, 2U, lSets.data(), 0U, nullptr);
    vkCmdDraw(cmd, 3U, 1U, 0U, 0U);
    vkCmdEndRenderPass(cmd);
    ++drawCalls;

    // Track final layouts emitted by tbdrRenderPass_
    hdrScene_.currentLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    gbuf1_.currentLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    velocityTex_.currentLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    depth_.currentLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

    // [RG Stage 4] Hi-Z Reverse-Z Downsample + Half-Res GTAO + 3D Froxel Volumetric Fog
    transitionImage(cmd, hiZTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        HiZPushGpu hp{halfW, halfH, 1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h)};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hiZPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hiZPipe_.pipelineLayout, 0U, 1U, &hiZPipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, hiZPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(hp), &hp);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        ++drawCalls;
    }
    transitionImage(cmd, hiZTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    if (rgSchedule.enableGtao || totalFrameCounter_ == 0U) {
        transitionImage(cmd, gtaoTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gtaoPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gtaoPipe_.pipelineLayout, 0U, 1U, &gtaoPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        transitionImage(cmd, gtaoTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    const uint32_t fogDiv = std::max(rgSchedule.froxelUpdateDivisor, 1U);
    if ((rgSchedule.enableVolumetricFog && (totalFrameCounter_ % fogDiv) == 0U) || totalFrameCounter_ == 0U) {
        transitionImage(cmd, froxelFogTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, froxelFogPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, froxelFogPipe_.pipelineLayout, 0U, 1U, &froxelFogPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(froxelFogTex_.extent.width, 8U), divUp(froxelFogTex_.extent.height, 8U), 1U);
        transitionImage(cmd, froxelFogTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    // [RG Stage 5] Half-Res Stochastic SSR (fallback baseline for Selective Ray Query)
    if (rgSchedule.enableSsr || totalFrameCounter_ == 0U) {
        transitionImage(cmd, ssrOutTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ssrPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ssrPipe_.pipelineLayout, 0U, 1U, &ssrPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        transitionImage(cmd, ssrOutTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ++drawCalls;
    }

    // [RG Stage 6] Temporal Upscaling: Qualcomm SGSR 2.0 (2-pass) OR TAAU Fallback
    GpuImageResource& prevHist = pingPongB ? historyA_ : historyB_;
    GpuImageResource& currHist = pingPongB ? historyB_ : historyA_;
    if (prevHist.currentLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        transitionImage(cmd, prevHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0U, VK_ACCESS_SHADER_READ_BIT);
    }
    transitionImage(cmd, currHist, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);

    if (rgSchedule.useSgsr2Upscaler) {
        transitionImage(cmd, sgsrMdaTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        transitionImage(cmd, sgsrYcocgTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2ConvertPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2ConvertPipe_.pipelineLayout, 0U, 1U, &sgsr2ConvertPipe_.descSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(w, 8U), divUp(h, 8U), 1U);
        ++drawCalls;

        transitionImage(cmd, sgsrMdaTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, sgsrYcocgTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2UpscalePipe_.pipeline);
        VkDescriptorSet sgsrSet = pingPongB ? sgsr2UpscalePipe_.descSet : sgsr2UpscaleAltDescSet_;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sgsr2UpscalePipe_.pipelineLayout, 0U, 1U, &sgsrSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(w, 8U), divUp(h, 8U), 1U);
        ++drawCalls;

        transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        transitionImage(cmd, currHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    } else {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, taauPipe_.pipeline);
        VkDescriptorSet taauSet = pingPongB ? taauPipe_.descSet : taauAltDescSet_;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, taauPipe_.pipelineLayout, 0U, 1U, &taauSet, 0U, nullptr);
        vkCmdDispatch(cmd, divUp(w, 8U), divUp(h, 8U), 1U);
        ++drawCalls;
        transitionImage(cmd, currHist, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        if (upscaledColor_.currentLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            transitionImage(cmd, upscaledColor_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0U, VK_ACCESS_SHADER_READ_BIT);
        }
    }

    // [RG Stage 7] 256-Bin Log-Luminance Auto-Exposure Histogram + 3-Pass Dual-Kawase Bloom
    if (rgSchedule.enableAutoExposure) {
        vkCmdFillBuffer(cmd, histogramBuffer_.buffer, 0U, 256U * sizeof(uint32_t), 0U);
        HistPushGpu histP{w, h, -8.0f, 1.0f / 14.0f};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, autoExposurePipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, autoExposurePipe_.pipelineLayout, 0U, 1U, &autoExposurePipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, autoExposurePipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(histP), &histP);
        vkCmdDispatch(cmd, divUp(w, 16U), divUp(h, 16U), 1U);
        ++drawCalls;
    }

    if (rgSchedule.enableBloom || totalFrameCounter_ == 0U) {
        // Down0: Upscaled -> BloomMip0 (Karis Average)
        transitionImage(cmd, bloomMip0_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        BloomPushGpu bp0{halfW, halfH, 1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h), 1.15f, 0.45f, 1.25f, 0U};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipe_.pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipe_.pipelineLayout, 0U, 1U, &bloomPipe_.descSet, 0U, nullptr);
        vkCmdPushConstants(cmd, bloomPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(bp0), &bp0);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        transitionImage(cmd, bloomMip0_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

        // Down1: BloomMip0 -> BloomMip1
        transitionImage(cmd, bloomMip1_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        BloomPushGpu bp1{quarterW, quarterH, 1.0f / static_cast<float>(halfW), 1.0f / static_cast<float>(halfH), 0.0f, 0.0f, 1.4f, 1U};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipe_.pipelineLayout, 0U, 1U, &bloomDown1DescSet_, 0U, nullptr);
        vkCmdPushConstants(cmd, bloomPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(bp1), &bp1);
        vkCmdDispatch(cmd, divUp(quarterW, 8U), divUp(quarterH, 8U), 1U);
        transitionImage(cmd, bloomMip1_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

        // Up: BloomMip1 -> BloomUpTex (8-tap tent)
        transitionImage(cmd, bloomUpTex_, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        BloomPushGpu bp2{halfW, halfH, 1.0f / static_cast<float>(quarterW), 1.0f / static_cast<float>(quarterH), 0.0f, 0.0f, 1.35f, 2U};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipe_.pipelineLayout, 0U, 1U, &bloomUpDescSet_, 0U, nullptr);
        vkCmdPushConstants(cmd, bloomPipe_.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(bp2), &bp2);
        vkCmdDispatch(cmd, divUp(halfW, 8U), divUp(halfH, 8U), 1U);
        transitionImage(cmd, bloomUpTex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        drawCalls += 3U;
    }

    // [RG Stage 8] Final Swapchain Post-Process Composite (GTAO + SSR + Froxel Fog + Bloom + CAS + AgX + HDR10 PQ)
    VkRenderPassBeginInfo postRpbi{
        VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, postRenderPass_,
        swapchainFramebuffers_[imageIndex], {{0, 0}, swapchainExtent_}, 0U, nullptr
    };
    vkCmdBeginRenderPass(cmd, &postRpbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdSetViewport(cmd, 0U, 1U, &viewport);
    vkCmdSetScissor(cmd, 0U, 1U, &scissor);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, postPipelineLayout_, 0U, 1U, &postDescSet_, 0U, nullptr);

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

    vkCmdPushConstants(cmd, postPipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0U, sizeof(postP), &postP);
    vkCmdDraw(cmd, 3U, 1U, 0U, 0U);
    vkCmdEndRenderPass(cmd);
    ++drawCalls;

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
