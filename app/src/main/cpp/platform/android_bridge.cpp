#include "../core/ecs.hpp"
#include "../core/memory_budget.hpp"
#include "../core/save_format.hpp"
#include "../core/telemetry.hpp"
#include "../core/thermal_governor.hpp"
#include "../graphics/vulkan_renderer.hpp"
#include "../world/city_generator.hpp"
#include "../world/first_person_controller.hpp"

#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <android/thermal.h>
#include <jni.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace {

struct EngineInstance {
    std::mutex mutex;
    std::unique_ptr<ryokuen::core::MemoryBudgetManager> memoryBudget;
    ryokuen::core::ThermalGovernor thermalGovernor{30U};
    ryokuen::core::FrameTelemetry telemetry{};
    ryokuen::ecs::Registry ecsRegistry{};
    ryokuen::world::CityMeshData cityData{};
    ryokuen::world::FirstPersonController player{};
    ryokuen::world::PlayerInputState pendingInput{};
    ryokuen::graphics::VulkanTbdrRenderer renderer{};

    AAssetManager* assetManager{nullptr};
    ANativeWindow* nativeWindow{nullptr};
    AThermalManager* thermalManager{nullptr};
    std::string cacheDir;

    std::chrono::steady_clock::time_point startTime{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point lastFrameTime{std::chrono::steady_clock::now()};
    uint32_t activeChapter{1U};
    uint32_t missionFlags{0U};

    ~EngineInstance() {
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

    // Synthesize vertical slice city & register initial player entity in ECS
    engine->cityData = ryokuen::world::generateRyokuenVerticalSlice(20290417U);
    engine->memoryBudget->tryAllocate(ryokuen::core::MemoryCategory::GameplayEcs,
                                      engine->cityData.approximateByteSize());
    const auto playerEnt = engine->ecsRegistry.create();
    engine->ecsRegistry.emplace<ryokuen::math::Vec3>(playerEnt, engine->player.footPosition());

    return reinterpret_cast<jlong>(engine.release());
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeDestroy(JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    delete engine;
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
    if (surface == nullptr) {
        return JNI_TRUE;
    }

    engine->nativeWindow = ANativeWindow_fromSurface(env, surface);
    if (engine->nativeWindow == nullptr) {
        return JNI_FALSE;
    }
    const bool ok = engine->renderer.initialize(engine->nativeWindow,
                                                engine->assetManager,
                                                engine->cacheDir,
                                                engine->cityData,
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

JNIEXPORT jboolean JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeRenderFrame(JNIEnv* /*env*/, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return JNI_FALSE;
    std::scoped_lock lock(engine->mutex);
    if (!engine->renderer.isInitialized()) return JNI_FALSE;

    const auto now = std::chrono::steady_clock::now();
    const float dt = std::chrono::duration<float>(now - engine->lastFrameTime).count();
    const double elapsedSec = std::chrono::duration<double>(now - engine->startTime).count();
    engine->lastFrameTime = now;

    // Single-threaded, >= 10.5s rate-limited ADPF Thermal Headroom poll
    if (engine->thermalManager != nullptr && engine->thermalGovernor.shouldPoll(elapsedSec)) {
        const float headroom = AThermal_getThermalHeadroom(engine->thermalManager, 10);
        const auto status = static_cast<int32_t>(AThermal_getCurrentThermalStatus(engine->thermalManager));
        engine->thermalGovernor.ingestSample(elapsedSec, headroom, status);
    }

    // Consume accumulated look deltas for this tick
    ryokuen::world::PlayerInputState tickInput = engine->pendingInput;
    engine->pendingInput.lookDeltaYaw = 0.0f;
    engine->pendingInput.lookDeltaPitch = 0.0f;

    engine->player.update(dt, tickInput, engine->cityData.colliders);
    const auto& w = engine->player.weather();

    const bool ok = engine->renderer.renderFrame(
        engine->player.viewMatrix(),
        engine->player.eyePosition(),
        static_cast<float>(elapsedSec),
        w.timeOfDayHours,
        w.rainWetness,
        w.fogDensity,
        w.exposureEv,
        engine->thermalGovernor.state(),
        engine->telemetry,
        engine->memoryBudget->totalUsedBytes());

    // Automatic fail-safe recovery if GPU reports VK_ERROR_DEVICE_LOST
    if (!ok && engine->renderer.isDeviceLost() && engine->nativeWindow != nullptr) {
        engine->renderer.shutdown();
        engine->thermalGovernor.setUserPreferredFps(30U);
        engine->renderer.initialize(engine->nativeWindow,
                                    engine->assetManager,
                                    engine->cacheDir,
                                    engine->cityData,
                                    *engine->memoryBudget);
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeOnTrimMemory(JNIEnv* /*env*/, jobject /*thiz*/,
                                                         jlong handle, jint androidTrimLevel) {
    auto* engine = fromHandle(handle);
    if (!engine) return;
    std::scoped_lock lock(engine->mutex);

    ryokuen::core::TrimLevel level = ryokuen::core::TrimLevel::None;
    if (androidTrimLevel >= 15) {
        level = ryokuen::core::TrimLevel::Critical;
    } else if (androidTrimLevel >= 10) {
        level = ryokuen::core::TrimLevel::Low;
    } else if (androidTrimLevel >= 5) {
        level = ryokuen::core::TrimLevel::Moderate;
    }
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
    const std::string json = engine->telemetry.toJson();
    return env->NewStringUTF(json.c_str());
}

JNIEXPORT jbyteArray JNICALL
Java_com_ryokuen_horizon_MainActivity_nativeSerializeSave(JNIEnv* env, jobject /*thiz*/, jlong handle) {
    auto* engine = fromHandle(handle);
    if (!engine) return nullptr;
    std::scoped_lock lock(engine->mutex);

    ryokuen::core::SaveStatePayload payload{};
    payload.activeChapter = engine->activeChapter;
    const auto pos = engine->player.footPosition();
    payload.playerX = pos.x;
    payload.playerY = pos.y;
    payload.playerZ = pos.z;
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
    if (!ryokuen::core::SaveSerializer::deserialize(buf, parsed)) {
        return JNI_FALSE;
    }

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
