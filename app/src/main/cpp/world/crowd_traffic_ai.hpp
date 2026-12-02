#pragma once

#include "../core/math.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace ryokuen::world {

enum class TrafficSignalPhase : uint8_t {
    NorthSouthGreen = 0,
    NorthSouthYellow = 1,
    EastWestGreen = 2,
    EastWestYellow = 3
};

struct PedestrianAgent {
    uint32_t id{0U};
    math::Vec3 position{};
    math::Vec3 velocity{};
    float headingRad{0.0f};
    uint32_t waypointIndex{0U};
    bool holdingUmbrella{false};
    bool evadingVehicle{false}; // True when actively sidestepping an approaching high-speed vehicle (Q113:A)
    float speedMultiplier{1.0f};
    uint8_t updateTier{0U}; // 0=30Hz near, 1=10Hz mid, 2=2Hz far
};

struct TrafficVehicleAgent {
    uint32_t id{0U};
    math::Vec3 position{};
    float speedMs{0.0f};
    float headingRad{0.0f};
    uint32_t laneIndex{0U};
    bool stoppedAtSignal{false};
    bool emergencyBraking{false}; // True when yielding/braking for player or player vehicle ahead (Q113:A)
    float hornCooldownSec{0.0f};
};

struct PlayerTrafficContext {
    math::Vec3 vehiclePosition{1e5f, 0.0f, 1e5f};
    math::Vec3 vehicleVelocity{0.0f, 0.0f, 0.0f};
    bool playerInVehicle{false};
    bool vehicleActive{false};
};

// Waypoint lane graph + zero-allocation O(1) fixed spatial hash grid + 3-tier distance LOD AI scheduling
// + reactive NPC traffic emergency braking/horn & pedestrian high-speed vehicle evasion (Q113:A)
class CrowdTrafficSimulation {
public:
    static constexpr uint32_t kMaxPedestrians = 128U;
    static constexpr uint32_t kMaxTrafficVehicles = 32U;
    static constexpr uint32_t kSpatialHashBuckets = 256U; // Power-of-two fixed bucket table (zero per-frame heap alloc)

    void initialize(uint32_t pedestrianCount = 36U, uint32_t trafficCarCount = 8U);

    void step(float dtSeconds,
              uint32_t frameIndex,
              const math::Vec3& playerPos,
              float rainWetness,
              const PlayerTrafficContext& playerCtx = {}) noexcept;

    [[nodiscard]] TrafficSignalPhase signalPhase() const noexcept { return signalPhase_; }
    [[nodiscard]] const std::vector<PedestrianAgent>& pedestrians() const noexcept { return pedestrians_; }
    [[nodiscard]] const std::vector<TrafficVehicleAgent>& trafficVehicles() const noexcept { return traffic_; }
    [[nodiscard]] uint32_t lastFrameUpdatedAgents() const noexcept { return lastUpdatedCount_; }
    [[nodiscard]] math::Vec3 activeAnchorCenter() const noexcept { return anchorCenter_; }
    [[nodiscard]] bool hornTriggered() const noexcept { return hornTriggered_; }
    [[nodiscard]] float hornIntensity() const noexcept { return hornIntensity_; }
    [[nodiscard]] math::Vec3 hornWorldPosition() const noexcept { return hornWorldPos_; }
    [[nodiscard]] uint32_t totalHornEvents() const noexcept { return totalHornEvents_; }

private:
    static uint32_t hashBucket(int32_t cx, int32_t cz) noexcept {
        const uint32_t h = (static_cast<uint32_t>(cx) * 73856093U) ^
                           (static_cast<uint32_t>(cz) * 19349663U);
        return h & (kSpatialHashBuckets - 1U);
    }

    void reanchorToCellCenter(float centerX, float centerZ) noexcept;

    std::array<math::Vec3, 6> sidewalkWaypoints_{};
    std::vector<PedestrianAgent> pedestrians_;
    std::vector<TrafficVehicleAgent> traffic_;
    std::array<int32_t, kSpatialHashBuckets> spatialBucketHead_{};
    std::array<int32_t, kMaxPedestrians> spatialNext_{};
    math::Vec3 anchorCenter_{0.0f, 0.0f, 0.0f};
    int32_t anchorCellX_{0};
    int32_t anchorCellZ_{0};
    TrafficSignalPhase signalPhase_{TrafficSignalPhase::NorthSouthGreen};
    float signalTimer_{0.0f};
    uint32_t lastUpdatedCount_{0U};
    bool hornTriggered_{false};
    float hornIntensity_{0.0f};
    math::Vec3 hornWorldPos_{0.0f, 0.0f, 0.0f};
    uint32_t totalHornEvents_{0U};
};

} // namespace ryokuen::world
