#pragma once

#include "../core/memory_budget.hpp"
#include "../world/world_streamer.hpp"

#include <array>
#include <cstdint>
#include <vector>

#ifdef __ANDROID__
#include <vulkan/vulkan.h>
#endif

namespace ryokuen::graphics {

// GPU per-instance payload for 1-draw-call Octahedral HLOD distant skyline rendering (48 bytes)
struct HlodInstanceGpu {
    float centerAndHalfExtent[4]; // xyz=cell center world pos, w=halfExtentXZ
    float tintAndHeight[4];       // rgb=district dominant tint, w=skylineHeight
    float octantAndDistrict[4];   // x=activeOctant(0..7), y=district(0..4), z=azimuthRad, w=emissiveScale
};
static_assert(sizeof(HlodInstanceGpu) == 48U, "HlodInstanceGpu must stay tightly packed at 48 bytes");

struct ArenaSlotState {
    bool occupied{false};
    bool retired{false};
    uint64_t cellKey{0ULL};
    world::CellCoord coord{};
    uint32_t vertexCount{0U};
    uint32_t indexCount{0U};
    uint64_t lastUsedFrame{0ULL};
    uint64_t retiredAtFrame{0ULL};
};

struct ArenaUploadJob {
    uint32_t slotIndex{0U};
    uint64_t cellKey{0ULL};
    world::CellCoord coord{};
    uint32_t vertexCount{0U};
    uint32_t indexCount{0U};
    uint64_t vertexByteOffset{0ULL};
    uint64_t indexByteOffset{0ULL};
};

// Pure host-testable 9-Slot Pre-Allocated GPU Geometry Arena Planner (Q63:A, Phase 16 Q130:A)
// Guarantees zero dynamic vkAllocateMemory during gameplay, bounded 1-cell/frame staging DMA,
// strict per-slot vertex/index budget enforcement, and kFramesInFlight=2 retirement quarantine.
class GeometryArenaPlanner {
public:
    static constexpr uint32_t kSlotCount = 9U; // 3x3 active streaming window
    static constexpr uint64_t kQuarantineFrames = 2ULL; // Matches kFramesInFlight=2 to block in-flight DMA overwrite
    static constexpr uint32_t kMaxVerticesPerSlot = world::WorldStreamer::kMaxVerticesPerCell;
    static constexpr uint32_t kMaxIndicesPerSlot = world::WorldStreamer::kMaxIndicesPerCell;
    static constexpr uint32_t kMaxHlodInstances = 25U;
    static constexpr uint64_t kSlotVertexStrideBytes =
        static_cast<uint64_t>(kMaxVerticesPerSlot) * sizeof(world::CityVertex);
    static constexpr uint64_t kSlotIndexStrideBytes =
        static_cast<uint64_t>(kMaxIndicesPerSlot) * sizeof(uint32_t);
    static constexpr uint64_t kTotalVertexArenaBytes = kSlotCount * kSlotVertexStrideBytes;
    static constexpr uint64_t kTotalIndexArenaBytes = kSlotCount * kSlotIndexStrideBytes;
    static constexpr uint64_t kStagingSlotBytes = kSlotVertexStrideBytes + kSlotIndexStrideBytes;

    GeometryArenaPlanner() noexcept = default;

    void reset() noexcept;

    // Synchronizes resident slots with WorldStreamer active cells, returning up to maxUploadsPerFrame
    // DMA upload jobs for newly-streamed cells (zero allocations, zero duplicate uploads, zero in-flight reuse).
    std::vector<ArenaUploadJob> syncWithStreamer(const world::WorldStreamer& streamer,
                                                 uint64_t frameTick,
                                                 uint32_t maxUploadsPerFrame = 1U);

    // Converts WorldStreamer distant HLOD proxies into tightly packed GPU instance payloads
    static uint32_t packHlodInstances(const std::vector<world::OctahedralHlodProxy>& proxies,
                                      std::array<HlodInstanceGpu, kMaxHlodInstances>& outInstances) noexcept;

    [[nodiscard]] const std::array<ArenaSlotState, kSlotCount>& slots() const noexcept { return slots_; }
    [[nodiscard]] uint32_t occupiedSlotCount() const noexcept;
    [[nodiscard]] uint32_t quarantinedSlotCount() const noexcept;
    [[nodiscard]] uint32_t pendingUploadCount() const noexcept { return pendingUploads_; }
    [[nodiscard]] uint64_t totalUploads() const noexcept { return totalUploads_; }
    [[nodiscard]] uint64_t totalEvictions() const noexcept { return totalEvictions_; }

private:
    std::array<ArenaSlotState, kSlotCount> slots_{};
    uint32_t pendingUploads_{0U};
    uint64_t totalUploads_{0ULL};
    uint64_t totalEvictions_{0ULL};
};

#ifdef __ANDROID__
// Live Android Vulkan 9-Slot Device-Local Geometry Arena + Ring Staging DMA + 1-Draw-Call HLOD Skyline (Q63:A)
class VulkanGeometryArena {
public:
    static constexpr uint32_t kFramesInFlight = 2U;

    VulkanGeometryArena() = default;
    ~VulkanGeometryArena() = default;

    VulkanGeometryArena(const VulkanGeometryArena&) = delete;
    VulkanGeometryArena& operator=(const VulkanGeometryArena&) = delete;

    bool initialize(VkPhysicalDevice physDevice,
                    VkDevice device,
                    core::MemoryBudgetManager& budget,
                    bool enableRayTracingInput = false);

    void shutdown(VkDevice device) noexcept;

    // Records ring-buffered staging DMA transfers for up to 1 newly-streamed cell per frame
    // and updates distant octahedral HLOD instance payloads (zero dynamic memory allocations).
    void recordUploadsAndSync(VkCommandBuffer cmd,
                              uint32_t frameIdx,
                              const world::WorldStreamer& streamer,
                              uint64_t frameTick);

    // Draws all currently resident uploaded 3x3 streamed cells from the single pre-allocated arena (CPU fallback / CSM)
    void recordDrawStreamedCells(VkCommandBuffer cmd, uint32_t& ioDrawCalls) const;

    // GPU-driven 1-call indirect count draw over the unified 9-slot arena using gpu_cull.comp output (Q73:A)
    void recordDrawStreamedCellsIndirectCount(VkCommandBuffer cmd,
                                              VkBuffer indirectCmdBuffer,
                                              VkBuffer drawCountBuffer,
                                              uint32_t maxDrawCount,
                                              PFN_vkCmdDrawIndexedIndirectCount pfnDrawIndirectCount,
                                              uint32_t& ioDrawCalls) const;

    // Draws all distant outer cells (up to 16) in a single instanced Octahedral HLOD skyline draw call
    void recordDrawHlodSkyline(VkCommandBuffer cmd,
                               uint32_t frameIdx,
                               VkPipeline hlodPipeline,
                               VkPipelineLayout pipelineLayout,
                               VkDescriptorSet frameDescSet,
                               uint32_t& ioDrawCalls) const;

    [[nodiscard]] bool isInitialized() const noexcept { return initialized_; }
    [[nodiscard]] uint32_t residentSlotCount() const noexcept { return planner_.occupiedSlotCount(); }
    [[nodiscard]] uint32_t activeHlodCount() const noexcept { return activeHlodCount_; }
    [[nodiscard]] bool hasPendingUploads() const noexcept { return planner_.pendingUploadCount() > 0U; }
    [[nodiscard]] VkBuffer vertexBuffer() const noexcept { return vertexArena_.buffer; }
    [[nodiscard]] VkBuffer indexBuffer() const noexcept { return indexArena_.buffer; }
    [[nodiscard]] const std::array<ArenaSlotState, GeometryArenaPlanner::kSlotCount>& slots() const noexcept {
        return planner_.slots();
    }
    [[nodiscard]] uint64_t totalArenaBytes() const noexcept {
        return GeometryArenaPlanner::kTotalVertexArenaBytes + GeometryArenaPlanner::kTotalIndexArenaBytes;
    }

private:
    struct ArenaBuffer {
        VkBuffer buffer{VK_NULL_HANDLE};
        VkDeviceMemory memory{VK_NULL_HANDLE};
        void* mapped{nullptr};
        VkDeviceSize size{0ULL};
    };

    uint32_t findMemoryType(VkPhysicalDevice physDevice,
                            uint32_t typeFilter,
                            VkMemoryPropertyFlags properties) const;
    bool createBuffer(VkPhysicalDevice physDevice,
                      VkDevice device,
                      VkDeviceSize size,
                      VkBufferUsageFlags usage,
                      VkMemoryPropertyFlags properties,
                      bool keepMapped,
                      ArenaBuffer& out);
    void destroyBuffer(VkDevice device, ArenaBuffer& buf) noexcept;
    bool buildHlodUnitSkylineMesh(VkPhysicalDevice physDevice, VkDevice device);

    GeometryArenaPlanner planner_{};
    core::MemoryBudgetManager* budgetRef_{nullptr};
    core::GpuBudgetTracker budgetTracker_{};
    ArenaBuffer vertexArena_{};
    ArenaBuffer indexArena_{};
    std::array<ArenaBuffer, kFramesInFlight> stagingRing_{};
    ArenaBuffer hlodUnitVb_{};
    ArenaBuffer hlodUnitIb_{};
    std::array<ArenaBuffer, kFramesInFlight> hlodInstanceBuffers_{};
    uint32_t hlodUnitIndexCount_{0U};
    uint32_t activeHlodCount_{0U};
    bool rtInputEnabled_{false};
    bool initialized_{false};
};
#endif

} // namespace ryokuen::graphics
