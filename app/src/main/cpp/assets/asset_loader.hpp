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

// Strict KTX2 container header validator (ASTC 4x4/6x6/8x8 & mip bounds verification)
bool parseKtx2Header(std::span<const std::byte> data, Ktx2HeaderInfo& out) noexcept;

// Hardened glTF 2.0 / GLB memory-only loader backed by MIT tinygltf v3 (TG3_STRICT, no filesystem I/O)
bool loadGltfFromMemoryStrict(std::span<const std::byte> glbOrGltfBytes,
                              LoadedGltfMesh& out,
                              size_t maxVertices = 250000U);

} // namespace ryokuen::assets
