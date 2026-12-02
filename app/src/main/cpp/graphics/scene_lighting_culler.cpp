#include "scene_lighting_culler.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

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

    std::array<RankedLight, 32> topLights{};
    uint32_t topCount = 0U;

    auto isBetterRank = [](const RankedLight& a, const RankedLight& b) noexcept -> bool {
        if (a.score != b.score) {
            return a.score < b.score;
        }
        return a.tieKey < b.tieKey;
    };

    auto pushCandidate = [&](const math::Vec3& pos, float radius,
                             float r, float g, float b, float intensity,
                             const math::Vec3& spotDir, float cosOuterHalfAngle,
                             float priorityWeight, uint64_t tieKey) noexcept {
        const float dist = math::length(pos - cameraPos);
        if (!std::isfinite(dist) || dist > radius + 165.0f) {
            return;
        }
        const bool visible = sphereIntersectsFrustum(frustum, pos, radius);
        const float visWeight = visible ? 0.45f : 1.0f;
        const float score = (dist + 1.0f) * visWeight * priorityWeight;
        if (!std::isfinite(score)) {
            return;
        }

        // Fast reject before building CityLightGpu if stack Top-K buffer is full and worse than tail
        if (topCount == cap) {
            const auto& worst = topLights[topCount - 1U];
            if (score > worst.score || (score == worst.score && tieKey >= worst.tieKey)) {
                return;
            }
        }

        world::CityLightGpu cl{};
        cl.posRadius[0] = pos.x;
        cl.posRadius[1] = pos.y;
        cl.posRadius[2] = pos.z;
        cl.posRadius[3] = std::clamp(radius, 2.0f, 45.0f);
        cl.colorIntensity[0] = std::clamp(r, 0.0f, 1.5f);
        cl.colorIntensity[1] = std::clamp(g, 0.0f, 1.5f);
        cl.colorIntensity[2] = std::clamp(b, 0.0f, 1.5f);
        cl.colorIntensity[3] = std::clamp(intensity, 0.0f, 48.0f);
        const math::Vec3 nSpot = math::normalize(spotDir);
        cl.spotDirCosAngle[0] = nSpot.x;
        cl.spotDirCosAngle[1] = nSpot.y;
        cl.spotDirCosAngle[2] = nSpot.z;
        cl.spotDirCosAngle[3] = cosOuterHalfAngle;

        const RankedLight item{cl, score, tieKey};
        uint32_t insertPos = topCount;
        while (insertPos > 0U && isBetterRank(item, topLights[insertPos - 1U])) {
            if (insertPos < cap) {
                topLights[insertPos] = topLights[insertPos - 1U];
            }
            --insertPos;
        }
        if (insertPos < cap) {
            topLights[insertPos] = item;
            if (topCount < cap) {
                ++topCount;
            }
        }
    };

    // 1. Player (index 0) and NPC vehicle directional headlights (-Z forward cone) & crimson taillights (+Z rear cone, Q86:A, Q117:A)
    constexpr float kHeadlightCosOuter = 0.898794f; // cos(26 deg) focused forward beam
    constexpr float kTaillightCosOuter = 0.573576f; // cos(55 deg) broad crimson rear glow
    constexpr math::Vec3 kIsotropicDir{0.0f, -1.0f, 0.0f};
    constexpr float kIsotropicSentinel = -2.0f;

    for (size_t i = 0U; i < vehicleInstances.size(); ++i) {
        const auto& v = vehicleInstances[i];
        const math::Vec3 pos{v.currModel[12], v.currModel[13], v.currModel[14]};
        const math::Vec3 rearDir = math::normalize({v.currModel[8], v.currModel[9], v.currModel[10]});
        const math::Vec3 fwdDir = -rearDir;
        const bool isPlayer = (i == 0U);
        const bool isBraking = ((v.meta[1] & 4U) != 0U);
        const float headIntensity = (isPlayer ? 28.0f : 18.0f) * (0.65f + 0.75f * nightFactor) * wetBoost;
        const float baseTail = (isPlayer ? 13.0f : 8.5f) * (0.70f + 0.65f * nightFactor) * wetBoost;
        const float tailIntensity = isBraking ? std::min(baseTail * 2.35f, 48.0f) : baseTail;
        const float tailRadius = (isPlayer ? 14.0f : 9.5f) + (isBraking ? 4.5f : 0.0f);
        const float tailPriority = (isPlayer ? 0.22f : 0.85f) * (isBraking ? 0.78f : 1.0f);

        // Place emitter right at bumper lens and tilt beam slightly downward toward wet asphalt
        const math::Vec3 headPos = pos + fwdDir * 2.35f + math::Vec3{0.0f, 0.78f, 0.0f};
        const math::Vec3 tailPos = pos + rearDir * 2.35f + math::Vec3{0.0f, 0.76f, 0.0f};
        const math::Vec3 headBeamDir = math::normalize({fwdDir.x, fwdDir.y - 0.12f, fwdDir.z});
        const math::Vec3 tailBeamDir = math::normalize({rearDir.x, rearDir.y - 0.08f, rearDir.z});

        pushCandidate(headPos, isPlayer ? 32.0f : 22.0f,
                      0.94f, 0.96f, 1.00f, headIntensity,
                      headBeamDir, kHeadlightCosOuter,
                      isPlayer ? 0.12f : 0.65f, 0x10000ULL + static_cast<uint64_t>(i) * 2ULL);
        pushCandidate(tailPos, tailRadius,
                      1.00f, isBraking ? 0.12f : 0.08f, isBraking ? 0.09f : 0.12f, tailIntensity,
                      tailBeamDir, kTaillightCosOuter,
                      tailPriority, 0x10001ULL + static_cast<uint64_t>(i) * 2ULL);
    }

    // 2. Active 3x3 streamed district streetlamps & neon beacons (isotropic point lights)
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
                          kIsotropicDir, kIsotropicSentinel,
                          0.92f, (kv.first << 4U) | static_cast<uint64_t>(k));
        }
    }

    // 3. Central hero-slice landmark & parked-car lights (preserve authored spotDirCosAngle)
    for (size_t i = 0U; i < heroLights.size(); ++i) {
        const auto& hl = heroLights[i];
        pushCandidate({hl.posRadius[0], hl.posRadius[1], hl.posRadius[2]},
                      hl.posRadius[3],
                      hl.colorIntensity[0], hl.colorIntensity[1], hl.colorIntensity[2],
                      hl.colorIntensity[3] * urbanScale,
                      {hl.spotDirCosAngle[0], hl.spotDirCosAngle[1], hl.spotDirCosAngle[2]},
                      hl.spotDirCosAngle[3],
                      0.85f, 0x20000ULL + static_cast<uint64_t>(i));
    }

    for (uint32_t i = 0U; i < topCount; ++i) {
        outLights[i] = topLights[i].light;
    }
    return topCount;
}

float computeSpotConeAttenuation(const math::Vec3& lightPos,
                                 const math::Vec3& spotDir,
                                 float cosOuterHalfAngle,
                                 const math::Vec3& samplePos) noexcept {
    if (!std::isfinite(cosOuterHalfAngle) || cosOuterHalfAngle <= -0.99f) {
        return 1.0f; // Isotropic point light sentinel
    }
    const math::Vec3 lightToSample = samplePos - lightPos;
    const float dist = math::length(lightToSample);
    if (dist < 1e-4f) {
        return 1.0f;
    }
    const math::Vec3 toSampleDir = lightToSample * (1.0f / dist);
    const math::Vec3 nSpot = math::normalize(spotDir);
    const float cosTheta = math::dot(toSampleDir, nSpot);
    const float cosOuter = std::clamp(cosOuterHalfAngle, -0.95f, 0.995f);
    // Smooth inner penumbra ~35% inside the outer cone toward axis
    const float cosInner = std::min(cosOuter + (1.0f - cosOuter) * 0.35f, 0.999f);
    const float t = std::clamp((cosTheta - cosOuter) / std::max(cosInner - cosOuter, 1e-4f), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

DrsViewportState computeDrsViewport(uint32_t displayWidth,
                                    uint32_t displayHeight,
                                    float requestedScale) noexcept {
    DrsViewportState s{};
    s.displayWidth = std::max(displayWidth, 1U);
    s.displayHeight = std::max(displayHeight, 1U);
    s.allocHalfWidth = std::max(s.displayWidth / 2U, 1U);
    s.allocHalfHeight = std::max(s.displayHeight / 2U, 1U);

    const float safeScale = std::isfinite(requestedScale) ? requestedScale : 1.0f;
    s.effectiveScale = std::clamp(safeScale, 0.65f, 1.0f);

    auto quantizeEven = [](uint32_t fullDim, float scale) noexcept -> uint32_t {
        if (fullDim <= 2U) {
            return fullDim;
        }
        const auto scaled = static_cast<uint32_t>(std::floor(static_cast<float>(fullDim) * scale));
        const uint32_t even = scaled & ~1U;
        return std::clamp(even, 2U, fullDim);
    };

    s.renderWidth = (s.effectiveScale >= 0.999f) ? s.displayWidth : quantizeEven(s.displayWidth, s.effectiveScale);
    s.renderHeight = (s.effectiveScale >= 0.999f) ? s.displayHeight : quantizeEven(s.displayHeight, s.effectiveScale);
    s.halfRenderWidth = std::clamp(s.renderWidth / 2U, 1U, s.allocHalfWidth);
    s.halfRenderHeight = std::clamp(s.renderHeight / 2U, 1U, s.allocHalfHeight);

    const float dw = static_cast<float>(s.displayWidth);
    const float dh = static_cast<float>(s.displayHeight);
    const float rw = static_cast<float>(s.renderWidth);
    const float rh = static_cast<float>(s.renderHeight);
    s.fullUvScaleX = rw / dw;
    s.fullUvScaleY = rh / dh;
    s.fullUvMaxX = std::clamp((rw - 0.5f) / dw, 0.0f, 1.0f);
    s.fullUvMaxY = std::clamp((rh - 0.5f) / dh, 0.0f, 1.0f);

    const float ahw = static_cast<float>(s.allocHalfWidth);
    const float ahh = static_cast<float>(s.allocHalfHeight);
    const float hrw = static_cast<float>(s.halfRenderWidth);
    const float hrh = static_cast<float>(s.halfRenderHeight);
    s.halfUvScaleX = hrw / ahw;
    s.halfUvScaleY = hrh / ahh;
    s.halfUvMaxX = std::clamp((hrw - 0.5f) / ahw, 0.0f, 1.0f);
    s.halfUvMaxY = std::clamp((hrh - 0.5f) / ahh, 0.0f, 1.0f);
    return s;
}

bool shouldRenderDynamicShadowsForCascade(uint32_t cascadeIndex,
                                          core::ThermalTier tier,
                                          bool csmEnabled) noexcept {
    if (!csmEnabled || cascadeIndex >= 2U) {
        return false;
    }
    return tier == core::ThermalTier::Nominal ||
           tier == core::ThermalTier::Light ||
           tier == core::ThermalTier::Moderate;
}

float computeFroxelSliceZHost(float reverseZDepth,
                              float cameraNear,
                              float fogNear,
                              float fogMaxDist) noexcept {
    const float camNear = std::max(cameraNear, 0.01f);
    const float fNear = std::max(fogNear, 0.05f);
    const float fMax = std::max(fogMaxDist, fNear + 1.0f);
    const float clampedDepth = std::max(std::isfinite(reverseZDepth) ? reverseZDepth : 1e-5f, 1e-5f);
    const float linearDist = camNear / clampedDepth;
    const float clampedDist = std::clamp(linearDist, fNear, fMax);
    return std::clamp(std::log(clampedDist / fNear) / std::log(fMax / fNear), 0.0f, 1.0f);
}

ExposureStateGpu evaluateAutoExposureReduceHost(std::span<const uint32_t, 256> histogramBins,
                                                float prevAdaptedExposure,
                                                const ExposureReducePushGpu& params) noexcept {
    ExposureStateGpu out{};
    const float minExp = std::max(params.minExposure, 0.05f);
    const float maxExp = std::max(params.maxExposure, minExp);
    const float fallbackExp = std::clamp(
        std::isfinite(params.cpuFallbackExposure) ? params.cpuFallbackExposure : 1.0f,
        minExp, maxExp);
    const float prevExp = std::clamp(
        std::isfinite(prevAdaptedExposure) ? prevAdaptedExposure : fallbackExp,
        minExp, maxExp);

    if (params.enableGpuAdaptation == 0U) {
        out.adaptedExposure = fallbackExp;
        out.avgLuminance = params.keyValue / std::max(fallbackExp, 1e-4f);
        out.targetExposure = fallbackExp;
        return out;
    }

    uint64_t totalNonZeroPixels = 0ULL;
    for (uint32_t i = 1U; i < 256U; ++i) {
        totalNonZeroPixels += static_cast<uint64_t>(histogramBins[i]);
    }
    if (totalNonZeroPixels == 0ULL) {
        out.adaptedExposure = fallbackExp;
        out.avgLuminance = params.keyValue / std::max(fallbackExp, 1e-4f);
        out.targetExposure = fallbackExp;
        return out;
    }

    const float lowPct = std::clamp(params.lowPercentile, 0.0f, 0.45f);
    const float highPct = std::clamp(params.highPercentile, lowPct + 0.05f, 1.0f);
    const double lowCount = static_cast<double>(totalNonZeroPixels) * static_cast<double>(lowPct);
    const double highCount = static_cast<double>(totalNonZeroPixels) * static_cast<double>(highPct);

    double accumCount = 0.0;
    double weightedLogSum = 0.0;
    double weightedWeight = 0.0;
    for (uint32_t i = 1U; i < 256U; ++i) {
        const double c = static_cast<double>(histogramBins[i]);
        const double binStart = accumCount;
        const double binEnd = accumCount + c;
        accumCount = binEnd;
        const double overlapStart = std::max(binStart, lowCount);
        const double overlapEnd = std::min(binEnd, highCount);
        const double keep = std::max(0.0, overlapEnd - overlapStart);
        if (keep > 0.0) {
            const double normBin = (static_cast<double>(i) - 0.5) / 254.0;
            const double logLum = static_cast<double>(params.minLogLum) +
                                  normBin * static_cast<double>(params.logLumRange);
            weightedLogSum += keep * logLum;
            weightedWeight += keep;
        }
    }

    const double avgLogLum = (weightedWeight > 0.0) ? (weightedLogSum / weightedWeight) : -2.0;
    const float avgLum = static_cast<float>(std::exp2(std::clamp(avgLogLum, -10.0, 12.0)));
    const float targetExp = std::clamp(params.keyValue / std::max(avgLum, 1e-4f), minExp, maxExp);
    const float dt = std::clamp(std::isfinite(params.dtSeconds) ? params.dtSeconds : 0.016f, 0.0f, 0.25f);
    // Asymmetric human-eye adaptation: brighter scenes reduce exposure quickly, dark scenes recover slowly
    const float speed = (targetExp < prevExp)
                            ? std::max(params.adaptUpSpeed, 0.1f)
                            : std::max(params.adaptDownSpeed, 0.1f);
    const float alpha = 1.0f - std::exp(-dt * speed);
    const float adapted = std::clamp(prevExp + (targetExp - prevExp) * alpha, minExp, maxExp);

    out.adaptedExposure = std::isfinite(adapted) ? adapted : fallbackExp;
    out.avgLuminance = std::isfinite(avgLum) ? avgLum : 0.18f;
    out.targetExposure = std::isfinite(targetExp) ? targetExp : fallbackExp;
    return out;
}

math::Vec3 compositeEnergyConservingReflectionHost(const math::Vec3& sceneHdr,
                                                   const math::Vec3& reflHdr,
                                                   float reflConfidence,
                                                   float roughness,
                                                   float nDotV,
                                                   bool isClearCoat,
                                                   float reflectionBlendScale) noexcept {
    const float r = std::clamp(roughness, 0.0f, 1.0f);
    const float nv = std::clamp(nDotV, 0.05f, 1.0f);
    const float f0 = isClearCoat ? 0.08f : 0.04f;
    const float oneMinusNv = 1.0f - nv;
    const float pow5 = oneMinusNv * oneMinusNv * oneMinusNv * oneMinusNv * oneMinusNv;
    const float fresnel = f0 + (std::max(1.0f - r, f0) - f0) * pow5;
    const float fresnelMix = 0.28f + (1.0f - 0.28f) * fresnel;
    const float specWeight = std::clamp(
        std::clamp(reflConfidence, 0.0f, 1.0f) *
        std::clamp(reflectionBlendScale, 0.0f, 1.0f) *
        fresnelMix * (1.0f - r * 0.75f),
        0.0f, 0.85f);
    const float diffuseAtten = 1.0f - specWeight * 0.55f;
    return {
        std::clamp(sceneHdr.x * diffuseAtten + std::clamp(reflHdr.x, 0.0f, 4096.0f) * specWeight, 0.0f, 4096.0f),
        std::clamp(sceneHdr.y * diffuseAtten + std::clamp(reflHdr.y, 0.0f, 4096.0f) * specWeight, 0.0f, 4096.0f),
        std::clamp(sceneHdr.z * diffuseAtten + std::clamp(reflHdr.z, 0.0f, 4096.0f) * specWeight, 0.0f, 4096.0f)
    };
}

SwapchainResizeDecision evaluateSwapchainResizeGuard(uint32_t requestedWidth,
                                                     uint32_t requestedHeight,
                                                     uint32_t currentWidth,
                                                     uint32_t currentHeight,
                                                     uint32_t consecutiveOutOfDateCount) noexcept {
    constexpr uint32_t kMinDrawableExtent = 64U;
    constexpr uint32_t kMaxDrawableExtent = 8192U;
    constexpr uint32_t kMaxConsecutiveRetries = 4U;

    SwapchainResizeDecision d{};
    if (requestedWidth < kMinDrawableExtent || requestedHeight < kMinDrawableExtent) {
        d.shouldSkipRendering = true;
        d.shouldRecreateSwapchain = false;
        d.clampedWidth = 0U;
        d.clampedHeight = 0U;
        return d;
    }

    d.clampedWidth = std::min(requestedWidth, kMaxDrawableExtent);
    d.clampedHeight = std::min(requestedHeight, kMaxDrawableExtent);
    if (consecutiveOutOfDateCount >= kMaxConsecutiveRetries) {
        // Prevent tight OUT_OF_DATE thrashing during continuous Android 17 App Bubble drag resize
        d.shouldSkipRendering = true;
        d.shouldRecreateSwapchain = false;
        return d;
    }

    d.shouldSkipRendering = false;
    d.shouldRecreateSwapchain = (d.clampedWidth != currentWidth) || (d.clampedHeight != currentHeight) ||
                                (consecutiveOutOfDateCount > 0U);
    return d;
}

uint32_t computeDescriptorPingPongIndex(uint32_t frameSlot,
                                        bool pingPongB,
                                        uint32_t framesInFlight) noexcept {
    const uint32_t slots = std::max(framesInFlight, 1U);
    const uint32_t f = frameSlot % slots;
    return f * 2U + (pingPongB ? 1U : 0U);
}

bool shouldEnableHiZOcclusionCulling(const HiZOcclusionGuardInput& input) noexcept {
    if (!input.prevHiZValid) {
        return false;
    }
    if (input.currRenderWidth < 64U || input.currRenderHeight < 64U ||
        input.currRenderWidth != input.prevRenderWidth ||
        input.currRenderHeight != input.prevRenderHeight) {
        return false;
    }
    // Fail-open on large camera jump / teleport (> 6 m in one frame)
    const math::Vec3 delta = input.currCameraPos - input.prevCameraPos;
    if (math::dot(delta, delta) > 36.0f) {
        return false;
    }
    // Fail-open on rapid snap rotation (> ~8.1 deg/frame, cos(8.1 deg) ~= 0.990)
    const math::Vec3 prevF = math::normalize(input.prevCameraForward);
    const math::Vec3 currF = math::normalize(input.currCameraForward);
    if (math::dot(prevF, currF) < 0.990f) {
        return false;
    }
    return true;
}

HiZOcclusionProbeResult evaluateConservativeHiZOcclusionHost(
    const math::Mat4& prevViewProj,
    const math::Vec3& cameraPos,
    const math::Vec3& sphereCenter,
    float sphereRadius,
    uint32_t prevHalfRenderWidth,
    uint32_t prevHalfRenderHeight,
    uint32_t maxHiZMip,
    float sampledMinOccluderReverseZ) noexcept {
    HiZOcclusionProbeResult res{};
    if (sphereRadius <= 0.0f || prevHalfRenderWidth < 16U || prevHalfRenderHeight < 16U) {
        return res;
    }

    // Never cull clusters containing or very close to the camera
    const math::Vec3 toCenter = sphereCenter - cameraPos;
    const float safeNearDist = sphereRadius * 1.25f + 1.5f;
    if (math::dot(toCenter, toCenter) <= safeNearDist * safeNearDist) {
        return res;
    }

    float minX = 1e9f;
    float minY = 1e9f;
    float maxX = -1e9f;
    float maxY = -1e9f;
    float maxRevZ = 0.0f;

    for (int cx = 0; cx < 2; ++cx) {
        const float ox = (cx == 0) ? -sphereRadius : sphereRadius;
        for (int cy = 0; cy < 2; ++cy) {
            const float oy = (cy == 0) ? -sphereRadius : sphereRadius;
            for (int cz = 0; cz < 2; ++cz) {
                const float oz = (cz == 0) ? -sphereRadius : sphereRadius;
                const math::Vec4 corner{
                    sphereCenter.x + ox, sphereCenter.y + oy, sphereCenter.z + oz, 1.0f
                };
                const math::Vec4 clip = math::multiply(prevViewProj, corner);
                // Fail-open if any corner straddles or sits behind the near plane
                if (clip.w <= 0.12f) {
                    return res;
                }
                const float invW = 1.0f / clip.w;
                const float ndcX = clip.x * invW;
                const float ndcY = clip.y * invW;
                const float ndcZ = std::clamp(clip.z * invW, 0.0f, 1.0f);
                minX = std::min(minX, ndcX);
                minY = std::min(minY, ndcY);
                maxX = std::max(maxX, ndcX);
                maxY = std::max(maxY, ndcY);
                maxRevZ = std::max(maxRevZ, ndcZ);
            }
        }
    }

    const math::Vec2 uvMin{minX * 0.5f + 0.5f, minY * 0.5f + 0.5f};
    const math::Vec2 uvMax{maxX * 0.5f + 0.5f, maxY * 0.5f + 0.5f};
    // Fail-open if AABB touched or exited the previous frame viewport edge
    if (uvMin.x < 0.01f || uvMin.y < 0.01f || uvMax.x > 0.99f || uvMax.y > 0.99f ||
        uvMax.x <= uvMin.x || uvMax.y <= uvMin.y) {
        return res;
    }

    const float spanW = (uvMax.x - uvMin.x) * static_cast<float>(prevHalfRenderWidth);
    const float spanH = (uvMax.y - uvMin.y) * static_cast<float>(prevHalfRenderHeight);
    const float maxSpan = std::max(std::max(spanW, spanH), 1.0f);
    const float mip = std::clamp(std::ceil(std::log2(maxSpan)), 0.0f, static_cast<float>(maxHiZMip));

    res.testable = true;
    res.clusterMaxReverseZ = maxRevZ;
    res.selectedMip = mip;
    res.uvMin = uvMin;
    res.uvMax = uvMax;
    // Reverse-Z conservative test: occluded ONLY if closest cluster corner is strictly behind farthest occluder
    res.occluded = (sampledMinOccluderReverseZ > 1e-6f) && ((maxRevZ + 1e-4f) < sampledMinOccluderReverseZ);
    return res;
}

float computeCsmCascadeBlendWeightHost(float viewDist,
                                       const std::array<float, 4>& splits,
                                       uint32_t& outPrimaryCascade,
                                       uint32_t& outNextCascade) noexcept {
    uint32_t c0 = 3U;
    if (viewDist < splits[0]) {
        c0 = 0U;
    } else if (viewDist < splits[1]) {
        c0 = 1U;
    } else if (viewDist < splits[2]) {
        c0 = 2U;
    }
    outPrimaryCascade = c0;
    if (c0 >= 3U) {
        outNextCascade = 3U;
        return 0.0f;
    }

    outNextCascade = c0 + 1U;
    const float splitStart = (c0 == 0U) ? 0.0f : splits[c0 - 1U];
    const float splitEnd = splits[c0];
    const float range = std::max(splitEnd - splitStart, 1e-3f);
    const float blendStart = splitEnd - range * 0.15f;
    if (viewDist <= blendStart) {
        return 0.0f;
    }
    const float t = std::clamp((viewDist - blendStart) / std::max(splitEnd - blendStart, 1e-4f), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

float computeContactShadowStrengthHost(core::ThermalTier tier,
                                       bool csmEnabled,
                                       float sunElevationY) noexcept {
    if (!csmEnabled || sunElevationY <= 0.02f) {
        return 0.0f;
    }
    if (tier == core::ThermalTier::Nominal) {
        return 0.55f;
    }
    if (tier == core::ThermalTier::Light) {
        return 0.42f;
    }
    return 0.0f;
}

PostOpticsDecision computePostOpticsPolicyHost(core::ThermalTier tier,
                                               float rainWetness,
                                               float cameraSpeedMps,
                                               bool scannerActive,
                                               bool hdr10Enabled,
                                               float elapsedSeconds) noexcept {
    PostOpticsDecision out{};
    const uint32_t hdrBit = hdr10Enabled ? 1U : 0U;
    const float wrappedTime = std::fmod(std::max(elapsedSeconds, 0.0f) * 120.0f, 65536.0f);
    const uint32_t phase16 = static_cast<uint32_t>(std::clamp(wrappedTime, 0.0f, 65535.0f)) & 0xFFFFU;
    out.packedHdrModeAndRainPhase = hdrBit | (phase16 << 8U);

    // Thermal gate: context DoF & perimeter rain lens droplets run on Nominal tier only (Q93:A)
    if (tier != core::ThermalTier::Nominal) {
        return out;
    }

    const float clampedRain = std::clamp(rainWetness, 0.0f, 1.0f);
    if (clampedRain > 0.15f) {
        out.rainLensStrength = std::clamp((clampedRain - 0.15f) * 0.76f, 0.0f, 0.65f);
    }

    if (scannerActive) {
        // Focus gently around ~8m visor scan plane (Reverse-Z near=0.12 -> 0.12/8.0 = 0.015)
        out.dofFocusDepth = 0.015f;
        out.dofAperture = 14.0f;
    } else if (cameraSpeedMps > 12.0f) {
        // High-speed driving focus around ~18m road horizon (Reverse-Z 0.12/18.0 ~= 0.0067)
        const float speedT = std::clamp((cameraSpeedMps - 12.0f) / 28.0f, 0.0f, 1.0f);
        out.dofFocusDepth = 0.0067f;
        out.dofAperture = 12.0f * speedT;
    }
    return out;
}

TemporalReflectionResult evaluateTemporalReflectionHost(
    const TemporalReflectionInput& input) noexcept {
    auto clampHdr = [](float v) noexcept -> float {
        return std::isfinite(v) ? std::clamp(v, 0.0f, 4096.0f) : 0.0f;
    };
    TemporalReflectionResult out{};
    out.rgb = {
        clampHdr(input.spatialRgb.x),
        clampHdr(input.spatialRgb.y),
        clampHdr(input.spatialRgb.z)
    };
    out.confidence = std::isfinite(input.spatialConf) ? std::clamp(input.spatialConf, 0.0f, 1.0f) : 0.0f;
    out.usedHistory = false;
    out.effectiveAlpha = 1.0f;

    if (input.resetHistory || input.spatialWeightSum <= 0.15f) {
        return out;
    }

    const float prevU = input.currUv.x - input.velocityUv.x;
    const float prevV = input.currUv.y - input.velocityUv.y;
    if (!std::isfinite(prevU) || !std::isfinite(prevV) ||
        prevU < 0.002f || prevU > 0.998f || prevV < 0.002f || prevV > 0.998f) {
        return out;
    }

    const float gamma = std::clamp(input.varianceGamma, 0.5f, 3.0f);
    const float minR = std::clamp(input.neighborhoodMean.x - gamma * std::max(input.neighborhoodStdDev.x, 0.0f), 0.0f, 4096.0f);
    const float minG = std::clamp(input.neighborhoodMean.y - gamma * std::max(input.neighborhoodStdDev.y, 0.0f), 0.0f, 4096.0f);
    const float minB = std::clamp(input.neighborhoodMean.z - gamma * std::max(input.neighborhoodStdDev.z, 0.0f), 0.0f, 4096.0f);
    const float maxR = std::clamp(input.neighborhoodMean.x + gamma * std::max(input.neighborhoodStdDev.x, 0.0f), minR, 4096.0f);
    const float maxG = std::clamp(input.neighborhoodMean.y + gamma * std::max(input.neighborhoodStdDev.y, 0.0f), minG, 4096.0f);
    const float maxB = std::clamp(input.neighborhoodMean.z + gamma * std::max(input.neighborhoodStdDev.z, 0.0f), minB, 4096.0f);

    const float histR = std::clamp(clampHdr(input.prevHistoryRgb.x), minR, maxR);
    const float histG = std::clamp(clampHdr(input.prevHistoryRgb.y), minG, maxG);
    const float histB = std::clamp(clampHdr(input.prevHistoryRgb.z), minB, maxB);
    const float histConf = std::isfinite(input.prevHistoryConf) ? std::clamp(input.prevHistoryConf, 0.0f, 1.0f) : 0.0f;

    const float velMag = std::sqrt(input.velocityUv.x * input.velocityUv.x +
                                   input.velocityUv.y * input.velocityUv.y);
    const float smoothMirrorBoost = (1.0f - std::clamp(input.centerRoughness / 0.35f, 0.0f, 1.0f)) * 0.06f;
    const float alpha = std::clamp(input.temporalAlpha + velMag * 5.0f + smoothMirrorBoost, 0.08f, 0.92f);
    const float confAlpha = std::max(alpha, 0.25f);

    out.rgb = {
        clampHdr(histR + (out.rgb.x - histR) * alpha),
        clampHdr(histG + (out.rgb.y - histG) * alpha),
        clampHdr(histB + (out.rgb.z - histB) * alpha)
    };
    out.confidence = std::clamp(histConf + (out.confidence - histConf) * confAlpha, 0.0f, 1.0f);
    out.usedHistory = true;
    out.effectiveAlpha = alpha;
    return out;
}

bool shouldEnableTemporalFroxelHistory(const FroxelTemporalGuardInput& input) noexcept {
    if (!input.prevFroxelValid) {
        return false;
    }
    if (std::fabs(input.currFogMaxDist - input.prevFogMaxDist) > 1.0f) {
        return false;
    }
    // Fail-open on camera teleport (> 8 m between froxel updates)
    const math::Vec3 delta = input.currCameraPos - input.prevCameraPos;
    if (math::dot(delta, delta) > 64.0f) {
        return false;
    }
    // Fail-open on sharp camera snap turn (> ~18 deg between froxel updates, cos(18 deg) ~= 0.951)
    const math::Vec3 prevF = math::normalize(input.prevCameraForward);
    const math::Vec3 currF = math::normalize(input.currCameraForward);
    if (math::dot(prevF, currF) < 0.951f) {
        return false;
    }
    return true;
}

FroxelReprojectionResult evaluateTemporalFroxelReprojectionHost(
    const math::Mat4& prevViewProj,
    const math::Vec3& worldSamplePos,
    float prevFogNear,
    float prevFogMaxDist) noexcept {
    FroxelReprojectionResult res{};
    const float fNear = std::max(prevFogNear, 0.05f);
    const float fMax = std::max(prevFogMaxDist, fNear + 1.0f);

    const math::Vec4 clip = math::multiply(
        prevViewProj, math::Vec4{worldSamplePos.x, worldSamplePos.y, worldSamplePos.z, 1.0f});
    if (!std::isfinite(clip.w) || clip.w <= fNear || clip.w > fMax) {
        return res;
    }
    const float invW = 1.0f / clip.w;
    const float u = (clip.x * invW) * 0.5f + 0.5f;
    const float v = (clip.y * invW) * 0.5f + 0.5f;
    if (!std::isfinite(u) || !std::isfinite(v) ||
        u < 0.005f || u > 0.995f || v < 0.005f || v > 0.995f) {
        return res;
    }

    const float sliceZ = std::clamp(std::log(clip.w / fNear) / std::log(fMax / fNear), 0.0f, 1.0f);
    res.valid = true;
    res.prevUvw = {u, v, sliceZ};
    res.prevLinearDist = clip.w;
    return res;
}

bool isPointInsideUnderpassShelter(const math::Vec3& worldPos) noexcept {
    return (std::fabs(worldPos.z + 55.0f) < 9.5f) && (worldPos.y < 10.5f);
}

uint32_t evaluateParallaxRainLayerMaskHost(const math::Vec3& camPos,
                                           const math::Vec3& rayDir,
                                           float sceneDist,
                                           float rainWetness) noexcept {
    if (!std::isfinite(rainWetness) || rainWetness < 0.20f) {
        return 0U;
    }
    const math::Vec3 dir = math::normalize(rayDir);
    // Suppress upward rain lookup while player stands directly under the concrete highway overpass
    if (isPointInsideUnderpassShelter(camPos) && dir.y > 0.15f) {
        return 0U;
    }
    static constexpr std::array<float, 3> kLayerDists{3.8f, 9.5f, 17.5f};
    uint32_t mask = 0U;
    for (uint32_t i = 0U; i < 3U; ++i) {
        if (sceneDist < kLayerDists[i]) {
            continue;
        }
        const math::Vec3 samplePos = camPos + dir * kLayerDists[i];
        if (isPointInsideUnderpassShelter(samplePos)) {
            continue;
        }
        mask |= (1U << i);
    }
    return mask;
}

float computeHlodHorizonFadeHost(float cameraDistanceMeters,
                                 float worldHeightY,
                                 float rainWetness) noexcept {
    const float d = std::max(cameraDistanceMeters, 0.0f);
    const float rain = std::clamp(rainWetness, 0.0f, 1.0f);
    const float distT = std::clamp((d - 140.0f) / 420.0f, 0.0f, 1.0f);
    const float baseMist = 1.0f - std::clamp(worldHeightY / 32.0f, 0.0f, 1.0f);
    return std::clamp(distT * (0.45f + 0.35f * baseMist + 0.20f * rain), 0.0f, 0.85f);
}

namespace {

float computeHiZCellAdvanceDtHost(math::Vec2 curUv, math::Vec2 rayDeltaUv, math::Vec2 mipDims) noexcept {
    const float cellX = std::floor(curUv.x * mipDims.x);
    const float cellY = std::floor(curUv.y * mipDims.y);
    float tx = 1e6f;
    float ty = 1e6f;
    if (std::fabs(rayDeltaUv.x) > 1e-6f) {
        const float nextEdgeX = ((rayDeltaUv.x > 0.0f) ? (cellX + 1.0f) : cellX) / mipDims.x;
        const float nudgeX = ((rayDeltaUv.x > 0.0f) ? 0.015f : -0.015f) / mipDims.x;
        tx = (nextEdgeX + nudgeX - curUv.x) / rayDeltaUv.x;
    }
    if (std::fabs(rayDeltaUv.y) > 1e-6f) {
        const float nextEdgeY = ((rayDeltaUv.y > 0.0f) ? (cellY + 1.0f) : cellY) / mipDims.y;
        const float nudgeY = ((rayDeltaUv.y > 0.0f) ? 0.015f : -0.015f) / mipDims.y;
        ty = (nextEdgeY + nudgeY - curUv.y) / rayDeltaUv.y;
    }
    const float dt = std::min(std::max(tx, 0.0f), std::max(ty, 0.0f));
    return std::max(dt, 2.5e-4f);
}

} // namespace

HiZSsrTraversalResult evaluateHiZSsrTraversalHost(const HiZSsrTraversalInput& input) noexcept {
    HiZSsrTraversalResult res{};
    if (input.sampleClosestReverseZ == nullptr ||
        input.halfRenderWidth == 0U || input.halfRenderHeight == 0U) {
        return res;
    }

    const math::Vec3 rayDelta = input.rayEndUvZ - input.rayStartUvZ;
    const float rayLen2D = std::sqrt(rayDelta.x * rayDelta.x + rayDelta.y * rayDelta.y);
    if (!std::isfinite(rayLen2D) || rayLen2D < 1e-5f) {
        return res;
    }

    const float baseW = static_cast<float>(std::max(input.halfRenderWidth, 1U));
    const float baseH = static_cast<float>(std::max(input.halfRenderHeight, 1U));
    const float invMaxDim = 1.0f / std::max(baseW, baseH);
    const float jitter = std::clamp(std::isfinite(input.initialJitter) ? input.initialJitter : 0.5f, 0.0f, 1.0f);
    float t = std::clamp((1.5f + jitter * 0.75f) * invMaxDim / rayLen2D, 5e-4f, 0.04f);

    const uint32_t maxMip = std::min(input.maxHiZMip, 4U);
    uint32_t mip = 0U;
    const float thickness = std::max(std::isfinite(input.thickness) ? input.thickness : 0.045f, 0.015f);
    const uint32_t dynamicMaxSteps = std::clamp(input.maxSteps, kMinHiZSsrSteps, kMaxHiZSsrSteps);

    for (uint32_t step = 0U; step < dynamicMaxSteps; ++step) {
        if (t >= 1.0f) {
            break;
        }
        res.stepsExecuted = step + 1U;
        const math::Vec3 cur = input.rayStartUvZ + rayDelta * t;
        if (!std::isfinite(cur.x) || !std::isfinite(cur.y) || !std::isfinite(cur.z) ||
            cur.x < 0.0f || cur.x > 1.0f || cur.y < 0.0f || cur.y > 1.0f ||
            cur.z <= 1e-6f || cur.z > 1.0f) {
            break;
        }

        const math::Vec2 drsUv{
            std::clamp(cur.x * input.drsHalfUvScale.x, 0.0f, input.drsHalfUvMax.x),
            std::clamp(cur.y * input.drsHalfUvScale.y, 0.0f, input.drsHalfUvMax.y)
        };
        if (drsUv.x > input.drsHalfUvMax.x + 1e-6f || drsUv.y > input.drsHalfUvMax.y + 1e-6f) {
            res.clampedToDrsBounds = false;
        }

        const float cellClosestZ = input.sampleClosestReverseZ(drsUv, mip, input.sampleCtx);
        if (cur.z > cellClosestZ) {
            const float div = static_cast<float>(1U << mip);
            const math::Vec2 mipDims{
                std::max(std::floor(baseW / div), 1.0f),
                std::max(std::floor(baseH / div), 1.0f)
            };
            t += computeHiZCellAdvanceDtHost({cur.x, cur.y}, {rayDelta.x, rayDelta.y}, mipDims);
            mip = std::min(mip + 1U, maxMip);
            res.maxMipReached = std::max(res.maxMipReached, mip);
        } else if (mip > 0U) {
            mip -= 1U;
        } else {
            const float diff = cellClosestZ - cur.z;
            if (cellClosestZ > 1e-6f && diff >= 0.0f && diff < thickness) {
                res.hit = true;
                res.hitLogicalUv = {cur.x, cur.y};
                res.hitT = t;
                break;
            }
            t += computeHiZCellAdvanceDtHost({cur.x, cur.y}, {rayDelta.x, rayDelta.y}, {baseW, baseH});
        }
    }
    return res;
}

float computeSsrRoughnessConeRadiusHost(float hitScreenDist, float roughness) noexcept {
    if (!std::isfinite(hitScreenDist) || !std::isfinite(roughness)) {
        return 0.0f;
    }
    const float d = std::max(hitScreenDist, 0.0f);
    const float r = std::clamp(roughness, 0.0f, 1.0f);
    return std::clamp(d * r * r * 0.45f, 0.0f, 0.018f);
}

RtInstanceSurfelPolicy classifyRtInstanceCustomIndexHost(uint32_t customIdx) noexcept {
    RtInstanceSurfelPolicy pol{};
    if (customIdx == 1U) {
        pol.materialClass = RtInstanceMaterialClass::DynamicVehicle;
        pol.specBoost = 1.65f;
        pol.allowArchitecturalWindows = false;
    } else if (customIdx == 2U) {
        pol.materialClass = RtInstanceMaterialClass::DynamicPedestrian;
        pol.specBoost = 0.65f;
        pol.allowArchitecturalWindows = false;
    } else if (customIdx >= 16U) {
        pol.materialClass = RtInstanceMaterialClass::StreamedArenaCell;
        pol.districtMod = (customIdx - 16U) % 5U;
        pol.specBoost = 1.0f;
        pol.allowArchitecturalWindows = true;
    } else {
        pol.materialClass = RtInstanceMaterialClass::HeroCity;
        pol.specBoost = 1.0f;
        pol.allowArchitecturalWindows = true;
    }
    return pol;
}

bool shouldEnableRtSkyVisibilityBounce(core::ThermalTier tier, bool rtEnabled) noexcept {
    if (!rtEnabled) {
        return false;
    }
    return tier == core::ThermalTier::Nominal || tier == core::ThermalTier::Light;
}

math::Vec3 computeRtGgxReflectionRayHost(const math::Vec3& V,
                                         const math::Vec3& N,
                                         float roughness,
                                         math::Vec2 xi) noexcept {
    const math::Vec3 nUnit = math::normalize(N);
    const math::Vec3 vUnit = math::normalize(V);
    const math::Vec3 mirrorR = math::normalize(nUnit * (2.0f * math::dot(vUnit, nUnit)) - vUnit);
    const float r = std::clamp(std::isfinite(roughness) ? roughness : 0.0f, 0.0f, 1.0f);
    if (r <= 0.045f) {
        return mirrorR;
    }
    const float effRough = r * 0.72f;
    const float a = std::max(effRough * effRough, 0.002f);
    const float u0 = std::clamp(std::isfinite(xi.x) ? xi.x : 0.5f, 0.0f, 0.9999f);
    const float u1 = std::clamp(std::isfinite(xi.y) ? xi.y : 0.5f, 0.0f, 0.9999f);
    const float phi = 2.0f * math::kPi * u0;
    const float cosTheta = std::sqrt((1.0f - u1) / (1.0f + (a * a - 1.0f) * u1));
    const float sinTheta = std::sqrt(std::max(1.0f - cosTheta * cosTheta, 0.0f));
    const math::Vec3 hLocal{std::cos(phi) * sinTheta, std::sin(phi) * sinTheta, cosTheta};
    const math::Vec3 up = (std::fabs(nUnit.y) < 0.999f)
        ? math::Vec3{0.0f, 1.0f, 0.0f}
        : math::Vec3{1.0f, 0.0f, 0.0f};
    const math::Vec3 tangent = math::normalize(math::cross(up, nUnit));
    const math::Vec3 bitangent = math::cross(nUnit, tangent);
    const math::Vec3 H = math::normalize(tangent * hLocal.x + bitangent * hLocal.y + nUnit * hLocal.z);
    const math::Vec3 rCone = math::normalize(H * (2.0f * math::dot(vUnit, H)) - vUnit);
    return (math::dot(rCone, nUnit) > 0.02f) ? rCone : mirrorR;
}

float computeTriangularOledDitherHost(float pixelX,
                                      float pixelY,
                                      uint32_t framePhase,
                                      bool hdr10Pq) noexcept {
    if (!std::isfinite(pixelX) || !std::isfinite(pixelY)) {
        return 0.0f;
    }
    auto fractF = [](float v) noexcept -> float {
        return v - std::floor(v);
    };
    const float phaseShift = fractF(static_cast<float>(framePhase & 0xFFFFU) * 0.61803398875f) * 64.0f;
    const float x0 = pixelX + phaseShift;
    const float y0 = pixelY + phaseShift * 0.73f;
    const float x1 = pixelX + phaseShift * 0.73f + 17.0f;
    const float y1 = pixelY + phaseShift + 31.0f;
    const float ign0 = fractF(52.9829189f * fractF(x0 * 0.06711056f + y0 * 0.00583715f));
    const float ign1 = fractF(52.9829189f * fractF(x1 * 0.06711056f + y1 * 0.00583715f));
    const float tri = std::clamp(ign0 - ign1, -1.0f, 1.0f);
    const float lsbScale = hdr10Pq ? (1.0f / 1023.0f) : (1.0f / 255.0f);
    return tri * lsbScale;
}

void StormLightningScheduler::reset(uint32_t seed) noexcept {
    rngState_ = (seed != 0U) ? seed : 0x51A7F00DU;
    nextStrikeCooldownSec_ = 5.5f;
    flashIntensity_ = 0.0f;
    pendingThunder_ = false;
    pendingThunderDelaySec_ = 0.0f;
    pendingThunderDistMeters_ = 0.0f;
    pendingThunderAzimuthRad_ = 0.0f;
    totalStrikes_ = 0U;
}

float StormLightningScheduler::nextUnitFloat() noexcept {
    uint32_t x = rngState_;
    x ^= x << 13U;
    x ^= x >> 17U;
    x ^= x << 5U;
    rngState_ = (x != 0U) ? x : 0x51A7F00DU;
    return static_cast<float>(rngState_ & 0x00FFFFFFU) / static_cast<float>(0x01000000U);
}

StormLightningState StormLightningScheduler::update(float dtSeconds,
                                                    float rainWetness,
                                                    core::ThermalTier tier) noexcept {
    const float dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, 0.1f) : 0.0f;
    const float rain = std::isfinite(rainWetness) ? std::clamp(rainWetness, 0.0f, 1.0f) : 0.0f;

    StormLightningState out{};

    // Decay active optical flash smoothly; under Severe thermal tier, suppress immediately so odd-frame Sky LUT never forces extra work
    if (tier == core::ThermalTier::Severe) {
        flashIntensity_ = 0.0f;
    } else if (flashIntensity_ > 0.0f) {
        flashIntensity_ *= std::exp(-dt * 7.5f);
        if (flashIntensity_ < 0.005f) {
            flashIntensity_ = 0.0f;
        }
    }

    // Advance acoustic thunder wave propagation (t = d / 343 m/s)
    if (pendingThunder_) {
        pendingThunderDelaySec_ -= dt;
        if (pendingThunderDelaySec_ <= 0.0f) {
            pendingThunder_ = false;
            pendingThunderDelaySec_ = 0.0f;
            const float distGain = std::clamp(1.0f - (pendingThunderDistMeters_ - 350.0f) / 1450.0f, 0.35f, 1.0f);
            out.thunderTriggerGain = distGain;
            out.thunderAzimuthRad = pendingThunderAzimuthRad_;
            out.thunderDistanceMeters = pendingThunderDistMeters_;
        }
    }

    // Schedule next lightning strike ONLY during heavy rain (>= 0.72) and non-Severe thermal headroom
    if (rain >= kRainTriggerThreshold && tier != core::ThermalTier::Severe) {
        nextStrikeCooldownSec_ -= dt;
        if (nextStrikeCooldownSec_ <= 0.0f) {
            const float uDist = nextUnitFloat();
            const float uAz = nextUnitFloat();
            const float uNext = nextUnitFloat();
            const float distMeters = 350.0f + uDist * 1050.0f; // [350..1400] m
            const float azimuthRad = (uAz * 2.0f - 1.0f) * math::kPi;

            flashIntensity_ = 1.0f;
            pendingThunder_ = true;
            pendingThunderDistMeters_ = distMeters;
            pendingThunderAzimuthRad_ = azimuthRad;
            pendingThunderDelaySec_ = distMeters / kSpeedOfSoundMps;
            nextStrikeCooldownSec_ = 7.0f + uNext * 9.0f;
            ++totalStrikes_;
        }
    }

    out.flashIntensity = flashIntensity_;
    out.strikePendingThunder = pendingThunder_;
    out.totalStrikes = totalStrikes_;
    if (pendingThunder_ && out.thunderTriggerGain <= 0.0f) {
        out.thunderAzimuthRad = pendingThunderAzimuthRad_;
        out.thunderDistanceMeters = pendingThunderDistMeters_;
    }
    return out;
}

float computeUnderpassDryShelterHost(const math::Vec3& worldPos) noexcept {
    if (!std::isfinite(worldPos.y) || !std::isfinite(worldPos.z) || worldPos.y >= 10.5f) {
        return 0.0f;
    }
    const float zDist = std::fabs(worldPos.z + 55.0f);
    if (zDist <= 8.2f) {
        return 1.0f;
    }
    if (zDist >= 10.2f) {
        return 0.0f;
    }
    const float t = (zDist - 8.2f) / (10.2f - 8.2f);
    const float smooth = t * t * (3.0f - 2.0f * t);
    return 1.0f - smooth;
}

float computeEffectiveAsphaltWetnessHost(const math::Vec3& worldPos,
                                         float rainWetness) noexcept {
    const float rain = std::isfinite(rainWetness) ? std::clamp(rainWetness, 0.0f, 1.0f) : 0.0f;
    const float dry = computeUnderpassDryShelterHost(worldPos);
    return std::clamp(rain * (1.0f - dry * 0.92f), 0.0f, 1.0f);
}

float computeLightningSurfaceIrradianceHost(float flashIntensity,
                                            const math::Vec3& worldPos,
                                            float normalY,
                                            float rainWetness) noexcept {
    if (!std::isfinite(flashIntensity) || flashIntensity <= 0.005f) {
        return 0.0f;
    }
    const float safeFlash = std::clamp(flashIntensity, 0.0f, 1.5f);
    const float safeRain = std::isfinite(rainWetness) ? std::clamp(rainWetness, 0.0f, 1.0f) : 0.0f;
    const float safeNy = std::isfinite(normalY) ? std::clamp(normalY, -1.0f, 1.0f) : 1.0f;
    const float shelter = computeUnderpassDryShelterHost(worldPos);
    const float skyExpose = std::clamp(1.0f - shelter * 0.85f, 0.15f, 1.0f);
    const float upVis = std::clamp(safeNy * 0.5f + 0.5f, 0.15f, 1.0f);
    const float diffTerm = safeFlash * 0.58f * upVis * skyExpose;
    const float specTerm = safeFlash * (0.45f + 0.75f * safeRain * (1.0f - shelter)) * skyExpose * 0.35f;
    return std::clamp(diffTerm + specTerm, 0.0f, 12.0f);
}

bool shouldResetTemporalUpscaleHistory(const TemporalUpscaleResetInput& input) noexcept {
    if (!input.prevHistoryValid) {
        return true;
    }
    if (input.prevUsedSgsr2 != input.currUsedSgsr2) {
        return true;
    }
    if (input.currDisplayWidth == 0U || input.currDisplayHeight == 0U ||
        input.prevDisplayWidth != input.currDisplayWidth ||
        input.prevDisplayHeight != input.currDisplayHeight) {
        return true;
    }
    auto finiteVec3 = [](const math::Vec3& v) noexcept {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    };
    if (!finiteVec3(input.prevCameraPos) || !finiteVec3(input.currCameraPos) ||
        !finiteVec3(input.prevCameraForward) || !finiteVec3(input.currCameraForward)) {
        return true;
    }
    const math::Vec3 delta = input.currCameraPos - input.prevCameraPos;
    const float distSq = math::dot(delta, delta);
    if (!std::isfinite(distSq) || distSq > (8.0f * 8.0f)) {
        return true; // Save restore, vehicle summon (>18m), or discontinuous teleport
    }
    const float prevLenSq = math::dot(input.prevCameraForward, input.prevCameraForward);
    const float currLenSq = math::dot(input.currCameraForward, input.currCameraForward);
    if (prevLenSq <= 1e-6f || currLenSq <= 1e-6f) {
        return true;
    }
    const math::Vec3 prevDir = input.prevCameraForward * (1.0f / std::sqrt(prevLenSq));
    const math::Vec3 currDir = input.currCameraForward * (1.0f / std::sqrt(currLenSq));
    if (math::dot(prevDir, currDir) < 0.35f) {
        return true; // Abrupt >~70 deg camera cut invalidating temporal reprojection
    }
    return false;
}

} // namespace ryokuen::graphics
