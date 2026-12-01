#pragma once

#include "../core/math.hpp"
#include "city_generator.hpp"
#include "crowd_traffic_ai.hpp"
#include "vehicle_physics.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace ryokuen::world {

// Matches shaders/skinning.comp SkinnedInputVertex layout (64 bytes, std430)
struct SkinnedInputVertexGpu {
    float posUvX[4];
    float normalUvY[4];
    uint32_t joints[4];
    float weights[4];
};
static_assert(sizeof(SkinnedInputVertexGpu) == 64U, "SkinnedInputVertexGpu must match std430");

// Matches shaders/dynamic_entity.vert DynamicInstance layout (160 bytes, std430)
struct DynamicInstanceGpu {
    float currModel[16];
    float prevModel[16];
    float colorTint[4];
    uint32_t meta[4]; // x=entityType(0=vehicle,1=pedestrian), y=flags(bit0=umbrella,bit1=headlights)
};
static_assert(sizeof(DynamicInstanceGpu) == 160U, "DynamicInstanceGpu must match std430");

struct DynamicRigAssets {
    std::vector<CityVertex> vehicleVertices;
    std::vector<uint32_t> vehicleIndices;
    std::vector<SkinnedInputVertexGpu> pedestrianSkinnedVertices;
    std::vector<CityVertex> pedestrianBaseTemplateVertices;
    std::vector<uint32_t> pedestrianIndices;
};

constexpr uint32_t kBonesPerPedestrian = 16U;
constexpr uint32_t kMaxDynamicVehicles = 16U;
constexpr uint32_t kMaxDynamicPedestrians = 48U;

// Procedural Sports GT sports car (ClearCoat + emissive headlights/taillights) and
// 16-bone articulated pedestrian + umbrella rig ready for GPU Compute Skinning.
DynamicRigAssets generateDynamicRigAssets();

// Maintains previous-frame transforms for exact per-object R16G16_SFLOAT Motion Vectors
// and synthesizes procedural 16-bone walking/umbrella palettes for skinning.comp.
class DynamicEntitySceneSync {
public:
    void buildFrameData(const VehiclePhysics& playerCar,
                        const CrowdTrafficSimulation& crowd,
                        float elapsedSeconds);

    [[nodiscard]] const std::vector<DynamicInstanceGpu>& vehicleInstances() const noexcept {
        return vehicleInstances_;
    }
    [[nodiscard]] const std::vector<DynamicInstanceGpu>& pedestrianInstances() const noexcept {
        return pedestrianInstances_;
    }
    [[nodiscard]] const std::vector<math::Mat4>& pedestrianBoneMatrices() const noexcept {
        return boneMatrices_;
    }

private:
    static math::Mat4 composeTransform(const math::Vec3& pos, float yawRad,
                                       float pitchRad = 0.0f, float rollRad = 0.0f) noexcept;

    std::vector<math::Mat4> prevVehicleModels_;
    std::vector<math::Mat4> prevPedModels_;
    std::vector<DynamicInstanceGpu> vehicleInstances_;
    std::vector<DynamicInstanceGpu> pedestrianInstances_;
    std::vector<math::Mat4> boneMatrices_;
};

} // namespace ryokuen::world
