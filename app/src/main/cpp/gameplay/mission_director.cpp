#include "mission_director.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ryokuen::gameplay {

MissionDirector::MissionDirector() noexcept {
    nodes_ = {{
        {0U, 1U, {0.0f, 3.2f, -48.0f}, 30.0f, "Irodori Cross", "RYK-LOG-01"},
        {1U, 1U, {24.0f, 4.0f, -12.0f}, 30.0f, "Kuroshio Pier", "RYK-LOG-02"},
        {2U, 2U, {0.0f, 3.5f, 360.0f}, 34.0f, "Shiokaze Skyway", "HRB-MANIF-03"},
        {3U, 3U, {18.0f, 12.0f, -355.0f}, 34.0f, "Ryokuen-gaoka", "TERR-SCAN-04"},
        {4U, 4U, {370.0f, 5.5f, -20.0f}, 36.0f, "Horizon Core", "HUDP-VAULT-05"},
        {5U, 5U, {-350.0f, 3.0f, 15.0f}, 36.0f, "Island 4 Seawall", "HRZ-JUDG-06"},
    }};
    reset();
}

void MissionDirector::reset() noexcept {
    activeAct_ = 1U;
    scannedNodeMask_ = 0U;
    missionFlags_ = 0U;
    totalScansCompleted_ = 0U;
    verdictEnding_ = VerdictEnding::None;
    pulseActive_ = false;
    pulseRadius_ = 0.0f;
    pulseOrigin_ = {};
    renderState_ = {};
}

void MissionDirector::restoreFromSave(uint32_t activeChapter,
                                      uint32_t missionFlags,
                                      uint32_t scannedNodeMask,
                                      uint32_t totalScansCompleted,
                                      uint32_t verdictChoice) noexcept {
    activeAct_ = std::clamp(activeChapter, 1U, kTotalActs);
    missionFlags_ = missionFlags & 0x3FU;
    scannedNodeMask_ = scannedNodeMask & kAllNodesMask;
    totalScansCompleted_ = totalScansCompleted;
    if (verdictChoice >= 1U && verdictChoice <= 3U && allNodesDecrypted()) {
        verdictEnding_ = static_cast<VerdictEnding>(verdictChoice);
        missionFlags_ |= 0x20U;
    } else {
        verdictEnding_ = VerdictEnding::None;
        missionFlags_ &= ~0x20U;
    }
    pulseActive_ = false;
    pulseRadius_ = 0.0f;
    recomputeActProgress();
}

void MissionDirector::triggerScanPulse(const math::Vec3& origin) noexcept {
    pulseActive_ = true;
    pulseRadius_ = 1.0f;
    pulseOrigin_ = origin;
    ++totalScansCompleted_;
}

bool MissionDirector::selectAct5Verdict(VerdictEnding choice) noexcept {
    if (!allNodesDecrypted() || choice == VerdictEnding::None) {
        return false;
    }
    if (verdictEnding_ != VerdictEnding::None) {
        return false; // Ending is immutable once sealed unless campaign is reset
    }
    verdictEnding_ = choice;
    missionFlags_ |= 0x20U;
    recomputeActProgress();
    return true;
}

void MissionDirector::recomputeActProgress() noexcept {
    // Act 1 requires nodes 0 & 1; Act 2 -> node 2; Act 3 -> node 3; Act 4 -> node 4; Act 5 -> node 5
    if ((scannedNodeMask_ & 0x03U) == 0x03U) {
        missionFlags_ |= 0x01U;
    }
    if ((scannedNodeMask_ & (1U << 2U)) != 0U) {
        missionFlags_ |= 0x02U;
    }
    if ((scannedNodeMask_ & (1U << 3U)) != 0U) {
        missionFlags_ |= 0x04U;
    }
    if ((scannedNodeMask_ & (1U << 4U)) != 0U) {
        missionFlags_ |= 0x08U;
    }
    if ((scannedNodeMask_ & (1U << 5U)) != 0U) {
        missionFlags_ |= 0x10U;
    }

    uint32_t nextAct = 1U;
    for (uint32_t a = 0U; a < kTotalActs; ++a) {
        if ((missionFlags_ & (1U << a)) != 0U) {
            nextAct = std::min(a + 2U, kTotalActs);
        } else {
            break;
        }
    }
    activeAct_ = std::max(activeAct_, nextAct);
}

bool MissionDirector::update(float dtSeconds,
                             const math::Vec3& playerPos,
                             const math::Vec3& playerForward) noexcept {
    const float dt = std::isfinite(dtSeconds) ? std::clamp(dtSeconds, 0.0f, 0.1f) : 0.0f;
    bool decryptedNewNode = false;

    if (pulseActive_) {
        pulseRadius_ += kScanWaveSpeedMps * dt;
        for (const auto& node : nodes_) {
            const uint32_t bit = 1U << node.id;
            if ((scannedNodeMask_ & bit) != 0U) {
                continue;
            }
            // Enforce sequential Act progression (allow current or earlier Act nodes)
            if (node.actIndex > activeAct_) {
                continue;
            }
            const float distToOrigin = math::length(node.worldPos - pulseOrigin_);
            const float distToPlayer = math::length(node.worldPos - playerPos);
            if (distToOrigin <= pulseRadius_ && distToPlayer <= node.decryptRadiusMeters) {
                scannedNodeMask_ |= bit;
                decryptedNewNode = true;
            }
        }
        if (decryptedNewNode) {
            recomputeActProgress();
        }
        if (pulseRadius_ >= kMaxScanPulseRadius) {
            pulseActive_ = false;
            pulseRadius_ = 0.0f;
        }
    }

    // Track nearest undecrypted node for the current act to feed HUD + diegetic visor highlight + continuous triangulation (Q109:A)
    float bestDist = 99999.0f;
    math::Vec3 bestPos{0.0f, 3.0f, -48.0f};
    bool hasTarget = false;
    for (const auto& node : nodes_) {
        const uint32_t bit = 1U << node.id;
        if ((scannedNodeMask_ & bit) != 0U) {
            continue;
        }
        if (node.actIndex <= activeAct_) {
            const float d = math::length(node.worldPos - playerPos);
            if (std::isfinite(d) && d < bestDist) {
                bestDist = d;
                bestPos = node.worldPos;
                hasTarget = true;
            }
        }
    }

    float bearingCos = 0.0f;
    float signal01 = 0.0f;
    if (hasTarget) {
        const math::Vec3 toTargetXZ{bestPos.x - playerPos.x, 0.0f, bestPos.z - playerPos.z};
        const math::Vec3 fwdXZ{playerForward.x, 0.0f, playerForward.z};
        const float toLenSq = math::dot(toTargetXZ, toTargetXZ);
        const float fwdLenSq = math::dot(fwdXZ, fwdXZ);
        if (toLenSq > 1e-4f && fwdLenSq > 1e-4f) {
            const math::Vec3 dirXZ = toTargetXZ * (1.0f / std::sqrt(toLenSq));
            const math::Vec3 normFwd = fwdXZ * (1.0f / std::sqrt(fwdLenSq));
            bearingCos = std::clamp(math::dot(dirXZ, normFwd), -1.0f, 1.0f);
        } else {
            bearingCos = 1.0f;
        }
        const float proximityFactor = std::exp(-std::max(bestDist, 0.0f) / 140.0f);
        const float bearingWeight = 0.55f + 0.45f * ((bearingCos + 1.0f) * 0.5f);
        signal01 = std::clamp(proximityFactor * bearingWeight, 0.0f, 1.0f);
    }

    renderState_.active = pulseActive_;
    renderState_.pulseRadiusMeters = pulseRadius_;
    renderState_.pulseIntensity =
        pulseActive_ ? std::clamp(1.0f - (pulseRadius_ / kMaxScanPulseRadius), 0.0f, 1.0f) : 0.0f;
    renderState_.pulseOrigin = pulseOrigin_;
    renderState_.nearestTargetPos = bestPos;
    renderState_.nearestTargetDistance = bestDist;
    renderState_.triangulationSignal01 = signal01;
    renderState_.targetBearingCos = bearingCos;
    return decryptedNewNode;
}

const char* MissionDirector::verdictName(VerdictEnding ending) noexcept {
    switch (ending) {
        case VerdictEnding::PublicBroadcast:  return "PUBLIC BROADCAST";
        case VerdictEnding::SyndicateBargain: return "SYNDICATE BARGAIN";
        case VerdictEnding::QuietBurial:      return "QUIET BURIAL";
        case VerdictEnding::None:
        default:                              return "UNDECIDED";
    }
}

const char* MissionDirector::activeActTitle() const noexcept {
    if (isCampaignComplete()) {
        switch (verdictEnding_) {
            case VerdictEnding::PublicBroadcast:  return "EPILOGUE: HORIZON UNREDACTED";
            case VerdictEnding::SyndicateBargain: return "EPILOGUE: HARBOR LEVERAGE";
            case VerdictEnding::QuietBurial:      return "EPILOGUE: SEALED ARCHIVE";
            default:                              return "EPILOGUE: HORIZON UNREDACTED";
        }
    }
    if (isVerdictPending()) {
        return "ACT 5 VERDICT: CHOOSE FATE OF HORIZON-LOG";
    }
    switch (activeAct_) {
        case 1U: return "ACT 1: WET ASPHALT";
        case 2U: return "ACT 2: BLIND SPOT UNDERPASS";
        case 3U: return "ACT 3: TERRACE IN THE FOG";
        case 4U: return "ACT 4: GLASS FAULTLINE";
        case 5U: return "ACT 5: SEABREEZE VERDICT";
        default: return "ACT 1: WET ASPHALT";
    }
}

std::string MissionDirector::objectiveSummary(const math::Vec3& playerPos) const {
    if (isCampaignComplete()) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "CAMPAIGN COMPLETE [%s]", verdictName(verdictEnding_));
        return std::string(buf);
    }
    if (isVerdictPending()) {
        return "VERDICT REQUIRED: [1] BROADCAST / [2] BARGAIN / [3] BURY";
    }
    const CivicGridNode* target = nullptr;
    float bestDist = 99999.0f;
    for (const auto& node : nodes_) {
        if ((scannedNodeMask_ & (1U << node.id)) != 0U) {
            continue;
        }
        if (node.actIndex <= activeAct_) {
            const float d = math::length(node.worldPos - playerPos);
            if (d < bestDist) {
                bestDist = d;
                target = &node;
            }
        }
    }
    if (!target) {
        return activeActTitle();
    }
    const int sigPct = static_cast<int>(std::lround(std::clamp(renderState_.triangulationSignal01, 0.0f, 1.0f) * 100.0f));
    char buf[192]{};
    std::snprintf(buf, sizeof(buf), "%s -> %s (%s %.0fm SIG=%d%%)",
                  activeActTitle(), target->codename, target->districtName, bestDist, sigPct);
    return std::string(buf);
}

} // namespace ryokuen::gameplay
