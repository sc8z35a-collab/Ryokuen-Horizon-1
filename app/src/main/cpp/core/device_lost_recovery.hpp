#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace ryokuen::core {

// Phase 15 (Q124:A): Bounded exponential-backoff VK_ERROR_DEVICE_LOST recovery controller.
// Prevents 60 Hz vkCreateDevice spin-loops on wedged GPUs by enforcing a hard 3-attempt cap
// with 0.5s -> 1.5s -> 4.0s cooldowns before entering permanent safe-halt.
class DeviceLostRecoveryController {
public:
    static constexpr uint32_t kMaxRecoveryAttempts = 3U;
    static constexpr std::array<double, kMaxRecoveryAttempts> kBackoffSeconds{0.5, 1.5, 4.0};

    DeviceLostRecoveryController() noexcept = default;

    void reset() noexcept {
        attempts_ = 0U;
        successfulRecoveries_ = 0U;
        recoveryPending_ = false;
        permanentlyHalted_ = false;
        nextAttemptTimeSec_ = 0.0;
    }

    void notifyDeviceLost(double nowSeconds) noexcept {
        const double safeNow = sanitizeTime(nowSeconds);
        if (permanentlyHalted_) {
            return;
        }
        if (attempts_ >= kMaxRecoveryAttempts) {
            recoveryPending_ = false;
            permanentlyHalted_ = true;
            return;
        }
        if (!recoveryPending_) {
            recoveryPending_ = true;
            nextAttemptTimeSec_ = safeNow + kBackoffSeconds[attempts_];
        }
    }

    [[nodiscard]] bool shouldAttemptRecovery(double nowSeconds) const noexcept {
        if (!recoveryPending_ || permanentlyHalted_ || attempts_ >= kMaxRecoveryAttempts) {
            return false;
        }
        const double safeNow = sanitizeTime(nowSeconds);
        return safeNow >= nextAttemptTimeSec_;
    }

    void recordAttemptResult(bool succeeded, double nowSeconds) noexcept {
        const double safeNow = sanitizeTime(nowSeconds);
        if (attempts_ < kMaxRecoveryAttempts) {
            ++attempts_;
        }
        if (succeeded) {
            ++successfulRecoveries_;
            recoveryPending_ = false;
            nextAttemptTimeSec_ = 0.0;
            return;
        }
        if (attempts_ >= kMaxRecoveryAttempts) {
            recoveryPending_ = false;
            permanentlyHalted_ = true;
        } else {
            recoveryPending_ = true;
            nextAttemptTimeSec_ = safeNow + kBackoffSeconds[attempts_];
        }
    }

    [[nodiscard]] uint32_t attempts() const noexcept { return attempts_; }
    [[nodiscard]] uint32_t successfulRecoveries() const noexcept { return successfulRecoveries_; }
    [[nodiscard]] bool isRecoveryPending() const noexcept { return recoveryPending_; }
    [[nodiscard]] bool isPermanentlyHalted() const noexcept { return permanentlyHalted_; }
    [[nodiscard]] double nextRetryRemainingSeconds(double nowSeconds) const noexcept {
        if (!recoveryPending_ || permanentlyHalted_) {
            return 0.0;
        }
        const double safeNow = sanitizeTime(nowSeconds);
        return std::max(0.0, nextAttemptTimeSec_ - safeNow);
    }

private:
    static double sanitizeTime(double t) noexcept {
        return (std::isfinite(t) && t >= 0.0) ? t : 0.0;
    }

    uint32_t attempts_{0U};
    uint32_t successfulRecoveries_{0U};
    bool recoveryPending_{false};
    bool permanentlyHalted_{false};
    double nextAttemptTimeSec_{0.0};
};

} // namespace ryokuen::core
