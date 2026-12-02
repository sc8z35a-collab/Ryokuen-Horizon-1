#include "asset_loader.hpp"

#include "../core/checked_reader.hpp"
#include "tiny_gltf_v3.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace ryokuen::assets {

namespace {

constexpr std::array<uint8_t, 12> kKtx2Identifier{
    0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A
};

// Vulkan VkFormat numeric values for ASTC LDR formats (spec-constant)
constexpr uint32_t kVkFormatAstc4x4Unorm = 157U;
constexpr uint32_t kVkFormatAstc4x4Srgb  = 158U;
constexpr uint32_t kVkFormatAstc6x6Unorm = 165U;
constexpr uint32_t kVkFormatAstc6x6Srgb  = 166U;
constexpr uint32_t kVkFormatAstc8x8Unorm = 171U;
constexpr uint32_t kVkFormatAstc8x8Srgb  = 172U;

bool isSupportedAstcFormat(uint32_t vkFmt) noexcept {
    return vkFmt == kVkFormatAstc4x4Unorm || vkFmt == kVkFormatAstc4x4Srgb ||
           vkFmt == kVkFormatAstc6x6Unorm || vkFmt == kVkFormatAstc6x6Srgb ||
           vkFmt == kVkFormatAstc8x8Unorm || vkFmt == kVkFormatAstc8x8Srgb;
}

bool checkedAddU64(uint64_t a, uint64_t b, uint64_t& out) noexcept {
    if (b > (std::numeric_limits<uint64_t>::max() - a)) {
        return false;
    }
    out = a + b;
    return true;
}

bool checkedMulU64(uint64_t a, uint64_t b, uint64_t& out) noexcept {
    if (a != 0ULL && b > (std::numeric_limits<uint64_t>::max() / a)) {
        return false;
    }
    out = a * b;
    return true;
}

bool readFloat3FromAccessor(const tg3_model& model, int32_t accessorIdx,
                            std::vector<std::array<float, 3>>& out, size_t maxCount) {
    out.clear();
    if (accessorIdx < 0 || static_cast<uint32_t>(accessorIdx) >= model.accessors_count) {
        return false;
    }
    const tg3_accessor& acc = model.accessors[accessorIdx];
    if (acc.component_type != TG3_COMPONENT_TYPE_FLOAT || acc.type != TG3_TYPE_VEC3 ||
        acc.count == 0ULL || acc.count > maxCount || acc.buffer_view < 0 ||
        static_cast<uint32_t>(acc.buffer_view) >= model.buffer_views_count) {
        return false;
    }
    const tg3_buffer_view& bv = model.buffer_views[acc.buffer_view];
    if (bv.buffer < 0 || static_cast<uint32_t>(bv.buffer) >= model.buffers_count) {
        return false;
    }
    const tg3_buffer& buf = model.buffers[bv.buffer];
    if (buf.data.data == nullptr) {
        return false;
    }
    const uint64_t stride = (bv.byte_stride > 0ULL) ? bv.byte_stride : 12ULL;
    if (stride < 12ULL || (stride % 4ULL) != 0ULL) {
        return false;
    }
    uint64_t bvEnd = 0ULL;
    if (!checkedAddU64(bv.byte_offset, bv.byte_length, bvEnd) || bvEnd > buf.data.count) {
        return false;
    }
    uint64_t spanBeforeLast = 0ULL;
    uint64_t required = 0ULL;
    uint64_t accEndInBv = 0ULL;
    uint64_t baseOffset = 0ULL;
    if (!checkedMulU64(acc.count - 1ULL, stride, spanBeforeLast) ||
        !checkedAddU64(spanBeforeLast, 12ULL, required) ||
        !checkedAddU64(acc.byte_offset, required, accEndInBv) ||
        accEndInBv > bv.byte_length ||
        !checkedAddU64(bv.byte_offset, acc.byte_offset, baseOffset) ||
        baseOffset > buf.data.count ||
        required > (buf.data.count - baseOffset)) {
        return false;
    }

    out.resize(static_cast<size_t>(acc.count));
    for (uint64_t i = 0; i < acc.count; ++i) {
        const uint8_t* ptr = buf.data.data + baseOffset + i * stride;
        std::array<float, 3> v{};
        std::memcpy(v.data(), ptr, 12U);
        if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2])) {
            out.clear();
            return false;
        }
        out[static_cast<size_t>(i)] = v;
    }
    return true;
}

} // namespace

bool parseKtx2Header(std::span<const std::byte> data, Ktx2HeaderInfo& out) noexcept {
    // KTX2 header is 80 bytes minimum before the level index table
    if (data.size() < 80U) {
        return false;
    }
    security::CheckedBufferReader reader(data);
    std::array<std::byte, 12> id{};
    if (!reader.readBytes(id)) return false;
    for (size_t i = 0; i < 12U; ++i) {
        if (std::to_integer<uint8_t>(id[i]) != kKtx2Identifier[i]) {
            return false;
        }
    }

    uint32_t vkFormat = 0U, typeSize = 0U, width = 0U, height = 0U, depth = 0U;
    uint32_t layers = 0U, faces = 0U, levels = 0U, supercomp = 0U;
    if (!reader.readPod(vkFormat) || !reader.readPod(typeSize) ||
        !reader.readPod(width) || !reader.readPod(height) || !reader.readPod(depth) ||
        !reader.readPod(layers) || !reader.readPod(faces) ||
        !reader.readPod(levels) || !reader.readPod(supercomp)) {
        return false;
    }

    // Reject degenerate or DoS-sized textures (> 8192x8192 or > 14 mip levels)
    if (width == 0U || height == 0U || width > 8192U || height > 8192U) {
        return false;
    }
    if (faces != 1U && faces != 6U) {
        return false;
    }
    const uint32_t effectiveLevels = (levels == 0U) ? 1U : levels;
    if (effectiveLevels > 14U || supercomp > 2U) {
        return false;
    }

    // Ensure level index table (24 bytes per mip level) fits inside buffer
    size_t levelIndexBytes = 0U;
    if (!security::CheckedBufferReader::checkedArrayBytes(effectiveLevels, 24U, data.size() - 80U, levelIndexBytes)) {
        return false;
    }

    out.vkFormat = vkFormat;
    out.pixelWidth = width;
    out.pixelHeight = height;
    out.levelCount = effectiveLevels;
    out.layerCount = (layers == 0U) ? 1U : layers;
    out.faceCount = faces;
    out.supercompressionScheme = supercomp;
    out.isAstcLdr = isSupportedAstcFormat(vkFormat);
    return true;
}

bool parseKtx2ImageStrict(std::span<const std::byte> data,
                          ParsedKtx2Image& out,
                          size_t maxTotalPayloadBytes) {
    out = ParsedKtx2Image{};
    if (!parseKtx2Header(data, out.header)) {
        return false;
    }
    // Fail-closed: only uncompressed 2D single-layer, single-face images are accepted for direct GPU staging
    if (out.header.supercompressionScheme != 0U || out.header.faceCount != 1U || out.header.layerCount != 1U) {
        return false;
    }

    uint32_t blockW = 0U;
    uint32_t blockH = 0U;
    size_t blockBytes = 0U;
    constexpr uint32_t kVkFormatR8G8B8A8Unorm = 37U;
    constexpr uint32_t kVkFormatEtc2R8G8B8Unorm = 147U;
    switch (out.header.vkFormat) {
        case kVkFormatAstc4x4Unorm:
        case kVkFormatAstc4x4Srgb:
            blockW = 4U; blockH = 4U; blockBytes = 16U;
            break;
        case kVkFormatAstc6x6Unorm:
        case kVkFormatAstc6x6Srgb:
            blockW = 6U; blockH = 6U; blockBytes = 16U;
            break;
        case kVkFormatAstc8x8Unorm:
        case kVkFormatAstc8x8Srgb:
            blockW = 8U; blockH = 8U; blockBytes = 16U;
            break;
        case kVkFormatEtc2R8G8B8Unorm:
            blockW = 4U; blockH = 4U; blockBytes = 8U;
            break;
        case kVkFormatR8G8B8A8Unorm:
            blockW = 1U; blockH = 1U; blockBytes = 4U;
            break;
        default:
            return false;
    }

    // Reject impossible mip counts exceeding full pyramid depth
    const uint32_t maxDim = std::max(out.header.pixelWidth, out.header.pixelHeight);
    uint32_t maxAllowedMips = 1U;
    for (uint32_t d = maxDim; d > 1U; d >>= 1U) {
        ++maxAllowedMips;
    }
    if (out.header.levelCount == 0U || out.header.levelCount > maxAllowedMips) {
        return false;
    }

    const size_t levelTableEnd = 80U + static_cast<size_t>(out.header.levelCount) * 24U;
    if (levelTableEnd > data.size()) {
        return false;
    }

    security::CheckedBufferReader reader(data);
    if (!reader.skip(80U)) {
        return false;
    }

    out.mips.reserve(out.header.levelCount);
    size_t totalBytes = 0U;
    for (uint32_t m = 0U; m < out.header.levelCount; ++m) {
        uint64_t byteOffset = 0ULL;
        uint64_t byteLength = 0ULL;
        uint64_t uncompressedLength = 0ULL;
        if (!reader.readPod(byteOffset) || !reader.readPod(byteLength) || !reader.readPod(uncompressedLength)) {
            out = ParsedKtx2Image{};
            return false;
        }

        const uint32_t mipW = std::max(out.header.pixelWidth >> m, 1U);
        const uint32_t mipH = std::max(out.header.pixelHeight >> m, 1U);
        const uint64_t blocksX = (static_cast<uint64_t>(mipW) + blockW - 1ULL) / blockW;
        const uint64_t blocksY = (static_cast<uint64_t>(mipH) + blockH - 1ULL) / blockH;
        const uint64_t blockCount = blocksX * blocksY;
        size_t expectedBytes = 0U;
        if (blockCount == 0ULL || blockCount > maxTotalPayloadBytes ||
            !security::CheckedBufferReader::checkedArrayBytes(
                static_cast<size_t>(blockCount), blockBytes, maxTotalPayloadBytes, expectedBytes)) {
            out = ParsedKtx2Image{};
            return false;
        }

        if (byteLength != static_cast<uint64_t>(expectedBytes) ||
            uncompressedLength != static_cast<uint64_t>(expectedBytes)) {
            out = ParsedKtx2Image{};
            return false;
        }
        if (byteOffset < static_cast<uint64_t>(levelTableEnd) ||
            byteOffset > static_cast<uint64_t>(data.size()) ||
            byteLength > (static_cast<uint64_t>(data.size()) - byteOffset)) {
            out = ParsedKtx2Image{};
            return false;
        }

        const size_t offSz = static_cast<size_t>(byteOffset);
        const size_t lenSz = static_cast<size_t>(byteLength);
        // Reject overlapping mip slices inside payload buffer
        for (const auto& prev : out.mips) {
            const size_t prevEnd = prev.byteOffset + prev.byteLength;
            const size_t currEnd = offSz + lenSz;
            if (!(currEnd <= prev.byteOffset || offSz >= prevEnd)) {
                out = ParsedKtx2Image{};
                return false;
            }
        }
        if (lenSz > (maxTotalPayloadBytes - totalBytes)) {
            out = ParsedKtx2Image{};
            return false;
        }
        totalBytes += lenSz;
        out.mips.push_back({m, mipW, mipH, offSz, lenSz});
    }

    out.totalPayloadBytes = totalBytes;
    return !out.mips.empty();
}

bool loadGltfFromMemoryStrict(std::span<const std::byte> glbOrGltfBytes,
                              LoadedGltfMesh& out,
                              size_t maxVertices,
                              size_t maxIndices) {
    out = LoadedGltfMesh{};
    constexpr size_t kMaxGltfPayloadBytes = size_t{64U} * size_t{1024U} * size_t{1024U};
    if (glbOrGltfBytes.empty() || glbOrGltfBytes.size() > kMaxGltfPayloadBytes) {
        out.diagnostic = "Rejected: empty or oversized glTF payload";
        return false;
    }

    tg3_parse_options opts{};
    tg3_parse_options_init(&opts);
    opts.strictness = TG3_STRICT;
    opts.validate_indices = 1;
    opts.validate_ranges = 1;
    opts.skip_extras_values = 1;
    opts.memory.memory_budget = 64ULL * 1024ULL * 1024ULL;
    opts.memory.max_single_alloc = 32ULL * 1024ULL * 1024ULL;

    tg3_error_stack errors{};
    tg3_error_stack_init(&errors);
    tg3_model model{};

    auto failClosed = [&](const char* reason) -> bool {
        tg3_model_free(&model);
        tg3_error_stack_free(&errors);
        out = LoadedGltfMesh{};
        out.diagnostic = reason;
        return false;
    };

    const auto* rawPtr = reinterpret_cast<const uint8_t*>(glbOrGltfBytes.data());
    const bool isGlb = (glbOrGltfBytes.size() >= 4U &&
                        rawPtr[0] == 'g' && rawPtr[1] == 'l' &&
                        rawPtr[2] == 'T' && rawPtr[3] == 'F');

    tg3_error_code rc = isGlb
        ? tg3_parse_glb(&model, &errors, rawPtr, glbOrGltfBytes.size(), nullptr, 0U, &opts)
        : tg3_parse(&model, &errors, rawPtr, glbOrGltfBytes.size(), nullptr, 0U, &opts);

    if (rc != TG3_OK) {
        const std::string errMsg = (errors.count > 0U && errors.entries[0].message != nullptr)
                                       ? std::string(errors.entries[0].message)
                                       : "tinygltf v3 strict parse failed";
        tg3_model_free(&model);
        tg3_error_stack_free(&errors);
        out = LoadedGltfMesh{};
        out.diagnostic = errMsg;
        return false;
    }

    out.nodeCount = model.nodes_count;
    out.skinCount = model.skins_count;

    for (uint32_t m = 0U; m < model.meshes_count; ++m) {
        const tg3_mesh& mesh = model.meshes[m];
        for (uint32_t p = 0U; p < mesh.primitives_count; ++p) {
            const tg3_primitive& prim = mesh.primitives[p];
            if (prim.mode != TG3_MODE_TRIANGLES) {
                return failClosed("Unsupported non-triangle primitive mode");
            }
            int32_t posAcc = -1;
            int32_t normAcc = -1;
            for (uint32_t a = 0U; a < prim.attributes_count; ++a) {
                const tg3_str& key = prim.attributes[a].key;
                if (key.len == 8U && std::memcmp(key.data, "POSITION", 8U) == 0) {
                    posAcc = prim.attributes[a].value;
                } else if (key.len == 6U && std::memcmp(key.data, "NORMAL", 6U) == 0) {
                    normAcc = prim.attributes[a].value;
                }
            }
            if (posAcc < 0) {
                return failClosed("Primitive missing POSITION attribute");
            }

            std::vector<std::array<float, 3>> positions;
            if (!readFloat3FromAccessor(model, posAcc, positions, maxVertices)) {
                return failClosed("Invalid or non-finite POSITION accessor");
            }
            if (positions.size() > maxVertices || out.vertices.size() > (maxVertices - positions.size())) {
                return failClosed("Vertex cap exceeded");
            }

            std::vector<std::array<float, 3>> normals;
            if (normAcc >= 0) {
                if (!readFloat3FromAccessor(model, normAcc, normals, maxVertices) ||
                    normals.size() != positions.size()) {
                    return failClosed("Invalid, non-finite, or mismatched NORMAL accessor");
                }
            }

            const uint32_t baseVertex = static_cast<uint32_t>(out.vertices.size());
            out.vertices.reserve(out.vertices.size() + positions.size());
            for (size_t i = 0; i < positions.size(); ++i) {
                world::CityVertex v{};
                v.pos[0] = positions[i][0];
                v.pos[1] = positions[i][1];
                v.pos[2] = positions[i][2];
                if (i < normals.size()) {
                    v.normal[0] = normals[i][0];
                    v.normal[1] = normals[i][1];
                    v.normal[2] = normals[i][2];
                } else {
                    v.normal[1] = 1.0f;
                }
                v.baseColor[0] = 0.72f; v.baseColor[1] = 0.72f;
                v.baseColor[2] = 0.74f; v.baseColor[3] = 1.0f;
                v.materialParams[0] = 0.1f;
                v.materialParams[1] = 0.5f;
                v.materialParams[2] = 0.0f;
                v.materialParams[3] = 0.0f;
                out.vertices.push_back(v);
            }

            // Generate sequential triangle indices if unindexed, or strictly validate UNSIGNED_BYTE/16/32 indices (Q127:A)
            if (prim.indices < 0) {
                if ((positions.size() % 3U) != 0U) {
                    return failClosed("Unindexed triangle vertex count not divisible by 3");
                }
                if (positions.size() > maxIndices || out.indices.size() > (maxIndices - positions.size())) {
                    return failClosed("Index cap exceeded");
                }
                out.indices.reserve(out.indices.size() + positions.size());
                for (uint32_t i = 0U; i < static_cast<uint32_t>(positions.size()); ++i) {
                    out.indices.push_back(baseVertex + i);
                }
            } else {
                if (static_cast<uint32_t>(prim.indices) >= model.accessors_count) {
                    return failClosed("Invalid indices accessor index");
                }
                const tg3_accessor& iAcc = model.accessors[prim.indices];
                if (iAcc.type != TG3_TYPE_SCALAR || iAcc.count == 0ULL || (iAcc.count % 3ULL) != 0ULL) {
                    return failClosed("Indices accessor must be non-empty SCALAR multiple of 3");
                }
                if (iAcc.count > maxIndices || out.indices.size() > (maxIndices - static_cast<size_t>(iAcc.count))) {
                    return failClosed("Index cap exceeded");
                }
                if (iAcc.buffer_view < 0 || static_cast<uint32_t>(iAcc.buffer_view) >= model.buffer_views_count) {
                    return failClosed("Invalid indices bufferView");
                }
                const tg3_buffer_view& ibv = model.buffer_views[iAcc.buffer_view];
                // Khronos glTF 2.0 spec: bufferView referenced by primitive.indices MUST NOT define byteStride
                if (ibv.byte_stride != 0ULL) {
                    return failClosed("Indices bufferView must not define byteStride");
                }
                if (ibv.buffer < 0 || static_cast<uint32_t>(ibv.buffer) >= model.buffers_count) {
                    return failClosed("Invalid indices buffer");
                }
                const tg3_buffer& ibuf = model.buffers[ibv.buffer];
                if (ibuf.data.data == nullptr) {
                    return failClosed("Null indices buffer data");
                }

                uint64_t elemBytes = 0ULL;
                if (iAcc.component_type == TG3_COMPONENT_TYPE_UNSIGNED_BYTE) {
                    elemBytes = 1ULL;
                } else if (iAcc.component_type == TG3_COMPONENT_TYPE_UNSIGNED_SHORT) {
                    elemBytes = 2ULL;
                } else if (iAcc.component_type == TG3_COMPONENT_TYPE_UNSIGNED_INT) {
                    elemBytes = 4ULL;
                } else {
                    return failClosed("Unsupported indices componentType");
                }

                uint64_t ibvEnd = 0ULL;
                uint64_t requiredBytes = 0ULL;
                uint64_t accEndInBv = 0ULL;
                uint64_t off = 0ULL;
                if (!checkedAddU64(ibv.byte_offset, ibv.byte_length, ibvEnd) ||
                    ibvEnd > ibuf.data.count ||
                    !checkedMulU64(iAcc.count, elemBytes, requiredBytes) ||
                    !checkedAddU64(iAcc.byte_offset, requiredBytes, accEndInBv) ||
                    accEndInBv > ibv.byte_length ||
                    !checkedAddU64(ibv.byte_offset, iAcc.byte_offset, off) ||
                    off > ibuf.data.count ||
                    requiredBytes > (ibuf.data.count - off)) {
                    return failClosed("Indices buffer range overflow or out of bounds");
                }

                out.indices.reserve(out.indices.size() + static_cast<size_t>(iAcc.count));
                for (uint64_t k = 0ULL; k < iAcc.count; ++k) {
                    uint32_t idx = 0U;
                    const uint8_t* ptr = ibuf.data.data + off + k * elemBytes;
                    if (elemBytes == 1ULL) {
                        idx = static_cast<uint32_t>(ptr[0]);
                    } else if (elemBytes == 2ULL) {
                        uint16_t idx16 = 0U;
                        std::memcpy(&idx16, ptr, 2U);
                        idx = static_cast<uint32_t>(idx16);
                    } else {
                        std::memcpy(&idx, ptr, 4U);
                    }
                    if (idx >= positions.size()) {
                        return failClosed("Out-of-range vertex index in primitive");
                    }
                    out.indices.push_back(baseVertex + idx);
                }
            }
        }
    }

    tg3_model_free(&model);
    tg3_error_stack_free(&errors);
    if (out.vertices.empty() || out.indices.empty()) {
        out = LoadedGltfMesh{};
        out.diagnostic = "glTF contains no valid triangle geometry";
        return false;
    }
    out.diagnostic = "OK";
    return true;
}

} // namespace ryokuen::assets
