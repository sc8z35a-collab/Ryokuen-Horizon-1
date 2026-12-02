#pragma once

#include "../world/city_generator.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ryokuen::assets {

struct Ktx2HeaderInfo {
    uint32_t vkFormat{0U};
    uint32_t pixelWidth{0U};
    uint32_t pixelHeight{0U};
    uint32_t levelCount{0U};
    uint32_t layerCount{0U};
    uint32_t faceCount{0U};
    uint32_t supercompressionScheme{0U};
    bool isAstcLdr{false};
};

struct LoadedGltfMesh {
    std::vector<world::CityVertex> vertices;
    std::vector<uint32_t> indices;
    uint32_t nodeCount{0U};
    uint32_t skinCount{0U};
    std::string diagnostic;
};

struct Ktx2MipSlice {
    uint32_t mipLevel{0U};
    uint32_t width{0U};
    uint32_t height{0U};
    size_t byteOffset{0U};
    size_t byteLength{0U};
};

struct ParsedKtx2Image {
    Ktx2HeaderInfo header{};
    std::vector<Ktx2MipSlice> mips;
    size_t totalPayloadBytes{0U};
};

// Strict KTX2 container header validator (ASTC 4x4/6x6/8x8 & mip bounds verification)
bool parseKtx2Header(std::span<const std::byte> data, Ktx2HeaderInfo& out) noexcept;

// Strict KTX2 multi-mip level-index & payload bounds validator (fail-closed, zero OOB/overflow, Q99:A, Q100:A)
bool parseKtx2ImageStrict(std::span<const std::byte> data,
                          ParsedKtx2Image& out,
                          size_t maxTotalPayloadBytes = 8U * 1024U * 1024U);

// Hardened glTF 2.0 / GLB memory-only loader backed by MIT tinygltf v3 (TG3_STRICT, no filesystem I/O,
// overflow-safe bounds, finite vertex/normal checks, UNSIGNED_BYTE/16/32 indices, fail-closed OOB rejection)
bool loadGltfFromMemoryStrict(std::span<const std::byte> glbOrGltfBytes,
                              LoadedGltfMesh& out,
                              size_t maxVertices = 250000U,
                              size_t maxIndices = 750000U);

} // namespace ryokuen::assets
