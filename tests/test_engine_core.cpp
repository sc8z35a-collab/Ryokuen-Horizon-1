#include "assets/asset_loader.hpp"
#include "audio/spatial_audio_engine.hpp"
#include "core/asset_integrity.hpp"
#include "core/checked_reader.hpp"
#include "core/device_lost_recovery.hpp"
#include "core/ecs.hpp"
#include "core/math.hpp"
#include "core/memory_budget.hpp"
#include "core/pso_cache_envelope.hpp"
#include "core/render_graph_governor.hpp"
#include "core/save_format.hpp"
#include "core/telemetry.hpp"
#include "core/thermal_governor.hpp"
#include "core/triple_buffer.hpp"
#include "gameplay/mission_director.hpp"
#include "graphics/csm_calculator.hpp"
#include "graphics/render_graph.hpp"
#include "graphics/scene_lighting_culler.hpp"
#include "graphics/vk_geometry_arena.hpp"
#include "graphics/vk_memory_pool.hpp"
#include "graphics/vk_raytracing_plan.hpp"
#include "graphics/vulkan_probe.hpp"
#include "world/city_generator.hpp"
#include "world/crowd_traffic_ai.hpp"
#include "world/dynamic_entities.hpp"
#include "world/first_person_controller.hpp"
#include "world/vehicle_physics.hpp"
#include "world/world_streamer.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

int gTestsRun = 0;
int gTestsFailed = 0;

void check(bool cond, const char* expr, int line) {
    ++gTestsRun;
    if (!cond) {
        ++gTestsFailed;
        std::fprintf(stderr, "[FAIL] Line %d: %s\n", line, expr);
    }
}

#define RYK_CHECK(expr) check((expr), #expr, __LINE__)

void testMathReverseZAndInverse() {
    using namespace ryokuen::math;
    const Mat4 view = lookAt({0.0f, 2.0f, 10.0f}, {0.0f, 2.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
    const Mat4 proj = perspectiveReverseZ(70.0f * kDegToRad, 2772.0f / 1280.0f, 0.1f, 1000.0f);
    const Mat4 vp = multiply(proj, view);

    const Vec4 nearClip = multiply(vp, Vec4{0.0f, 2.0f, 9.9f, 1.0f});
    RYK_CHECK(std::fabs(nearClip.z / nearClip.w - 1.0f) < 1e-3f);

    const Vec4 farClip = multiply(vp, Vec4{0.0f, 2.0f, -990.0f, 1.0f});
    RYK_CHECK(std::fabs(farClip.z / farClip.w - 0.0f) < 1e-3f);

    Mat4 invVp{};
    RYK_CHECK(invert(vp, invVp));
    const Vec4 worldTest{12.5f, 4.25f, -38.0f, 1.0f};
    const Vec4 back = multiply(invVp, multiply(vp, worldTest));
    RYK_CHECK(std::fabs(back.x / back.w - worldTest.x) < 1e-3f);
    RYK_CHECK(std::fabs(back.y / back.w - worldTest.y) < 1e-3f);
    RYK_CHECK(std::fabs(back.z / back.w - worldTest.z) < 1e-3f);

    Mat4 zero{};
    zero.m.fill(0.0f);
    Mat4 zeroInv{};
    RYK_CHECK(!invert(zero, zeroInv));
}

void testCheckedBufferSecurityBounds() {
    using namespace ryokuen::security;
    const std::array<std::byte, 6> raw{
        std::byte{0x01}, std::byte{0x02}, std::byte{0x03},
        std::byte{0x04}, std::byte{0xAA}, std::byte{0xBB}
    };
    CheckedBufferReader reader(raw);
    uint32_t v32 = 0U;
    RYK_CHECK(reader.readPod(v32));
    RYK_CHECK(reader.remaining() == 2U);

    uint32_t oob32 = 0U;
    RYK_CHECK(!reader.readPod(oob32));
    RYK_CHECK(reader.remaining() == 2U);

    size_t outBytes = 0U;
    RYK_CHECK(!CheckedBufferReader::checkedArrayBytes(
        std::numeric_limits<size_t>::max() / 2U + 10U, 8U, 64U * 1024U * 1024U, outBytes));
    RYK_CHECK(CheckedBufferReader::checkedArrayBytes(256U, 64U, 1024U * 1024U, outBytes));
    RYK_CHECK(outBytes == 16384U);

    RYK_CHECK(CheckedBufferReader::isSafeRelativeAssetPath("shaders/gbuffer_city.frag.spv"));
    RYK_CHECK(!CheckedBufferReader::isSafeRelativeAssetPath("../etc/passwd"));
    RYK_CHECK(!CheckedBufferReader::isSafeRelativeAssetPath("/absolute/path.spv"));
    RYK_CHECK(!CheckedBufferReader::isSafeRelativeAssetPath("shaders/..\\evil.spv"));
}

void testSha256AndStartupIntegrityManifest() {
    using namespace ryokuen::security;
    // NIST FIPS 180-4 test vector: SHA-256("abc")
    const char abc[] = "abc";
    const auto digest = Sha256::compute(std::span<const std::byte>(reinterpret_cast<const std::byte*>(abc), 3U));
    const std::string hex = Sha256::toHex(digest);
    RYK_CHECK(hex == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    AssetIntegrityManifest manifest;
    const std::string text = hex + " shaders/test.spv\n";
    RYK_CHECK(manifest.parseManifestText(text));
    RYK_CHECK(manifest.entryCount() == 1U);
    RYK_CHECK(manifest.verifyAsset("shaders/test.spv", std::span<const std::byte>(reinterpret_cast<const std::byte*>(abc), 3U)));

    // Tampered 1 byte or unlisted shader must fail-closed
    const char abd[] = "abd";
    RYK_CHECK(!manifest.verifyAsset("shaders/test.spv", std::span<const std::byte>(reinterpret_cast<const std::byte*>(abd), 3U)));
    RYK_CHECK(!manifest.verifyAsset("shaders/unlisted.spv", std::span<const std::byte>(reinterpret_cast<const std::byte*>(abc), 3U)));
}

void testEcsGenerationSafety() {
    using namespace ryokuen::ecs;
    Registry reg;
    const Entity e1 = reg.create();
    RYK_CHECK(reg.isAlive(e1));
    auto* pos = reg.emplace<ryokuen::math::Vec3>(e1, ryokuen::math::Vec3{1.0f, 2.0f, 3.0f});
    RYK_CHECK(pos != nullptr && pos->y == 2.0f);
    RYK_CHECK(reg.destroy(e1));
    RYK_CHECK(!reg.isAlive(e1));
    RYK_CHECK(reg.get<ryokuen::math::Vec3>(e1) == nullptr);

    const Entity e2 = reg.create();
    RYK_CHECK(e2.index == e1.index && e2.generation > e1.generation);
    RYK_CHECK(!reg.isAlive(e1) && reg.isAlive(e2) && reg.aliveCount() == 1U);
}

void testMemoryBudgetAndThermalAdaptiveAtmosphere() {
    using namespace ryokuen::core;
    MemoryBudgetManager mgr(12ULL * 1024ULL * 1024ULL * 1024ULL, 768ULL * 1024ULL * 1024ULL);
    RYK_CHECK(mgr.tryAllocate(MemoryCategory::Geometry, 200ULL * 1024ULL * 1024ULL));
    RYK_CHECK(!mgr.tryAllocate(MemoryCategory::Textures, 600ULL * 1024ULL * 1024ULL));
    RYK_CHECK(mgr.evaluateTrim(TrimLevel::Critical).textureMipBiasDelta == 2);

    ThermalGovernor gov(60U);
    gov.ingestSample(0.0, 0.55f, 0);
    RYK_CHECK(gov.state().tier == ThermalTier::Nominal);
    RYK_CHECK(gov.state().atmosphere.enableCsmShadows);
    RYK_CHECK(!gov.shouldPoll(5.0));
    RYK_CHECK(gov.shouldPoll(11.0));

    // Severe thermal state triggers Thermal-Adaptive dense coastal storm fog + disables CSM cleanly
    gov.ingestSample(11.0, 1.02f, 0);
    RYK_CHECK(gov.state().tier == ThermalTier::Severe);
    RYK_CHECK(gov.state().targetFps == 30U);
    RYK_CHECK(gov.state().atmosphere.fogDensityFloor >= 0.01f);
    RYK_CHECK(gov.state().atmosphere.rainIntensityFloor >= 0.8f);
    RYK_CHECK(!gov.state().atmosphere.enableCsmShadows);

    // Hysteresis holds Severe at 0.94 and steps down to Moderate at 0.80
    gov.ingestSample(22.0, 0.94f, 0);
    RYK_CHECK(gov.state().tier == ThermalTier::Severe);
    gov.ingestSample(33.0, 0.80f, 0);
    RYK_CHECK(gov.state().tier == ThermalTier::Moderate);
}

void testSaveSerializationAndTamperDetection() {
    using namespace ryokuen::core;
    SaveStatePayload orig{};
    orig.activeChapter = 3U;
    orig.playerX = -18.5f;
    orig.playerZ = 14.25f;
    orig.timeOfDayHours = 21.5f;
    orig.rainWetness = 0.90f;
    orig.preferredFps = 30U;

    auto bytes = SaveSerializer::serialize(orig);
    SaveStatePayload restored{};
    RYK_CHECK(SaveSerializer::deserialize(bytes, restored));
    RYK_CHECK(restored.activeChapter == 3U);

    bytes[20] ^= std::byte{0x01};
    SaveStatePayload tampered{};
    RYK_CHECK(!SaveSerializer::deserialize(bytes, tampered));
}

void testStabilizedCsmCascades() {
    using namespace ryokuen::graphics;
    const auto csm = computeStabilizedCsmCascades(
        {0.0f, 2.0f, 20.0f}, {0.0f, 0.0f, -1.0f}, {0.4f, 0.7f, -0.5f},
        0.12f, 180.0f, 1024U, 0.72f);
    // Split distances must be strictly increasing
    RYK_CHECK(csm.splitDistances[0] > 0.12f);
    RYK_CHECK(csm.splitDistances[1] > csm.splitDistances[0]);
    RYK_CHECK(csm.splitDistances[2] > csm.splitDistances[1]);
    RYK_CHECK(csm.splitDistances[3] > csm.splitDistances[2]);
    RYK_CHECK(csm.texelWorldSizeCascade0 > 0.0f && csm.texelWorldSizeCascade0 < 0.25f);
}

void testTinyGltfV3StrictAndKtx2AstcValidation() {
    using namespace ryokuen::assets;

    // 1. Valid KTX2 ASTC 4x4 header (80 bytes + 24 bytes for 1 mip level)
    std::vector<std::byte> ktx2(104U, std::byte{0});
    const uint8_t id[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
    std::memcpy(ktx2.data(), id, 12U);
    auto writeU32 = [&](size_t off, uint32_t val) { std::memcpy(ktx2.data() + off, &val, 4U); };
    writeU32(12U, 158U);  // VK_FORMAT_ASTC_4x4_SRGB_BLOCK
    writeU32(16U, 1U);    // typeSize
    writeU32(20U, 1024U); // width
    writeU32(24U, 1024U); // height
    writeU32(28U, 0U);    // depth
    writeU32(32U, 0U);    // layers
    writeU32(36U, 1U);    // faces
    writeU32(40U, 1U);    // levels
    writeU32(44U, 0U);    // supercompression

    Ktx2HeaderInfo info{};
    RYK_CHECK(parseKtx2Header(ktx2, info));
    RYK_CHECK(info.isAstcLdr && info.pixelWidth == 1024U && info.levelCount == 1U);

    // Oversized DoS dimension (> 8192) must fail-closed
    writeU32(20U, 65536U);
    RYK_CHECK(!parseKtx2Header(ktx2, info));

    // 2. Valid minimal glTF 2.0 embedded triangle parsed strictly by MIT tinygltf v3
    // 3 vertices * 3 floats = 36 bytes (base64 encoded)
    const std::string validGltf =
        "{\"asset\":{\"version\":\"2.0\"},"
        "\"buffers\":[{\"byteLength\":36,\"uri\":\"data:application/octet-stream;base64,"
        "AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA\"}],"
        "\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36}],"
        "\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\","
        "\"min\":[0,0,0],\"max\":[1,1,0]}],"
        "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0}}]}],"
        "\"nodes\":[{\"mesh\":0}]}";
    LoadedGltfMesh mesh{};
    const auto gltfSpan = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(validGltf.data()), validGltf.size());
    RYK_CHECK(loadGltfFromMemoryStrict(gltfSpan, mesh));
    RYK_CHECK(mesh.vertices.size() == 3U && mesh.indices.size() == 3U && mesh.nodeCount == 1U);

    // Malformed / OOB glTF must fail-closed cleanly under ASan/UBSan
    const std::string malformedGltf =
        "{\"asset\":{\"version\":\"2.0\"},"
        "\"buffers\":[{\"byteLength\":4,\"uri\":\"data:application/octet-stream;base64,AAAAAA==\"}],"
        "\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":999999}],"
        "\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":1000,\"type\":\"VEC3\"}],"
        "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0}}]}]}";
    LoadedGltfMesh badMesh{};
    const auto badSpan = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(malformedGltf.data()), malformedGltf.size());
    RYK_CHECK(!loadGltfFromMemoryStrict(badSpan, badMesh));
}

void testVehiclePacejkaPhysicsAndRainGrip() {
    using namespace ryokuen::world;
    const CityMeshData city = generateRyokuenVerticalSlice(20290417U);

    VehiclePhysics dryCar;
    dryCar.reset({0.0f, 0.0f, 60.0f}, 0.0f);
    VehiclePhysics wetCar;
    wetCar.reset({0.0f, 0.0f, 60.0f}, 0.0f);

    VehicleInput accel{};
    accel.throttle = 1.0f;
    for (int i = 0; i < 180; ++i) {
        dryCar.step(1.0f / 60.0f, accel, 0.0f, city.colliders);
        wetCar.step(1.0f / 60.0f, accel, 0.95f, city.colliders);
    }

    // Dry asphalt has higher peak mu and reaches higher speed under identical throttle
    RYK_CHECK(dryCar.cockpit().surfaceGripMu > wetCar.cockpit().surfaceGripMu + 0.35f);
    RYK_CHECK(dryCar.cockpit().speedKmh > 40.0f);
    RYK_CHECK(dryCar.cockpit().speedKmh > wetCar.cockpit().speedKmh);
    RYK_CHECK(dryCar.cockpit().gear >= 2U);
}

void testCrowdTrafficSpatialAiAndRainBehavior() {
    using namespace ryokuen::world;
    CrowdTrafficSimulation sim;
    sim.initialize(36U, 8U);
    RYK_CHECK(sim.pedestrians().size() == 36U && sim.trafficVehicles().size() == 8U);

    // Step in heavy rain: nearby pedestrians hold umbrellas and update at 30Hz
    sim.step(1.0f / 30.0f, 0U, {0.0f, 0.0f, 0.0f}, 0.85f);
    uint32_t umbrellaCount = 0U;
    for (const auto& p : sim.pedestrians()) {
        if (p.holdingUmbrella) ++umbrellaCount;
    }
    RYK_CHECK(umbrellaCount > 0U);
    RYK_CHECK(sim.lastFrameUpdatedAgents() > 0U);

    // Advance signal past 18s -> transitions away from NorthSouthGreen
    for (int i = 0; i < 200; ++i) {
        sim.step(0.1f, static_cast<uint32_t>(i + 1), {0.0f, 0.0f, 0.0f}, 0.85f);
    }
    RYK_CHECK(sim.signalPhase() != TrafficSignalPhase::NorthSouthGreen);
}

void testSpatialAudioMixerAndDoppler() {
    using namespace ryokuen::audio;
    // Approaching listener -> Doppler ratio > 1.0; receding -> < 1.0
    const float approach = SpatialAudioEngine::computeDopplerRatio(
        {0.0f, 0.0f, 20.0f}, {0.0f, 0.0f, -20.0f}, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
    const float recede = SpatialAudioEngine::computeDopplerRatio(
        {0.0f, 0.0f, 20.0f}, {0.0f, 0.0f, 20.0f}, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
    RYK_CHECK(approach > 1.04f && recede < 0.96f);

    SpatialAudioEngine audio;
    SpatialAudioParams params{};
    params.rainWetness = 0.85f;
    params.inVehicle = true;
    params.engineRpm = 3800.0f;
    params.zone = AcousticZone::UnderpassEcho;
    audio.updateListenerParams(params);

    std::vector<float> pcm(512U * 2U, 0.0f);
    audio.renderStereoFrames(pcm);
    float energy = 0.0f;
    for (float s : pcm) {
        RYK_CHECK(std::isfinite(s) && s >= -1.0f && s <= 1.0f);
        energy += s * s;
    }
    RYK_CHECK(energy > 0.01f);
    // Verify lock-free Audio-Reactive World Coupling metrics (Q54:A / Idea 3)
    const auto snap = audio.latestReactiveSnapshot();
    RYK_CHECK(snap.rainImpactEnergy > 0.05f && snap.rainImpactEnergy <= 1.0f);
    RYK_CHECK(snap.lowFreqRumbleEnergy >= 0.35f && snap.lowFreqRumbleEnergy <= 1.0f);
    RYK_CHECK(snap.engineHarmonicEnergy > 0.05f && snap.engineHarmonicEnergy <= 1.0f);
}

void testRenderGraphDagCycleBarriersAndAliasing() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::core;

    // 1. Full Phase 7 19-pass Render Graph (SGSR 2.0 + Selective Ray Query + ReflDenoise + AutoExposureReduce)
    RenderGraphSchedule ultra{};
    ultra.enableSelectiveRayQuery = true;
    ultra.useSgsr2Upscaler = true;
    const CompiledRenderGraph g = buildRyokuenPhase3RenderGraph(2772U, 1280U, ultra);
    RYK_CHECK(g.valid);
    RYK_CHECK(g.executionOrder.size() == 19U);
    RYK_CHECK(g.prePassBarriers.size() == g.executionOrder.size());
    RYK_CHECK(g.unaliasedTransientBytes > 0ULL && g.aliasedTransientBytes > 0ULL);
    // Transient aliasing must strictly reduce peak memory vs unaliased sum
    RYK_CHECK(g.aliasedTransientBytes < g.unaliasedTransientBytes);
    std::printf("[RenderGraph DAG 2772x1280] Passes=%zu Unaliased=%llu KB -> Aliased=%llu KB (Saved %.1f%%)\n",
                g.executionOrder.size(),
                static_cast<unsigned long long>(g.unaliasedTransientBytes / 1024ULL),
                static_cast<unsigned long long>(g.aliasedTransientBytes / 1024ULL),
                100.0 * (1.0 - static_cast<double>(g.aliasedTransientBytes) / static_cast<double>(g.unaliasedTransientBytes)));

    // Exhaustively verify zero memory overlap among lifetime-overlapping transient alias slots
    for (size_t i = 0; i < g.aliasSlots.size(); ++i) {
        for (size_t j = i + 1U; j < g.aliasSlots.size(); ++j) {
            const auto& a = g.aliasSlots[i];
            const auto& b = g.aliasSlots[j];
            if (a.poolIndex != b.poolIndex) continue;
            const bool timeOverlap = !(a.lastOrder < b.firstOrder || b.lastOrder < a.firstOrder);
            if (timeOverlap) {
                const bool memOverlap = !(a.offsetBytes + a.sizeBytes <= b.offsetBytes ||
                                          b.offsetBytes + b.sizeBytes <= a.offsetBytes);
                RYK_CHECK(!memOverlap);
            }
        }
    }

    // Verify PostAgxHdrPresent executes strictly LAST
    RYK_CHECK(g.passes[g.executionOrder.back()].name == "Graphics_PostAgxHdrPresent");

    // 2. TAAU fallback graph compiles cleanly
    RenderGraphSchedule taauSched{};
    taauSched.useSgsr2Upscaler = false;
    taauSched.enableSelectiveRayQuery = false;
    const CompiledRenderGraph gTaau = buildRyokuenPhase3RenderGraph(1920U, 1080U, taauSched);
    RYK_CHECK(gTaau.valid && gTaau.executionOrder.size() == 17U);

    // 3. Fail-closed cycle detection test (A writes X & reads Y; B writes Y & reads X)
    RenderGraphBuilder cyclic;
    const auto resX = cyclic.declareImage("X", 64U, 64U, 1U, 4U, false, true);
    const auto resY = cyclic.declareImage("Y", 64U, 64U, 1U, 4U, false, true);
    cyclic.addPass("PassA", RgPassType::Compute, true, {{resY, RgUsage::SampledRead}}, {{resX, RgUsage::StorageWrite}});
    cyclic.addPass("PassB", RgPassType::Compute, true, {{resX, RgUsage::SampledRead}}, {{resY, RgUsage::StorageWrite}});
    const CompiledRenderGraph bad = cyclic.compile();
    RYK_CHECK(!bad.valid && bad.executionOrder.empty());
}

void testSelfHealingRenderGraphGovernorAndAnomaly() {
    using namespace ryokuen::core;
    ThermalGovernor thermal(30U);
    RenderGraphGovernor rgGov;

    // Nominal + under budget -> Ultra (step 0) with selective Ray Query when HW supports it
    auto s0 = rgGov.evaluate(20.0f, 20.0f, thermal.state(), true, true);
    RYK_CHECK(s0.qualityStep == 0U && s0.enableSelectiveRayQuery && s0.froxelUpdateDivisor == 1U);

    // Two consecutive GPU spikes (> 92% of 33.33ms = 30.66ms) -> immediate self-healing step down to step 1
    (void)rgGov.evaluate(32.5f, 32.5f, thermal.state(), true, true);
    auto s1 = rgGov.evaluate(33.0f, 33.0f, thermal.state(), true, true);
    RYK_CHECK(s1.qualityStep == 1U && !s1.enableSelectiveRayQuery && s1.froxelUpdateDivisor == 2U);

    // Android 17 TRIGGER_TYPE_ANOMALY -> immediate mip purge + volumetric fog disable + step >= 2
    rgGov.notifyMemoryAnomaly();
    auto sAnom = rgGov.evaluate(22.0f, 22.0f, thermal.state(), true, true);
    RYK_CHECK(sAnom.requestMipPurge && !sAnom.enableVolumetricFog && sAnom.qualityStep >= 2U);
    RYK_CHECK(rgGov.anomalyCount() == 1U);
}

void testDynamicEntitiesSkinningRigAndMotionVectors() {
    using namespace ryokuen::world;
    const DynamicRigAssets rigs = generateDynamicRigAssets();
    RYK_CHECK(!rigs.vehicleVertices.empty() && !rigs.vehicleIndices.empty());
    RYK_CHECK(!rigs.pedestrianSkinnedVertices.empty() &&
              rigs.pedestrianSkinnedVertices.size() == rigs.pedestrianBaseTemplateVertices.size());
    for (uint32_t idx : rigs.vehicleIndices) {
        RYK_CHECK(idx < rigs.vehicleVertices.size());
    }
    for (uint32_t idx : rigs.pedestrianIndices) {
        RYK_CHECK(idx < rigs.pedestrianSkinnedVertices.size());
    }
    for (const auto& sv : rigs.pedestrianSkinnedVertices) {
        RYK_CHECK(sv.joints[0] < kBonesPerPedestrian && sv.joints[1] < kBonesPerPedestrian);
    }

    VehiclePhysics car;
    car.reset({-19.5f, 0.0f, 20.0f}, 0.0f);
    CrowdTrafficSimulation crowd;
    crowd.initialize(36U, 8U);
    crowd.step(1.0f / 30.0f, 0U, {0.0f, 0.0f, 0.0f}, 0.85f);

    DynamicEntitySceneSync sync;
    sync.buildFrameData(car, crowd, 1.0f);
    RYK_CHECK(sync.vehicleInstances().size() == 9U);
    RYK_CHECK(sync.pedestrianInstances().size() == 36U);
    RYK_CHECK(sync.pedestrianBoneMatrices().size() == 36U * kBonesPerPedestrian);

    // Move car and verify currModel differs from prevModel on frame 2 (live per-object motion vector)
    VehicleInput accel{};
    accel.throttle = 1.0f;
    for (int i = 0; i < 15; ++i) {
        car.step(1.0f / 60.0f, accel, 0.2f, {});
    }
    sync.buildFrameData(car, crowd, 1.25f);
    const auto& v0 = sync.vehicleInstances()[0];
    RYK_CHECK(std::fabs(v0.currModel[14] - v0.prevModel[14]) > 0.05f);
}

void testUnifiedAssetManifestGlbAndKtx2FromDisk() {
    using namespace ryokuen::security;
    using namespace ryokuen::assets;

    auto readFile = [](const std::string& path, std::vector<std::byte>& out) -> bool {
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) return false;
        const auto sz = ifs.tellg();
        if (sz <= 0) return false;
        out.resize(static_cast<size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        return static_cast<bool>(ifs.read(reinterpret_cast<char*>(out.data()), sz));
    };

    std::vector<std::byte> manifestBytes;
    const bool foundManifest = readFile("app/src/main/assets/integrity.sha256", manifestBytes);
    RYK_CHECK(foundManifest);
    if (!foundManifest) return;

    AssetIntegrityManifest manifest;
    const std::string manifestText(reinterpret_cast<const char*>(manifestBytes.data()), manifestBytes.size());
    RYK_CHECK(manifest.parseManifestText(manifestText));
    RYK_CHECK(manifest.entryCount() >= 25U); // 23 SPIR-V + 1 GLB + 1 KTX2

    std::vector<std::byte> hlodVertSpv;
    std::vector<std::byte> hlodFragSpv;
    RYK_CHECK(readFile("app/src/main/assets/shaders/hlod_impostor.vert.spv", hlodVertSpv));
    RYK_CHECK(readFile("app/src/main/assets/shaders/hlod_impostor.frag.spv", hlodFragSpv));
    RYK_CHECK(manifest.verifyAsset("shaders/hlod_impostor.vert.spv", hlodVertSpv));
    RYK_CHECK(manifest.verifyAsset("shaders/hlod_impostor.frag.spv", hlodFragSpv));

    std::vector<std::byte> glbBytes;
    RYK_CHECK(readFile("app/src/main/assets/models/ryokuen_beacon.glb", glbBytes));
    RYK_CHECK(manifest.verifyAsset("models/ryokuen_beacon.glb", glbBytes));
    LoadedGltfMesh glbMesh{};
    RYK_CHECK(loadGltfFromMemoryStrict(glbBytes, glbMesh) && glbMesh.vertices.size() == 5U && glbMesh.indices.size() == 18U);

    std::vector<std::byte> ktx2Bytes;
    RYK_CHECK(readFile("app/src/main/assets/textures/asphalt_wet_astc4x4.ktx2", ktx2Bytes));
    RYK_CHECK(manifest.verifyAsset("textures/asphalt_wet_astc4x4.ktx2", ktx2Bytes));
    Ktx2HeaderInfo ktxInfo{};
    RYK_CHECK(parseKtx2Header(ktx2Bytes, ktxInfo) && ktxInfo.isAstcLdr && ktxInfo.pixelWidth == 16U);

    // Tampered GLB byte must fail SHA-256 verification fail-closed
    glbBytes.back() ^= std::byte{0xFFU};
    RYK_CHECK(!manifest.verifyAsset("models/ryokuen_beacon.glb", glbBytes));
}

void testCityAndVulkanProbe() {
    using namespace ryokuen::world;
    const CityMeshData city = generateRyokuenVerticalSlice(20290417U);
    RYK_CHECK(city.vertices.size() > 2000U && city.indices.size() > 3000U);
    for (uint32_t idx : city.indices) {
        RYK_CHECK(idx < city.vertices.size());
    }

    using namespace ryokuen::graphics;
    VulkanProbeInput p{};
    p.apiVersion = (1U << 22U) | (3U << 12U);
    p.deviceName = "Adreno (TM) 825";
    p.hasLazilyAllocatedMemory = true;
    p.hasDynamicRendering = true;
    p.hasDynamicRenderingLocalRead = true;
    p.hasQcomTileShading = true;
    p.hasVulkanMemoryModel = true;
    p.hasShaderFloatControls = true;
    p.hasHostQueryReset = true;
    p.hasRayQuery = true;
    p.hasAccelerationStructure = true;
    p.hasBufferDeviceAddress = true;
    p.hasHdr10PqSurface = true;
    const auto d = evaluateVulkanCapabilities(p);
    RYK_CHECK(d.meetsMinimumBaseline && d.enableHdr10PqOutput && d.enableOptionalRayQueryReflections);
    RYK_CHECK(d.deferredPath == DeferredPathMode::DynamicRenderingLocalRead);
    RYK_CHECK(d.supportsQcomTileShading && d.supportsAvp2025Core && d.enableHostQueryReset);

    // Without acceleration structure or local read, must fail-safe cleanly to subpass fallback & no RT
    p.hasAccelerationStructure = false;
    p.hasDynamicRenderingLocalRead = false;
    p.hasQcomTileShading = false;
    const auto dFallback = evaluateVulkanCapabilities(p);
    RYK_CHECK(dFallback.meetsMinimumBaseline && !dFallback.enableOptionalRayQueryReflections);
    RYK_CHECK(dFallback.deferredPath == DeferredPathMode::TileSubpassFallback);
    RYK_CHECK(!dFallback.supportsQcomTileShading);
}

void testPhysicalVkMemoryAliasPlanAndZeroOverlap() {
    using namespace ryokuen::graphics;
    // Exact 2772x1280 10-transient compute target layout matching vk_render_graph_passes.cpp
    const uint64_t fullRgba16f = 2772ULL * 1280ULL * 8ULL;
    const uint64_t fullR32 = 2772ULL * 1280ULL * 4ULL;
    const uint64_t halfRgba16f = 1386ULL * 640ULL * 8ULL;
    const uint64_t halfR32 = 1386ULL * 640ULL * 4ULL;
    const uint64_t halfR8 = 1386ULL * 640ULL * 1ULL;
    const uint64_t quarterRgba16f = 693ULL * 320ULL * 8ULL;

    const std::vector<PhysicalAliasRequest> reqs{
        {0U, 0U, halfR32,        65536ULL, 0U, 1U}, // HiZ
        {1U, 0U, halfR8,         65536ULL, 1U, 8U}, // GTAO
        {2U, 0U, halfRgba16f,    65536ULL, 1U, 8U}, // SSR
        {3U, 0U, halfRgba16f,    65536ULL, 1U, 8U}, // RT
        {4U, 0U, fullRgba16f,    65536ULL, 2U, 3U}, // SGSR MDA
        {5U, 0U, fullR32,        65536ULL, 2U, 3U}, // SGSR YCoCg
        {6U, 0U, fullRgba16f,    65536ULL, 3U, 8U}, // Upscaled
        {7U, 0U, halfRgba16f,    65536ULL, 4U, 5U}, // BloomMip0
        {8U, 0U, quarterRgba16f, 65536ULL, 5U, 6U}, // BloomMip1
        {9U, 0U, halfRgba16f,    65536ULL, 6U, 8U}, // BloomUp
    };
    const PhysicalAliasPlan plan = computePhysicalAliasPlan(reqs);
    RYK_CHECK(plan.valid);
    RYK_CHECK(plan.heaps.size() == 1U);
    RYK_CHECK(plan.bindings.size() == reqs.size());
    RYK_CHECK(plan.aliasedBytes < plan.unaliasedBytes);

    // Exhaustive O(N^2) verification: zero overlapping byte ranges for concurrent lifetimes & 64KB alignment
    for (size_t i = 0; i < plan.bindings.size(); ++i) {
        const auto& a = plan.bindings[i];
        RYK_CHECK((a.offsetBytes % 65536ULL) == 0ULL);
        for (size_t j = i + 1U; j < plan.bindings.size(); ++j) {
            const auto& b = plan.bindings[j];
            if (a.heapIndex != b.heapIndex) continue;
            const bool timeOverlap = !(a.lastOrder < b.firstOrder || b.lastOrder < a.firstOrder);
            if (timeOverlap) {
                const bool byteOverlap = !(a.offsetBytes + a.sizeBytes <= b.offsetBytes ||
                                           b.offsetBytes + b.sizeBytes <= a.offsetBytes);
                RYK_CHECK(!byteOverlap);
            }
        }
    }

    // Fail-closed on invalid lifetime / zero-size request
    const std::vector<PhysicalAliasRequest> badReqs{{0U, 0U, 0ULL, 65536ULL, 2U, 1U}};
    RYK_CHECK(!computePhysicalAliasPlan(badReqs).valid);

    std::printf("[PhysicalAliasPool 2772x1280] Heaps=%zu Unaliased=%llu KB -> Aliased=%llu KB (Saved %.1f%%)\n",
                plan.heaps.size(),
                static_cast<unsigned long long>(plan.unaliasedBytes / 1024ULL),
                static_cast<unsigned long long>(plan.aliasedBytes / 1024ULL),
                100.0 * (1.0 - static_cast<double>(plan.aliasedBytes) / static_cast<double>(plan.unaliasedBytes)));
}

void testRayQuery35mBubbleSelectorAndPreRotation() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::world;
    using namespace ryokuen::math;

    std::vector<DynamicInstanceGpu> vehs;
    std::vector<DynamicInstanceGpu> peds;
    for (uint32_t i = 0; i < 40U; ++i) {
        DynamicInstanceGpu inst{};
        inst.currModel[0] = 1.0f; inst.currModel[5] = 1.0f; inst.currModel[10] = 1.0f; inst.currModel[15] = 1.0f;
        inst.currModel[12] = static_cast<float>(i) * 2.0f; // x = 0, 2, 4, ..., 78m
        inst.currModel[13] = 0.5f;
        inst.currModel[14] = -3.0f;
        if (i < 10U) vehs.push_back(inst);
        else peds.push_back(inst);
    }

    const auto sel = selectRayQueryBubbleInstances({0.0f, 1.75f, 0.0f}, 35.0f, 16U, vehs, peds);
    RYK_CHECK(sel.totalEvaluated == 40U);
    RYK_CHECK(sel.dynamicInstances.size() == 16U);
    RYK_CHECK(sel.culledOutsideBubble == 24U);
    for (size_t i = 0; i < sel.dynamicInstances.size(); ++i) {
        RYK_CHECK(sel.dynamicInstances[i].distanceMeters <= 35.0f);
        if (i > 0U) {
            RYK_CHECK(sel.dynamicInstances[i].distanceMeters >= sel.dynamicInstances[i - 1U].distanceMeters);
        }
    }
    // Check row-major 3x4 translation placement
    RYK_CHECK(std::fabs(sel.dynamicInstances[0].rowMajor3x4[3] - 0.0f) < 1e-4f);
    RYK_CHECK(std::fabs(sel.dynamicInstances[0].rowMajor3x4[7] - 0.5f) < 1e-4f);
    RYK_CHECK(std::fabs(sel.dynamicInstances[0].rowMajor3x4[11] - (-3.0f)) < 1e-4f);

    // Vulkan Pre-Rotation clip matrices (Q56:A)
    RYK_CHECK(!isQuarterTurnTransform(0x01U));
    RYK_CHECK(isQuarterTurnTransform(0x02U));
    RYK_CHECK(!isQuarterTurnTransform(0x04U));
    RYK_CHECK(isQuarterTurnTransform(0x08U));

    const Vec4 v90 = multiply(preRotationClipMatrix(0x02U), Vec4{1.0f, 0.0f, 0.5f, 1.0f});
    RYK_CHECK(std::fabs(v90.x - 0.0f) < 1e-5f && std::fabs(v90.y - 1.0f) < 1e-5f && std::fabs(v90.z - 0.5f) < 1e-5f);
    const Vec4 v180 = multiply(preRotationClipMatrix(0x04U), Vec4{1.0f, -0.5f, 0.25f, 1.0f});
    RYK_CHECK(std::fabs(v180.x - (-1.0f)) < 1e-5f && std::fabs(v180.y - 0.5f) < 1e-5f);
    const Vec4 v270 = multiply(preRotationClipMatrix(0x08U), Vec4{0.0f, 1.0f, 0.5f, 1.0f});
    RYK_CHECK(std::fabs(v270.x - 1.0f) < 1e-5f && std::fabs(v270.y - 0.0f) < 1e-5f);
}

void testWorldStreamerFiveDistrictsHlodAndChunkSecurity() {
    using namespace ryokuen::world;

    // Verify all 5 distinct districts are mapped across the 5x5 (2.25 km^2) grid
    std::array<bool, 5> seenDistricts{};
    for (int32_t cz = WorldStreamer::kGridMin; cz <= WorldStreamer::kGridMax; ++cz) {
        for (int32_t cx = WorldStreamer::kGridMin; cx <= WorldStreamer::kGridMax; ++cx) {
            const auto d = WorldStreamer::districtForCell({cx, cz});
            seenDistricts[static_cast<size_t>(d)] = true;
        }
    }
    for (bool s : seenDistricts) {
        RYK_CHECK(s);
    }

    // Verified chunk roundtrip + fail-closed SHA-256 tamper & DoS clamp defense (Q59:A)
    auto chunk = WorldStreamer::serializeVerifiedCellChunk({0, 0}, 20290417U);
    StreamedCellData cell{};
    RYK_CHECK(WorldStreamer::validateAndDeserializeChunk(chunk, cell));
    RYK_CHECK(cell.verified && cell.mesh.vertices.size() > 100U && cell.mesh.indices.size() > 150U);

    // 1-bit payload tamper must fail SHA-256 verification fail-closed
    auto tampered = chunk;
    tampered.back() ^= std::byte{0x01U};
    StreamedCellData badCell{};
    RYK_CHECK(!WorldStreamer::validateAndDeserializeChunk(tampered, badCell));

    // Corrupt magic must fail-closed
    auto badMagic = chunk;
    badMagic[0] = std::byte{0x00U};
    RYK_CHECK(!WorldStreamer::validateAndDeserializeChunk(badMagic, badCell));

    // Truncated chunk must fail-closed
    RYK_CHECK(!WorldStreamer::validateAndDeserializeChunk(std::span<const std::byte>(chunk.data(), 32U), badCell));

    // 1,000 continuous cell crossings across all 5 districts (ASan/UBSan leak & bound stress test)
    WorldStreamer streamer(20290417U);
    streamer.update({0.0f, 1.75f, 0.0f}, 9U);
    RYK_CHECK(streamer.activeCellCount() == 9U);
    RYK_CHECK(streamer.distantHlodProxies().size() == 16U); // 9 active + 16 HLOD = 25 cells (2.25 km^2)

    std::array<bool, 8> seenOctants{};
    for (int step = 0; step < 1000; ++step) {
        const float angle = static_cast<float>(step) * 0.13f;
        const float px = std::cos(angle) * 650.0f;
        const float pz = std::sin(angle) * 650.0f;
        streamer.update({px, 1.75f, pz}, 2U);
        RYK_CHECK(streamer.activeCellCount() <= 9U);
        RYK_CHECK(streamer.rejectedChunkCount() == 0U);
        for (const auto& proxy : streamer.distantHlodProxies()) {
            RYK_CHECK(proxy.activeOctantDir < 8U);
            seenOctants[proxy.activeOctantDir] = true;
        }
    }
    for (bool o : seenOctants) {
        RYK_CHECK(o);
    }

    // Emergency memory anomaly purge drops resident bytes to zero
    streamer.evictAll();
    RYK_CHECK(streamer.activeCellCount() == 0U && streamer.totalResidentBytes() == 0ULL);
}

void testMissionDirectorFiveActsVerdictAndSaveV3AntiRollback() {
    using namespace ryokuen::gameplay;
    using namespace ryokuen::core;

    MissionDirector dir{};
    RYK_CHECK(dir.activeAct() == 1U && !dir.isCampaignComplete() && !dir.isVerdictPending());

    // Out-of-order Act 5 scan during Act 1 must NOT decrypt Act 5 node prematurely
    const auto act5Pos = dir.nodes()[5].worldPos;
    dir.triggerScanPulse(act5Pos);
    bool unlockedEarly = false;
    for (int i = 0; i < 60; ++i) {
        if (dir.update(0.033f, act5Pos)) unlockedEarly = true;
    }
    RYK_CHECK(!unlockedEarly && dir.activeAct() == 1U);
    RYK_CHECK(!dir.selectAct5Verdict(VerdictEnding::PublicBroadcast)); // Cannot seal verdict before all 6 nodes

    // Complete all 6 civic relay nodes sequentially across Acts 1..5
    for (uint32_t idx = 0U; idx < MissionDirector::kTotalCivicNodes; ++idx) {
        const auto targetPos = dir.nodes()[idx].worldPos;
        dir.triggerScanPulse(targetPos);
        bool decrypted = false;
        for (int i = 0; i < 60; ++i) {
            if (dir.update(0.033f, targetPos)) decrypted = true;
        }
        RYK_CHECK(decrypted);
    }
    RYK_CHECK(dir.allNodesDecrypted());
    RYK_CHECK(dir.isVerdictPending());
    RYK_CHECK(!dir.isCampaignComplete());
    RYK_CHECK(dir.activeAct() == 5U);
    RYK_CHECK(dir.scannedNodeMask() == 0x3FU);

    // Seal Act 5 three-branch verdict (Q68:A) and verify immutability once sealed
    RYK_CHECK(!dir.selectAct5Verdict(VerdictEnding::None));
    RYK_CHECK(dir.selectAct5Verdict(VerdictEnding::SyndicateBargain));
    RYK_CHECK(dir.isCampaignComplete() && !dir.isVerdictPending());
    RYK_CHECK(dir.verdictEnding() == VerdictEnding::SyndicateBargain);
    RYK_CHECK(!dir.selectAct5Verdict(VerdictEnding::QuietBurial)); // Immutable once sealed

    // Save Schema v1 -> v4 automatic forward migration test
    SaveStatePayload legacy{};
    legacy.activeChapter = 3U;
    legacy.playerX = -12.5f;
    legacy.playerZ = 44.0f;
    legacy.preferredFps = 60U;
    legacy.missionFlags = 0x03U;
    const auto v1Blob = SaveSerializer::serializeLegacyV1(legacy);
    RYK_CHECK(v1Blob.size() == SaveSerializer::kV1SerializedSize);

    SaveStatePayload migratedV1{};
    RYK_CHECK(SaveSerializer::deserialize(v1Blob, migratedV1));
    RYK_CHECK(migratedV1.schemaVersion == SaveSerializer::kCurrentSchemaVersion);
    RYK_CHECK(migratedV1.saveGeneration == 1ULL && migratedV1.verdictChoice == 0U && migratedV1.inVehicle == 0U);
    RYK_CHECK(migratedV1.activeChapter == 3U && migratedV1.preferredFps == 60U);

    // Save Schema v2 -> v4 automatic forward migration test
    SaveStatePayload legacyV2{};
    legacyV2.activeChapter = 4U;
    legacyV2.preferredFps = 30U;
    legacyV2.saveGeneration = 5ULL;
    legacyV2.scannedNodeMask = 0x1FU;
    legacyV2.totalScansCompleted = 12U;
    const auto v2Blob = SaveSerializer::serializeLegacyV2(legacyV2);
    RYK_CHECK(v2Blob.size() == SaveSerializer::kV2SerializedSize);

    SaveStatePayload migratedV2{};
    RYK_CHECK(SaveSerializer::deserializeWithAntiRollback(v2Blob, 5ULL, migratedV2));
    RYK_CHECK(migratedV2.schemaVersion == SaveSerializer::kCurrentSchemaVersion && migratedV2.saveGeneration == 5ULL);
    RYK_CHECK(migratedV2.scannedNodeMask == 0x1FU && migratedV2.verdictChoice == 0U);
    RYK_CHECK(!SaveSerializer::deserializeWithAntiRollback(v2Blob, 6ULL, migratedV2));

    // Save Schema v3 (80B) -> v4 automatic forward migration + Schema v4 (124B SHA-256) anti-rollback enforcement
    SaveStatePayload v3{};
    v3.activeChapter = dir.activeAct();
    v3.missionFlags = dir.missionFlags();
    v3.scannedNodeMask = dir.scannedNodeMask();
    v3.totalScansCompleted = dir.totalScansCompleted();
    v3.saveGeneration = 7ULL;
    v3.verdictChoice = static_cast<uint32_t>(dir.verdictEnding());
    v3.tamperRecoveryCount = 2U;
    const auto legacyV3Blob = SaveSerializer::serializeLegacyV3(v3);
    RYK_CHECK(legacyV3Blob.size() == SaveSerializer::kV3SerializedSize);
    SaveStatePayload migratedV3{};
    RYK_CHECK(SaveSerializer::deserializeWithAntiRollback(legacyV3Blob, 7ULL, migratedV3));
    RYK_CHECK(migratedV3.schemaVersion == SaveSerializer::kCurrentSchemaVersion);
    RYK_CHECK(migratedV3.verdictChoice == static_cast<uint32_t>(VerdictEnding::SyndicateBargain));
    RYK_CHECK(migratedV3.tamperRecoveryCount == 2U);

    const auto v4Blob = SaveSerializer::serialize(v3);
    RYK_CHECK(v4Blob.size() == SaveSerializer::kV4SerializedSize);

    SaveStatePayload restored{};
    RYK_CHECK(SaveSerializer::deserializeWithAntiRollback(v4Blob, 7ULL, restored));
    RYK_CHECK(restored.saveGeneration == 7ULL && restored.scannedNodeMask == 0x3FU);
    RYK_CHECK(restored.verdictChoice == static_cast<uint32_t>(VerdictEnding::SyndicateBargain));
    RYK_CHECK(restored.tamperRecoveryCount == 2U);
    // Reject rolled-back save whose generation (7) < minimum expected floor (8)
    RYK_CHECK(!SaveSerializer::deserializeWithAntiRollback(v4Blob, 8ULL, restored));

    // Reject out-of-range tampered verdictChoice (99) fail-closed
    SaveStatePayload badVerdict = v3;
    badVerdict.verdictChoice = 99U;
    const auto badBlob = SaveSerializer::serialize(badVerdict);
    RYK_CHECK(!SaveSerializer::deserialize(badBlob, restored));

    // Verify MissionDirector restore from v4 save preserves completed ending
    MissionDirector restoredDir{};
    restoredDir.restoreFromSave(restored.activeChapter, restored.missionFlags,
                                restored.scannedNodeMask, restored.totalScansCompleted,
                                restored.verdictChoice);
    RYK_CHECK(restoredDir.isCampaignComplete() &&
              restoredDir.verdictEnding() == VerdictEnding::SyndicateBargain);
}

void testGeometryArenaNineSlotsLruAndHlodPacking() {
    using namespace ryokuen::world;
    using namespace ryokuen::graphics;

    WorldStreamer streamer(20290417U);
    GeometryArenaPlanner arena{};

    // Fill initial 3x3 window at 1 cell/frame upload cap and verify zero duplicate slots & valid arena offsets
    streamer.update({0.0f, 1.75f, 0.0f}, 9U);
    RYK_CHECK(streamer.activeCellCount() == 9U);
    RYK_CHECK(!streamer.isStreamingBusy());

    for (uint64_t f = 1ULL; f <= 9ULL; ++f) {
        const auto jobs = arena.syncWithStreamer(streamer, f, 1U);
        RYK_CHECK(jobs.size() == 1U);
        RYK_CHECK(jobs[0].slotIndex < GeometryArenaPlanner::kSlotCount);
        RYK_CHECK(jobs[0].vertexByteOffset + static_cast<uint64_t>(jobs[0].vertexCount) * sizeof(CityVertex) <=
                  GeometryArenaPlanner::kTotalVertexArenaBytes);
        RYK_CHECK(jobs[0].indexByteOffset + static_cast<uint64_t>(jobs[0].indexCount) * sizeof(uint32_t) <=
                  GeometryArenaPlanner::kTotalIndexArenaBytes);
    }
    RYK_CHECK(arena.occupiedSlotCount() == 9U && arena.pendingUploadCount() == 0U);
    // Subsequent steady-state tick must emit 0 DMA upload jobs (zero redundant transfers)
    RYK_CHECK(arena.syncWithStreamer(streamer, 10ULL, 1U).empty());

    // Pack all 16 outer cells into 48B GPU Octahedral HLOD skyline instances
    std::array<HlodInstanceGpu, GeometryArenaPlanner::kMaxHlodInstances> hlodBuf{};
    const uint32_t packed = GeometryArenaPlanner::packHlodInstances(streamer.distantHlodProxies(), hlodBuf);
    RYK_CHECK(packed == 16U);
    for (uint32_t i = 0U; i < packed; ++i) {
        RYK_CHECK(hlodBuf[i].tintAndHeight[3] >= 20.0f);
        RYK_CHECK(hlodBuf[i].octantAndDistrict[0] >= 0.0f && hlodBuf[i].octantAndDistrict[0] <= 7.0f);
    }

    // 1,000-tick continuous city traversal across all 5 districts: verify zero slot collisions & bounded uploads
    for (uint64_t step = 11ULL; step < 1011ULL; ++step) {
        const float a = static_cast<float>(step) * 0.11f;
        streamer.update({std::cos(a) * 620.0f, 1.75f, std::sin(a) * 620.0f}, 1U);
        const auto jobs = arena.syncWithStreamer(streamer, step, 1U);
        RYK_CHECK(jobs.size() <= 1U);
        RYK_CHECK(arena.occupiedSlotCount() <= GeometryArenaPlanner::kSlotCount);

        // Verify zero duplicate cellKeys resident in the 9-slot arena
        const auto& slots = arena.slots();
        for (uint32_t i = 0U; i < GeometryArenaPlanner::kSlotCount; ++i) {
            if (!slots[i].occupied) continue;
            for (uint32_t j = i + 1U; j < GeometryArenaPlanner::kSlotCount; ++j) {
                if (!slots[j].occupied) continue;
                RYK_CHECK(slots[i].cellKey != slots[j].cellKey);
            }
        }
    }
    RYK_CHECK(arena.totalUploads() > 25ULL && arena.totalEvictions() > 15ULL);

    // Emergency anomaly eviction must clear all 9 arena slots cleanly
    streamer.evictAll();
    RYK_CHECK(arena.syncWithStreamer(streamer, 2000ULL, 1U).empty());
    RYK_CHECK(arena.occupiedSlotCount() == 0U);

    std::printf("[GeometryArena 9-Slot LRU] Arena=%llu KB TotalUploads=%llu TotalEvictions=%llu HLOD=%u\n",
                static_cast<unsigned long long>((GeometryArenaPlanner::kTotalVertexArenaBytes +
                                                 GeometryArenaPlanner::kTotalIndexArenaBytes) / 1024ULL),
                static_cast<unsigned long long>(arena.totalUploads()),
                static_cast<unsigned long long>(arena.totalEvictions()),
                packed);
}

void testPlayAssetDeliveryTextureCompressionPacksFromDisk() {
    using namespace ryokuen::assets;
    auto readFile = [](const std::string& path, std::vector<std::byte>& out) -> bool {
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) return false;
        const auto sz = ifs.tellg();
        if (sz <= 0) return false;
        out.resize(static_cast<size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        ifs.read(reinterpret_cast<char*>(out.data()), sz);
        return ifs.good();
    };

    std::vector<std::byte> astcBytes;
    RYK_CHECK(readFile("asset_packs/ryokuen_textures/src/main/assets/textures#tcf_astc/asphalt_wet.ktx2", astcBytes));
    Ktx2HeaderInfo astcInfo{};
    RYK_CHECK(parseKtx2Header(astcBytes, astcInfo) && astcInfo.isAstcLdr && astcInfo.pixelWidth == 16U);

    std::vector<std::byte> etc2Bytes;
    RYK_CHECK(readFile("asset_packs/ryokuen_textures/src/main/assets/textures/asphalt_wet.ktx2", etc2Bytes));
    Ktx2HeaderInfo etc2Info{};
    RYK_CHECK(parseKtx2Header(etc2Bytes, etc2Info) && !etc2Info.isAstcLdr && etc2Info.vkFormat == 147U);
}

void testGtaoViewNormalInvarianceAndSkyLutUvRoundTrip() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::math;

    // 1. GTAO world->view normal rotation invariance across 16 camera yaws & pitches (Q71:A)
    for (int i = 0; i < 16; ++i) {
        const float yaw = static_cast<float>(i) * (2.0f * kPi / 16.0f);
        const float pitch = ((i % 3) - 1) * 0.35f;
        const Vec3 fwd = normalize({std::sin(yaw) * std::cos(pitch), std::sin(pitch), -std::cos(yaw) * std::cos(pitch)});
        const Vec3 eye{12.0f, 3.0f, -8.0f};
        const Mat4 view = lookAt(eye, eye + fwd, {0.0f, 1.0f, 0.0f});

        // A wall facing directly toward the camera has worldNormal = -fwd -> MUST map to viewNormal = (0, 0, +1)
        const Vec3 facingViewN = transformWorldNormalToView(view, -fwd);
        RYK_CHECK(std::fabs(length(facingViewN) - 1.0f) < 1e-4f);
        RYK_CHECK(facingViewN.z > 0.999f);
        RYK_CHECK(std::fabs(facingViewN.x) < 1e-3f);
        RYK_CHECK(std::fabs(facingViewN.y) < 1e-3f);

        // Two orthogonal world normals must stay orthogonal after view transform
        const Vec3 upViewN = transformWorldNormalToView(view, {0.0f, 1.0f, 0.0f});
        const Vec3 rightWorld = normalize(cross(fwd, {0.0f, 1.0f, 0.0f}));
        const Vec3 rightViewN = transformWorldNormalToView(view, rightWorld);
        RYK_CHECK(std::fabs(dot(upViewN, rightViewN)) < 1e-4f);
        RYK_CHECK(std::fabs(dot(facingViewN, rightViewN)) < 1e-4f);
    }

    // 2. Exact Sky LUT equirectangular non-linear horizon UV round-trip matching shaders/sky_lut.comp (Q71:A)
    for (int azIdx = 0; azIdx < 12; ++azIdx) {
        const float az = (static_cast<float>(azIdx) + 0.37f) * (2.0f * kPi / 12.0f);
        for (int elIdx = -3; elIdx <= 3; ++elIdx) {
            const float el = static_cast<float>(elIdx) * 0.42f; // [-1.26..+1.26] rad
            const Vec3 dir = normalize({std::cos(el) * std::cos(az), std::sin(el), std::cos(el) * std::sin(az)});
            const Vec2 uv = skyDirToLutUvHost(dir);
            RYK_CHECK(uv.x >= 0.0f && uv.x <= 1.0f);
            RYK_CHECK(uv.y >= 0.005f && uv.y <= 0.995f);

            // Forward projection from shaders/sky_lut.comp
            const float reconAz = uv.x * 2.0f * kPi;
            const float vSigned = uv.y * 2.0f - 1.0f;
            const float reconEl = ((vSigned < 0.0f) ? -1.0f : 1.0f) * vSigned * vSigned * (kPi * 0.5f);
            const Vec3 reconDir{
                std::cos(reconEl) * std::cos(reconAz),
                std::sin(reconEl),
                std::cos(reconEl) * std::sin(reconAz)
            };
            RYK_CHECK(dot(dir, reconDir) > 0.9999f);
        }
    }
}

void testReverseZFrustumCullingPreRotationAndArenaIndirectClusters() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::math;

    const std::array<uint32_t, 4> preRots{0x01U, 0x02U, 0x04U, 0x08U}; // 0, 90, 180, 270 deg
    const std::array<float, 4> aspects{0.55f, 1.77f, 2.165f, 3.1f};
    const Mat4 view = lookAt({0.0f, 5.0f, 0.0f}, {0.0f, 5.0f, -10.0f}, {0.0f, 1.0f, 0.0f});

    for (uint32_t pre : preRots) {
        for (float asp : aspects) {
            const Mat4 rawProj = perspectiveReverseZ(70.0f * kDegToRad, asp, 0.12f, 300.0f);
            const Mat4 proj = multiply(preRotationClipMatrix(pre), rawProj);
            const Mat4 vp = multiply(proj, view);
            const FrustumPlanes fr = extractVulkanReverseZFrustum(vp);

            // Front visible point inside [near..far]
            RYK_CHECK(sphereIntersectsFrustum(fr, {0.0f, 5.0f, -25.0f}, 1.0f));
            // Behind camera -> culled
            RYK_CHECK(!sphereIntersectsFrustum(fr, {0.0f, 5.0f, 25.0f}, 1.0f));
            // Beyond far clip (300m) -> culled
            RYK_CHECK(!sphereIntersectsFrustum(fr, {0.0f, 5.0f, -350.0f}, 2.0f));
            // Far off to side & above -> culled
            RYK_CHECK(!sphereIntersectsFrustum(fr, {260.0f, 5.0f, -25.0f}, 2.0f));
            RYK_CHECK(!sphereIntersectsFrustum(fr, {0.0f, 220.0f, -25.0f}, 2.0f));
        }
    }

    // Verify 9-slot arena cluster packing for gpu_cull.comp + vkCmdDrawIndexedIndirectCount (Q73:A)
    ryokuen::world::WorldStreamer streamer(20290417U);
    streamer.update({0.0f, 0.0f, 0.0f}, 9U);
    GeometryArenaPlanner arena;
    for (uint64_t f = 1ULL; f <= 10ULL; ++f) {
        (void)arena.syncWithStreamer(streamer, f, 1U);
    }
    RYK_CHECK(arena.occupiedSlotCount() == 9U);

    std::array<ClusterBoundsGpu, GeometryArenaPlanner::kSlotCount> clusters{};
    const uint32_t clusterCount = buildArenaCullClusters(arena.slots(), clusters, 950.0f);
    RYK_CHECK(clusterCount == 9U);
    for (uint32_t i = 0U; i < clusterCount; ++i) {
        RYK_CHECK(clusters[i].indexCount > 0U);
        RYK_CHECK(clusters[i].firstIndex == i * GeometryArenaPlanner::kMaxIndicesPerSlot);
        RYK_CHECK(clusters[i].vertexOffset == static_cast<int32_t>(i * GeometryArenaPlanner::kMaxVerticesPerSlot));
        RYK_CHECK(clusters[i].sphereCenterRadius[3] >= 220.0f);
    }
}

void testDynamicUrban32LightStreamerPriorityAndClamping() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::world;
    using namespace ryokuen::math;

    WorldStreamer streamer(20290417U);
    const CityMeshData heroCity = generateRyokuenVerticalSlice(20290417U);
    VehiclePhysics playerCar;
    CrowdTrafficSimulation crowd;
    crowd.initialize(24U, 8U);
    DynamicEntitySceneSync dynSync;

    // Test both central NeonCore and outer IndustrialPlant (-450, 0, -450)
    const std::array<Vec3, 2> testPositions{{{0.0f, 2.0f, 0.0f}, {-450.0f, 2.0f, -450.0f}}};
    for (const auto& pos : testPositions) {
        streamer.update(pos, 9U);
        playerCar.reset({pos.x, 0.0f, pos.z}, 0.0f);
        crowd.step(0.016f, 0U, pos, 0.85f);
        dynSync.buildFrameData(playerCar, crowd, 12.0f);

        const Mat4 view = lookAt({pos.x, 4.0f, pos.z + 10.0f}, {pos.x, 2.0f, pos.z - 20.0f}, {0.0f, 1.0f, 0.0f});
        const Mat4 proj = perspectiveReverseZ(70.0f * kDegToRad, 2.16f, 0.12f, 400.0f);
        const FrustumPlanes fr = extractVulkanReverseZFrustum(multiply(proj, view));

        std::array<CityLightGpu, 32> outLights{};
        const uint32_t count = buildDynamicUrbanLightList(
            {pos.x, 4.0f, pos.z + 10.0f}, fr, 22.5f, 0.90f,
            heroCity.lights, dynSync.vehicleInstances(), streamer, 32U, outLights);

        RYK_CHECK(count > 0U && count <= 32U);
        bool foundPlayerHeadlight = false;
        bool foundPlayerTaillight = false;
        for (uint32_t i = 0U; i < count; ++i) {
            RYK_CHECK(std::isfinite(outLights[i].posRadius[0]));
            RYK_CHECK(std::isfinite(outLights[i].colorIntensity[3]));
            RYK_CHECK(outLights[i].posRadius[3] >= 2.0f && outLights[i].posRadius[3] <= 45.0f);
            RYK_CHECK(outLights[i].colorIntensity[3] >= 0.0f && outLights[i].colorIntensity[3] <= 48.0f);

            const Vec3 lp{outLights[i].posRadius[0], outLights[i].posRadius[1], outLights[i].posRadius[2]};
            if (length(lp - Vec3{pos.x, 0.78f, pos.z - 2.35f}) < 1.2f) {
                foundPlayerHeadlight = true;
                RYK_CHECK(outLights[i].spotDirCosAngle[3] > 0.85f);
                RYK_CHECK(outLights[i].spotDirCosAngle[2] < -0.90f);
            }
            if (length(lp - Vec3{pos.x, 0.76f, pos.z + 2.35f}) < 1.2f) {
                foundPlayerTaillight = true;
                RYK_CHECK(outLights[i].spotDirCosAngle[3] > 0.50f && outLights[i].spotDirCosAngle[3] < 0.70f);
                RYK_CHECK(outLights[i].spotDirCosAngle[2] > 0.90f);
            }
        }
        RYK_CHECK(foundPlayerHeadlight);
        RYK_CHECK(foundPlayerTaillight);
    }

    // Budget cap honored (thermal reduction to 8 lights)
    std::array<CityLightGpu, 32> cappedLights{};
    const Mat4 view = lookAt({0.0f, 4.0f, 10.0f}, {0.0f, 2.0f, -20.0f}, {0.0f, 1.0f, 0.0f});
    const FrustumPlanes fr = extractVulkanReverseZFrustum(multiply(perspectiveReverseZ(70.0f * kDegToRad, 2.0f, 0.12f, 300.0f), view));
    const uint32_t capped = buildDynamicUrbanLightList(
        {0.0f, 4.0f, 10.0f}, fr, 22.0f, 0.5f,
        heroCity.lights, dynSync.vehicleInstances(), streamer, 8U, cappedLights);
    RYK_CHECK(capped <= 8U);
}

void testArenaBlasBudgetPlannerClosestFirstCapAndInvalidation() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::world;

    WorldStreamer streamer(20290417U);
    GeometryArenaPlanner arena;
    ArenaBlasBudgetPlanner blasPlanner;

    streamer.update({0.0f, 0.0f, 0.0f}, 9U);
    for (uint64_t f = 1ULL; f <= 9ULL; ++f) {
        (void)arena.syncWithStreamer(streamer, f, 1U);
    }
    RYK_CHECK(arena.occupiedSlotCount() == 9U);

    // Frame 1: must build strictly 1 BLAS and pick the closest cell (0,0) first
    const auto job1 = blasPlanner.planBuilds({0.0f, 0.0f, 0.0f}, arena.slots(), 1ULL, 1U);
    RYK_CHECK(job1.size() == 1U);
    RYK_CHECK(job1[0].distanceMeters < 1.0f);
    RYK_CHECK(blasPlanner.builtSlotCount() == 1U);

    // Build remaining 8 cells over 8 frames (strict 1/frame cap)
    for (uint64_t f = 2ULL; f <= 10ULL; ++f) {
        const auto j = blasPlanner.planBuilds({0.0f, 0.0f, 0.0f}, arena.slots(), f, 1U);
        RYK_CHECK(j.size() <= 1U);
    }
    RYK_CHECK(blasPlanner.builtSlotCount() == 9U);
    RYK_CHECK(blasPlanner.estimatedResidentBytes() <= ArenaBlasBudgetPlanner::kMaxArenaBlasTotalBytes);

    // Traverse across city -> evicted/replaced arena slots must invalidate stale BLAS cleanly
    for (uint64_t step = 0ULL; step < 120ULL; ++step) {
        const float x = -600.0f + static_cast<float>(step) * 10.0f;
        const float z = -450.0f + static_cast<float>(step) * 7.5f;
        streamer.update({x, 0.0f, z}, 1U);
        (void)arena.syncWithStreamer(streamer, 20ULL + step, 1U);
        const auto jobs = blasPlanner.planBuilds({x, 0.0f, z}, arena.slots(), 20ULL + step, 1U);
        RYK_CHECK(jobs.size() <= 1U);
        RYK_CHECK(blasPlanner.estimatedResidentBytes() <= ArenaBlasBudgetPlanner::kMaxArenaBlasTotalBytes);
    }
    RYK_CHECK(blasPlanner.totalInvalidations() > 0ULL);
    RYK_CHECK(blasPlanner.totalBuilds() > 9ULL);
    std::printf("[ArenaBLAS 9-Slot Planner] Built=%u TotalBuilds=%llu Invalidations=%llu EstBytes=%llu KB\n",
                blasPlanner.builtSlotCount(),
                static_cast<unsigned long long>(blasPlanner.totalBuilds()),
                static_cast<unsigned long long>(blasPlanner.totalInvalidations()),
                static_cast<unsigned long long>(blasPlanner.estimatedResidentBytes() / 1024ULL));
}

void testGlobalCsmOuterDistrictShadowIntegrityAndFull225Km2Traversal() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::gameplay;
    using namespace ryokuen::math;
    using namespace ryokuen::world;

    // 1. Verify fixed CSM orthoVulkan depth range keeps shadow caster centers inside Vulkan [0, 1] NDC across ALL 2.25 km^2 corners (Q77:A)
    const Vec3 sunDir = sunDirectionFromTime(15.5f);
    const std::array<Vec3, 7> sampleCameras{{
        {0.0f, 1.72f, 22.0f},
        {0.0f, 3.5f, 360.0f},     // Act 2 Shiokaze Skyway
        {18.0f, 12.0f, -355.0f},  // Act 3 Ryokuen-gaoka
        {370.0f, 5.5f, -20.0f},   // Act 4 Horizon Core
        {-350.0f, 3.0f, 15.0f},   // Act 5 Island 4 Seawall
        {680.0f, 4.0f, 680.0f},   // Far SE cell (+2, +2)
        {-680.0f, 4.0f, -680.0f}  // Far NW cell (-2, -2)
    }};
    for (const Vec3& cam : sampleCameras) {
        const Vec3 fwd = normalize({0.3f, -0.05f, -0.95f});
        const CsmCascadeResult csm = computeStabilizedCsmCascades(cam, fwd, sunDir, 0.12f, 165.0f, 1024U);
        float prevSplit = 0.12f;
        for (uint32_t c = 0U; c < kCsmCascadeCount; ++c) {
            const float midDist = 0.5f * (prevSplit + csm.splitDistances[c]);
            const Vec3 probeWorld = cam + fwd * midDist;
            const Vec4 clip = multiply(csm.lightViewProj[c], Vec4{probeWorld.x, probeWorld.y, probeWorld.z, 1.0f});
            const float zNdc = clip.z / clip.w;
            RYK_CHECK(std::isfinite(zNdc));
            RYK_CHECK(zNdc > 0.15f && zNdc < 0.85f);
            prevSplit = csm.splitDistances[c];
        }
    }

    // 2. Drive across the unlocked [-735, +735] city to reach outer Act 2..5 relay nodes (previously walled at +/-142m!)
    VehiclePhysics vehicle;
    vehicle.reset({0.0f, 0.0f, 0.0f}, kPi); // Facing +Z toward Act 2 Shiokaze Skyway (z=+360m)
    std::vector<AabbCollider> emptyCols;
    VehicleInput fullGas{};
    fullGas.throttle = 1.0f;
    for (uint32_t s = 0U; s < 550U; ++s) {
        vehicle.step(0.05f, fullGas, 0.2f, emptyCols);
    }
    RYK_CHECK(vehicle.position().z > 300.0f);
    RYK_CHECK(vehicle.position().z <= WorldStreamer::kPlayableBoundMeters);

    // 3. Seamless vehicle-to-foot handoff & district-following crowd/traffic AI anchor migration
    FirstPersonController player;
    player.syncFromVehicleExit(vehicle.position(), vehicle.yaw(), emptyCols);
    RYK_CHECK(player.footPosition().z > 295.0f);
    RYK_CHECK(length(player.footPosition() - vehicle.position()) > 1.5f);

    CrowdTrafficSimulation crowd;
    crowd.initialize(24U, 8U);
    crowd.step(0.016f, 0U, player.footPosition(), 0.6f);
    const CellCoord activeCell = WorldStreamer::worldToCell(player.footPosition());
    RYK_CHECK(activeCell.z >= 1);
    RYK_CHECK(std::fabs(crowd.activeAnchorCenter().z - static_cast<float>(activeCell.z) * WorldStreamer::kCellSizeMeters) < 1.0f);

    // 4. End-to-end 5-Act campaign traversal across all 6 relay nodes -> Act 5 verdict sealed
    MissionDirector director;
    WorldStreamer streamer(20290417U);
    const std::array<Vec3, 6> nodeCoords{{
        {0.0f, 3.2f, -48.0f},
        {24.0f, 4.0f, -12.0f},
        {0.0f, 3.5f, 360.0f},
        {18.0f, 12.0f, -355.0f},
        {370.0f, 5.5f, -20.0f},
        {-350.0f, 3.0f, 15.0f}
    }};
    for (const Vec3& target : nodeCoords) {
        player.restoreState({target.x, 0.0f, target.z}, 0.0f, 0.0f, 21.0f, 0.7f);
        RYK_CHECK(std::fabs(player.footPosition().x - target.x) < 1.0f);
        RYK_CHECK(std::fabs(player.footPosition().z - target.z) < 1.0f);
        streamer.update(player.footPosition(), 4U);
        director.triggerScanPulse(player.eyePosition());
        for (uint32_t t = 0U; t < 25U; ++t) {
            (void)director.update(0.05f, player.eyePosition());
        }
    }
    RYK_CHECK(director.allNodesDecrypted());
    RYK_CHECK(director.activeAct() == 5U);
    RYK_CHECK(director.isVerdictPending());
    RYK_CHECK(director.selectAct5Verdict(VerdictEnding::PublicBroadcast));
    RYK_CHECK(!director.isVerdictPending());
}

void testFroxelInverseExponentialSyncAndClosedLoopGpuAutoExposure() {
    using namespace ryokuen::graphics;

    // 1. Exact round-trip verification between volumetric_fog.comp exponential slices and post_agx_hdr.frag inverse lookup (Q78:A)
    constexpr float kCamNear = 0.12f;
    constexpr float kFogNear = 0.25f;
    constexpr float kFogMax = 180.0f;
    constexpr uint32_t kSlices = 32U;
    for (uint32_t z = 0U; z < kSlices; ++z) {
        const float tNorm = static_cast<float>(z + 1U) / static_cast<float>(kSlices);
        const float sliceWorldDist = kFogNear * std::pow(kFogMax / kFogNear, tNorm);
        const float revZ = kCamNear / sliceWorldDist;
        const float recoveredT = computeFroxelSliceZHost(revZ, kCamNear, kFogNear, kFogMax);
        RYK_CHECK(std::fabs(recoveredT - tNorm) < 1e-4f);
    }
    // NaN/0 depth safety clamps cleanly to [0, 1]
    RYK_CHECK(computeFroxelSliceZHost(0.0f, kCamNear, kFogNear, kFogMax) == 1.0f);
    RYK_CHECK(computeFroxelSliceZHost(std::numeric_limits<float>::quiet_NaN(), kCamNear, kFogNear, kFogMax) == 1.0f);

    // 2. Closed-loop 256-bin GPU auto-exposure reduce mirror (Q79:A)
    ExposureReducePushGpu params{
        -8.0f, 14.0f, 0.05f,
        3.0f, 1.15f,
        0.05f, 0.95f,
        0.18f, 0.25f, 4.0f,
        1.2f, 1U
    };

    // Bright daylight scene with 3% extreme black/white outlier bins -> trimmed mean rejects outliers
    std::array<uint32_t, 256> brightHist{};
    brightHist[1] = 300U;   // <5% dark outlier
    brightHist[200] = 9400U; // dominant bright daylight bin (~log2 lum = +3.0 -> lum ~ 8.0)
    brightHist[255] = 300U; // >95% specular spike outlier
    const ExposureStateGpu brightStep = evaluateAutoExposureReduceHost(brightHist, 2.0f, params);
    RYK_CHECK(brightStep.targetExposure < 0.5f);
    RYK_CHECK(brightStep.adaptedExposure < 2.0f);
    RYK_CHECK(brightStep.adaptedExposure >= 0.25f && brightStep.adaptedExposure <= 4.0f);

    // Asymmetric human-eye adaptation: dark->bright (adaptUpSpeed=3.0) moves faster than bright->dark (adaptDownSpeed=1.15)
    std::array<uint32_t, 256> darkHist{};
    darkHist[45] = 10000U; // dark alley bin
    const ExposureStateGpu toDark = evaluateAutoExposureReduceHost(darkHist, 0.5f, params);
    const ExposureStateGpu toBright = evaluateAutoExposureReduceHost(brightHist, 2.0f, params);
    const float fracToBright = std::fabs(toBright.adaptedExposure - 2.0f) / std::max(std::fabs(toBright.targetExposure - 2.0f), 1e-4f);
    const float fracToDark = std::fabs(toDark.adaptedExposure - 0.5f) / std::max(std::fabs(toDark.targetExposure - 0.5f), 1e-4f);
    RYK_CHECK(fracToBright > fracToDark * 1.8f);

    // Empty histogram & NaN prev exposure safely recover to cpuFallbackExposure
    std::array<uint32_t, 256> emptyHist{};
    const ExposureStateGpu emptyOut = evaluateAutoExposureReduceHost(emptyHist, std::numeric_limits<float>::quiet_NaN(), params);
    RYK_CHECK(std::fabs(emptyOut.adaptedExposure - params.cpuFallbackExposure) < 1e-4f);
}

void testEnergyConservingFresnelReflectionsAndQcomTileMemoryHeapProbe() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::math;

    // 1. Energy-conserving Fresnel reflection composite obeys roughness, grazing angle & FP16 ceiling (Q80:A)
    const Vec3 scene{0.5f, 0.4f, 0.35f};
    const Vec3 neonRefl{4.0f, 1.5f, 5.0f};
    const Vec3 smoothGrazing = compositeEnergyConservingReflectionHost(scene, neonRefl, 1.0f, 0.05f, 0.12f, true, 0.8f);
    const Vec3 smoothHeadOn  = compositeEnergyConservingReflectionHost(scene, neonRefl, 1.0f, 0.05f, 0.95f, true, 0.8f);
    const Vec3 roughSurface  = compositeEnergyConservingReflectionHost(scene, neonRefl, 1.0f, 0.85f, 0.12f, false, 0.8f);
    RYK_CHECK(smoothGrazing.z > smoothHeadOn.z);
    RYK_CHECK(smoothGrazing.z > roughSurface.z);
    RYK_CHECK(smoothGrazing.x <= 4096.0f && smoothGrazing.y <= 4096.0f && smoothGrazing.z <= 4096.0f);

    // Extreme HDR spike input must never blow up past FP16-safe 4096.0
    const Vec3 clamped = compositeEnergyConservingReflectionHost({100.0f, 100.0f, 100.0f}, {99999.0f, 99999.0f, 99999.0f},
                                                                 1.0f, 0.02f, 0.1f, true, 1.0f);
    RYK_CHECK(clamped.x <= 4096.0f && clamped.y <= 4096.0f && clamped.z <= 4096.0f);

    // 2. VK_QCOM_tile_memory_heap probe evaluation (Q81:A)
    VulkanProbeInput adreno825{};
    adreno825.apiVersion = (1U << 22U) | (3U << 12U);
    adreno825.deviceName = "Adreno (TM) 825";
    adreno825.hasLazilyAllocatedMemory = true;
    adreno825.hasDynamicRendering = true;
    adreno825.hasDynamicRenderingLocalRead = true;
    adreno825.hasQcomTileShading = true;
    adreno825.hasQcomTileMemoryHeap = true;
    adreno825.hasVulkanMemoryModel = true;
    adreno825.hasShaderFloatControls = true;
    adreno825.hasHostQueryReset = true;
    adreno825.hasDrawIndirectCount = true;
    const VulkanCapabilityDecision dec = evaluateVulkanCapabilities(adreno825);
    RYK_CHECK(dec.meetsMinimumBaseline);
    RYK_CHECK(dec.supportsQcomTileShading);
    RYK_CHECK(dec.supportsQcomTileMemoryHeap);
    RYK_CHECK(dec.summaryReason.find("QTileMem=1") != std::string::npos);

    // Verify RenderGraph DAG includes Phase 7 ReflectionDenoise & AutoExposureReduce passes
    ryokuen::core::RenderGraphSchedule sched{};
    sched.enableSelectiveRayQuery = true;
    const CompiledRenderGraph rg = buildRyokuenPhase3RenderGraph(2772U, 1280U, sched);
    RYK_CHECK(rg.valid);
    bool hasReflDenoise = false;
    bool hasExpReduce = false;
    for (const auto& p : rg.passes) {
        if (p.name == "Compute_ReflectionDenoise") hasReflDenoise = true;
        if (p.name == "Compute_AutoExposureReduce") hasExpReduce = true;
    }
    RYK_CHECK(hasReflDenoise);
    RYK_CHECK(hasExpReduce);
}

void testAndroid17SwapchainResizeGuardAndSaveWorldBoundsTamperRejection() {
    using namespace ryokuen::core;
    using namespace ryokuen::graphics;

    // 1. Android 17 App Bubbles / PiP minimized surface & OUT_OF_DATE thrash guard (Q82:A)
    const auto tinyBubble = evaluateSwapchainResizeGuard(32U, 32U, 2772U, 1280U, 0U);
    RYK_CHECK(tinyBubble.shouldSkipRendering);
    RYK_CHECK(!tinyBubble.shouldRecreateSwapchain);

    const auto validFoldable = evaluateSwapchainResizeGuard(2208U, 1840U, 2772U, 1280U, 0U);
    RYK_CHECK(!validFoldable.shouldSkipRendering);
    RYK_CHECK(validFoldable.shouldRecreateSwapchain);
    RYK_CHECK(validFoldable.clampedWidth == 2208U && validFoldable.clampedHeight == 1840U);

    const auto sameExtent = evaluateSwapchainResizeGuard(2772U, 1280U, 2772U, 1280U, 0U);
    RYK_CHECK(!sameExtent.shouldSkipRendering);
    RYK_CHECK(!sameExtent.shouldRecreateSwapchain);

    const auto thrashCap = evaluateSwapchainResizeGuard(2772U, 1280U, 2772U, 1280U, 4U);
    RYK_CHECK(thrashCap.shouldSkipRendering);
    RYK_CHECK(!thrashCap.shouldRecreateSwapchain);

    // 2. SaveSerializer fail-closed validation across full 2.25 km^2 bounds + NaN/Inf rejection (Q82:A)
    SaveStatePayload validOuter{};
    validOuter.activeChapter = 4U;
    validOuter.playerX = 715.0f;
    validOuter.playerY = 0.0f;
    validOuter.playerZ = -720.0f;
    validOuter.saveGeneration = 10ULL;
    const auto validBytes = SaveSerializer::serialize(validOuter);
    SaveStatePayload parsed{};
    RYK_CHECK(SaveSerializer::deserializeWithAntiRollback(validBytes, 10ULL, parsed));
    RYK_CHECK(std::fabs(parsed.playerX - 715.0f) < 1e-4f);
    RYK_CHECK(std::fabs(parsed.playerZ + 720.0f) < 1e-4f);

    SaveStatePayload outOfWorld = validOuter;
    outOfWorld.playerX = 780.0f; // > 735m playable seawall
    RYK_CHECK(!SaveSerializer::deserializeWithAntiRollback(SaveSerializer::serialize(outOfWorld), 1ULL, parsed));

    SaveStatePayload nanSave = validOuter;
    nanSave.playerZ = std::numeric_limits<float>::quiet_NaN();
    RYK_CHECK(!SaveSerializer::deserializeWithAntiRollback(SaveSerializer::serialize(nanSave), 1ULL, parsed));

    SaveStatePayload infSave = validOuter;
    infSave.playerYaw = std::numeric_limits<float>::infinity();
    RYK_CHECK(!SaveSerializer::deserializeWithAntiRollback(SaveSerializer::serialize(infSave), 1ULL, parsed));
}

void testZeroReallocationDrsViewportClampingAndParity() {
    using namespace ryokuen::graphics;

    // 1. Native 1.0x POCO F7 (2772x1280) must preserve exact full dimensions & non-bleed uvMax
    const DrsViewportState full = computeDrsViewport(2772U, 1280U, 1.0f);
    RYK_CHECK(full.renderWidth == 2772U && full.renderHeight == 1280U);
    RYK_CHECK(full.halfRenderWidth == 1386U && full.halfRenderHeight == 640U);
    RYK_CHECK(std::fabs(full.fullUvScaleX - 1.0f) < 1e-5f);
    RYK_CHECK(std::fabs(full.fullUvScaleY - 1.0f) < 1e-5f);
    RYK_CHECK(full.fullUvMaxX < 1.0f && full.fullUvMaxX > 0.999f);
    RYK_CHECK(full.halfUvMaxY < 1.0f && full.halfUvMaxY > 0.998f);

    // 2. Sweep thermal DRS range [0.50 .. 1.25] + NaN/Inf across phone, foldable & tiny resolutions
    const std::array<std::pair<uint32_t, uint32_t>, 4> sizes{{{2772U, 1280U}, {2208U, 1840U}, {1280U, 2772U}, {101U, 73U}}};
    const std::array<float, 7> scales{
        0.50f, 0.65f, 0.72f, 0.85f, 1.0f, 1.25f, std::numeric_limits<float>::quiet_NaN()
    };
    for (const auto& [dw, dh] : sizes) {
        for (float req : scales) {
            const DrsViewportState s = computeDrsViewport(dw, dh, req);
            RYK_CHECK(s.effectiveScale >= 0.65f && s.effectiveScale <= 1.0f);
            RYK_CHECK(s.renderWidth >= 2U && s.renderWidth <= dw);
            RYK_CHECK(s.renderHeight >= 2U && s.renderHeight <= dh);
            if (s.effectiveScale < 0.999f && dw > 2U && dh > 2U) {
                // Even-aligned render dimensions eliminate half-texel Hi-Z drift
                RYK_CHECK((s.renderWidth & 1U) == 0U);
                RYK_CHECK((s.renderHeight & 1U) == 0U);
            }
            RYK_CHECK(s.halfRenderWidth >= 1U && s.halfRenderWidth <= s.allocHalfWidth);
            RYK_CHECK(s.halfRenderHeight >= 1U && s.halfRenderHeight <= s.allocHalfHeight);
            // Strict bilinear non-bleeding invariant: uvMax < uvScale so linear sampling never touches texel renderWidth
            RYK_CHECK(s.fullUvMaxX < s.fullUvScaleX);
            RYK_CHECK(s.fullUvMaxY < s.fullUvScaleY);
            RYK_CHECK(s.halfUvMaxX < s.halfUvScaleX);
            RYK_CHECK(s.halfUvMaxY < s.halfUvScaleY);
            RYK_CHECK(s.fullUvMaxX >= 0.0f && s.fullUvMaxX <= 1.0f);
            RYK_CHECK(s.halfUvMaxY >= 0.0f && s.halfUvMaxY <= 1.0f);
        }
    }

    // 3. Verify 0.65x DRS achieves >55% pixel area savings on POCO F7 (2772x1280)
    const DrsViewportState low = computeDrsViewport(2772U, 1280U, 0.65f);
    const double areaRatio = (static_cast<double>(low.renderWidth) * low.renderHeight) /
                             (static_cast<double>(low.displayWidth) * low.displayHeight);
    RYK_CHECK(areaRatio < 0.43 && areaRatio > 0.41);
}

void testDynamicCsmCascadePolicyAndVehiclePedestrianBounds() {
    using namespace ryokuen::core;
    using namespace ryokuen::graphics;
    using namespace ryokuen::world;

    // 1. Dynamic vehicle & 16-bone skinned pedestrian shadow casters enabled ONLY on Cascades 0..1 for Nominal/Light/Moderate (Q85:A)
    RYK_CHECK(shouldRenderDynamicShadowsForCascade(0U, ThermalTier::Nominal, true));
    RYK_CHECK(shouldRenderDynamicShadowsForCascade(1U, ThermalTier::Nominal, true));
    RYK_CHECK(shouldRenderDynamicShadowsForCascade(0U, ThermalTier::Light, true));
    RYK_CHECK(shouldRenderDynamicShadowsForCascade(1U, ThermalTier::Moderate, true));
    RYK_CHECK(!shouldRenderDynamicShadowsForCascade(2U, ThermalTier::Nominal, true));
    RYK_CHECK(!shouldRenderDynamicShadowsForCascade(3U, ThermalTier::Nominal, true));
    RYK_CHECK(!shouldRenderDynamicShadowsForCascade(0U, ThermalTier::Severe, true));
    RYK_CHECK(!shouldRenderDynamicShadowsForCascade(1U, ThermalTier::Severe, true));
    RYK_CHECK(!shouldRenderDynamicShadowsForCascade(0U, ThermalTier::Nominal, false));

    // 2. Verify ShadowDynamicPushGpu & dynamic rig bounds fit Vulkan 128B guaranteed push-constant minimum
    static_assert(sizeof(ShadowDynamicPushGpu) == 80U);
    const DynamicRigAssets rigs = generateDynamicRigAssets();
    RYK_CHECK(!rigs.vehicleVertices.empty() && !rigs.vehicleIndices.empty());
    RYK_CHECK(!rigs.pedestrianSkinnedVertices.empty() && !rigs.pedestrianIndices.empty());
    for (uint32_t idx : rigs.vehicleIndices) {
        RYK_CHECK(idx < rigs.vehicleVertices.size());
    }
    for (uint32_t idx : rigs.pedestrianIndices) {
        RYK_CHECK(idx < rigs.pedestrianSkinnedVertices.size());
    }
}

void testDirectionalSpotConeHeadlightTaillightAndIsotropicSentinel() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::math;
    using namespace ryokuen::world;

    static_assert(sizeof(CityLightGpu) == 48U);

    const Vec3 lightPos{0.0f, 0.8f, 0.0f};
    const Vec3 fwdDir = normalize({0.0f, -0.12f, -1.0f});
    constexpr float kCos26 = 0.898794f;

    // Directly along forward headlight axis -> full intensity (1.0)
    const float onAxis = computeSpotConeAttenuation(lightPos, fwdDir, kCos26, lightPos + fwdDir * 12.0f);
    RYK_CHECK(onAxis > 0.99f);

    // Strictly behind headlight -> strictly zero (eliminates backward leakage)
    const float behind = computeSpotConeAttenuation(lightPos, fwdDir, kCos26, lightPos - fwdDir * 10.0f);
    RYK_CHECK(behind == 0.0f);

    // 90 degrees off axis -> strictly zero
    const float sideways = computeSpotConeAttenuation(lightPos, fwdDir, kCos26, {10.0f, 0.8f, 0.0f});
    RYK_CHECK(sideways == 0.0f);

    // Mid-penumbra (~22 deg off axis: cos(22 deg) ~ 0.927 inside [0.8988, 0.9342]) -> strictly smooth (0, 1)
    const Vec3 penumbraPos = lightPos + normalize({0.3746f, -0.111f, -0.9205f}) * 10.0f;
    const float penumbra = computeSpotConeAttenuation(lightPos, fwdDir, kCos26, penumbraPos);
    RYK_CHECK(penumbra > 0.05f && penumbra < 0.99f);

    // Isotropic point-light sentinel (cosOuter <= -1.0) shines 1.0 in every direction
    RYK_CHECK(computeSpotConeAttenuation(lightPos, {0.0f, -1.0f, 0.0f}, -2.0f, {10.0f, 5.0f, 10.0f}) == 1.0f);
    RYK_CHECK(computeSpotConeAttenuation(lightPos, {0.0f, -1.0f, 0.0f}, -2.0f, {-10.0f, -2.0f, -10.0f}) == 1.0f);
    RYK_CHECK(computeSpotConeAttenuation(lightPos, {0.0f, -1.0f, 0.0f}, std::numeric_limits<float>::quiet_NaN(), {5.0f, 0.0f, 0.0f}) == 1.0f);
}

void testAAudioHotPlugRecoveryStateMachineAndRetryCap() {
    using namespace ryokuen::audio;

    // 1. Pure bounded exponential-backoff reconnect controller (Q87:A)
    AudioReconnectController ctrl;
    RYK_CHECK(!ctrl.isDisconnectPending());
    RYK_CHECK(!ctrl.shouldAttemptReconnect(0.05f));

    ctrl.notifyDisconnect();
    RYK_CHECK(ctrl.isDisconnectPending());
    RYK_CHECK(ctrl.disconnectCount() == 1U);
    // Initial 0.25s cooldown suppresses immediate reconnect spin
    RYK_CHECK(!ctrl.shouldAttemptReconnect(0.10f));
    RYK_CHECK(ctrl.shouldAttemptReconnect(0.20f));

    // Successful reconnect resets attempts & increments recovery counter
    ctrl.recordReconnectResult(true);
    RYK_CHECK(!ctrl.isDisconnectPending());
    RYK_CHECK(ctrl.successfulRecoveries() == 1U);
    RYK_CHECK(ctrl.attemptsRemaining() == AudioReconnectController::kMaxReconnectAttempts);

    // Persistent HAL failure must exhaust cleanly after kMaxReconnectAttempts (8) without infinite retry loop
    ctrl.notifyDisconnect();
    uint32_t attempts = 0U;
    for (uint32_t step = 0U; step < 500U; ++step) {
        if (ctrl.shouldAttemptReconnect(0.10f)) {
            ++attempts;
            ctrl.recordReconnectResult(false);
        }
    }
    RYK_CHECK(attempts == AudioReconnectController::kMaxReconnectAttempts);
    RYK_CHECK(ctrl.isExhausted());
    RYK_CHECK(!ctrl.shouldAttemptReconnect(0.50f));

    // 2. SpatialAudioEngine end-to-end off-callback disconnect -> pollRecovery cycle
    SpatialAudioEngine engine;
    RYK_CHECK(engine.start());
    RYK_CHECK(engine.isRunning());
    engine.notifyStreamDisconnected();
    RYK_CHECK(!engine.isRunning());
    // Must wait through initial cooldown before recovering
    RYK_CHECK(!engine.pollRecovery(0.05f));
    bool recovered = false;
    for (uint32_t i = 0U; i < 10U; ++i) {
        if (engine.pollRecovery(0.05f)) {
            recovered = true;
            break;
        }
    }
    RYK_CHECK(recovered);
    RYK_CHECK(engine.isRunning());
    RYK_CHECK(engine.reconnectRecoveryCount() == 1U);
    RYK_CHECK(engine.disconnectEventCount() == 1U);

    // Explicit stop clears pending disconnect (background audio hardening)
    engine.notifyStreamDisconnected();
    engine.stop();
    RYK_CHECK(!engine.pollRecovery(0.50f));
    RYK_CHECK(!engine.isRunning());
}

void testFrameSlotIsolationAndDoubleBufferingInvariants() {
    using namespace ryokuen::graphics;

    // 1. Verify 2x2 (frameSlot x pingPongB) descriptor slot bijectivity across kFramesInFlight=2 (Q90:A)
    std::array<bool, 4> seen{};
    for (uint32_t f = 0U; f < 2U; ++f) {
        for (uint32_t pp = 0U; pp < 2U; ++pp) {
            const uint32_t idx = computeDescriptorPingPongIndex(f, pp == 1U, 2U);
            RYK_CHECK(idx < 4U);
            RYK_CHECK(!seen[idx]);
            seen[idx] = true;
        }
    }
    for (bool s : seen) {
        RYK_CHECK(s);
    }
    // Wrap-around safety for large frame indices & zero framesInFlight guard
    RYK_CHECK(computeDescriptorPingPongIndex(2U, false, 2U) == 0U);
    RYK_CHECK(computeDescriptorPingPongIndex(3U, true, 2U) == 3U);
    RYK_CHECK(computeDescriptorPingPongIndex(5U, true, 0U) == 1U);

    // 2. Verify all Phase 9 UBO & Push-Constant ABI sizes fit within 512B compute stride / 128B Vulkan minimum
    static_assert(sizeof(CullUniformsGpu) == 224U);
    static_assert(sizeof(GtaoUniformsGpu) == 256U);
    static_assert(sizeof(HiZPushGpu) == 32U);
    RYK_CHECK(sizeof(CullUniformsGpu) <= 512U);
    RYK_CHECK(sizeof(GtaoUniformsGpu) <= 512U);
    RYK_CHECK(sizeof(SsrUniformsGpu) <= 512U);
    RYK_CHECK(sizeof(FroxelUniformsGpu) <= 512U);
    RYK_CHECK(sizeof(HiZPushGpu) <= 128U);
}

void testConservativeHiZOcclusionCullingAndFailOpenGuard() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::math;

    // 1. Fail-open guard policy (frame 0/invalid, DRS change, >6m teleport, >8 deg snap turn) (Q91:A)
    HiZOcclusionGuardInput ok{};
    ok.prevHiZValid = true;
    ok.currRenderWidth = 2356U;
    ok.currRenderHeight = 1088U;
    ok.prevRenderWidth = 2356U;
    ok.prevRenderHeight = 1088U;
    ok.prevCameraPos = {0.0f, 1.7f, 0.0f};
    ok.currCameraPos = {0.2f, 1.7f, -0.5f};
    ok.prevCameraForward = {0.0f, 0.0f, -1.0f};
    ok.currCameraForward = normalize({0.03f, 0.0f, -1.0f}); // ~1.7 deg turn
    RYK_CHECK(shouldEnableHiZOcclusionCulling(ok));

    HiZOcclusionGuardInput invalidHiZ = ok;
    invalidHiZ.prevHiZValid = false;
    RYK_CHECK(!shouldEnableHiZOcclusionCulling(invalidHiZ));

    HiZOcclusionGuardInput drsChanged = ok;
    drsChanged.currRenderWidth = 1940U;
    RYK_CHECK(!shouldEnableHiZOcclusionCulling(drsChanged));

    HiZOcclusionGuardInput teleport = ok;
    teleport.currCameraPos = {10.0f, 1.7f, 0.0f}; // 10m jump > 6m threshold
    RYK_CHECK(!shouldEnableHiZOcclusionCulling(teleport));

    HiZOcclusionGuardInput snapTurn = ok;
    snapTurn.currCameraForward = normalize({0.35f, 0.0f, -1.0f}); // ~19 deg turn > 8.1 deg threshold
    RYK_CHECK(!shouldEnableHiZOcclusionCulling(snapTurn));

    // 2. Conservative 8-corner AABB projection & Reverse-Z occlusion check across pre-rotations
    const Vec3 camPos{0.0f, 2.0f, 0.0f};
    const Mat4 view = lookAt(camPos, {0.0f, 2.0f, -10.0f}, {0.0f, 1.0f, 0.0f});
    const Mat4 proj = perspectiveReverseZ(70.0f * kDegToRad, 16.0f / 9.0f, 0.12f, 900.0f);
    const Mat4 vp = multiply(proj, view);

    // Distant centered building cluster at z = -80m, radius = 6m
    // Reverse-Z depth of closest face (~74m) is ~0.12/74 = 0.00162
    const HiZOcclusionProbeResult behindWall = evaluateConservativeHiZOcclusionHost(
        vp, camPos, {0.0f, 2.0f, -80.0f}, 6.0f, 1386U, 640U, 4U, 0.020f); // occluder wall at ~6m
    RYK_CHECK(behindWall.testable);
    RYK_CHECK(behindWall.occluded);
    RYK_CHECK(behindWall.selectedMip >= 0.0f && behindWall.selectedMip <= 4.0f);

    // Same cluster in front of distant occluder (occluder at ~300m -> revZ = 0.0004): MUST NOT cull
    const HiZOcclusionProbeResult inFront = evaluateConservativeHiZOcclusionHost(
        vp, camPos, {0.0f, 2.0f, -80.0f}, 6.0f, 1386U, 640U, 4U, 0.0004f);
    RYK_CHECK(inFront.testable);
    RYK_CHECK(!inFront.occluded);

    // Sky/unoccluded background (minOccluder == 0.0): MUST NOT cull
    const HiZOcclusionProbeResult againstSky = evaluateConservativeHiZOcclusionHost(
        vp, camPos, {0.0f, 2.0f, -80.0f}, 6.0f, 1386U, 640U, 4U, 0.0f);
    RYK_CHECK(againstSky.testable);
    RYK_CHECK(!againstSky.occluded);

    // Cluster containing/near camera: MUST fail-open (not testable, not occluded)
    const HiZOcclusionProbeResult nearCam = evaluateConservativeHiZOcclusionHost(
        vp, camPos, {0.0f, 2.0f, -4.0f}, 6.0f, 1386U, 640U, 4U, 0.50f);
    RYK_CHECK(!nearCam.testable && !nearCam.occluded);

    // Cluster touching screen edge: MUST fail-open to avoid edge pop-in
    const HiZOcclusionProbeResult edgeCluster = evaluateConservativeHiZOcclusionHost(
        vp, camPos, {75.0f, 2.0f, -80.0f}, 12.0f, 1386U, 640U, 4U, 0.50f);
    RYK_CHECK(!edgeCluster.testable && !edgeCluster.occluded);
}

void testCsmCascadeBorderBlendAndContactShadowThermalGate() {
    using namespace ryokuen::core;
    using namespace ryokuen::graphics;

    const std::array<float, 4> splits{12.0f, 34.0f, 80.0f, 165.0f};
    uint32_t c0 = 0U;
    uint32_t c1 = 0U;

    // Inner 85% of Cascade 0 (0..10.2m): zero blend overhead
    const float wInner = computeCsmCascadeBlendWeightHost(5.0f, splits, c0, c1);
    RYK_CHECK(c0 == 0U && c1 == 1U && wInner == 0.0f);

    // Outer 15% border band of Cascade 0 (10.2..12.0m): monotonic 0 -> 1 smoothstep
    float prevW = 0.0f;
    for (int i = 1; i <= 10; ++i) {
        const float d = 10.2f + (1.8f * static_cast<float>(i) / 10.0f) - 0.001f;
        const float w = computeCsmCascadeBlendWeightHost(d, splits, c0, c1);
        RYK_CHECK(c0 == 0U && c1 == 1U);
        RYK_CHECK(w >= prevW && w <= 1.0f);
        prevW = w;
    }
    RYK_CHECK(prevW > 0.95f);

    // Outer 15% of Cascade 1 (30.7..34.0m) blends 1 -> 2
    const float wMid12 = computeCsmCascadeBlendWeightHost(32.35f, splits, c0, c1);
    RYK_CHECK(c0 == 1U && c1 == 2U && wMid12 > 0.45f && wMid12 < 0.55f);

    // Cascade 3 never blends past max cascade
    const float wLast = computeCsmCascadeBlendWeightHost(150.0f, splits, c0, c1);
    RYK_CHECK(c0 == 3U && c1 == 3U && wLast == 0.0f);

    // Reverse-Z Contact Shadow thermal & daylight gate (Q92:A)
    RYK_CHECK(computeContactShadowStrengthHost(ThermalTier::Nominal, true, 0.50f) > 0.50f);
    RYK_CHECK(computeContactShadowStrengthHost(ThermalTier::Light, true, 0.50f) > 0.35f);
    RYK_CHECK(computeContactShadowStrengthHost(ThermalTier::Moderate, true, 0.50f) == 0.0f);
    RYK_CHECK(computeContactShadowStrengthHost(ThermalTier::Severe, true, 0.50f) == 0.0f);
    RYK_CHECK(computeContactShadowStrengthHost(ThermalTier::Nominal, false, 0.50f) == 0.0f);
    RYK_CHECK(computeContactShadowStrengthHost(ThermalTier::Nominal, true, -0.10f) == 0.0f);
}

void testContextOpticsDofRainLensClampingAndPhasePacking() {
    using namespace ryokuen::core;
    using namespace ryokuen::graphics;

    // 1. Nominal tier with rain + visor scanner active -> gentle DoF + perimeter rain lens + HDR bit preserved (Q93:A)
    const PostOpticsDecision scanRain = computePostOpticsPolicyHost(
        ThermalTier::Nominal, 0.95f, 3.0f, true, true, 12.5f);
    RYK_CHECK((scanRain.packedHdrModeAndRainPhase & 1U) == 1U);
    RYK_CHECK(((scanRain.packedHdrModeAndRainPhase >> 8U) & 0xFFFFU) == 1500U); // 12.5 * 120 = 1500
    RYK_CHECK(scanRain.dofFocusDepth > 0.01f && scanRain.dofFocusDepth < 0.02f);
    RYK_CHECK(scanRain.dofAperture > 0.0f && scanRain.dofAperture <= 18.0f);
    RYK_CHECK(scanRain.rainLensStrength > 0.45f && scanRain.rainLensStrength <= 0.65f);

    // 2. Nominal tier driving at 30 m/s in dry weather -> driving DoF active, rain lens off, SDR bit 0 == 0
    const PostOpticsDecision fastDry = computePostOpticsPolicyHost(
        ThermalTier::Nominal, 0.05f, 30.0f, false, false, 4.0f);
    RYK_CHECK((fastDry.packedHdrModeAndRainPhase & 1U) == 0U);
    RYK_CHECK(fastDry.dofFocusDepth > 0.004f && fastDry.dofFocusDepth < 0.01f);
    RYK_CHECK(fastDry.dofAperture > 4.0f && fastDry.dofAperture <= 12.0f);
    RYK_CHECK(fastDry.rainLensStrength == 0.0f);

    // 3. Light / Moderate / Severe tiers strictly disable both DoF and rain lens droplets while preserving HDR bit
    for (ThermalTier t : {ThermalTier::Light, ThermalTier::Moderate, ThermalTier::Severe}) {
        const PostOpticsDecision gated = computePostOpticsPolicyHost(t, 1.0f, 40.0f, true, true, 50.0f);
        RYK_CHECK((gated.packedHdrModeAndRainPhase & 1U) == 1U);
        RYK_CHECK(gated.dofFocusDepth == 0.0f);
        RYK_CHECK(gated.dofAperture == 0.0f);
        RYK_CHECK(gated.rainLensStrength == 0.0f);
    }

    // 4. Phase wrap-around safety after long play sessions (> 10 hours)
    const PostOpticsDecision longSession = computePostOpticsPolicyHost(
        ThermalTier::Nominal, 0.8f, 0.0f, false, true, 40000.0f);
    RYK_CHECK((longSession.packedHdrModeAndRainPhase & 1U) == 1U);
    RYK_CHECK(((longSession.packedHdrModeAndRainPhase >> 8U) & 0xFFFFU) < 65536U);
}

void testPhase10TemporalReflectionAccumulationAndVarianceClip() {
    using namespace ryokuen::graphics;

    static_assert(sizeof(ReflDenoisePushGpu) == 96U);
    static_assert(sizeof(FroxelUniformsGpu) == 224U);

    // 1. Steady pixel with extreme outlier previous history -> clamped strictly inside 3x3 variance box (ghost suppression, Q96:A)
    TemporalReflectionInput in{};
    in.spatialRgb = {1.0f, 1.2f, 1.4f};
    in.spatialConf = 0.85f;
    in.neighborhoodMean = {1.0f, 1.2f, 1.4f};
    in.neighborhoodStdDev = {0.2f, 0.2f, 0.2f};
    in.prevHistoryRgb = {80.0f, 90.0f, 100.0f}; // Ghost highlight from fast-passing vehicle
    in.prevHistoryConf = 0.90f;
    in.currUv = {0.5f, 0.5f};
    in.velocityUv = {0.0f, 0.0f};
    in.centerRoughness = 0.10f;
    in.spatialWeightSum = 0.85f;
    in.temporalAlpha = 0.14f;
    in.varianceGamma = 1.35f;
    in.resetHistory = false;

    const TemporalReflectionResult clamped = evaluateTemporalReflectionHost(in);
    RYK_CHECK(clamped.usedHistory);
    RYK_CHECK(clamped.rgb.x <= 1.0f + 1.35f * 0.2f + 1e-3f);
    RYK_CHECK(clamped.rgb.y <= 1.2f + 1.35f * 0.2f + 1e-3f);
    RYK_CHECK(clamped.rgb.z <= 1.4f + 1.35f * 0.2f + 1e-3f);
    RYK_CHECK(clamped.effectiveAlpha >= 0.08f && clamped.effectiveAlpha <= 0.92f);

    // 2. Rapid motion increases effective alpha (faster adaptation, reduced smearing)
    TemporalReflectionInput fastMove = in;
    fastMove.velocityUv = {0.06f, 0.04f};
    const TemporalReflectionResult moved = evaluateTemporalReflectionHost(fastMove);
    RYK_CHECK(moved.usedHistory);
    RYK_CHECK(moved.effectiveAlpha > clamped.effectiveAlpha + 0.15f);

    // 3. Out-of-bounds reprojected UV -> rejects history cleanly
    TemporalReflectionInput oob = in;
    oob.currUv = {0.01f, 0.5f};
    oob.velocityUv = {0.05f, 0.0f}; // prevU = -0.04 < 0.002
    const TemporalReflectionResult oobRes = evaluateTemporalReflectionHost(oob);
    RYK_CHECK(!oobRes.usedHistory && oobRes.effectiveAlpha == 1.0f);
    RYK_CHECK(std::fabs(oobRes.rgb.x - in.spatialRgb.x) < 1e-4f);

    // 4. Fail-open resetHistory OR low spatial weightSum (silhouette disocclusion) -> bypasses history
    TemporalReflectionInput resetIn = in;
    resetIn.resetHistory = true;
    const TemporalReflectionResult resetRes = evaluateTemporalReflectionHost(resetIn);
    RYK_CHECK(!resetRes.usedHistory && resetRes.effectiveAlpha == 1.0f);

    TemporalReflectionInput disocc = in;
    disocc.spatialWeightSum = 0.05f;
    const TemporalReflectionResult disoccRes = evaluateTemporalReflectionHost(disocc);
    RYK_CHECK(!disoccRes.usedHistory && disoccRes.effectiveAlpha == 1.0f);

    // 5. Non-finite / overflow radiance values clamped cleanly to FP16-safe <= 4096.0
    TemporalReflectionInput badIn = in;
    badIn.prevHistoryRgb = {std::numeric_limits<float>::infinity(), 99999.0f, -10.0f};
    const TemporalReflectionResult safeRes = evaluateTemporalReflectionHost(badIn);
    RYK_CHECK(std::isfinite(safeRes.rgb.x) && safeRes.rgb.x >= 0.0f && safeRes.rgb.x <= 4096.0f);
    RYK_CHECK(std::isfinite(safeRes.rgb.y) && safeRes.rgb.y >= 0.0f && safeRes.rgb.y <= 4096.0f);
    RYK_CHECK(std::isfinite(safeRes.rgb.z) && safeRes.rgb.z >= 0.0f && safeRes.rgb.z <= 4096.0f);
}

void testPhase10TemporalFroxelReprojectionAndPreRotation() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::math;

    // 1. Temporal Froxel fail-open guard: valid small step vs invalid/teleport/snap-turn/range-change (Q97:A)
    FroxelTemporalGuardInput ok{};
    ok.prevFroxelValid = true;
    ok.prevCameraPos = {0.0f, 2.0f, 0.0f};
    ok.currCameraPos = {0.4f, 2.0f, -0.8f};
    ok.prevCameraForward = {0.0f, 0.0f, -1.0f};
    ok.currCameraForward = normalize({0.05f, 0.0f, -1.0f});
    ok.prevFogMaxDist = 180.0f;
    ok.currFogMaxDist = 180.0f;
    RYK_CHECK(shouldEnableTemporalFroxelHistory(ok));

    FroxelTemporalGuardInput firstFrame = ok;
    firstFrame.prevFroxelValid = false;
    RYK_CHECK(!shouldEnableTemporalFroxelHistory(firstFrame));

    FroxelTemporalGuardInput teleport = ok;
    teleport.currCameraPos = {0.0f, 2.0f, -25.0f}; // > 8m jump
    RYK_CHECK(!shouldEnableTemporalFroxelHistory(teleport));

    FroxelTemporalGuardInput snapTurn = ok;
    snapTurn.currCameraForward = normalize({0.65f, 0.0f, -1.0f}); // > 18 deg turn
    RYK_CHECK(!shouldEnableTemporalFroxelHistory(snapTurn));

    FroxelTemporalGuardInput rangeShift = ok;
    rangeShift.currFogMaxDist = 140.0f;
    RYK_CHECK(!shouldEnableTemporalFroxelHistory(rangeShift));

    // 2. Exact 3D Froxel world-to-UVW reprojection across all 4 Vulkan Pre-Rotation transforms (0/90/180/270 deg)
    const Vec3 camPos{0.0f, 2.0f, 0.0f};
    const Mat4 view = lookAt(camPos, {0.0f, 2.0f, -10.0f}, {0.0f, 1.0f, 0.0f});
    const float fogNear = 0.25f;
    const float fogMax = 180.0f;
    for (uint32_t preRot : {0x01U, 0x02U, 0x04U, 0x08U}) {
        const Mat4 rawProj = perspectiveReverseZ(70.0f * kDegToRad, 16.0f / 9.0f, 0.12f, 600.0f);
        const Mat4 proj = multiply(preRotationClipMatrix(preRot), rawProj);
        const Mat4 prevVp = multiply(proj, view);

        // World point straight ahead at distance = 25.0m -> clip.w == 25.0 regardless of pre-rotation
        const Vec3 samplePt{0.0f, 2.0f, -25.0f};
        const FroxelReprojectionResult r = evaluateTemporalFroxelReprojectionHost(prevVp, samplePt, fogNear, fogMax);
        RYK_CHECK(r.valid);
        RYK_CHECK(std::fabs(r.prevUvw.x - 0.5f) < 1e-3f);
        RYK_CHECK(std::fabs(r.prevUvw.y - 0.5f) < 1e-3f);
        RYK_CHECK(std::fabs(r.prevLinearDist - 25.0f) < 1e-2f);

        const float expectedZ = std::log(25.0f / fogNear) / std::log(fogMax / fogNear);
        RYK_CHECK(std::fabs(r.prevUvw.z - expectedZ) < 1e-4f);

        // Behind camera or beyond fogMax -> rejected cleanly
        const FroxelReprojectionResult behind = evaluateTemporalFroxelReprojectionHost(prevVp, {0.0f, 2.0f, 5.0f}, fogNear, fogMax);
        RYK_CHECK(!behind.valid);
        const FroxelReprojectionResult tooFar = evaluateTemporalFroxelReprojectionHost(prevVp, {0.0f, 2.0f, -240.0f}, fogNear, fogMax);
        RYK_CHECK(!tooFar.valid);
    }
}

void testPhase10StrictKtx2MultiMipAndBoundsSecurity() {
    using namespace ryokuen::assets;

    auto readBinFile = [](const char* path, std::vector<std::byte>& out) -> bool {
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) return false;
        const auto sz = ifs.tellg();
        if (sz <= 0) return false;
        out.resize(static_cast<size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        ifs.read(reinterpret_cast<char*>(out.data()), sz);
        return static_cast<bool>(ifs);
    };

    // 1. Live on-disk 3-mip ASTC 4x4 KTX2 passes strict multi-mip extraction (Q99:A, Q100:A)
    std::vector<std::byte> ktxBytes;
    RYK_CHECK(readBinFile("app/src/main/assets/textures/asphalt_wet_astc4x4.ktx2", ktxBytes));
    ParsedKtx2Image parsed{};
    RYK_CHECK(parseKtx2ImageStrict(ktxBytes, parsed));
    RYK_CHECK(parsed.header.isAstcLdr && parsed.header.vkFormat == 157U);
    RYK_CHECK(parsed.header.pixelWidth == 16U && parsed.header.pixelHeight == 16U);
    RYK_CHECK(parsed.mips.size() == 3U);
    RYK_CHECK(parsed.mips[0].width == 16U && parsed.mips[0].byteLength == 256U);
    RYK_CHECK(parsed.mips[1].width == 8U && parsed.mips[1].byteLength == 64U);
    RYK_CHECK(parsed.mips[2].width == 4U && parsed.mips[2].byteLength == 16U);
    RYK_CHECK(parsed.totalPayloadBytes == 336U);

    // 2. Truncated payload -> fail-closed rejection
    std::vector<std::byte> truncated(ktxBytes.begin(), ktxBytes.end() - 4);
    ParsedKtx2Image bad{};
    RYK_CHECK(!parseKtx2ImageStrict(truncated, bad));

    // 3. Tampered mip0 byteOffset pointing inside header/level table (< 152) -> fail-closed rejection
    std::vector<std::byte> badOffset = ktxBytes;
    const uint64_t illegalOff = 40ULL;
    std::memcpy(badOffset.data() + 80U, &illegalOff, sizeof(illegalOff));
    RYK_CHECK(!parseKtx2ImageStrict(badOffset, bad));

    // 4. Tampered mip1 overlapping mip0 payload -> fail-closed rejection
    std::vector<std::byte> overlap = ktxBytes;
    const uint64_t mip0Start = 160ULL;
    std::memcpy(overlap.data() + 80U + 24U, &mip0Start, sizeof(mip0Start));
    RYK_CHECK(!parseKtx2ImageStrict(overlap, bad));

    // 5. Tampered uncompressedByteLength mismatch -> fail-closed rejection
    std::vector<std::byte> badUncomp = ktxBytes;
    const uint64_t wrongLen = 512ULL;
    std::memcpy(badUncomp.data() + 80U + 16U, &wrongLen, sizeof(wrongLen));
    RYK_CHECK(!parseKtx2ImageStrict(badUncomp, bad));

    // 6. Unsupported supercompressionScheme (e.g. BasisLZ=1) -> fail-closed rejection
    std::vector<std::byte> badSuper = ktxBytes;
    const uint32_t superComp = 1U;
    std::memcpy(badSuper.data() + 44U, &superComp, sizeof(superComp));
    RYK_CHECK(!parseKtx2ImageStrict(badSuper, bad));

    // 7. Strict payload budget cap rejection (maxTotalPayloadBytes = 200 < 336)
    RYK_CHECK(!parseKtx2ImageStrict(ktxBytes, bad, 200U));
}

void testPhase10DepthOccludedParallaxRainAndHlodAerial() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::math;

    // 1. Open sky in rain passes all 3 parallax depth layers (mask == 0b111, Q98:A)
    const Vec3 openStreet{0.0f, 1.7f, 0.0f};
    const Vec3 fwd{0.0f, 0.0f, -1.0f};
    RYK_CHECK(evaluateParallaxRainLayerMaskHost(openStreet, fwd, 500.0f, 0.85f) == 0b111U);

    // 2. Close foreground wall at 2.0m occludes ALL 3 rain layers (mask == 0)
    RYK_CHECK(evaluateParallaxRainLayerMaskHost(openStreet, fwd, 2.0f, 0.85f) == 0U);

    // 3. Mid-distance building at 7.0m passes only near layer 0 (3.8m), occludes layers 1 & 2 (9.5m, 17.5m)
    RYK_CHECK(evaluateParallaxRainLayerMaskHost(openStreet, fwd, 7.0f, 0.85f) == 0b001U);

    // 4. Dry weather disables all rain layers
    RYK_CHECK(evaluateParallaxRainLayerMaskHost(openStreet, fwd, 500.0f, 0.05f) == 0U);

    // 5. Underpass shelter at z=-55m, y<10.5m masks out rain layers inside the covered concrete overpass
    const Vec3 underpassCenter{0.0f, 2.0f, -55.0f};
    RYK_CHECK(isPointInsideUnderpassShelter(underpassCenter));
    RYK_CHECK(!isPointInsideUnderpassShelter({0.0f, 15.0f, -55.0f})); // Above overpass deck is open sky
    // Looking up inside overpass -> completely masked (0)
    RYK_CHECK(evaluateParallaxRainLayerMaskHost(underpassCenter, normalize({0.0f, 0.45f, -0.89f}), 500.0f, 0.9f) == 0U);
    // Looking horizontally out of overpass -> near 3.8m layer inside overpass (-58.8m) is masked, outer 9.5m/17.5m visible
    RYK_CHECK(evaluateParallaxRainLayerMaskHost(underpassCenter, fwd, 500.0f, 0.9f) == 0b110U);

    // 6. HLOD horizon aerial fade increases monotonically with distance and is stronger near street base & in rain
    const float nearFade = computeHlodHorizonFadeHost(140.0f, 10.0f, 0.0f);
    const float midFade = computeHlodHorizonFadeHost(320.0f, 10.0f, 0.0f);
    const float farBaseFade = computeHlodHorizonFadeHost(560.0f, 4.0f, 0.8f);
    const float farCrownFade = computeHlodHorizonFadeHost(560.0f, 60.0f, 0.8f);
    RYK_CHECK(nearFade == 0.0f);
    RYK_CHECK(midFade > nearFade && farBaseFade > midFade);
    RYK_CHECK(farBaseFade > farCrownFade && farBaseFade <= 0.85f);
}

void testPhase11HierarchicalHiZSsrAndTdrBounds() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::math;

    // 1. Hierarchical Reverse-Z Hi-Z skipping across open space -> hits distant wall at mip 0 cleanly (Q102:A)
    struct SceneCtx {
        float wallUvX;
        float wallRevZ;
        bool observedOutOfDrs;
        float maxDrsU;
        float maxDrsV;
    };
    auto sampleWall = [](Vec2 drsUv, uint32_t mip, const void* rawCtx) noexcept -> float {
        const auto* ctx = static_cast<const SceneCtx*>(rawCtx);
        // Coarse mip conservatively stores the max (closest) Reverse-Z across its footprint
        const float cellSpan = static_cast<float>(1U << mip) / 640.0f;
        const float logicalU = drsUv.x / std::max(ctx->maxDrsU, 1e-4f);
        if (logicalU + cellSpan >= ctx->wallUvX && logicalU - cellSpan <= ctx->wallUvX + 0.03f) {
            return ctx->wallRevZ;
        }
        return 0.05f; // Distant sky/floor background in Reverse-Z
    };

    SceneCtx wallCtx{0.72f, 0.36f, false, 0.80f, 0.80f};
    HiZSsrTraversalInput hitIn{};
    hitIn.rayStartUvZ = {0.20f, 0.50f, 0.50f};
    hitIn.rayEndUvZ = {0.90f, 0.50f, 0.30f};
    hitIn.halfRenderWidth = 640U;
    hitIn.halfRenderHeight = 360U;
    hitIn.maxHiZMip = 4U;
    hitIn.thickness = 0.045f;
    hitIn.drsHalfUvScale = {0.80f, 0.80f};
    hitIn.drsHalfUvMax = {0.799f, 0.799f};
    hitIn.sampleClosestReverseZ = sampleWall;
    hitIn.sampleCtx = &wallCtx;

    const auto hitRes = evaluateHiZSsrTraversalHost(hitIn);
    RYK_CHECK(hitRes.hit);
    RYK_CHECK(hitRes.stepsExecuted <= kMaxHiZSsrSteps);
    RYK_CHECK(hitRes.maxMipReached >= 2U); // Ascended Hi-Z hierarchy across open space
    RYK_CHECK(hitRes.clampedToDrsBounds);
    RYK_CHECK(hitRes.hitLogicalUv.x >= 0.70f && hitRes.hitLogicalUv.x <= 0.77f);

    // 2. Axis-parallel vertical ray (delta.x == 0) & negative-X horizontal ray (delta.y == 0) immunity (zero-div guard, Q105:A)
    auto sampleEmpty = [](Vec2 /*drsUv*/, uint32_t /*mip*/, const void* /*ctx*/) noexcept -> float {
        return 0.01f;
    };
    HiZSsrTraversalInput vertIn = hitIn;
    vertIn.rayStartUvZ = {0.50f, 0.15f, 0.60f};
    vertIn.rayEndUvZ = {0.50f, 0.95f, 0.10f};
    vertIn.sampleClosestReverseZ = sampleEmpty;
    const auto vertRes = evaluateHiZSsrTraversalHost(vertIn);
    RYK_CHECK(!vertRes.hit);
    RYK_CHECK(vertRes.stepsExecuted > 0U && vertRes.stepsExecuted <= kMaxHiZSsrSteps);

    HiZSsrTraversalInput negXIn = vertIn;
    negXIn.rayStartUvZ = {0.85f, 0.50f, 0.60f};
    negXIn.rayEndUvZ = {0.05f, 0.50f, 0.10f};
    const auto negXRes = evaluateHiZSsrTraversalHost(negXIn);
    RYK_CHECK(!negXRes.hit);
    RYK_CHECK(negXRes.stepsExecuted > 0U && negXRes.stepsExecuted <= kMaxHiZSsrSteps);

    // 3. Adversarial solid foreground occluder (always thicker than thickness) MUST terminate strictly within kMaxHiZSsrSteps (GPU TDR guard)
    auto sampleSolidClose = [](Vec2 /*drsUv*/, uint32_t /*mip*/, const void* /*ctx*/) noexcept -> float {
        return 0.99f;
    };
    HiZSsrTraversalInput tdrIn = hitIn;
    tdrIn.rayStartUvZ = {0.10f, 0.50f, 0.20f};
    tdrIn.rayEndUvZ = {0.95f, 0.50f, 0.15f};
    tdrIn.sampleClosestReverseZ = sampleSolidClose;
    const auto tdrRes = evaluateHiZSsrTraversalHost(tdrIn);
    RYK_CHECK(!tdrRes.hit);
    RYK_CHECK(tdrRes.stepsExecuted <= kMaxHiZSsrSteps);

    // 4. Roughness-aware glossy cone radius monotonicity & finite/bounds clamping
    const float mirrorCone = computeSsrRoughnessConeRadiusHost(0.25f, 0.02f);
    const float glossyCone = computeSsrRoughnessConeRadiusHost(0.25f, 0.30f);
    const float extremeCone = computeSsrRoughnessConeRadiusHost(10.0f, 1.0f);
    const float nanCone = computeSsrRoughnessConeRadiusHost(std::numeric_limits<float>::quiet_NaN(), 0.2f);
    RYK_CHECK(mirrorCone < glossyCone);
    RYK_CHECK(extremeCone <= 0.018f + 1e-6f);
    RYK_CHECK(nanCone == 0.0f);
}

void testPhase11InstanceAwareRtReflectionsAndSkyVisGate() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::core;
    using namespace ryokuen::math;

    // 1. TLAS instanceCustomIndex material routing (0=hero, 1=vehicle, 2=pedestrian, 16..24=arena cells, Q103:A)
    const auto heroPol = classifyRtInstanceCustomIndexHost(0U);
    RYK_CHECK(heroPol.materialClass == RtInstanceMaterialClass::HeroCity);
    RYK_CHECK(heroPol.allowArchitecturalWindows);

    const auto vehPol = classifyRtInstanceCustomIndexHost(1U);
    RYK_CHECK(vehPol.materialClass == RtInstanceMaterialClass::DynamicVehicle);
    RYK_CHECK(!vehPol.allowArchitecturalWindows);
    RYK_CHECK(vehPol.specBoost > heroPol.specBoost);

    const auto pedPol = classifyRtInstanceCustomIndexHost(2U);
    RYK_CHECK(pedPol.materialClass == RtInstanceMaterialClass::DynamicPedestrian);
    RYK_CHECK(!pedPol.allowArchitecturalWindows);
    RYK_CHECK(pedPol.specBoost < heroPol.specBoost);

    const auto arenaPol = classifyRtInstanceCustomIndexHost(19U);
    RYK_CHECK(arenaPol.materialClass == RtInstanceMaterialClass::StreamedArenaCell);
    RYK_CHECK(arenaPol.districtMod == 3U);
    RYK_CHECK(arenaPol.allowArchitecturalWindows);

    // Unknown/unassigned custom index (e.g. 9) safely defaults to HeroCity
    RYK_CHECK(classifyRtInstanceCustomIndexHost(9U).materialClass == RtInstanceMaterialClass::HeroCity);

    // 2. Thermal-gated 1-ray sky-visibility bounce policy (Nominal/Light ON, Moderate/Severe/RT-off OFF)
    RYK_CHECK(shouldEnableRtSkyVisibilityBounce(ThermalTier::Nominal, true));
    RYK_CHECK(shouldEnableRtSkyVisibilityBounce(ThermalTier::Light, true));
    RYK_CHECK(!shouldEnableRtSkyVisibilityBounce(ThermalTier::Moderate, true));
    RYK_CHECK(!shouldEnableRtSkyVisibilityBounce(ThermalTier::Severe, true));
    RYK_CHECK(!shouldEnableRtSkyVisibilityBounce(ThermalTier::Nominal, false));

    // 3. GGX roughness-cone perturbation stays strictly in upper hemisphere & converges to mirror for low roughness
    const Vec3 V = normalize({0.0f, 0.5f, 0.866f});
    const Vec3 N = {0.0f, 1.0f, 0.0f};
    const Vec3 mirrorR = computeRtGgxReflectionRayHost(V, N, 0.02f, {0.35f, 0.72f});
    const Vec3 glossyR = computeRtGgxReflectionRayHost(V, N, 0.16f, {0.35f, 0.72f});
    RYK_CHECK(dot(mirrorR, N) > 0.45f);
    RYK_CHECK(dot(glossyR, N) > 0.02f);
    RYK_CHECK(length(glossyR - mirrorR) > 1e-4f); // Non-trivial roughness cone perturbation
    // Grazing angle + extreme xi must still produce valid finite upper-hemisphere ray
    const Vec3 grazingR = computeRtGgxReflectionRayHost(normalize({0.0f, 0.08f, 0.996f}), N, 0.35f, {0.99f, 0.99f});
    RYK_CHECK(std::isfinite(grazingR.x) && std::isfinite(grazingR.y) && std::isfinite(grazingR.z));
    RYK_CHECK(dot(grazingR, N) > 0.02f);
}

void testPhase11MultiEmitterDopplerAndWetTireAudioDsp() {
    using namespace ryokuen::audio;
    using namespace ryokuen::math;

    static_assert(std::is_trivially_copyable_v<SpatialAudioParams>,
                  "SpatialAudioParams must remain lock-free trivially copyable POD");

    // 1. Zero-allocation nearest-4 moving traffic emitter selection filters stopped & out-of-range vehicles (Q104:A)
    const std::array<TrafficAudioCandidate, 6> candidates{{
        {{0.0f, 0.0f, -60.0f}, 12.0f, 0.0f, false},   // 60m moving
        {{0.0f, 0.0f, -8.0f}, 14.0f, 0.0f, true},     // stopped at signal -> excluded
        {{3.6f, 0.0f, -15.0f}, 11.0f, kPi, false},    // 15.4m moving (nearest #1)
        {{-3.6f, 0.0f, -25.0f}, 13.0f, 0.0f, false},  // 25.2m moving (#2)
        {{3.6f, 0.0f, -40.0f}, 10.0f, kPi, false},    // 40.1m moving (#3)
        {{0.0f, 0.0f, -110.0f}, 15.0f, 0.0f, false}   // 110m > 75m maxRange -> excluded
    }};
    std::array<TrafficAudioEmitter, kMaxTrafficAudioEmitters> selected{};
    const uint32_t selCount = selectNearestTrafficAudioEmitters({0.0f, 1.7f, 0.0f}, candidates, selected, 75.0f);
    RYK_CHECK(selCount == 4U);
    RYK_CHECK(selected[0].active == 1U && std::fabs(selected[0].position.z + 15.0f) < 0.1f);
    RYK_CHECK(selected[1].active == 1U && std::fabs(selected[1].position.z + 25.0f) < 0.1f);
    RYK_CHECK(selected[2].active == 1U && std::fabs(selected[2].position.z + 40.0f) < 0.1f);
    RYK_CHECK(selected[3].active == 1U && std::fabs(selected[3].position.z + 60.0f) < 0.1f);
    // Heading kPi moves along +Z, heading 0 moves along -Z
    RYK_CHECK(selected[0].velocity.z > 10.0f);
    RYK_CHECK(selected[1].velocity.z < -10.0f);

    // 2. Multi-emitter spatial audio + wet-asphalt tire hydroplaning + ABS/drift screech energy monotonicity
    SpatialAudioEngine dryEngine{};
    SpatialAudioParams dryP{};
    dryP.inVehicle = true;
    dryP.rainWetness = 0.0f;
    dryP.engineRpm = 2400.0f;
    dryP.vehicleSpeedKmh = 95.0f;
    dryP.vehicleLateralG = 0.1f;
    dryP.absOrDriftActive = false;
    dryEngine.updateListenerParams(dryP);
    std::vector<float> dryBuf(1024U * 2U, 0.0f);
    dryEngine.renderStereoFrames(dryBuf);
    const auto drySnap = dryEngine.latestReactiveSnapshot();

    SpatialAudioEngine wetDriftEngine{};
    SpatialAudioParams wetP = dryP;
    wetP.rainWetness = 0.90f;
    wetP.vehicleLateralG = 1.15f;
    wetP.absOrDriftActive = true;
    wetP.zone = AcousticZone::UnderpassEcho;
    wetP.activeTrafficEmitterCount = selCount;
    wetP.trafficEmitters = selected;
    wetDriftEngine.updateListenerParams(wetP);
    std::vector<float> wetBuf(1024U * 2U, 0.0f);
    wetDriftEngine.renderStereoFrames(wetBuf);
    const auto wetSnap = wetDriftEngine.latestReactiveSnapshot();

    RYK_CHECK(wetSnap.rainImpactEnergy > drySnap.rainImpactEnergy);
    RYK_CHECK(wetSnap.engineHarmonicEnergy > drySnap.engineHarmonicEnergy);
    RYK_CHECK(wetSnap.lowFreqRumbleEnergy > drySnap.lowFreqRumbleEnergy);

    // 3. Adversarial NaN/Inf/extreme input immunity: output strictly finite and soft-limited to [-1, 1] (Q105:A)
    SpatialAudioEngine advEngine{};
    SpatialAudioParams advP{};
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    advP.listenerPos = {qnan, inf, -inf};
    advP.listenerForward = {0.0f, 0.0f, 0.0f};
    advP.rainWetness = qnan;
    advP.engineRpm = inf;
    advP.inVehicle = true;
    advP.vehicleSpeedKmh = inf;
    advP.vehicleLateralG = qnan;
    advP.absOrDriftActive = true;
    advP.activeTrafficEmitterCount = 99U; // Out-of-bounds count must clamp safely to kMaxTrafficAudioEmitters
    advP.trafficEmitters[0] = {{qnan, 0.0f, 0.0f}, {inf, 0.0f, 0.0f}, inf, 1U};
    advEngine.updateListenerParams(advP);
    std::vector<float> advBuf(512U * 2U, 0.0f);
    advEngine.renderStereoFrames(advBuf);
    bool allFiniteClamped = true;
    for (float s : advBuf) {
        if (!std::isfinite(s) || std::fabs(s) > 1.0f) {
            allFiniteClamped = false;
            break;
        }
    }
    RYK_CHECK(allFiniteClamped);
}

void testPhase11AAudioExclusiveFallbackPolicy() {
    using namespace ryokuen::audio;

    // 1. EXCLUSIVE succeeds on first try -> no fallback to SHARED (Q104:A)
    uint32_t attempts = 0U;
    const auto excRes = openAudioStreamWithFallback([&](AudioSharingMode mode) -> bool {
        ++attempts;
        return mode == AudioSharingMode::Exclusive;
    });
    RYK_CHECK(excRes.opened && excRes.activeMode == AudioSharingMode::Exclusive && !excRes.fellBackToShared);
    RYK_CHECK(attempts == 1U);

    // 2. EXCLUSIVE rejected by HAL -> immediate fallback to SHARED
    uint32_t fbAttempts = 0U;
    const auto fbRes = openAudioStreamWithFallback([&](AudioSharingMode mode) -> bool {
        ++fbAttempts;
        return mode == AudioSharingMode::Shared;
    });
    RYK_CHECK(fbRes.opened && fbRes.activeMode == AudioSharingMode::Shared && fbRes.fellBackToShared);
    RYK_CHECK(fbAttempts == 2U);

    // 3. Both modes fail -> cleanly reports closed / Uninitialized
    const auto failRes = openAudioStreamWithFallback([](AudioSharingMode /*mode*/) -> bool {
        return false;
    });
    RYK_CHECK(!failRes.opened && failRes.activeMode == AudioSharingMode::Uninitialized);

    // 4. Double-buffer burst sizing bounds (2 * framesPerBurst clamped safely to stream capacity)
    RYK_CHECK(computeDoubleBufferFrames(192, 1024) == 384);
    RYK_CHECK(computeDoubleBufferFrames(192, 256) == 256);
    RYK_CHECK(computeDoubleBufferFrames(0, 1024) == 0);
    RYK_CHECK(computeDoubleBufferFrames(192, -1) == 0);
}

void testPhase12DynamicSsrStepBudgetAndTriangularOledDither() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::core;

    // 1. Dynamic RenderGraphSchedule::ssrMaxSteps clamped strictly to [4..32] (Q107:A)
    auto emptySkySampler = [](ryokuen::math::Vec2 /*uv*/, uint32_t /*mip*/, const void* /*ctx*/) noexcept -> float {
        return 0.0f; // All geometry behind ray -> forces traversal to run until step budget or t>=1
    };

    // Use a very small step span so traversal hits the dynamic step budget before t reaches 1.0
    HiZSsrTraversalInput baseIn{};
    baseIn.rayStartUvZ = {0.10f, 0.50f, 0.50f};
    baseIn.rayEndUvZ   = {0.95f, 0.50f, 0.45f};
    baseIn.halfRenderWidth = 640U;
    baseIn.halfRenderHeight = 360U;
    baseIn.maxHiZMip = 0U; // Mip 0 only -> 1 texel per step -> hits step cap deterministically
    baseIn.sampleClosestReverseZ = emptySkySampler;

    baseIn.maxSteps = 0U; // Below floor -> clamps to kMinHiZSsrSteps (4)
    const auto floorRes = evaluateHiZSsrTraversalHost(baseIn);
    RYK_CHECK(floorRes.stepsExecuted == kMinHiZSsrSteps);

    baseIn.maxSteps = 12U; // Balanced tier budget
    const auto balRes = evaluateHiZSsrTraversalHost(baseIn);
    RYK_CHECK(balRes.stepsExecuted == 12U);

    baseIn.maxSteps = 16U; // High tier budget
    const auto highRes = evaluateHiZSsrTraversalHost(baseIn);
    RYK_CHECK(highRes.stepsExecuted == 16U);

    baseIn.maxSteps = 28U; // Ultra tier budget
    const auto ultraRes = evaluateHiZSsrTraversalHost(baseIn);
    RYK_CHECK(ultraRes.stepsExecuted == 28U);

    baseIn.maxSteps = 999U; // Above ceiling -> clamps strictly to kMaxHiZSsrSteps (32 TDR cap)
    const auto capRes = evaluateHiZSsrTraversalHost(baseIn);
    RYK_CHECK(capRes.stepsExecuted == kMaxHiZSsrSteps);

    // Confirm RenderGraphGovernor schedule budgets align with dynamic SSR clamping
    RenderGraphGovernor gov{};
    QualityControlState nom{};
    nom.tier = ThermalTier::Nominal;
    nom.targetFps = 60U;
    const auto schedNom = gov.evaluate(8.0f, 8.0f, nom, false, true);
    RYK_CHECK(schedNom.ssrMaxSteps == 28U);

    // 2. Bit-depth-aware Triangular-PDF OLED dithering bounds, zero-mean symmetry & NaN safety (Q107:A)
    double sumSdr = 0.0;
    double sumPq = 0.0;
    bool sdrBoundsOk = true;
    bool pqBoundsOk = true;
    constexpr int kPatch = 64;
    for (int y = 0; y < kPatch; ++y) {
        for (int x = 0; x < kPatch; ++x) {
            const float dSdr = computeTriangularOledDitherHost(static_cast<float>(x), static_cast<float>(y), 42U, false);
            const float dPq = computeTriangularOledDitherHost(static_cast<float>(x), static_cast<float>(y), 42U, true);
            if (!std::isfinite(dSdr) || std::fabs(dSdr) > (1.0f / 255.0f) + 1e-7f) {
                sdrBoundsOk = false;
            }
            if (!std::isfinite(dPq) || std::fabs(dPq) > (1.0f / 1023.0f) + 1e-7f) {
                pqBoundsOk = false;
            }
            sumSdr += static_cast<double>(dSdr);
            sumPq += static_cast<double>(dPq);
        }
    }
    RYK_CHECK(sdrBoundsOk);
    RYK_CHECK(pqBoundsOk);
    const double meanSdr = sumSdr / static_cast<double>(kPatch * kPatch);
    const double meanPq = sumPq / static_cast<double>(kPatch * kPatch);
    RYK_CHECK(std::fabs(meanSdr) < 0.0005);
    RYK_CHECK(std::fabs(meanPq) < 0.0002);

    // Temporal decorrelation across frame phase + NaN/Inf safety
    const float p0 = computeTriangularOledDitherHost(123.0f, 77.0f, 10U, false);
    const float p1 = computeTriangularOledDitherHost(123.0f, 77.0f, 11U, false);
    RYK_CHECK(std::fabs(p0 - p1) > 1e-6f);
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    RYK_CHECK(computeTriangularOledDitherHost(qnan, 10.0f, 1U, false) == 0.0f);
    RYK_CHECK(computeTriangularOledDitherHost(10.0f, inf, 1U, true) == 0.0f);
}

void testPhase12StormLightningAndDelayedThunderAcoustics() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::core;
    using namespace ryokuen::audio;

    // 1. Dry/light-rain weather (< 0.72) never fires lightning strikes (Q108:A)
    StormLightningScheduler drySched(12345U);
    for (int i = 0; i < 400; ++i) {
        const auto st = drySched.update(0.05f, 0.55f, ThermalTier::Nominal);
        RYK_CHECK(st.flashIntensity == 0.0f && st.thunderTriggerGain == 0.0f);
    }
    RYK_CHECK(drySched.totalStrikes() == 0U);

    // 2. Severe thermal tier suppresses lightning strikes & zeroes flash immediately (no odd-frame Sky LUT override)
    StormLightningScheduler severeSched(12345U);
    for (int i = 0; i < 400; ++i) {
        const auto st = severeSched.update(0.05f, 0.95f, ThermalTier::Severe);
        RYK_CHECK(st.flashIntensity == 0.0f);
    }
    RYK_CHECK(severeSched.totalStrikes() == 0U);

    // 3. Heavy storm (>= 0.72, Nominal) triggers strike flash and delayed thunder at t ~= d / 343 m/s
    StormLightningScheduler stormSched(0xCAFEBABEU);
    bool sawStrike = false;
    bool sawThunder = false;
    float strikeTime = 0.0f;
    float thunderTime = 0.0f;
    float recordedDist = 0.0f;
    float peakFlash = 0.0f;
    float decayedFlash = 1.0f;
    float elapsed = 0.0f;
    for (int i = 0; i < 300; ++i) {
        elapsed += 0.05f;
        const auto st = stormSched.update(0.05f, 0.88f, ThermalTier::Nominal);
        if (!sawStrike && st.totalStrikes == 1U) {
            sawStrike = true;
            strikeTime = elapsed;
            recordedDist = st.thunderDistanceMeters;
            peakFlash = st.flashIntensity;
        } else if (sawStrike && !sawThunder) {
            decayedFlash = std::min(decayedFlash, st.flashIntensity);
        }
        if (st.thunderTriggerGain > 0.0f) {
            sawThunder = true;
            thunderTime = elapsed;
            RYK_CHECK(st.thunderTriggerGain >= 0.35f && st.thunderTriggerGain <= 1.0f);
            RYK_CHECK(std::fabs(st.thunderAzimuthRad) <= ryokuen::math::kPi + 1e-4f);
            break;
        }
    }
    RYK_CHECK(sawStrike && sawThunder);
    RYK_CHECK(peakFlash >= 0.99f && decayedFlash < peakFlash);
    RYK_CHECK(recordedDist >= 350.0f && recordedDist <= 1400.0f);
    const float expectedDelay = recordedDist / StormLightningScheduler::kSpeedOfSoundMps;
    const float measuredDelay = thunderTime - strikeTime;
    RYK_CHECK(std::fabs(measuredDelay - expectedDelay) < 0.12f); // Within ~2 simulation ticks

    // 4. Delayed thunder impulse triggers rolling sub-bass rumble cleanly in SpatialAudioEngine
    SpatialAudioEngine quietEng{};
    SpatialAudioParams quietP{};
    quietP.rainWetness = 0.0f;
    quietEng.updateListenerParams(quietP);
    std::vector<float> quietBuf(1024U * 2U, 0.0f);
    quietEng.renderStereoFrames(quietBuf);
    const auto quietSnap = quietEng.latestReactiveSnapshot();

    SpatialAudioEngine thunderEng{};
    SpatialAudioParams thunderP = quietP;
    thunderP.thunderEventId = 1U;
    thunderP.thunderGain = 0.92f;
    thunderP.thunderPan = -0.55f;
    thunderEng.updateListenerParams(thunderP);
    std::vector<float> thunderBuf(1024U * 2U, 0.0f);
    thunderEng.renderStereoFrames(thunderBuf);
    const auto thunderSnap = thunderEng.latestReactiveSnapshot();
    RYK_CHECK(thunderSnap.lowFreqRumbleEnergy > quietSnap.lowFreqRumbleEnergy + 0.05f);
}

void testPhase12VehicleCollisionFootstepsAndTriangulation() {
    using namespace ryokuen::world;
    using namespace ryokuen::gameplay;
    using namespace ryokuen::math;

    // 1. Static AABB wall impact reports positive lastImpactSpeedMs & continuous haptic intensity (Q109:A)
    VehiclePhysics car{};
    car.reset({0.0f, 0.0f, 0.0f}, 0.0f); // Facing -Z
    const std::array<AabbCollider, 1> wall{{
        {{-6.0f, 0.0f, -12.0f}, {6.0f, 4.0f, -9.0f}, false}
    }};
    VehicleInput accel{};
    accel.throttle = 1.0f;
    float maxWallImpact = 0.0f;
    for (int i = 0; i < 90; ++i) {
        car.step(0.03f, accel, 0.1f, wall);
        maxWallImpact = std::max(maxWallImpact, car.cockpit().lastImpactSpeedMs);
        if (maxWallImpact > 2.0f) {
            break;
        }
    }
    RYK_CHECK(maxWallImpact > 2.0f);
    const float wallHaptic = VehiclePhysics::computeImpactHapticIntensity01(maxWallImpact);
    RYK_CHECK(wallHaptic >= 0.15f && wallHaptic <= 1.0f);
    RYK_CHECK(VehiclePhysics::computeImpactHapticIntensity01(0.5f) == 0.0f);
    RYK_CHECK(VehiclePhysics::computeImpactHapticIntensity01(std::numeric_limits<float>::quiet_NaN()) == 0.0f);

    // 2. Player-vs-NPC traffic vehicle collision separation & closing speed impulse telemetry (Q109:A)
    VehiclePhysics car2{};
    car2.reset({0.0f, 0.0f, 0.0f}, 0.0f); // Facing -Z
    const std::array<DynamicVehicleObstacle, 1> oncomingNpc{{
        {{0.0f, 0.0f, -11.0f}, {0.0f, 0.0f, 8.0f}, 1.55f} // Moving +Z toward player
    }};
    bool hitNpc = false;
    float npcImpactSpeed = 0.0f;
    for (int i = 0; i < 90; ++i) {
        car2.step(0.03f, accel, 0.15f, {}, oncomingNpc);
        if (car2.cockpit().hitTrafficVehicle) {
            hitNpc = true;
            npcImpactSpeed = std::max(npcImpactSpeed, car2.cockpit().lastImpactSpeedMs);
            break;
        }
    }
    RYK_CHECK(hitNpc);
    RYK_CHECK(npcImpactSpeed > 8.0f); // Relative head-on closing speed exceeds oncoming NPC speed
    const float sepDist = length(Vec3{car2.position().x - oncomingNpc[0].position.x, 0.0f,
                                      car2.position().z - oncomingNpc[0].position.z});
    RYK_CHECK(sepDist >= 2.75f); // Cleanly pushed outside kCarRadius(1.25) + obsRadius(1.55)

    // 3. FirstPersonController wet-asphalt footstep cadence & left/right alternation (Q109:A)
    FirstPersonController fps{};
    PlayerInputState idleIn{};
    fps.update(0.03f, idleIn, {});
    RYK_CHECK(!fps.footstepTriggered() && fps.footstepIntensity() == 0.0f);

    PlayerInputState walkIn{};
    walkIn.moveForward = 1.0f;
    uint32_t walkSteps = 0U;
    bool sawLeftFoot = false;
    bool sawRightFoot = false;
    float walkIntensity = 0.0f;
    for (int i = 0; i < 60; ++i) {
        fps.update(0.025f, walkIn, {});
        if (fps.footstepTriggered()) {
            ++walkSteps;
            walkIntensity = fps.footstepIntensity();
            if (fps.footstepRightFoot()) sawRightFoot = true;
            else sawLeftFoot = true;
        }
    }
    RYK_CHECK(walkSteps >= 2U && sawLeftFoot && sawRightFoot);
    RYK_CHECK(std::fabs(walkIntensity - 0.65f) < 1e-4f);

    PlayerInputState sprintIn{};
    sprintIn.moveForward = 1.0f;
    sprintIn.sprint = true;
    float sprintIntensity = 0.0f;
    for (int i = 0; i < 40; ++i) {
        fps.update(0.025f, sprintIn, {});
        if (fps.footstepTriggered()) {
            sprintIntensity = fps.footstepIntensity();
            break;
        }
    }
    RYK_CHECK(sprintIntensity > walkIntensity);

    // 4. MissionDirector continuous proximity & bearing triangulation signal monotonicity (Q109:A)
    MissionDirector md{};
    // Act 1 node 0 sits at {0, 3.2, -48} (node 1 at {24, 4.0, -12}); at {0, 1.7, -35} node 0 is strictly nearest along -Z
    md.update(0.016f, {0.0f, 1.7f, 120.0f}, {0.0f, 0.0f, -1.0f}); // Far, facing target
    const float farSignal = md.scannerRenderState().triangulationSignal01;
    md.update(0.016f, {0.0f, 1.7f, -35.0f}, {0.0f, 0.0f, 1.0f});  // Near node 0, facing AWAY (+Z)
    const float nearAwaySignal = md.scannerRenderState().triangulationSignal01;
    md.update(0.016f, {0.0f, 1.7f, -35.0f}, {0.0f, 0.0f, -1.0f}); // Near node 0, facing directly AT (-Z)
    const float nearFacingSignal = md.scannerRenderState().triangulationSignal01;

    RYK_CHECK(farSignal > 0.0f && farSignal < nearAwaySignal);
    RYK_CHECK(nearFacingSignal > nearAwaySignal);
    RYK_CHECK(nearFacingSignal <= 1.0f && md.scannerRenderState().targetBearingCos > 0.99f);
    const std::string hudObj = md.objectiveSummary({0.0f, 1.7f, -35.0f});
    RYK_CHECK(hudObj.find("SIG=") != std::string::npos);
}

void testPhase12AudioImpulseBoundarySanitizationAndMix() {
    using namespace ryokuen::audio;

    static_assert(std::is_trivially_copyable_v<SpatialAudioParams>,
                  "SpatialAudioParams must remain lock-free trivially copyable POD in Phase 12");

    // 1. Vehicle collision thud & wet-asphalt footstep splash each raise target acoustic band
    SpatialAudioEngine baseEng{};
    SpatialAudioParams baseP{};
    baseP.rainWetness = 0.0f;
    baseP.inVehicle = false;
    baseEng.updateListenerParams(baseP);
    std::vector<float> baseBuf(512U * 2U, 0.0f);
    baseEng.renderStereoFrames(baseBuf);
    const auto baseSnap = baseEng.latestReactiveSnapshot();

    SpatialAudioEngine impEng{};
    SpatialAudioParams impP = baseP;
    impP.impactEventId = 1U;
    impP.impactIntensity = 0.85f;
    impEng.updateListenerParams(impP);
    std::vector<float> impBuf(512U * 2U, 0.0f);
    impEng.renderStereoFrames(impBuf);
    const auto impSnap = impEng.latestReactiveSnapshot();
    RYK_CHECK(impSnap.lowFreqRumbleEnergy > baseSnap.lowFreqRumbleEnergy + 0.05f);

    SpatialAudioEngine footEng{};
    SpatialAudioParams footP = baseP;
    footP.rainWetness = 0.85f;
    footP.footstepEventId = 1U;
    footP.footstepIntensity = 1.0f;
    footP.footstepPan = 0.18f;
    footEng.updateListenerParams(footP);
    std::vector<float> footBuf(512U * 2U, 0.0f);
    footEng.renderStereoFrames(footBuf);
    const auto footSnap = footEng.latestReactiveSnapshot();

    SpatialAudioEngine rainOnlyEng{};
    SpatialAudioParams rainOnlyP = baseP;
    rainOnlyP.rainWetness = 0.85f;
    rainOnlyEng.updateListenerParams(rainOnlyP);
    std::vector<float> rainOnlyBuf(512U * 2U, 0.0f);
    rainOnlyEng.renderStereoFrames(rainOnlyBuf);
    const auto rainOnlySnap = rainOnlyEng.latestReactiveSnapshot();
    RYK_CHECK(footSnap.rainImpactEnergy > rainOnlySnap.rainImpactEnergy);

    // 2. Adversarial NaN/Inf/out-of-range Phase 12 impulse boundary sanitization (Q110:A)
    SpatialAudioEngine advEng{};
    SpatialAudioParams advP{};
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    advP.thunderEventId = 1U;
    advP.thunderGain = inf;
    advP.thunderPan = qnan;
    advP.impactEventId = 2U;
    advP.impactIntensity = -inf;
    advP.footstepEventId = 3U;
    advP.footstepIntensity = 9999.0f;
    advP.footstepPan = inf;
    advEng.updateListenerParams(advP);
    std::vector<float> advBuf(512U * 2U, 0.0f);
    advEng.renderStereoFrames(advBuf);
    bool allClean = true;
    for (float s : advBuf) {
        if (!std::isfinite(s) || std::fabs(s) > 1.0f) {
            allClean = false;
            break;
        }
    }
    RYK_CHECK(allClean);
}

void testPhase13UnderpassDryShelterAndLightningIrradianceBounds() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::math;

    // 1. Concrete underpass dry-asphalt shelter transition (Q112:A)
    const float dryDeep = computeUnderpassDryShelterHost({0.0f, 0.2f, -55.0f});
    const float dryApron = computeUnderpassDryShelterHost({0.0f, 0.2f, -45.8f});
    const float dryOpen = computeUnderpassDryShelterHost({0.0f, 0.2f, -20.0f});
    const float dryOverpassTop = computeUnderpassDryShelterHost({0.0f, 12.0f, -55.0f});
    RYK_CHECK(std::fabs(dryDeep - 1.0f) < 1e-4f);
    RYK_CHECK(dryApron > 0.10f && dryApron < 0.90f);
    RYK_CHECK(std::fabs(dryOpen) < 1e-4f);
    RYK_CHECK(std::fabs(dryOverpassTop) < 1e-4f);

    const float wetUnder = computeEffectiveAsphaltWetnessHost({0.0f, 0.2f, -55.0f}, 0.90f);
    const float wetOpen = computeEffectiveAsphaltWetnessHost({0.0f, 0.2f, -20.0f}, 0.90f);
    RYK_CHECK(wetUnder < 0.12f);
    RYK_CHECK(std::fabs(wetOpen - 0.90f) < 1e-4f);

    // 2. Zero-UBO storm lightning surface irradiance bounds & underpass attenuation (Q112:A)
    const float openFlash = computeLightningSurfaceIrradianceHost(1.0f, {0.0f, 0.2f, -20.0f}, 1.0f, 0.90f);
    const float underFlash = computeLightningSurfaceIrradianceHost(1.0f, {0.0f, 0.2f, -55.0f}, 1.0f, 0.90f);
    const float wallFlash = computeLightningSurfaceIrradianceHost(1.0f, {0.0f, 2.0f, -20.0f}, 0.0f, 0.90f);
    const float zeroFlash = computeLightningSurfaceIrradianceHost(0.0f, {0.0f, 0.2f, -20.0f}, 1.0f, 0.90f);
    RYK_CHECK(openFlash > 0.5f && openFlash <= 12.0f);
    RYK_CHECK(underFlash > 0.0f && underFlash < openFlash * 0.30f);
    RYK_CHECK(wallFlash > 0.0f && wallFlash < openFlash);
    RYK_CHECK(zeroFlash == 0.0f);

    // 3. Adversarial NaN/Inf/negative lightning & position safety (FP16 overflow prevention)
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    RYK_CHECK(computeUnderpassDryShelterHost({qnan, qnan, qnan}) == 0.0f);
    RYK_CHECK(computeEffectiveAsphaltWetnessHost({0.0f, 0.0f, 0.0f}, qnan) == 0.0f);
    RYK_CHECK(computeLightningSurfaceIrradianceHost(qnan, {0.0f, 0.0f, 0.0f}, 1.0f, 1.0f) == 0.0f);
    RYK_CHECK(computeLightningSurfaceIrradianceHost(inf, {0.0f, 0.0f, 0.0f}, 1.0f, 1.0f) == 0.0f);
    const float clampedHigh = computeLightningSurfaceIrradianceHost(999.0f, {0.0f, 0.0f, 0.0f}, 1.0f, 1.0f);
    RYK_CHECK(std::isfinite(clampedHigh) && clampedHigh > 0.0f && clampedHigh <= 12.0f);
}

void testPhase13ZeroAllocSpatialGridReactiveBrakingHornAndPedEvasion() {
    using namespace ryokuen::world;
    using namespace ryokuen::math;

    CrowdTrafficSimulation sim{};
    sim.initialize(48U, 8U);

    // 1. Multi-frame stability + adversarial NaN/Inf context resilience (zero heap spatial hash, Q113:A)
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    PlayerTrafficContext badCtx{};
    badCtx.vehiclePosition = {qnan, 0.0f, qnan};
    badCtx.vehicleVelocity = {qnan, 0.0f, qnan};
    badCtx.vehicleActive = true;
    sim.step(1.0f / 30.0f, 0U, {qnan, 0.0f, 0.0f}, qnan, badCtx);
    bool allFiniteAfterNan = true;
    for (const auto& p : sim.pedestrians()) {
        if (!std::isfinite(p.position.x) || !std::isfinite(p.position.z)) allFiniteAfterNan = false;
    }
    for (const auto& c : sim.trafficVehicles()) {
        if (!std::isfinite(c.position.x) || !std::isfinite(c.position.z) || !std::isfinite(c.speedMs)) allFiniteAfterNan = false;
    }
    RYK_CHECK(allFiniteAfterNan);

    // 2. NPC traffic emergency braking & cooldown-gated horn when player vehicle blocks lane ahead (Q113:A)
    CrowdTrafficSimulation brakeSim{};
    brakeSim.initialize(12U, 8U);
    const auto& carsInit = brakeSim.trafficVehicles();
    RYK_CHECK(!carsInit.empty());
    const TrafficVehicleAgent leadCar = carsInit[0]; // lane 0 northbound (-Z) at x=-3.6
    const float dirZ = (leadCar.laneIndex == 0U) ? -1.0f : 1.0f;
    const Vec3 blockerPos{leadCar.position.x, 0.0f, leadCar.position.z + dirZ * 8.0f};
    PlayerTrafficContext blockCtx{};
    blockCtx.vehiclePosition = blockerPos;
    blockCtx.vehicleVelocity = {0.0f, 0.0f, 0.0f};
    blockCtx.playerInVehicle = true;
    blockCtx.vehicleActive = true;

    bool sawEmergencyBrake = false;
    bool sawHorn = false;
    uint32_t hornFramesWithin1Sec = 0U;
    float speedAfterBraking = leadCar.speedMs;
    for (uint32_t f = 0U; f < 30U; ++f) {
        brakeSim.step(1.0f / 30.0f, f, blockerPos, 0.65f, blockCtx);
        if (brakeSim.trafficVehicles()[0].emergencyBraking) {
            sawEmergencyBrake = true;
        }
        if (brakeSim.hornTriggered()) {
            sawHorn = true;
            ++hornFramesWithin1Sec;
            RYK_CHECK(brakeSim.hornIntensity() >= 0.35f && brakeSim.hornIntensity() <= 1.0f);
        }
        speedAfterBraking = brakeSim.trafficVehicles()[0].speedMs;
    }
    RYK_CHECK(sawEmergencyBrake);
    RYK_CHECK(sawHorn);
    RYK_CHECK(hornFramesWithin1Sec == 1U); // 2.6s cooldown suppresses repeated horn spam
    RYK_CHECK(speedAfterBraking < 0.25f);  // Sharp emergency stop from ~11.5 m/s within 1s

    // 3. Pedestrian high-speed vehicle evasion corridor (Q113:A)
    CrowdTrafficSimulation evadeSim{};
    evadeSim.initialize(24U, 4U);
    const Vec3 targetPedPos = evadeSim.pedestrians()[0].position;
    // Place fast player car 8m behind pedestrian heading directly toward pedestrian along -Z at 18 m/s
    PlayerTrafficContext fastCarCtx{};
    fastCarCtx.vehiclePosition = {targetPedPos.x - 0.8f, 0.0f, targetPedPos.z + 8.0f};
    fastCarCtx.vehicleVelocity = {0.0f, 0.0f, -18.0f};
    fastCarCtx.playerInVehicle = true;
    fastCarCtx.vehicleActive = true;

    evadeSim.step(1.0f / 30.0f, 0U, fastCarCtx.vehiclePosition, 0.0f, fastCarCtx);
    const auto& pedAfter = evadeSim.pedestrians()[0];
    RYK_CHECK(pedAfter.evadingVehicle);
    RYK_CHECK(pedAfter.updateTier == 0U);
    RYK_CHECK(pedAfter.velocity.x > 1.5f); // Sidestepping away from car centerline (+X)
    RYK_CHECK(length(pedAfter.velocity) >= 2.8f); // Panic dodge speed boost over normal 1.35 m/s walk
}

void testPhase13DualToneTrafficHornAudioDspAndSanitization() {
    using namespace ryokuen::audio;

    static_assert(std::is_trivially_copyable_v<SpatialAudioParams>,
                  "SpatialAudioParams must remain lock-free trivially copyable POD in Phase 13");

    // 1. Dual-tone warning horn raises engine/harmonic reactive energy & pans stereo cleanly (Q113:A)
    SpatialAudioEngine quietEng{};
    SpatialAudioParams quietP{};
    quietP.rainWetness = 0.0f;
    quietP.inVehicle = false;
    quietEng.updateListenerParams(quietP);
    std::vector<float> quietBuf(512U * 2U, 0.0f);
    quietEng.renderStereoFrames(quietBuf);
    const auto quietSnap = quietEng.latestReactiveSnapshot();

    SpatialAudioEngine hornEng{};
    SpatialAudioParams hornP = quietP;
    hornP.hornEventId = 1U;
    hornP.hornGain = 0.90f;
    hornP.hornPan = 0.85f; // Skewed right
    hornEng.updateListenerParams(hornP);
    std::vector<float> hornBuf(512U * 2U, 0.0f);
    hornEng.renderStereoFrames(hornBuf);
    const auto hornSnap = hornEng.latestReactiveSnapshot();
    RYK_CHECK(hornSnap.engineHarmonicEnergy > quietSnap.engineHarmonicEnergy + 0.10f);

    double energyL = 0.0;
    double energyR = 0.0;
    for (size_t i = 0U; i < 512U; ++i) {
        energyL += std::fabs(hornBuf[i * 2U]);
        energyR += std::fabs(hornBuf[i * 2U + 1U]);
    }
    RYK_CHECK(energyR > energyL * 1.8);

    // 2. Adversarial NaN/Inf/out-of-range horn boundary sanitization
    SpatialAudioEngine advEng{};
    SpatialAudioParams advP{};
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    advP.hornEventId = 5U;
    advP.hornGain = inf;
    advP.hornPan = qnan;
    advEng.updateListenerParams(advP);
    std::vector<float> advBuf(512U * 2U, 0.0f);
    advEng.renderStereoFrames(advBuf);
    bool allClean = true;
    for (float s : advBuf) {
        if (!std::isfinite(s) || std::fabs(s) > 1.0f) {
            allClean = false;
            break;
        }
    }
    RYK_CHECK(allClean);
}

void testPhase13SaveSchemaV4Sha256AndColliderSafeVehicleSpawn() {
    using namespace ryokuen::core;
    using namespace ryokuen::world;
    using namespace ryokuen::math;

    // 1. Save Schema v4 (124B + FIPS 180-4 SHA-256) vehicle pose & inVehicle round-trip (Q114:A)
    SaveStatePayload orig{};
    orig.activeChapter = 4U;
    orig.playerX = 120.5f;
    orig.playerY = 0.0f;
    orig.playerZ = -240.25f;
    orig.playerYaw = 1.15f;
    orig.playerPitch = -0.05f;
    orig.timeOfDayHours = 21.5f;
    orig.rainWetness = 0.85f;
    orig.preferredFps = 60U;
    orig.saveGeneration = 15ULL;
    orig.vehicleX = 132.0f;
    orig.vehicleY = 0.0f;
    orig.vehicleZ = -236.5f;
    orig.vehicleYaw = 1.57f;
    orig.inVehicle = 1U;

    const auto blob = SaveSerializer::serialize(orig);
    RYK_CHECK(blob.size() == SaveSerializer::kV4SerializedSize);

    SaveStatePayload restored{};
    RYK_CHECK(SaveSerializer::deserializeWithAntiRollback(blob, 15ULL, restored));
    RYK_CHECK(restored.schemaVersion == 4U);
    RYK_CHECK(std::fabs(restored.vehicleX - 132.0f) < 1e-4f);
    RYK_CHECK(std::fabs(restored.vehicleZ - (-236.5f)) < 1e-4f);
    RYK_CHECK(std::fabs(restored.vehicleYaw - 1.57f) < 1e-4f);
    RYK_CHECK(restored.inVehicle == 1U);

    // 2. Single-bit tamper across header, vehicle payload, and SHA-256 digest tail MUST fail closed
    for (size_t flipIdx : std::array<size_t, 3>{4U, 80U, SaveSerializer::kV4SerializedSize - 1U}) {
        auto bad = blob;
        bad[flipIdx] ^= std::byte{0x01};
        SaveStatePayload dummy{};
        RYK_CHECK(!SaveSerializer::deserialize(bad, dummy));
    }

    // 3. Invalid vehicle domain values fail closed
    SaveStatePayload badInVeh = orig;
    badInVeh.inVehicle = 2U;
    RYK_CHECK(!SaveSerializer::deserialize(SaveSerializer::serialize(badInVeh), restored));

    SaveStatePayload badVehCoord = orig;
    badVehCoord.vehicleX = 950.0f; // Outside 2.25 km^2 world
    RYK_CHECK(!SaveSerializer::deserialize(SaveSerializer::serialize(badVehCoord), restored));

    SaveStatePayload nanVeh = orig;
    nanVeh.vehicleYaw = std::numeric_limits<float>::quiet_NaN();
    RYK_CHECK(!SaveSerializer::deserialize(SaveSerializer::serialize(nanVeh), restored));

    // 4. Collider-safe vehicle spawn resolver prevents building wall-clipping on restore/summon (Q114:A)
    std::vector<AabbCollider> colliders{
        {{-10.0f, 0.0f, -10.0f}, {10.0f, 24.0f, 10.0f}, false}
    };
    const Vec3 insideBuilding{0.0f, 0.0f, 0.0f};
    const Vec3 safeSpawn = VehiclePhysics::resolveSafeSpawnPosition(insideBuilding, {0.0f, 0.0f, 14.0f}, colliders);
    RYK_CHECK(std::isfinite(safeSpawn.x) && std::isfinite(safeSpawn.z));
    const bool overlapsWall =
        (safeSpawn.x > -11.65f && safeSpawn.x < 11.65f && safeSpawn.z > -11.65f && safeSpawn.z < 11.65f);
    RYK_CHECK(!overlapsWall);

    // Already-clear street coordinate is preserved exactly
    const Vec3 clearStreet{-3.6f, 0.0f, 25.0f};
    const Vec3 unchanged = VehiclePhysics::resolveSafeSpawnPosition(clearStreet, clearStreet, colliders);
    RYK_CHECK(std::fabs(unchanged.x - clearStreet.x) < 1e-4f && std::fabs(unchanged.z - clearStreet.z) < 1e-4f);

    // FirstPersonController restores inVehicle state cleanly
    FirstPersonController fps{};
    fps.restoreState(safeSpawn, 1.57f, -0.04f, 21.5f, 0.85f, true);
    RYK_CHECK(fps.inVehicle());
}

void testPhase14ZeroAllocTop32LightCullerAndBrakeFlare() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::world;
    using namespace ryokuen::math;

    WorldStreamer streamer{};
    streamer.update({0.0f, 1.7f, 0.0f});

    // Build 64 hero lights + 2 vehicles (cruising vs braking) + streamed district lights (>100 total candidates)
    std::vector<CityLightGpu> heroLights;
    heroLights.reserve(65U);
    for (uint32_t i = 0U; i < 64U; ++i) {
        CityLightGpu l{};
        l.posRadius[0] = -40.0f + static_cast<float>(i % 8U) * 12.0f;
        l.posRadius[1] = 6.0f;
        l.posRadius[2] = -10.0f - static_cast<float>(i / 8U) * 14.0f;
        l.posRadius[3] = 18.0f;
        l.colorIntensity[0] = 0.2f;
        l.colorIntensity[1] = 0.8f;
        l.colorIntensity[2] = 1.0f;
        l.colorIntensity[3] = 14.0f;
        l.spotDirCosAngle[0] = 0.0f;
        l.spotDirCosAngle[1] = -1.0f;
        l.spotDirCosAngle[2] = 0.0f;
        l.spotDirCosAngle[3] = -2.0f;
        heroLights.push_back(l);
    }
    // Include an adversarial NaN light that must be rejected cleanly without tainting top-32 output
    CityLightGpu badLight{};
    badLight.posRadius[0] = std::numeric_limits<float>::quiet_NaN();
    badLight.posRadius[3] = 20.0f;
    heroLights.push_back(badLight);

    auto makeVehicleInst = [](float x, float z, bool braking) {
        DynamicInstanceGpu inst{};
        Mat4 m{};
        m.m[12] = x;
        m.m[13] = 0.0f;
        m.m[14] = z;
        std::memcpy(inst.currModel, m.m.data(), 64U);
        std::memcpy(inst.prevModel, m.m.data(), 64U);
        inst.meta[0] = 0U;
        inst.meta[1] = 2U | (braking ? 4U : 0U);
        return inst;
    };

    const Vec3 camPos{0.0f, 1.7f, 0.0f};
    const Mat4 view = lookAt(camPos, {0.0f, 1.7f, -20.0f}, {0.0f, 1.0f, 0.0f});
    const Mat4 proj = perspectiveReverseZ(1.05f, 16.0f / 9.0f, 0.12f, 2000.0f);
    const FrustumPlanes frustum = extractVulkanReverseZFrustum(multiply(proj, view));

    // Compare identical vehicle position cruising vs braking
    const std::array<DynamicInstanceGpu, 1> cruiseVeh{makeVehicleInst(0.0f, -12.0f, false)};
    const std::array<DynamicInstanceGpu, 1> brakeVeh{makeVehicleInst(0.0f, -12.0f, true)};

    std::array<CityLightGpu, 32> outCruise{};
    std::array<CityLightGpu, 32> outBrake{};
    const uint32_t countCruise = buildDynamicUrbanLightList(
        camPos, frustum, 21.0f, 0.85f, heroLights, cruiseVeh, streamer, 32U, outCruise);
    const uint32_t countBrake = buildDynamicUrbanLightList(
        camPos, frustum, 21.0f, 0.85f, heroLights, brakeVeh, streamer, 32U, outBrake);

    RYK_CHECK(countCruise == 32U && countBrake == 32U);

    // Find crimson taillight cone (red-dominant spot with cosOuter ~0.57) in both outputs
    auto findTailLight = [](const std::array<CityLightGpu, 32>& lights) -> CityLightGpu {
        for (const auto& l : lights) {
            if (l.spotDirCosAngle[3] > 0.4f && l.spotDirCosAngle[3] < 0.7f && l.colorIntensity[0] > 0.9f) {
                return l;
            }
        }
        return CityLightGpu{};
    };
    const CityLightGpu cruiseTail = findTailLight(outCruise);
    const CityLightGpu brakeTail = findTailLight(outBrake);
    RYK_CHECK(cruiseTail.colorIntensity[3] > 5.0f);
    RYK_CHECK(brakeTail.colorIntensity[3] > cruiseTail.colorIntensity[3] * 1.8f);
    RYK_CHECK(brakeTail.posRadius[3] > cruiseTail.posRadius[3] + 3.5f);

    bool allFinite = true;
    for (const auto& l : outBrake) {
        if (!std::isfinite(l.posRadius[0]) || !std::isfinite(l.posRadius[3]) ||
            !std::isfinite(l.colorIntensity[3]) || l.colorIntensity[3] > 48.0f) {
            allFinite = false;
            break;
        }
    }
    RYK_CHECK(allFinite);
}

void testPhase14VehicleBrakeFlagAndPedestrianPanicDodgeAnimation() {
    using namespace ryokuen::world;
    using namespace ryokuen::math;

    VehiclePhysics car{};
    car.reset({0.0f, 0.0f, 10.0f}, 0.0f);

    // 1. Pure throttle -> brakingActive == false
    VehicleInput accelIn{};
    accelIn.throttle = 0.8f;
    car.step(1.0f / 30.0f, accelIn, 0.2f, {});
    RYK_CHECK(!car.cockpit().brakingActive);

    // 2. Brake pedal -> brakingActive == true
    VehicleInput brakeIn{};
    brakeIn.brake = 0.75f;
    car.step(1.0f / 30.0f, brakeIn, 0.2f, {});
    RYK_CHECK(car.cockpit().brakingActive);

    // 3. Handbrake -> brakingActive == true
    VehicleInput hbIn{};
    hbIn.handbrake = true;
    car.step(1.0f / 30.0f, hbIn, 0.2f, {});
    RYK_CHECK(car.cockpit().brakingActive);

    // 4. DynamicEntitySceneSync propagates braking bit (0x4) & panic-dodge pedestrian torso lean + flag (0x2)
    CrowdTrafficSimulation calmSim{};
    calmSim.initialize(8U, 4U);
    calmSim.step(1.0f / 30.0f, 0U, {200.0f, 0.0f, 200.0f}, 0.0f);

    DynamicEntitySceneSync calmSync{};
    calmSync.buildFrameData(car, calmSim, 1.25f);
    RYK_CHECK(!calmSync.vehicleInstances().empty());
    RYK_CHECK((calmSync.vehicleInstances()[0].meta[1] & 4U) != 0U); // Player car braking flare active
    RYK_CHECK((calmSync.pedestrianInstances()[0].meta[1] & 2U) == 0U); // Not evading
    const Mat4 calmTorso = calmSync.pedestrianBoneMatrices()[1U];
    RYK_CHECK(std::fabs(calmTorso.m[6]) < 1e-4f); // Upright torso (zero pitch sine)

    // Trigger both NPC emergency braking AND pedestrian high-speed vehicle evasion
    CrowdTrafficSimulation alertSim{};
    alertSim.initialize(8U, 4U);
    const Vec3 ped0Pos = alertSim.pedestrians()[0].position;
    PlayerTrafficContext dangerCtx{};
    dangerCtx.vehiclePosition = {ped0Pos.x - 0.5f, 0.0f, ped0Pos.z + 7.5f};
    dangerCtx.vehicleVelocity = {0.0f, 0.0f, -18.0f};
    dangerCtx.playerInVehicle = true;
    dangerCtx.vehicleActive = true;
    alertSim.step(1.0f / 30.0f, 0U, dangerCtx.vehiclePosition, 0.0f, dangerCtx);
    RYK_CHECK(alertSim.pedestrians()[0].evadingVehicle);

    // Also verify NPC emergency braking sets meta[1] bit 2 (0x4)
    CrowdTrafficSimulation npcBrakeSim{};
    npcBrakeSim.initialize(4U, 4U);
    const auto leadNpc = npcBrakeSim.trafficVehicles()[0];
    const float dirZ = (leadNpc.laneIndex == 0U) ? -1.0f : 1.0f;
    PlayerTrafficContext npcBlockCtx{};
    npcBlockCtx.vehiclePosition = {leadNpc.position.x, 0.0f, leadNpc.position.z + dirZ * 7.0f};
    npcBlockCtx.vehicleVelocity = {0.0f, 0.0f, 0.0f};
    npcBlockCtx.playerInVehicle = true;
    npcBlockCtx.vehicleActive = true;
    npcBrakeSim.step(1.0f / 30.0f, 0U, npcBlockCtx.vehiclePosition, 0.0f, npcBlockCtx);

    DynamicEntitySceneSync alertSync{};
    alertSync.buildFrameData(car, alertSim, 1.25f);
    RYK_CHECK((alertSync.pedestrianInstances()[0].meta[1] & 2U) != 0U);
    const Mat4 evadeTorso = alertSync.pedestrianBoneMatrices()[1U];
    RYK_CHECK(std::fabs(evadeTorso.m[6]) > 0.20f); // Forward panic lean pitch (~-0.26 rad -> |sin| ~= 0.257)

    DynamicEntitySceneSync npcBrakeSync{};
    npcBrakeSync.buildFrameData(car, npcBrakeSim, 1.25f);
    RYK_CHECK(npcBrakeSync.vehicleInstances().size() >= 2U);
    RYK_CHECK((npcBrakeSync.vehicleInstances()[1].meta[1] & 4U) != 0U); // Emergency-braking NPC car brake flare active
}

void testPhase15PsoCacheEnvelopeSecurityAndUuidValidation() {
    using namespace ryokuen::security;

    // 1. Parse manifest and verify manifestDigest changes when manifest text changes
    AssetIntegrityManifest manifestA{};
    AssetIntegrityManifest manifestB{};
    const std::string textA =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef  shaders/sgsr2_upscale.comp.spv\n";
    const std::string textB =
        "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210  shaders/sgsr2_upscale.comp.spv\n";
    RYK_CHECK(manifestA.parseManifestText(textA));
    RYK_CHECK(manifestB.parseManifestText(textB));
    RYK_CHECK(!Sha256::constantTimeEqualsBytes(manifestA.manifestDigest(), manifestB.manifestDigest()));

    // 2. Construct valid 32B VkPipelineCacheHeaderVersionOne + 96B opaque driver payload
    VulkanDeviceCacheIdentity adreno825{};
    adreno825.vendorId = 0x5143U; // Qualcomm
    adreno825.deviceId = 0x43050A01U;
    for (uint8_t i = 0U; i < 16U; ++i) {
        adreno825.pipelineCacheUuid[i] = static_cast<uint8_t>(0xA0U + i);
    }

    auto makeRawVkCache = [](uint32_t headerSize, uint32_t headerVer, const VulkanDeviceCacheIdentity& id,
                             size_t extraBytes) {
        std::vector<std::byte> raw(32U + extraBytes, std::byte{0x5AU});
        auto writeLe = [&](size_t off, uint32_t v) {
            raw[off + 0U] = static_cast<std::byte>(v & 0xFFU);
            raw[off + 1U] = static_cast<std::byte>((v >> 8U) & 0xFFU);
            raw[off + 2U] = static_cast<std::byte>((v >> 16U) & 0xFFU);
            raw[off + 3U] = static_cast<std::byte>((v >> 24U) & 0xFFU);
        };
        writeLe(0U, headerSize);
        writeLe(4U, headerVer);
        writeLe(8U, id.vendorId);
        writeLe(12U, id.deviceId);
        std::memcpy(raw.data() + 16U, id.pipelineCacheUuid.data(), 16U);
        return raw;
    };

    const auto validRaw = makeRawVkCache(32U, 1U, adreno825, 96U);
    RYK_CHECK(PsoCacheEnvelope::validateVulkanHeaderV1(validRaw, adreno825));

    // 3. Valid pack -> zero-copy unpack roundtrip
    const auto packed = PsoCacheEnvelope::pack(validRaw, manifestA.manifestDigest(), adreno825);
    RYK_CHECK(packed.size() == PsoCacheEnvelope::kEnvelopeHeaderBytes + validRaw.size());
    std::span<const std::byte> unpacked{};
    RYK_CHECK(PsoCacheEnvelope::unpackAndVerify(packed, manifestA.manifestDigest(), adreno825, unpacked));
    RYK_CHECK(unpacked.size() == validRaw.size());
    RYK_CHECK(std::memcmp(unpacked.data(), validRaw.data(), validRaw.size()) == 0);

    // 4. Reject 1-bit payload tamper fail-closed
    auto tamperedPayload = packed;
    tamperedPayload.back() ^= std::byte{0x01};
    RYK_CHECK(!PsoCacheEnvelope::unpackAndVerify(tamperedPayload, manifestA.manifestDigest(), adreno825, unpacked));
    RYK_CHECK(unpacked.empty());

    // 5. Reject shader/asset manifest upgrade (automatic invalidation without manual filename bump)
    RYK_CHECK(!PsoCacheEnvelope::unpackAndVerify(packed, manifestB.manifestDigest(), adreno825, unpacked));

    // 6. Reject HyperOS OTA driver UUID change & vendor/device mismatch
    VulkanDeviceCacheIdentity otaDriver = adreno825;
    otaDriver.pipelineCacheUuid[15] ^= 0xFFU;
    RYK_CHECK(!PsoCacheEnvelope::unpackAndVerify(packed, manifestA.manifestDigest(), otaDriver, unpacked));

    VulkanDeviceCacheIdentity wrongVendor = adreno825;
    wrongVendor.vendorId = 0x13B5U; // ARM
    RYK_CHECK(!PsoCacheEnvelope::unpackAndVerify(packed, manifestA.manifestDigest(), wrongVendor, unpacked));

    // 7. Reject truncated file, magic corruption, reserved non-zero, and malformed headerSize/headerVersion
    auto truncated = packed;
    truncated.pop_back();
    RYK_CHECK(!PsoCacheEnvelope::unpackAndVerify(truncated, manifestA.manifestDigest(), adreno825, unpacked));

    auto badMagic = packed;
    badMagic[0] = std::byte{'X'};
    RYK_CHECK(!PsoCacheEnvelope::unpackAndVerify(badMagic, manifestA.manifestDigest(), adreno825, unpacked));

    auto badHeaderSize = makeRawVkCache(200U, 1U, adreno825, 32U); // headerSize > payloadSize
    RYK_CHECK(!PsoCacheEnvelope::validateVulkanHeaderV1(badHeaderSize, adreno825));
    RYK_CHECK(PsoCacheEnvelope::pack(badHeaderSize, manifestA.manifestDigest(), adreno825).empty());

    auto badHeaderVer = makeRawVkCache(32U, 2U, adreno825, 32U);
    RYK_CHECK(!PsoCacheEnvelope::validateVulkanHeaderV1(badHeaderVer, adreno825));
}

void testPhase15TemporalUpscaleResetGuardAndDeviceLostBackoff() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::core;

    // 1. Unified SGSR 2.0 / TAAU temporal history reset guard
    TemporalUpscaleResetInput steady{};
    steady.prevHistoryValid = true;
    steady.prevUsedSgsr2 = true;
    steady.currUsedSgsr2 = true;
    steady.prevDisplayWidth = 2772U;
    steady.prevDisplayHeight = 1280U;
    steady.currDisplayWidth = 2772U;
    steady.currDisplayHeight = 1280U;
    steady.prevCameraPos = {0.0f, 1.7f, 10.0f};
    steady.currCameraPos = {0.2f, 1.7f, 9.6f};
    steady.prevCameraForward = {0.0f, 0.0f, -1.0f};
    steady.currCameraForward = {0.05f, 0.0f, -0.9987f};
    RYK_CHECK(!shouldResetTemporalUpscaleHistory(steady));

    // Post-resize / fresh allocation -> MUST reset
    auto invalidHist = steady;
    invalidHist.prevHistoryValid = false;
    RYK_CHECK(shouldResetTemporalUpscaleHistory(invalidHist));

    auto resized = steady;
    resized.currDisplayWidth = 1280U;
    resized.currDisplayHeight = 2772U;
    RYK_CHECK(shouldResetTemporalUpscaleHistory(resized));

    // SGSR 2.0 <-> TAAU mode switch -> MUST reset
    auto modeSwitch = steady;
    modeSwitch.currUsedSgsr2 = false;
    RYK_CHECK(shouldResetTemporalUpscaleHistory(modeSwitch));

    // Save restore / vehicle summon teleport (>8m) -> MUST reset
    auto teleport = steady;
    teleport.currCameraPos = {0.0f, 1.7f, 30.0f};
    RYK_CHECK(shouldResetTemporalUpscaleHistory(teleport));

    // Abrupt 180-deg camera snap -> MUST reset
    auto snap = steady;
    snap.currCameraForward = {0.0f, 0.0f, 1.0f};
    RYK_CHECK(shouldResetTemporalUpscaleHistory(snap));

    // Adversarial NaN camera pose -> MUST reset
    auto nanPose = steady;
    nanPose.currCameraPos.x = std::numeric_limits<float>::quiet_NaN();
    RYK_CHECK(shouldResetTemporalUpscaleHistory(nanPose));

    // 2. Bounded exponential-backoff DeviceLostRecoveryController (0.5s -> 1.5s -> 4.0s, max 3 -> permanent halt)
    DeviceLostRecoveryController rec{};
    RYK_CHECK(!rec.isRecoveryPending() && !rec.isPermanentlyHalted() && rec.attempts() == 0U);

    rec.notifyDeviceLost(10.0);
    RYK_CHECK(rec.isRecoveryPending());
    RYK_CHECK(!rec.shouldAttemptRecovery(10.49));
    RYK_CHECK(rec.nextRetryRemainingSeconds(10.2) > 0.25);
    RYK_CHECK(rec.shouldAttemptRecovery(10.50));

    // Attempt 1 fails -> backoff escalates to +1.5s (12.0s)
    rec.recordAttemptResult(false, 10.5);
    RYK_CHECK(rec.attempts() == 1U && !rec.isPermanentlyHalted());
    RYK_CHECK(!rec.shouldAttemptRecovery(11.99));
    RYK_CHECK(rec.shouldAttemptRecovery(12.00));

    // Attempt 2 fails -> backoff escalates to +4.0s (16.0s)
    rec.recordAttemptResult(false, 12.0);
    RYK_CHECK(rec.attempts() == 2U && !rec.isPermanentlyHalted());
    RYK_CHECK(!rec.shouldAttemptRecovery(15.99));
    RYK_CHECK(rec.shouldAttemptRecovery(16.00));

    // Attempt 3 fails -> permanently halted, zero further spin retries even after +1000s
    rec.recordAttemptResult(false, 16.0);
    RYK_CHECK(rec.attempts() == 3U && rec.isPermanentlyHalted() && !rec.isRecoveryPending());
    rec.notifyDeviceLost(20.0);
    RYK_CHECK(!rec.shouldAttemptRecovery(1000.0));

    // Reset + transient single-attempt recovery success
    rec.reset();
    rec.notifyDeviceLost(5.0);
    RYK_CHECK(rec.shouldAttemptRecovery(5.5));
    rec.recordAttemptResult(true, 5.5);
    RYK_CHECK(rec.successfulRecoveries() == 1U && !rec.isRecoveryPending() && !rec.isPermanentlyHalted());
}

void testPhase15Android17TrimMemoryAndJniInputSanitizer() {
    using namespace ryokuen::core;
    using namespace ryokuen::world;

    // 1. Android 15-17 two-tier onTrimMemory(20 vs 40) policy separation
    const auto noneAct = evaluateAndroidTrimMemory(0);
    RYK_CHECK(noneAct.mappedLevel == TrimLevel::None && !noneAct.evictStreamingCache && !noneAct.flushPsoCache);

    const auto uiHidden = evaluateAndroidTrimMemory(20); // TRIM_MEMORY_UI_HIDDEN
    RYK_CHECK(uiHidden.mappedLevel == TrimLevel::Moderate);
    RYK_CHECK(uiHidden.evictStreamingCache && uiHidden.flushPsoCache);
    RYK_CHECK(!uiHidden.notifyMemoryAnomaly && !uiHidden.shrinkScratchBuffers);

    const auto background = evaluateAndroidTrimMemory(40); // TRIM_MEMORY_BACKGROUND
    RYK_CHECK(background.mappedLevel == TrimLevel::Critical);
    RYK_CHECK(background.evictStreamingCache && background.flushPsoCache);
    RYK_CHECK(background.notifyMemoryAnomaly && background.shrinkScratchBuffers);

    const auto completeLegacy = evaluateAndroidTrimMemory(80);
    RYK_CHECK(completeLegacy.mappedLevel == TrimLevel::Critical && completeLegacy.notifyMemoryAnomaly);

    const auto legacyLow = evaluateAndroidTrimMemory(10);
    RYK_CHECK(legacyLow.mappedLevel == TrimLevel::Low && legacyLow.evictStreamingCache && !legacyLow.notifyMemoryAnomaly);

    // 2. C++ JNI trust-boundary input sanitizer rejects NaN/Inf and clamps extreme spikes
    PlayerInputState hostile{};
    hostile.moveForward = std::numeric_limits<float>::quiet_NaN();
    hostile.moveRight = -std::numeric_limits<float>::infinity();
    hostile.lookDeltaYaw = 999.0f;
    hostile.lookDeltaPitch = -999.0f;
    hostile.gyroYawRate = 500.0f;
    hostile.gyroPitchRate = std::numeric_limits<float>::infinity();
    hostile.sprint = true;
    hostile.crouch = true;

    const PlayerInputState clean = sanitizePlayerInput(hostile);
    RYK_CHECK(clean.moveForward == 0.0f && clean.moveRight == 0.0f);
    RYK_CHECK(std::fabs(clean.lookDeltaYaw - 1.5f) < 1e-6f);
    RYK_CHECK(std::fabs(clean.lookDeltaPitch + 1.5f) < 1e-6f);
    RYK_CHECK(std::fabs(clean.gyroYawRate - 12.0f) < 1e-6f);
    RYK_CHECK(clean.gyroPitchRate == 0.0f);
    RYK_CHECK(clean.sprint && clean.crouch);
}

void testPhase16GpuBudgetTrackerLifecycleAndRollback() {
    using namespace ryokuen::core;

    MemoryBudgetManager budget(12ULL * 1024ULL * 1024ULL * 1024ULL, 64ULL * 1024ULL * 1024ULL);
    GpuBudgetTracker rendererTracker{};
    GpuBudgetTracker arenaTracker{};

    // Baseline unrelated GameplayEcs allocation must remain untouched across renderer/arena lifecycles
    RYK_CHECK(budget.tryAllocate(MemoryCategory::GameplayEcs, 2ULL * 1024ULL * 1024ULL));

    // Simulate 100 repeated Android surfaceDestroyed/surfaceCreated + partial-init rollback cycles
    for (uint32_t cycle = 0U; cycle < 100U; ++cycle) {
        RYK_CHECK(rendererTracker.tryAllocate(budget, MemoryCategory::Geometry, 8ULL * 1024ULL * 1024ULL));
        RYK_CHECK(rendererTracker.tryAllocate(budget, MemoryCategory::Textures, 2ULL * 1024ULL * 1024ULL));
        RYK_CHECK(arenaTracker.tryAllocate(budget, MemoryCategory::Geometry, 12ULL * 1024ULL * 1024ULL));
        if ((cycle % 2U) == 0U) {
            // Full init succeeds including CSM RenderTargets
            RYK_CHECK(rendererTracker.tryAllocate(budget, MemoryCategory::RenderTargets, 16ULL * 1024ULL * 1024ULL));
            RYK_CHECK(rendererTracker.trackedTotalBytes() == 26ULL * 1024ULL * 1024ULL);
        } else {
            // Partial init fails when an oversized allocation exceeds hard cap -> rollback releases everything
            RYK_CHECK(!rendererTracker.tryAllocate(budget, MemoryCategory::RenderTargets, 50ULL * 1024ULL * 1024ULL));
        }

        arenaTracker.releaseAll(budget);
        rendererTracker.releaseAll(budget);
        // Double releaseAll must be strictly idempotent (never underflow or touch unrelated categories)
        arenaTracker.releaseAll(budget);
        rendererTracker.releaseAll(budget);

        RYK_CHECK(rendererTracker.trackedTotalBytes() == 0ULL);
        RYK_CHECK(arenaTracker.trackedTotalBytes() == 0ULL);
        RYK_CHECK(budget.categoryBytes(MemoryCategory::Geometry) == 0ULL);
        RYK_CHECK(budget.categoryBytes(MemoryCategory::Textures) == 0ULL);
        RYK_CHECK(budget.categoryBytes(MemoryCategory::RenderTargets) == 0ULL);
        RYK_CHECK(budget.categoryBytes(MemoryCategory::GameplayEcs) == 2ULL * 1024ULL * 1024ULL);
        RYK_CHECK(budget.totalUsedBytes() == 2ULL * 1024ULL * 1024ULL);
    }

    // Overflow guard inside GpuBudgetTracker must fail closed
    RYK_CHECK(rendererTracker.tryAllocate(budget, MemoryCategory::Geometry, 1024ULL));
    RYK_CHECK(!rendererTracker.tryAllocate(budget, MemoryCategory::Geometry, std::numeric_limits<uint64_t>::max()));
    rendererTracker.releaseCategory(budget, MemoryCategory::Geometry);
    RYK_CHECK(budget.categoryBytes(MemoryCategory::Geometry) == 0ULL);
}

void testPhase16GeometryArenaAndBlasQuarantineSafety() {
    using namespace ryokuen::graphics;
    using namespace ryokuen::world;

    WorldStreamer streamer(20290417U);
    GeometryArenaPlanner arena{};
    ArenaBlasBudgetPlanner blasPlanner{};

    // Fill all 9 slots at center (0,0) across frames 1..9
    streamer.update({0.0f, 1.75f, 0.0f}, 9U);
    RYK_CHECK(streamer.activeCellCount() == 9U);
    for (uint64_t f = 1ULL; f <= 9ULL; ++f) {
        const auto jobs = arena.syncWithStreamer(streamer, f, 1U);
        RYK_CHECK(jobs.size() == 1U);
    }
    RYK_CHECK(arena.occupiedSlotCount() == 9U && arena.quarantinedSlotCount() == 0U);

    // Build all 9 BLAS entries across frames 1..9
    for (uint64_t f = 1ULL; f <= 9ULL; ++f) {
        const auto bj = blasPlanner.planBuilds({0.0f, 0.0f, 0.0f}, arena.slots(), f, 1U);
        RYK_CHECK(bj.size() == 1U);
    }
    RYK_CHECK(blasPlanner.builtSlotCount() == 9U && blasPlanner.quarantinedSlotCount() == 0U);

    // Move east by 1 cell (+300m) -> 3 western cells evict and 3 eastern cells enter active window
    streamer.update({300.0f, 1.75f, 0.0f}, 9U);
    RYK_CHECK(streamer.activeCellCount() == 9U);

    // Frame 10 (eviction frame N): evicted slots enter quarantine; ZERO immediate overwrite DMA jobs!
    const auto jobsF10 = arena.syncWithStreamer(streamer, 10ULL, 1U);
    RYK_CHECK(jobsF10.empty());
    RYK_CHECK(arena.occupiedSlotCount() == 6U);
    RYK_CHECK(arena.quarantinedSlotCount() == 3U);
    RYK_CHECK(arena.pendingUploadCount() == 3U);

    // Frame 11 (N+1): still inside kQuarantineFrames=2 -> still ZERO overwrite DMA jobs!
    const auto jobsF11 = arena.syncWithStreamer(streamer, 11ULL, 1U);
    RYK_CHECK(jobsF11.empty());
    RYK_CHECK(arena.quarantinedSlotCount() == 3U);
    RYK_CHECK(arena.pendingUploadCount() == 3U);

    // Frame 12 (N+2): quarantined slots graduate -> safe DMA upload resumes cleanly!
    const auto jobsF12 = arena.syncWithStreamer(streamer, 12ULL, 1U);
    RYK_CHECK(jobsF12.size() == 1U);
    RYK_CHECK(arena.quarantinedSlotCount() == 0U);
    RYK_CHECK(arena.occupiedSlotCount() == 7U);

    // Verify ArenaBlasBudgetPlanner also enforces 2-frame quarantine before rebuilding an invalidated slot
    auto mutatedSlots = arena.slots();
    // Pick a currently built BLAS slot and change its cellKey so it invalidates on Frame 20
    uint32_t targetSlot = ArenaBlasBudgetPlanner::kSlotCount;
    for (uint32_t i = 0U; i < ArenaBlasBudgetPlanner::kSlotCount; ++i) {
        if (blasPlanner.records()[i].built && mutatedSlots[i].occupied) {
            targetSlot = i;
            break;
        }
    }
    RYK_CHECK(targetSlot < ArenaBlasBudgetPlanner::kSlotCount);
    // Keep only already-built slots plus our mutated target slot so targetSlot is the sole candidate
    for (uint32_t i = 0U; i < ArenaBlasBudgetPlanner::kSlotCount; ++i) {
        if (i != targetSlot && !blasPlanner.records()[i].built) {
            mutatedSlots[i].occupied = false;
        }
    }
    mutatedSlots[targetSlot].cellKey ^= 0x12345678ULL;

    // Frame 20: targetSlot invalidates into quarantine -> MUST NOT rebuild on Frame 20
    const auto blasF20 = blasPlanner.planBuilds({0.0f, 0.0f, 0.0f}, mutatedSlots, 20ULL, 1U);
    RYK_CHECK(blasF20.empty());
    RYK_CHECK(blasPlanner.records()[targetSlot].retired && !blasPlanner.records()[targetSlot].built);

    // Frame 21 (N+1): still quarantined -> MUST NOT rebuild on Frame 21
    const auto blasF21 = blasPlanner.planBuilds({0.0f, 0.0f, 0.0f}, mutatedSlots, 21ULL, 1U);
    RYK_CHECK(blasF21.empty());
    RYK_CHECK(blasPlanner.records()[targetSlot].retired);

    // Frame 22 (N+2): quarantine expired -> cleanly rebuilds targetSlot!
    const auto blasF22 = blasPlanner.planBuilds({0.0f, 0.0f, 0.0f}, mutatedSlots, 22ULL, 1U);
    RYK_CHECK(blasF22.size() == 1U && blasF22[0].slotIndex == targetSlot);
    RYK_CHECK(blasPlanner.records()[targetSlot].built && !blasPlanner.records()[targetSlot].retired);
}

void testPhase16GltfStrictFailClosedAndRykcColliderInvariants() {
    using namespace ryokuen::assets;
    using namespace ryokuen::security;
    using namespace ryokuen::world;

    auto buildGlb = [](const std::string& jsonStr, const std::vector<uint8_t>& binData) -> std::vector<std::byte> {
        std::string paddedJson = jsonStr;
        while ((paddedJson.size() % 4U) != 0U) paddedJson.push_back(' ');
        std::vector<uint8_t> paddedBin = binData;
        while ((paddedBin.size() % 4U) != 0U) paddedBin.push_back(0U);

        const uint32_t totalLen = static_cast<uint32_t>(12U + 8U + paddedJson.size() + 8U + paddedBin.size());
        std::vector<uint8_t> raw;
        raw.reserve(totalLen);
        auto pushU32 = [&](uint32_t v) {
            raw.push_back(static_cast<uint8_t>(v & 0xFFU));
            raw.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
            raw.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
            raw.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
        };
        pushU32(0x46546C67U); // "glTF"
        pushU32(2U);          // version 2
        pushU32(totalLen);
        pushU32(static_cast<uint32_t>(paddedJson.size()));
        pushU32(0x4E4F534AU); // "JSON"
        raw.insert(raw.end(), paddedJson.begin(), paddedJson.end());
        pushU32(static_cast<uint32_t>(paddedBin.size()));
        pushU32(0x004E4942U); // "BIN\0"
        raw.insert(raw.end(), paddedBin.begin(), paddedBin.end());

        std::vector<std::byte> out(raw.size());
        std::memcpy(out.data(), raw.data(), raw.size());
        return out;
    };

    // Valid 3-vertex triangle binary (36B float3 positions + 4B UNSIGNED_BYTE indices [0,1,2,0])
    const std::array<float, 9> validPos{0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    std::vector<uint8_t> validBin(40U, 0U);
    std::memcpy(validBin.data(), validPos.data(), 36U);
    validBin[36] = 0U;
    validBin[37] = 1U;
    validBin[38] = 2U;

    const std::string validU8Json =
        "{\"asset\":{\"version\":\"2.0\"},"
        "\"buffers\":[{\"byteLength\":40}],"
        "\"bufferViews\":["
        "{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},"
        "{\"buffer\":0,\"byteOffset\":36,\"byteLength\":4}],"
        "\"accessors\":["
        "{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},"
        "{\"bufferView\":1,\"componentType\":5121,\"count\":3,\"type\":\"SCALAR\"}],"
        "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0},\"indices\":1}]}]}";

    // 1. Valid UNSIGNED_BYTE indexed glTF 2.0 must load cleanly
    LoadedGltfMesh okMesh{};
    const auto okGlb = buildGlb(validU8Json, validBin);
    RYK_CHECK(loadGltfFromMemoryStrict(okGlb, okMesh));
    RYK_CHECK(okMesh.vertices.size() == 3U && okMesh.indices.size() == 3U);
    RYK_CHECK(okMesh.indices[0] == 0U && okMesh.indices[1] == 1U && okMesh.indices[2] == 2U);

    // 2. maxIndices DoS cap must reject cleanly
    LoadedGltfMesh capMesh{};
    RYK_CHECK(!loadGltfFromMemoryStrict(okGlb, capMesh, 250000U, 2U));
    RYK_CHECK(capMesh.vertices.empty() && capMesh.indices.empty());

    // 3. Single out-of-range index (idx=9 >= 3 vertices) MUST fail-closed (never silently skip!)
    std::vector<uint8_t> oobBin = validBin;
    oobBin[38] = 9U;
    LoadedGltfMesh oobMesh{};
    RYK_CHECK(!loadGltfFromMemoryStrict(buildGlb(validU8Json, oobBin), oobMesh));
    RYK_CHECK(oobMesh.vertices.empty() && oobMesh.indices.empty());

    // 4. Non-zero byteStride on indices bufferView (Khronos glTF 2.0 violation) MUST fail-closed
    const std::string stridedIdxJson =
        "{\"asset\":{\"version\":\"2.0\"},"
        "\"buffers\":[{\"byteLength\":40}],"
        "\"bufferViews\":["
        "{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},"
        "{\"buffer\":0,\"byteOffset\":36,\"byteLength\":4,\"byteStride\":4}],"
        "\"accessors\":["
        "{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},"
        "{\"bufferView\":1,\"componentType\":5121,\"count\":3,\"type\":\"SCALAR\"}],"
        "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0},\"indices\":1}]}]}";
    LoadedGltfMesh strideMesh{};
    RYK_CHECK(!loadGltfFromMemoryStrict(buildGlb(stridedIdxJson, validBin), strideMesh));

    // 5. Non-multiple-of-3 triangle index count (count=2) MUST fail-closed
    const std::string badCountJson =
        "{\"asset\":{\"version\":\"2.0\"},"
        "\"buffers\":[{\"byteLength\":40}],"
        "\"bufferViews\":["
        "{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},"
        "{\"buffer\":0,\"byteOffset\":36,\"byteLength\":4}],"
        "\"accessors\":["
        "{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},"
        "{\"bufferView\":1,\"componentType\":5121,\"count\":2,\"type\":\"SCALAR\"}],"
        "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0},\"indices\":1}]}]}";
    LoadedGltfMesh badCountMesh{};
    RYK_CHECK(!loadGltfFromMemoryStrict(buildGlb(badCountJson, validBin), badCountMesh));

    // 6. NaN vertex POSITION float MUST fail-closed
    std::vector<uint8_t> nanBin = validBin;
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(nanBin.data() + 12U, &qnan, sizeof(float));
    LoadedGltfMesh nanMesh{};
    RYK_CHECK(!loadGltfFromMemoryStrict(buildGlb(validU8Json, nanBin), nanMesh));
    RYK_CHECK(nanMesh.vertices.empty());

    // 7. Mismatched NORMAL count (2 normals for 3 positions) MUST fail-closed
    std::vector<uint8_t> normBin(64U, 0U);
    std::memcpy(normBin.data(), validPos.data(), 36U);
    const std::array<float, 6> twoNormals{0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    std::memcpy(normBin.data() + 36U, twoNormals.data(), 24U);
    normBin[60] = 0U;
    normBin[61] = 1U;
    normBin[62] = 2U;
    const std::string badNormJson =
        "{\"asset\":{\"version\":\"2.0\"},"
        "\"buffers\":[{\"byteLength\":64}],"
        "\"bufferViews\":["
        "{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},"
        "{\"buffer\":0,\"byteOffset\":36,\"byteLength\":24},"
        "{\"buffer\":0,\"byteOffset\":60,\"byteLength\":4}],"
        "\"accessors\":["
        "{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},"
        "{\"bufferView\":1,\"componentType\":5126,\"count\":2,\"type\":\"VEC3\"},"
        "{\"bufferView\":2,\"componentType\":5121,\"count\":3,\"type\":\"SCALAR\"}],"
        "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0,\"NORMAL\":1},\"indices\":2}]}]}";
    LoadedGltfMesh badNormMesh{};
    RYK_CHECK(!loadGltfFromMemoryStrict(buildGlb(badNormJson, normBin), badNormMesh));

    // 8. RYKC chunk collider invariants (Q128:A): inverted AABB (min > max) and NaN collider
    //    MUST fail-closed EVEN WHEN the SHA-256 header digest is recomputed to match!
    constexpr size_t kRykcHeaderBytes = 68U; // 9 x uint32_t (36B) + 32B SHA-256
    auto resignChunk = [](std::vector<std::byte>& chunk) {
        const auto payload = std::span<const std::byte>(
            chunk.data() + kRykcHeaderBytes,
            chunk.size() - kRykcHeaderBytes);
        const auto digest = Sha256::compute(payload);
        std::memcpy(chunk.data() + 36U, digest.data(), digest.size());
    };

    std::vector<std::byte> validChunk = WorldStreamer::serializeVerifiedCellChunk({0, 0}, 20290417U);
    StreamedCellData parsedCell{};
    RYK_CHECK(WorldStreamer::validateAndDeserializeChunk(validChunk, parsedCell));
    RYK_CHECK(!parsedCell.mesh.colliders.empty());

    uint32_t vCount = 0U, iCount = 0U, cCount = 0U;
    std::memcpy(&vCount, validChunk.data() + 20U, 4U);
    std::memcpy(&iCount, validChunk.data() + 24U, 4U);
    std::memcpy(&cCount, validChunk.data() + 28U, 4U);
    RYK_CHECK(cCount > 0U);
    const size_t firstColliderOff =
        kRykcHeaderBytes +
        static_cast<size_t>(vCount) * sizeof(CityVertex) +
        static_cast<size_t>(iCount) * sizeof(uint32_t);
    RYK_CHECK(firstColliderOff + sizeof(AabbCollider) <= validChunk.size());

    // 8a. Inverted AABB collider (minBounds.x > maxBounds.x) with valid re-signed SHA-256 -> fail-closed
    std::vector<std::byte> invertedChunk = validChunk;
    AabbCollider badAabb{};
    std::memcpy(&badAabb, invertedChunk.data() + firstColliderOff, sizeof(AabbCollider));
    std::swap(badAabb.minBounds.x, badAabb.maxBounds.x);
    if (badAabb.minBounds.x <= badAabb.maxBounds.x) {
        badAabb.minBounds.x = badAabb.maxBounds.x + 5.0f;
    }
    std::memcpy(invertedChunk.data() + firstColliderOff, &badAabb, sizeof(AabbCollider));
    resignChunk(invertedChunk);
    StreamedCellData rejectedCell{};
    RYK_CHECK(!WorldStreamer::validateAndDeserializeChunk(invertedChunk, rejectedCell));

    // 8b. NaN collider bound with valid re-signed SHA-256 -> fail-closed
    std::vector<std::byte> nanColChunk = validChunk;
    AabbCollider nanAabb{};
    std::memcpy(&nanAabb, nanColChunk.data() + firstColliderOff, sizeof(AabbCollider));
    nanAabb.maxBounds.y = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(nanColChunk.data() + firstColliderOff, &nanAabb, sizeof(AabbCollider));
    resignChunk(nanColChunk);
    RYK_CHECK(!WorldStreamer::validateAndDeserializeChunk(nanColChunk, rejectedCell));
}

void testPhase17PhysicalAliasPlanOverflowAndLargeAlignment() {
    using namespace ryokuen::graphics;

    // 1. Near-UINT64_MAX sizeBytes alignment overflow MUST fail closed (Q134:A)
    const std::vector<PhysicalAliasRequest> overflowAlignReqs{
        {1U, 0U, std::numeric_limits<uint64_t>::max() - 1024ULL, 65536ULL, 1U, 4U}
    };
    const PhysicalAliasPlan overflowAlignPlan = computePhysicalAliasPlan(overflowAlignReqs);
    RYK_CHECK(!overflowAlignPlan.valid);

    // 2. Cumulative unaliasedBytes sum overflow across two huge allocations MUST fail closed
    const uint64_t halfPlus = (std::numeric_limits<uint64_t>::max() / 2ULL) + 131072ULL;
    const std::vector<PhysicalAliasRequest> overflowSumReqs{
        {1U, 0U, halfPlus, 65536ULL, 1U, 2U},
        {2U, 0U, halfPlus, 65536ULL, 3U, 4U}
    };
    const PhysicalAliasPlan overflowSumPlan = computePhysicalAliasPlan(overflowSumReqs);
    RYK_CHECK(!overflowSumPlan.valid);

    // 3. Large 256 KiB alignment + mixed overlapping & disjoint lifetimes -> strict divisibility, aliasing savings, zero overlap
    constexpr uint64_t kAlign256K = 256ULL * 1024ULL;
    const std::vector<PhysicalAliasRequest> alignReqs{
        {10U, 0U, 300ULL * 1024ULL, kAlign256K, 1U, 2U},
        {11U, 0U, 400ULL * 1024ULL, kAlign256K, 1U, 3U}, // overlaps 10U
        {12U, 0U, 280ULL * 1024ULL, kAlign256K, 3U, 5U}, // disjoint from 10U -> can alias 10U
        {13U, 0U, 350ULL * 1024ULL, kAlign256K, 4U, 6U}, // disjoint from 10U & 11U
        {14U, 0U, 128ULL * 1024ULL, 65536ULL,   6U, 8U}
    };
    const PhysicalAliasPlan alignPlan = computePhysicalAliasPlan(alignReqs);
    RYK_CHECK(alignPlan.valid);
    RYK_CHECK(alignPlan.bindings.size() == alignReqs.size());
    RYK_CHECK(alignPlan.aliasedBytes < alignPlan.unaliasedBytes);

    for (const auto& b : alignPlan.bindings) {
        uint64_t reqAlign = 65536ULL;
        for (const auto& r : alignReqs) {
            if (r.resource == b.resource) {
                reqAlign = r.alignmentBytes;
                break;
            }
        }
        RYK_CHECK((b.offsetBytes % reqAlign) == 0ULL);
    }
    for (size_t i = 0U; i < alignPlan.bindings.size(); ++i) {
        for (size_t j = i + 1U; j < alignPlan.bindings.size(); ++j) {
            const auto& a = alignPlan.bindings[i];
            const auto& b = alignPlan.bindings[j];
            if (a.heapIndex != b.heapIndex) continue;
            const bool timeOverlap = !(a.lastOrder < b.firstOrder || b.lastOrder < a.firstOrder);
            if (timeOverlap) {
                const bool memOverlap =
                    (a.offsetBytes < (b.offsetBytes + b.sizeBytes)) &&
                    (b.offsetBytes < (a.offsetBytes + a.sizeBytes));
                RYK_CHECK(!memOverlap);
            }
        }
    }
}

void testPhase17TripleBufferWaitFreeConcurrencyAndAudioParams() {
    using namespace ryokuen::core;
    using namespace ryokuen::audio;

    struct ChecksumPacket {
        uint64_t seq{0ULL};
        uint64_t invSeq{~0ULL};
        std::array<uint64_t, 4> lanes{0ULL, 0ULL, 0ULL, 0ULL};
        uint64_t checksum{0ULL};
    };
    auto makePacket = [](uint64_t seq) noexcept -> ChecksumPacket {
        ChecksumPacket p{};
        p.seq = seq;
        p.invSeq = ~seq;
        p.lanes[0] = seq * 3ULL + 1ULL;
        p.lanes[1] = seq * 7ULL + 5ULL;
        p.lanes[2] = seq * 13ULL + 11ULL;
        p.lanes[3] = seq * 29ULL + 17ULL;
        p.checksum = p.seq ^ p.invSeq ^ p.lanes[0] ^ p.lanes[1] ^ p.lanes[2] ^ p.lanes[3];
        return p;
    };
    auto isValidPacket = [](const ChecksumPacket& p) noexcept -> bool {
        if (p.invSeq != ~p.seq) return false;
        if (p.lanes[0] != p.seq * 3ULL + 1ULL) return false;
        if (p.lanes[1] != p.seq * 7ULL + 5ULL) return false;
        if (p.lanes[2] != p.seq * 13ULL + 11ULL) return false;
        if (p.lanes[3] != p.seq * 29ULL + 17ULL) return false;
        const uint64_t expected = p.seq ^ p.invSeq ^ p.lanes[0] ^ p.lanes[1] ^ p.lanes[2] ^ p.lanes[3];
        return p.checksum == expected;
    };

    // 1. Single-thread coalescing & reset semantics (Q135:A)
    TripleBuffer<ChecksumPacket> tb(makePacket(0ULL));
    RYK_CHECK(isValidPacket(tb.readLatest()) && tb.readLatest().seq == 0ULL);
    tb.write(makePacket(1ULL));
    tb.write(makePacket(2ULL));
    tb.write(makePacket(3ULL));
    const ChecksumPacket afterBurst = tb.readLatest();
    RYK_CHECK(isValidPacket(afterBurst) && afterBurst.seq == 3ULL);
    // Repeated read without new write must keep returning slot 3 cleanly
    RYK_CHECK(tb.readLatest().seq == 3ULL);
    tb.reset(makePacket(0ULL));
    RYK_CHECK(isValidPacket(tb.readLatest()) && tb.readLatest().seq == 0ULL);

    // 2. Real 2-thread concurrent wait-free stress test (50,000 sequential publishes, zero torn reads!)
    constexpr uint64_t kTotalPublishes = 50000ULL;
    std::atomic<bool> producerDone{false};
    std::thread producer([&]() {
        for (uint64_t s = 1ULL; s <= kTotalPublishes; ++s) {
            tb.write(makePacket(s));
        }
        producerDone.store(true, std::memory_order_release);
    });

    uint64_t prevSeq = 0ULL;
    uint64_t validReads = 0ULL;
    bool tornReadDetected = false;
    bool nonMonotonicDetected = false;
    while (true) {
        const ChecksumPacket snap = tb.readLatest();
        if (!isValidPacket(snap)) {
            tornReadDetected = true;
            break;
        }
        if (snap.seq < prevSeq) {
            nonMonotonicDetected = true;
            break;
        }
        prevSeq = snap.seq;
        ++validReads;
        if (producerDone.load(std::memory_order_acquire) && prevSeq == kTotalPublishes) {
            break;
        }
    }
    producer.join();
    RYK_CHECK(!tornReadDetected);
    RYK_CHECK(!nonMonotonicDetected);
    RYK_CHECK(prevSeq == kTotalPublishes);
    RYK_CHECK(validReads > 0ULL);

    // 3. SpatialAudioEngine TripleBuffer integration: rapid listener parameter bursts + stereo output integrity
    SpatialAudioEngine audioEng{};
    for (uint32_t k = 1U; k <= 32U; ++k) {
        SpatialAudioParams p{};
        p.rainWetness = 0.85f;
        p.inVehicle = (k % 2U == 0U);
        p.engineRpm = 2400.0f + static_cast<float>(k) * 50.0f;
        p.vehicleSpeedKmh = 65.0f;
        p.zone = AcousticZone::UnderpassEcho;
        audioEng.updateListenerParams(p);
    }
    std::vector<float> stereoOut(512U * 2U, 0.0f);
    audioEng.renderStereoFrames(stereoOut);
    bool allFiniteBounded = true;
    for (float sample : stereoOut) {
        if (!std::isfinite(sample) || std::fabs(sample) > 1.0f) {
            allFiniteBounded = false;
            break;
        }
    }
    RYK_CHECK(allFiniteBounded);
    const auto snap = audioEng.latestReactiveSnapshot();
    RYK_CHECK(snap.engineHarmonicEnergy > 0.01f && snap.rainImpactEnergy > 0.01f);
}

void testPhase17RenderTargetsBudgetTrackerSwapchainCycle() {
    using namespace ryokuen::core;

    // 1. Independent swapchainBudgetTracker_ vs persistent static budgetTracker_ across 50 resize cycles (Q134:A)
    MemoryBudgetManager budget(12ULL * 1024ULL * 1024ULL * 1024ULL, 768ULL * 1024ULL * 1024ULL);
    GpuBudgetTracker staticTracker{};
    GpuBudgetTracker swapchainTracker{};

    constexpr uint64_t kStaticGeomBytes = 48ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kStaticTexBytes = 12ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kCsmTargetBytes = 8ULL * 1024ULL * 1024ULL;
    RYK_CHECK(staticTracker.tryAllocate(budget, MemoryCategory::Geometry, kStaticGeomBytes));
    RYK_CHECK(staticTracker.tryAllocate(budget, MemoryCategory::Textures, kStaticTexBytes));
    RYK_CHECK(staticTracker.tryAllocate(budget, MemoryCategory::RenderTargets, kCsmTargetBytes));

    const std::array<uint64_t, 3> rgResSizes{{
        54ULL * 1024ULL * 1024ULL,  // 1080p persistent + aliased RenderGraph (lazy gbuf0/gbuf2 = 0B)
        96ULL * 1024ULL * 1024ULL,  // 2772x1280 POCO F7 native RenderGraph
        34ULL * 1024ULL * 1024ULL   // 720p split-screen window RenderGraph
    }};

    for (uint32_t cycle = 0U; cycle < 50U; ++cycle) {
        const uint64_t rgBytes = rgResSizes[cycle % rgResSizes.size()];
        swapchainTracker.releaseAll(budget);
        RYK_CHECK(swapchainTracker.trackedTotalBytes() == 0ULL);
        RYK_CHECK(budget.categoryBytes(MemoryCategory::RenderTargets) == kCsmTargetBytes);
        RYK_CHECK(swapchainTracker.tryAllocate(budget, MemoryCategory::RenderTargets, rgBytes));
        RYK_CHECK(swapchainTracker.trackedCategoryBytes(MemoryCategory::RenderTargets) == rgBytes);
        RYK_CHECK(budget.categoryBytes(MemoryCategory::RenderTargets) == kCsmTargetBytes + rgBytes);
        RYK_CHECK(budget.categoryBytes(MemoryCategory::Geometry) == kStaticGeomBytes);
    }

    // 2. Over-budget swapchain allocation fails closed cleanly without disturbing static allocations
    swapchainTracker.releaseAll(budget);
    RYK_CHECK(!swapchainTracker.tryAllocate(budget, MemoryCategory::RenderTargets, 760ULL * 1024ULL * 1024ULL));
    RYK_CHECK(swapchainTracker.trackedTotalBytes() == 0ULL);
    RYK_CHECK(budget.categoryBytes(MemoryCategory::RenderTargets) == kCsmTargetBytes);

    // 3. Full shutdown releases both trackers to exact 0-byte residual
    swapchainTracker.releaseAll(budget);
    staticTracker.releaseAll(budget);
    RYK_CHECK(budget.totalUsedBytes() == 0ULL);
}

void testPhase18RtScratchAlignmentContractAndBoundedBlasPool() {
    using namespace ryokuen::graphics;

    // 1. normalizePowerOfTwoAlignment boundary & overflow checks (Q139:A / Idea 2)
    RYK_CHECK(normalizePowerOfTwoAlignment(0ULL) == 1ULL);
    RYK_CHECK(normalizePowerOfTwoAlignment(1ULL) == 1ULL);
    RYK_CHECK(normalizePowerOfTwoAlignment(16ULL) == 16ULL);
    RYK_CHECK(normalizePowerOfTwoAlignment(192ULL) == 256ULL);
    RYK_CHECK(normalizePowerOfTwoAlignment(256ULL) == 256ULL);
    RYK_CHECK(normalizePowerOfTwoAlignment((1ULL << 63) + 1ULL) == 0ULL);

    // 2. alignDeviceAddressUp across unaligned base BDA 0x100040 & power-of-two alignments 16..4096
    const std::array<uint64_t, 6> aligns{{16ULL, 64ULL, 128ULL, 256ULL, 512ULL, 4096ULL}};
    for (uint64_t a : aligns) {
        const uint64_t aligned = alignDeviceAddressUp(0x100040ULL, a);
        RYK_CHECK(aligned >= 0x100040ULL);
        RYK_CHECK((aligned % a) == 0ULL);
        RYK_CHECK((aligned - 0x100040ULL) < a);
    }
    RYK_CHECK(alignDeviceAddressUp(0ULL, 256ULL) == 0ULL);
    RYK_CHECK(alignDeviceAddressUp(UINT64_MAX - 8ULL, 256ULL) == 0ULL);

    // 3. computeAlignedScratchPlan ensures alignedAddr + requiredBytes <= baseAddr + allocBytes
    const RtAlignedScratchPlan p256 = computeAlignedScratchPlan(131072ULL, 256ULL);
    RYK_CHECK(p256.valid);
    RYK_CHECK(p256.alignmentBytes == 256ULL);
    RYK_CHECK(p256.allocBytes == 131072ULL + 255ULL);
    const uint64_t worstBase = 0x200001ULL;
    const uint64_t worstAligned = alignDeviceAddressUp(worstBase, p256.alignmentBytes);
    RYK_CHECK((worstAligned % 256ULL) == 0ULL);
    RYK_CHECK(worstAligned + p256.requiredBytes <= worstBase + p256.allocBytes);

    // Overflow fail-closed
    const RtAlignedScratchPlan pOverflow = computeAlignedScratchPlan(UINT64_MAX - 10ULL, 256ULL);
    RYK_CHECK(!pOverflow.valid);

    // 4. computeBoundedArenaBlasBudget 16 MiB cap & overflow rejection
    constexpr uint64_t kCap16MiB = 16ULL * 1024ULL * 1024ULL;
    const BoundedArenaBlasPoolPlan okPool = computeBoundedArenaBlasBudget(
        1500ULL * 1024ULL, 512ULL * 1024ULL, 2U, 9U, kCap16MiB);
    RYK_CHECK(okPool.valid);
    RYK_CHECK(okPool.slotCount == 9U);
    RYK_CHECK(okPool.totalPoolBytes <= kCap16MiB);

    const BoundedArenaBlasPoolPlan tightPool = computeBoundedArenaBlasBudget(
        3ULL * 1024ULL * 1024ULL, 1ULL * 1024ULL * 1024ULL, 2U, 9U, kCap16MiB);
    RYK_CHECK(tightPool.valid);
    RYK_CHECK(tightPool.slotCount == 4U); // (16 - 2) / 3 = 4 slots
    RYK_CHECK(tightPool.totalPoolBytes <= kCap16MiB);

    const BoundedArenaBlasPoolPlan overScratch = computeBoundedArenaBlasBudget(
        1024ULL * 1024ULL, 10ULL * 1024ULL * 1024ULL, 2U, 9U, kCap16MiB);
    RYK_CHECK(!overScratch.valid);

    const BoundedArenaBlasPoolPlan overflowScratch = computeBoundedArenaBlasBudget(
        1024ULL, UINT64_MAX, 2U, 9U, kCap16MiB);
    RYK_CHECK(!overflowScratch.valid);
}

void testPhase18RenderGraphMultiWriterWarOverflowAndUninitializedRead() {
    using namespace ryokuen::graphics;

    // 1. Multi-writer chain Write(P0) -> Read(P1) -> Write(P2) -> Read(P3) compiles validly in [0,1,2,3] (Q140:A)
    RenderGraphBuilder multi{};
    const auto rTex = multi.declareImage("AccumTex", 1280U, 720U, 1U, 4U, false, true, false);
    multi.addPass("P0_Init", RgPassType::Compute, true, {}, {{rTex, RgUsage::StorageWrite}});
    multi.addPass("P1_ReadA", RgPassType::Compute, true, {{rTex, RgUsage::SampledRead}}, {});
    multi.addPass("P2_Update", RgPassType::Compute, true, {}, {{rTex, RgUsage::StorageWrite}});
    multi.addPass("P3_ReadB", RgPassType::Graphics, true, {{rTex, RgUsage::SampledRead}}, {});

    const CompiledRenderGraph compiled = multi.compile();
    RYK_CHECK(compiled.valid);
    RYK_CHECK(compiled.executionOrder.size() == 4U);
    RYK_CHECK(compiled.executionOrder[0] == 0U && compiled.executionOrder[1] == 1U &&
              compiled.executionOrder[2] == 2U && compiled.executionOrder[3] == 3U);

    // 2. Uninitialized transient resource read (never written before read) MUST fail closed
    RenderGraphBuilder uninit{};
    const auto rBad = uninit.declareImage("UninitTransient", 640U, 360U, 1U, 4U, false, true, false);
    uninit.addPass("BadReader", RgPassType::Compute, true, {{rBad, RgUsage::SampledRead}}, {});
    const CompiledRenderGraph uninitCompiled = uninit.compile();
    RYK_CHECK(!uninitCompiled.valid);

    // 3. Explicit cyclic dependency (P0 writes A reads B, P1 writes B reads A) still rejected fail-closed
    RenderGraphBuilder cyclic{};
    const auto rA = cyclic.declareImage("A", 256U, 256U, 1U, 4U, false, false, false);
    const auto rB = cyclic.declareImage("B", 256U, 256U, 1U, 4U, false, false, false);
    cyclic.addPass("C0", RgPassType::Compute, true, {{rB, RgUsage::SampledRead}}, {{rA, RgUsage::StorageWrite}});
    cyclic.addPass("C1", RgPassType::Compute, true, {{rA, RgUsage::SampledRead}}, {{rB, RgUsage::StorageWrite}});
    RYK_CHECK(!cyclic.compile().valid);

    // 4. Near-UINT64_MAX transient buffer size overflow MUST fail closed
    RenderGraphBuilder ovf{};
    const auto rHuge = ovf.declareBuffer("HugeBuf", UINT64_MAX - 1024ULL, true, false);
    ovf.addPass("WriteHuge", RgPassType::Compute, true, {}, {{rHuge, RgUsage::StorageWrite}});
    ovf.addPass("ReadHuge", RgPassType::Compute, true, {{rHuge, RgUsage::StorageRead}}, {});
    RYK_CHECK(!ovf.compile().valid);
}

void testPhase18EcsFlatSparseSetDestroyDuringEachAndGenRetirement() {
    using namespace ryokuen::ecs;

    // 1. Pure generation retirement contract prevents UINT32_MAX -> 0 wraparound (Q141:A / Idea 3)
    uint32_t nextGen = 0U;
    RYK_CHECK(advanceEntityGenerationOrRetire(1U, nextGen) && nextGen == 2U);
    RYK_CHECK(advanceEntityGenerationOrRetire(UINT32_MAX - 1U, nextGen) && nextGen == UINT32_MAX);
    RYK_CHECK(!advanceEntityGenerationOrRetire(UINT32_MAX, nextGen) && nextGen == UINT32_MAX);
    RYK_CHECK(!advanceEntityGenerationOrRetire(0U, nextGen));

    // 2. Flat sparse-set each() destroying every even entity mid-iteration visits 100% with zero skips
    struct TagComp { uint32_t id{0U}; };
    Registry reg{};
    std::vector<Entity> created;
    created.reserve(64U);
    for (uint32_t i = 0U; i < 64U; ++i) {
        const Entity e = reg.create();
        RYK_CHECK(reg.isAlive(e));
        reg.emplace<TagComp>(e, TagComp{i});
        created.push_back(e);
    }
    RYK_CHECK(reg.aliveCount() == 64U);

    uint32_t visited = 0U;
    uint32_t destroyedDuringEach = 0U;
    reg.each<TagComp>([&](Entity e, TagComp& c) {
        ++visited;
        if ((c.id % 2U) == 0U) {
            RYK_CHECK(reg.destroy(e));
            ++destroyedDuringEach;
        }
    });
    RYK_CHECK(visited == 64U);
    RYK_CHECK(destroyedDuringEach == 32U);
    RYK_CHECK(reg.aliveCount() == 32U);

    for (uint32_t i = 0U; i < 64U; ++i) {
        if ((i % 2U) == 0U) {
            RYK_CHECK(!reg.isAlive(created[i]));
            RYK_CHECK(reg.get<TagComp>(created[i]) == nullptr);
        } else {
            RYK_CHECK(reg.isAlive(created[i]));
            auto* comp = reg.get<TagComp>(created[i]);
            RYK_CHECK(comp != nullptr && comp->id == i);
        }
    }

    // 3. 2,000 create/emplace/destroy/recycle cycles verify O(1) aliveCount & monotonic generation bump
    for (uint32_t iter = 0U; iter < 2000U; ++iter) {
        const Entity e = reg.create();
        RYK_CHECK(reg.isAlive(e));
        reg.emplace<TagComp>(e, TagComp{1000U + iter});
        RYK_CHECK(reg.aliveCount() == 33U);
        RYK_CHECK(reg.destroy(e));
        RYK_CHECK(!reg.isAlive(e));
        RYK_CHECK(reg.aliveCount() == 32U);
    }
}

void testPhase18RecoveryLeaseAssetManifestStrictAndVehicleNanFirewall() {
    using namespace ryokuen::core;
    using namespace ryokuen::security;
    using namespace ryokuen::world;

    // 1. Time-Bounded ExitInfo Recovery Lease (60s Nominal + <72% memory utilization) (Phase 18 Idea 1)
    RenderGraphGovernor gov{};
    QualityControlState nominal{};
    nominal.tier = ThermalTier::Nominal;
    nominal.targetFps = 60U;
    nominal.drsScale = 0.85f;
    nominal.allowOptionalRayQuery = true;

    gov.notifyMemoryAnomaly();
    RYK_CHECK(gov.isAnomalyLeaseActive() && gov.qualityStep() == 2U);

    // High memory utilization (>=72%) must hold safe-mode lease even across 100s of fast frames
    for (int i = 0; i < 500; ++i) {
        (void)gov.evaluate(8.0f, 8.0f, nominal, true, true, 0.20f, 0.80f);
    }
    RYK_CHECK(gov.isAnomalyLeaseActive());
    RYK_CHECK(gov.qualityStep() == 2U);
    RYK_CHECK(gov.stableLeaseSeconds() == 0.0f);

    // 50s (<60s) of Nominal + low memory (55%) still holds lease
    for (int i = 0; i < 250; ++i) {
        (void)gov.evaluate(8.0f, 8.0f, nominal, true, true, 0.20f, 0.55f);
    }
    RYK_CHECK(gov.isAnomalyLeaseActive());
    RYK_CHECK(gov.qualityStep() == 2U);

    // Remaining 11s crosses 60s -> lease expires and qualityStep steps down to 1
    for (int i = 0; i < 60; ++i) {
        (void)gov.evaluate(8.0f, 8.0f, nominal, true, true, 0.20f, 0.55f);
    }
    RYK_CHECK(!gov.isAnomalyLeaseActive());
    RYK_CHECK(gov.qualityStep() <= 1U);

    // 2. Strict hex & duplicate-path fail-closed AssetIntegrityManifest (Q138:A)
    AssetIntegrityManifest m{};
    RYK_CHECK(!m.parseManifestText(
        "ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef0123456789  shaders/a.spv\n")); // Uppercase rejected
    RYK_CHECK(!m.parseManifestText(
        "zzzzzz0123456789abcdef0123456789abcdef0123456789abcdef0123456789  shaders/a.spv\n")); // Non-hex rejected
    RYK_CHECK(!m.parseManifestText(
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef  shaders/dup.spv\n"
        "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210  shaders/dup.spv\n")); // Duplicate path rejected
    RYK_CHECK(m.parseManifestText(
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef  shaders/ok.spv\n"));

    // 3. VehiclePhysics::step() NaN/Inf input firewall (Q138:A)
    VehiclePhysics car{};
    car.reset({0.0f, 0.0f, 0.0f}, 0.0f);
    VehicleInput hostile{};
    hostile.steer = std::numeric_limits<float>::quiet_NaN();
    hostile.throttle = std::numeric_limits<float>::infinity();
    hostile.brake = -std::numeric_limits<float>::infinity();
    car.step(1.0f / 60.0f, hostile, 0.5f, {});
    RYK_CHECK(std::isfinite(car.position().x) && std::isfinite(car.position().z));
    RYK_CHECK(std::isfinite(car.yaw()) && std::isfinite(car.cockpit().speedKmh) && std::isfinite(car.cockpit().engineRpm));
}

} // namespace

int main() {
    testMathReverseZAndInverse();
    testCheckedBufferSecurityBounds();
    testSha256AndStartupIntegrityManifest();
    testEcsGenerationSafety();
    testMemoryBudgetAndThermalAdaptiveAtmosphere();
    testSaveSerializationAndTamperDetection();
    testStabilizedCsmCascades();
    testTinyGltfV3StrictAndKtx2AstcValidation();
    testVehiclePacejkaPhysicsAndRainGrip();
    testCrowdTrafficSpatialAiAndRainBehavior();
    testSpatialAudioMixerAndDoppler();
    testRenderGraphDagCycleBarriersAndAliasing();
    testSelfHealingRenderGraphGovernorAndAnomaly();
    testDynamicEntitiesSkinningRigAndMotionVectors();
    testUnifiedAssetManifestGlbAndKtx2FromDisk();
    testCityAndVulkanProbe();
    testPhysicalVkMemoryAliasPlanAndZeroOverlap();
    testRayQuery35mBubbleSelectorAndPreRotation();
    testWorldStreamerFiveDistrictsHlodAndChunkSecurity();
    testMissionDirectorFiveActsVerdictAndSaveV3AntiRollback();
    testGeometryArenaNineSlotsLruAndHlodPacking();
    testPlayAssetDeliveryTextureCompressionPacksFromDisk();
    testGtaoViewNormalInvarianceAndSkyLutUvRoundTrip();
    testReverseZFrustumCullingPreRotationAndArenaIndirectClusters();
    testDynamicUrban32LightStreamerPriorityAndClamping();
    testArenaBlasBudgetPlannerClosestFirstCapAndInvalidation();
    testGlobalCsmOuterDistrictShadowIntegrityAndFull225Km2Traversal();
    testFroxelInverseExponentialSyncAndClosedLoopGpuAutoExposure();
    testEnergyConservingFresnelReflectionsAndQcomTileMemoryHeapProbe();
    testAndroid17SwapchainResizeGuardAndSaveWorldBoundsTamperRejection();
    testZeroReallocationDrsViewportClampingAndParity();
    testDynamicCsmCascadePolicyAndVehiclePedestrianBounds();
    testDirectionalSpotConeHeadlightTaillightAndIsotropicSentinel();
    testAAudioHotPlugRecoveryStateMachineAndRetryCap();
    testFrameSlotIsolationAndDoubleBufferingInvariants();
    testConservativeHiZOcclusionCullingAndFailOpenGuard();
    testCsmCascadeBorderBlendAndContactShadowThermalGate();
    testContextOpticsDofRainLensClampingAndPhasePacking();
    testPhase10TemporalReflectionAccumulationAndVarianceClip();
    testPhase10TemporalFroxelReprojectionAndPreRotation();
    testPhase10StrictKtx2MultiMipAndBoundsSecurity();
    testPhase10DepthOccludedParallaxRainAndHlodAerial();
    testPhase11HierarchicalHiZSsrAndTdrBounds();
    testPhase11InstanceAwareRtReflectionsAndSkyVisGate();
    testPhase11MultiEmitterDopplerAndWetTireAudioDsp();
    testPhase11AAudioExclusiveFallbackPolicy();
    testPhase12DynamicSsrStepBudgetAndTriangularOledDither();
    testPhase12StormLightningAndDelayedThunderAcoustics();
    testPhase12VehicleCollisionFootstepsAndTriangulation();
    testPhase12AudioImpulseBoundarySanitizationAndMix();
    testPhase13UnderpassDryShelterAndLightningIrradianceBounds();
    testPhase13ZeroAllocSpatialGridReactiveBrakingHornAndPedEvasion();
    testPhase13DualToneTrafficHornAudioDspAndSanitization();
    testPhase13SaveSchemaV4Sha256AndColliderSafeVehicleSpawn();
    testPhase14ZeroAllocTop32LightCullerAndBrakeFlare();
    testPhase14VehicleBrakeFlagAndPedestrianPanicDodgeAnimation();
    testPhase15PsoCacheEnvelopeSecurityAndUuidValidation();
    testPhase15TemporalUpscaleResetGuardAndDeviceLostBackoff();
    testPhase15Android17TrimMemoryAndJniInputSanitizer();
    testPhase16GpuBudgetTrackerLifecycleAndRollback();
    testPhase16GeometryArenaAndBlasQuarantineSafety();
    testPhase16GltfStrictFailClosedAndRykcColliderInvariants();
    testPhase17PhysicalAliasPlanOverflowAndLargeAlignment();
    testPhase17TripleBufferWaitFreeConcurrencyAndAudioParams();
    testPhase17RenderTargetsBudgetTrackerSwapchainCycle();
    testPhase18RtScratchAlignmentContractAndBoundedBlasPool();
    testPhase18RenderGraphMultiWriterWarOverflowAndUninitializedRead();
    testPhase18EcsFlatSparseSetDestroyDuringEachAndGenRetirement();
    testPhase18RecoveryLeaseAssetManifestStrictAndVehicleNanFirewall();

    std::printf("[Ryokuen Phase 18 Host ASan/UBSan Gate] Checks Run: %d, Failed: %d\n", gTestsRun, gTestsFailed);
    return (gTestsFailed == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
