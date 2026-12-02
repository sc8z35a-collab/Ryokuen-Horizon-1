#pragma once

#include "../core/math.hpp"
#include "city_generator.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

namespace ryokuen::world {

struct PlayerInputState {
    float moveForward{0.0f}; // -1..+1 (touch left stick / gamepad LY)
    float moveRight{0.0f};   // -1..+1 (touch left stick / gamepad LX)
    float lookDeltaYaw{0.0f};
    float lookDeltaPitch{0.0f};
    float gyroYawRate{0.0f};
    float gyroPitchRate{0.0f};
    bool sprint{false};
    bool crouch{false};
    bool toggleVehicle{false};
    bool cycleWeather{false};
    bool advanceTimeFast{false};
};

// Phase 15 (Q125:A): C++ JNI trust-boundary input sanitizer rejecting NaN/Inf and clamping ranges.
[[nodiscard]] inline float sanitizeFiniteInputFloat(float v, float lo, float hi) noexcept {
    if (!std::isfinite(v)) {
        return 0.0f;
    }
    return std::clamp(v, lo, hi);
}

[[nodiscard]] inline PlayerInputState sanitizePlayerInput(const PlayerInputState& raw) noexcept {
    PlayerInputState clean{};
    clean.moveForward = sanitizeFiniteInputFloat(raw.moveForward, -1.0f, 1.0f);
    clean.moveRight = sanitizeFiniteInputFloat(raw.moveRight, -1.0f, 1.0f);
    clean.lookDeltaYaw = sanitizeFiniteInputFloat(raw.lookDeltaYaw, -1.5f, 1.5f);
    clean.lookDeltaPitch = sanitizeFiniteInputFloat(raw.lookDeltaPitch, -1.5f, 1.5f);
    clean.gyroYawRate = sanitizeFiniteInputFloat(raw.gyroYawRate, -12.0f, 12.0f);
    clean.gyroPitchRate = sanitizeFiniteInputFloat(raw.gyroPitchRate, -12.0f, 12.0f);
    clean.sprint = raw.sprint;
    clean.crouch = raw.crouch;
    clean.toggleVehicle = raw.toggleVehicle;
    clean.cycleWeather = raw.cycleWeather;
    clean.advanceTimeFast = raw.advanceTimeFast;
    return clean;
}

struct WeatherCycleState {
    float timeOfDayHours{20.5f}; // Default: Rainy neon evening showcasing HDR & puddles
    float rainWetness{0.82f};
    float fogDensity{0.0042f};
    float exposureEv{1.2f};
    uint32_t presetIndex{0U};
};

class FirstPersonController {
public:
    FirstPersonController() noexcept = default;

    void update(float dtSeconds, const PlayerInputState& input,
                std::span<const AabbCollider> colliders) noexcept;

    [[nodiscard]] math::Vec3 eyePosition() const noexcept;
    [[nodiscard]] math::Vec3 forwardVector() const noexcept;
    [[nodiscard]] math::Mat4 viewMatrix() const noexcept;

    [[nodiscard]] math::Vec3 footPosition() const noexcept { return position_; }
    [[nodiscard]] float yaw() const noexcept { return yaw_; }
    [[nodiscard]] float pitch() const noexcept { return pitch_; }
    [[nodiscard]] bool inVehicle() const noexcept { return inVehicle_; }
    [[nodiscard]] const WeatherCycleState& weather() const noexcept { return weather_; }
    [[nodiscard]] bool footstepTriggered() const noexcept { return footstepTriggered_; }
    [[nodiscard]] float footstepIntensity() const noexcept { return footstepIntensity_; }
    [[nodiscard]] bool footstepRightFoot() const noexcept { return footstepRightFoot_; }

    void restoreState(const math::Vec3& footPos, float yawRad, float pitchRad,
                      float timeOfDay, float rainWetness, bool inVehicle = false) noexcept;

    // Seamless player <-> vehicle coordinate handoff across the 2.25 km^2 world (Q77:A)
    void syncPositionToVehicle(const math::Vec3& vehiclePos, float vehicleYawRad) noexcept;
    void syncFromVehicleExit(const math::Vec3& vehiclePos, float vehicleYawRad,
                             std::span<const AabbCollider> colliders) noexcept;

private:
    void applyWeatherPreset(uint32_t preset) noexcept;
    void resolveHorizontalCollisions(math::Vec3& candidate, std::span<const AabbCollider> colliders) const noexcept;

    math::Vec3 position_{0.0f, 0.0f, 22.0f};
    float yaw_{0.0f};          // Looking North (-Z)
    float pitch_{-0.04f};
    float eyeHeight_{1.72f};
    float walkBobPhase_{0.0f};
    bool footstepTriggered_{false};
    float footstepIntensity_{0.0f};
    bool footstepRightFoot_{false};
    bool inVehicle_{false};
    bool prevToggleVehicle_{false};
    bool prevCycleWeather_{false};
    WeatherCycleState weather_{};
};

} // namespace ryokuen::world
