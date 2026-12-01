#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace ryokuen::math {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;

struct Vec2 {
    float x{0.0f};
    float y{0.0f};
};

struct Vec3 {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};

    constexpr Vec3 operator+(const Vec3& r) const noexcept { return {x + r.x, y + r.y, z + r.z}; }
    constexpr Vec3 operator-(const Vec3& r) const noexcept { return {x - r.x, y - r.y, z - r.z}; }
    constexpr Vec3 operator*(float s) const noexcept { return {x * s, y * s, z * s}; }
    constexpr Vec3 operator-() const noexcept { return {-x, -y, -z}; }
};

struct Vec4 {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    float w{0.0f};
};

// Column-major 4x4 matrix matching GLSL/Vulkan layout
struct Mat4 {
    std::array<float, 16> m{
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };

    float& operator()(int col, int row) noexcept { return m[static_cast<size_t>(col * 4 + row)]; }
    float operator()(int col, int row) const noexcept { return m[static_cast<size_t>(col * 4 + row)]; }
};

inline float dot(const Vec3& a, const Vec3& b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline Vec3 cross(const Vec3& a, const Vec3& b) noexcept {
    return {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x
    };
}

inline float length(const Vec3& v) noexcept {
    return std::sqrt(dot(v, v));
}

inline Vec3 normalize(const Vec3& v) noexcept {
    const float len = length(v);
    if (len < 1e-6f) {
        return {0.0f, 1.0f, 0.0f};
    }
    return v * (1.0f / len);
}

inline Mat4 multiply(const Mat4& a, const Mat4& b) noexcept {
    Mat4 out{};
    out.m.fill(0.0f);
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += a(k, row) * b(col, k);
            }
            out(col, row) = sum;
        }
    }
    return out;
}

inline Vec4 multiply(const Mat4& m, const Vec4& v) noexcept {
    return {
        m(0, 0) * v.x + m(1, 0) * v.y + m(2, 0) * v.z + m(3, 0) * v.w,
        m(0, 1) * v.x + m(1, 1) * v.y + m(2, 1) * v.z + m(3, 1) * v.w,
        m(0, 2) * v.x + m(1, 2) * v.y + m(2, 2) * v.z + m(3, 2) * v.w,
        m(0, 3) * v.x + m(1, 3) * v.y + m(2, 3) * v.z + m(3, 3) * v.w
    };
}

// Right-handed look-at view matrix
inline Mat4 lookAt(const Vec3& eye, const Vec3& target, const Vec3& up) noexcept {
    const Vec3 f = normalize(target - eye);
    const Vec3 s = normalize(cross(f, up));
    const Vec3 u = cross(s, f);

    Mat4 out{};
    out(0, 0) = s.x;  out(1, 0) = s.y;  out(2, 0) = s.z;  out(3, 0) = -dot(s, eye);
    out(0, 1) = u.x;  out(1, 1) = u.y;  out(2, 1) = u.z;  out(3, 1) = -dot(u, eye);
    out(0, 2) = -f.x; out(1, 2) = -f.y; out(2, 2) = -f.z; out(3, 2) = dot(f, eye);
    out(0, 3) = 0.0f; out(1, 3) = 0.0f; out(2, 3) = 0.0f; out(3, 3) = 1.0f;
    return out;
}

// Vulkan Reverse-Z infinite-far or finite-far perspective matrix (Y-down clip space)
// Near maps to Z = 1.0, Far maps to Z = 0.0 for superior open-world depth precision.
inline Mat4 perspectiveReverseZ(float fovYRadians, float aspect, float nearPlane, float farPlane) noexcept {
    const float clampedAspect = std::max(aspect, 0.1f);
    const float f = 1.0f / std::tan(fovYRadians * 0.5f);
    const float invRange = 1.0f / std::max(farPlane - nearPlane, 1e-4f);

    Mat4 out{};
    out.m.fill(0.0f);
    out(0, 0) = f / clampedAspect;
    out(1, 1) = -f; // Vulkan NDC Y points downward
    out(2, 2) = nearPlane * invRange;
    out(2, 3) = -1.0f;
    out(3, 2) = (farPlane * nearPlane) * invRange;
    return out;
}

// Gauss-Jordan 4x4 matrix inverse with safe fallback to identity on singular matrices
inline bool invert(const Mat4& src, Mat4& out) noexcept {
    float aug[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            aug[r][c] = src(c, r);
            aug[r][c + 4] = (r == c) ? 1.0f : 0.0f;
        }
    }

    for (int i = 0; i < 4; ++i) {
        int pivot = i;
        float maxVal = std::fabs(aug[i][i]);
        for (int r = i + 1; r < 4; ++r) {
            if (std::fabs(aug[r][i]) > maxVal) {
                maxVal = std::fabs(aug[r][i]);
                pivot = r;
            }
        }
        if (maxVal < 1e-9f) {
            out = Mat4{};
            return false;
        }
        if (pivot != i) {
            for (int c = 0; c < 8; ++c) {
                std::swap(aug[i][c], aug[pivot][c]);
            }
        }
        const float invDiag = 1.0f / aug[i][i];
        for (int c = 0; c < 8; ++c) {
            aug[i][c] *= invDiag;
        }
        for (int r = 0; r < 4; ++r) {
            if (r == i) continue;
            const float factor = aug[r][i];
            for (int c = 0; c < 8; ++c) {
                aug[r][c] -= factor * aug[i][c];
            }
        }
    }

    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out(c, r) = aug[r][c + 4];
        }
    }
    return true;
}

// Halton sequence (bases 2 and 3) for TAAU / SGSR2 sub-pixel temporal jitter
inline Vec2 haltonJitter(uint32_t frameIndex, uint32_t width, uint32_t height) noexcept {
    auto halton = [](uint32_t idx, uint32_t base) -> float {
        float f = 1.0f;
        float r = 0.0f;
        uint32_t i = idx;
        while (i > 0U) {
            f /= static_cast<float>(base);
            r += f * static_cast<float>(i % base);
            i /= base;
        }
        return r;
    };
    const uint32_t sampleIdx = (frameIndex % 16U) + 1U;
    const float jx = (halton(sampleIdx, 2U) - 0.5f) * 2.0f / static_cast<float>(std::max(width, 1U));
    const float jy = (halton(sampleIdx, 3U) - 0.5f) * 2.0f / static_cast<float>(std::max(height, 1U));
    return {jx, jy};
}

// Sun direction from 24-hour clock (0=midnight, 6=sunrise, 12=noon, 18=sunset)
inline Vec3 sunDirectionFromTime(float timeOfDayHours) noexcept {
    const float wrapped = std::fmod(std::fmod(timeOfDayHours, 24.0f) + 24.0f, 24.0f);
    const float angle = ((wrapped - 6.0f) / 24.0f) * 2.0f * kPi;
    const float elev = std::sin(angle) * 0.88f;
    const float horiz = std::cos(angle);
    return normalize({horiz * 0.85f, elev, -0.45f});
}

// Vulkan Pre-Rotation helpers (matches VkSurfaceTransformFlagBitsKHR bit values without Vulkan header coupling):
// IDENTITY=0x01, ROTATE_90=0x02, ROTATE_180=0x04, ROTATE_270=0x08
inline bool isQuarterTurnTransform(uint32_t preTransformBits) noexcept {
    return (preTransformBits == 0x02U) || (preTransformBits == 0x08U);
}

// Rotates clip-space XY coordinates to match Android display natural orientation, avoiding SurfaceFlinger rotation pass
inline Mat4 preRotationClipMatrix(uint32_t preTransformBits) noexcept {
    Mat4 r{};
    if (preTransformBits == 0x02U) {
        // 90 deg CCW in Vulkan clip space: (x', y') = (-y, x)
        r(0, 0) = 0.0f;  r(1, 0) = -1.0f;
        r(0, 1) = 1.0f;  r(1, 1) =  0.0f;
    } else if (preTransformBits == 0x04U) {
        // 180 deg: (x', y') = (-x, -y)
        r(0, 0) = -1.0f; r(1, 0) =  0.0f;
        r(0, 1) =  0.0f; r(1, 1) = -1.0f;
    } else if (preTransformBits == 0x08U) {
        // 270 deg CCW: (x', y') = (y, -x)
        r(0, 0) =  0.0f; r(1, 0) = 1.0f;
        r(0, 1) = -1.0f; r(1, 1) = 0.0f;
    }
    return r;
}

} // namespace ryokuen::math
