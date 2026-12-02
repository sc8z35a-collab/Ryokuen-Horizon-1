#include "scene_lighting_culler.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace ryokuen::graphics {

namespace {

math::Vec4 normalizePlane(const math::Vec4& p) noexcept {
    const float len = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
    if (len < 1e-6f) {
        return {0.0f, 1.0f, 0.0f, 1000.0f};
    }
    const float inv = 1.0f / len;
    return {p.x * inv, p.y * inv, p.z * inv, p.w * inv};
}

math::Vec4 matrixRow(const math::Mat4& m, int row) noexcept {
    return {m(0, row), m(1, row), m(2, row), m(3, row)};
}

math::Vec4 addVec4(const math::Vec4& a, const math::Vec4& b) noexcept {
    return {a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
}

math::Vec4 subVec4(const math::Vec4& a, const math::Vec4& b) noexcept {
    return {a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w};
}

void districtLightPalette(world::DistrictType district,
                          std::array<float, 3>& primaryRgb,
                          std::array<float, 3>& accentRgb) noexcept {
    switch (district) {
        case world::DistrictType::NeonCore:
            primaryRgb = {0.14f, 0.88f, 1.00f};
            accentRgb  = {1.00f, 0.18f, 0.68f};
            break;
        case world::DistrictType::HarborPort:
            primaryRgb = {0.20f, 0.84f, 0.78f};
            accentRgb  = {1.00f, 0.66f, 0.24f};
            break;
        case world::DistrictType::OldArcade:
            primaryRgb = {1.00f, 0.72f, 0.30f};
            accentRgb  = {0.98f, 0.24f, 0.28f};
            break;
        case world::DistrictType::HillsideResidences:
            primaryRgb = {0.96f, 0.82f, 0.56f};
            accentRgb  = {0.36f, 0.90f, 0.62f};
            break;
        case world::DistrictType::IndustrialPlant:
            primaryRgb = {1.00f, 0.52f, 0.14f};
            accentRgb  = {0.72f, 0.86f, 1.00f};
            break;
    }
}

struct RankedLight {
    world::CityLightGpu light{};
    float score{0.0f};
    uint64_t tieKey{0ULL};
};

} // namespace

FrustumPlanes extractVulkanReverseZFrustum(const math::Mat4& vp) noexcept {
    const math::Vec4 r0 = matrixRow(vp, 0);
    const math::Vec4 r1 = matrixRow(vp, 1);
    const math::Vec4 r2 = matrixRow(vp, 2);
    const math::Vec4 r3 = matrixRow(vp, 3);

    FrustumPlanes out{};
    out.planes[0] = normalizePlane(addVec4(r3, r0)); // Left:   x >= -w
    out.planes[1] = normalizePlane(subVec4(r3, r0)); // Right:  x <=  w
    out.planes[2] = normalizePlane(addVec4(r3, r1)); // Bottom: y >= -w
    out.planes[3] = normalizePlane(subVec4(r3, r1)); // Top:    y <=  w
    out.planes[4] = normalizePlane(r2);              // Far:    z >= 0 (Reverse-Z)
    out.planes[5] = normalizePlane(subVec4(r3, r2)); // Near:   z <= w (Reverse-Z)
    return out;
}

bool sphereIntersectsFrustum(const FrustumPlanes& frustum,
                             const math::Vec3& center,
                             float radius) noexcept {
    const float r = std::max(radius, 0.0f);
    for (const auto& p : frustum.planes) {
        const float dist = p.x * center.x + p.y * center.y + p.z * center.z + p.w;
        if (dist < -r) {
            return false;
        }
    }
    return true;
}

math::Vec3 transformWorldNormalToView(const math::Mat4& view,
                                      const math::Vec3& worldNormal) noexcept {
    const math::Vec3 n{
        view(0, 0) * worldNormal.x + view(1, 0) * worldNormal.y + view(2, 0) * worldNormal.z,
        view(0, 1) * worldNormal.x + view(1, 1) * worldNormal.y + view(2, 1) * worldNormal.z,
        view(0, 2) * worldNormal.x + view(1, 2) * worldNormal.y + view(2, 2) * worldNormal.z
    };
    return math::normalize(n);
}

math::Vec2 skyDirToLutUvHost(const math::Vec3& dir) noexcept {
    const math::Vec3 d = math::normalize(dir);
    float azimuth = std::atan2(d.z, d.x);
    if (azimuth < 0.0f) {
        azimuth += 2.0f * math::kPi;
    }
    const float u = azimuth / (2.0f * math::kPi);
    const float elev = std::asin(std::clamp(d.y, -1.0f, 1.0f));
    const float normElev = elev / (math::kPi * 0.5f);
    const float signVal = (normElev < 0.0f) ? -1.0f : 1.0f;
    const float vSigned = signVal * std::sqrt(std::fabs(normElev));
    const float v = std::clamp(vSigned * 0.5f + 0.5f, 0.005f, 0.995f);
    return {u, v};
}

uint32_t buildArenaCullClusters(
    const std::array<ArenaSlotState, GeometryArenaPlanner::kSlotCount>& slots,
    std::array<ClusterBoundsGpu, GeometryArenaPlanner::kSlotCount>& outClusters,
    float maxVisibleDistanceMeters) noexcept {
    uint32_t count = 0U;
    uint32_t maxDistBits = 0U;
    const float clampedDist = std::clamp(maxVisibleDistanceMeters, 120.0f, 2000.0f);
    std::memcpy(&maxDistBits, &clampedDist, sizeof(float));

    for (uint32_t i = 0U; i < GeometryArenaPlanner::kSlotCount; ++i) {
        const auto& s = slots[i];
        if (!s.occupied || s.indexCount == 0U) {
            continue;
        }
        ClusterBoundsGpu cb{};
        cb.sphereCenterRadius[0] = static_cast<float>(s.coord.x) * world::WorldStreamer::kCellSizeMeters;
        cb.sphereCenterRadius[1] = 36.0f;
        cb.sphereCenterRadius[2] = static_cast<float>(s.coord.z) * world::WorldStreamer::kCellSizeMeters;
        cb.sphereCenterRadius[3] = 225.0f; // Covers 300x300m cell footprint + tall skyline towers
        cb.indexCount = s.indexCount;
        cb.firstIndex = i * GeometryArenaPlanner::kMaxIndicesPerSlot;
        cb.vertexOffset = static_cast<int32_t>(i * GeometryArenaPlanner::kMaxVerticesPerSlot);
        cb.lodMaxDistancePacked = maxDistBits;
        outClusters[count++] = cb;
    }
    return count;
}

uint32_t buildDynamicUrbanLightList(
    const math::Vec3& cameraPos,
    const FrustumPlanes& frustum,
    float timeOfDayHours,
    float rainWetness,
    std::span<const world::CityLightGpu> heroLights,
    std::span<const world::DynamicInstanceGpu> vehicleInstances,
    const world::WorldStreamer& streamer,
    uint32_t maxLights,
    std::array<world::CityLightGpu, 32>& outLights) noexcept {
    const uint32_t cap = std::min(maxLights, 32U);
    if (cap == 0U) {
        return 0U;
    }

    const math::Vec3 sunDir = math::sunDirectionFromTime(timeOfDayHours);
    const float nightFactor = 1.0f - std::clamp((sunDir.y + 0.08f) / 0.33f, 0.0f, 1.0f);
    const float wetBoost = 1.0f + std::clamp(rainWetness, 0.0f, 1.0f) * 0.35f;
    const float urbanScale = (0.42f + 0.88f * nightFactor) * wetBoost;

    std::vector<RankedLight> candidates;
    candidates.reserve(heroLights.size() + vehicleInstances.size() * 2U + 40U);

    auto pushCandidate = [&](const math::Vec3& pos, float radius,
                             float r, float g, float b, float intensity,
                             float priorityWeight, uint64_t tieKey) {
        const float dist = math::length(pos - cameraPos);
        if (dist > radius + 165.0f) {
            return;
        }
        const bool visible = sphereIntersectsFrustum(frustum, pos, radius);
        const float visWeight = visible ? 0.45f : 1.0f;
        world::CityLightGpu cl{};
        cl.posRadius[0] = pos.x;
        cl.posRadius[1] = pos.y;
        cl.posRadius[2] = pos.z;
        cl.posRadius[3] = std::clamp(radius, 2.0f, 45.0f);
        cl.colorIntensity[0] = std::clamp(r, 0.0f, 1.5f);
        cl.colorIntensity[1] = std::clamp(g, 0.0f, 1.5f);
        cl.colorIntensity[2] = std::clamp(b, 0.0f, 1.5f);
        cl.colorIntensity[3] = std::clamp(intensity, 0.0f, 48.0f);
        candidates.push_back({cl, (dist + 1.0f) * visWeight * priorityWeight, tieKey});
    };

    // 1. Player (index 0) and NPC vehicle headlights (-Z forward) & crimson taillights (+Z rear)
    for (size_t i = 0U; i < vehicleInstances.size(); ++i) {
        const auto& v = vehicleInstances[i];
        const math::Vec3 pos{v.currModel[12], v.currModel[13], v.currModel[14]};
        const math::Vec3 rearDir = math::normalize({v.currModel[8], v.currModel[9], v.currModel[10]});
        const math::Vec3 fwdDir = -rearDir;
        const bool isPlayer = (i == 0U);
        const float headIntensity = (isPlayer ? 22.0f : 14.0f) * (0.65f + 0.75f * nightFactor) * wetBoost;
        const float tailIntensity = (isPlayer ? 11.5f : 7.5f) * (0.70f + 0.65f * nightFactor) * wetBoost;

        const math::Vec3 headPos = pos + fwdDir * 4.4f + math::Vec3{0.0f, 0.90f, 0.0f};
        const math::Vec3 tailPos = pos + rearDir * 2.7f + math::Vec3{0.0f, 0.80f, 0.0f};

        pushCandidate(headPos, isPlayer ? 26.0f : 18.0f,
                      0.94f, 0.96f, 1.00f, headIntensity,
                      isPlayer ? 0.12f : 0.65f, 0x10000ULL + static_cast<uint64_t>(i) * 2ULL);
        pushCandidate(tailPos, isPlayer ? 12.0f : 8.5f,
                      1.00f, 0.08f, 0.12f, tailIntensity,
                      isPlayer ? 0.22f : 0.85f, 0x10001ULL + static_cast<uint64_t>(i) * 2ULL);
    }

    // 2. Active 3x3 streamed district streetlamps & neon beacons
    static constexpr std::array<std::array<float, 2>, 4> kCellLightOffsets{{
        {-78.0f, -78.0f}, {78.0f, -78.0f}, {-78.0f, 78.0f}, {78.0f, 78.0f}
    }};
    for (const auto& kv : streamer.activeCells()) {
        const auto& cell = kv.second;
        if (!cell.verified) {
            continue;
        }
        std::array<float, 3> primaryRgb{};
        std::array<float, 3> accentRgb{};
        districtLightPalette(cell.district, primaryRgb, accentRgb);

        const float cx = static_cast<float>(cell.coord.x) * world::WorldStreamer::kCellSizeMeters;
        const float cz = static_cast<float>(cell.coord.z) * world::WorldStreamer::kCellSizeMeters;
        for (size_t k = 0U; k < kCellLightOffsets.size(); ++k) {
            const float wx = cx + kCellLightOffsets[k][0];
            const float wz = cz + kCellLightOffsets[k][1];
            const bool isAccent = ((k & 1U) != 0U);
            const auto& rgb = isAccent ? accentRgb : primaryRgb;
            const float height = isAccent ? 11.5f : 8.2f;
            const float radius = isAccent ? 30.0f : 24.0f;
            const float basePower = isAccent ? 20.0f : 16.0f;
            pushCandidate({wx, height, wz}, radius,
                          rgb[0], rgb[1], rgb[2], basePower * urbanScale,
                          0.92f, (kv.first << 4U) | static_cast<uint64_t>(k));
        }
    }

    // 3. Central hero-slice landmark lights
    for (size_t i = 0U; i < heroLights.size(); ++i) {
        const auto& hl = heroLights[i];
        pushCandidate({hl.posRadius[0], hl.posRadius[1], hl.posRadius[2]},
                      hl.posRadius[3],
                      hl.colorIntensity[0], hl.colorIntensity[1], hl.colorIntensity[2],
                      hl.colorIntensity[3] * urbanScale,
                      0.85f, 0x20000ULL + static_cast<uint64_t>(i));
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const RankedLight& a, const RankedLight& b) {
                  if (a.score != b.score) {
                      return a.score < b.score;
                  }
                  return a.tieKey < b.tieKey;
              });

    const uint32_t outCount = static_cast<uint32_t>(std::min<size_t>(candidates.size(), cap));
    for (uint32_t i = 0U; i < outCount; ++i) {
        outLights[i] = candidates[i].light;
    }
    return outCount;
}

} // namespace ryokuen::graphics
