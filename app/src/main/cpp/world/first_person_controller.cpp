#include "first_person_controller.hpp"

#include <algorithm>
#include <cmath>

namespace ryokuen::world {

void FirstPersonController::update(float dtSeconds, const PlayerInputState& input,
                                   std::span<const AabbCollider> colliders) noexcept {
    const float dt = std::clamp(dtSeconds, 0.0f, 0.1f);

    // Edge-triggered weather preset & vehicle mode toggles
    if (input.cycleWeather && !prevCycleWeather_) {
        weather_.presetIndex = (weather_.presetIndex + 1U) % 4U;
        applyWeatherPreset(weather_.presetIndex);
    }
    prevCycleWeather_ = input.cycleWeather;

    if (input.toggleVehicle && !prevToggleVehicle_) {
        inVehicle_ = !inVehicle_;
    }
    prevToggleVehicle_ = input.toggleVehicle;

    // Continuous time-of-day progression (accelerated if debug fast-forward held)
    const float timeRate = input.advanceTimeFast ? 2.5f : 0.015f;
    weather_.timeOfDayHours = std::fmod(weather_.timeOfDayHours + dt * timeRate, 24.0f);

    // Physical EV auto-exposure target aligned to solar elevation
    const math::Vec3 sunDir = math::sunDirectionFromTime(weather_.timeOfDayHours);
    const float dayAmount = std::clamp((sunDir.y + 0.08f) / 0.33f, 0.0f, 1.0f);
    const float targetEv = 1.1f + dayAmount * 1.45f - weather_.rainWetness * 0.25f;
    weather_.exposureEv += (targetEv - weather_.exposureEv) * std::min(dt * 2.5f, 1.0f);

    // Camera yaw/pitch integration (touch + gyroscope fine aim)
    yaw_ += input.lookDeltaYaw + input.gyroYawRate * dt;
    pitch_ = std::clamp(pitch_ + input.lookDeltaPitch + input.gyroPitchRate * dt,
                        -1.38f, 1.38f);

    const float sinY = std::sin(yaw_);
    const float cosY = std::cos(yaw_);
    const math::Vec3 flatForward{sinY, 0.0f, -cosY};
    const math::Vec3 flatRight{cosY, 0.0f, sinY};

    const float fwd = std::clamp(input.moveForward, -1.0f, 1.0f);
    const float right = std::clamp(input.moveRight, -1.0f, 1.0f);
    math::Vec3 moveDir = flatForward * fwd + flatRight * right;
    const float moveMag = math::length(moveDir);
    if (moveMag > 1.0f) {
        moveDir = moveDir * (1.0f / moveMag);
    }

    const float baseSpeed = inVehicle_ ? 21.0f : (input.crouch ? 2.3f : (input.sprint ? 7.8f : 4.5f));
    math::Vec3 candidate = position_ + moveDir * (baseSpeed * dt);

    // Clamp to Phase 1 vertical slice boundary
    candidate.x = std::clamp(candidate.x, -145.0f, 145.0f);
    candidate.z = std::clamp(candidate.z, -145.0f, 145.0f);

    resolveHorizontalCollisions(candidate, colliders);
    position_ = candidate;

    // Smooth crouch/vehicle eye height & natural head-bob while walking
    const float desiredHeight = inVehicle_ ? 1.24f : (input.crouch ? 1.08f : 1.72f);
    eyeHeight_ += (desiredHeight - eyeHeight_) * std::min(dt * 10.0f, 1.0f);

    if (!inVehicle_ && moveMag > 0.1f) {
        walkBobPhase_ += dt * (input.sprint ? 11.5f : 7.5f);
    } else {
        walkBobPhase_ = 0.0f;
    }
}

void FirstPersonController::resolveHorizontalCollisions(math::Vec3& candidate,
                                                        std::span<const AabbCollider> colliders) const noexcept {
    const float playerRadius = inVehicle_ ? 1.05f : 0.45f;
    for (const auto& box : colliders) {
        if (inVehicle_ && box.isVehicleTrigger) {
            continue;
        }
        // Only collide with volumes intersecting player vertical span
        if (box.maxBounds.y < 0.25f || box.minBounds.y > 2.2f) {
            continue;
        }
        const float minX = box.minBounds.x - playerRadius;
        const float maxX = box.maxBounds.x + playerRadius;
        const float minZ = box.minBounds.z - playerRadius;
        const float maxZ = box.maxBounds.z + playerRadius;

        if (candidate.x > minX && candidate.x < maxX &&
            candidate.z > minZ && candidate.z < maxZ) {
            const float pushLeft = std::fabs(candidate.x - minX);
            const float pushRight = std::fabs(maxX - candidate.x);
            const float pushBack = std::fabs(candidate.z - minZ);
            const float pushFront = std::fabs(maxZ - candidate.z);
            const float minPush = std::min({pushLeft, pushRight, pushBack, pushFront});
            if (minPush == pushLeft) candidate.x = minX;
            else if (minPush == pushRight) candidate.x = maxX;
            else if (minPush == pushBack) candidate.z = minZ;
            else candidate.z = maxZ;
        }
    }
}

void FirstPersonController::applyWeatherPreset(uint32_t preset) noexcept {
    switch (preset % 4U) {
        case 0U: // Rainy Neon Night (signature Ryokuen look)
            weather_.timeOfDayHours = 20.5f;
            weather_.rainWetness = 0.85f;
            weather_.fogDensity = 0.0044f;
            break;
        case 1U: // Golden Coastal Sunset
            weather_.timeOfDayHours = 17.6f;
            weather_.rainWetness = 0.25f;
            weather_.fogDensity = 0.0024f;
            break;
        case 2U: // Clear Midday Daylight
            weather_.timeOfDayHours = 13.0f;
            weather_.rainWetness = 0.0f;
            weather_.fogDensity = 0.0014f;
            break;
        case 3U: // Dense Misty Dawn
            weather_.timeOfDayHours = 6.2f;
            weather_.rainWetness = 0.55f;
            weather_.fogDensity = 0.0095f;
            break;
        default:
            weather_.timeOfDayHours = 20.5f;
            weather_.rainWetness = 0.85f;
            weather_.fogDensity = 0.0044f;
            break;
    }
}

math::Vec3 FirstPersonController::eyePosition() const noexcept {
    const float bobOffset = (walkBobPhase_ > 0.0f) ? (std::sin(walkBobPhase_) * 0.032f) : 0.0f;
    return {position_.x, position_.y + eyeHeight_ + bobOffset, position_.z};
}

math::Vec3 FirstPersonController::forwardVector() const noexcept {
    const float cosP = std::cos(pitch_);
    return math::normalize({
        std::sin(yaw_) * cosP,
        std::sin(pitch_),
        -std::cos(yaw_) * cosP
    });
}

math::Mat4 FirstPersonController::viewMatrix() const noexcept {
    const math::Vec3 eye = eyePosition();
    const math::Vec3 target = eye + forwardVector();
    return math::lookAt(eye, target, {0.0f, 1.0f, 0.0f});
}

void FirstPersonController::restoreState(const math::Vec3& footPos, float yawRad, float pitchRad,
                                         float timeOfDay, float rainWetness) noexcept {
    position_ = {
        std::clamp(footPos.x, -145.0f, 145.0f),
        0.0f,
        std::clamp(footPos.z, -145.0f, 145.0f)
    };
    yaw_ = yawRad;
    pitch_ = std::clamp(pitchRad, -1.38f, 1.38f);
    weather_.timeOfDayHours = std::fmod(std::fmod(timeOfDay, 24.0f) + 24.0f, 24.0f);
    weather_.rainWetness = std::clamp(rainWetness, 0.0f, 1.0f);
}

} // namespace ryokuen::world
