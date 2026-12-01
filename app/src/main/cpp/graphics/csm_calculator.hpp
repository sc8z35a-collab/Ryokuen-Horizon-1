#pragma once

#include "../core/math.hpp"

#include <array>
#include <cstdint>

namespace ryokuen::graphics {

constexpr uint32_t kCsmCascadeCount = 4U;

struct CsmCascadeResult {
    std::array<math::Mat4, kCsmCascadeCount> lightViewProj{};
    std::array<float, kCsmCascadeCount> splitDistances{};
    float texelWorldSizeCascade0{0.0f};
};

// Computes 4-cascade Practical Split Scheme matrices with texel-grid snapping to prevent
// shadow edge shimmering during first-person camera rotation and movement.
CsmCascadeResult computeStabilizedCsmCascades(const math::Vec3& cameraPos,
                                              const math::Vec3& cameraForward,
                                              const math::Vec3& sunDir,
                                              float nearPlane,
                                              float maxShadowDistance,
                                              uint32_t shadowMapResolution,
                                              float practicalSplitLambda = 0.72f) noexcept;

} // namespace ryokuen::graphics
