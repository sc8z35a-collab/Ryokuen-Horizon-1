#include "vehicle_physics.hpp"
#include "world_streamer.hpp"

#include <algorithm>
#include <cmath>

namespace ryokuen::world {

void VehiclePhysics::reset(const math::Vec3& position, float yawRad) noexcept {
    constexpr float kBound = WorldStreamer::kPlayableBoundMeters;
    const float px = std::isfinite(position.x) ? std::clamp(position.x, -kBound, kBound) : -19.5f;
    const float pz = std::isfinite(position.z) ? std::clamp(position.z, -kBound, kBound) : 20.0f;
    position_ = {px, 0.0f, pz};
    velocity_ = {0.0f, 0.0f, 0.0f};
    yaw_ = std::isfinite(yawRad) ? yawRad : 0.0f;
    yawRate_ = 0.0f;
    pitch_ = 0.0f;
    roll_ = 0.0f;
    steerAngleRad_ = 0.0f;
    cockpit_ = CockpitTelemetry{};
}

float VehiclePhysics::pacejkaNormalized(float slip, float b, float c, float d, float e) noexcept {
    const float bx = b * slip;
    return d * std::sin(c * std::atan(bx - e * (bx - std::atan(bx))));
}

float VehiclePhysics::computeImpactHapticIntensity01(float impactSpeedMs) noexcept {
    if (!std::isfinite(impactSpeedMs) || impactSpeedMs < 1.5f) {
        return 0.0f;
    }
    return std::clamp((impactSpeedMs - 1.5f) / 16.5f, 0.15f, 1.0f);
}

math::Vec3 VehiclePhysics::resolveSafeSpawnPosition(const math::Vec3& desiredPos,
                                                    const math::Vec3& fallbackAnchor,
                                                    std::span<const AabbCollider> colliders) noexcept {
    constexpr float kBound = WorldStreamer::kPlayableBoundMeters;
    constexpr float kSpawnClearance = 1.65f;

    auto clampCoord = [&](const math::Vec3& v, const math::Vec3& defVal) noexcept -> math::Vec3 {
        const float px = std::isfinite(v.x) ? std::clamp(v.x, -kBound, kBound) : defVal.x;
        const float pz = std::isfinite(v.z) ? std::clamp(v.z, -kBound, kBound) : defVal.z;
        return {px, 0.0f, pz};
    };

    auto isClear = [&](const math::Vec3& pt) noexcept -> bool {
        if (std::fabs(pt.x) > kBound || std::fabs(pt.z) > kBound) {
            return false;
        }
        for (const auto& box : colliders) {
            if (box.isVehicleTrigger || box.maxBounds.y < 0.25f || box.minBounds.y > 2.2f) {
                continue;
            }
            const float minX = box.minBounds.x - kSpawnClearance;
            const float maxX = box.maxBounds.x + kSpawnClearance;
            const float minZ = box.minBounds.z - kSpawnClearance;
            const float maxZ = box.maxBounds.z + kSpawnClearance;
            if (pt.x > minX && pt.x < maxX && pt.z > minZ && pt.z < maxZ) {
                return false;
            }
        }
        return true;
    };

    const math::Vec3 anchor = clampCoord(fallbackAnchor, {0.0f, 0.0f, 20.0f});
    const math::Vec3 desired = clampCoord(desiredPos, anchor);
    if (isClear(desired)) {
        return desired;
    }

    // Deterministic ring search around desired position, then fallback anchor, then active district avenue lane
    static constexpr std::array<float, 3> kRadii{3.5f, 7.0f, 11.5f};
    static constexpr std::array<math::Vec2, 8> kDirs{{
        { 1.0f,  0.0f}, {-1.0f,  0.0f}, { 0.0f,  1.0f}, { 0.0f, -1.0f},
        { 0.7071f,  0.7071f}, {-0.7071f,  0.7071f}, { 0.7071f, -0.7071f}, {-0.7071f, -0.7071f}
    }};

    for (const math::Vec3& base : std::array<math::Vec3, 2>{desired, anchor}) {
        for (float r : kRadii) {
            for (const auto& d : kDirs) {
                const math::Vec3 cand{
                    std::clamp(base.x + d.x * r, -kBound, kBound),
                    0.0f,
                    std::clamp(base.z + d.y * r, -kBound, kBound)
                };
                if (isClear(cand)) {
                    return cand;
                }
            }
        }
    }

    // Guaranteed district boulevard avenue fallback (x = cellCenterX +/- 3.6m)
    const CellCoord cell = WorldStreamer::worldToCell(anchor);
    const float cellCenterX = static_cast<float>(cell.x) * WorldStreamer::kCellSizeMeters;
    const math::Vec3 laneNorth{std::clamp(cellCenterX - 3.6f, -kBound, kBound), 0.0f, anchor.z};
    if (isClear(laneNorth)) {
        return laneNorth;
    }
    const math::Vec3 laneSouth{std::clamp(cellCenterX + 3.6f, -kBound, kBound), 0.0f, anchor.z};
    if (isClear(laneSouth)) {
        return laneSouth;
    }
    return {std::clamp(cellCenterX, -kBound, kBound), 0.0f, anchor.z};
}

void VehiclePhysics::step(float dtSeconds,
                          const VehicleInput& input,
                          float rainWetness,
                          std::span<const AabbCollider> colliders,
                          std::span<const DynamicVehicleObstacle> trafficObstacles) noexcept {
    cockpit_.lastImpactSpeedMs = 0.0f;
    cockpit_.hitTrafficVehicle = false;

    const float dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, 0.05f) : 0.0f;
    if (dt <= 1e-6f) return;

    constexpr float kMassKg = 1480.0f;
    constexpr float kInertiaYaw = 2650.0f;
    constexpr float kWheelbaseHalf = 1.38f;
    constexpr float kGravity = 9.81f;
    constexpr float kMaxSteerRad = 0.52f;
    constexpr float kMaxEngineForceN = 9600.0f;
    constexpr float kMaxBrakeForceN = 14500.0f;

    // Rain wetness physically reduces peak tire-asphalt friction coefficient (dry ~1.06 -> heavy rain ~0.58)
    const float wetness = std::isfinite(rainWetness) ? std::clamp(rainWetness, 0.0f, 1.0f) : 0.0f;
    const float muPeak = 1.06f - 0.48f * wetness;
    cockpit_.surfaceGripMu = muPeak;

    const float sinY = std::sin(yaw_);
    const float cosY = std::cos(yaw_);
    const math::Vec3 forward{sinY, 0.0f, -cosY};
    const math::Vec3 right{cosY, 0.0f, sinY};

    const float vLong = math::dot(velocity_, forward);
    const float vLat = math::dot(velocity_, right);
    const float speedMs = std::sqrt(vLong * vLong + vLat * vLat);

    // Speed-sensitive steering ramp for crisp thumbstick/gamepad control (finite input firewall, Q138:A)
    const float speedSteerAtten = 1.0f / (1.0f + speedMs * 0.032f);
    const float safeSteer = std::isfinite(input.steer) ? std::clamp(input.steer, -1.0f, 1.0f) : 0.0f;
    const float targetSteer = safeSteer * kMaxSteerRad * speedSteerAtten;
    steerAngleRad_ += (targetSteer - steerAngleRad_) * std::min(dt * 11.0f, 1.0f);

    // 4-wheel vertical raycast suspension loads (with longitudinal & lateral weight transfer)
    const float staticWheelLoad = (kMassKg * kGravity) * 0.25f;
    const float longTransfer = std::clamp(pitch_ * 3800.0f, -1800.0f, 1800.0f);
    const float latTransfer = std::clamp(roll_ * 3200.0f, -1500.0f, 1500.0f);
    const std::array<float, 4> wheelLoads{
        std::max(staticWheelLoad - longTransfer - latTransfer, 400.0f), // FL
        std::max(staticWheelLoad - longTransfer + latTransfer, 400.0f), // FR
        std::max(staticWheelLoad + longTransfer - latTransfer, 400.0f), // RL
        std::max(staticWheelLoad + longTransfer + latTransfer, 400.0f)  // RR
    };

    // Slip angles at front and rear axles
    const float safeLong = std::max(std::fabs(vLong), 1.2f);
    const float alphaFront = std::atan2(vLat + yawRate_ * kWheelbaseHalf, safeLong) - steerAngleRad_;
    const float alphaRear = std::atan2(vLat - yawRate_ * kWheelbaseHalf, safeLong);

    const float rearGripScale = input.handbrake ? 0.32f : 1.0f;
    // Pacejka Magic Formula lateral forces per axle
    const float fyFrontNorm = -pacejkaNormalized(alphaFront, 8.5f, 1.35f, muPeak, 0.45f);
    const float fyRearNorm  = -pacejkaNormalized(alphaRear,  8.2f, 1.35f, muPeak * rearGripScale, 0.50f);

    const float fyFront = fyFrontNorm * (wheelLoads[0] + wheelLoads[1]);
    const float fyRear  = fyRearNorm  * (wheelLoads[2] + wheelLoads[3]);

    // Longitudinal drive, braking, aero drag, and rolling resistance
    const float throttle = std::isfinite(input.throttle) ? std::clamp(input.throttle, 0.0f, 1.0f) : 0.0f;
    const float brake = std::isfinite(input.brake) ? std::clamp(input.brake, 0.0f, 1.0f) : 0.0f;
    const float tractionCap = (wheelLoads[2] + wheelLoads[3]) * muPeak * 1.15f;
    const float driveForce = std::min(throttle * kMaxEngineForceN, tractionCap);
    float brakeForce = 0.0f;
    if (brake > 0.01f) {
        if (vLong > 0.5f) {
            brakeForce = -std::min(brake * kMaxBrakeForceN, kMassKg * kGravity * muPeak);
        } else {
            brakeForce = -brake * 4200.0f; // Reverse gear
        }
    }
    const float dragForce = -0.42f * vLong * std::fabs(vLong) - 220.0f * vLong;
    const float totalLongForce = driveForce + brakeForce + dragForce;
    const float totalLatForce = (speedMs > 0.35f) ? (fyFront * std::cos(steerAngleRad_) + fyRear) : (-vLat * 4500.0f);

    const float accelLong = totalLongForce / kMassKg;
    const float accelLat = totalLatForce / kMassKg;
    const float newVLong = vLong + accelLong * dt;
    const float newVLat = vLat + accelLat * dt;

    velocity_ = forward * newVLong + right * newVLat;

    // Yaw torque & angular damping
    const float yawTorque = (fyFront * kWheelbaseHalf * std::cos(steerAngleRad_)) - (fyRear * kWheelbaseHalf);
    yawRate_ += (yawTorque / kInertiaYaw) * dt;
    yawRate_ *= std::exp(-dt * (speedMs < 1.0f ? 8.0f : 1.4f));
    yaw_ += yawRate_ * dt;

    // Suspension body pitch/roll spring-damper response
    const float targetPitch = std::clamp(accelLong * 0.014f, -0.09f, 0.09f);
    const float targetRoll = std::clamp(-accelLat * 0.016f, -0.11f, 0.11f);
    pitch_ += (targetPitch - pitch_) * std::min(dt * 8.0f, 1.0f);
    roll_ += (targetRoll - roll_) * std::min(dt * 8.0f, 1.0f);

    // Integrate & resolve world AABB + NPC traffic vehicle collisions with impulse velocity telemetry (Q77:A, Q109:A)
    math::Vec3 candidate = position_ + velocity_ * dt;
    constexpr float kBound = WorldStreamer::kPlayableBoundMeters;
    candidate.x = std::clamp(candidate.x, -kBound, kBound);
    candidate.z = std::clamp(candidate.z, -kBound, kBound);
    constexpr float kCarRadius = 1.25f;
    float maxImpactSpeed = 0.0f;
    for (const auto& box : colliders) {
        if (box.isVehicleTrigger || box.maxBounds.y < 0.25f || box.minBounds.y > 2.2f) continue;
        const float minX = box.minBounds.x - kCarRadius;
        const float maxX = box.maxBounds.x + kCarRadius;
        const float minZ = box.minBounds.z - kCarRadius;
        const float maxZ = box.maxBounds.z + kCarRadius;
        if (candidate.x > minX && candidate.x < maxX && candidate.z > minZ && candidate.z < maxZ) {
            const float dl = std::fabs(candidate.x - minX);
            const float dr = std::fabs(maxX - candidate.x);
            const float db = std::fabs(candidate.z - minZ);
            const float df = std::fabs(maxZ - candidate.z);
            const float m = std::min({dl, dr, db, df});
            if (m == dl) {
                maxImpactSpeed = std::max(maxImpactSpeed, std::max(velocity_.x, 0.0f));
                candidate.x = minX;
                velocity_.x = std::min(velocity_.x, 0.0f) * -0.25f;
            } else if (m == dr) {
                maxImpactSpeed = std::max(maxImpactSpeed, std::max(-velocity_.x, 0.0f));
                candidate.x = maxX;
                velocity_.x = std::max(velocity_.x, 0.0f) * -0.25f;
            } else if (m == db) {
                maxImpactSpeed = std::max(maxImpactSpeed, std::max(velocity_.z, 0.0f));
                candidate.z = minZ;
                velocity_.z = std::min(velocity_.z, 0.0f) * -0.25f;
            } else {
                maxImpactSpeed = std::max(maxImpactSpeed, std::max(-velocity_.z, 0.0f));
                candidate.z = maxZ;
                velocity_.z = std::max(velocity_.z, 0.0f) * -0.25f;
            }
        }
    }

    // Player-vs-NPC traffic vehicle collision separation & relative impulse telemetry (Q109:A)
    for (const auto& obs : trafficObstacles) {
        if (!std::isfinite(obs.position.x) || !std::isfinite(obs.position.z)) {
            continue;
        }
        const float obsRadius = std::isfinite(obs.radiusMeters) ? std::clamp(obs.radiusMeters, 0.8f, 3.0f) : 1.55f;
        const float minSep = kCarRadius + obsRadius;
        const float dx = candidate.x - obs.position.x;
        const float dz = candidate.z - obs.position.z;
        const float distSq = dx * dx + dz * dz;
        if (distSq < minSep * minSep) {
            const float dist = std::sqrt(distSq);
            const float nx = (dist > 1e-4f) ? (dx / dist) : right.x;
            const float nz = (dist > 1e-4f) ? (dz / dist) : right.z;
            const float pushOut = std::min(minSep - dist + 0.05f, minSep);
            candidate.x = std::clamp(candidate.x + nx * pushOut, -kBound, kBound);
            candidate.z = std::clamp(candidate.z + nz * pushOut, -kBound, kBound);

            const float obsVx = std::isfinite(obs.velocity.x) ? std::clamp(obs.velocity.x, -60.0f, 60.0f) : 0.0f;
            const float obsVz = std::isfinite(obs.velocity.z) ? std::clamp(obs.velocity.z, -60.0f, 60.0f) : 0.0f;
            const float relVx = velocity_.x - obsVx;
            const float relVz = velocity_.z - obsVz;
            const float relNormal = relVx * nx + relVz * nz;
            if (relNormal < 0.0f) {
                const float closingSpeed = -relNormal;
                maxImpactSpeed = std::max(maxImpactSpeed, closingSpeed);
                // Damped inelastic rebound (restitution 0.25) preserving tangential slide
                const float impulse = closingSpeed * 1.25f;
                velocity_.x += nx * impulse;
                velocity_.z += nz * impulse;
                velocity_.x *= 0.88f;
                velocity_.z *= 0.88f;
            }
            cockpit_.hitTrafficVehicle = true;
        }
    }

    cockpit_.lastImpactSpeedMs = std::clamp(maxImpactSpeed, 0.0f, 60.0f);
    position_ = candidate;

    // Update wheel & 6-speed automatic cockpit telemetry
    for (size_t i = 0; i < 4U; ++i) {
        wheels_[i].compression = std::clamp(wheelLoads[i] / (staticWheelLoad * 1.8f), 0.1f, 1.0f);
        wheels_[i].slipAngleRad = (i < 2U) ? alphaFront : alphaRear;
        wheels_[i].slipRatio = (i >= 2U) ? std::clamp((throttle * kMaxEngineForceN) / std::max(tractionCap, 1.0f) - 0.85f, 0.0f, 1.0f) : 0.0f;
        wheels_[i].grounded = true;
    }

    const float finalVLong = math::dot(velocity_, forward);
    const float kmh = std::fabs(finalVLong) * 3.6f;
    cockpit_.speedKmh = kmh;
    static constexpr std::array<float, 6> kGearMaxKmh{46.0f, 82.0f, 124.0f, 168.0f, 218.0f, 275.0f};
    uint32_t gear = 1U;
    for (uint32_t g = 0U; g < 6U; ++g) {
        gear = g + 1U;
        if (kmh <= kGearMaxKmh[g]) break;
    }
    cockpit_.gear = gear;
    const float prevMax = (gear > 1U) ? kGearMaxKmh[gear - 2U] * 0.68f : 0.0f;
    const float gearSpan = std::max(kGearMaxKmh[gear - 1U] - prevMax, 15.0f);
    const float gearFrac = std::clamp((kmh - prevMax) / gearSpan, 0.0f, 1.0f);
    cockpit_.engineRpm = 900.0f + gearFrac * 6300.0f + throttle * 350.0f;
    cockpit_.lateralG = accelLat / kGravity;
    cockpit_.absOrDriftActive = (std::fabs(alphaRear) > 0.18f || input.handbrake);
    cockpit_.brakingActive = (brake > 0.05f || input.handbrake);
}

math::Vec3 VehiclePhysics::cockpitEyePosition() const noexcept {
    // Driver left-hand/right-hand Japan RHD cockpit position inside sports GT cabin
    const float sinY = std::sin(yaw_);
    const float cosY = std::cos(yaw_);
    const math::Vec3 right{cosY, 0.0f, sinY};
    const math::Vec3 forward{sinY, 0.0f, -cosY};
    return position_ + right * 0.34f - forward * 0.12f + math::Vec3{0.0f, 1.18f + pitch_ * 0.35f, 0.0f};
}

} // namespace ryokuen::world
