#pragma once

#include "thermal_governor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ryokuen::core {

// Closed-loop Render Graph frame-time, thermal & Android 17 memory-anomaly schedule
struct RenderGraphSchedule {
    bool enableGpuCull{true};
    bool enableSkinning{true};
    bool enableCsm{true};
    bool enableHiZ{true};
    bool enableGtao{true};
    bool enableSkyLut{true};
    bool enableVolumetricFog{true};
    bool enableSsr{true};
    bool enableSelectiveRayQuery{false};
    bool useSgsr2Upscaler{true};
    bool enableBloom{true};
    bool enableAutoExposure{true};

    uint32_t froxelUpdateDivisor{1U}; // 1 = every frame, 2 = half-rate, 4 = quarter-rate
    uint32_t ssrMaxSteps{28U};
    uint32_t qualityStep{0U};         // 0 = Ultra, 1 = High, 2 = Balanced, 3 = Survival
    float effectiveDrsScale{0.85f};
    bool requestMipPurge{false};
};

// Self-Healing Render-Graph Closed-Loop Controller (Q52:A / Idea 2)
// Reacts in 1-2 frames to Vulkan timestamp GPU spikes and Android 17 TRIGGER_TYPE_ANOMALY events,
// complementing the 10.5s ADPF thermal headroom polling loop.
class RenderGraphGovernor {
public:
    static constexpr float kRecoveryLeaseSeconds = 60.0f;
    static constexpr float kLeaseMaxMemoryUtilization = 0.72f;

    RenderGraphGovernor() noexcept = default;

    void notifyMemoryAnomaly() noexcept {
        memoryAnomalyPending_ = true;
        anomalyLeaseActive_ = true;
        stableLeaseSeconds_ = 0.0f;
        ++anomalyCount_;
        if (qualityStep_ < 2U) {
            qualityStep_ = 2U;
        }
        overBudgetStreak_ = 0U;
        underBudgetStreak_ = 0U;
    }

    RenderGraphSchedule evaluate(float lastGpuMs,
                                 float lastFrameMs,
                                 const QualityControlState& thermalState,
                                 bool hasRayQueryHardware,
                                 bool preferSgsr2,
                                 float dtSeconds = 0.016f,
                                 float memoryUtilizationRatio = 0.0f) noexcept {
        const float budgetMs = (thermalState.targetFps >= 60U) ? 16.66f : 33.33f;
        const float measuredMs = (lastGpuMs > 0.1f) ? lastGpuMs : lastFrameMs;
        const float safeDt = (std::isfinite(dtSeconds) && dtSeconds > 0.0f) ? std::min(dtSeconds, 0.25f) : 0.016f;
        const float safeMemUtil = std::isfinite(memoryUtilizationRatio) ? std::clamp(memoryUtilizationRatio, 0.0f, 1.0f) : 1.0f;

        // Time-Bounded ExitInfo Recovery Lease (Phase 18 Idea 1):
        // Hold safe-mode floor until 60s of stable Nominal frames with <72% memory utilization, then release automatically.
        if (anomalyLeaseActive_) {
            if (thermalState.tier == ThermalTier::Nominal &&
                measuredMs <= budgetMs * 0.85f &&
                safeMemUtil < kLeaseMaxMemoryUtilization) {
                stableLeaseSeconds_ += safeDt;
                if (stableLeaseSeconds_ >= kRecoveryLeaseSeconds) {
                    anomalyLeaseActive_ = false;
                    stableLeaseSeconds_ = 0.0f;
                    if (qualityStep_ > 0U) {
                        --qualityStep_;
                    }
                    underBudgetStreak_ = 0U;
                }
            } else {
                stableLeaseSeconds_ = 0.0f;
            }
        }

        // Fast 2-frame step-down on GPU spike; 30-frame hysteresis step-up to prevent oscillation
        if (measuredMs > budgetMs * 0.92f) {
            ++overBudgetStreak_;
            underBudgetStreak_ = 0U;
            if (overBudgetStreak_ >= 2U && qualityStep_ < 3U) {
                ++qualityStep_;
                overBudgetStreak_ = 0U;
            }
        } else if (measuredMs > 0.0f && measuredMs < budgetMs * 0.72f) {
            ++underBudgetStreak_;
            overBudgetStreak_ = 0U;
            if (!anomalyLeaseActive_ && underBudgetStreak_ >= 30U && qualityStep_ > 0U &&
                thermalState.tier == ThermalTier::Nominal) {
                --qualityStep_;
                underBudgetStreak_ = 0U;
            }
        } else {
            overBudgetStreak_ = 0U;
            underBudgetStreak_ = 0U;
        }

        // Clamp floor qualityStep by ADPF ThermalTier
        uint32_t effectiveStep = qualityStep_;
        switch (thermalState.tier) {
            case ThermalTier::Nominal:
                break;
            case ThermalTier::Light:
                effectiveStep = std::max(effectiveStep, 1U);
                break;
            case ThermalTier::Moderate:
                effectiveStep = std::max(effectiveStep, 2U);
                break;
            case ThermalTier::Severe:
                effectiveStep = 3U;
                break;
            default:
                effectiveStep = 3U;
                break;
        }

        RenderGraphSchedule s{};
        s.qualityStep = effectiveStep;
        s.enableGpuCull = true;
        s.enableSkinning = true;
        s.enableHiZ = true;
        s.enableSkyLut = true;
        s.enableAutoExposure = true;
        s.useSgsr2Upscaler = preferSgsr2 && thermalState.atmosphere.enableSgsr2Compute;

        switch (effectiveStep) {
            case 0U: // Ultra
                s.enableCsm = thermalState.atmosphere.enableCsmShadows;
                s.enableGtao = true;
                s.enableVolumetricFog = true;
                s.froxelUpdateDivisor = 1U;
                s.enableSsr = true;
                s.ssrMaxSteps = 28U;
                s.enableSelectiveRayQuery = hasRayQueryHardware && thermalState.allowOptionalRayQuery;
                s.enableBloom = true;
                s.effectiveDrsScale = thermalState.drsScale;
                break;
            case 1U: // High (froxel half-rate, RT off)
                s.enableCsm = thermalState.atmosphere.enableCsmShadows;
                s.enableGtao = true;
                s.enableVolumetricFog = true;
                s.froxelUpdateDivisor = 2U;
                s.enableSsr = true;
                s.ssrMaxSteps = 16U;
                s.enableSelectiveRayQuery = false;
                s.enableBloom = true;
                s.effectiveDrsScale = std::min(thermalState.drsScale, 0.78f);
                break;
            case 2U: // Balanced (froxel quarter-rate, GTAO off if memory anomaly)
                s.enableCsm = thermalState.atmosphere.enableCsmShadows;
                s.enableGtao = !memoryAnomalyPending_;
                s.enableVolumetricFog = !memoryAnomalyPending_;
                s.froxelUpdateDivisor = 4U;
                s.enableSsr = true;
                s.ssrMaxSteps = 12U;
                s.enableSelectiveRayQuery = false;
                s.enableBloom = true;
                s.effectiveDrsScale = std::min(thermalState.drsScale, 0.70f);
                break;
            case 3U: // Survival (Severe thermal / frame spike)
            default:
                s.enableCsm = false;
                s.enableGtao = false;
                s.enableVolumetricFog = false;
                s.froxelUpdateDivisor = 4U;
                s.enableSsr = false;
                s.ssrMaxSteps = 0U;
                s.enableSelectiveRayQuery = false;
                s.enableBloom = true;
                s.effectiveDrsScale = std::min(thermalState.drsScale, 0.62f);
                break;
        }

        if (memoryAnomalyPending_) {
            s.requestMipPurge = true;
            s.enableVolumetricFog = false;
            s.enableSelectiveRayQuery = false;
            memoryAnomalyPending_ = false;
        }

        return s;
    }

    [[nodiscard]] uint32_t qualityStep() const noexcept { return qualityStep_; }
    [[nodiscard]] uint32_t anomalyCount() const noexcept { return anomalyCount_; }
    [[nodiscard]] bool isAnomalyLeaseActive() const noexcept { return anomalyLeaseActive_; }
    [[nodiscard]] float stableLeaseSeconds() const noexcept { return stableLeaseSeconds_; }

private:
    uint32_t qualityStep_{0U};
    uint32_t overBudgetStreak_{0U};
    uint32_t underBudgetStreak_{0U};
    bool memoryAnomalyPending_{false};
    bool anomalyLeaseActive_{false};
    float stableLeaseSeconds_{0.0f};
    uint32_t anomalyCount_{0U};
};

} // namespace ryokuen::core
