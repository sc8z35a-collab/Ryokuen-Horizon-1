#pragma once

#include "../core/math.hpp"

#include <cstdint>
#include <vector>

namespace ryokuen::world {

struct CityVertex {
    float pos[3];
    float normal[3];
    float uv[2];
    float baseColor[4];
    float materialParams[4]; // metallic, roughness, shadingModel(0..3), emissiveIntensity
};

struct CityLightGpu {
    float posRadius[4];       // xyz=worldPos, w=radius
    float colorIntensity[4];  // rgb=linearColor, w=intensity
    // xyz=normalized light emission direction, w=cos(outerHalfAngle); w <= -1.0f denotes isotropic point light (Q86:A)
    float spotDirCosAngle[4]{0.0f, -1.0f, 0.0f, -2.0f};
};
static_assert(sizeof(CityLightGpu) == 48U, "CityLightGpu must match std140 48-byte layout in GLSL shaders");

struct ClusterBoundsGpu {
    float sphereCenterRadius[4];
    uint32_t indexCount;
    uint32_t firstIndex;
    int32_t vertexOffset;
    uint32_t lodMaxDistancePacked;
};

struct AabbCollider {
    math::Vec3 minBounds;
    math::Vec3 maxBounds;
    bool isVehicleTrigger{false};
};

struct CityMeshData {
    std::vector<CityVertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<CityLightGpu> lights;
    std::vector<ClusterBoundsGpu> clusters;
    std::vector<AabbCollider> colliders;

    [[nodiscard]] uint64_t approximateByteSize() const noexcept {
        return static_cast<uint64_t>(vertices.size()) * sizeof(CityVertex)
             + static_cast<uint64_t>(indices.size()) * sizeof(uint32_t)
             + static_cast<uint64_t>(lights.size()) * sizeof(CityLightGpu)
             + static_cast<uint64_t>(clusters.size()) * sizeof(ClusterBoundsGpu)
             + static_cast<uint64_t>(colliders.size()) * sizeof(AabbCollider);
    }
};

// Procedurally synthesizes the Phase 1 vertical slice of Ryokuen City:
// "Kuroshio Pier <-> Irodori Cross Boundary" (~320m x 320m high-density district)
CityMeshData generateRyokuenVerticalSlice(uint32_t deterministicSeed = 20290417U);

} // namespace ryokuen::world
