#pragma once

#include "../core/render_graph_governor.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ryokuen::graphics {

using RgResourceId = uint32_t;
constexpr RgResourceId kInvalidRgResource = UINT32_MAX;

enum class RgPassType : uint8_t {
    Compute = 0,
    Shadow = 1,
    Graphics = 2
};

enum class RgUsage : uint8_t {
    Undefined = 0,
    ColorWrite = 1,
    DepthWrite = 2,
    SubpassInputRead = 3,
    SampledRead = 4,
    StorageRead = 5,
    StorageWrite = 6,
    IndirectRead = 7,
    PresentSrc = 8
};

struct RgResourceDesc {
    RgResourceId id{kInvalidRgResource};
    std::string name;
    uint32_t width{1U};
    uint32_t height{1U};
    uint32_t depth{1U};
    uint32_t bytesPerPixel{4U};
    bool isBuffer{false};
    uint64_t bufferBytes{0ULL};
    bool isDepth{false};
    bool transient{true};
    bool external{false};

    [[nodiscard]] uint64_t estimatedByteSize() const noexcept {
        if (isBuffer) {
            return bufferBytes;
        }
        return static_cast<uint64_t>(width) *
               static_cast<uint64_t>(height) *
               static_cast<uint64_t>(depth) *
               static_cast<uint64_t>(bytesPerPixel);
    }
};

struct RgAccess {
    RgResourceId resource{kInvalidRgResource};
    RgUsage usage{RgUsage::Undefined};
};

struct RgPassNode {
    uint32_t id{0U};
    std::string name;
    RgPassType type{RgPassType::Compute};
    bool enabled{true};
    std::vector<RgAccess> reads;
    std::vector<RgAccess> writes;
};

// Exact Vulkan pipeline barrier parameters derived automatically from DAG edges
struct RgBarrier {
    RgResourceId resource{kInvalidRgResource};
    RgUsage beforeUsage{RgUsage::Undefined};
    RgUsage afterUsage{RgUsage::Undefined};
    uint32_t srcStageMask{0U};
    uint32_t dstStageMask{0U};
    uint32_t srcAccessMask{0U};
    uint32_t dstAccessMask{0U};
    uint32_t oldLayout{0U};
    uint32_t newLayout{0U};
    bool isBuffer{false};
};

struct RgMemoryAliasSlot {
    RgResourceId resource{kInvalidRgResource};
    uint32_t poolIndex{0U};
    uint64_t offsetBytes{0ULL};
    uint64_t sizeBytes{0ULL};
    uint32_t firstOrder{0U};
    uint32_t lastOrder{0U};
};

struct CompiledRenderGraph {
    bool valid{false};
    std::string diagnostic;
    std::vector<RgResourceDesc> resources;
    std::vector<RgPassNode> passes;
    std::vector<uint32_t> executionOrder; // Topological order of enabled pass IDs
    std::vector<std::vector<RgBarrier>> prePassBarriers;
    std::vector<RgMemoryAliasSlot> aliasSlots;
    uint64_t unaliasedTransientBytes{0ULL};
    uint64_t aliasedTransientBytes{0ULL};
};

// Declarative Render Graph Builder + DAG Compiler (Q47:A / Q53:A)
// Performs Kahn topological sort, fail-closed cycle detection, automatic barrier/layout synthesis,
// and interval-based transient memory aliasing to minimize RAM/VRAM footprint on Android 17.
class RenderGraphBuilder {
public:
    RgResourceId declareImage(std::string name,
                              uint32_t width,
                              uint32_t height,
                              uint32_t depth,
                              uint32_t bytesPerPixel,
                              bool isDepth,
                              bool transient,
                              bool external = false);

    RgResourceId declareBuffer(std::string name,
                               uint64_t byteSize,
                               bool transient,
                               bool external = false);

    uint32_t addPass(std::string name,
                     RgPassType type,
                     bool enabled,
                     std::vector<RgAccess> reads,
                     std::vector<RgAccess> writes);

    [[nodiscard]] CompiledRenderGraph compile() const;

private:
    std::vector<RgResourceDesc> resources_;
    std::vector<RgPassNode> passes_;
};

// Constructs the complete Phase 3 Ryokuen Horizon 14-pass Render Graph (all 12 compute shaders +
// CSM + TBDR G-Buffer/Deferred + Optional Ray Query + Post AgX/HDR10)
CompiledRenderGraph buildRyokuenPhase3RenderGraph(uint32_t width,
                                                  uint32_t height,
                                                  const core::RenderGraphSchedule& schedule);

} // namespace ryokuen::graphics
