#include "csm_calculator.hpp"

#include <algorithm>
#include <cmath>

namespace ryokuen::graphics {

namespace {

math::Mat4 orthoVulkan(float left, float right, float bottom, float top, float nearZ, float farZ) noexcept {
    math::Mat4 out{};
    out.m.fill(0.0f);
    const float rl = std::max(right - left, 1e-4f);
    const float tb = std::max(top - bottom, 1e-4f);
    const float fn = std::max(farZ - nearZ, 1e-4f);

    out(0, 0) = 2.0f / rl;
    out(1, 1) = -2.0f / tb; // Vulkan clip Y down
    out(2, 2) = -1.0f / fn;
    out(3, 0) = -(right + left) / rl;
    out(3, 1) = (top + bottom) / tb;
    out(3, 2) = -nearZ / fn;
    out(3, 3) = 1.0f;
    return out;
}

} // namespace

CsmCascadeResult computeStabilizedCsmCascades(const math::Vec3& cameraPos,
                                              const math::Vec3& cameraForward,
                                              const math::Vec3& sunDir,
                                              float nearPlane,
                                              float maxShadowDistance,
                                              uint32_t shadowMapResolution,
                                              float practicalSplitLambda) noexcept {
    CsmCascadeResult result{};
    const float n = std::max(nearPlane, 0.1f);
    const float f = std::max(maxShadowDistance, n + 10.0f);
    const float lambda = std::clamp(practicalSplitLambda, 0.0f, 1.0f);
    const float resF = static_cast<float>(std::max(shadowMapResolution, 64U));

    // Direction toward the directional light (fallback to elevated moon when sun is below horizon)
    math::Vec3 lightDir = (sunDir.y > -0.05f)
                              ? math::normalize(sunDir)
                              : math::normalize({-sunDir.x, std::max(-sunDir.y, 0.25f), -sunDir.z});
    const math::Vec3 lightUp = (std::fabs(lightDir.y) > 0.96f)
                                   ? math::Vec3{0.0f, 0.0f, 1.0f}
                                   : math::Vec3{0.0f, 1.0f, 0.0f};

    float prevSplit = n;
    for (uint32_t i = 0U; i < kCsmCascadeCount; ++i) {
        const float p = static_cast<float>(i + 1U) / static_cast<float>(kCsmCascadeCount);
        const float logSplit = n * std::pow(f / n, p);
        const float linSplit = n + (f - n) * p;
        const float splitDist = lambda * logSplit + (1.0f - lambda) * linSplit;
        result.splitDistances[i] = splitDist;

        // Bounding sphere centered along camera forward segment [prevSplit, splitDist]
        const float midDist = 0.5f * (prevSplit + splitDist);
        const float radius = std::ceil(0.62f * (splitDist - prevSplit) + 6.0f);
        const math::Vec3 sphereCenter = cameraPos + math::normalize(cameraForward) * midDist;

        // Build provisional light view centered on origin to snap sphereCenter to shadow texel grid
        const math::Mat4 baseLightView = math::lookAt({0.0f, 0.0f, 0.0f}, -lightDir, lightUp);
        const float worldUnitsPerTexel = (2.0f * radius) / resF;
        if (i == 0U) {
            result.texelWorldSizeCascade0 = worldUnitsPerTexel;
        }

        // Transform center into light view space and snap X/Y to texel increments
        const math::Vec4 centerLS = math::multiply(baseLightView, math::Vec4{sphereCenter.x, sphereCenter.y, sphereCenter.z, 1.0f});
        const float snappedX = std::floor(centerLS.x / worldUnitsPerTexel) * worldUnitsPerTexel;
        const float snappedY = std::floor(centerLS.y / worldUnitsPerTexel) * worldUnitsPerTexel;

        const float zExtent = radius * 2.5f + 160.0f;
        // Right-handed light view looks down -Z: orthoVulkan maps z_ndc = (-z_view - nearZ) / (farZ - nearZ).
        // Centering [nearZ, farZ] on -centerLS.z keeps sphereCenter at z_ndc = 0.5 anywhere across the 2.25 km^2 world (Q77:A).
        const math::Mat4 ortho = orthoVulkan(
            snappedX - radius, snappedX + radius,
            snappedY - radius, snappedY + radius,
            -centerLS.z - zExtent, -centerLS.z + zExtent);

        result.lightViewProj[i] = math::multiply(ortho, baseLightView);
        prevSplit = splitDist;
    }

    return result;
}

} // namespace ryokuen::graphics
