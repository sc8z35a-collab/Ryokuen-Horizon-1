#pragma once

#include "../core/math.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <span>

namespace ryokuen::audio {

enum class AcousticZone : uint8_t {
    OpenStreet = 0,
    UnderpassEcho = 1,
    GarageInterior = 2
};

struct SpatialAudioParams {
    math::Vec3 listenerPos{};
    math::Vec3 listenerForward{0.0f, 0.0f, -1.0f};
    math::Vec3 listenerVelocity{};
    float rainWetness{0.8f};
    float engineRpm{0.0f};
    bool inVehicle{false};
    math::Vec3 ambientBeaconPos{0.0f, 9.0f, -50.0f};
    math::Vec3 ambientBeaconVel{0.0f, 0.0f, 0.0f};
    AcousticZone zone{AcousticZone::OpenStreet};
};

struct AudioReactiveSnapshot {
    float rainImpactEnergy{0.0f};
    float lowFreqRumbleEnergy{0.0f};
    float engineHarmonicEnergy{0.0f};
};

// Pure bounded exponential-backoff reconnect controller for AAudio device hot-plug recovery (Q87:A).
// Disconnect notifications arrive on the AAudio error callback thread; actual stream stop/close/reopen
// MUST execute strictly off the callback thread (e.g., native engine tick) to avoid NDK deadlock.
class AudioReconnectController {
public:
    static constexpr uint32_t kMaxReconnectAttempts = 8U;
    static constexpr float kInitialCooldownSeconds = 0.25f;
    static constexpr float kMaxCooldownSeconds = 2.0f;

    void notifyDisconnect() noexcept {
        disconnectPending_ = true;
        ++disconnectCount_;
        if (cooldownRemaining_ <= 0.0f && attemptsRemaining_ > 0U) {
            cooldownRemaining_ = kInitialCooldownSeconds;
        }
    }

    void resetOnHealthy() noexcept {
        disconnectPending_ = false;
        attemptsRemaining_ = kMaxReconnectAttempts;
        attemptIndex_ = 0U;
        cooldownRemaining_ = 0.0f;
        exhausted_ = false;
    }

    void clearPendingOnExplicitStop() noexcept {
        disconnectPending_ = false;
        cooldownRemaining_ = 0.0f;
    }

    // Advances recovery timer by dtSeconds. Returns true iff the caller should attempt stream reopen now.
    [[nodiscard]] bool shouldAttemptReconnect(float dtSeconds) noexcept {
        if (!disconnectPending_ || exhausted_ || attemptsRemaining_ == 0U) {
            return false;
        }
        const float dt = (dtSeconds > 0.0f && dtSeconds < 1.0f) ? dtSeconds : 0.016f;
        cooldownRemaining_ -= dt;
        if (cooldownRemaining_ > 0.0f) {
            return false;
        }
        return true;
    }

    void recordReconnectResult(bool succeeded) noexcept {
        if (succeeded) {
            ++successfulRecoveries_;
            resetOnHealthy();
            return;
        }
        ++attemptIndex_;
        if (attemptsRemaining_ > 0U) {
            --attemptsRemaining_;
        }
        if (attemptsRemaining_ == 0U) {
            exhausted_ = true;
            disconnectPending_ = false;
            cooldownRemaining_ = 0.0f;
        } else {
            const float shift = static_cast<float>(1U << (attemptIndex_ > 3U ? 3U : attemptIndex_));
            const float nextCooldown = kInitialCooldownSeconds * shift;
            cooldownRemaining_ = (nextCooldown < kMaxCooldownSeconds) ? nextCooldown : kMaxCooldownSeconds;
        }
    }

    [[nodiscard]] bool isDisconnectPending() const noexcept { return disconnectPending_; }
    [[nodiscard]] bool isExhausted() const noexcept { return exhausted_; }
    [[nodiscard]] uint32_t disconnectCount() const noexcept { return disconnectCount_; }
    [[nodiscard]] uint32_t successfulRecoveries() const noexcept { return successfulRecoveries_; }
    [[nodiscard]] uint32_t attemptsRemaining() const noexcept { return attemptsRemaining_; }

private:
    bool disconnectPending_{false};
    bool exhausted_{false};
    uint32_t attemptsRemaining_{kMaxReconnectAttempts};
    uint32_t attemptIndex_{0U};
    uint32_t disconnectCount_{0U};
    uint32_t successfulRecoveries_{0U};
    float cooldownRemaining_{0.0f};
};

// Lock-free procedural 3D spatial audio mixer (stereo ILD panning, inverse-square attenuation,
// Doppler pitch shift, procedural rain/engine harmonics, and acoustic zone delay-line reverb).
// Uses Android NDK AAudio low-latency callback + error callback hot-plug recovery on Android (minSdk 35+)
// and pauses immediately on background lifecycle events to satisfy Android 17 Background audio hardening.
class SpatialAudioEngine {
public:
    static constexpr uint32_t kSampleRate = 48000U;
    static constexpr size_t kDelayBufferFrames = 4096U; // ~85ms echo/reverb line

    SpatialAudioEngine() noexcept = default;
    ~SpatialAudioEngine();

    SpatialAudioEngine(const SpatialAudioEngine&) = delete;
    SpatialAudioEngine& operator=(const SpatialAudioEngine&) = delete;

    // Starts platform AAudio stream on Android; no-op returning true on host unit tests
    bool start();
    void stop();

    // Thread-safe flag invoked ONLY by AAudio error callback (never closes stream on callback thread, Q87:A)
    void notifyStreamDisconnected() noexcept;

    // Polled from native engine tick thread (off audio callback thread) to safely close & reopen disconnected streams
    bool pollRecovery(float dtSeconds);

    void updateListenerParams(const SpatialAudioParams& params) noexcept;

    // Lock-free real-time audio callback renderer (interleaved stereo float32)
    void renderStereoFrames(std::span<float> interleavedOut) noexcept;

    [[nodiscard]] bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] uint32_t reconnectRecoveryCount() const noexcept { return reconnectController_.successfulRecoveries(); }
    [[nodiscard]] uint32_t disconnectEventCount() const noexcept { return reconnectController_.disconnectCount(); }

    // Lock-free readout of smoothed acoustic transients for GPU FrameUniforms::audioReactiveParams
    [[nodiscard]] AudioReactiveSnapshot latestReactiveSnapshot() const noexcept {
        return {
            rainImpactEnergy_.load(std::memory_order_relaxed),
            lowFreqRumbleEnergy_.load(std::memory_order_relaxed),
            engineHarmonicEnergy_.load(std::memory_order_relaxed)
        };
    }

    // Pure helper exposed for unit testing Doppler ratio bounds
    static float computeDopplerRatio(const math::Vec3& listenerPos,
                                     const math::Vec3& listenerVel,
                                     const math::Vec3& sourcePos,
                                     const math::Vec3& sourceVel) noexcept;

private:
    // Lock-free double-buffered parameter exchange (game thread writes inactive slot, audio thread reads active)
    std::array<SpatialAudioParams, 2> paramBuffers_{};
    std::atomic<uint32_t> activeParamIndex_{0U};
    std::atomic<bool> running_{false};
    std::atomic<bool> streamActiveDesired_{false};
    std::atomic<bool> disconnectFlag_{false};
    std::atomic<float> rainImpactEnergy_{0.0f};
    std::atomic<float> lowFreqRumbleEnergy_{0.0f};
    std::atomic<float> engineHarmonicEnergy_{0.0f};
    AudioReconnectController reconnectController_{};

    // Audio-thread private DSP state (never touched by game thread while running)
    uint32_t noiseState_{0x9E3779B9U};
    float rainFilterL_{0.0f};
    float rainFilterR_{0.0f};
    float enginePhase_{0.0f};
    float beaconPhase_{0.0f};
    std::array<float, kDelayBufferFrames> reverbDelayL_{};
    std::array<float, kDelayBufferFrames> reverbDelayR_{};
    size_t delayWriteCursor_{0U};

#ifdef __ANDROID__
    void* aaudioStream_{nullptr};
#endif
};

} // namespace ryokuen::audio
