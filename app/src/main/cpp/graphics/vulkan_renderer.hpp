#pragma once

#include "../core/asset_integrity.hpp"
#include "../core/math.hpp"
#include "../core/memory_budget.hpp"
#include "../core/telemetry.hpp"
#include "../core/thermal_governor.hpp"
#include "../world/city_generator.hpp"
#include "csm_calculator.hpp"
#include "vulkan_probe.hpp"

#include <android/asset_manager.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include <array>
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
    uint32_t activeLightCount;
    uint32_t qualityFlags;
    uint32_t frameIndex;
    uint32_t pad0;
};

struct LightUniformBufferGpu {
    world::CityLightGpu lights[32];
};

struct CsmUniformBufferGpu {
    float cascadeViewProj[kCsmCascadeCount][16];
    float cascadeSplits[4];
    float shadowSettings[4]; // x=texelSize, y=normalBias, z=enableCsm(0/1), w=contactShadowStrength
};

class VulkanTbdrRenderer {
public:
    static constexpr uint32_t kFramesInFlight = 2U;
    static constexpr uint32_t kCsmResolution = 1024U;

    VulkanTbdrRenderer() = default;
    ~VulkanTbdrRenderer();

    VulkanTbdrRenderer(const VulkanTbdrRenderer&) = delete;
    VulkanTbdrRenderer& operator=(const VulkanTbdrRenderer&) = delete;

    bool initialize(ANativeWindow* window,
                    AAssetManager* assetManager,
                    const std::string& cacheDir,
                    const world::CityMeshData& cityData,
                    core::MemoryBudgetManager& budget);

    void shutdown();

    bool resize(uint32_t width, uint32_t height);

    bool renderFrame(const math::Mat4& view,
                     const math::Vec3& cameraPos,
                     const math::Vec3& cameraForward,
                     float elapsedSeconds,
                     float timeOfDayHours,
                     float rainWetness,
                     float fogDensity,
                     float exposureEv,
                     const core::QualityControlState& thermalState,
                     core::FrameTelemetry& telemetry,
                     uint64_t usedRamBytes);

    [[nodiscard]] bool isInitialized() const noexcept { return initialized_; }
    [[nodiscard]] bool isDeviceLost() const noexcept { return deviceLost_; }
    [[nodiscard]] const VulkanCapabilityDecision& capabilities() const noexcept { return caps_; }

private:
    struct TransientAttachment {
        VkImage image{VK_NULL_HANDLE};
        VkDeviceMemory memory{VK_NULL_HANDLE};
        VkImageView view{VK_NULL_HANDLE};
        VkFormat format{VK_FORMAT_UNDEFINED};
    };

    bool loadIntegrityManifest();
    bool createInstance();
    bool selectPhysicalDevice();
    bool createLogicalDevice();
    bool createCommandAndSyncObjects();
    bool createStaticCityBuffers(const world::CityMeshData& cityData, core::MemoryBudgetManager& budget);
    bool createCsmResources(core::MemoryBudgetManager& budget);
    void destroyCsmResources();
    bool createDescriptorSetLayoutsAndPool();
    bool loadOrCreatePipelineCache();
    void savePipelineCache() const;

    bool createSwapchainResources();
    void destroySwapchainResources();
    bool createTransientAttachment(VkFormat format, VkImageUsageFlags usage,
                                   VkImageAspectFlags aspect, TransientAttachment& out);
    void destroyTransientAttachment(TransientAttachment& att);

    bool createRenderPass();
    bool createFramebuffers();
    bool createPipelines();
    void updateSubpassInputDescriptors();

    bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                      VkMemoryPropertyFlags properties,
                      VkBuffer& outBuffer, VkDeviceMemory& outMemory);
    uint32_t findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) const;
    bool loadSpirvShaderModule(const char* assetPath, VkShaderModule& outModule) const;

    ANativeWindow* window_{nullptr};
    AAssetManager* assetManager_{nullptr};
    std::string cacheDir_;
    security::AssetIntegrityManifest integrityManifest_{};
    VulkanCapabilityDecision caps_{};

    VkInstance instance_{VK_NULL_HANDLE};
    VkSurfaceKHR surface_{VK_NULL_HANDLE};
    VkPhysicalDevice physicalDevice_{VK_NULL_HANDLE};
    VkDevice device_{VK_NULL_HANDLE};
    VkQueue graphicsQueue_{VK_NULL_HANDLE};
    uint32_t graphicsQueueFamily_{0U};
    float timestampPeriodNs_{0.0f};

    VkSwapchainKHR swapchain_{VK_NULL_HANDLE};
    VkFormat swapchainFormat_{VK_FORMAT_UNDEFINED};
    VkColorSpaceKHR swapchainColorSpace_{VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    VkExtent2D swapchainExtent_{0U, 0U};
    std::vector<VkImage> swapchainImages_;
    std::vector<VkImageView> swapchainImageViews_;

    // On-chip TBDR G-Buffer (transient, lazily allocated when supported)
    TransientAttachment gbuf0_;
    TransientAttachment gbuf1_;
    TransientAttachment gbuf2_;
    TransientAttachment depth_;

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

    VkRenderPass renderPass_{VK_NULL_HANDLE};
    std::vector<VkFramebuffer> framebuffers_;

    VkDescriptorSetLayout frameDescSetLayout_{VK_NULL_HANDLE};
    VkDescriptorSetLayout inputDescSetLayout_{VK_NULL_HANDLE};
    VkDescriptorPool descriptorPool_{VK_NULL_HANDLE};
    std::array<VkDescriptorSet, kFramesInFlight> frameDescSets_{};
    VkDescriptorSet inputDescSet_{VK_NULL_HANDLE};

    VkPipelineCache pipelineCache_{VK_NULL_HANDLE};
    VkPipelineLayout gbufferPipelineLayout_{VK_NULL_HANDLE};
    VkPipeline gbufferPipeline_{VK_NULL_HANDLE};
    VkPipelineLayout lightingPipelineLayout_{VK_NULL_HANDLE};
    VkPipeline lightingPipeline_{VK_NULL_HANDLE};

    VkBuffer vertexBuffer_{VK_NULL_HANDLE};
    VkDeviceMemory vertexMemory_{VK_NULL_HANDLE};
    VkBuffer indexBuffer_{VK_NULL_HANDLE};
    VkDeviceMemory indexMemory_{VK_NULL_HANDLE};
    uint32_t cityIndexCount_{0U};

    VkBuffer lightBuffer_{VK_NULL_HANDLE};
    VkDeviceMemory lightMemory_{VK_NULL_HANDLE};
    uint32_t cityLightCount_{0U};

    std::array<VkBuffer, kFramesInFlight> frameUniformBuffers_{};
    std::array<VkDeviceMemory, kFramesInFlight> frameUniformMemories_{};
    std::array<void*, kFramesInFlight> frameUniformMapped_{};

    std::array<VkBuffer, kFramesInFlight> csmUniformBuffers_{};
    std::array<VkDeviceMemory, kFramesInFlight> csmUniformMemories_{};
    std::array<void*, kFramesInFlight> csmUniformMapped_{};

    VkCommandPool commandPool_{VK_NULL_HANDLE};
    std::array<VkCommandBuffer, kFramesInFlight> commandBuffers_{};
    std::array<VkSemaphore, kFramesInFlight> imageAvailableSems_{};
    std::array<VkSemaphore, kFramesInFlight> renderFinishedSems_{};
    std::array<VkFence, kFramesInFlight> inFlightFences_{};
    VkQueryPool timestampQueryPool_{VK_NULL_HANDLE};

    math::Mat4 prevViewProj_{};
    math::Vec2 prevJitter_{0.0f, 0.0f};
    uint32_t currentFrame_{0U};
    uint32_t totalFrameCounter_{0U};
    float lastMeasuredGpuMs_{0.0f};
    bool initialized_{false};
    bool deviceLost_{false};
};

} // namespace ryokuen::graphics
