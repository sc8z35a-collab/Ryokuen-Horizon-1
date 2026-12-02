#pragma once

#include "../core/math.hpp"
#include "city_generator.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace ryokuen::world {

enum class DistrictType : uint8_t {
    NeonCore = 0,
    HarborPort = 1,
    OldArcade = 2,
    HillsideResidences = 3,
    IndustrialPlant = 4
};

struct CellCoord {
    int32_t x{0};
    int32_t z{0};

    bool operator==(const CellCoord& o) const noexcept { return x == o.x && z == o.z; }
};

// Signed/hashed binary chunk header for cell streaming boundary defense (Q59:A)
struct WorldChunkHeader {
    uint32_t magic{0x434B5952U}; // "RYKC"
    uint32_t version{1U};
    int32_t cellX{0};
    int32_t cellZ{0};
    uint32_t district{0U};
    uint32_t vertexCount{0U};
    uint32_t indexCount{0U};
    uint32_t colliderCount{0U};
    uint32_t payloadBytes{0U};
    std::array<uint8_t, 32> sha256{};
};

// Octahedral 8-direction billboard/silhouette HLOD impostor proxy for distant skyline cells (Q57:A, Q63:A)
struct OctahedralHlodProxy {
    CellCoord cell{};
    DistrictType district{DistrictType::NeonCore};
    math::Vec3 centerWorld{};
    float halfExtentXZ{140.0f};
    float skylineHeight{48.0f};
    std::array<float, 4> dominantTint{0.25f, 0.35f, 0.45f, 1.0f};
    uint8_t activeOctantDir{0U}; // 0..7 selected from camera azimuth
};

struct StreamedCellData {
    CellCoord coord{};
    DistrictType district{DistrictType::NeonCore};
    CityMeshData mesh{};
    uint64_t approximateBytes{0ULL};
    bool verified{false};
};

// 5-District 2.25 km^2 (5x5 grid x 300m cells = 1500m x 1500m) Asynchronous/Budgeted Cell Streamer
// Maintains a 3x3 high-detail active window around player + octahedral HLOD impostors for distant cells,
// enforcing fail-closed chunk SHA-256 & geometry budget hard-clamps (Q57:A / Q59:A / Q63:A).
class WorldStreamer {
public:
    static constexpr int32_t kGridMin = -2;
    static constexpr int32_t kGridMax = 2; // 5x5 = 25 cells = 2.25 km^2
    static constexpr float kCellSizeMeters = 300.0f;
    static constexpr float kWorldHalfExtentMeters = 750.0f; // 2.5 * 300m = 1500m span [-750, +750]
    static constexpr float kPlayableBoundMeters = 735.0f;   // 15m coastal seawall margin [-735, +735]
    static constexpr uint32_t kMaxVerticesPerCell = 16384U;
    static constexpr uint32_t kMaxIndicesPerCell = 49152U;
    static constexpr uint32_t kMaxCollidersPerCell = 128U;
    static constexpr uint32_t kMaxChunkBytes = 2U * 1024U * 1024U; // 2 MiB hard DoS cap

    explicit WorldStreamer(uint32_t worldSeed = 20290417U) noexcept;

    [[nodiscard]] static CellCoord worldToCell(const math::Vec3& worldPos) noexcept;
    [[nodiscard]] static DistrictType districtForCell(CellCoord c) noexcept;
    [[nodiscard]] static const char* districtName(DistrictType d) noexcept;
    [[nodiscard]] static uint8_t computeOctantDirection(const math::Vec3& cameraPos,
                                                        const math::Vec3& cellCenter) noexcept;
    [[nodiscard]] static uint64_t cellKey(CellCoord c) noexcept;

    // Deterministic chunk generation -> verified binary chunk serialization -> fail-closed validation
    [[nodiscard]] static std::vector<std::byte> serializeVerifiedCellChunk(CellCoord coord, uint32_t worldSeed);
    [[nodiscard]] static bool validateAndDeserializeChunk(std::span<const std::byte> chunkBytes,
                                                          StreamedCellData& outCell);

    // Budgeted per-frame streaming step (evicts cells outside 3x3 window, loads <= maxLoadsPerTick)
    // Returns number of cells loaded/evicted this tick.
    uint32_t update(const math::Vec3& playerPos, uint32_t maxLoadsPerTick = 1U);

    // Emergency memory purge hook for Android 17 TRIGGER_TYPE_ANOMALY / onTrimMemory
    void evictAll() noexcept;

    [[nodiscard]] uint32_t activeCellCount() const noexcept { return static_cast<uint32_t>(activeCells_.size()); }
    [[nodiscard]] uint32_t targetWindowCellCount() const noexcept;
    [[nodiscard]] bool isStreamingBusy() const noexcept { return activeCellCount() < targetWindowCellCount(); }
    [[nodiscard]] uint64_t worldRevision() const noexcept { return worldRevision_; }
    [[nodiscard]] uint32_t rejectedChunkCount() const noexcept { return rejectedChunks_; }
    [[nodiscard]] uint64_t totalResidentBytes() const noexcept;
    [[nodiscard]] DistrictType currentDistrict() const noexcept { return currentDistrict_; }
    [[nodiscard]] CellCoord currentCenterCell() const noexcept { return currentCenter_; }
    [[nodiscard]] const std::unordered_map<uint64_t, StreamedCellData>& activeCells() const noexcept {
        return activeCells_;
    }
    [[nodiscard]] const std::vector<OctahedralHlodProxy>& distantHlodProxies() const noexcept {
        return hlodProxies_;
    }

    // Collects merged colliders from currently resident 3x3 cells for collision & vehicle queries
    void gatherActiveColliders(std::vector<AabbCollider>& outColliders) const;

private:
    static CityMeshData generateDistrictCellMesh(CellCoord coord, DistrictType district, uint32_t worldSeed);

    uint32_t worldSeed_{20290417U};
    CellCoord currentCenter_{0, 0};
    DistrictType currentDistrict_{DistrictType::NeonCore};
    std::unordered_map<uint64_t, StreamedCellData> activeCells_;
    std::vector<OctahedralHlodProxy> hlodProxies_;
    uint64_t worldRevision_{0ULL};
    uint32_t rejectedChunks_{0U};
};

} // namespace ryokuen::world
