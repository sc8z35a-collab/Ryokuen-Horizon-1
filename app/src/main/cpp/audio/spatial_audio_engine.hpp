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

// Lock-free procedural 3D spatial audio mixer (stereo ILD panning, inverse-square attenuation,
// Doppler pitch shift, procedural rain/engine harmonics, and acoustic zone delay-line reverb).
// Uses Android NDK AAudio low-latency callback on Android (minSdk 35+) and pauses immediately
// on background lifecycle events to satisfy Android 17 Background audio hardening.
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

    void updateListenerParams(const SpatialAudioParams& params) noexcept;

    // Lock-free real-time audio callback renderer (interleaved stereo float32)
    void renderStereoFrames(std::span<float> interleavedOut) noexcept;

    [[nodiscard]] bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }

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
    std::atomic<float> rainImpactEnergy_{0.0f};
    std::atomic<float> lowFreqRumbleEnergy_{0.0f};
    std::atomic<float> engineHarmonicEnergy_{0.0f};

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
