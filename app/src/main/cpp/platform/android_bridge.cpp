#include "../audio/spatial_audio_engine.hpp"
#include "../core/device_lost_recovery.hpp"
#include "../core/ecs.hpp"
#include "../core/memory_budget.hpp"
#include "../core/render_graph_governor.hpp"
#include "../core/save_format.hpp"
#include "../core/telemetry.hpp"
#include "../core/thermal_governor.hpp"
#include "../gameplay/mission_director.hpp"
#include "../graphics/vulkan_renderer.hpp"
#include "../world/city_generator.hpp"
#include "../world/crowd_traffic_ai.hpp"
#include "../world/dynamic_entities.hpp"
#include "../world/first_person_controller.hpp"
#include "../world/vehicle_physics.hpp"
#include "../world/world_streamer.hpp"

#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/performance_hint.h>
#include <android/thermal.h>
#include <jni.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

struct EngineInstance {
    std::mutex mutex;
    std::unique_ptr<ryokuen::core::MemoryBudgetManager> memoryBudget;
    ryokuen::core::ThermalGovernor thermalGovernor{30U};
    ryokuen::core::RenderGraphGovernor rgGovernor{};
    ryokuen::core::DeviceLostRecoveryController deviceLostRecovery{};
    ryokuen::core::FrameTelemetry telemetry{};
    ryokuen::ecs::Registry ecsRegistry{};
    ryokuen::world::CityMeshData cityData{};
    ryokuen::world::WorldStreamer worldStreamer{20290417U};
    ryokuen::world::DynamicRigAssets dynamicRigs{};
    ryokuen::world::DynamicEntitySceneSync dynamicScene{};
    ryokuen::world::FirstPersonController player{};
    ryokuen::world::VehiclePhysics vehicle{};
    ryokuen::world::CrowdTrafficSimulation crowdAi{};
    ryokuen::gameplay::MissionDirector missionDirector{};
    ryokuen::audio::SpatialAudioEngine spatialAudio{};
    ryokuen::graphics::StormLightningScheduler lightningScheduler{};
    ryokuen::world::PlayerInputState pendingInput{};
    ryokuen::graphics::VulkanTbdrRenderer renderer{};

    AAssetManager* assetManager{nullptr};
    ANativeWindow* nativeWindow{nullptr};
    AThermalManager* thermalManager{nullptr};
    APerformanceHintManager* perfHintManager{nullptr};
    APerformanceHintSession* perfHintSession{nullptr};
    AWorkDuration* workDuration{nullptr};
    std::string cacheDir;

    std::chrono::steady_clock::time_point startTime{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point lastFrameTime{std::chrono::steady_clock::now()};
    uint32_t frameCounter{0U};
    uint32_t appliedWindowFps{0U};
    uint32_t appliedAdpfTargetFps{0U};
    uint64_t saveGeneration{1ULL};
    uint32_t tamperRecoveryCount{0U};
    uint32_t lastVehicleGear{1U};
    uint32_t thunderEventId{0U};
    float latchedThunderGain{0.0f};
    float latchedThunderPan{0.0f};
    uint32_t impactEventId{0U};
    float latchedImpactIntensity{0.0f};
    uint32_t footstepEventId{0U};
    float latchedFootstepIntensity{0.0f};
    float latchedFootstepPan{0.0f};
    uint32_t hornEventId{0U};
    float latchedHornGain{0.0f};
    float latchedHornPan{0.0f};
    float lastFrameCpuMs{16.6f};
    float smoothedFogDensity{0.0042f};
    float smoothedRainWetness{0.82f};
    uint64_t cachedColliderWorldRevision{UINT64_MAX};
    std::vector<ryokuen::world::AabbCollider> activeColliders;
    std::vector<ryokuen::world::AabbCollider> streamedCollidersScratch;

    ~EngineInstance() {
        spatialAudio.stop();
        renderer.shutdown();
        if (workDuration != nullptr) {
            AWorkDuration_release(workDuration);
            workDuration = nullptr;
        }
        if (perfHintSession != nullptr) {
            APerformanceHint_closeSession(perfHintSession);
            perfHintSession = nullptr;
        }
        if (nativeWindow != nullptr) {
            ANativeWindow_release(nativeWindow);
            nativeWindow = nullptr;
        }
        if (thermalManager != nullptr) {
            AThermal_releaseManager(thermalManager);
            thermalManager = nullptr;
        }
    }
};

EngineInstance* fromHandle(jlong handle) noexcept {
    return reinterpret_cast<EngineInstance*>(handle);
}

ryokuen::audio::AcousticZone classifyAcousticZone(const ryokuen::math::Vec3& pos) noexcept {
    if (pos.x < -16.5f && pos.x > -32.5f && pos.z > 12.0f && pos.z < 28.0f) {
        return ryokuen::audio::AcousticZone::GarageInterior;
    }
    if (std::fabs(pos.z + 55.0f) < 10.0f && pos.y < 11.0f) {
        return ryokuen::audio::AcousticZone::UnderpassEcho;
    }
    return ryokuen::audio::AcousticZone::OpenStreet;
}

} // namespace

extern "C" {

JNIEXPORT jlong JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeCreate(JNIEnv* env, jobject /*thiz*/,
                                                   jobject jAssetManager,
                                                   jstring jCacheDir,
                                                   jlong totalDeviceRamBytes) {
    auto engine = std::make_unique<EngineInstance>();
    engine->assetManager = AAssetManager_fromJava(env, jAssetManager);

    if (jCacheDir != nullptr) {
        const char* chars = env->GetStringUTFChars(jCacheDir, nullptr);
        if (chars != nullptr) {
            engine->cacheDir = chars;
            env->ReleaseStringUTFChars(jCacheDir, chars);
        }
    }

    constexpr uint64_t kMinRamBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kMaxRamBytes = 64ULL * 1024ULL * 1024ULL * 1024ULL;
    const uint64_t ramBytes = (totalDeviceRamBytes > 0)
                                  ? std::clamp(static_cast<uint64_t>(totalDeviceRamBytes), kMinRamBytes, kMaxRamBytes)
                                  : (12ULL * 1024ULL * 1024ULL * 1024ULL);
    engine->memoryBudget = std::make_unique<ryokuen::core::MemoryBudgetManager>(ramBytes);
    engine->thermalManager = AThermal_acquireManager();

    // ADPF Performance Hint Manager + AWorkDuration CPU/GPU session (Q56:A)
    engine->perfHintManager = APerformanceHint_getManager();
    if (engine->perfHintManager != nullptr) {
        const int32_t tid = static_cast<int32_t>(gettid());
        engine->perfHintSession = APerformanceHint_createSession(
            engine->perfHintManager, &tid, 1U, 33333333LL);
        engine->appliedAdpfTargetFps = 30U;
        engine->workDuration = AWorkDuration_create();
    }

    engine->cityData = ryokuen::world::generateRyokuenVerticalSlice(20290417U);
    engine->dynamicRigs = ryokuen::world::generateDynamicRigAssets();
    engine->worldStreamer.update(engine->player.footPosition(), 3U);
    engine->memoryBudget->tryAllocate(ryokuen::core::MemoryCategory::GameplayEcs,
                                      engine->cityData.approximateByteSize());
    engine->memoryBudget->tryAllocate(ryokuen::core::MemoryCategory::StreamingCache,
                                      engine->worldStreamer.totalResidentBytes());
    engine->crowdAi.initialize(36U, 8U);
    engine->vehicle.reset({-19.5f, 0.0f, 20.0f}, 0.0f);

    const auto playerEnt = engine->ecsRegistry.create();
    engine->ecsRegistry.emplace<ryokuen::math::Vec3>(playerEnt, engine->player.footPosition());

    return reinterpret_cast<jlong>(engine.release());
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeDestroy(JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    delete fromHandle(handle);
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeSetAudioActive(JNIEnv* /*env*/, jobject /*thiz*/,
                                                           jlong handle, jboolean active) {
    auto* engine = fromHandle(handle);
    if (!engine) return;
    std::scoped_lock lock(engine->mutex);
    if (active == JNI_TRUE) {
        engine->spatialAudio.start();
    } else {
        engine->spatialAudio.stop();
    }
}

JNIEXPORT jboolean JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeSetSurface(JNIEnv* env, jobject /*thiz*/,
                                                       jlong handle, jobject surface) {
    auto* engine = fromHandle(handle);
    if (!engine) return JNI_FALSE;
    std::scoped_lock lock(engine->mutex);

    engine->renderer.shutdown();
    engine->appliedWindowFps = 0U;
    if (engine->nativeWindow != nullptr) {
        ANativeWindow_release(engine->nativeWindow);
        engine->nativeWindow = nullptr;
    }
    if (surface == nullptr) return JNI_TRUE;

    engine->nativeWindow = ANativeWindow_fromSurface(env, surface);
    if (engine->nativeWindow == nullptr) return JNI_FALSE;

    const uint32_t targetFps = engine->thermalGovernor.state().targetFps;
    ANativeWindow_setFrameRate(engine->nativeWindow,
                               static_cast<float>(targetFps),
                               ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
    engine->appliedWindowFps = targetFps;

    const bool ok = engine->renderer.initialize(engine->nativeWindow,
                                                engine->assetManager,
                                                engine->cacheDir,
                                                engine->cityData,
                                                engine->dynamicRigs,
                                                *engine->memoryBudget);
    if (ok) {
        engine->deviceLostRecovery.reset();
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeResize(JNIEnv* /*env*/, jobject /*thiz*/,
                                                   jlong handle, jint width, jint height) {
    auto* engine = fromHandle(handle);
    if (!engine || width <= 0 || height <= 0) return;
    std::scoped_lock lock(engine->mutex);
    engine->renderer.resize(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeSetInput(JNIEnv* /*env*/, jobject /*thiz*/,
                                                     jlong handle,
                                                     jfloat moveForward, jfloat moveRight,
                                                     jfloat lookDeltaYaw, jfloat lookDeltaPitch,
                                                     jfloat gyroYawRate, jfloat gyroPitchRate,
                                                     jboolean sprint, jboolean crouch,
                                                     jboolean toggleVehicle, jboolean cycleWeather,
                                                     jboolean advanceTimeFast) {
    auto* engine = fromHandle(handle);
    if (!engine) return;
    // Phase 15 (Q125:A): Enforce C++ JNI trust-boundary finite/range sanitization
    ryokuen::world::PlayerInputState rawIn{};
    rawIn.moveForward = moveForward;
    rawIn.moveRight = moveRight;
    rawIn.lookDeltaYaw = lookDeltaYaw;
    rawIn.lookDeltaPitch = lookDeltaPitch;
    rawIn.gyroYawRate = gyroYawRate;
    rawIn.gyroPitchRate = gyroPitchRate;
    rawIn.sprint = (sprint == JNI_TRUE);
    rawIn.crouch = (crouch == JNI_TRUE);
    rawIn.toggleVehicle = (toggleVehicle == JNI_TRUE);
    rawIn.cycleWeather = (cycleWeather == JNI_TRUE);
    rawIn.advanceTimeFast = (advanceTimeFast == JNI_TRUE);
    const auto cleanIn = ryokuen::world::sanitizePlayerInput(rawIn);

    std::scoped_lock lock(engine->mutex);
    engine->pendingInput.moveForward = cleanIn.moveForward;
    engine->pendingInput.moveRight = cleanIn.moveRight;
    engine->pendingInput.lookDeltaYaw = ryokuen::world::sanitizeFiniteInputFloat(
        engine->pendingInput.lookDeltaYaw + cleanIn.lookDeltaYaw, -3.14159f, 3.14159f);
    engine->pendingInput.lookDeltaPitch = ryokuen::world::sanitizeFiniteInputFloat(
        engine->pendingInput.lookDeltaPitch + cleanIn.lookDeltaPitch, -3.14159f, 3.14159f);
    engine->pendingInput.gyroYawRate = cleanIn.gyroYawRate;
    engine->pendingInput.gyroPitchRate = cleanIn.gyroPitchRate;
    engine->pendingInput.sprint = cleanIn.sprint;
    engine->pendingInput.crouch = cleanIn.crouch;
    engine->pendingInput.toggleVehicle = cleanIn.toggleVehicle;
    engine->pendingInput.cycleWeather = cleanIn.cycleWeather;
    engine->pendingInput.advanceTimeFast = cleanIn.advanceTimeFast;
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeTriggerScanPulse(JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return;
    std::scoped_lock lock(engine->mutex);
    const auto origin = engine->player.inVehicle()
                            ? engine->vehicle.cockpitEyePosition()
                            : engine->player.eyePosition();
    engine->missionDirector.triggerScanPulse(origin);
}

JNIEXPORT jboolean JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeSelectVerdict(JNIEnv* /*env*/, jobject /*thiz*/,
                                                          jlong handle, jint verdictCode) {
    auto* engine = fromHandle(handle);
    if (!engine || verdictCode < 1 || verdictCode > 3) return JNI_FALSE;
    std::scoped_lock lock(engine->mutex);
    const bool sealed = engine->missionDirector.selectAct5Verdict(
        static_cast<ryokuen::gameplay::VerdictEnding>(verdictCode));
    return sealed ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeNoteTamperRecovery(JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return;
    std::scoped_lock lock(engine->mutex);
    ++engine->tamperRecoveryCount;
}

JNIEXPORT jint JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeRenderFrame(JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    // Returns packed frame status bitmask:
    //   bit0 (1)      = gear shift haptic
    //   bit1 (2)      = drift/collision impact haptic
    //   bit2 (4)      = civic node decrypted haptic
    //   bit3 (8)      = streaming/DMA upload busy (drives Android GameManager.setGameState isLoading, Q69:A)
    //   bit4 (16)     = Act 5 three-branch verdict selection pending (Q68:A)
    //   bits 8..11    = quantized 4-bit impact/drift haptic intensity (1..15 -> 0.067..1.0, Q109:A)
    auto* engine = fromHandle(handle);
    if (!engine) return 0;
    std::scoped_lock lock(engine->mutex);

    const auto frameWorkStart = std::chrono::steady_clock::now();
    const double elapsedSec = std::chrono::duration<double>(frameWorkStart - engine->startTime).count();

    if (!engine->renderer.isInitialized()) {
        // Phase 15 (Q124:A): Bounded exponential-backoff VK_ERROR_DEVICE_LOST recovery (max 3 attempts, 0.5s/1.5s/4.0s)
        if (engine->nativeWindow != nullptr && engine->deviceLostRecovery.shouldAttemptRecovery(elapsedSec)) {
            engine->thermalGovernor.setUserPreferredFps(30U);
            engine->rgGovernor.notifyMemoryAnomaly();
            const bool reinitOk = engine->renderer.initialize(engine->nativeWindow,
                                                              engine->assetManager,
                                                              engine->cacheDir,
                                                              engine->cityData,
                                                              engine->dynamicRigs,
                                                              *engine->memoryBudget);
            engine->deviceLostRecovery.recordAttemptResult(reinitOk, elapsedSec);
        }
        return 0;
    }

    const float dt = std::clamp(std::chrono::duration<float>(frameWorkStart - engine->lastFrameTime).count(), 0.001f, 0.1f);
    engine->lastFrameCpuMs = dt * 1000.0f;
    engine->lastFrameTime = frameWorkStart;

    if (engine->thermalManager != nullptr && engine->thermalGovernor.shouldPoll(elapsedSec)) {
        const float headroom = AThermal_getThermalHeadroom(engine->thermalManager, 10);
        const auto status = static_cast<int32_t>(AThermal_getCurrentThermalStatus(engine->thermalManager));
        engine->thermalGovernor.ingestSample(elapsedSec, headroom, status);
    }

    const auto& tState = engine->thermalGovernor.state();
    // Apply ANativeWindow_setFrameRate ONLY when targetFps changes (never per frame, per Android docs)
    if (engine->nativeWindow != nullptr && tState.targetFps != engine->appliedWindowFps) {
        ANativeWindow_setFrameRate(engine->nativeWindow,
                                   static_cast<float>(tState.targetFps),
                                   ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
        engine->appliedWindowFps = tState.targetFps;
    }
    if (engine->perfHintSession != nullptr && tState.targetFps != engine->appliedAdpfTargetFps) {
        const int64_t targetNs = (tState.targetFps >= 60U) ? 16666667LL : 33333333LL;
        APerformanceHint_updateTargetWorkDuration(engine->perfHintSession, targetNs);
        engine->appliedAdpfTargetFps = tState.targetFps;
    }

    ryokuen::world::PlayerInputState tickInput = engine->pendingInput;
    engine->pendingInput.lookDeltaYaw = 0.0f;
    engine->pendingInput.lookDeltaPitch = 0.0f;

    // 5-District 2.25 km^2 budgeted cell streaming (max 1 cell load per tick to prevent frame spikes)
    const ryokuen::math::Vec3 worldPosBefore = engine->player.inVehicle()
                                                   ? engine->vehicle.cockpitEyePosition()
                                                   : engine->player.footPosition();
    if (engine->worldStreamer.update(worldPosBefore, 1U) > 0U) {
        engine->memoryBudget->release(
            ryokuen::core::MemoryCategory::StreamingCache,
            engine->memoryBudget->categoryBytes(ryokuen::core::MemoryCategory::StreamingCache));
        if (!engine->memoryBudget->tryAllocate(ryokuen::core::MemoryCategory::StreamingCache,
                                               engine->worldStreamer.totalResidentBytes())) {
            // Fail-closed budget sync (Q141:A): evict resident streaming cells so ledger matches actual memory
            engine->worldStreamer.evictAll();
            engine->cachedColliderWorldRevision = UINT64_MAX;
            engine->rgGovernor.notifyMemoryAnomaly();
        }
    }

    // Merge vertical-slice base colliders with resident streamed cell colliders ONLY when worldRevision changes (zero per-frame heap churn, Q77:A)
    const uint64_t currentWorldRev = engine->worldStreamer.worldRevision();
    if (engine->cachedColliderWorldRevision != currentWorldRev) {
        engine->activeColliders = engine->cityData.colliders;
        engine->streamedCollidersScratch.clear();
        engine->worldStreamer.gatherActiveColliders(engine->streamedCollidersScratch);
        engine->activeColliders.insert(engine->activeColliders.end(),
                                       engine->streamedCollidersScratch.begin(),
                                       engine->streamedCollidersScratch.end());
        engine->cachedColliderWorldRevision = currentWorldRev;
    }

    const bool wasInVehicle = engine->player.inVehicle();
    engine->player.update(dt, tickInput, engine->activeColliders);
    const bool nowInVehicle = engine->player.inVehicle();
    if (!wasInVehicle && nowInVehicle) {
        // Seamless entry: if the car was left in another district (>18m away), summon safely near curb (Q114:A)
        if (ryokuen::math::length(engine->vehicle.position() - engine->player.footPosition()) > 18.0f) {
            const auto safeSummon = ryokuen::world::VehiclePhysics::resolveSafeSpawnPosition(
                engine->player.footPosition(), engine->player.footPosition(), engine->activeColliders);
            engine->vehicle.reset(safeSummon, engine->player.yaw());
        }
    } else if (wasInVehicle && !nowInVehicle) {
        // Seamless exit: spawn player safely beside the driver-side door with collision push-out (Q77:A)
        engine->player.syncFromVehicleExit(engine->vehicle.position(), engine->vehicle.yaw(), engine->activeColliders);
    }

    const auto& w = engine->player.weather();

    const float targetFog = std::max(w.fogDensity, tState.atmosphere.fogDensityFloor);
    const float targetRain = std::max(w.rainWetness, tState.atmosphere.rainIntensityFloor);
    const float blend = std::min(dt * 0.25f, 1.0f);
    engine->smoothedFogDensity += (targetFog - engine->smoothedFogDensity) * blend;
    engine->smoothedRainWetness += (targetRain - engine->smoothedRainWetness) * blend;

    int32_t frameStatusFlags = 0;
    ryokuen::math::Vec3 camPos = engine->player.eyePosition();
    ryokuen::math::Vec3 camFwd = engine->player.forwardVector();
    ryokuen::math::Mat4 viewMat = engine->player.viewMatrix();
    ryokuen::math::Vec3 listenerVel{0.0f, 0.0f, 0.0f};

    if (nowInVehicle) {
        ryokuen::world::VehicleInput vIn{};
        vIn.throttle = std::max(tickInput.moveForward, 0.0f);
        vIn.brake = std::max(-tickInput.moveForward, 0.0f);
        vIn.steer = tickInput.moveRight;
        vIn.handbrake = tickInput.crouch;

        // Zero-allocation NPC traffic obstacle span for player-vs-traffic collision telemetry (Q109:A)
        const auto& prevTraffic = engine->crowdAi.trafficVehicles();
        std::array<ryokuen::world::DynamicVehicleObstacle, 16U> trafficObs{};
        const size_t obsCount = std::min(prevTraffic.size(), trafficObs.size());
        for (size_t i = 0U; i < obsCount; ++i) {
            const auto& tc = prevTraffic[i];
            const float vz = (tc.laneIndex == 0U) ? -tc.speedMs : tc.speedMs;
            trafficObs[i] = {tc.position, {0.0f, 0.0f, (tc.stoppedAtSignal || tc.emergencyBraking) ? 0.0f : vz}, 1.55f};
        }

        engine->vehicle.step(
            dt, vIn, engine->smoothedRainWetness, engine->activeColliders,
            std::span<const ryokuen::world::DynamicVehicleObstacle>(trafficObs.data(), obsCount));
        engine->player.syncPositionToVehicle(engine->vehicle.position(), engine->vehicle.yaw());

        const auto cockpit = engine->vehicle.cockpit();
        if (cockpit.gear != engine->lastVehicleGear) {
            engine->lastVehicleGear = cockpit.gear;
            frameStatusFlags |= 1;
        }
        const float impactIntensity =
            ryokuen::world::VehiclePhysics::computeImpactHapticIntensity01(cockpit.lastImpactSpeedMs);
        int32_t quantizedImpact = 0;
        if (impactIntensity > 0.0f) {
            ++engine->impactEventId;
            engine->latchedImpactIntensity = impactIntensity;
            frameStatusFlags |= 2;
            quantizedImpact = std::clamp(static_cast<int32_t>(std::lround(impactIntensity * 15.0f)), 1, 15);
        } else if (cockpit.absOrDriftActive && cockpit.speedKmh > 25.0f) {
            frameStatusFlags |= 2;
            quantizedImpact = 7; // Subtle drift rumble (~0.47)
        }
        frameStatusFlags |= (quantizedImpact << 8);

        camPos = engine->vehicle.cockpitEyePosition();
        const float vYaw = engine->vehicle.yaw();
        camFwd = ryokuen::math::normalize({std::sin(vYaw), -0.03f, -std::cos(vYaw)});
        viewMat = ryokuen::math::lookAt(camPos, camPos + camFwd, {0.0f, 1.0f, 0.0f});
        listenerVel = engine->vehicle.velocity();
    } else if (engine->player.footstepTriggered()) {
        ++engine->footstepEventId;
        engine->latchedFootstepIntensity = engine->player.footstepIntensity();
        engine->latchedFootstepPan = engine->player.footstepRightFoot() ? 0.18f : -0.18f;
    }

    // Step 5-Act Horizon-Log Mission Director, cryptographic scanner wave & continuous triangulation (Q58:A, Q68:A, Q109:A)
    if (engine->missionDirector.update(dt, camPos, camFwd)) {
        frameStatusFlags |= 4;
    }

    const ryokuen::math::Vec3 horizFwd{camFwd.x, 0.0f, camFwd.z};
    const ryokuen::math::Vec3 normFwd = (ryokuen::math::dot(horizFwd, horizFwd) > 1e-6f)
        ? ryokuen::math::normalize(horizFwd)
        : ryokuen::math::Vec3{0.0f, 0.0f, -1.0f};
    const ryokuen::math::Vec3 camRight = ryokuen::math::normalize(ryokuen::math::cross(normFwd, {0.0f, 1.0f, 0.0f}));

    // Step deterministic Storm Lightning & Physically Delayed (d / 343 m/s) Thunder Scheduler (Q108:A)
    const auto lightningState = engine->lightningScheduler.update(dt, engine->smoothedRainWetness, tState.tier);
    if (lightningState.thunderTriggerGain > 0.0f) {
        ++engine->thunderEventId;
        engine->latchedThunderGain = lightningState.thunderTriggerGain;
        const ryokuen::math::Vec3 thunderDir{
            std::sin(lightningState.thunderAzimuthRad), 0.0f, -std::cos(lightningState.thunderAzimuthRad)
        };
        engine->latchedThunderPan = std::clamp(ryokuen::math::dot(thunderDir, camRight), -1.0f, 1.0f);
    }

    // Step zero-allocation reactive crowd & traffic AI with player vehicle kinematics (Q113:A)
    const ryokuen::world::PlayerTrafficContext trafficCtx{
        engine->vehicle.position(),
        engine->vehicle.velocity(),
        nowInVehicle,
        true
    };
    engine->crowdAi.step(dt, engine->frameCounter, camPos, engine->smoothedRainWetness, trafficCtx);
    if (engine->crowdAi.hornTriggered()) {
        ++engine->hornEventId;
        const ryokuen::math::Vec3 toHorn = engine->crowdAi.hornWorldPosition() - camPos;
        const float hornDist = std::max(ryokuen::math::length(toHorn), 1.5f);
        const float distAtten = 1.0f / (1.0f + 0.008f * hornDist * hornDist);
        engine->latchedHornGain = std::clamp(engine->crowdAi.hornIntensity() * distAtten, 0.15f, 1.0f);
        engine->latchedHornPan = std::clamp(ryokuen::math::dot(toHorn * (1.0f / hornDist), camRight), -1.0f, 1.0f);
    }
    engine->dynamicScene.buildFrameData(engine->vehicle, engine->crowdAi, static_cast<float>(elapsedSec));

    // Off-callback AAudio hot-plug disconnect recovery (Android NDK deadlock-safe, Q87:A)
    engine->spatialAudio.pollRecovery(dt);

    const auto audioCockpit = engine->vehicle.cockpit();
    ryokuen::audio::SpatialAudioParams audioParams{};
    audioParams.listenerPos = camPos;
    audioParams.listenerForward = camFwd;
    audioParams.listenerVelocity = listenerVel;
    audioParams.rainWetness = engine->smoothedRainWetness;
    audioParams.inVehicle = nowInVehicle;
    audioParams.engineRpm = audioCockpit.engineRpm;
    audioParams.vehicleSpeedKmh = audioCockpit.speedKmh;
    audioParams.vehicleLateralG = audioCockpit.lateralG;
    audioParams.absOrDriftActive = audioCockpit.absOrDriftActive;
    audioParams.zone = classifyAcousticZone(camPos);
    audioParams.thunderEventId = engine->thunderEventId;
    audioParams.thunderGain = engine->latchedThunderGain;
    audioParams.thunderPan = engine->latchedThunderPan;
    audioParams.impactEventId = engine->impactEventId;
    audioParams.impactIntensity = engine->latchedImpactIntensity;
    audioParams.footstepEventId = engine->footstepEventId;
    audioParams.footstepIntensity = engine->latchedFootstepIntensity;
    audioParams.footstepPan = engine->latchedFootstepPan;
    audioParams.hornEventId = engine->hornEventId;
    audioParams.hornGain = engine->latchedHornGain;
    audioParams.hornPan = engine->latchedHornPan;

    // Zero-allocation nearest-4 moving NPC traffic vehicles -> lock-free SpatialAudioParams (Q104:A, Q105:A)
    const auto& trafficCars = engine->crowdAi.trafficVehicles();
    std::array<ryokuen::audio::TrafficAudioCandidate, 16U> trafficCandidates{};
    const size_t candCount = std::min(trafficCars.size(), trafficCandidates.size());
    for (size_t i = 0U; i < candCount; ++i) {
        const auto& car = trafficCars[i];
        trafficCandidates[i] = {
            car.position,
            car.speedMs,
            (car.laneIndex == 0U) ? 0.0f : ryokuen::math::kPi,
            car.stoppedAtSignal
        };
    }
    audioParams.activeTrafficEmitterCount = ryokuen::audio::selectNearestTrafficAudioEmitters(
        camPos,
        std::span<const ryokuen::audio::TrafficAudioCandidate>(trafficCandidates.data(), candCount),
        audioParams.trafficEmitters);
    engine->spatialAudio.updateListenerParams(audioParams);
    const auto audioReactive = engine->spatialAudio.latestReactiveSnapshot();

    const auto rgSchedule = engine->rgGovernor.evaluate(
        engine->renderer.lastMeasuredGpuMs(),
        engine->lastFrameCpuMs,
        tState,
        engine->renderer.isRayQueryLive(),
        true,
        dt,
        engine->memoryBudget->utilizationRatio());
    if (rgSchedule.requestMipPurge) {
        engine->worldStreamer.evictAll();
        engine->cachedColliderWorldRevision = UINT64_MAX;
        engine->memoryBudget->release(
            ryokuen::core::MemoryCategory::StreamingCache,
            engine->memoryBudget->categoryBytes(ryokuen::core::MemoryCategory::StreamingCache));
    }

    const bool ok = engine->renderer.renderFrame(
        viewMat,
        camPos,
        camFwd,
        static_cast<float>(elapsedSec),
        w.timeOfDayHours,
        engine->smoothedRainWetness,
        engine->smoothedFogDensity,
        w.exposureEv,
        tState,
        rgSchedule,
        audioReactive,
        engine->dynamicScene,
        engine->worldStreamer,
        engine->missionDirector.scannerRenderState(),
        engine->telemetry,
        engine->memoryBudget->totalUsedBytes(),
        lightningState.flashIntensity);

    if (engine->worldStreamer.isStreamingBusy() || engine->renderer.geometryArenaHasPendingUploads()) {
        frameStatusFlags |= 8;
    }
    if (engine->missionDirector.isVerdictPending()) {
        frameStatusFlags |= 16;
    }

    // Report actual CPU + GPU work duration to Android ADPF Performance Hint Session (Q56:A)
    if (engine->perfHintSession != nullptr && engine->workDuration != nullptr) {
        const auto frameWorkEnd = std::chrono::steady_clock::now();
        const int64_t startNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            frameWorkStart.time_since_epoch()).count();
        const int64_t cpuNs = std::max<int64_t>(
            100000LL,
            std::chrono::duration_cast<std::chrono::nanoseconds>(frameWorkEnd - frameWorkStart).count());
        const int64_t gpuNs = std::max<int64_t>(
            0LL, static_cast<int64_t>(engine->renderer.lastMeasuredGpuMs() * 1.0e6f));
        const int64_t totalNs = std::max(cpuNs, gpuNs);
        AWorkDuration_setWorkPeriodStartTimestampNanos(engine->workDuration, startNs);
        AWorkDuration_setActualCpuDurationNanos(engine->workDuration, cpuNs);
        AWorkDuration_setActualGpuDurationNanos(engine->workDuration, gpuNs);
        AWorkDuration_setActualTotalDurationNanos(engine->workDuration, totalNs);
        APerformanceHint_reportActualWorkDuration2(engine->perfHintSession, engine->workDuration);
    }

    if (!ok && engine->renderer.isDeviceLost() && engine->nativeWindow != nullptr) {
        engine->renderer.shutdown();
        engine->deviceLostRecovery.notifyDeviceLost(elapsedSec);
    }

    ++engine->frameCounter;
    return frameStatusFlags;
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeOnMemoryAnomaly(JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return;
    std::scoped_lock lock(engine->mutex);
    engine->rgGovernor.notifyMemoryAnomaly();
    engine->worldStreamer.evictAll();
    engine->cachedColliderWorldRevision = UINT64_MAX;
    engine->memoryBudget->release(
        ryokuen::core::MemoryCategory::StreamingCache,
        engine->memoryBudget->categoryBytes(ryokuen::core::MemoryCategory::StreamingCache));
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeOnTrimMemory(JNIEnv* /*env*/, jobject /*thiz*/,
                                                         jlong handle, jint androidTrimLevel) {
    auto* engine = fromHandle(handle);
    if (!engine) return;
    std::scoped_lock lock(engine->mutex);

    // Phase 15 (Q124:A): Android 15-17 two-tier onTrimMemory policy (UI_HIDDEN=20 vs BACKGROUND=40+)
    const auto trimPolicy = ryokuen::core::evaluateAndroidTrimMemory(androidTrimLevel);
    const auto budgetAction = engine->memoryBudget->evaluateTrim(trimPolicy.mappedLevel);
    if (trimPolicy.evictStreamingCache || budgetAction.evictStreamingCache) {
        engine->worldStreamer.evictAll();
        engine->cachedColliderWorldRevision = UINT64_MAX;
        engine->memoryBudget->release(ryokuen::core::MemoryCategory::StreamingCache,
                                      engine->memoryBudget->categoryBytes(ryokuen::core::MemoryCategory::StreamingCache));
    }
    if (trimPolicy.shrinkScratchBuffers) {
        engine->streamedCollidersScratch.clear();
        engine->streamedCollidersScratch.shrink_to_fit();
    }
    if (trimPolicy.notifyMemoryAnomaly) {
        engine->rgGovernor.notifyMemoryAnomaly();
    }
    if (trimPolicy.flushPsoCache) {
        engine->renderer.flushPipelineCache();
    }
}

JNIEXPORT jstring JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeGetTelemetryJson(JNIEnv* env, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return env->NewStringUTF("{}");
    std::scoped_lock lock(engine->mutex);
    const std::string base = engine->telemetry.toJson();
    const auto cockpit = engine->vehicle.cockpit();
    const auto pos = engine->player.inVehicle()
                         ? engine->vehicle.cockpitEyePosition()
                         : engine->player.eyePosition();
    const std::string objective = engine->missionDirector.objectiveSummary(pos);
    char buf[1024]{};
    std::snprintf(buf, sizeof(buf),
                  "%s | %s | %s %.0fkm/h G%u | DRS=%ux%u | Arena=%u/9 HLOD=%u IndC=%d | DynL=%u Alias=%llu/%lluKB LocalRd=%d QTileMem=%d RT=%d(B%u) AudRec=%u DevLostRec=%u/%u%s | %s",
                  base.c_str(),
                  ryokuen::world::WorldStreamer::districtName(engine->worldStreamer.currentDistrict()),
                  engine->player.inVehicle() ? "DRIVE" : "FOOT",
                  cockpit.speedKmh, cockpit.gear,
                  engine->renderer.lastDrsRenderWidth(),
                  engine->renderer.lastDrsRenderHeight(),
                  engine->renderer.geometryArenaResidentSlots(),
                  engine->renderer.geometryArenaHlodCount(),
                  engine->renderer.isDrawIndirectCountActive() ? 1 : 0,
                  engine->renderer.activeDynamicLightCount(),
                  static_cast<unsigned long long>(engine->renderer.physicalAliasedPoolBytes() / 1024ULL),
                  static_cast<unsigned long long>(engine->renderer.physicalUnaliasedBytes() / 1024ULL),
                  engine->renderer.isDynamicRenderingLocalReadActive() ? 1 : 0,
                  engine->renderer.isQcomTileMemoryHeapSupported() ? 1 : 0,
                  engine->renderer.isRayQueryLive() ? 1 : 0,
                  engine->renderer.builtArenaBlasCount(),
                  engine->spatialAudio.reconnectRecoveryCount(),
                  engine->deviceLostRecovery.attempts(),
                  ryokuen::core::DeviceLostRecoveryController::kMaxRecoveryAttempts,
                  engine->deviceLostRecovery.isPermanentlyHalted() ? "!HALT" : "",
                  objective.c_str());
    return env->NewStringUTF(buf);
}

JNIEXPORT jbyteArray JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeSerializeSave(JNIEnv* env, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return nullptr;
    std::scoped_lock lock(engine->mutex);

    ++engine->saveGeneration;
    ryokuen::core::SaveStatePayload payload{};
    payload.schemaVersion = ryokuen::core::SaveSerializer::kCurrentSchemaVersion;
    payload.activeChapter = engine->missionDirector.activeAct();
    const auto pos = engine->player.inVehicle()
                         ? engine->vehicle.position()
                         : engine->player.footPosition();
    payload.playerX = pos.x; payload.playerY = pos.y; payload.playerZ = pos.z;
    payload.playerYaw = engine->player.inVehicle() ? engine->vehicle.yaw() : engine->player.yaw();
    payload.playerPitch = engine->player.pitch();
    payload.timeOfDayHours = engine->player.weather().timeOfDayHours;
    payload.rainWetness = engine->player.weather().rainWetness;
    payload.preferredFps = engine->thermalGovernor.state().targetFps;
    payload.missionFlags = engine->missionDirector.missionFlags();
    payload.saveGeneration = engine->saveGeneration;
    payload.scannedNodeMask = engine->missionDirector.scannedNodeMask();
    payload.totalScansCompleted = engine->missionDirector.totalScansCompleted();
    payload.verdictChoice = static_cast<uint32_t>(engine->missionDirector.verdictEnding());
    payload.tamperRecoveryCount = engine->tamperRecoveryCount;
    const auto vehPos = engine->vehicle.position();
    payload.vehicleX = vehPos.x;
    payload.vehicleY = vehPos.y;
    payload.vehicleZ = vehPos.z;
    payload.vehicleYaw = engine->vehicle.yaw();
    payload.inVehicle = engine->player.inVehicle() ? 1U : 0U;

    const auto bytes = ryokuen::core::SaveSerializer::serialize(payload);
    jbyteArray arr = env->NewByteArray(static_cast<jsize>(bytes.size()));
    if (arr != nullptr) {
        env->SetByteArrayRegion(arr, 0, static_cast<jsize>(bytes.size()),
                                reinterpret_cast<const jbyte*>(bytes.data()));
    }
    return arr;
}

JNIEXPORT jboolean JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeRestoreSave(JNIEnv* env, jobject /*thiz*/,
                                                        jlong handle, jbyteArray rawBytes) {
    auto* engine = fromHandle(handle);
    if (!engine || rawBytes == nullptr) return JNI_FALSE;
    const jsize len = env->GetArrayLength(rawBytes);
    if (len <= 0 || len > 4096) return JNI_FALSE;

    std::vector<std::byte> buf(static_cast<size_t>(len));
    env->GetByteArrayRegion(rawBytes, 0, len, reinterpret_cast<jbyte*>(buf.data()));

    ryokuen::core::SaveStatePayload parsed{};
    std::scoped_lock lock(engine->mutex);
    if (!ryokuen::core::SaveSerializer::deserializeWithAntiRollback(buf, engine->saveGeneration, parsed)) {
        ++engine->tamperRecoveryCount;
        return JNI_FALSE;
    }

    engine->saveGeneration = std::max(engine->saveGeneration, parsed.saveGeneration);
    engine->tamperRecoveryCount = std::max(engine->tamperRecoveryCount, parsed.tamperRecoveryCount);
    engine->missionDirector.restoreFromSave(parsed.activeChapter, parsed.missionFlags,
                                            parsed.scannedNodeMask, parsed.totalScansCompleted,
                                            parsed.verdictChoice);
    engine->thermalGovernor.setUserPreferredFps(parsed.preferredFps);

    const ryokuen::math::Vec3 restoredPlayerPos{parsed.playerX, parsed.playerY, parsed.playerZ};
    engine->worldStreamer.update(restoredPlayerPos);
    engine->activeColliders = engine->cityData.colliders;
    engine->streamedCollidersScratch.clear();
    engine->worldStreamer.gatherActiveColliders(engine->streamedCollidersScratch);
    engine->activeColliders.insert(engine->activeColliders.end(),
                                   engine->streamedCollidersScratch.begin(),
                                   engine->streamedCollidersScratch.end());
    engine->cachedColliderWorldRevision = engine->worldStreamer.worldRevision();

    const ryokuen::math::Vec3 safeVehPos = ryokuen::world::VehiclePhysics::resolveSafeSpawnPosition(
        {parsed.vehicleX, parsed.vehicleY, parsed.vehicleZ},
        {parsed.playerX, 0.0f, parsed.playerZ},
        engine->activeColliders);
    const bool restoreInVehicle = (parsed.inVehicle != 0U);
    engine->vehicle.reset(safeVehPos, parsed.vehicleYaw);
    engine->player.restoreState(restoreInVehicle ? safeVehPos : restoredPlayerPos,
                                restoreInVehicle ? parsed.vehicleYaw : parsed.playerYaw,
                                parsed.playerPitch,
                                parsed.timeOfDayHours,
                                parsed.rainWetness,
                                restoreInVehicle);
    return JNI_TRUE;
}

} // extern "C"
