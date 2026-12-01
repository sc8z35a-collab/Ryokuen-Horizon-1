#pragma once

#include "../core/math.hpp"
#include "../world/dynamic_entities.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace ryokuen::graphics {

struct RtBubbleInstanceEntry {
    uint32_t entityType{0U}; // 0=vehicle, 1=pedestrian
    uint32_t sourceIndex{0U};
    float distanceMeters{0.0f};
    float rowMajor3x4[12]{};
};

struct RtBubbleSelection {
    std::vector<RtBubbleInstanceEntry> dynamicInstances;
    uint32_t totalEvaluated{0U};
    uint32_t culledOutsideBubble{0U};
};

// Host-testable 35m Dynamic Bubble TLAS Selector (Q55:A)
// Filters dynamic vehicles & pedestrians to a strict thermal-safe radius around the camera,
// clamping total TLAS instances to kMaxDynamicRtInstances to bound mobile BVH rebuild time.
inline RtBubbleSelection selectRayQueryBubbleInstances(
    const math::Vec3& cameraPos,
    float maxRadiusMeters,
    uint32_t maxDynamicInstances,
    const std::vector<world::DynamicInstanceGpu>& vehicles,
    const std::vector<world::DynamicInstanceGpu>& pedestrians) {
    RtBubbleSelection out{};
    const float radius = std::clamp(maxRadiusMeters, 5.0f, 60.0f);
    const uint32_t cap = std::min(maxDynamicInstances, 32U);

    auto collect = [&](uint32_t entityType, const std::vector<world::DynamicInstanceGpu>& list) {
        for (uint32_t i = 0U; i < static_cast<uint32_t>(list.size()); ++i) {
            ++out.totalEvaluated;
            const auto& inst = list[i];
            // Column-major mat4 translation lives in indices 12, 13, 14
            const math::Vec3 pos{inst.currModel[12], inst.currModel[13], inst.currModel[14]};
            const float dist = math::length(pos - cameraPos);
            if (dist > radius) {
                ++out.culledOutsideBubble;
                continue;
            }
            RtBubbleInstanceEntry e{};
            e.entityType = entityType;
            e.sourceIndex = i;
            e.distanceMeters = dist;
            // Convert column-major 4x4 to Vulkan VkTransformMatrixKHR row-major 3x4
            e.rowMajor3x4[0]  = inst.currModel[0];  e.rowMajor3x4[1]  = inst.currModel[4];
            e.rowMajor3x4[2]  = inst.currModel[8];  e.rowMajor3x4[3]  = inst.currModel[12];
            e.rowMajor3x4[4]  = inst.currModel[1];  e.rowMajor3x4[5]  = inst.currModel[5];
            e.rowMajor3x4[6]  = inst.currModel[9];  e.rowMajor3x4[7]  = inst.currModel[13];
            e.rowMajor3x4[8]  = inst.currModel[2];  e.rowMajor3x4[9]  = inst.currModel[6];
            e.rowMajor3x4[10] = inst.currModel[10]; e.rowMajor3x4[11] = inst.currModel[14];
            out.dynamicInstances.push_back(e);
        }
    };

    collect(0U, vehicles);
    collect(1U, pedestrians);

    std::sort(out.dynamicInstances.begin(), out.dynamicInstances.end(),
              [](const RtBubbleInstanceEntry& a, const RtBubbleInstanceEntry& b) {
                  return a.distanceMeters < b.distanceMeters;
              });
    if (out.dynamicInstances.size() > cap) {
        out.culledOutsideBubble += static_cast<uint32_t>(out.dynamicInstances.size() - cap);
        out.dynamicInstances.resize(cap);
    }
    return out;
}

} // namespace ryokuen::graphics
