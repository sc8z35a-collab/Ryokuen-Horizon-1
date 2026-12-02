#pragma once

#include "../core/math.hpp"

#include <cstdint>
#include <unordered_map>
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
};

// Waypoint lane graph + O(1) spatial hash grid avoidance + 3-tier distance LOD AI scheduling
class CrowdTrafficSimulation {
public:
    void initialize(uint32_t pedestrianCount = 36U, uint32_t trafficCarCount = 8U);

    void step(float dtSeconds,
              uint32_t frameIndex,
              const math::Vec3& playerPos,
              float rainWetness);

    [[nodiscard]] TrafficSignalPhase signalPhase() const noexcept { return signalPhase_; }
    [[nodiscard]] const std::vector<PedestrianAgent>& pedestrians() const noexcept { return pedestrians_; }
    [[nodiscard]] const std::vector<TrafficVehicleAgent>& trafficVehicles() const noexcept { return traffic_; }
    [[nodiscard]] uint32_t lastFrameUpdatedAgents() const noexcept { return lastUpdatedCount_; }
    [[nodiscard]] math::Vec3 activeAnchorCenter() const noexcept { return anchorCenter_; }

private:
    static int64_t hashCell(int32_t cx, int32_t cz) noexcept {
        return (static_cast<int64_t>(cx) << 32) | (static_cast<uint32_t>(cz));
    }

    void reanchorToCellCenter(float centerX, float centerZ) noexcept;

    std::vector<math::Vec3> sidewalkWaypoints_;
    std::vector<PedestrianAgent> pedestrians_;
    std::vector<TrafficVehicleAgent> traffic_;
    std::unordered_map<int64_t, std::vector<uint32_t>> spatialHash_;
    math::Vec3 anchorCenter_{0.0f, 0.0f, 0.0f};
    int32_t anchorCellX_{0};
    int32_t anchorCellZ_{0};
    TrafficSignalPhase signalPhase_{TrafficSignalPhase::NorthSouthGreen};
    float signalTimer_{0.0f};
    uint32_t lastUpdatedCount_{0U};
};

} // namespace ryokuen::world
