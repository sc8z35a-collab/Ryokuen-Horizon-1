#pragma once

#include "../core/math.hpp"

#include <array>
#include <cstdint>
#include <string>

namespace ryokuen::gameplay {

enum class VerdictEnding : uint8_t {
    None = 0,
    PublicBroadcast = 1,  // 公開: Broadcast Horizon-Log ledger across all 5 districts
    SyndicateBargain = 2, // 取引: Leverage encrypted ledger to fracture Harbor Syndicate control
    QuietBurial = 3       // 隠蔽: Seal Horizon-Log vault to prevent city-wide civic grid collapse
};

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
    float triangulationSignal01{0.0f}; // 0..1 continuous proximity & bearing signal strength (Q109:A)
    float targetBearingCos{0.0f};      // [-1..1] horizontal bearing alignment toward nearest node
};

// 5-Act Story State Machine, Act 5 Three-Branch Verdict (Q68:A) & Diegetic "Horizon-Log" Scanner (Q58:A)
// Couples directly into post_agx_hdr.frag via G-Buffer Depth/Normal reuse (zero extra passes)
// and persists deterministically via SaveStatePayload v3.
class MissionDirector {
public:
    static constexpr uint32_t kTotalActs = 5U;
    static constexpr uint32_t kTotalCivicNodes = 6U; // Act 1 has 2 nodes; Acts 2-5 have 1 node each
    static constexpr float kMaxScanPulseRadius = 48.0f;
    static constexpr float kScanWaveSpeedMps = 36.0f;
    static constexpr uint32_t kAllNodesMask = (1U << kTotalCivicNodes) - 1U;

    MissionDirector() noexcept;

    void reset() noexcept;

    void restoreFromSave(uint32_t activeChapter,
                         uint32_t missionFlags,
                         uint32_t scannedNodeMask,
                         uint32_t totalScansCompleted,
                         uint32_t verdictChoice = 0U) noexcept;

    // Fires a diegetic Horizon-Log visor sweep from player position
    void triggerScanPulse(const math::Vec3& origin) noexcept;

    // Locks Act 5 three-branch verdict once all 6 civic relay nodes have been decrypted (Q68:A)
    bool selectAct5Verdict(VerdictEnding choice) noexcept;

    // Steps active scan wave, checks proximity decryption, computes continuous triangulation signal, advances Acts 1..5.
    // Returns true if a new civic relay node was decrypted on this tick (triggers haptic feedback).
    bool update(float dtSeconds,
                const math::Vec3& playerPos,
                const math::Vec3& playerForward = {0.0f, 0.0f, -1.0f}) noexcept;

    [[nodiscard]] uint32_t activeAct() const noexcept { return activeAct_; }
    [[nodiscard]] uint32_t scannedNodeMask() const noexcept { return scannedNodeMask_; }
    [[nodiscard]] uint32_t missionFlags() const noexcept { return missionFlags_; }
    [[nodiscard]] uint32_t totalScansCompleted() const noexcept { return totalScansCompleted_; }
    [[nodiscard]] VerdictEnding verdictEnding() const noexcept { return verdictEnding_; }
    [[nodiscard]] bool allNodesDecrypted() const noexcept {
        return (scannedNodeMask_ & kAllNodesMask) == kAllNodesMask;
    }
    [[nodiscard]] bool isVerdictPending() const noexcept {
        return allNodesDecrypted() && verdictEnding_ == VerdictEnding::None;
    }
    [[nodiscard]] bool isCampaignComplete() const noexcept {
        return allNodesDecrypted() && verdictEnding_ != VerdictEnding::None;
    }
    [[nodiscard]] ScannerRenderState scannerRenderState() const noexcept { return renderState_; }
    [[nodiscard]] const std::array<CivicGridNode, kTotalCivicNodes>& nodes() const noexcept { return nodes_; }

    [[nodiscard]] static const char* verdictName(VerdictEnding ending) noexcept;
    [[nodiscard]] const char* activeActTitle() const noexcept;
    [[nodiscard]] std::string objectiveSummary(const math::Vec3& playerPos) const;

private:
    void recomputeActProgress() noexcept;

    std::array<CivicGridNode, kTotalCivicNodes> nodes_{};
    uint32_t activeAct_{1U};
    uint32_t scannedNodeMask_{0U};
    uint32_t missionFlags_{0U}; // bit 0..4 = Act 1..5 nodes complete, bit 5 = verdict sealed
    uint32_t totalScansCompleted_{0U};
    VerdictEnding verdictEnding_{VerdictEnding::None};

    bool pulseActive_{false};
    float pulseRadius_{0.0f};
    math::Vec3 pulseOrigin_{};
    ScannerRenderState renderState_{};
};

} // namespace ryokuen::gameplay
