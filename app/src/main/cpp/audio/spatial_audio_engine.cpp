#include "spatial_audio_engine.hpp"

#include <algorithm>
#include <cmath>

#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

namespace ryokuen::audio {

namespace {

float sanitizeFinite(float v, float lo, float hi, float fallback) noexcept {
    if (!std::isfinite(v)) {
        return fallback;
    }
    return std::clamp(v, lo, hi);
}

math::Vec3 sanitizeVec3(const math::Vec3& v, float maxAbs, const math::Vec3& fallback) noexcept {
    if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) {
        return fallback;
    }
    return {
        std::clamp(v.x, -maxAbs, maxAbs),
        std::clamp(v.y, -maxAbs, maxAbs),
        std::clamp(v.z, -maxAbs, maxAbs)
    };
}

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

int32_t computeDoubleBufferFrames(int32_t framesPerBurst, int32_t capacityFrames) noexcept {
    if (framesPerBurst <= 0 || capacityFrames <= 0) {
        return 0;
    }
    const int32_t minBuf = std::min(framesPerBurst, capacityFrames);
    const int64_t doubled = static_cast<int64_t>(framesPerBurst) * 2LL;
    const int32_t clamped = static_cast<int32_t>(
        std::min<int64_t>(doubled, static_cast<int64_t>(capacityFrames)));
    return std::max(clamped, minBuf);
}

uint32_t selectNearestTrafficAudioEmitters(
    const math::Vec3& listenerPos,
    std::span<const TrafficAudioCandidate> candidates,
    std::array<TrafficAudioEmitter, kMaxTrafficAudioEmitters>& outEmitters,
    float maxRangeMeters) noexcept {
    outEmitters = {};
    const math::Vec3 safeListener = sanitizeVec3(listenerPos, 10000.0f, {0.0f, 0.0f, 0.0f});
    const float maxRange = sanitizeFinite(maxRangeMeters, 1.0f, 500.0f, 75.0f);
    const float maxDistSq = maxRange * maxRange;

    std::array<float, kMaxTrafficAudioEmitters> bestDistSq{};
    bestDistSq.fill(maxDistSq + 1.0f);
    uint32_t count = 0U;

    for (const auto& c : candidates) {
        const float spd = sanitizeFinite(c.speedMs, 0.0f, 80.0f, 0.0f);
        if (c.stoppedAtSignal || spd < 0.4f) {
            continue;
        }
        const math::Vec3 pos = sanitizeVec3(c.position, 10000.0f, {0.0f, 0.0f, 0.0f});
        const math::Vec3 diff = pos - safeListener;
        const float d2 = math::dot(diff, diff);
        if (!std::isfinite(d2) || d2 > maxDistSq) {
            continue;
        }
        const float heading = sanitizeFinite(c.headingRad, -1000.0f, 1000.0f, 0.0f);
        const TrafficAudioEmitter emitter{
            pos,
            {std::sin(heading) * spd, 0.0f, -std::cos(heading) * spd},
            spd,
            1U
        };

        // Zero-allocation insertion into nearest-4 sorted array
        uint32_t insertAt = kMaxTrafficAudioEmitters;
        for (uint32_t k = 0U; k < kMaxTrafficAudioEmitters; ++k) {
            if (d2 < bestDistSq[k]) {
                insertAt = k;
                break;
            }
        }
        if (insertAt < kMaxTrafficAudioEmitters) {
            for (uint32_t s = kMaxTrafficAudioEmitters - 1U; s > insertAt; --s) {
                bestDistSq[s] = bestDistSq[s - 1U];
                outEmitters[s] = outEmitters[s - 1U];
            }
            bestDistSq[insertAt] = d2;
            outEmitters[insertAt] = emitter;
            if (count < kMaxTrafficAudioEmitters) {
                ++count;
            }
        }
    }
    return count;
}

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
    const math::Vec3 lPos = sanitizeVec3(listenerPos, 10000.0f, {0.0f, 0.0f, 0.0f});
    const math::Vec3 lVel = sanitizeVec3(listenerVel, 120.0f, {0.0f, 0.0f, 0.0f});
    const math::Vec3 sPos = sanitizeVec3(sourcePos, 10000.0f, {0.0f, 0.0f, 0.0f});
    const math::Vec3 sVel = sanitizeVec3(sourceVel, 120.0f, {0.0f, 0.0f, 0.0f});
    const math::Vec3 toSource = sPos - lPos;
    const float dist = math::length(toSource);
    if (!std::isfinite(dist) || dist < 1e-3f) return 1.0f;
    const math::Vec3 dir = toSource * (1.0f / dist);
    const float vL = math::dot(lVel, dir);
    const float vS = math::dot(sVel, dir);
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

    // Attempt AAUDIO_SHARING_MODE_EXCLUSIVE (low-latency MMAP bypass) first, falling back cleanly to SHARED (Q104:A)
    AAudioStream* openedStream = nullptr;
    AudioSharingMode actualMode = AudioSharingMode::Uninitialized;
    const AudioStreamOpenResult openOutcome = openAudioStreamWithFallback([&](AudioSharingMode requestedMode) -> bool {
        AAudioStreamBuilder* builder = nullptr;
        if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder) {
            return false;
        }
        const aaudio_sharing_mode_t nativeSharing =
            (requestedMode == AudioSharingMode::Exclusive)
                ? AAUDIO_SHARING_MODE_EXCLUSIVE
                : AAUDIO_SHARING_MODE_SHARED;
        AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setSharingMode(builder, nativeSharing);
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

        // Tune usable buffer size to 2x hardware burst for optimal low-latency glitch resilience (Android Oboe/AAudio guide)
        const int32_t burst = AAudioStream_getFramesPerBurst(stream);
        const int32_t cap = AAudioStream_getBufferCapacityInFrames(stream);
        const int32_t targetBuf = computeDoubleBufferFrames(burst, cap);
        if (targetBuf > 0) {
            AAudioStream_setBufferSizeInFrames(stream, targetBuf);
        }

        if (AAudioStream_requestStart(stream) != AAUDIO_OK) {
            AAudioStream_close(stream);
            return false;
        }
        const aaudio_sharing_mode_t granted = AAudioStream_getSharingMode(stream);
        actualMode = (granted == AAUDIO_SHARING_MODE_EXCLUSIVE)
            ? AudioSharingMode::Exclusive
            : AudioSharingMode::Shared;
        openedStream = stream;
        return true;
    });

    if (!openOutcome.opened || openedStream == nullptr) {
        activeSharingMode_.store(AudioSharingMode::Uninitialized, std::memory_order_release);
        return false;
    }
    aaudioStream_ = openedStream;
    activeSharingMode_.store(actualMode, std::memory_order_release);
#else
    activeSharingMode_.store(AudioSharingMode::Exclusive, std::memory_order_release);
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
    activeSharingMode_.store(AudioSharingMode::Uninitialized, std::memory_order_release);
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

    const SpatialAudioParams rawP = paramBuffers_[activeParamIndex_.load(std::memory_order_acquire)];

    const math::Vec3 listenerPos = sanitizeVec3(rawP.listenerPos, 10000.0f, {0.0f, 1.7f, 0.0f});
    const math::Vec3 rawFwd = sanitizeVec3(rawP.listenerForward, 100.0f, {0.0f, 0.0f, -1.0f});
    const math::Vec3 listenerVel = sanitizeVec3(rawP.listenerVelocity, 120.0f, {0.0f, 0.0f, 0.0f});
    const math::Vec3 beaconPos = sanitizeVec3(rawP.ambientBeaconPos, 10000.0f, {0.0f, 9.0f, -50.0f});
    const math::Vec3 beaconVel = sanitizeVec3(rawP.ambientBeaconVel, 120.0f, {0.0f, 0.0f, 0.0f});

    const float rainWetness = sanitizeFinite(rawP.rainWetness, 0.0f, 1.0f, 0.0f);
    const float engineRpm = sanitizeFinite(rawP.engineRpm, 0.0f, 12000.0f, 0.0f);
    const float vehicleSpeedKmh = sanitizeFinite(rawP.vehicleSpeedKmh, 0.0f, 320.0f, 0.0f);
    const float vehicleLatG = sanitizeFinite(std::fabs(rawP.vehicleLateralG), 0.0f, 4.0f, 0.0f);

    const float rainGain = rainWetness * 0.14f;
    const math::Vec3 horizFwd{rawFwd.x, 0.0f, rawFwd.z};
    const math::Vec3 fwd = (math::dot(horizFwd, horizFwd) > 1e-6f)
        ? math::normalize(horizFwd)
        : math::Vec3{0.0f, 0.0f, -1.0f};
    const math::Vec3 right = math::normalize(math::cross(fwd, {0.0f, 1.0f, 0.0f}));

    // 1. Spatialize urban sodium/expressway ambient hum beacon with ILD pan + Doppler
    const math::Vec3 toBeacon = beaconPos - listenerPos;
    const float beaconDist = std::max(math::length(toBeacon), 1.0f);
    const float beaconAtten = 1.0f / (1.0f + 0.015f * beaconDist * beaconDist);
    const float pan = std::clamp(math::dot(math::normalize(toBeacon), right), -1.0f, 1.0f);
    const float panL = std::sqrt(0.5f * (1.0f - pan));
    const float panR = std::sqrt(0.5f * (1.0f + pan));
    const float doppler = computeDopplerRatio(listenerPos, listenerVel, beaconPos, beaconVel);

    // 2. Precompute per-buffer spatial parameters for up to 4 lock-free NPC traffic Doppler emitters (Q104:A)
    struct ActiveTrafficVoice {
        float freqHz{0.0f};
        float gainL{0.0f};
        float gainR{0.0f};
        float tireRushGain{0.0f};
        bool enabled{false};
    };
    std::array<ActiveTrafficVoice, kMaxTrafficAudioEmitters> trafficVoices{};
    const uint32_t emitterLimit = std::min(rawP.activeTrafficEmitterCount, kMaxTrafficAudioEmitters);
    for (uint32_t e = 0U; e < emitterLimit; ++e) {
        const auto& em = rawP.trafficEmitters[e];
        if (em.active == 0U) continue;
        const math::Vec3 ePos = sanitizeVec3(em.position, 10000.0f, {0.0f, 0.0f, 0.0f});
        const math::Vec3 eVel = sanitizeVec3(em.velocity, 100.0f, {0.0f, 0.0f, 0.0f});
        const float eSpd = sanitizeFinite(em.speedMs, 0.0f, 80.0f, 0.0f);
        if (eSpd < 0.4f) continue;

        const math::Vec3 toCar = ePos - listenerPos;
        const float dist = math::length(toCar);
        if (!std::isfinite(dist) || dist > 80.0f) continue;
        const float safeDist = std::max(dist, 1.5f);
        const float atten = 1.0f / (1.0f + 0.012f * safeDist * safeDist);
        const float ePan = std::clamp(math::dot(toCar * (1.0f / safeDist), right), -1.0f, 1.0f);
        const float ePanL = std::sqrt(0.5f * (1.0f - ePan));
        const float ePanR = std::sqrt(0.5f * (1.0f + ePan));
        const float eDoppler = computeDopplerRatio(listenerPos, listenerVel, ePos, eVel);

        trafficVoices[e].freqHz = std::clamp((56.0f + eSpd * 4.2f) * eDoppler, 32.0f, 360.0f);
        const float amp = atten * std::clamp(eSpd / 16.0f, 0.25f, 1.15f) * 0.085f;
        trafficVoices[e].gainL = amp * ePanL;
        trafficVoices[e].gainR = amp * ePanR;
        trafficVoices[e].tireRushGain = atten * std::clamp(eSpd / 18.0f, 0.0f, 1.0f) * (0.04f + 0.08f * rainWetness);
        trafficVoices[e].enabled = true;
    }

    // 3. Wet-asphalt tire hydroplaning & ABS/drift screech modulation (coupled to VehiclePhysics::cockpit(), Q104:A)
    const float speedNorm = std::clamp(vehicleSpeedKmh / 140.0f, 0.0f, 1.0f);
    const float hydroGain = rawP.inVehicle ? (speedNorm * rainWetness * 0.20f) : 0.0f;
    const float driftIntensity = (rawP.inVehicle && rawP.absOrDriftActive && speedNorm > 0.08f)
        ? (std::clamp(0.45f + vehicleLatG * 0.45f, 0.0f, 1.0f) * (1.0f - rainWetness * 0.35f) * 0.13f)
        : 0.0f;
    const float tireScreechHz = 760.0f + vehicleLatG * 210.0f + speedNorm * 140.0f;

    // 4. 4-Tap prime-spaced stereo early-reflection acoustic zoning (strictly passive/stable feedback, Q104:A)
    float reverbMix = 0.10f;
    float reverbFeedback = 0.18f;
    std::array<size_t, 4> tapDelays{467U, 853U, 1481U, 2113U};
    if (rawP.zone == AcousticZone::UnderpassEcho) {
        reverbMix = 0.36f;
        reverbFeedback = 0.50f;
        tapDelays = {797U, 1511U, 2473U, 3541U}; // 16.6ms..73.8ms concrete slapback
    } else if (rawP.zone == AcousticZone::GarageInterior) {
        reverbMix = 0.28f;
        reverbFeedback = 0.40f;
        tapDelays = {541U, 1063U, 1699U, 2557U}; // 11.3ms..53.3ms steel bay early reflections
    }
    static constexpr std::array<float, 4> kTapWeights{0.40f, 0.28f, 0.20f, 0.12f};

    const float invSr = 1.0f / static_cast<float>(kSampleRate);
    const float engineFreqHz = rawP.inVehicle ? std::clamp(engineRpm / 60.0f * 2.0f, 28.0f, 260.0f) : 0.0f;
    const float beaconFreqHz = 110.0f * doppler;

    // 5. Lock-free one-shot acoustic impulse triggers with strict finite/range boundary guards (Q108:A, Q109:A, Q110:A)
    if (rawP.thunderEventId != lastThunderEventId_) {
        lastThunderEventId_ = rawP.thunderEventId;
        const float tGain = sanitizeFinite(rawP.thunderGain, 0.0f, 1.0f, 0.0f);
        if (tGain > 0.01f) {
            thunderEnv_ = std::max(thunderEnv_, tGain);
            thunderPan_ = sanitizeFinite(rawP.thunderPan, -1.0f, 1.0f, 0.0f);
        }
    }
    if (rawP.impactEventId != lastImpactEventId_) {
        lastImpactEventId_ = rawP.impactEventId;
        const float impGain = sanitizeFinite(rawP.impactIntensity, 0.0f, 1.0f, 0.0f);
        if (impGain > 0.01f) {
            impactEnv_ = std::max(impactEnv_, impGain);
            impactPhase_ = 0.0f;
        }
    }
    if (rawP.footstepEventId != lastFootstepEventId_) {
        lastFootstepEventId_ = rawP.footstepEventId;
        const float stepGain = sanitizeFinite(rawP.footstepIntensity, 0.0f, 1.0f, 0.0f);
        if (stepGain > 0.01f) {
            footstepEnv_ = std::max(footstepEnv_, stepGain);
            footstepPan_ = sanitizeFinite(rawP.footstepPan, -1.0f, 1.0f, 0.0f);
        }
    }
    if (rawP.hornEventId != lastHornEventId_) {
        lastHornEventId_ = rawP.hornEventId;
        const float hGain = sanitizeFinite(rawP.hornGain, 0.0f, 1.0f, 0.0f);
        if (hGain > 0.01f) {
            hornEnv_ = std::max(hornEnv_, hGain);
            hornPan_ = sanitizeFinite(rawP.hornPan, -1.0f, 1.0f, 0.0f);
            hornRemainingSec_ = 0.32f;
        }
    }

    const float thunderPanL = std::sqrt(0.5f * (1.0f - thunderPan_));
    const float thunderPanR = std::sqrt(0.5f * (1.0f + thunderPan_));
    const float footPanL = std::sqrt(0.5f * (1.0f - footstepPan_));
    const float footPanR = std::sqrt(0.5f * (1.0f + footstepPan_));
    const float hornPanL = std::sqrt(0.5f * (1.0f - hornPan_));
    const float hornPanR = std::sqrt(0.5f * (1.0f + hornPan_));
    const float thunderDecay = std::exp(-invSr * 1.45f);  // ~2.2s atmospheric rolling decay
    const float impactDecay = std::exp(-invSr * 14.0f);   // ~180ms chassis thud decay
    const float footstepDecay = std::exp(-invSr * 36.0f); // ~65ms crisp heel + wet splash
    const float hornReleaseDecay = std::exp(-invSr * 24.0f);

    float accumRain = 0.0f;
    float accumRumble = 0.0f;
    float accumEngine = 0.0f;

    for (size_t i = 0; i < numFrames; ++i) {
        // Fast xorshift32 white noise -> pink-ish lowpass rain + bandpass tire hydroplaning texture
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
        const float hum = std::sin(beaconPhase_ * 2.0f * math::kPi) * 0.09f * beaconAtten;
        sampleL += hum * panL;
        sampleR += hum * panR;
        accumRumble += std::fabs(hum);

        // Multi-emitter NPC traffic pass-by Doppler engine & wet tire rush
        for (uint32_t e = 0U; e < emitterLimit; ++e) {
            const auto& tv = trafficVoices[e];
            if (!tv.enabled) continue;
            trafficPhases_[e] = std::fmod(trafficPhases_[e] + tv.freqHz * invSr, 1.0f);
            const float ph = trafficPhases_[e] * 2.0f * math::kPi;
            const float carOsc = 0.65f * std::sin(ph) + 0.35f * std::sin(2.0f * ph);
            const float carL = carOsc * tv.gainL + rainFilterL_ * tv.tireRushGain * (tv.gainL > tv.gainR ? 1.15f : 0.85f);
            const float carR = carOsc * tv.gainR + rainFilterR_ * tv.tireRushGain * (tv.gainR > tv.gainL ? 1.15f : 0.85f);
            sampleL += carL;
            sampleR += carR;
            accumRumble += (std::fabs(carL) + std::fabs(carR)) * 0.5f;
        }

        // Delayed storm thunder sub-bass rolling crackle (Q108:A)
        if (thunderEnv_ > 1e-4f) {
            thunderLpL_ += (wnL - thunderLpL_) * 0.022f;
            thunderLpR_ += (wnR - thunderLpR_) * 0.022f;
            thunderSubPhase_ = std::fmod(thunderSubPhase_ + (38.0f + 16.0f * thunderEnv_) * invSr, 1.0f);
            const float sub = std::sin(thunderSubPhase_ * 2.0f * math::kPi) * 0.32f;
            const float tL = (thunderLpL_ * 1.45f + sub) * thunderEnv_ * 0.42f * thunderPanL;
            const float tR = (thunderLpR_ * 1.45f + sub) * thunderEnv_ * 0.42f * thunderPanR;
            sampleL += tL;
            sampleR += tR;
            accumRumble += (std::fabs(tL) + std::fabs(tR)) * 0.85f;
            thunderEnv_ *= thunderDecay;
            if (thunderEnv_ < 1e-4f) {
                thunderEnv_ = 0.0f;
            }
        }

        // Vehicle collision chassis thud + damped crunch transient (Q109:A)
        if (impactEnv_ > 1e-4f) {
            const float thudHz = 44.0f + 78.0f * impactEnv_;
            impactPhase_ = std::fmod(impactPhase_ + thudHz * invSr, 1.0f);
            const float bodyThud = std::sin(impactPhase_ * 2.0f * math::kPi) * 0.72f;
            const float crunchL = wnL * 0.28f * impactEnv_;
            const float crunchR = wnR * 0.28f * impactEnv_;
            const float impL = (bodyThud + crunchL) * impactEnv_ * 0.46f;
            const float impR = (bodyThud + crunchR) * impactEnv_ * 0.46f;
            sampleL += impL;
            sampleR += impR;
            accumRumble += (std::fabs(impL) + std::fabs(impR)) * 0.90f;
            impactEnv_ *= impactDecay;
            if (impactEnv_ < 1e-4f) {
                impactEnv_ = 0.0f;
            }
        }

        // First-person wet-asphalt footstep splash & heel tap (Q109:A)
        if (footstepEnv_ > 1e-4f) {
            footstepBandL_ += (wnL - footstepBandL_) * 0.34f;
            footstepBandR_ += (wnR - footstepBandR_) * 0.34f;
            footstepHighL_ += (footstepBandL_ - footstepHighL_) * 0.09f;
            footstepHighR_ += (footstepBandR_ - footstepHighR_) * 0.09f;
            const float splashScale = 0.08f + 0.20f * rainWetness;
            const float stepL = (footstepBandL_ - footstepHighL_) * footstepEnv_ * splashScale * footPanL;
            const float stepR = (footstepBandR_ - footstepHighR_) * footstepEnv_ * splashScale * footPanR;
            sampleL += stepL;
            sampleR += stepR;
            accumRain += (std::fabs(stepL) + std::fabs(stepR)) * 0.80f;
            footstepEnv_ *= footstepDecay;
            if (footstepEnv_ < 1e-4f) {
                footstepEnv_ = 0.0f;
            }
        }

        // Dual-tone urban NPC traffic emergency warning horn (410 Hz + 515 Hz brassy harmonic pair, Q113:A)
        if (hornEnv_ > 1e-4f) {
            hornPhaseA_ = std::fmod(hornPhaseA_ + 410.0f * invSr, 1.0f);
            hornPhaseB_ = std::fmod(hornPhaseB_ + 515.0f * invSr, 1.0f);
            const float pA = hornPhaseA_ * 2.0f * math::kPi;
            const float pB = hornPhaseB_ * 2.0f * math::kPi;
            const float toneA = 0.62f * std::sin(pA) + 0.26f * std::sin(2.0f * pA) + 0.12f * std::sin(3.0f * pA);
            const float toneB = 0.62f * std::sin(pB) + 0.26f * std::sin(2.0f * pB) + 0.12f * std::sin(3.0f * pB);
            const float hornSample = (toneA + toneB) * 0.14f * hornEnv_;
            sampleL += hornSample * hornPanL;
            sampleR += hornSample * hornPanR;
            accumEngine += std::fabs(hornSample) * 0.85f;
            if (hornRemainingSec_ > 0.0f) {
                hornRemainingSec_ -= invSr;
            } else {
                hornEnv_ *= hornReleaseDecay;
                if (hornEnv_ < 1e-4f) {
                    hornEnv_ = 0.0f;
                }
            }
        }

        // Procedural multi-harmonic vehicle engine + wet-asphalt tire hydroplaning + ABS/drift screech
        if (rawP.inVehicle) {
            if (engineFreqHz > 1.0f) {
                enginePhase_ = std::fmod(enginePhase_ + engineFreqHz * invSr, 1.0f);
                const float ph = enginePhase_ * 2.0f * math::kPi;
                const float eng = (0.55f * std::sin(ph) + 0.30f * std::sin(2.0f * ph) + 0.15f * std::sin(3.0f * ph)) * 0.14f;
                sampleL += eng;
                sampleR += eng;
                accumEngine += std::fabs(eng);
            }
            if (hydroGain > 1e-4f) {
                // Mid-high bandpass spray noise for wet-road hydroplaning
                hydroLowL_ += (wnL - hydroLowL_) * 0.42f;
                hydroLowR_ += (wnR - hydroLowR_) * 0.42f;
                hydroHighL_ += (hydroLowL_ - hydroHighL_) * 0.08f;
                hydroHighR_ += (hydroLowR_ - hydroHighR_) * 0.08f;
                const float sprayL = (hydroLowL_ - hydroHighL_) * hydroGain;
                const float sprayR = (hydroLowR_ - hydroHighR_) * hydroGain;
                sampleL += sprayL;
                sampleR += sprayR;
                accumRain += (std::fabs(sprayL) + std::fabs(sprayR)) * 0.6f;
            }
            if (driftIntensity > 1e-4f) {
                tireScreechPhase_ = std::fmod(tireScreechPhase_ + tireScreechHz * invSr, 1.0f);
                const float sph = tireScreechPhase_ * 2.0f * math::kPi;
                const float screech = (0.70f * std::sin(sph) + 0.30f * std::sin(1.49f * sph)) * driftIntensity;
                sampleL += screech;
                sampleR += screech;
                accumEngine += std::fabs(screech);
            }
        }

        // 4-tap prime-spaced stereo early-reflection acoustic zone delay network
        float wetL = 0.0f;
        float wetR = 0.0f;
        for (size_t t = 0U; t < 4U; ++t) {
            const size_t readPosL = (delayWriteCursor_ + kDelayBufferFrames - tapDelays[t]) % kDelayBufferFrames;
            const size_t readPosR = (delayWriteCursor_ + kDelayBufferFrames - (tapDelays[t] + 17U)) % kDelayBufferFrames;
            wetL += reverbDelayL_[readPosL] * kTapWeights[t];
            wetR += reverbDelayR_[readPosR] * kTapWeights[t];
        }
        reverbDelayL_[delayWriteCursor_] = std::clamp(sampleL + wetR * reverbFeedback, -1.0f, 1.0f);
        reverbDelayR_[delayWriteCursor_] = std::clamp(sampleR + wetL * reverbFeedback, -1.0f, 1.0f);
        delayWriteCursor_ = (delayWriteCursor_ + 1U) % kDelayBufferFrames;

        // Soft limiter guarantees zero digital clipping (|out| <= 1.0) and zero NaN propagation
        const float outL = std::tanh(sampleL + wetL * reverbMix);
        const float outR = std::tanh(sampleR + wetR * reverbMix);
        interleavedOut[i * 2U] = std::isfinite(outL) ? outL : 0.0f;
        interleavedOut[i * 2U + 1U] = std::isfinite(outR) ? outR : 0.0f;
    }

    // Lock-free publication of normalized [0..1] audio-reactive energies to GPU FrameUniforms
    const float invN = 1.0f / static_cast<float>(numFrames);
    const float rainNorm = std::clamp(accumRain * invN * 9.0f, 0.0f, 1.0f);
    const float zoneRumbleBoost = (rawP.zone == AcousticZone::UnderpassEcho) ? 0.35f : 0.0f;
    const float rumbleNorm = std::clamp(accumRumble * invN * 14.0f + zoneRumbleBoost, 0.0f, 1.0f);
    const float engineNorm = std::clamp(accumEngine * invN * 12.0f, 0.0f, 1.0f);
    rainImpactEnergy_.store(rainNorm, std::memory_order_relaxed);
    lowFreqRumbleEnergy_.store(rumbleNorm, std::memory_order_relaxed);
    engineHarmonicEnergy_.store(engineNorm, std::memory_order_relaxed);
}

} // namespace ryokuen::audio
