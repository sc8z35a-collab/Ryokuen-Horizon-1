#pragma once

#include "../core/math.hpp"

#include <array>
#include <cstdint>
#include <string>

namespace ryokuen::gameplay {

struct CivicGridNode {
    uint32_t id{0U};
    uint32_t actIndex{1U}; // 1..5
    math::Vec3 worldPos{};
    float decryptRadiusMeters{28.0f};
    const char* districtName{"Neon Core"};
    const char* codename{"RELAY-01"};
};

struct ScannerRenderState {
    bool active{false};
    float pulseRadiusMeters{0.0f};
    float pulseIntensity{0.0f}; // 0..1 fed directly to post_agx_hdr.frag
    math::Vec3 pulseOrigin{};
    math::Vec3 nearestTargetPos{};
    float nearestTargetDistance{9999.0f};
};

// 5-Act Story State Machine & Diegetic "Horizon-Log" Cryptographic Visor Scanner (Q58:A)
// Couples directly into post_agx_hdr.frag via G-Buffer Depth/Normal reuse (zero extra passes)
// and persists deterministically via SaveStatePayload v2.
class MissionDirector {
public:
    static constexpr uint32_t kTotalActs = 5U;
    static constexpr uint32_t kTotalCivicNodes = 6U; // Act 1 has 2 nodes; Acts 2-5 have 1 node each
    static constexpr float kMaxScanPulseRadius = 48.0f;
    static constexpr float kScanWaveSpeedMps = 36.0f;

    MissionDirector() noexcept;

    void reset() noexcept;

    void restoreFromSave(uint32_t activeChapter,
                         uint32_t missionFlags,
                         uint32_t scannedNodeMask,
                         uint32_t totalScansCompleted) noexcept;

    // Fires a diegetic Horizon-Log visor sweep from player position
    void triggerScanPulse(const math::Vec3& origin) noexcept;

    // Steps active scan wave, checks proximity decryption, advances Acts 1..5.
    // Returns true if a new civic relay node was decrypted on this tick (triggers haptic feedback).
    bool update(float dtSeconds, const math::Vec3& playerPos) noexcept;

    [[nodiscard]] uint32_t activeAct() const noexcept { return activeAct_; }
    [[nodiscard]] uint32_t scannedNodeMask() const noexcept { return scannedNodeMask_; }
    [[nodiscard]] uint32_t missionFlags() const noexcept { return missionFlags_; }
    [[nodiscard]] uint32_t totalScansCompleted() const noexcept { return totalScansCompleted_; }
    [[nodiscard]] bool isCampaignComplete() const noexcept { return (missionFlags_ & 0x10U) != 0U; }
    [[nodiscard]] ScannerRenderState scannerRenderState() const noexcept { return renderState_; }
    [[nodiscard]] const std::array<CivicGridNode, kTotalCivicNodes>& nodes() const noexcept { return nodes_; }

    [[nodiscard]] const char* activeActTitle() const noexcept;
    [[nodiscard]] std::string objectiveSummary(const math::Vec3& playerPos) const;

private:
    void recomputeActProgress() noexcept;

    std::array<CivicGridNode, kTotalCivicNodes> nodes_{};
    uint32_t activeAct_{1U};
    uint32_t scannedNodeMask_{0U};
    uint32_t missionFlags_{0U}; // bit 0..4 = Act 1..5 completed
    uint32_t totalScansCompleted_{0U};

    bool pulseActive_{false};
    float pulseRadius_{0.0f};
    math::Vec3 pulseOrigin_{};
    ScannerRenderState renderState_{};
};

} // namespace ryokuen::gameplay
