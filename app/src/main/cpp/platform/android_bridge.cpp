#include "../audio/spatial_audio_engine.hpp"
#include "../core/ecs.hpp"
#include "../core/memory_budget.hpp"
#include "../core/render_graph_governor.hpp"
#include "../core/save_format.hpp"
#include "../core/telemetry.hpp"
#include "../core/thermal_governor.hpp"
#include "../graphics/vulkan_renderer.hpp"
#include "../world/city_generator.hpp"
#include "../world/crowd_traffic_ai.hpp"
#include "../world/dynamic_entities.hpp"
#include "../world/first_person_controller.hpp"
#include "../world/vehicle_physics.hpp"

#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <android/thermal.h>
#include <jni.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace {

struct EngineInstance {
    std::mutex mutex;
    std::unique_ptr<ryokuen::core::MemoryBudgetManager> memoryBudget;
    ryokuen::core::ThermalGovernor thermalGovernor{30U};
    ryokuen::core::RenderGraphGovernor rgGovernor{};
    ryokuen::core::FrameTelemetry telemetry{};
    ryokuen::ecs::Registry ecsRegistry{};
    ryokuen::world::CityMeshData cityData{};
    ryokuen::world::DynamicRigAssets dynamicRigs{};
    ryokuen::world::DynamicEntitySceneSync dynamicScene{};
    ryokuen::world::FirstPersonController player{};
    ryokuen::world::VehiclePhysics vehicle{};
    ryokuen::world::CrowdTrafficSimulation crowdAi{};
    ryokuen::audio::SpatialAudioEngine spatialAudio{};
    ryokuen::world::PlayerInputState pendingInput{};
    ryokuen::graphics::VulkanTbdrRenderer renderer{};

    AAssetManager* assetManager{nullptr};
    ANativeWindow* nativeWindow{nullptr};
    AThermalManager* thermalManager{nullptr};
    std::string cacheDir;

    std::chrono::steady_clock::time_point startTime{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point lastFrameTime{std::chrono::steady_clock::now()};
    uint32_t frameCounter{0U};
    uint32_t activeChapter{1U};
    uint32_t missionFlags{0U};
    uint32_t lastVehicleGear{1U};
    float lastFrameCpuMs{16.6f};
    float smoothedFogDensity{0.0042f};
    float smoothedRainWetness{0.82f};

    ~EngineInstance() {
        spatialAudio.stop();
        renderer.shutdown();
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

    const uint64_t ramBytes = (totalDeviceRamBytes > 0)
                                  ? static_cast<uint64_t>(totalDeviceRamBytes)
                                  : (12ULL * 1024ULL * 1024ULL * 1024ULL);
    engine->memoryBudget = std::make_unique<ryokuen::core::MemoryBudgetManager>(ramBytes);
    engine->thermalManager = AThermal_acquireManager();

    engine->cityData = ryokuen::world::generateRyokuenVerticalSlice(20290417U);
    engine->dynamicRigs = ryokuen::world::generateDynamicRigAssets();
    engine->memoryBudget->tryAllocate(ryokuen::core::MemoryCategory::GameplayEcs,
                                      engine->cityData.approximateByteSize());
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
        // Immediate stop on pause to comply with Android 17 Background audio hardening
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
    if (engine->nativeWindow != nullptr) {
        ANativeWindow_release(engine->nativeWindow);
        engine->nativeWindow = nullptr;
    }
    if (surface == nullptr) return JNI_TRUE;

    engine->nativeWindow = ANativeWindow_fromSurface(env, surface);
    if (engine->nativeWindow == nullptr) return JNI_FALSE;

    const bool ok = engine->renderer.initialize(engine->nativeWindow,
                                                engine->assetManager,
                                                engine->cacheDir,
                                                engine->cityData,
                                                engine->dynamicRigs,
                                                *engine->memoryBudget);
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
    std::scoped_lock lock(engine->mutex);
    engine->pendingInput.moveForward = moveForward;
    engine->pendingInput.moveRight = moveRight;
    engine->pendingInput.lookDeltaYaw += lookDeltaYaw;
    engine->pendingInput.lookDeltaPitch += lookDeltaPitch;
    engine->pendingInput.gyroYawRate = gyroYawRate;
    engine->pendingInput.gyroPitchRate = gyroPitchRate;
    engine->pendingInput.sprint = (sprint == JNI_TRUE);
    engine->pendingInput.crouch = (crouch == JNI_TRUE);
    engine->pendingInput.toggleVehicle = (toggleVehicle == JNI_TRUE);
    engine->pendingInput.cycleWeather = (cycleWeather == JNI_TRUE);
    engine->pendingInput.advanceTimeFast = (advanceTimeFast == JNI_TRUE);
}

JNIEXPORT jint JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeRenderFrame(JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    // Returns bitmask of haptic events: bit0 = gear shift pulse, bit1 = drift/impact pulse
    auto* engine = fromHandle(handle);
    if (!engine) return 0;
    std::scoped_lock lock(engine->mutex);
    if (!engine->renderer.isInitialized()) return 0;

    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - engine->lastFrameTime).count(), 0.001f, 0.1f);
    engine->lastFrameCpuMs = dt * 1000.0f;
    const double elapsedSec = std::chrono::duration<double>(now - engine->startTime).count();
    engine->lastFrameTime = now;

    // Single-threaded >= 10.5s ADPF Thermal Headroom poll
    if (engine->thermalManager != nullptr && engine->thermalGovernor.shouldPoll(elapsedSec)) {
        const float headroom = AThermal_getThermalHeadroom(engine->thermalManager, 10);
        const auto status = static_cast<int32_t>(AThermal_getCurrentThermalStatus(engine->thermalManager));
        engine->thermalGovernor.ingestSample(elapsedSec, headroom, status);
    }

    ryokuen::world::PlayerInputState tickInput = engine->pendingInput;
    engine->pendingInput.lookDeltaYaw = 0.0f;
    engine->pendingInput.lookDeltaPitch = 0.0f;

    engine->player.update(dt, tickInput, engine->cityData.colliders);
    const auto& w = engine->player.weather();
    const auto& tState = engine->thermalGovernor.state();

    // Thermal-Adaptive Atmosphere: smoothly blend thermal fog & squall floor into weather
    const float targetFog = std::max(w.fogDensity, tState.atmosphere.fogDensityFloor);
    const float targetRain = std::max(w.rainWetness, tState.atmosphere.rainIntensityFloor);
    const float blend = std::min(dt * 0.25f, 1.0f);
    engine->smoothedFogDensity += (targetFog - engine->smoothedFogDensity) * blend;
    engine->smoothedRainWetness += (targetRain - engine->smoothedRainWetness) * blend;

    int32_t hapticFlags = 0;
    ryokuen::math::Vec3 camPos = engine->player.eyePosition();
    ryokuen::math::Vec3 camFwd = engine->player.forwardVector();
    ryokuen::math::Mat4 viewMat = engine->player.viewMatrix();
    ryokuen::math::Vec3 listenerVel{0.0f, 0.0f, 0.0f};

    if (engine->player.inVehicle()) {
        ryokuen::world::VehicleInput vIn{};
        vIn.throttle = std::max(tickInput.moveForward, 0.0f);
        vIn.brake = std::max(-tickInput.moveForward, 0.0f);
        vIn.steer = tickInput.moveRight;
        vIn.handbrake = tickInput.crouch;
        engine->vehicle.step(dt, vIn, engine->smoothedRainWetness, engine->cityData.colliders);

        const auto cockpit = engine->vehicle.cockpit();
        if (cockpit.gear != engine->lastVehicleGear) {
            engine->lastVehicleGear = cockpit.gear;
            hapticFlags |= 1;
        }
        if (cockpit.absOrDriftActive && cockpit.speedKmh > 25.0f) {
            hapticFlags |= 2;
        }

        camPos = engine->vehicle.cockpitEyePosition();
        const float vYaw = engine->vehicle.yaw();
        camFwd = ryokuen::math::normalize({std::sin(vYaw), -0.03f, -std::cos(vYaw)});
        viewMat = ryokuen::math::lookAt(camPos, camPos + camFwd, {0.0f, 1.0f, 0.0f});
        listenerVel = engine->vehicle.velocity();
    }

    // Step 3-tier distance-LOD crowd & traffic AI + build per-object motion vector SSBOs & 16-bone palettes
    engine->crowdAi.step(dt, engine->frameCounter, camPos, engine->smoothedRainWetness);
    engine->dynamicScene.buildFrameData(engine->vehicle, engine->crowdAi, static_cast<float>(elapsedSec));

    // Update lock-free 3D Spatial Audio listener parameters & read acoustic transients back for GPU
    ryokuen::audio::SpatialAudioParams audioParams{};
    audioParams.listenerPos = camPos;
    audioParams.listenerForward = camFwd;
    audioParams.listenerVelocity = listenerVel;
    audioParams.rainWetness = engine->smoothedRainWetness;
    audioParams.inVehicle = engine->player.inVehicle();
    audioParams.engineRpm = engine->vehicle.cockpit().engineRpm;
    audioParams.zone = classifyAcousticZone(camPos);
    engine->spatialAudio.updateListenerParams(audioParams);
    const auto audioReactive = engine->spatialAudio.latestReactiveSnapshot();

    // Closed-loop Self-Healing Render Graph schedule (GPU timestamps + ADPF Thermal + Android 17 anomaly)
    const auto rgSchedule = engine->rgGovernor.evaluate(
        engine->renderer.lastMeasuredGpuMs(),
        engine->lastFrameCpuMs,
        tState,
        engine->renderer.capabilities().enableOptionalRayQueryReflections,
        true);
    if (rgSchedule.requestMipPurge) {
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
        engine->telemetry,
        engine->memoryBudget->totalUsedBytes());

    if (!ok && engine->renderer.isDeviceLost() && engine->nativeWindow != nullptr) {
        engine->renderer.shutdown();
        engine->thermalGovernor.setUserPreferredFps(30U);
        engine->renderer.initialize(engine->nativeWindow,
                                    engine->assetManager,
                                    engine->cacheDir,
                                    engine->cityData,
                                    engine->dynamicRigs,
                                    *engine->memoryBudget);
    }

    ++engine->frameCounter;
    return hapticFlags;
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeOnMemoryAnomaly(JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return;
    std::scoped_lock lock(engine->mutex);
    engine->rgGovernor.notifyMemoryAnomaly();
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

    ryokuen::core::TrimLevel level = ryokuen::core::TrimLevel::None;
    if (androidTrimLevel >= 15) level = ryokuen::core::TrimLevel::Critical;
    else if (androidTrimLevel >= 10) level = ryokuen::core::TrimLevel::Low;
    else if (androidTrimLevel >= 5) level = ryokuen::core::TrimLevel::Moderate;

    const auto action = engine->memoryBudget->evaluateTrim(level);
    if (action.evictStreamingCache) {
        engine->memoryBudget->release(ryokuen::core::MemoryCategory::StreamingCache,
                                      engine->memoryBudget->categoryBytes(ryokuen::core::MemoryCategory::StreamingCache));
    }
}

JNIEXPORT jstring JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeGetTelemetryJson(JNIEnv* env, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return env->NewStringUTF("{}");
    std::scoped_lock lock(engine->mutex);
    const std::string base = engine->telemetry.toJson();
    const auto cockpit = engine->vehicle.cockpit();
    char buf[512]{};
    std::snprintf(buf, sizeof(buf),
                  "%s | %s %.0fkm/h G%u mu=%.2f | RG-Q%u AI=%u SHA=%u",
                  base.c_str(),
                  engine->player.inVehicle() ? "DRIVE" : "FOOT",
                  cockpit.speedKmh, cockpit.gear, cockpit.surfaceGripMu,
                  engine->rgGovernor.qualityStep(),
                  engine->crowdAi.lastFrameUpdatedAgents(),
                  engine->renderer.verifiedAssetCount());
    return env->NewStringUTF(buf);
}

JNIEXPORT jbyteArray JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeSerializeSave(JNIEnv* env, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return nullptr;
    std::scoped_lock lock(engine->mutex);

    ryokuen::core::SaveStatePayload payload{};
    payload.activeChapter = engine->activeChapter;
    const auto pos = engine->player.footPosition();
    payload.playerX = pos.x; payload.playerY = pos.y; payload.playerZ = pos.z;
    payload.playerYaw = engine->player.yaw();
    payload.playerPitch = engine->player.pitch();
    payload.timeOfDayHours = engine->player.weather().timeOfDayHours;
    payload.rainWetness = engine->player.weather().rainWetness;
    payload.preferredFps = engine->thermalGovernor.state().targetFps;
    payload.missionFlags = engine->missionFlags;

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
    if (!ryokuen::core::SaveSerializer::deserialize(buf, parsed)) return JNI_FALSE;

    std::scoped_lock lock(engine->mutex);
    engine->activeChapter = parsed.activeChapter;
    engine->missionFlags = parsed.missionFlags;
    engine->thermalGovernor.setUserPreferredFps(parsed.preferredFps);
    engine->player.restoreState({parsed.playerX, parsed.playerY, parsed.playerZ},
                                parsed.playerYaw, parsed.playerPitch,
                                parsed.timeOfDayHours, parsed.rainWetness);
    return JNI_TRUE;
}

} // extern "C"
