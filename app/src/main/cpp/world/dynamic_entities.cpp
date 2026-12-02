#include "dynamic_entities.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ryokuen::world {

namespace {

void appendBoxCity(std::vector<CityVertex>& verts,
                   std::vector<uint32_t>& indices,
                   const math::Vec3& center,
                   const math::Vec3& halfExt,
                   const std::array<float, 4>& color,
                   const std::array<float, 4>& matParams) {
    struct FaceDef {
        math::Vec3 n;
        std::array<math::Vec3, 4> corners;
    };
    const float hx = halfExt.x, hy = halfExt.y, hz = halfExt.z;
    const std::array<FaceDef, 6> faces{{
        {{ 0.0f,  0.0f,  1.0f}, {{{-hx,-hy, hz}, { hx,-hy, hz}, { hx, hy, hz}, {-hx, hy, hz}}}},
        {{ 0.0f,  0.0f, -1.0f}, {{{ hx,-hy,-hz}, {-hx,-hy,-hz}, {-hx, hy,-hz}, { hx, hy,-hz}}}},
        {{ 1.0f,  0.0f,  0.0f}, {{{ hx,-hy, hz}, { hx,-hy,-hz}, { hx, hy,-hz}, { hx, hy, hz}}}},
        {{-1.0f,  0.0f,  0.0f}, {{{-hx,-hy,-hz}, {-hx,-hy, hz}, {-hx, hy, hz}, {-hx, hy,-hz}}}},
        {{ 0.0f,  1.0f,  0.0f}, {{{-hx, hy, hz}, { hx, hy, hz}, { hx, hy,-hz}, {-hx, hy,-hz}}}},
        {{ 0.0f, -1.0f,  0.0f}, {{{-hx,-hy,-hz}, { hx,-hy,-hz}, { hx,-hy, hz}, {-hx,-hy, hz}}}}
    }};
    static constexpr std::array<std::array<float, 2>, 4> kUvs{{
        {0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}
    }};

    for (const auto& f : faces) {
        const uint32_t base = static_cast<uint32_t>(verts.size());
        for (size_t i = 0; i < 4U; ++i) {
            CityVertex v{};
            v.pos[0] = center.x + f.corners[i].x;
            v.pos[1] = center.y + f.corners[i].y;
            v.pos[2] = center.z + f.corners[i].z;
            v.normal[0] = f.n.x; v.normal[1] = f.n.y; v.normal[2] = f.n.z;
            v.uv[0] = kUvs[i][0]; v.uv[1] = kUvs[i][1];
            std::memcpy(v.baseColor, color.data(), 16U);
            std::memcpy(v.materialParams, matParams.data(), 16U);
            verts.push_back(v);
        }
        indices.push_back(base + 0U); indices.push_back(base + 1U); indices.push_back(base + 2U);
        indices.push_back(base + 0U); indices.push_back(base + 2U); indices.push_back(base + 3U);
    }
}

void appendSkinnedPart(std::vector<SkinnedInputVertexGpu>& skinVerts,
                       std::vector<CityVertex>& baseVerts,
                       std::vector<uint32_t>& indices,
                       const math::Vec3& center,
                       const math::Vec3& halfExt,
                       uint32_t primaryBone,
                       uint32_t secondaryBone,
                       float secondaryWeight,
                       const std::array<float, 4>& color,
                       const std::array<float, 4>& matParams) {
    const size_t startV = baseVerts.size();
    appendBoxCity(baseVerts, indices, center, halfExt, color, matParams);
    const float w1 = std::clamp(secondaryWeight, 0.0f, 0.5f);
    const float w0 = 1.0f - w1;
    for (size_t i = startV; i < baseVerts.size(); ++i) {
        const CityVertex& cv = baseVerts[i];
        SkinnedInputVertexGpu sv{};
        sv.posUvX[0] = cv.pos[0]; sv.posUvX[1] = cv.pos[1]; sv.posUvX[2] = cv.pos[2]; sv.posUvX[3] = cv.uv[0];
        sv.normalUvY[0] = cv.normal[0]; sv.normalUvY[1] = cv.normal[1]; sv.normalUvY[2] = cv.normal[2]; sv.normalUvY[3] = cv.uv[1];
        sv.joints[0] = std::min(primaryBone, kBonesPerPedestrian - 1U);
        sv.joints[1] = std::min(secondaryBone, kBonesPerPedestrian - 1U);
        sv.joints[2] = 0U; sv.joints[3] = 0U;
        sv.weights[0] = w0; sv.weights[1] = w1; sv.weights[2] = 0.0f; sv.weights[3] = 0.0f;
        skinVerts.push_back(sv);
    }
}

math::Mat4 makeTranslation(float x, float y, float z) noexcept {
    math::Mat4 r = math::Mat4{};
    r.m[12] = x; r.m[13] = y; r.m[14] = z;
    return r;
}

math::Mat4 makeRotX(float rad) noexcept {
    math::Mat4 r = math::Mat4{};
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    r.m[5] = c;  r.m[6] = s;
    r.m[9] = -s; r.m[10] = c;
    return r;
}

math::Mat4 makeRotY(float rad) noexcept {
    math::Mat4 r = math::Mat4{};
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    r.m[0] = c;  r.m[2] = -s;
    r.m[8] = s;  r.m[10] = c;
    return r;
}

math::Mat4 makeRotZ(float rad) noexcept {
    math::Mat4 r = math::Mat4{};
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    r.m[0] = c;  r.m[1] = s;
    r.m[4] = -s; r.m[5] = c;
    return r;
}

math::Mat4 makeScale(float sx, float sy, float sz) noexcept {
    math::Mat4 r = math::Mat4{};
    r.m[0] = sx; r.m[5] = sy; r.m[10] = sz;
    return r;
}

} // namespace

DynamicRigAssets generateDynamicRigAssets() {
    DynamicRigAssets assets{};

    // 1. Sports GT Vehicle Mesh (ClearCoat body shell + cabin glass + LED headlights/taillights + 4 wheels)
    const std::array<float, 4> clearCoatMat{0.78f, 0.14f, 1.0f, 0.0f};
    const std::array<float, 4> glassMat{0.10f, 0.06f, 1.0f, 0.0f};
    const std::array<float, 4> rubberMat{0.02f, 0.72f, 0.0f, 0.0f};
    const std::array<float, 4> headlightMat{0.10f, 0.08f, 0.0f, 12.0f};
    const std::array<float, 4> taillightMat{0.10f, 0.08f, 0.0f, 9.5f};

    // Main chassis & hood (forward = -Z)
    appendBoxCity(assets.vehicleVertices, assets.vehicleIndices, {0.0f, 0.62f, 0.0f}, {0.96f, 0.34f, 2.22f}, {0.92f, 0.94f, 0.96f, 1.0f}, clearCoatMat);
    // Low sports cabin & dark glass canopy
    appendBoxCity(assets.vehicleVertices, assets.vehicleIndices, {0.0f, 1.12f, 0.18f}, {0.78f, 0.24f, 1.08f}, {0.08f, 0.10f, 0.14f, 1.0f}, glassMat);
    // Rear aerodynamic GT spoiler
    appendBoxCity(assets.vehicleVertices, assets.vehicleIndices, {0.0f, 1.08f, 1.98f}, {0.88f, 0.04f, 0.16f}, {0.12f, 0.13f, 0.16f, 1.0f}, clearCoatMat);
    // Twin xenon LED headlights (-Z front)
    appendBoxCity(assets.vehicleVertices, assets.vehicleIndices, {-0.68f, 0.68f, -2.23f}, {0.19f, 0.07f, 0.04f}, {0.95f, 0.97f, 1.0f, 1.0f}, headlightMat);
    appendBoxCity(assets.vehicleVertices, assets.vehicleIndices, { 0.68f, 0.68f, -2.23f}, {0.19f, 0.07f, 0.04f}, {0.95f, 0.97f, 1.0f, 1.0f}, headlightMat);
    // Full-width neon crimson taillight bar (+Z rear)
    appendBoxCity(assets.vehicleVertices, assets.vehicleIndices, {0.0f, 0.76f, 2.23f}, {0.84f, 0.06f, 0.04f}, {1.0f, 0.08f, 0.10f, 1.0f}, taillightMat);
    // 4 wheels
    const std::array<math::Vec3, 4> wheelPos{{
        {-0.96f, 0.34f, -1.36f}, {0.96f, 0.34f, -1.36f},
        {-0.96f, 0.34f,  1.36f}, {0.96f, 0.34f,  1.36f}
    }};
    for (const auto& wp : wheelPos) {
        appendBoxCity(assets.vehicleVertices, assets.vehicleIndices, wp, {0.15f, 0.34f, 0.34f}, {0.09f, 0.09f, 0.10f, 1.0f}, rubberMat);
    }

    // 2. 16-Bone Articulated Pedestrian + Umbrella Rig (bones: 0=Root/Pelvis, 1=Torso, 2=Head,
    //    3/4=Left/Right Leg, 5/6=Left/Right Arm, 14=Umbrella Canopy scaled to 0 when dry)
    const std::array<float, 4> coatMat{0.04f, 0.62f, 0.0f, 0.0f};
    const std::array<float, 4> skinMat{0.02f, 0.55f, 2.0f, 0.0f}; // Subsurface shadingModel=2
    const std::array<float, 4> umbrellaMat{0.05f, 0.28f, 1.0f, 0.0f};

    // Torso / raincoat (bone 1)
    appendSkinnedPart(assets.pedestrianSkinnedVertices, assets.pedestrianBaseTemplateVertices, assets.pedestrianIndices,
                      {0.0f, 1.15f, 0.0f}, {0.22f, 0.34f, 0.13f}, 1U, 0U, 0.20f, {0.18f, 0.22f, 0.28f, 1.0f}, coatMat);
    // Head (bone 2)
    appendSkinnedPart(assets.pedestrianSkinnedVertices, assets.pedestrianBaseTemplateVertices, assets.pedestrianIndices,
                      {0.0f, 1.62f, 0.0f}, {0.11f, 0.13f, 0.11f}, 2U, 1U, 0.10f, {0.82f, 0.68f, 0.58f, 1.0f}, skinMat);
    // Left / Right Legs (bones 3 & 4)
    appendSkinnedPart(assets.pedestrianSkinnedVertices, assets.pedestrianBaseTemplateVertices, assets.pedestrianIndices,
                      {-0.11f, 0.42f, 0.0f}, {0.08f, 0.42f, 0.09f}, 3U, 0U, 0.15f, {0.12f, 0.14f, 0.18f, 1.0f}, coatMat);
    appendSkinnedPart(assets.pedestrianSkinnedVertices, assets.pedestrianBaseTemplateVertices, assets.pedestrianIndices,
                      { 0.11f, 0.42f, 0.0f}, {0.08f, 0.42f, 0.09f}, 4U, 0U, 0.15f, {0.12f, 0.14f, 0.18f, 1.0f}, coatMat);
    // Left / Right Arms (bones 5 & 6)
    appendSkinnedPart(assets.pedestrianSkinnedVertices, assets.pedestrianBaseTemplateVertices, assets.pedestrianIndices,
                      {-0.29f, 1.10f, 0.0f}, {0.06f, 0.28f, 0.07f}, 5U, 1U, 0.20f, {0.20f, 0.24f, 0.30f, 1.0f}, coatMat);
    appendSkinnedPart(assets.pedestrianSkinnedVertices, assets.pedestrianBaseTemplateVertices, assets.pedestrianIndices,
                      { 0.29f, 1.10f, 0.0f}, {0.06f, 0.28f, 0.07f}, 6U, 1U, 0.20f, {0.20f, 0.24f, 0.30f, 1.0f}, coatMat);
    // Translucent vinyl umbrella canopy (bone 14 — deployed when rainWetness >= 0.35)
    appendSkinnedPart(assets.pedestrianSkinnedVertices, assets.pedestrianBaseTemplateVertices, assets.pedestrianIndices,
                      {0.18f, 2.02f, 0.0f}, {0.56f, 0.05f, 0.56f}, 14U, 6U, 0.0f, {0.82f, 0.90f, 0.96f, 1.0f}, umbrellaMat);

    return assets;
}

math::Mat4 DynamicEntitySceneSync::composeTransform(const math::Vec3& pos,
                                                    float yawRad,
                                                    float pitchRad,
                                                    float rollRad) noexcept {
    math::Mat4 m = makeTranslation(pos.x, pos.y, pos.z);
    m = math::multiply(m, makeRotY(yawRad));
    if (std::fabs(pitchRad) > 1e-5f) {
        m = math::multiply(m, makeRotX(pitchRad));
    }
    if (std::fabs(rollRad) > 1e-5f) {
        m = math::multiply(m, makeRotZ(rollRad));
    }
    return m;
}

void DynamicEntitySceneSync::buildFrameData(const VehiclePhysics& playerCar,
                                            const CrowdTrafficSimulation& crowd,
                                            float elapsedSeconds) {
    // 1. Vehicles: index 0 = player Sports GT, indices 1..N = AI traffic vehicles
    const auto& traffic = crowd.trafficVehicles();
    const size_t totalCars = std::min<size_t>(1U + traffic.size(), kMaxDynamicVehicles);
    vehicleInstances_.resize(totalCars);
    if (prevVehicleModels_.size() != totalCars) {
        prevVehicleModels_.assign(totalCars, math::Mat4{});
    }

    static constexpr std::array<std::array<float, 4>, 6> kCarPalette{{
        {0.08f, 0.72f, 0.88f, 1.0f}, // Player Cyan Pearl GT
        {0.84f, 0.14f, 0.18f, 1.0f}, // Crimson Taxi / Coupe
        {0.88f, 0.88f, 0.92f, 1.0f}, // Pearl White Sedan
        {0.16f, 0.18f, 0.22f, 1.0f}, // Graphite Metallic
        {0.92f, 0.72f, 0.14f, 1.0f}, // Harbor Yellow Cab
        {0.14f, 0.30f, 0.54f, 1.0f}  // Deep Bayside Blue
    }};

    for (size_t i = 0; i < totalCars; ++i) {
        math::Mat4 curr{};
        bool braking = false;
        if (i == 0U) {
            curr = composeTransform(playerCar.position(), playerCar.yaw(),
                                    playerCar.pitchBodyRoll(), playerCar.rollBodyLean());
            braking = playerCar.cockpit().brakingActive;
        } else {
            const auto& tv = traffic[i - 1U];
            curr = composeTransform(tv.position, tv.headingRad);
            braking = tv.emergencyBraking || tv.stoppedAtSignal || (tv.speedMs < 1.2f);
        }
        const bool hadPrev = (prevVehicleModels_[i].m[15] > 0.5f &&
                              (std::fabs(prevVehicleModels_[i].m[12]) + std::fabs(prevVehicleModels_[i].m[14]) > 1e-3f));
        const math::Mat4 prev = hadPrev ? prevVehicleModels_[i] : curr;

        DynamicInstanceGpu inst{};
        std::memcpy(inst.currModel, curr.m.data(), 64U);
        std::memcpy(inst.prevModel, prev.m.data(), 64U);
        const auto& col = kCarPalette[i % kCarPalette.size()];
        std::memcpy(inst.colorTint, col.data(), 16U);
        inst.meta[0] = 0U;
        inst.meta[1] = 2U | (braking ? 4U : 0U); // bit1=headlights active, bit2=brake lights flaring (Q117:A)
        vehicleInstances_[i] = inst;
        prevVehicleModels_[i] = curr;
    }

    // 2. Pedestrians: instanced transforms + 16-bone procedural walking, panic-dodge & umbrella palettes (Q117:A)
    const auto& peds = crowd.pedestrians();
    const size_t totalPeds = std::min<size_t>(peds.size(), kMaxDynamicPedestrians);
    pedestrianInstances_.resize(totalPeds);
    if (prevPedModels_.size() != totalPeds) {
        prevPedModels_.assign(totalPeds, math::Mat4{});
    }
    boneMatrices_.assign(totalPeds * kBonesPerPedestrian, math::Mat4{});

    for (size_t i = 0; i < totalPeds; ++i) {
        const auto& p = peds[i];
        const math::Mat4 curr = composeTransform(p.position, p.headingRad);
        const bool hadPrev = (std::fabs(prevPedModels_[i].m[12]) + std::fabs(prevPedModels_[i].m[14]) > 1e-3f);
        const math::Mat4 prev = hadPrev ? prevPedModels_[i] : curr;

        DynamicInstanceGpu inst{};
        std::memcpy(inst.currModel, curr.m.data(), 64U);
        std::memcpy(inst.prevModel, prev.m.data(), 64U);
        const float tintShift = static_cast<float>((p.id * 37U) % 100U) * 0.004f;
        inst.colorTint[0] = 0.75f + tintShift;
        inst.colorTint[1] = 0.78f + tintShift * 0.5f;
        inst.colorTint[2] = 0.85f;
        inst.colorTint[3] = 1.0f;
        inst.meta[0] = 1U;
        inst.meta[1] = (p.holdingUmbrella ? 1U : 0U) | (p.evadingVehicle ? 2U : 0U);
        pedestrianInstances_[i] = inst;
        prevPedModels_[i] = curr;

        // Populate 16-bone procedural walk / panic-evasion sprint cycle & umbrella deployment palette
        const size_t baseBone = i * kBonesPerPedestrian;
        const float cadence = p.evadingVehicle ? 10.5f : 5.2f;
        const float maxStrideRad = p.evadingVehicle ? 0.74f : 0.42f;
        const float walkPhase = elapsedSeconds * cadence * p.speedMultiplier + static_cast<float>(p.id) * 0.85f;
        const float strideAngle = std::sin(walkPhase) * maxStrideRad;
        const float bobY = std::fabs(std::cos(walkPhase)) * (p.evadingVehicle ? 0.075f : 0.045f);
        const math::Mat4 torsoMat = p.evadingVehicle
            ? math::multiply(makeTranslation(0.0f, bobY + 0.90f, 0.0f),
                             math::multiply(makeRotX(-0.26f), makeTranslation(0.0f, -0.90f, 0.0f)))
            : makeTranslation(0.0f, bobY, 0.0f);

        boneMatrices_[baseBone + 0U] = makeTranslation(0.0f, bobY, 0.0f);
        boneMatrices_[baseBone + 1U] = torsoMat;
        boneMatrices_[baseBone + 2U] = torsoMat;
        boneMatrices_[baseBone + 3U] = math::multiply(makeTranslation(0.0f, 0.82f, 0.0f),
                                                      math::multiply(makeRotX(strideAngle), makeTranslation(0.0f, -0.82f, 0.0f)));
        boneMatrices_[baseBone + 4U] = math::multiply(makeTranslation(0.0f, 0.82f, 0.0f),
                                                      math::multiply(makeRotX(-strideAngle), makeTranslation(0.0f, -0.82f, 0.0f)));
        const float armScale = p.evadingVehicle ? 1.15f : 0.75f;
        boneMatrices_[baseBone + 5U] = math::multiply(makeTranslation(0.0f, 1.32f, 0.0f),
                                                      math::multiply(makeRotX(-strideAngle * armScale), makeTranslation(0.0f, -1.32f, 0.0f)));
        boneMatrices_[baseBone + 6U] = (p.holdingUmbrella && !p.evadingVehicle)
                                           ? math::multiply(makeTranslation(0.0f, 1.32f, 0.0f),
                                                            math::multiply(makeRotX(-0.95f), makeTranslation(0.0f, -1.32f, 0.0f)))
                                           : math::multiply(makeTranslation(0.0f, 1.32f, 0.0f),
                                                            math::multiply(makeRotX(strideAngle * armScale), makeTranslation(0.0f, -1.32f, 0.0f)));
        // Bone 14: Umbrella canopy (full scale when raining, tilted during panic dodge, collapsed when dry)
        boneMatrices_[baseBone + 14U] = p.holdingUmbrella
                                            ? math::multiply(makeTranslation(0.0f, bobY * 0.6f, 0.0f),
                                                             p.evadingVehicle ? makeRotX(-0.18f) : math::Mat4{})
                                            : makeScale(0.0f, 0.0f, 0.0f);
    }
}

} // namespace ryokuen::world
