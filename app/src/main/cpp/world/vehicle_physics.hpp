#pragma once

#include "../core/math.hpp"
#include "city_generator.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace ryokuen::world {

struct VehicleInput {
    float throttle{0.0f}; // 0..1
    float brake{0.0f};    // 0..1
    float steer{0.0f};    // -1 (left) .. +1 (right)
    bool handbrake{false};
};

struct WheelTelemetry {
    float compression{0.0f}; // 0..1 suspension compression
    float slipRatio{0.0f};
    float slipAngleRad{0.0f};
    bool grounded{true};
};

struct DynamicVehicleObstacle {
    math::Vec3 position{};
    math::Vec3 velocity{};
    float radiusMeters{1.55f};
};

struct CockpitTelemetry {
    float speedKmh{0.0f};
    float engineRpm{850.0f};
    uint32_t gear{1U};
    float lateralG{0.0f};
    float surfaceGripMu{1.05f};
    bool absOrDriftActive{false};
    float lastImpactSpeedMs{0.0f};
    bool hitTrafficVehicle{false};
    bool brakingActive{false}; // True when brake pedal or handbrake is active (Q117:A)
};

// Raycast 4-wheel suspension + simplified Pacejka Magic Formula tire model
// Dynamically couples peak grip mu with environmental rainWetness for coherent wet/dry handling.
class VehiclePhysics {
public:
    VehiclePhysics() noexcept = default;

    void reset(const math::Vec3& position, float yawRad) noexcept;

    void step(float dtSeconds,
              const VehicleInput& input,
              float rainWetness,
              std::span<const AabbCollider> colliders,
              std::span<const DynamicVehicleObstacle> trafficObstacles = {}) noexcept;

    [[nodiscard]] static float computeImpactHapticIntensity01(float impactSpeedMs) noexcept;

    [[nodiscard]] static math::Vec3 resolveSafeSpawnPosition(const math::Vec3& desiredPos,
                                                               const math::Vec3& fallbackAnchor,
                                                               std::span<const AabbCollider> colliders) noexcept;

    [[nodiscard]] math::Vec3 position() const noexcept { return position_; }
    [[nodiscard]] math::Vec3 velocity() const noexcept { return velocity_; }
    [[nodiscard]] float yaw() const noexcept { return yaw_; }
    [[nodiscard]] float pitchBodyRoll() const noexcept { return pitch_; }
    [[nodiscard]] float rollBodyLean() const noexcept { return roll_; }
    [[nodiscard]] math::Vec3 cockpitEyePosition() const noexcept;
    [[nodiscard]] CockpitTelemetry cockpit() const noexcept { return cockpit_; }
    [[nodiscard]] const std::array<WheelTelemetry, 4>& wheels() const noexcept { return wheels_; }

private:
    static float pacejkaNormalized(float slip, float b, float c, float d, float e) noexcept;

    math::Vec3 position_{-19.5f, 0.0f, 20.0f};
    math::Vec3 velocity_{0.0f, 0.0f, 0.0f};
    float yaw_{0.0f};
    float yawRate_{0.0f};
    float pitch_{0.0f};
    float roll_{0.0f};
    float steerAngleRad_{0.0f};
    std::array<WheelTelemetry, 4> wheels_{};
    CockpitTelemetry cockpit_{};
};

} // namespace ryokuen::world
