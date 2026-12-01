#include "vulkan_renderer.hpp"

#include "../core/checked_reader.hpp"

#include <android/log.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <chrono>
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
constexpr size_t kMaxPsoCacheBytes = 16U * 1024U * 1024U;
constexpr size_t kMaxManifestBytes = 64U * 1024U;

bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

VulkanTbdrRenderer::~VulkanTbdrRenderer() {
    shutdown();
}

bool VulkanTbdrRenderer::loadIntegrityManifest() {
    AAsset* asset = AAssetManager_open(assetManager_, "shaders/integrity.sha256", AASSET_MODE_BUFFER);
    if (!asset) {
        RYK_LOGE("Startup integrity failure: missing shaders/integrity.sha256");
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

bool VulkanTbdrRenderer::initialize(ANativeWindow* window,
                                    AAssetManager* assetManager,
                                    const std::string& cacheDir,
                                    const world::CityMeshData& cityData,
                                    core::MemoryBudgetManager& budget) {
    shutdown();
    if (!window || !assetManager) {
        return false;
    }
    window_ = window;
    assetManager_ = assetManager;
    cacheDir_ = cacheDir;
    deviceLost_ = false;

    if (!loadIntegrityManifest()) return false;
    if (!createInstance()) return false;
    if (!selectPhysicalDevice()) return false;
    if (!createLogicalDevice()) return false;
    if (!createCommandAndSyncObjects()) return false;
    if (!createStaticCityBuffers(cityData, budget)) return false;
    if (!loadOrCreatePipelineCache()) return false;
    if (!createCsmResources(budget)) return false;
    if (!createDescriptorSetLayoutsAndPool()) return false;
    if (!createSwapchainResources()) return false;

    initialized_ = true;
    RYK_LOGI("Vulkan TBDR + 4-Cascade CSM initialized: %s", caps_.summaryReason.c_str());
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
        if (descriptorPool_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(device_, descriptorPool_, nullptr);
            descriptorPool_ = VK_NULL_HANDLE;
        }
        if (inputDescSetLayout_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device_, inputDescSetLayout_, nullptr);
            inputDescSetLayout_ = VK_NULL_HANDLE;
        }
        if (frameDescSetLayout_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device_, frameDescSetLayout_, nullptr);
            frameDescSetLayout_ = VK_NULL_HANDLE;
        }
        for (uint32_t i = 0; i < kFramesInFlight; ++i) {
            if (csmUniformMapped_[i] != nullptr && csmUniformMemories_[i] != VK_NULL_HANDLE) {
                vkUnmapMemory(device_, csmUniformMemories_[i]);
                csmUniformMapped_[i] = nullptr;
            }
            if (csmUniformBuffers_[i] != VK_NULL_HANDLE) {
                vkDestroyBuffer(device_, csmUniformBuffers_[i], nullptr);
                csmUniformBuffers_[i] = VK_NULL_HANDLE;
            }
            if (csmUniformMemories_[i] != VK_NULL_HANDLE) {
                vkFreeMemory(device_, csmUniformMemories_[i], nullptr);
                csmUniformMemories_[i] = VK_NULL_HANDLE;
            }
            if (frameUniformMapped_[i] != nullptr && frameUniformMemories_[i] != VK_NULL_HANDLE) {
                vkUnmapMemory(device_, frameUniformMemories_[i]);
                frameUniformMapped_[i] = nullptr;
            }
            if (frameUniformBuffers_[i] != VK_NULL_HANDLE) {
                vkDestroyBuffer(device_, frameUniformBuffers_[i], nullptr);
                frameUniformBuffers_[i] = VK_NULL_HANDLE;
            }
            if (frameUniformMemories_[i] != VK_NULL_HANDLE) {
                vkFreeMemory(device_, frameUniformMemories_[i], nullptr);
                frameUniformMemories_[i] = VK_NULL_HANDLE;
            }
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
        if (lightBuffer_ != VK_NULL_HANDLE) {
            vkDestroyBuffer(device_, lightBuffer_, nullptr);
            lightBuffer_ = VK_NULL_HANDLE;
        }
        if (lightMemory_ != VK_NULL_HANDLE) {
            vkFreeMemory(device_, lightMemory_, nullptr);
            lightMemory_ = VK_NULL_HANDLE;
        }
        if (indexBuffer_ != VK_NULL_HANDLE) {
            vkDestroyBuffer(device_, indexBuffer_, nullptr);
            indexBuffer_ = VK_NULL_HANDLE;
        }
        if (indexMemory_ != VK_NULL_HANDLE) {
            vkFreeMemory(device_, indexMemory_, nullptr);
            indexMemory_ = VK_NULL_HANDLE;
        }
        if (vertexBuffer_ != VK_NULL_HANDLE) {
            vkDestroyBuffer(device_, vertexBuffer_, nullptr);
            vertexBuffer_ = VK_NULL_HANDLE;
        }
        if (vertexMemory_ != VK_NULL_HANDLE) {
            vkFreeMemory(device_, vertexMemory_, nullptr);
            vertexMemory_ = VK_NULL_HANDLE;
        }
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

    uint32_t apiVersion = VK_API_VERSION_1_1;
    if (vkEnumerateInstanceVersion(&apiVersion) == VK_SUCCESS) {
        apiVersion = std::min(apiVersion, VK_API_VERSION_1_3);
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "RyokuenHorizon";
    appInfo.applicationVersion = VK_MAKE_VERSION(0, 2, 0);
    appInfo.pEngineName = "RyokuenTBDR";
    appInfo.engineVersion = VK_MAKE_VERSION(0, 2, 0);
    appInfo.apiVersion = apiVersion;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;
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
            if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && presentSupport == VK_TRUE) {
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

    const char* deviceExts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1U;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1U;
    dci.ppEnabledExtensionNames = deviceExts;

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
        qpci.queryCount = kFramesInFlight * 2U;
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

bool VulkanTbdrRenderer::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                                      VkMemoryPropertyFlags properties,
                                      VkBuffer& outBuffer, VkDeviceMemory& outMemory) {
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bci, nullptr, &outBuffer) != VK_SUCCESS) return false;

    VkMemoryRequirements memReq{};
    vkGetBufferMemoryRequirements(device_, outBuffer, &memReq);
    const uint32_t memIdx = findMemoryType(memReq.memoryTypeBits, properties);
    if (memIdx == UINT32_MAX) {
        vkDestroyBuffer(device_, outBuffer, nullptr);
        outBuffer = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = memReq.size;
    mai.memoryTypeIndex = memIdx;
    if (vkAllocateMemory(device_, &mai, nullptr, &outMemory) != VK_SUCCESS ||
        vkBindBufferMemory(device_, outBuffer, outMemory, 0U) != VK_SUCCESS) {
        if (outMemory != VK_NULL_HANDLE) vkFreeMemory(device_, outMemory, nullptr);
        vkDestroyBuffer(device_, outBuffer, nullptr);
        outBuffer = VK_NULL_HANDLE;
        outMemory = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VulkanTbdrRenderer::createStaticCityBuffers(const world::CityMeshData& cityData,
                                                 core::MemoryBudgetManager& budget) {
    if (cityData.vertices.empty() || cityData.indices.empty()) return false;
    const VkDeviceSize vbSize = static_cast<VkDeviceSize>(cityData.vertices.size()) * sizeof(world::CityVertex);
    const VkDeviceSize ibSize = static_cast<VkDeviceSize>(cityData.indices.size()) * sizeof(uint32_t);
    const VkDeviceSize lbSize = sizeof(LightUniformBufferGpu);

    if (!budget.tryAllocate(core::MemoryCategory::Geometry, vbSize + ibSize + lbSize)) {
        return false;
    }

    const VkMemoryPropertyFlags hostFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (!createBuffer(vbSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, hostFlags, vertexBuffer_, vertexMemory_)) return false;
    void* mapped = nullptr;
    vkMapMemory(device_, vertexMemory_, 0U, vbSize, 0U, &mapped);
    std::memcpy(mapped, cityData.vertices.data(), static_cast<size_t>(vbSize));
    vkUnmapMemory(device_, vertexMemory_);

    if (!createBuffer(ibSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, hostFlags, indexBuffer_, indexMemory_)) return false;
    vkMapMemory(device_, indexMemory_, 0U, ibSize, 0U, &mapped);
    std::memcpy(mapped, cityData.indices.data(), static_cast<size_t>(ibSize));
    vkUnmapMemory(device_, indexMemory_);
    cityIndexCount_ = static_cast<uint32_t>(cityData.indices.size());

    if (!createBuffer(lbSize, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags, lightBuffer_, lightMemory_)) return false;
    LightUniformBufferGpu lightBlock{};
    cityLightCount_ = static_cast<uint32_t>(std::min<size_t>(cityData.lights.size(), 32U));
    for (uint32_t i = 0; i < cityLightCount_; ++i) {
        lightBlock.lights[i] = cityData.lights[i];
    }
    vkMapMemory(device_, lightMemory_, 0U, lbSize, 0U, &mapped);
    std::memcpy(mapped, &lightBlock, sizeof(lightBlock));
    vkUnmapMemory(device_, lightMemory_);

    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        if (!createBuffer(sizeof(FrameUniformBufferGpu), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags,
                          frameUniformBuffers_[i], frameUniformMemories_[i])) return false;
        vkMapMemory(device_, frameUniformMemories_[i], 0U, sizeof(FrameUniformBufferGpu), 0U, &frameUniformMapped_[i]);

        if (!createBuffer(sizeof(CsmUniformBufferGpu), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostFlags,
                          csmUniformBuffers_[i], csmUniformMemories_[i])) return false;
        vkMapMemory(device_, csmUniformMemories_[i], 0U, sizeof(CsmUniformBufferGpu), 0U, &csmUniformMapped_[i]);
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

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = memReq.size;
    mai.memoryTypeIndex = memIdx;
    if (vkAllocateMemory(device_, &mai, nullptr, &csmMemory_) != VK_SUCCESS ||
        vkBindImageMemory(device_, csmImage_, csmMemory_, 0U) != VK_SUCCESS) {
        return false;
    }

    // 2D Array view for sampling in Deferred PBR Lighting subpass
    VkImageViewCreateInfo arrVi{};
    arrVi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    arrVi.image = csmImage_;
    arrVi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    arrVi.format = VK_FORMAT_D32_SFLOAT;
    arrVi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0U, 1U, 0U, kCsmCascadeCount};
    if (vkCreateImageView(device_, &arrVi, nullptr, &csmArrayView_) != VK_SUCCESS) return false;

    // Hardware PCF comparison sampler for shadow_csm array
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

    // Depth-only CSM render pass transitioning automatically to SHADER_READ_ONLY_OPTIMAL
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

        VkFramebufferCreateInfo fbci{};
        fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbci.renderPass = csmRenderPass_;
        fbci.attachmentCount = 1U;
        fbci.pAttachments = &csmLayerViews_[layer];
        fbci.width = kCsmResolution;
        fbci.height = kCsmResolution;
        fbci.layers = 1U;
        if (vkCreateFramebuffer(device_, &fbci, nullptr, &csmFramebuffers_[layer]) != VK_SUCCESS) return false;
    }

    // CSM Depth-Only Graphics Pipeline (push constant: mat4 lightViewProj)
    VkShaderModule shadowVert = VK_NULL_HANDLE;
    if (!loadSpirvShaderModule("shaders/shadow_csm.vert.spv", shadowVert)) return false;

    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT, 0U, 64U};
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.pushConstantRangeCount = 1U;
    plci.pPushConstantRanges = &pcr;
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
    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = 1U;
    vi.pVertexBindingDescriptions = &vBind;
    vi.vertexAttributeDescriptionCount = 1U;
    vi.pVertexAttributeDescriptions = &posAttr;

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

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

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = VK_TRUE;
    ds.depthWriteEnable = VK_TRUE;
    ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkGraphicsPipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.stageCount = 1U;
    pci.pStages = &stage;
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vps;
    pci.pRasterizationState = &rast;
    pci.pMultisampleState = &ms;
    pci.pDepthStencilState = &ds;
    pci.layout = csmPipelineLayout_;
    pci.renderPass = csmRenderPass_;
    pci.subpass = 0U;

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
    // Set 0: Frame UBO (0), City Lights UBO (1), CSM UBO (2), CSM Shadow Array Sampler (3)
    std::array<VkDescriptorSetLayoutBinding, 4> frameBindings{};
    frameBindings[0] = {0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[1] = {1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[2] = {2U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    frameBindings[3] = {3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo frameLci{};
    frameLci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    frameLci.bindingCount = static_cast<uint32_t>(frameBindings.size());
    frameLci.pBindings = frameBindings.data();
    if (vkCreateDescriptorSetLayout(device_, &frameLci, nullptr, &frameDescSetLayout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayoutBinding, 4> inputBindings{};
    for (uint32_t i = 0; i < 4U; ++i) {
        inputBindings[i] = {i, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1U, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo inputLci{};
    inputLci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    inputLci.bindingCount = static_cast<uint32_t>(inputBindings.size());
    inputLci.pBindings = inputBindings.data();
    if (vkCreateDescriptorSetLayout(device_, &inputLci, nullptr, &inputDescSetLayout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorPoolSize, 3> poolSizes{{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kFramesInFlight * 3U},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kFramesInFlight},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 4U}
    }};

    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = kFramesInFlight + 1U;
    dpci.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
    dpci.pPoolSizes = poolSizes.data();
    if (vkCreateDescriptorPool(device_, &dpci, nullptr, &descriptorPool_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayout, kFramesInFlight> frameLayouts{frameDescSetLayout_, frameDescSetLayout_};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, kFramesInFlight, frameLayouts.data()};
    if (vkAllocateDescriptorSets(device_, &dsai, frameDescSets_.data()) != VK_SUCCESS) return false;

    VkDescriptorSetAllocateInfo inputAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptorPool_, 1U, &inputDescSetLayout_};
    if (vkAllocateDescriptorSets(device_, &inputAi, &inputDescSet_) != VK_SUCCESS) return false;

    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        VkDescriptorBufferInfo frameBi{frameUniformBuffers_[i], 0U, sizeof(FrameUniformBufferGpu)};
        VkDescriptorBufferInfo lightBi{lightBuffer_, 0U, sizeof(LightUniformBufferGpu)};
        VkDescriptorBufferInfo csmBi{csmUniformBuffers_[i], 0U, sizeof(CsmUniformBufferGpu)};
        VkDescriptorImageInfo csmImg{csmSampler_, csmArrayView_, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};

        std::array<VkWriteDescriptorSet, 4> writes{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 0U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &frameBi, nullptr};
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 1U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &lightBi, nullptr};
        writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 2U, 0U, 1U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &csmBi, nullptr};
        writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameDescSets_[i], 3U, 0U, 1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &csmImg, nullptr, nullptr};
        vkUpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()), writes.data(), 0U, nullptr);
    }
    return true;
}

bool VulkanTbdrRenderer::loadOrCreatePipelineCache() {
    std::vector<char> initialData;
    if (!cacheDir_.empty()) {
        const std::string path = cacheDir_ + "/ryokuen_pso_v2.cache";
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
    const std::string tmpPath = cacheDir_ + "/ryokuen_pso_v2.cache.tmp";
    const std::string finalPath = cacheDir_ + "/ryokuen_pso_v2.cache";
    std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
    if (ofs.is_open()) {
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        ofs.flush();
        ofs.close();
        std::rename(tmpPath.c_str(), finalPath.c_str());
    }
}

bool VulkanTbdrRenderer::createTransientAttachment(VkFormat format, VkImageUsageFlags usage,
                                                   VkImageAspectFlags aspect, TransientAttachment& out) {
    out.format = format;
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {swapchainExtent_.width, swapchainExtent_.height, 1U};
    ici.mipLevels = 1U;
    ici.arrayLayers = 1U;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &ici, nullptr, &out.image) != VK_SUCCESS) return false;

    VkMemoryRequirements memReq{};
    vkGetImageMemoryRequirements(device_, out.image, &memReq);
    uint32_t memIdx = UINT32_MAX;
    if (caps_.useTransientLazilyAllocatedGBuffer) {
        memIdx = findMemoryType(memReq.memoryTypeBits,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
    }
    if (memIdx == UINT32_MAX) {
        memIdx = findMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (memIdx == UINT32_MAX) { destroyTransientAttachment(out); return false; }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, memReq.size, memIdx};
    if (vkAllocateMemory(device_, &mai, nullptr, &out.memory) != VK_SUCCESS ||
        vkBindImageMemory(device_, out.image, out.memory, 0U) != VK_SUCCESS) {
        destroyTransientAttachment(out);
        return false;
    }

    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = out.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange = {aspect, 0U, 1U, 0U, 1U};
    if (vkCreateImageView(device_, &ivci, nullptr, &out.view) != VK_SUCCESS) {
        destroyTransientAttachment(out);
        return false;
    }
    return true;
}

void VulkanTbdrRenderer::destroyTransientAttachment(TransientAttachment& att) {
    if (att.view != VK_NULL_HANDLE) { vkDestroyImageView(device_, att.view, nullptr); att.view = VK_NULL_HANDLE; }
    if (att.image != VK_NULL_HANDLE) { vkDestroyImage(device_, att.image, nullptr); att.image = VK_NULL_HANDLE; }
    if (att.memory != VK_NULL_HANDLE) { vkFreeMemory(device_, att.memory, nullptr); att.memory = VK_NULL_HANDLE; }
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
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = swapchainImages_[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = swapchainFormat_;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0U, 1U, 0U, 1U};
        if (vkCreateImageView(device_, &ivci, nullptr, &swapchainImageViews_[i]) != VK_SUCCESS) return false;
    }

    if (!createTransientAttachment(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, gbuf0_)) return false;
    if (!createTransientAttachment(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, gbuf1_)) return false;
    if (!createTransientAttachment(VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, gbuf2_)) return false;
    if (!createTransientAttachment(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, depth_)) return false;

    updateSubpassInputDescriptors();
    if (!createRenderPass()) return false;
    if (!createFramebuffers()) return false;
    if (!createPipelines()) return false;
    return true;
}

void VulkanTbdrRenderer::destroySwapchainResources() {
    if (lightingPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, lightingPipeline_, nullptr); lightingPipeline_ = VK_NULL_HANDLE; }
    if (lightingPipelineLayout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, lightingPipelineLayout_, nullptr); lightingPipelineLayout_ = VK_NULL_HANDLE; }
    if (gbufferPipeline_ != VK_NULL_HANDLE) { vkDestroyPipeline(device_, gbufferPipeline_, nullptr); gbufferPipeline_ = VK_NULL_HANDLE; }
    if (gbufferPipelineLayout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(device_, gbufferPipelineLayout_, nullptr); gbufferPipelineLayout_ = VK_NULL_HANDLE; }
    for (VkFramebuffer fb : framebuffers_) vkDestroyFramebuffer(device_, fb, nullptr);
    framebuffers_.clear();
    if (renderPass_ != VK_NULL_HANDLE) { vkDestroyRenderPass(device_, renderPass_, nullptr); renderPass_ = VK_NULL_HANDLE; }
    destroyTransientAttachment(depth_);
    destroyTransientAttachment(gbuf2_);
    destroyTransientAttachment(gbuf1_);
    destroyTransientAttachment(gbuf0_);
    for (VkImageView iv : swapchainImageViews_) vkDestroyImageView(device_, iv, nullptr);
    swapchainImageViews_.clear();
    swapchainImages_.clear();
    if (swapchain_ != VK_NULL_HANDLE) { vkDestroySwapchainKHR(device_, swapchain_, nullptr); swapchain_ = VK_NULL_HANDLE; }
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

bool VulkanTbdrRenderer::createRenderPass() {
    std::array<VkAttachmentDescription, 5> atts{};
    atts[0].format = swapchainFormat_;
    atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    const std::array<VkFormat, 3> gbufFormats{gbuf0_.format, gbuf1_.format, gbuf2_.format};
    for (uint32_t i = 0; i < 3U; ++i) {
        atts[1U + i].format = gbufFormats[i];
        atts[1U + i].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[1U + i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        atts[1U + i].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[1U + i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[1U + i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[1U + i].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[1U + i].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    atts[4].format = depth_.format;
    atts[4].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[4].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[4].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[4].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[4].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[4].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[4].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

    std::array<VkAttachmentReference, 3> gbufColorRefs{{
        {1U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {2U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {3U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}
    }};
    VkAttachmentReference depthRef{4U, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    std::array<VkAttachmentReference, 4> inputRefs{{
        {1U, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {2U, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {3U, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {4U, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}
    }};
    VkAttachmentReference swapColorRef{0U, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};

    std::array<VkSubpassDescription, 2> subpasses{};
    subpasses[0].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpasses[0].colorAttachmentCount = static_cast<uint32_t>(gbufColorRefs.size());
    subpasses[0].pColorAttachments = gbufColorRefs.data();
    subpasses[0].pDepthStencilAttachment = &depthRef;

    subpasses[1].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpasses[1].inputAttachmentCount = static_cast<uint32_t>(inputRefs.size());
    subpasses[1].pInputAttachments = inputRefs.data();
    subpasses[1].colorAttachmentCount = 1U;
    subpasses[1].pColorAttachments = &swapColorRef;

    std::array<VkSubpassDependency, 2> deps{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0U;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0U;
    deps[1].dstSubpass = 1U;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
    deps[1].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

    VkRenderPassCreateInfo rpci{};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = static_cast<uint32_t>(atts.size());
    rpci.pAttachments = atts.data();
    rpci.subpassCount = static_cast<uint32_t>(subpasses.size());
    rpci.pSubpasses = subpasses.data();
    rpci.dependencyCount = static_cast<uint32_t>(deps.size());
    rpci.pDependencies = deps.data();
    return vkCreateRenderPass(device_, &rpci, nullptr, &renderPass_) == VK_SUCCESS;
}

bool VulkanTbdrRenderer::createFramebuffers() {
    framebuffers_.resize(swapchainImageViews_.size());
    for (size_t i = 0; i < swapchainImageViews_.size(); ++i) {
        std::array<VkImageView, 5> views{
            swapchainImageViews_[i], gbuf0_.view, gbuf1_.view, gbuf2_.view, depth_.view
        };
        VkFramebufferCreateInfo fbci{
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0U, renderPass_,
            static_cast<uint32_t>(views.size()), views.data(),
            swapchainExtent_.width, swapchainExtent_.height, 1U
        };
        if (vkCreateFramebuffer(device_, &fbci, nullptr, &framebuffers_[i]) != VK_SUCCESS) return false;
    }
    return true;
}

bool VulkanTbdrRenderer::loadSpirvShaderModule(const char* assetPath, VkShaderModule& outModule) const {
    if (!security::CheckedBufferReader::isSafeRelativeAssetPath(assetPath)) {
        RYK_LOGE("Rejected unsafe shader asset path: %s", assetPath);
        return false;
    }
    AAsset* asset = AAssetManager_open(assetManager_, assetPath, AASSET_MODE_BUFFER);
    if (!asset) {
        RYK_LOGE("Failed to open shader asset: %s", assetPath);
        return false;
    }
    const off64_t len = AAsset_getLength64(asset);
    if (len <= 16 || static_cast<size_t>(len) > kMaxShaderBytes || (len % 4) != 0) {
        AAsset_close(asset);
        return false;
    }

    std::vector<uint32_t> code(static_cast<size_t>(len) / 4U);
    const int64_t readBytes = AAsset_read(asset, code.data(), static_cast<size_t>(len));
    AAsset_close(asset);
    if (readBytes != len || code[0] != kSpirvMagic) {
        return false;
    }

    // Fail-closed startup SHA-256 asset integrity check against signed manifest
    const auto byteSpan = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(code.data()), static_cast<size_t>(len));
    if (!integrityManifest_.verifyAsset(assetPath, byteSpan)) {
        RYK_LOGE("SHA-256 asset integrity mismatch for %s; refusing load", assetPath);
        return false;
    }

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0U, static_cast<size_t>(len), code.data()};
    return vkCreateShaderModule(device_, &smci, nullptr, &outModule) == VK_SUCCESS;
}

bool VulkanTbdrRenderer::createPipelines() {
    VkShaderModule gVert = VK_NULL_HANDLE, gFrag = VK_NULL_HANDLE;
    VkShaderModule lVert = VK_NULL_HANDLE, lFrag = VK_NULL_HANDLE;

    auto cleanup = [&]() {
        if (gVert) vkDestroyShaderModule(device_, gVert, nullptr);
        if (gFrag) vkDestroyShaderModule(device_, gFrag, nullptr);
        if (lVert) vkDestroyShaderModule(device_, lVert, nullptr);
        if (lFrag) vkDestroyShaderModule(device_, lFrag, nullptr);
    };

    if (!loadSpirvShaderModule("shaders/gbuffer_city.vert.spv", gVert) ||
        !loadSpirvShaderModule("shaders/gbuffer_city.frag.spv", gFrag) ||
        !loadSpirvShaderModule("shaders/deferred_lighting.vert.spv", lVert) ||
        !loadSpirvShaderModule("shaders/deferred_lighting.frag.spv", lFrag)) {
        cleanup();
        return false;
    }

    VkPipelineLayoutCreateInfo gPlci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 1U, &frameDescSetLayout_, 0U, nullptr};
    if (vkCreatePipelineLayout(device_, &gPlci, nullptr, &gbufferPipelineLayout_) != VK_SUCCESS) { cleanup(); return false; }

    std::array<VkDescriptorSetLayout, 2> lLayouts{frameDescSetLayout_, inputDescSetLayout_};
    VkPipelineLayoutCreateInfo lPlci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0U, 2U, lLayouts.data(), 0U, nullptr};
    if (vkCreatePipelineLayout(device_, &lPlci, nullptr, &lightingPipelineLayout_) != VK_SUCCESS) { cleanup(); return false; }

    std::array<VkDynamicState, 2> dynStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynCi{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0U, 2U, dynStates.data()};
    VkPipelineViewportStateCreateInfo vpCi{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0U, 1U, nullptr, 1U, nullptr};
    VkPipelineMultisampleStateCreateInfo msCi{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0U, VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 0.0f, nullptr, VK_FALSE, VK_FALSE};
    VkPipelineInputAssemblyStateCreateInfo iaCi{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0U, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};

    // Subpass 0: G-Buffer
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

    std::array<VkPipelineColorBlendAttachmentState, 3> gBlendAtts{};
    for (auto& a : gBlendAtts) a.colorWriteMask = 0x0FU;
    VkPipelineColorBlendStateCreateInfo gBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0U, VK_FALSE, VK_LOGIC_OP_COPY, 3U, gBlendAtts.data(), {0, 0, 0, 0}};

    VkGraphicsPipelineCreateInfo gPci{};
    gPci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gPci.stageCount = 2U; gPci.pStages = gStages.data();
    gPci.pVertexInputState = &gVi; gPci.pInputAssemblyState = &iaCi;
    gPci.pViewportState = &vpCi; gPci.pRasterizationState = &gRast;
    gPci.pMultisampleState = &msCi; gPci.pDepthStencilState = &gDepth;
    gPci.pColorBlendState = &gBlend; gPci.pDynamicState = &dynCi;
    gPci.layout = gbufferPipelineLayout_; gPci.renderPass = renderPass_; gPci.subpass = 0U;
    if (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &gPci, nullptr, &gbufferPipeline_) != VK_SUCCESS) { cleanup(); return false; }

    // Subpass 1: Tile-Local Deferred PBR + CSM Shadows + Sky + AgX
    std::array<VkPipelineShaderStageCreateInfo, 2> lStages{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_VERTEX_BIT, lVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U, VK_SHADER_STAGE_FRAGMENT_BIT, lFrag, "main", nullptr}
    }};
    VkPipelineVertexInputStateCreateInfo lVi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0U, 0U, nullptr, 0U, nullptr};
    VkPipelineRasterizationStateCreateInfo lRast{};
    lRast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    lRast.polygonMode = VK_POLYGON_MODE_FILL;
    lRast.cullMode = VK_CULL_MODE_NONE;
    lRast.lineWidth = 1.0f;
    VkPipelineDepthStencilStateCreateInfo lDepth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, nullptr, 0U, VK_FALSE, VK_FALSE, VK_COMPARE_OP_ALWAYS, VK_FALSE, VK_FALSE, {}, {}, 0.0f, 1.0f};
    VkPipelineColorBlendAttachmentState lBlendAtt{};
    lBlendAtt.colorWriteMask = 0x0FU;
    VkPipelineColorBlendStateCreateInfo lBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0U, VK_FALSE, VK_LOGIC_OP_COPY, 1U, &lBlendAtt, {0, 0, 0, 0}};

    VkGraphicsPipelineCreateInfo lPci{};
    lPci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    lPci.stageCount = 2U; lPci.pStages = lStages.data();
    lPci.pVertexInputState = &lVi; lPci.pInputAssemblyState = &iaCi;
    lPci.pViewportState = &vpCi; lPci.pRasterizationState = &lRast;
    lPci.pMultisampleState = &msCi; lPci.pDepthStencilState = &lDepth;
    lPci.pColorBlendState = &lBlend; lPci.pDynamicState = &dynCi;
    lPci.layout = lightingPipelineLayout_; lPci.renderPass = renderPass_; lPci.subpass = 1U;
    const bool ok = (vkCreateGraphicsPipelines(device_, pipelineCache_, 1U, &lPci, nullptr, &lightingPipeline_) == VK_SUCCESS);
    cleanup();
    return ok;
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
                                     core::FrameTelemetry& telemetry,
                                     uint64_t usedRamBytes) {
    if (!initialized_ || deviceLost_) return false;
    const auto frameStart = std::chrono::steady_clock::now();

    vkWaitForFences(device_, 1U, &inFlightFences_[currentFrame_], VK_TRUE, UINT64_MAX);

    if (caps_.enableGpuTimestamps && timestampQueryPool_ != VK_NULL_HANDLE && totalFrameCounter_ >= kFramesInFlight) {
        uint64_t ts[2]{0ULL, 0ULL};
        if (vkGetQueryPoolResults(device_, timestampQueryPool_, currentFrame_ * 2U, 2U, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] >= ts[0]) {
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

    const float aspect = static_cast<float>(swapchainExtent_.width) / static_cast<float>(std::max(swapchainExtent_.height, 1U));
    const float farClip = std::clamp(thermalState.atmosphere.farVisibilityMeters, 180.0f, 900.0f);
    const math::Mat4 proj = math::perspectiveReverseZ(70.0f * math::kDegToRad, aspect, 0.12f, farClip);
    const math::Mat4 vp = math::multiply(proj, view);
    math::Mat4 invVp{};
    math::invert(vp, invVp);

    const math::Vec3 sunDir = math::sunDirectionFromTime(timeOfDayHours);
    const math::Vec2 jitter = math::haltonJitter(totalFrameCounter_, swapchainExtent_.width, swapchainExtent_.height);

    // Compute 4-Cascade Stabilized Shadow Matrices
    const CsmCascadeResult csm = computeStabilizedCsmCascades(
        cameraPos, cameraForward, sunDir, 0.12f, 165.0f * thermalState.lodDistanceScale, kCsmResolution);

    CsmUniformBufferGpu csmUbo{};
    for (uint32_t c = 0U; c < kCsmCascadeCount; ++c) {
        std::memcpy(csmUbo.cascadeViewProj[c], csm.lightViewProj[c].m.data(), 64U);
        csmUbo.cascadeSplits[c] = csm.splitDistances[c];
    }
    csmUbo.shadowSettings[0] = 1.0f / static_cast<float>(kCsmResolution);
    csmUbo.shadowSettings[1] = 0.085f;
    csmUbo.shadowSettings[2] = thermalState.atmosphere.enableCsmShadows ? 1.0f : 0.0f;
    csmUbo.shadowSettings[3] = 0.65f;
    std::memcpy(csmUniformMapped_[currentFrame_], &csmUbo, sizeof(csmUbo));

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
    ubo.screenParams[0] = static_cast<float>(swapchainExtent_.width);
    ubo.screenParams[1] = static_cast<float>(swapchainExtent_.height);
    ubo.screenParams[2] = thermalState.drsScale;
    ubo.screenParams[3] = caps_.enableHdr10PqOutput ? 1.0f : 0.0f;
    ubo.jitterParams[0] = jitter.x * 0.25f; ubo.jitterParams[1] = jitter.y * 0.25f;
    ubo.jitterParams[2] = prevJitter_.x; ubo.jitterParams[3] = prevJitter_.y;
    ubo.activeLightCount = std::min(cityLightCount_, thermalState.maxDynamicLights);
    ubo.qualityFlags = static_cast<uint32_t>(thermalState.tier);
    ubo.frameIndex = totalFrameCounter_;
    std::memcpy(frameUniformMapped_[currentFrame_], &ubo, sizeof(ubo));

    prevViewProj_ = vp;
    prevJitter_ = jitter;

    VkCommandBuffer cmd = commandBuffers_[currentFrame_];
    vkResetCommandBuffer(cmd, 0U);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(cmd, &cbi);

    if (caps_.enableGpuTimestamps && timestampQueryPool_ != VK_NULL_HANDLE) {
        vkCmdResetQueryPool(cmd, timestampQueryPool_, currentFrame_ * 2U, 2U);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timestampQueryPool_, currentFrame_ * 2U);
    }

    uint32_t drawCalls = 0U;
    VkDeviceSize vbOffset = 0U;

    // Pass 1: 4-Cascade Stabilized Directional Shadow Maps (skipped gracefully on Severe thermal throttling)
    if (thermalState.atmosphere.enableCsmShadows) {
        VkClearValue csmClear{};
        csmClear.depthStencil = {1.0f, 0U};
        for (uint32_t c = 0U; c < kCsmCascadeCount; ++c) {
            VkRenderPassBeginInfo csmRpbi{};
            csmRpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            csmRpbi.renderPass = csmRenderPass_;
            csmRpbi.framebuffer = csmFramebuffers_[c];
            csmRpbi.renderArea = {{0, 0}, {kCsmResolution, kCsmResolution}};
            csmRpbi.clearValueCount = 1U;
            csmRpbi.pClearValues = &csmClear;

            vkCmdBeginRenderPass(cmd, &csmRpbi, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, csmPipeline_);
            vkCmdPushConstants(cmd, csmPipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0U, 64U, csm.lightViewProj[c].m.data());
            vkCmdBindVertexBuffers(cmd, 0U, 1U, &vertexBuffer_, &vbOffset);
            vkCmdBindIndexBuffer(cmd, indexBuffer_, 0U, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, cityIndexCount_, 1U, 0U, 0, 0U);
            vkCmdEndRenderPass(cmd);
            ++drawCalls;
        }
    }

    // Pass 2: On-Chip TBDR 2-Subpass Deferred PBR + 3D Interior Mapping + 4-Cascade PCF + Physical Sky + AgX HDR
    std::array<VkClearValue, 5> clears{};
    clears[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    clears[1].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    clears[2].color = {{0.5f, 0.5f, 1.0f, 0.0f}};
    clears[3].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    clears[4].depthStencil = {0.0f, 0U};

    VkRenderPassBeginInfo rpbi{};
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = renderPass_;
    rpbi.framebuffer = framebuffers_[imageIndex];
    rpbi.renderArea = {{0, 0}, swapchainExtent_};
    rpbi.clearValueCount = static_cast<uint32_t>(clears.size());
    rpbi.pClearValues = clears.data();

    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{0.0f, 0.0f, static_cast<float>(swapchainExtent_.width), static_cast<float>(swapchainExtent_.height), 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, swapchainExtent_};
    vkCmdSetViewport(cmd, 0U, 1U, &viewport);
    vkCmdSetScissor(cmd, 0U, 1U, &scissor);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufferPipelineLayout_, 0U, 1U, &frameDescSets_[currentFrame_], 0U, nullptr);
    vkCmdBindVertexBuffers(cmd, 0U, 1U, &vertexBuffer_, &vbOffset);
    vkCmdBindIndexBuffer(cmd, indexBuffer_, 0U, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cmd, cityIndexCount_, 1U, 0U, 0, 0U);
    ++drawCalls;

    vkCmdNextSubpass(cmd, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lightingPipeline_);
    std::array<VkDescriptorSet, 2> lSets{frameDescSets_[currentFrame_], inputDescSet_};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lightingPipelineLayout_, 0U, 2U, lSets.data(), 0U, nullptr);
    vkCmdDraw(cmd, 3U, 1U, 0U, 0U);
    ++drawCalls;

    vkCmdEndRenderPass(cmd);

    if (caps_.enableGpuTimestamps && timestampQueryPool_ != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestampQueryPool_, currentFrame_ * 2U + 1U);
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
        resize(swapchainExtent_.width, swapchainExtent_.height);
    } else if (presRes == VK_ERROR_DEVICE_LOST) {
        deviceLost_ = true;
        return false;
    }

    currentFrame_ = (currentFrame_ + 1U) % kFramesInFlight;
    ++totalFrameCounter_;

    const auto frameEnd = std::chrono::steady_clock::now();
    const float frameMs = std::chrono::duration<float, std::milli>(frameEnd - frameStart).count();
    telemetry.recordFrame(frameMs, lastMeasuredGpuMs_, drawCalls, usedRamBytes,
                          thermalState.lastValidHeadroom, thermalState.drsScale);
    return true;
}

} // namespace ryokuen::graphics
