#include "city_generator.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ryokuen::world {

namespace {

class DeterministicRng {
public:
    explicit DeterministicRng(uint32_t seed) noexcept : state_(seed ? seed : 1U) {}

    uint32_t nextU32() noexcept {
        uint32_t x = state_;
        x ^= x << 13U;
        x ^= x >> 17U;
        x ^= x << 5U;
        state_ = x;
        return x;
    }

    float nextFloat(float minVal, float maxVal) noexcept {
        const float t = static_cast<float>(nextU32() & 0x00FFFFFFU) / static_cast<float>(0x01000000U);
        return minVal + t * (maxVal - minVal);
    }

private:
    uint32_t state_;
};

struct MaterialSpec {
    float r, g, b;
    float metallic;
    float roughness;
    float shadingModel; // 0=concrete/arch, 1=clearcoat/glass, 2=foliage, 3=wet asphalt
    float emissive;
};

uint32_t floatToBits(float v) noexcept {
    uint32_t bits = 0U;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

void pushQuad(CityMeshData& out,
              const math::Vec3& p0, const math::Vec3& p1,
              const math::Vec3& p2, const math::Vec3& p3,
              const math::Vec3& n,
              const MaterialSpec& mat) {
    const uint32_t base = static_cast<uint32_t>(out.vertices.size());
    auto emit = [&](const math::Vec3& p, float u, float v) {
        CityVertex vert{};
        vert.pos[0] = p.x; vert.pos[1] = p.y; vert.pos[2] = p.z;
        vert.normal[0] = n.x; vert.normal[1] = n.y; vert.normal[2] = n.z;
        vert.uv[0] = u; vert.uv[1] = v;
        vert.baseColor[0] = mat.r; vert.baseColor[1] = mat.g;
        vert.baseColor[2] = mat.b; vert.baseColor[3] = 1.0f;
        vert.materialParams[0] = mat.metallic;
        vert.materialParams[1] = mat.roughness;
        vert.materialParams[2] = mat.shadingModel;
        vert.materialParams[3] = mat.emissive;
        out.vertices.push_back(vert);
    };

    emit(p0, 0.0f, 0.0f);
    emit(p1, 1.0f, 0.0f);
    emit(p2, 1.0f, 1.0f);
    emit(p3, 0.0f, 1.0f);

    out.indices.push_back(base + 0U);
    out.indices.push_back(base + 1U);
    out.indices.push_back(base + 2U);
    out.indices.push_back(base + 0U);
    out.indices.push_back(base + 2U);
    out.indices.push_back(base + 3U);
}

void pushBox(CityMeshData& out,
             const math::Vec3& center,
             const math::Vec3& halfExtents,
             const MaterialSpec& mat,
             bool addCollider,
             float lodMaxDistance = 420.0f) {
    const uint32_t firstIndex = static_cast<uint32_t>(out.indices.size());
    const float x0 = center.x - halfExtents.x;
    const float x1 = center.x + halfExtents.x;
    const float y0 = center.y - halfExtents.y;
    const float y1 = center.y + halfExtents.y;
    const float z0 = center.z - halfExtents.z;
    const float z1 = center.z + halfExtents.z;

    // +Y (top)
    pushQuad(out, {x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, {0.0f, 1.0f, 0.0f}, mat);
    // -Y (bottom)
    pushQuad(out, {x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, {0.0f, -1.0f, 0.0f}, mat);
    // +Z (front)
    pushQuad(out, {x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, {0.0f, 0.0f, 1.0f}, mat);
    // -Z (back)
    pushQuad(out, {x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, {0.0f, 0.0f, -1.0f}, mat);
    // +X (right)
    pushQuad(out, {x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, {1.0f, 0.0f, 0.0f}, mat);
    // -X (left)
    pushQuad(out, {x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1.0f, 0.0f, 0.0f}, mat);

    const uint32_t indexCount = static_cast<uint32_t>(out.indices.size()) - firstIndex;
    const float radius = math::length(halfExtents);
    ClusterBoundsGpu cluster{};
    cluster.sphereCenterRadius[0] = center.x;
    cluster.sphereCenterRadius[1] = center.y;
    cluster.sphereCenterRadius[2] = center.z;
    cluster.sphereCenterRadius[3] = radius;
    cluster.indexCount = indexCount;
    cluster.firstIndex = firstIndex;
    cluster.vertexOffset = 0;
    cluster.lodMaxDistancePacked = floatToBits(lodMaxDistance);
    out.clusters.push_back(cluster);

    if (addCollider) {
        out.colliders.push_back(AabbCollider{{x0, y0, z0}, {x1, y1, z1}, false});
    }
}

void pushLight(CityMeshData& out, const math::Vec3& pos, float radius,
               float r, float g, float b, float intensity,
               const math::Vec3& spotDir = {0.0f, -1.0f, 0.0f},
               float cosOuterHalfAngle = -2.0f) {
    if (out.lights.size() >= 32U) {
        return;
    }
    CityLightGpu l{};
    l.posRadius[0] = pos.x; l.posRadius[1] = pos.y; l.posRadius[2] = pos.z; l.posRadius[3] = radius;
    l.colorIntensity[0] = r; l.colorIntensity[1] = g; l.colorIntensity[2] = b; l.colorIntensity[3] = intensity;
    const math::Vec3 nDir = math::normalize(spotDir);
    l.spotDirCosAngle[0] = nDir.x;
    l.spotDirCosAngle[1] = nDir.y;
    l.spotDirCosAngle[2] = nDir.z;
    l.spotDirCosAngle[3] = cosOuterHalfAngle;
    out.lights.push_back(l);
}

void pushParkedSportsCar(CityMeshData& out, const math::Vec3& pos, float paintR, float paintG, float paintB) {
    // Clear-coat car body (shadingModel = 1)
    const MaterialSpec bodyMat{paintR, paintG, paintB, 0.65f, 0.16f, 1.0f, 0.0f};
    const MaterialSpec cabinMat{0.06f, 0.08f, 0.11f, 0.25f, 0.06f, 1.0f, 0.0f};
    const MaterialSpec wheelMat{0.05f, 0.05f, 0.06f, 0.05f, 0.80f, 0.0f, 0.0f};
    const MaterialSpec headlightMat{1.0f, 0.94f, 0.82f, 0.0f, 0.10f, 0.0f, 10.0f};
    const MaterialSpec taillightMat{1.0f, 0.08f, 0.05f, 0.0f, 0.12f, 0.0f, 9.0f};

    pushBox(out, {pos.x, pos.y + 0.58f, pos.z}, {0.95f, 0.36f, 2.25f}, bodyMat, true, 160.0f);
    pushBox(out, {pos.x, pos.y + 1.10f, pos.z - 0.15f}, {0.80f, 0.24f, 1.10f}, cabinMat, false, 160.0f);
    // 4 wheels
    pushBox(out, {pos.x - 0.90f, pos.y + 0.34f, pos.z + 1.35f}, {0.16f, 0.34f, 0.34f}, wheelMat, false, 110.0f);
    pushBox(out, {pos.x + 0.90f, pos.y + 0.34f, pos.z + 1.35f}, {0.16f, 0.34f, 0.34f}, wheelMat, false, 110.0f);
    pushBox(out, {pos.x - 0.90f, pos.y + 0.34f, pos.z - 1.35f}, {0.16f, 0.34f, 0.34f}, wheelMat, false, 110.0f);
    pushBox(out, {pos.x + 0.90f, pos.y + 0.34f, pos.z - 1.35f}, {0.16f, 0.34f, 0.34f}, wheelMat, false, 110.0f);
    // Headlights & Taillights
    pushBox(out, {pos.x - 0.62f, pos.y + 0.64f, pos.z - 2.26f}, {0.22f, 0.10f, 0.04f}, headlightMat, false, 180.0f);
    pushBox(out, {pos.x + 0.62f, pos.y + 0.64f, pos.z - 2.26f}, {0.22f, 0.10f, 0.04f}, headlightMat, false, 180.0f);
    pushBox(out, {pos.x - 0.64f, pos.y + 0.66f, pos.z + 2.26f}, {0.26f, 0.09f, 0.04f}, taillightMat, false, 180.0f);
    pushBox(out, {pos.x + 0.64f, pos.y + 0.66f, pos.z + 2.26f}, {0.26f, 0.09f, 0.04f}, taillightMat, false, 180.0f);

    // Mark the last vehicle collider as drivable interaction target
    if (!out.colliders.empty()) {
        out.colliders.back().isVehicleTrigger = true;
    }

    pushLight(out, {pos.x, pos.y + 0.9f, pos.z - 2.4f}, 18.0f, 1.0f, 0.92f, 0.78f, 16.0f,
              {0.0f, -0.12f, -1.0f}, 0.8988f); // ~26 deg forward headlight cone
    pushLight(out, {pos.x, pos.y + 0.9f, pos.z + 2.4f}, 10.0f, 1.0f, 0.10f, 0.06f, 8.0f,
              {0.0f, -0.08f, 1.0f}, 0.5736f);  // ~55 deg rear taillight cone
}

} // namespace

CityMeshData generateRyokuenVerticalSlice(uint32_t deterministicSeed) {
    CityMeshData out{};
    out.vertices.reserve(16384U);
    out.indices.reserve(24576U);
    DeterministicRng rng(deterministicSeed);

    // 1. Base wet asphalt ground plane (320m x 320m, tiled into 4x4 clusters for GPU culling)
    const MaterialSpec wetAsphalt{0.13f, 0.135f, 0.145f, 0.0f, 0.62f, 3.0f, 0.0f};
    constexpr float tileSize = 80.0f;
    for (int gz = -2; gz < 2; ++gz) {
        for (int gx = -2; gx < 2; ++gx) {
            const float cx = (static_cast<float>(gx) + 0.5f) * tileSize;
            const float cz = (static_cast<float>(gz) + 0.5f) * tileSize;
            pushBox(out, {cx, -0.25f, cz}, {tileSize * 0.5f, 0.25f, tileSize * 0.5f}, wetAsphalt, false, 650.0f);
        }
    }

    // 2. Road lane markings & crosswalks along primary avenue (X=0) and cross street (Z=-30)
    const MaterialSpec laneWhite{0.82f, 0.83f, 0.85f, 0.0f, 0.45f, 3.0f, 0.0f};
    const MaterialSpec laneAmber{0.92f, 0.64f, 0.12f, 0.0f, 0.45f, 3.0f, 0.0f};
    for (int i = -14; i <= 14; ++i) {
        const float z = static_cast<float>(i) * 10.0f;
        pushBox(out, {0.0f, 0.015f, z}, {0.14f, 0.015f, 2.4f}, laneAmber, false, 220.0f);
        pushBox(out, {-7.2f, 0.015f, z}, {0.10f, 0.015f, 4.8f}, laneWhite, false, 220.0f);
        pushBox(out, {7.2f, 0.015f, z}, {0.10f, 0.015f, 4.8f}, laneWhite, false, 220.0f);
    }
    // Crosswalk stripes at Z = -20
    for (int s = -5; s <= 5; ++s) {
        pushBox(out, {static_cast<float>(s) * 1.25f, 0.018f, -20.0f}, {0.35f, 0.018f, 2.1f}, laneWhite, false, 180.0f);
    }

    // 3. Raised sidewalks on both sides of Ryokuen Central Avenue
    const MaterialSpec sidewalkMat{0.28f, 0.29f, 0.30f, 0.0f, 0.58f, 0.0f, 0.0f};
    pushBox(out, {-11.0f, 0.12f, 0.0f}, {3.2f, 0.12f, 150.0f}, sidewalkMat, false, 350.0f);
    pushBox(out, {11.0f, 0.12f, 0.0f}, {3.2f, 0.12f, 150.0f}, sidewalkMat, false, 350.0f);

    // 4. Shiokaze Skyway Elevated Dual-Deck Expressway crossing overhead at Z = -55m
    const MaterialSpec bridgeConcrete{0.34f, 0.35f, 0.37f, 0.0f, 0.72f, 0.0f, 0.0f};
    const MaterialSpec barrierMetal{0.22f, 0.24f, 0.27f, 0.78f, 0.38f, 0.0f, 0.0f};
    pushBox(out, {0.0f, 11.2f, -55.0f}, {150.0f, 1.1f, 8.5f}, bridgeConcrete, false, 600.0f);
    pushBox(out, {0.0f, 12.9f, -46.8f}, {150.0f, 0.85f, 0.35f}, barrierMetal, false, 520.0f);
    pushBox(out, {0.0f, 12.9f, -63.2f}, {150.0f, 0.85f, 0.35f}, barrierMetal, false, 520.0f);
    for (int px = -4; px <= 4; ++px) {
        const float x = static_cast<float>(px) * 32.0f + 16.0f;
        pushBox(out, {x, 5.1f, -55.0f}, {1.6f, 5.1f, 2.2f}, bridgeConcrete, true, 480.0f);
        // Sodium underpass work light
        pushBox(out, {x, 9.9f, -50.0f}, {0.6f, 0.15f, 0.35f},
                {1.0f, 0.68f, 0.25f, 0.0f, 0.2f, 0.0f, 11.0f}, false, 240.0f);
        if (std::abs(px) <= 1) {
            pushLight(out, {x, 9.2f, -50.0f}, 34.0f, 1.0f, 0.66f, 0.24f, 45.0f);
        }
    }

    // 5. Dense Urban Blocks:
    //    - West Side (X < -15): Kuroshio Pier warehouses, protagonist garage, mixed-use neon buildings
    //    - East Side (X > +15): Horizon Core glass curtain-wall skyscrapers & Irodori Cross neon strip
    const std::array<math::Vec3, 5> neonPalette = {{
        {0.05f, 0.92f, 1.00f}, // Cyber Cyan
        {1.00f, 0.14f, 0.56f}, // Shinjuku Magenta
        {1.00f, 0.64f, 0.10f}, // Warm Amber
        {0.18f, 1.00f, 0.52f}, // Emerald Jade
        {1.00f, 0.24f, 0.18f}  // Crimson Lantern
    }};

    for (int side = -1; side <= 1; side += 2) {
        for (int row = 0; row < 2; ++row) {
            for (int bz = -5; bz <= 5; ++bz) {
                const float zCenter = static_cast<float>(bz) * 24.0f;
                // Keep expressway clearance open around Z = -55
                if (zCenter > -68.0f && zCenter < -42.0f) {
                    continue;
                }
                // Keep protagonist garage plaza open at (-24, 18)
                if (side < 0 && row == 0 && bz == 1) {
                    continue;
                }

                const float xCenter = static_cast<float>(side) * (24.0f + static_cast<float>(row) * 28.0f);
                const float halfW = rng.nextFloat(7.5f, 10.5f);
                const float halfD = rng.nextFloat(8.0f, 10.2f);

                // Horizon Core (East) taller glass towers; Irodori/Kuroshio (West) dense mid-rise concrete
                const bool isGlassTower = (side > 0) && (row == 1 || (bz % 2 == 0));
                const float height = isGlassTower ? rng.nextFloat(54.0f, 128.0f) : rng.nextFloat(16.0f, 42.0f);

                MaterialSpec bldgMat{};
                if (isGlassTower) {
                    bldgMat = {0.14f, 0.19f, 0.25f, 0.45f, 0.08f, 1.0f, 0.0f};
                } else {
                    const float tint = rng.nextFloat(0.22f, 0.42f);
                    bldgMat = {tint, tint * 0.98f, tint * 0.95f, 0.08f, 0.74f, 0.0f, 0.0f};
                }

                pushBox(out, {xCenter, height * 0.5f, zCenter}, {halfW, height * 0.5f, halfD},
                        bldgMat, row == 0, isGlassTower ? 800.0f : 500.0f);

                // Vertical Japanese-style neon signage facing the main avenue on front-row buildings
                if (row == 0) {
                    const auto& nc = neonPalette[static_cast<size_t>((bz + 10 + (side > 0 ? 2 : 0)) % 5)];
                    const float signX = xCenter - static_cast<float>(side) * (halfW + 0.55f);
                    const float signH = rng.nextFloat(4.5f, 9.5f);
                    const float signY = rng.nextFloat(7.0f, std::min(height - 3.0f, 22.0f));
                    const MaterialSpec signMat{nc.x, nc.y, nc.z, 0.0f, 0.18f, 0.0f, 12.5f};
                    pushBox(out, {signX, signY, zCenter + rng.nextFloat(-4.0f, 4.0f)},
                            {0.25f, signH * 0.5f, 0.95f}, signMat, false, 320.0f);

                    if (std::abs(bz) <= 2) {
                        pushLight(out,
                                  {signX - static_cast<float>(side) * 2.2f, signY, zCenter},
                                  28.0f, nc.x, nc.y, nc.z, 36.0f);
                    }
                }
            }
        }
    }

    // 6. Protagonist's Kuroshio Pier Garage (open shutter bay at X=-24, Z=+20)
    const MaterialSpec garageSteel{0.19f, 0.21f, 0.24f, 0.72f, 0.44f, 0.0f, 0.0f};
    const MaterialSpec workLamp{1.0f, 0.92f, 0.76f, 0.0f, 0.15f, 0.0f, 14.0f};
    // Back, left, right walls & roof (open on +X side facing avenue)
    pushBox(out, {-32.0f, 3.2f, 20.0f}, {0.4f, 3.2f, 7.5f}, garageSteel, true, 260.0f);
    pushBox(out, {-24.5f, 3.2f, 12.5f}, {7.5f, 3.2f, 0.4f}, garageSteel, true, 260.0f);
    pushBox(out, {-24.5f, 3.2f, 27.5f}, {7.5f, 3.2f, 0.4f}, garageSteel, true, 260.0f);
    pushBox(out, {-24.5f, 6.4f, 20.0f}, {7.8f, 0.35f, 7.8f}, garageSteel, false, 260.0f);
    pushBox(out, {-24.0f, 5.9f, 20.0f}, {2.2f, 0.12f, 0.35f}, workLamp, false, 220.0f);
    pushLight(out, {-23.0f, 5.2f, 20.0f}, 24.0f, 1.0f, 0.90f, 0.72f, 38.0f);

    // 7. Kuroshio Shipping Containers (stacked corrugated steel in industrial colors)
    const std::array<MaterialSpec, 3> containerMats = {{
        {0.58f, 0.14f, 0.12f, 0.65f, 0.52f, 0.0f, 0.0f}, // Rust Red
        {0.11f, 0.28f, 0.48f, 0.65f, 0.48f, 0.0f, 0.0f}, // Maritime Blue
        {0.14f, 0.38f, 0.24f, 0.62f, 0.50f, 0.0f, 0.0f}  // Cargo Green
    }};
    pushBox(out, {-40.0f, 1.45f, 16.0f}, {1.25f, 1.45f, 6.1f}, containerMats[0], true, 300.0f);
    pushBox(out, {-40.0f, 4.35f, 16.5f}, {1.25f, 1.45f, 6.1f}, containerMats[1], true, 300.0f);
    pushBox(out, {-43.2f, 1.45f, 19.0f}, {1.25f, 1.45f, 6.1f}, containerMats[2], true, 300.0f);

    // 8. Streetlamps & Foliage Trees along sidewalks
    const MaterialSpec poleMat{0.18f, 0.20f, 0.22f, 0.85f, 0.36f, 0.0f, 0.0f};
    const MaterialSpec lampBulb{1.0f, 0.84f, 0.58f, 0.0f, 0.15f, 0.0f, 14.0f};
    const MaterialSpec trunkMat{0.22f, 0.16f, 0.11f, 0.0f, 0.88f, 0.0f, 0.0f};
    const MaterialSpec foliageMat{0.12f, 0.30f, 0.14f, 0.0f, 0.58f, 2.0f, 0.0f};

    for (int i = -4; i <= 4; ++i) {
        const float z = static_cast<float>(i) * 26.0f;
        for (int side = -1; side <= 1; side += 2) {
            const float x = static_cast<float>(side) * 8.6f;
            pushBox(out, {x, 3.6f, z}, {0.11f, 3.6f, 0.11f}, poleMat, false, 240.0f);
            pushBox(out, {x - static_cast<float>(side) * 0.85f, 7.1f, z}, {0.95f, 0.09f, 0.12f}, poleMat, false, 240.0f);
            pushBox(out, {x - static_cast<float>(side) * 1.55f, 6.96f, z}, {0.32f, 0.07f, 0.20f}, lampBulb, false, 240.0f);
            if (std::abs(i) <= 2) {
                pushLight(out, {x - static_cast<float>(side) * 1.55f, 6.6f, z}, 26.0f, 1.0f, 0.82f, 0.54f, 28.0f);
            }

            // Coastal Zelkova street tree alternating between lamps
            const float tz = z + 13.0f;
            const float tx = static_cast<float>(side) * 12.2f;
            pushBox(out, {tx, 1.8f, tz}, {0.22f, 1.8f, 0.22f}, trunkMat, true, 180.0f);
            pushBox(out, {tx, 4.6f, tz}, {1.9f, 1.5f, 1.9f}, foliageMat, false, 220.0f);
        }
    }

    // 9. Clear-coat parked hero & urban vehicles
    pushParkedSportsCar(out, {-19.5f, 0.0f, 20.0f}, 0.08f, 0.16f, 0.28f); // Protagonist Midnight Blue GT
    pushParkedSportsCar(out, {4.2f, 0.0f, -6.0f}, 0.72f, 0.10f, 0.12f);   // Crimson Coupe
    pushParkedSportsCar(out, {-4.2f, 0.0f, -34.0f}, 0.76f, 0.78f, 0.82f); // Pearl Silver Sedan

    return out;
}

} // namespace ryokuen::world
