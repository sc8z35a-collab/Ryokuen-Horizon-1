#include "world_streamer.hpp"

#include "../core/asset_integrity.hpp"
#include "../core/checked_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ryokuen::world {

namespace {

constexpr uint32_t kChunkMagic = 0x434B5952U; // "RYKC"
constexpr uint32_t kChunkVersion = 1U;
constexpr size_t kHeaderSizeBytes = 68U; // 9 x uint32_t (36B) + 32B SHA-256

uint32_t nextHash(uint32_t& s) noexcept {
    s ^= s << 13U;
    s ^= s >> 17U;
    s ^= s << 5U;
    return s;
}

float rand01(uint32_t& s) noexcept {
    return static_cast<float>(nextHash(s) & 0x00FFFFFFU) / static_cast<float>(0x01000000U);
}

void appendBox(CityMeshData& mesh,
               const math::Vec3& center,
               const math::Vec3& halfExt,
               const std::array<float, 4>& color,
               float metallic,
               float roughness,
               float shadingModel,
               float emissive) {
    const float x0 = center.x - halfExt.x;
    const float x1 = center.x + halfExt.x;
    const float y0 = center.y - halfExt.y;
    const float y1 = center.y + halfExt.y;
    const float z0 = center.z - halfExt.z;
    const float z1 = center.z + halfExt.z;

    auto pushQuad = [&](const std::array<math::Vec3, 4>& pts, const math::Vec3& n) {
        const uint32_t qBase = static_cast<uint32_t>(mesh.vertices.size());
        const std::array<math::Vec2, 4> uvs{{{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}}};
        for (size_t i = 0; i < 4U; ++i) {
            CityVertex v{};
            v.pos[0] = pts[i].x;
            v.pos[1] = pts[i].y;
            v.pos[2] = pts[i].z;
            v.normal[0] = n.x;
            v.normal[1] = n.y;
            v.normal[2] = n.z;
            v.uv[0] = uvs[i].x;
            v.uv[1] = uvs[i].y;
            v.baseColor[0] = color[0];
            v.baseColor[1] = color[1];
            v.baseColor[2] = color[2];
            v.baseColor[3] = color[3];
            v.materialParams[0] = metallic;
            v.materialParams[1] = roughness;
            v.materialParams[2] = shadingModel;
            v.materialParams[3] = emissive;
            mesh.vertices.push_back(v);
        }
        mesh.indices.push_back(qBase);
        mesh.indices.push_back(qBase + 1U);
        mesh.indices.push_back(qBase + 2U);
        mesh.indices.push_back(qBase);
        mesh.indices.push_back(qBase + 2U);
        mesh.indices.push_back(qBase + 3U);
    };

    pushQuad({{{x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}}}, {0.0f, 0.0f, 1.0f});
    pushQuad({{{x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}}}, {0.0f, 0.0f, -1.0f});
    pushQuad({{{x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}}}, {-1.0f, 0.0f, 0.0f});
    pushQuad({{{x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}}}, {1.0f, 0.0f, 0.0f});
    pushQuad({{{x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}}}, {0.0f, 1.0f, 0.0f});
}

bool isFiniteVec3(const float v[3]) noexcept {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool constantTimeDigestEquals(const std::array<uint8_t, 32>& a,
                              const std::array<uint8_t, 32>& b) noexcept {
    uint8_t diff = 0U;
    for (size_t i = 0; i < 32U; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0U;
}

std::array<float, 4> districtTint(DistrictType d) noexcept {
    switch (d) {
        case DistrictType::NeonCore:           return {0.18f, 0.56f, 0.78f, 1.0f};
        case DistrictType::HarborPort:         return {0.22f, 0.44f, 0.54f, 1.0f};
        case DistrictType::OldArcade:          return {0.72f, 0.42f, 0.22f, 1.0f};
        case DistrictType::HillsideResidences: return {0.36f, 0.50f, 0.34f, 1.0f};
        case DistrictType::IndustrialPlant:    return {0.58f, 0.46f, 0.28f, 1.0f};
        default:                               return {0.30f, 0.35f, 0.42f, 1.0f};
    }
}

float districtSkylineHeight(DistrictType d) noexcept {
    switch (d) {
        case DistrictType::NeonCore:           return 76.0f;
        case DistrictType::HarborPort:         return 34.0f;
        case DistrictType::OldArcade:          return 22.0f;
        case DistrictType::HillsideResidences: return 28.0f;
        case DistrictType::IndustrialPlant:    return 52.0f;
        default:                               return 36.0f;
    }
}

} // namespace

WorldStreamer::WorldStreamer(uint32_t worldSeed) noexcept
    : worldSeed_(worldSeed) {}

CellCoord WorldStreamer::worldToCell(const math::Vec3& worldPos) noexcept {
    const int32_t cx = static_cast<int32_t>(std::floor((worldPos.x + kCellSizeMeters * 0.5f) / kCellSizeMeters));
    const int32_t cz = static_cast<int32_t>(std::floor((worldPos.z + kCellSizeMeters * 0.5f) / kCellSizeMeters));
    return {
        std::clamp(cx, kGridMin, kGridMax),
        std::clamp(cz, kGridMin, kGridMax)
    };
}

DistrictType WorldStreamer::districtForCell(CellCoord c) noexcept {
    if (c.z >= 1) {
        return DistrictType::HarborPort;
    }
    if (c.z <= -1 && std::abs(c.x) <= 1) {
        return DistrictType::HillsideResidences;
    }
    if (c.x <= -1) {
        return DistrictType::OldArcade;
    }
    if (c.x >= 1) {
        return DistrictType::IndustrialPlant;
    }
    return DistrictType::NeonCore;
}

const char* WorldStreamer::districtName(DistrictType d) noexcept {
    switch (d) {
        case DistrictType::NeonCore:           return "Neon Core";
        case DistrictType::HarborPort:         return "Harbor Port";
        case DistrictType::OldArcade:          return "Old Arcade";
        case DistrictType::HillsideResidences: return "Hillside Residences";
        case DistrictType::IndustrialPlant:    return "Industrial Plant";
        default:                               return "Ryokuen";
    }
}

uint8_t WorldStreamer::computeOctantDirection(const math::Vec3& cameraPos,
                                              const math::Vec3& cellCenter) noexcept {
    const float dx = cameraPos.x - cellCenter.x;
    const float dz = cameraPos.z - cellCenter.z;
    float angle = std::atan2(dz, dx); // -pi..pi
    if (angle < 0.0f) {
        angle += 2.0f * math::kPi;
    }
    const uint32_t oct = static_cast<uint32_t>(std::floor((angle / (2.0f * math::kPi)) * 8.0f)) & 7U;
    return static_cast<uint8_t>(oct);
}

uint64_t WorldStreamer::cellKey(CellCoord c) noexcept {
    const uint64_t ux = static_cast<uint64_t>(static_cast<uint32_t>(c.x));
    const uint64_t uz = static_cast<uint64_t>(static_cast<uint32_t>(c.z));
    return (ux << 32ULL) | uz;
}

uint32_t WorldStreamer::targetWindowCellCount() const noexcept {
    uint32_t count = 0U;
    for (int32_t dz = -1; dz <= 1; ++dz) {
        for (int32_t dx = -1; dx <= 1; ++dx) {
            const int32_t cx = currentCenter_.x + dx;
            const int32_t cz = currentCenter_.z + dz;
            if (cx >= kGridMin && cx <= kGridMax && cz >= kGridMin && cz <= kGridMax) {
                ++count;
            }
        }
    }
    return count;
}

CityMeshData WorldStreamer::generateDistrictCellMesh(CellCoord coord,
                                                     DistrictType district,
                                                     uint32_t worldSeed) {
    CityMeshData mesh{};
    const float originX = static_cast<float>(coord.x) * kCellSizeMeters;
    const float originZ = static_cast<float>(coord.z) * kCellSizeMeters;
    uint32_t rng = worldSeed ^ (static_cast<uint32_t>(coord.x + 17) * 73856093U) ^
                   (static_cast<uint32_t>(coord.z + 31) * 19349663U);
    if (rng == 0U) rng = 0x51A7F3C1U;

    // Ground wet asphalt slab (Shading Model 3: wet puddles, ripple normals, road markings & manholes)
    // Lower slightly by 0.04m in cell (0,0) so the hero vertical slice pavement takes clean Reverse-Z priority.
    const float groundTopOffset = (coord.x == 0 && coord.z == 0) ? -0.29f : -0.25f;
    appendBox(mesh, {originX, groundTopOffset, originZ},
              {kCellSizeMeters * 0.5f, 0.25f, kCellSizeMeters * 0.5f},
              {0.08f, 0.085f, 0.095f, 1.0f}, 0.04f, 0.24f, 3.0f, 0.0f);

    const std::array<float, 4> tint = districtTint(district);
    const uint32_t blockCols = 4U;
    const uint32_t blockRows = 4U;

    for (uint32_t bx = 0U; bx < blockCols; ++bx) {
        for (uint32_t bz = 0U; bz < blockRows; ++bz) {
            const float localX = (static_cast<float>(bx) - 1.5f) * 66.0f;
            const float localZ = (static_cast<float>(bz) - 1.5f) * 66.0f;
            // Keep central boulevard clear for smooth vehicle traversal across district borders
            if (std::fabs(localX) < 20.0f || std::fabs(localZ) < 20.0f) {
                continue;
            }
            const float wx = originX + localX;
            const float wz = originZ + localZ;
            // Leave central hero vertical-slice footprint open in cell (0,0) to prevent overlapping geometry
            if (coord.x == 0 && coord.z == 0 && std::fabs(wx) < 64.0f && std::fabs(wz) < 64.0f) {
                continue;
            }

            const float w = 14.0f + rand01(rng) * 10.0f;
            const float d = 14.0f + rand01(rng) * 10.0f;
            float h = 24.0f;
            float emissive = 0.0f;
            float roughness = 0.42f;
            float metallic = 0.18f;
            float shadingModel = 0.0f; // Concrete + 3D Interior Mapping + procedural neon signage

            switch (district) {
                case DistrictType::NeonCore:
                    h = 34.0f + rand01(rng) * 46.0f;
                    roughness = 0.14f;
                    metallic = 0.42f;
                    shadingModel = 1.0f; // Curtain-wall 3D glass towers
                    break;
                case DistrictType::HarborPort:
                    h = 8.0f + rand01(rng) * 16.0f;
                    roughness = 0.42f;
                    metallic = 0.65f;
                    shadingModel = 0.0f;
                    break;
                case DistrictType::OldArcade:
                    h = 10.0f + rand01(rng) * 12.0f;
                    roughness = 0.52f;
                    metallic = 0.12f;
                    shadingModel = 0.0f;
                    break;
                case DistrictType::HillsideResidences:
                    h = 9.0f + rand01(rng) * 15.0f;
                    roughness = 0.60f;
                    metallic = 0.08f;
                    shadingModel = 0.0f;
                    break;
                case DistrictType::IndustrialPlant:
                    h = 22.0f + rand01(rng) * 30.0f;
                    roughness = 0.35f;
                    metallic = 0.78f;
                    shadingModel = 0.0f;
                    break;
                default:
                    break;
            }

            const std::array<float, 4> col{
                std::clamp(tint[0] * (0.55f + rand01(rng) * 0.45f), 0.08f, 0.85f),
                std::clamp(tint[1] * (0.55f + rand01(rng) * 0.45f), 0.08f, 0.85f),
                std::clamp(tint[2] * (0.55f + rand01(rng) * 0.45f), 0.08f, 0.85f),
                1.0f
            };
            appendBox(mesh, {wx, h * 0.5f, wz}, {w * 0.5f, h * 0.5f, d * 0.5f},
                      col, metallic, roughness, shadingModel, emissive);

            // District-distinct rooftop silhouette details (HVAC units, comm spires, cranes, stacks - Q64:A)
            const std::array<float, 4> roofMetal{0.18f, 0.20f, 0.23f, 1.0f};
            appendBox(mesh, {wx - w * 0.18f, h + 1.35f, wz + d * 0.16f}, {2.2f, 1.35f, 1.8f},
                      roofMetal, 0.65f, 0.38f, 0.0f, 0.0f);
            if (district == DistrictType::NeonCore) {
                // Rooftop beacon spire + cyan/amber obstruction light
                appendBox(mesh, {wx + w * 0.15f, h + 6.5f, wz - d * 0.15f}, {0.35f, 6.5f, 0.35f},
                          {0.25f, 0.28f, 0.32f, 1.0f}, 0.90f, 0.25f, 0.0f, 0.0f);
                appendBox(mesh, {wx + w * 0.15f, h + 13.4f, wz - d * 0.15f}, {0.55f, 0.55f, 0.55f},
                          {0.98f, 0.22f, 0.18f, 1.0f}, 0.10f, 0.20f, 0.0f, 6.0f);
            } else if (district == DistrictType::IndustrialPlant) {
                // Twin exhaust stacks with amber warning collars
                appendBox(mesh, {wx + w * 0.22f, h + 5.0f, wz}, {1.1f, 5.0f, 1.1f},
                          {0.24f, 0.22f, 0.20f, 1.0f}, 0.82f, 0.42f, 0.0f, 0.0f);
                appendBox(mesh, {wx - w * 0.22f, h + 4.2f, wz - d * 0.18f}, {0.95f, 4.2f, 0.95f},
                          {0.24f, 0.22f, 0.20f, 1.0f}, 0.82f, 0.42f, 0.0f, 0.0f);
            } else if (district == DistrictType::OldArcade) {
                // Illuminated street-level neon fascia canopy
                const std::array<float, 4> neonCol = (bx % 2U == 0U)
                    ? std::array<float, 4>{0.95f, 0.42f, 0.12f, 1.0f}
                    : std::array<float, 4>{0.12f, 0.85f, 0.95f, 1.0f};
                appendBox(mesh, {wx, 4.2f, wz + d * 0.5f + 0.65f}, {w * 0.42f, 0.55f, 0.65f},
                          neonCol, 0.15f, 0.20f, 0.0f, 4.2f);
            } else if (district == DistrictType::HarborPort) {
                // Harbor container gantry overhead rail
                appendBox(mesh, {wx, h + 2.6f, wz}, {w * 0.58f, 0.75f, 1.2f},
                          {0.72f, 0.28f, 0.14f, 1.0f}, 0.75f, 0.45f, 0.0f, 0.0f);
            }

            AabbCollider bc{};
            bc.minBounds = {wx - w * 0.5f, 0.0f, wz - d * 0.5f};
            bc.maxBounds = {wx + w * 0.5f, h, wz + d * 0.5f};
            bc.isVehicleTrigger = false;
            mesh.colliders.push_back(bc);
        }
    }

    return mesh;
}

std::vector<std::byte> WorldStreamer::serializeVerifiedCellChunk(CellCoord coord, uint32_t worldSeed) {
    const DistrictType dist = districtForCell(coord);
    const CityMeshData mesh = generateDistrictCellMesh(coord, dist, worldSeed);

    const size_t vertsBytes = mesh.vertices.size() * sizeof(CityVertex);
    const size_t idxBytes = mesh.indices.size() * sizeof(uint32_t);
    const size_t colBytes = mesh.colliders.size() * sizeof(AabbCollider);
    const size_t payloadBytes = vertsBytes + idxBytes + colBytes;

    std::vector<std::byte> payload;
    payload.reserve(payloadBytes);
    auto appendRaw = [&](const void* src, size_t len) {
        const auto* b = reinterpret_cast<const std::byte*>(src);
        payload.insert(payload.end(), b, b + len);
    };
    if (vertsBytes > 0U) appendRaw(mesh.vertices.data(), vertsBytes);
    if (idxBytes > 0U) appendRaw(mesh.indices.data(), idxBytes);
    if (colBytes > 0U) appendRaw(mesh.colliders.data(), colBytes);

    const auto digest = security::Sha256::compute(std::span<const std::byte>(payload.data(), payload.size()));

    std::vector<std::byte> out;
    out.reserve(kHeaderSizeBytes + payloadBytes);
    auto appendPod = [&](const auto& v) {
        const auto* b = reinterpret_cast<const std::byte*>(&v);
        out.insert(out.end(), b, b + sizeof(v));
    };

    const uint32_t distU32 = static_cast<uint32_t>(dist);
    const uint32_t vCount = static_cast<uint32_t>(mesh.vertices.size());
    const uint32_t iCount = static_cast<uint32_t>(mesh.indices.size());
    const uint32_t cCount = static_cast<uint32_t>(mesh.colliders.size());
    const uint32_t pBytes = static_cast<uint32_t>(payloadBytes);

    appendPod(kChunkMagic);
    appendPod(kChunkVersion);
    appendPod(coord.x);
    appendPod(coord.z);
    appendPod(distU32);
    appendPod(vCount);
    appendPod(iCount);
    appendPod(cCount);
    appendPod(pBytes);
    out.insert(out.end(),
               reinterpret_cast<const std::byte*>(digest.data()),
               reinterpret_cast<const std::byte*>(digest.data() + digest.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

bool WorldStreamer::validateAndDeserializeChunk(std::span<const std::byte> chunkBytes,
                                                StreamedCellData& outCell) {
    if (chunkBytes.size() < kHeaderSizeBytes || chunkBytes.size() > kMaxChunkBytes) {
        return false;
    }

    security::CheckedBufferReader reader(chunkBytes);
    WorldChunkHeader hdr{};
    if (!reader.readPod(hdr.magic) || hdr.magic != kChunkMagic) return false;
    if (!reader.readPod(hdr.version) || hdr.version != kChunkVersion) return false;
    if (!reader.readPod(hdr.cellX) || hdr.cellX < kGridMin || hdr.cellX > kGridMax) return false;
    if (!reader.readPod(hdr.cellZ) || hdr.cellZ < kGridMin || hdr.cellZ > kGridMax) return false;
    if (!reader.readPod(hdr.district) || hdr.district > static_cast<uint32_t>(DistrictType::IndustrialPlant)) {
        return false;
    }
    if (!reader.readPod(hdr.vertexCount) || hdr.vertexCount > kMaxVerticesPerCell) return false;
    if (!reader.readPod(hdr.indexCount) || hdr.indexCount > kMaxIndicesPerCell) return false;
    if (!reader.readPod(hdr.colliderCount) || hdr.colliderCount > kMaxCollidersPerCell) return false;
    if (!reader.readPod(hdr.payloadBytes)) return false;

    if (!reader.readBytes(std::as_writable_bytes(std::span<uint8_t, 32>(hdr.sha256)))) {
        return false;
    }

    // Overflow-safe exact payload size verification
    const uint64_t vBytes = static_cast<uint64_t>(hdr.vertexCount) * sizeof(CityVertex);
    const uint64_t iBytes = static_cast<uint64_t>(hdr.indexCount) * sizeof(uint32_t);
    const uint64_t cBytes = static_cast<uint64_t>(hdr.colliderCount) * sizeof(AabbCollider);
    const uint64_t expectedPayload = vBytes + iBytes + cBytes;
    if (expectedPayload != hdr.payloadBytes) return false;
    if (kHeaderSizeBytes + expectedPayload != chunkBytes.size()) return false;

    const auto payloadSpan = chunkBytes.subspan(kHeaderSizeBytes, hdr.payloadBytes);
    const auto actualDigest = security::Sha256::compute(payloadSpan);
    if (!constantTimeDigestEquals(actualDigest, hdr.sha256)) {
        return false; // Fail-closed on tampered chunk payload
    }

    StreamedCellData parsed{};
    parsed.coord = {hdr.cellX, hdr.cellZ};
    parsed.district = static_cast<DistrictType>(hdr.district);
    parsed.mesh.vertices.resize(hdr.vertexCount);
    parsed.mesh.indices.resize(hdr.indexCount);
    parsed.mesh.colliders.resize(hdr.colliderCount);

    size_t off = 0U;
    if (vBytes > 0U) {
        std::memcpy(parsed.mesh.vertices.data(), payloadSpan.data() + off, static_cast<size_t>(vBytes));
        off += static_cast<size_t>(vBytes);
    }
    if (iBytes > 0U) {
        std::memcpy(parsed.mesh.indices.data(), payloadSpan.data() + off, static_cast<size_t>(iBytes));
        off += static_cast<size_t>(iBytes);
    }
    if (cBytes > 0U) {
        std::memcpy(parsed.mesh.colliders.data(), payloadSpan.data() + off, static_cast<size_t>(cBytes));
    }

    // Validate vertex finiteness, triangle index bounds & collider geometry invariants (DoS / OOB / NaN physics defense)
    if ((hdr.indexCount % 3U) != 0U) {
        return false;
    }
    for (const auto& v : parsed.mesh.vertices) {
        if (!isFiniteVec3(v.pos) || !isFiniteVec3(v.normal)) {
            return false;
        }
    }
    for (uint32_t idx : parsed.mesh.indices) {
        if (idx >= hdr.vertexCount) {
            return false;
        }
    }
    for (const auto& col : parsed.mesh.colliders) {
        const float minArr[3]{col.minBounds.x, col.minBounds.y, col.minBounds.z};
        const float maxArr[3]{col.maxBounds.x, col.maxBounds.y, col.maxBounds.z};
        if (!isFiniteVec3(minArr) || !isFiniteVec3(maxArr) ||
            col.minBounds.x > col.maxBounds.x ||
            col.minBounds.y > col.maxBounds.y ||
            col.minBounds.z > col.maxBounds.z) {
            return false;
        }
    }

    parsed.approximateBytes = parsed.mesh.approximateByteSize();
    parsed.verified = true;
    outCell = std::move(parsed);
    return true;
}

uint32_t WorldStreamer::update(const math::Vec3& playerPos, uint32_t maxLoadsPerTick) {
    currentCenter_ = worldToCell(playerPos);
    currentDistrict_ = districtForCell(currentCenter_);
    uint32_t mutations = 0U;

    // 1. Evict cells outside the 3x3 active streaming window
    for (auto it = activeCells_.begin(); it != activeCells_.end();) {
        const CellCoord c = it->second.coord;
        const int32_t chebyshev = std::max(std::abs(c.x - currentCenter_.x), std::abs(c.z - currentCenter_.z));
        if (chebyshev > 1) {
            it = activeCells_.erase(it);
            ++mutations;
        } else {
            ++it;
        }
    }

    // 2. Load missing cells within 3x3 active window respecting per-frame upload cap
    uint32_t loadedThisTick = 0U;
    const uint32_t cap = std::max(maxLoadsPerTick, 1U);
    for (int32_t dz = -1; dz <= 1 && loadedThisTick < cap; ++dz) {
        for (int32_t dx = -1; dx <= 1 && loadedThisTick < cap; ++dx) {
            const CellCoord c{currentCenter_.x + dx, currentCenter_.z + dz};
            if (c.x < kGridMin || c.x > kGridMax || c.z < kGridMin || c.z > kGridMax) {
                continue;
            }
            const uint64_t key = cellKey(c);
            if (activeCells_.find(key) != activeCells_.end()) {
                continue;
            }
            const auto chunk = serializeVerifiedCellChunk(c, worldSeed_);
            StreamedCellData cell{};
            if (validateAndDeserializeChunk(chunk, cell)) {
                activeCells_.emplace(key, std::move(cell));
                ++loadedThisTick;
                ++mutations;
            } else {
                ++rejectedChunks_;
            }
        }
    }

    // 3. Refresh octahedral 8-direction HLOD impostors for all distant cells outside 3x3 window
    hlodProxies_.clear();
    hlodProxies_.reserve(25U);
    for (int32_t cz = kGridMin; cz <= kGridMax; ++cz) {
        for (int32_t cx = kGridMin; cx <= kGridMax; ++cx) {
            const CellCoord c{cx, cz};
            const int32_t chebyshev = std::max(std::abs(cx - currentCenter_.x), std::abs(cz - currentCenter_.z));
            if (chebyshev <= 1) {
                continue;
            }
            OctahedralHlodProxy proxy{};
            proxy.cell = c;
            proxy.district = districtForCell(c);
            proxy.centerWorld = {
                static_cast<float>(cx) * kCellSizeMeters,
                0.0f,
                static_cast<float>(cz) * kCellSizeMeters
            };
            proxy.skylineHeight = districtSkylineHeight(proxy.district);
            proxy.dominantTint = districtTint(proxy.district);
            proxy.activeOctantDir = computeOctantDirection(playerPos, proxy.centerWorld);
            hlodProxies_.push_back(proxy);
        }
    }

    if (mutations > 0U) {
        ++worldRevision_;
    }
    return mutations;
}

void WorldStreamer::evictAll() noexcept {
    activeCells_.clear();
    hlodProxies_.clear();
    ++worldRevision_;
}

uint64_t WorldStreamer::totalResidentBytes() const noexcept {
    uint64_t total = 0ULL;
    for (const auto& kv : activeCells_) {
        total += kv.second.approximateBytes;
    }
    return total;
}

void WorldStreamer::gatherActiveColliders(std::vector<AabbCollider>& outColliders) const {
    outColliders.clear();
    for (const auto& kv : activeCells_) {
        const auto& cols = kv.second.mesh.colliders;
        outColliders.insert(outColliders.end(), cols.begin(), cols.end());
    }
}

} // namespace ryokuen::world
