#include "spatial_audio_engine.hpp"

#include <algorithm>
#include <cmath>

#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

namespace ryokuen::audio {

namespace {

#ifdef __ANDROID__
aaudio_data_callback_result_t ryokuenAudioCallback(AAudioStream* /*stream*/,
                                                   void* userData,
                                                   void* audioData,
                                                   int32_t numFrames) {
    auto* engine = static_cast<SpatialAudioEngine*>(userData);
    if (!engine || !audioData || numFrames <= 0) {
        return AAUDIO_CALLBACK_RESULT_STOP;
    }
    auto* out = static_cast<float*>(audioData);
    engine->renderStereoFrames(std::span<float>(out, static_cast<size_t>(numFrames) * 2U));
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

// Android NDK AAudio error callback (Q87:A):
// MUST NOT call AAudioStream_requestStop/AAudioStream_close on this callback thread (causes deadlock).
// Sets an atomic flag handled off-callback by SpatialAudioEngine::pollRecovery() on the engine tick thread.
void ryokuenAudioErrorCallback(AAudioStream* /*stream*/,
                               void* userData,
                               aaudio_result_t /*error*/) {
    auto* engine = static_cast<SpatialAudioEngine*>(userData);
    if (engine != nullptr) {
        engine->notifyStreamDisconnected();
    }
}
#endif

} // namespace

SpatialAudioEngine::~SpatialAudioEngine() {
    stop();
}

void SpatialAudioEngine::updateListenerParams(const SpatialAudioParams& params) noexcept {
    const uint32_t cur = activeParamIndex_.load(std::memory_order_relaxed);
    const uint32_t next = 1U - cur;
    paramBuffers_[next] = params;
    activeParamIndex_.store(next, std::memory_order_release);
}

float SpatialAudioEngine::computeDopplerRatio(const math::Vec3& listenerPos,
                                              const math::Vec3& listenerVel,
                                              const math::Vec3& sourcePos,
                                              const math::Vec3& sourceVel) noexcept {
    constexpr float kSpeedOfSound = 343.0f;
    const math::Vec3 toSource = sourcePos - listenerPos;
    const float dist = math::length(toSource);
    if (dist < 1e-3f) return 1.0f;
    const math::Vec3 dir = toSource * (1.0f / dist);
    const float vL = math::dot(listenerVel, dir);
    const float vS = math::dot(sourceVel, dir);
    const float denom = std::max(kSpeedOfSound + vS, 40.0f);
    return std::clamp((kSpeedOfSound + vL) / denom, 0.5f, 2.0f);
}

void SpatialAudioEngine::notifyStreamDisconnected() noexcept {
    running_.store(false, std::memory_order_release);
    disconnectFlag_.store(true, std::memory_order_release);
}

bool SpatialAudioEngine::start() {
    streamActiveDesired_.store(true, std::memory_order_release);
    disconnectFlag_.store(false, std::memory_order_release);
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
#ifdef __ANDROID__
    if (aaudioStream_ != nullptr) {
        auto* stale = static_cast<AAudioStream*>(aaudioStream_);
        AAudioStream_requestStop(stale);
        AAudioStream_close(stale);
        aaudioStream_ = nullptr;
    }
    AAudioStreamBuilder* builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder) {
        return false;
    }
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(kSampleRate));
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setDataCallback(builder, ryokuenAudioCallback, this);
    AAudioStreamBuilder_setErrorCallback(builder, ryokuenAudioErrorCallback, this);

    AAudioStream* stream = nullptr;
    const aaudio_result_t openRes = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (openRes != AAUDIO_OK || !stream) {
        return false;
    }
    if (AAudioStream_requestStart(stream) != AAUDIO_OK) {
        AAudioStream_close(stream);
        return false;
    }
    aaudioStream_ = stream;
#endif
    reconnectController_.resetOnHealthy();
    running_.store(true, std::memory_order_release);
    return true;
}

void SpatialAudioEngine::stop() {
    streamActiveDesired_.store(false, std::memory_order_release);
    disconnectFlag_.store(false, std::memory_order_release);
    reconnectController_.clearPendingOnExplicitStop();
    running_.store(false, std::memory_order_release);
#ifdef __ANDROID__
    if (aaudioStream_ != nullptr) {
        auto* stream = static_cast<AAudioStream*>(aaudioStream_);
        AAudioStream_requestStop(stream);
        AAudioStream_close(stream);
        aaudioStream_ = nullptr;
    }
#endif
}

bool SpatialAudioEngine::pollRecovery(float dtSeconds) {
    if (!streamActiveDesired_.load(std::memory_order_acquire)) {
        disconnectFlag_.store(false, std::memory_order_release);
        return false;
    }
    if (disconnectFlag_.exchange(false, std::memory_order_acq_rel)) {
        reconnectController_.notifyDisconnect();
#ifdef __ANDROID__
        // Safe off-callback stream teardown immediately upon observing disconnect
        if (aaudioStream_ != nullptr) {
            auto* deadStream = static_cast<AAudioStream*>(aaudioStream_);
            AAudioStream_requestStop(deadStream);
            AAudioStream_close(deadStream);
            aaudioStream_ = nullptr;
        }
#endif
    }
    if (!reconnectController_.shouldAttemptReconnect(dtSeconds)) {
        return false;
    }
    const bool reopened = start();
    reconnectController_.recordReconnectResult(reopened);
    return reopened;
}

void SpatialAudioEngine::renderStereoFrames(std::span<float> interleavedOut) noexcept {
    const size_t numFrames = interleavedOut.size() / 2U;
    if (numFrames == 0U) return;

    const SpatialAudioParams p = paramBuffers_[activeParamIndex_.load(std::memory_order_acquire)];

    const float rainGain = std::clamp(p.rainWetness, 0.0f, 1.0f) * 0.14f;
    const math::Vec3 fwd = math::normalize({p.listenerForward.x, 0.0f, p.listenerForward.z});
    const math::Vec3 right = math::normalize(math::cross(fwd, {0.0f, 1.0f, 0.0f}));

    // Spatialize urban sodium/expressway ambient hum beacon with ILD pan + Doppler
    const math::Vec3 toBeacon = p.ambientBeaconPos - p.listenerPos;
    const float beaconDist = std::max(math::length(toBeacon), 1.0f);
    const float beaconAtten = 1.0f / (1.0f + 0.015f * beaconDist * beaconDist);
    const float pan = std::clamp(math::dot(math::normalize(toBeacon), right), -1.0f, 1.0f);
    const float panL = std::sqrt(0.5f * (1.0f - pan));
    const float panR = std::sqrt(0.5f * (1.0f + pan));
    const float doppler = computeDopplerRatio(p.listenerPos, p.listenerVelocity,
                                              p.ambientBeaconPos, p.ambientBeaconVel);

    // Acoustic zone feedback reverb parameters (underpass echo vs garage interior vs open street)
    float reverbMix = 0.08f;
    float reverbFeedback = 0.25f;
    size_t tapDelayFrames = 960U; // 20ms
    if (p.zone == AcousticZone::UnderpassEcho) {
        reverbMix = 0.34f;
        reverbFeedback = 0.56f;
        tapDelayFrames = 2640U; // 55ms concrete slapback
    } else if (p.zone == AcousticZone::GarageInterior) {
        reverbMix = 0.26f;
        reverbFeedback = 0.44f;
        tapDelayFrames = 1440U; // 30ms steel bay resonance
    }

    const float invSr = 1.0f / static_cast<float>(kSampleRate);
    const float engineFreqHz = p.inVehicle ? std::clamp(p.engineRpm / 60.0f * 2.0f, 28.0f, 260.0f) : 0.0f;
    const float beaconFreqHz = 110.0f * doppler;

    float accumRain = 0.0f;
    float accumRumble = 0.0f;
    float accumEngine = 0.0f;

    for (size_t i = 0; i < numFrames; ++i) {
        // Fast xorshift32 white noise -> pink-ish lowpass rain texture
        uint32_t x = noiseState_;
        x ^= x << 13U; x ^= x >> 17U; x ^= x << 5U;
        noiseState_ = x;
        const float wnL = (static_cast<float>(x & 0xFFFFU) / 32768.0f) - 1.0f;
        const float wnR = (static_cast<float>((x >> 16U) & 0xFFFFU) / 32768.0f) - 1.0f;
        rainFilterL_ += (wnL - rainFilterL_) * 0.16f;
        rainFilterR_ += (wnR - rainFilterR_) * 0.16f;

        const float rainL = rainFilterL_ * rainGain;
        const float rainR = rainFilterR_ * rainGain;
        float sampleL = rainL;
        float sampleR = rainR;
        accumRain += std::fabs(rainL) + std::fabs(rainR);

        // Spatialized city transformer/highway hum with Doppler shift
        beaconPhase_ = std::fmod(beaconPhase_ + beaconFreqHz * invSr, 1.0f);
        const float hum = std::sin(beaconPhase_ * 2.0f * math::kPi) * 0.10f * beaconAtten;
        sampleL += hum * panL;
        sampleR += hum * panR;
        accumRumble += std::fabs(hum);

        // Procedural multi-harmonic vehicle engine synthesis when driving
        if (p.inVehicle && engineFreqHz > 1.0f) {
            enginePhase_ = std::fmod(enginePhase_ + engineFreqHz * invSr, 1.0f);
            const float ph = enginePhase_ * 2.0f * math::kPi;
            const float eng = (0.55f * std::sin(ph) + 0.30f * std::sin(2.0f * ph) + 0.15f * std::sin(3.0f * ph)) * 0.14f;
            sampleL += eng;
            sampleR += eng;
            accumEngine += std::fabs(eng);
        }

        // Acoustic zone delay-line reverb
        const size_t readPos = (delayWriteCursor_ + kDelayBufferFrames - tapDelayFrames) % kDelayBufferFrames;
        const float wetL = reverbDelayL_[readPos];
        const float wetR = reverbDelayR_[readPos];
        reverbDelayL_[delayWriteCursor_] = std::clamp(sampleL + wetR * reverbFeedback, -1.0f, 1.0f);
        reverbDelayR_[delayWriteCursor_] = std::clamp(sampleR + wetL * reverbFeedback, -1.0f, 1.0f);
        delayWriteCursor_ = (delayWriteCursor_ + 1U) % kDelayBufferFrames;

        // Soft limiter to guarantee zero digital clipping or NaN propagation
        const float outL = std::tanh(sampleL + wetL * reverbMix);
        const float outR = std::tanh(sampleR + wetR * reverbMix);
        interleavedOut[i * 2U] = outL;
        interleavedOut[i * 2U + 1U] = outR;
    }

    // Lock-free publication of normalized [0..1] audio-reactive energies to GPU FrameUniforms
    const float invN = 1.0f / static_cast<float>(numFrames);
    const float rainNorm = std::clamp(accumRain * invN * 9.0f, 0.0f, 1.0f);
    const float zoneRumbleBoost = (p.zone == AcousticZone::UnderpassEcho) ? 0.35f : 0.0f;
    const float rumbleNorm = std::clamp(accumRumble * invN * 14.0f + zoneRumbleBoost, 0.0f, 1.0f);
    const float engineNorm = std::clamp(accumEngine * invN * 12.0f, 0.0f, 1.0f);
    rainImpactEnergy_.store(rainNorm, std::memory_order_relaxed);
    lowFreqRumbleEnergy_.store(rumbleNorm, std::memory_order_relaxed);
    engineHarmonicEnergy_.store(engineNorm, std::memory_order_relaxed);
}

} // namespace ryokuen::audio
