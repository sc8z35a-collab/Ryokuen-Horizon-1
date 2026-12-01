#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ryokuen::core {

enum class ThermalTier : uint8_t {
    Nominal = 0,   // Full Ultra quality (headroom < 0.85)
    Light = 1,     // Slight proactive DRS / GI cadence reduction (0.85..0.94)
    Moderate = 2,  // Aggressive DRS, CSM range trim, & Thermal-Adaptive coastal mist (0.95..0.99)
    Severe = 3     // Minimum sustainable budget + dense storm fog concealing far cull (>= 1.0)
};

// Narrative Thermal-Adaptive Atmosphere directive:
// Translates thermal pressure smoothly into coastal sea-fog & squall transitions so reduced
// draw distances remain diegetic and visually cohesive instead of abrupt pop-in.
struct ThermalAtmosphereDirective {
    float fogDensityFloor{0.0014f};
    float rainIntensityFloor{0.0f};
    float farVisibilityMeters{900.0f};
    bool enableSgsr2Compute{true};
    bool enableCsmShadows{true};
};

struct QualityControlState {
    ThermalTier tier{ThermalTier::Nominal};
    float drsScale{1.0f};
    float lodDistanceScale{1.0f};
    uint32_t maxDynamicLights{32U};
    uint32_t targetFps{30U};
    bool allowOptionalRayQuery{true};
    float lastValidHeadroom{0.0f};
    bool thermalApiSupported{true};
    ThermalAtmosphereDirective atmosphere{};
};

// ADPF Thermal Governor adhering strictly to Android Thermal API constraints:
// - Polls at most once per >= 10.5 seconds on a single thread (avoids NaN rate limit).
// - Uses getThermalHeadroom heuristics (0.85 / 0.95 / 1.0) with hysteresis to avoid oscillation.
class ThermalGovernor {
public:
    static constexpr double kMinPollIntervalSeconds = 10.5;

    explicit ThermalGovernor(uint32_t userPreferredFps = 30U) noexcept {
        preferredFps_ = (userPreferredFps == 60U) ? 60U : 30U;
        state_.targetFps = preferredFps_;
        recomputeControls();
    }

    void setUserPreferredFps(uint32_t fps) noexcept {
        preferredFps_ = (fps == 60U) ? 60U : 30U;
        recomputeControls();
    }

    [[nodiscard]] bool shouldPoll(double nowSeconds) const noexcept {
        if (!state_.thermalApiSupported) {
            return false;
        }
        if (!hasPolledOnce_) {
            return true;
        }
        return (nowSeconds - lastPollSeconds_) >= kMinPollIntervalSeconds;
    }

    void ingestSample(double nowSeconds, float thermalHeadroom, int32_t platformThermalStatus = 0) noexcept {
        lastPollSeconds_ = nowSeconds;

        if (!hasPolledOnce_) {
            hasPolledOnce_ = true;
            if (std::isnan(thermalHeadroom) || thermalHeadroom <= 0.0f) {
                state_.thermalApiSupported = false;
                state_.lastValidHeadroom = 0.0f;
                recomputeControls();
                return;
            }
        }

        if (std::isnan(thermalHeadroom) || thermalHeadroom < 0.0f) {
            return;
        }

        state_.lastValidHeadroom = thermalHeadroom;

        // Fail-safe immediate escalation; hysteresis-guarded step-down to prevent oscillation
        ThermalTier desired = state_.tier;
        if (thermalHeadroom >= 1.0f || platformThermalStatus >= 3) {
            desired = ThermalTier::Severe;
        } else if (thermalHeadroom >= 0.95f || platformThermalStatus >= 2) {
            if (state_.tier < ThermalTier::Moderate) {
                desired = ThermalTier::Moderate;
            }
        } else if (thermalHeadroom >= 0.85f || platformThermalStatus >= 1) {
            if (state_.tier < ThermalTier::Light) {
                desired = ThermalTier::Light;
            } else if (state_.tier == ThermalTier::Severe && thermalHeadroom < 0.88f && platformThermalStatus < 3) {
                desired = ThermalTier::Moderate;
            }
        } else {
            if (state_.tier == ThermalTier::Severe && thermalHeadroom < 0.88f) {
                desired = ThermalTier::Moderate;
            } else if (state_.tier == ThermalTier::Moderate && thermalHeadroom < 0.82f) {
                desired = ThermalTier::Light;
            } else if (state_.tier == ThermalTier::Light && thermalHeadroom < 0.78f) {
                desired = ThermalTier::Nominal;
            }
        }

        state_.tier = desired;
        recomputeControls();
    }

    [[nodiscard]] const QualityControlState& state() const noexcept { return state_; }

private:
    void recomputeControls() noexcept {
        switch (state_.tier) {
            case ThermalTier::Nominal:
                state_.drsScale = (preferredFps_ == 60U) ? 0.78f : 0.85f; // SGSR 2.0 sweet spot -> 1.5K output
                state_.lodDistanceScale = 1.00f;
                state_.maxDynamicLights = 32U;
                state_.targetFps = preferredFps_;
                state_.allowOptionalRayQuery = true;
                state_.atmosphere = {0.0014f, 0.0f, 900.0f, true, true};
                break;
            case ThermalTier::Light:
                state_.drsScale = (preferredFps_ == 60U) ? 0.72f : 0.78f;
                state_.lodDistanceScale = 0.88f;
                state_.maxDynamicLights = 24U;
                state_.targetFps = preferredFps_;
                state_.allowOptionalRayQuery = false;
                state_.atmosphere = {0.0032f, 0.20f, 620.0f, true, true};
                break;
            case ThermalTier::Moderate:
                state_.drsScale = 0.70f;
                state_.lodDistanceScale = 0.72f;
                state_.maxDynamicLights = 16U;
                state_.targetFps = 30U;
                state_.allowOptionalRayQuery = false;
                state_.atmosphere = {0.0075f, 0.55f, 360.0f, true, true};
                break;
            case ThermalTier::Severe:
                state_.drsScale = 0.62f;
                state_.lodDistanceScale = 0.55f;
                state_.maxDynamicLights = 8U;
                state_.targetFps = 30U;
                state_.allowOptionalRayQuery = false;
                state_.atmosphere = {0.0145f, 0.85f, 210.0f, true, false};
                break;
        }
    }

    uint32_t preferredFps_{30U};
    bool hasPolledOnce_{false};
    double lastPollSeconds_{0.0};
    QualityControlState state_{};
};

} // namespace ryokuen::core
