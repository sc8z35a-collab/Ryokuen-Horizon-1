#include "assets/asset_loader.hpp"
#include "audio/spatial_audio_engine.hpp"
#include "core/asset_integrity.hpp"
#include "core/checked_reader.hpp"
#include "core/ecs.hpp"
#include "core/math.hpp"
#include "core/memory_budget.hpp"
#include "core/save_format.hpp"
#include "core/telemetry.hpp"
#include "core/thermal_governor.hpp"
#include "graphics/csm_calculator.hpp"
#include "graphics/vulkan_probe.hpp"
#include "world/city_generator.hpp"
#include "world/crowd_traffic_ai.hpp"
#include "world/first_person_controller.hpp"
#include "world/vehicle_physics.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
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
    p.hasDynamicRenderingLocalRead = true;
    p.hasRayQuery = true;
    p.hasHdr10PqSurface = true;
    const auto d = evaluateVulkanCapabilities(p);
    RYK_CHECK(d.meetsMinimumBaseline && d.enableHdr10PqOutput && d.enableOptionalRayQueryReflections);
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
    testCityAndVulkanProbe();

    std::printf("[Ryokuen Phase 2 Host ASan/UBSan Gate] Checks Run: %d, Failed: %d\n", gTestsRun, gTestsFailed);
    return (gTestsFailed == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
