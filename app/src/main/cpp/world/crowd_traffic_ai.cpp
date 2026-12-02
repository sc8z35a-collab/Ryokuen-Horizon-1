#include "crowd_traffic_ai.hpp"
#include "world_streamer.hpp"

#include <algorithm>
#include <cmath>

namespace ryokuen::world {

namespace {

bool isFiniteVec3(const math::Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

} // namespace

void CrowdTrafficSimulation::reanchorToCellCenter(float centerX, float centerZ) noexcept {
    anchorCenter_ = {centerX, 0.0f, centerZ};
    sidewalkWaypoints_ = {{
        {centerX - 10.5f, 0.24f, centerZ + 60.0f},
        {centerX - 10.5f, 0.24f, centerZ - 20.0f},
        {centerX + 10.5f, 0.24f, centerZ - 20.0f},
        {centerX + 10.5f, 0.24f, centerZ + 60.0f},
        {centerX + 10.5f, 0.24f, centerZ - 90.0f},
        {centerX - 10.5f, 0.24f, centerZ - 90.0f}
    }};
}

void CrowdTrafficSimulation::initialize(uint32_t pedestrianCount, uint32_t trafficCarCount) {
    pedestrians_.clear();
    traffic_.clear();
    spatialBucketHead_.fill(-1);
    spatialNext_.fill(-1);
    anchorCellX_ = 0;
    anchorCellZ_ = 0;
    signalPhase_ = TrafficSignalPhase::NorthSouthGreen;
    signalTimer_ = 0.0f;
    lastUpdatedCount_ = 0U;
    hornTriggered_ = false;
    hornIntensity_ = 0.0f;
    hornWorldPos_ = {0.0f, 0.0f, 0.0f};
    totalHornEvents_ = 0U;
    reanchorToCellCenter(0.0f, 0.0f);

    const uint32_t clampedPeds = std::min(pedestrianCount, kMaxPedestrians);
    pedestrians_.reserve(clampedPeds);
    for (uint32_t i = 0U; i < clampedPeds; ++i) {
        PedestrianAgent a{};
        a.id = i + 1U;
        const float side = (i % 2U == 0U) ? -10.5f : 10.5f;
        const float zPos = -85.0f + static_cast<float>(i) * (150.0f / static_cast<float>(std::max(clampedPeds, 1U)));
        a.position = {side + ((i % 3U == 0U) ? -0.8f : 0.8f), 0.24f, zPos};
        a.waypointIndex = (i % static_cast<uint32_t>(sidewalkWaypoints_.size()));
        a.speedMultiplier = 0.85f + 0.30f * static_cast<float>(i % 5U) / 4.0f;
        pedestrians_.push_back(a);
    }

    const uint32_t clampedCars = std::min(trafficCarCount, kMaxTrafficVehicles);
    traffic_.reserve(clampedCars);
    for (uint32_t i = 0U; i < clampedCars; ++i) {
        TrafficVehicleAgent c{};
        c.id = 1000U + i;
        c.laneIndex = i % 2U; // 0 = northbound (-Z, x=-3.6), 1 = southbound (+Z, x=+3.6)
        c.position = {c.laneIndex == 0U ? -3.6f : 3.6f, 0.0f, -110.0f + static_cast<float>(i) * 28.0f};
        c.headingRad = (c.laneIndex == 0U) ? 0.0f : math::kPi;
        c.speedMs = 11.5f;
        traffic_.push_back(c);
    }
}

void CrowdTrafficSimulation::step(float dtSeconds,
                                  uint32_t frameIndex,
                                  const math::Vec3& playerPos,
                                  float rainWetness,
                                  const PlayerTrafficContext& playerCtx) noexcept {
    const float dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, 0.1f) : 0.0f;
    const float wetness = std::isfinite(rainWetness) ? std::clamp(rainWetness, 0.0f, 1.0f) : 0.0f;
    const math::Vec3 safePlayerPos = isFiniteVec3(playerPos) ? playerPos : anchorCenter_;
    lastUpdatedCount_ = 0U;
    hornTriggered_ = false;
    hornIntensity_ = 0.0f;

    // 0. Dynamically re-anchor pedestrian sidewalks & traffic lanes to the player's current 300m district cell (Q77:A)
    const CellCoord currentCell = WorldStreamer::worldToCell(safePlayerPos);
    if (currentCell.x != anchorCellX_ || currentCell.z != anchorCellZ_) {
        const float oldCx = anchorCenter_.x;
        const float oldCz = anchorCenter_.z;
        anchorCellX_ = currentCell.x;
        anchorCellZ_ = currentCell.z;
        const float newCx = static_cast<float>(anchorCellX_) * WorldStreamer::kCellSizeMeters;
        const float newCz = static_cast<float>(anchorCellZ_) * WorldStreamer::kCellSizeMeters;
        const float shiftX = newCx - oldCx;
        const float shiftZ = newCz - oldCz;
        reanchorToCellCenter(newCx, newCz);

        // Migrate distant agents (>155m from player) seamlessly into the newly entered district's avenues
        for (auto& ped : pedestrians_) {
            if (math::length(ped.position - safePlayerPos) > 155.0f) {
                ped.position.x += shiftX;
                ped.position.z += shiftZ;
            }
        }
        for (auto& car : traffic_) {
            if (math::length(car.position - safePlayerPos) > 155.0f) {
                car.position.x = newCx + ((car.laneIndex == 0U) ? -3.6f : 3.6f);
                car.position.z += shiftZ;
            }
        }
    }

    // 1. Update intersection traffic signal cycle (at cell-local Z = -20 crosswalk)
    signalTimer_ += dt;
    if (signalPhase_ == TrafficSignalPhase::NorthSouthGreen && signalTimer_ >= 18.0f) {
        signalPhase_ = TrafficSignalPhase::NorthSouthYellow;
        signalTimer_ = 0.0f;
    } else if (signalPhase_ == TrafficSignalPhase::NorthSouthYellow && signalTimer_ >= 3.0f) {
        signalPhase_ = TrafficSignalPhase::EastWestGreen;
        signalTimer_ = 0.0f;
    } else if (signalPhase_ == TrafficSignalPhase::EastWestGreen && signalTimer_ >= 14.0f) {
        signalPhase_ = TrafficSignalPhase::EastWestYellow;
        signalTimer_ = 0.0f;
    } else if (signalPhase_ == TrafficSignalPhase::EastWestYellow && signalTimer_ >= 3.0f) {
        signalPhase_ = TrafficSignalPhase::NorthSouthGreen;
        signalTimer_ = 0.0f;
    }

    // 2. Rebuild zero-allocation O(1) fixed-capacity spatial hash grid (cell size = 4m, Q113:A)
    constexpr float kInvCellSize = 0.25f;
    spatialBucketHead_.fill(-1);
    const uint32_t pedCount = static_cast<uint32_t>(
        std::min(pedestrians_.size(), static_cast<size_t>(kMaxPedestrians)));
    for (uint32_t i = 0U; i < pedCount; ++i) {
        const auto& p = pedestrians_[i].position;
        const int32_t cx = static_cast<int32_t>(std::floor(p.x * kInvCellSize));
        const int32_t cz = static_cast<int32_t>(std::floor(p.z * kInvCellSize));
        const uint32_t bucket = hashBucket(cx, cz);
        spatialNext_[i] = spatialBucketHead_[bucket];
        spatialBucketHead_[bucket] = static_cast<int32_t>(i);
    }

    const bool isRaining = (wetness >= 0.35f);
    const bool crosswalkOpen = (signalPhase_ == TrafficSignalPhase::EastWestGreen);

    // Precompute sanitized approaching-vehicle kinematics for pedestrian hazard evasion (Q113:A)
    const bool hasValidVehicle = playerCtx.vehicleActive &&
                                 isFiniteVec3(playerCtx.vehiclePosition) &&
                                 isFiniteVec3(playerCtx.vehicleVelocity);
    const math::Vec3 vehPos = hasValidVehicle ? playerCtx.vehiclePosition : math::Vec3{1e5f, 0.0f, 1e5f};
    const math::Vec3 vehVel = hasValidVehicle
        ? math::Vec3{std::clamp(playerCtx.vehicleVelocity.x, -80.0f, 80.0f),
                     0.0f,
                     std::clamp(playerCtx.vehicleVelocity.z, -80.0f, 80.0f)}
        : math::Vec3{0.0f, 0.0f, 0.0f};
    const float vehSpeed = std::sqrt(vehVel.x * vehVel.x + vehVel.z * vehVel.z);
    const bool vehMovingFast = hasValidVehicle && (vehSpeed > 2.5f);
    const math::Vec3 vehFwd = vehMovingFast ? math::Vec3{vehVel.x / vehSpeed, 0.0f, vehVel.z / vehSpeed}
                                            : math::Vec3{0.0f, 0.0f, -1.0f};
    const math::Vec3 vehRight{-vehFwd.z, 0.0f, vehFwd.x};
    const float dangerLength = std::clamp(8.0f + vehSpeed * 1.15f, 10.0f, 28.0f);
    constexpr float kDangerHalfWidth = 4.2f;

    // 3. Update pedestrians with 3-tier distance LOD scheduling + approaching vehicle evasion (Q113:A)
    for (uint32_t i = 0U; i < pedCount; ++i) {
        auto& ped = pedestrians_[i];
        const float distToPlayer = math::length(ped.position - safePlayerPos);

        // Evaluate approaching vehicle hazard corridor before LOD skip so threatened pedestrians dodge at 30Hz
        bool inVehicleDanger = false;
        math::Vec3 evadeForce{0.0f, 0.0f, 0.0f};
        if (vehMovingFast) {
            const float rx = ped.position.x - vehPos.x;
            const float rz = ped.position.z - vehPos.z;
            const float ahead = rx * vehFwd.x + rz * vehFwd.z;
            const float lat = rx * vehRight.x + rz * vehRight.z;
            if (ahead > -2.0f && ahead < dangerLength && std::fabs(lat) < kDangerHalfWidth) {
                inVehicleDanger = true;
                float evadeSign = (lat >= 0.0f) ? 1.0f : -1.0f;
                if (std::fabs(lat) < 0.20f) {
                    const float sidewalkDir = (ped.position.x >= anchorCenter_.x) ? 1.0f : -1.0f;
                    evadeSign = (vehRight.x * sidewalkDir >= 0.0f) ? 1.0f : -1.0f;
                }
                const float latUrgency = 1.0f - (std::fabs(lat) / kDangerHalfWidth);
                const float distUrgency = std::clamp((dangerLength - std::max(ahead, 0.0f)) / dangerLength, 0.25f, 1.0f);
                const float mag = 3.2f + 3.0f * latUrgency * distUrgency;
                evadeForce = vehRight * (evadeSign * mag);
            }
        }

        uint32_t interval = 1U;
        if (inVehicleDanger || distToPlayer < 45.0f) {
            ped.updateTier = 0U;
            interval = 1U;  // 30Hz near / active vehicle evasion
        } else if (distToPlayer < 105.0f) {
            ped.updateTier = 1U;
            interval = 3U;  // 10Hz mid
        } else {
            ped.updateTier = 2U;
            interval = 15U; // 2Hz far
        }

        if (((frameIndex + i) % interval) != 0U) {
            continue;
        }
        ++lastUpdatedCount_;

        const float stepDt = dt * static_cast<float>(interval);
        ped.holdingUmbrella = isRaining;
        ped.evadingVehicle = inVehicleDanger;

        const math::Vec3 target = sidewalkWaypoints_[ped.waypointIndex];
        math::Vec3 toTarget = target - ped.position;
        toTarget.y = 0.0f;
        const float targetDist = math::length(toTarget);
        if (targetDist < 1.8f) {
            uint32_t nextWp = (ped.waypointIndex + 1U) % static_cast<uint32_t>(sidewalkWaypoints_.size());
            // Wait at crosswalk if crossing X across main avenue on red signal
            const bool crossingAvenue = (ped.waypointIndex == 1U && nextWp == 2U);
            if (!crossingAvenue || crosswalkOpen) {
                ped.waypointIndex = nextWp;
            }
        }

        math::Vec3 desiredDir = (targetDist > 0.1f) ? (toTarget * (1.0f / targetDist)) : math::Vec3{0.0f, 0.0f, -1.0f};

        // Zero-allocation fixed-bucket spatial-hash local crowd separation (with 9-cell duplicate bucket guard)
        math::Vec3 sepForce{0.0f, 0.0f, 0.0f};
        const int32_t cx = static_cast<int32_t>(std::floor(ped.position.x * kInvCellSize));
        const int32_t cz = static_cast<int32_t>(std::floor(ped.position.z * kInvCellSize));
        std::array<uint32_t, 9> visitedBuckets{};
        uint32_t visitedCount = 0U;
        for (int32_t dz = -1; dz <= 1; ++dz) {
            for (int32_t dx = -1; dx <= 1; ++dx) {
                const uint32_t bucket = hashBucket(cx + dx, cz + dz);
                bool seen = false;
                for (uint32_t v = 0U; v < visitedCount; ++v) {
                    if (visitedBuckets[v] == bucket) {
                        seen = true;
                        break;
                    }
                }
                if (seen) continue;
                visitedBuckets[visitedCount++] = bucket;

                for (int32_t otherIdx = spatialBucketHead_[bucket];
                     otherIdx >= 0;
                     otherIdx = spatialNext_[static_cast<size_t>(otherIdx)]) {
                    const uint32_t uOther = static_cast<uint32_t>(otherIdx);
                    if (uOther == i) continue;
                    math::Vec3 diff = ped.position - pedestrians_[uOther].position;
                    diff.y = 0.0f;
                    const float d = math::length(diff);
                    if (d > 1e-4f && d < 1.4f) {
                        sepForce = sepForce + diff * ((1.4f - d) / d);
                    }
                }
            }
        }

        math::Vec3 awayFromPlayer = ped.position - safePlayerPos;
        awayFromPlayer.y = 0.0f;
        const float pd = math::length(awayFromPlayer);
        if (pd > 1e-4f && pd < 2.2f) {
            sepForce = sepForce + awayFromPlayer * (2.5f * (2.2f - pd) / pd);
        }

        const math::Vec3 rawSteer = inVehicleDanger
            ? (desiredDir * 0.25f + sepForce * 0.6f + evadeForce)
            : (desiredDir + sepForce * 0.8f);
        const math::Vec3 steerDir = (math::dot(rawSteer, rawSteer) > 1e-6f)
            ? math::normalize(rawSteer)
            : desiredDir;
        // Pedestrians walk faster during rain squalls and sprint sideways when evading a vehicle
        const float normalSpeed = (isRaining ? 2.05f : 1.35f) * ped.speedMultiplier;
        const float moveSpeed = inVehicleDanger ? std::max(normalSpeed, 3.35f * ped.speedMultiplier) : normalSpeed;
        ped.velocity = steerDir * moveSpeed;
        ped.position = ped.position + ped.velocity * stepDt;
        ped.headingRad = std::atan2(steerDir.x, -steerDir.z);
    }

    // 4. Update lane traffic vehicles: signal + headway + reactive emergency braking & horn for player obstacle (Q113:A)
    const bool nsCanGo = (signalPhase_ == TrafficSignalPhase::NorthSouthGreen);
    const float laneCenterX = anchorCenter_.x;
    const float laneCenterZ = anchorCenter_.z;
    for (size_t i = 0; i < traffic_.size(); ++i) {
        auto& car = traffic_[i];
        car.hornCooldownSec = std::max(0.0f, car.hornCooldownSec - dt);

        const float dirZ = (car.laneIndex == 0U) ? -1.0f : 1.0f;
        const float stopLineZ = laneCenterZ + ((car.laneIndex == 0U) ? -14.0f : -26.0f);
        const float distToStop = (stopLineZ - car.position.z) * dirZ;
        const bool mustStopForLight = (!nsCanGo && distToStop > 0.0f && distToStop < 11.0f);

        bool blockedAhead = false;
        for (size_t j = 0; j < traffic_.size(); ++j) {
            if (i == j || traffic_[j].laneIndex != car.laneIndex) continue;
            const float gap = (traffic_[j].position.z - car.position.z) * dirZ;
            if (gap > 0.0f && gap < 10.5f) {
                blockedAhead = true;
                break;
            }
        }

        const float brakeLookahead = std::clamp(9.5f + car.speedMs * 0.65f, 10.0f, 20.0f);
        bool blockedByPlayer = false;
        float closestObstacleGap = 1e5f;
        if (!playerCtx.playerInVehicle) {
            const float latDiff = std::fabs(safePlayerPos.x - car.position.x);
            const float gap = (safePlayerPos.z - car.position.z) * dirZ;
            if (latDiff < 2.6f && gap > 0.5f && gap < brakeLookahead) {
                blockedByPlayer = true;
                closestObstacleGap = std::min(closestObstacleGap, gap);
            }
        }
        if (hasValidVehicle) {
            const float vLatDiff = std::fabs(vehPos.x - car.position.x);
            const float vGap = (vehPos.z - car.position.z) * dirZ;
            if (vLatDiff < 3.1f && vGap > 1.0f && vGap < (brakeLookahead + 2.5f)) {
                blockedByPlayer = true;
                closestObstacleGap = std::min(closestObstacleGap, vGap);
            }
        }

        car.emergencyBraking = blockedByPlayer;
        if (blockedByPlayer && car.hornCooldownSec <= 0.0f && (car.speedMs > 1.0f || closestObstacleGap < 12.5f)) {
            car.hornCooldownSec = 2.6f;
            const float intensity = std::clamp(1.0f - closestObstacleGap / 22.0f, 0.35f, 1.0f);
            if (!hornTriggered_ || intensity > hornIntensity_) {
                hornTriggered_ = true;
                hornIntensity_ = intensity;
                hornWorldPos_ = car.position;
            }
            ++totalHornEvents_;
        }

        const float targetSpeed = (mustStopForLight || blockedAhead || blockedByPlayer)
            ? 0.0f
            : (13.0f - wetness * 3.0f);
        car.stoppedAtSignal = mustStopForLight;
        const float accelRate = blockedByPlayer ? 8.5f : 3.5f;
        car.speedMs += (targetSpeed - car.speedMs) * std::min(dt * accelRate, 1.0f);
        if (blockedByPlayer && car.speedMs < 0.08f) {
            car.speedMs = 0.0f;
        }
        car.position.x = laneCenterX + ((car.laneIndex == 0U) ? -3.6f : 3.6f);
        car.position.z += dirZ * car.speedMs * dt;

        // Loop smoothly around active 300m district avenue corridor
        if (car.position.z < laneCenterZ - 145.0f) car.position.z = laneCenterZ + 145.0f;
        if (car.position.z > laneCenterZ + 145.0f) car.position.z = laneCenterZ - 145.0f;
        ++lastUpdatedCount_;
    }
}

} // namespace ryokuen::world
