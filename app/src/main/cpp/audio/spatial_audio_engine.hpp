#pragma once

#include "../core/math.hpp"
#include "../core/triple_buffer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <type_traits>

namespace ryokuen::audio {

enum class AcousticZone : uint8_t {
    OpenStreet = 0,
    UnderpassEcho = 1,
    GarageInterior = 2
};

enum class AudioSharingMode : uint8_t {
    Uninitialized = 0,
    Shared = 1,
    Exclusive = 2
};

struct TrafficAudioCandidate {
    math::Vec3 position{};
    float speedMs{0.0f};
    float headingRad{0.0f};
    bool stoppedAtSignal{false};
};

struct TrafficAudioEmitter {
    math::Vec3 position{};
    math::Vec3 velocity{};
    float speedMs{0.0f};
    uint32_t active{0U};
};

inline constexpr uint32_t kMaxTrafficAudioEmitters = 4U;

struct SpatialAudioParams {
    math::Vec3 listenerPos{};
    math::Vec3 listenerForward{0.0f, 0.0f, -1.0f};
    math::Vec3 listenerVelocity{};
    float rainWetness{0.8f};
    float engineRpm{0.0f};
    bool inVehicle{false};
    float vehicleSpeedKmh{0.0f};
    float vehicleLateralG{0.0f};
    bool absOrDriftActive{false};
    math::Vec3 ambientBeaconPos{0.0f, 9.0f, -50.0f};
    math::Vec3 ambientBeaconVel{0.0f, 0.0f, 0.0f};
    AcousticZone zone{AcousticZone::OpenStreet};
    uint32_t activeTrafficEmitterCount{0U};
    std::array<TrafficAudioEmitter, kMaxTrafficAudioEmitters> trafficEmitters{};
    // Phase 12 lock-free one-shot acoustic impulses triggered via monotonic event IDs (Q108:A, Q109:A, Q110:A)
    uint32_t thunderEventId{0U};
    float thunderGain{0.0f};      // [0..1]
    float thunderPan{0.0f};       // [-1..1]
    uint32_t impactEventId{0U};
    float impactIntensity{0.0f};  // [0..1]
    uint32_t footstepEventId{0U};
    float footstepIntensity{0.0f}; // [0..1]
    float footstepPan{0.0f};       // [-1..1]
    // Phase 13 lock-free NPC emergency traffic horn impulse (Q113:A)
    uint32_t hornEventId{0U};
    float hornGain{0.0f};          // [0..1]
    float hornPan{0.0f};           // [-1..1]
};
static_assert(std::is_trivially_copyable_v<SpatialAudioParams>,
              "SpatialAudioParams must remain a lock-free trivially copyable POD (Q105:A)");

struct AudioReactiveSnapshot {
    float rainImpactEnergy{0.0f};
    float lowFreqRumbleEnergy{0.0f};
    float engineHarmonicEnergy{0.0f};
};

struct AudioStreamOpenResult {
    bool opened{false};
    AudioSharingMode activeMode{AudioSharingMode::Uninitialized};
    bool fellBackToShared{false};
};

// Pure AAudio EXCLUSIVE->SHARED fallback policy (Q104:A): attempts EXCLUSIVE MMAP path first,
// immediately falling back to SHARED mode if EXCLUSIVE open/start fails on the device HAL.
template <typename TryOpenFn>
[[nodiscard]] AudioStreamOpenResult openAudioStreamWithFallback(TryOpenFn&& tryOpenMode) {
    AudioStreamOpenResult res{};
    if (tryOpenMode(AudioSharingMode::Exclusive)) {
        res.opened = true;
        res.activeMode = AudioSharingMode::Exclusive;
        res.fellBackToShared = false;
        return res;
    }
    if (tryOpenMode(AudioSharingMode::Shared)) {
        res.opened = true;
        res.activeMode = AudioSharingMode::Shared;
        res.fellBackToShared = true;
        return res;
    }
    return res;
}

// Android low-latency double-buffer burst sizing helper (2 * framesPerBurst clamped safely to stream capacity, Q104:A)
[[nodiscard]] int32_t computeDoubleBufferFrames(int32_t framesPerBurst,
                                                int32_t capacityFrames) noexcept;

// Zero-allocation nearest-N moving traffic vehicle emitter selection for pass-by Doppler spatialization (Q104:A, Q105:A)
[[nodiscard]] uint32_t selectNearestTrafficAudioEmitters(
    const math::Vec3& listenerPos,
    std::span<const TrafficAudioCandidate> candidates,
    std::array<TrafficAudioEmitter, kMaxTrafficAudioEmitters>& outEmitters,
    float maxRangeMeters = 75.0f) noexcept;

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
// multi-emitter NPC traffic pass-by Doppler, wet-asphalt tire hydroplaning & ABS/drift screech,
// procedural rain/engine harmonics, and 4-tap prime-spaced stereo early-reflection acoustic zoning).
// Uses Android NDK AAudio EXCLUSIVE->SHARED low-latency callback + error callback hot-plug recovery on Android (minSdk 35+)
// and pauses immediately on background lifecycle events to satisfy Android 17 Background audio hardening.
class SpatialAudioEngine {
public:
    static constexpr uint32_t kSampleRate = 48000U;
    static constexpr size_t kDelayBufferFrames = 4096U; // ~85ms echo/reverb line

    SpatialAudioEngine() noexcept = default;
    ~SpatialAudioEngine();

    SpatialAudioEngine(const SpatialAudioEngine&) = delete;
    SpatialAudioEngine& operator=(const SpatialAudioEngine&) = delete;

    // Starts platform AAudio stream on Android (EXCLUSIVE first, safe SHARED fallback); host tests return true
    bool start();
    void stop();

    // Thread-safe flag invoked ONLY by AAudio error callback (never closes stream on callback thread, Q87:A)
    void notifyStreamDisconnected() noexcept;

    // Polled from native engine tick thread (off audio callback thread) to safely close & reopen disconnected streams
    bool pollRecovery(float dtSeconds);

    void updateListenerParams(const SpatialAudioParams& params) noexcept;

    // Lock-free real-time audio callback renderer (interleaved stereo float32, zero heap allocation)
    void renderStereoFrames(std::span<float> interleavedOut) noexcept;

    [[nodiscard]] bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] AudioSharingMode activeSharingMode() const noexcept {
        return activeSharingMode_.load(std::memory_order_acquire);
    }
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
    // Phase 17 (Q135:A): Wait-free SPSC 3-slot triple-buffer eliminates 2-slot torn-read data races
    // between game thread writes and AAudio RT callback reads regardless of cadence ratio.
    core::TripleBuffer<SpatialAudioParams> paramTripleBuffer_{};
    std::atomic<bool> running_{false};
    std::atomic<bool> streamActiveDesired_{false};
    std::atomic<bool> disconnectFlag_{false};
    std::atomic<AudioSharingMode> activeSharingMode_{AudioSharingMode::Uninitialized};
    std::atomic<float> rainImpactEnergy_{0.0f};
    std::atomic<float> lowFreqRumbleEnergy_{0.0f};
    std::atomic<float> engineHarmonicEnergy_{0.0f};
    AudioReconnectController reconnectController_{};

    // Audio-thread private DSP state (never touched by game thread while running)
    uint32_t noiseState_{0x9E3779B9U};
    float rainFilterL_{0.0f};
    float rainFilterR_{0.0f};
    float hydroLowL_{0.0f};
    float hydroLowR_{0.0f};
    float hydroHighL_{0.0f};
    float hydroHighR_{0.0f};
    float enginePhase_{0.0f};
    float tireScreechPhase_{0.0f};
    float beaconPhase_{0.0f};
    std::array<float, kMaxTrafficAudioEmitters> trafficPhases_{};
    std::array<float, kDelayBufferFrames> reverbDelayL_{};
    std::array<float, kDelayBufferFrames> reverbDelayR_{};
    size_t delayWriteCursor_{0U};

    // Phase 12 audio-thread private impulse synthesis state (Q108:A, Q109:A)
    uint32_t lastThunderEventId_{0U};
    float thunderEnv_{0.0f};
    float thunderPan_{0.0f};
    float thunderLpL_{0.0f};
    float thunderLpR_{0.0f};
    float thunderSubPhase_{0.0f};

    uint32_t lastImpactEventId_{0U};
    float impactEnv_{0.0f};
    float impactPhase_{0.0f};

    uint32_t lastFootstepEventId_{0U};
    float footstepEnv_{0.0f};
    float footstepPan_{0.0f};
    float footstepBandL_{0.0f};
    float footstepBandR_{0.0f};
    float footstepHighL_{0.0f};
    float footstepHighR_{0.0f};

    // Phase 13 audio-thread private dual-tone traffic horn state (Q113:A)
    uint32_t lastHornEventId_{0U};
    float hornEnv_{0.0f};
    float hornPan_{0.0f};
    float hornRemainingSec_{0.0f};
    float hornPhaseA_{0.0f};
    float hornPhaseB_{0.0f};

#ifdef __ANDROID__
    void* aaudioStream_{nullptr};
#endif
};

} // namespace ryokuen::audio
