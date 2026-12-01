#include "core/checked_reader.hpp"
#include "core/ecs.hpp"
#include "core/math.hpp"
#include "core/memory_budget.hpp"
#include "core/save_format.hpp"
#include "core/telemetry.hpp"
#include "core/thermal_governor.hpp"
#include "graphics/vulkan_probe.hpp"
#include "world/city_generator.hpp"
#include "world/first_person_controller.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

    // Near plane point (z = 10 - 0.1 = 9.9) must map to Reverse-Z ~= 1.0
    const Vec4 nearClip = multiply(vp, Vec4{0.0f, 2.0f, 9.9f, 1.0f});
    const float nearNdcZ = nearClip.z / nearClip.w;
    RYK_CHECK(std::fabs(nearNdcZ - 1.0f) < 1e-3f);

    // Far plane point (z = 10 - 1000 = -990) must map to Reverse-Z ~= 0.0
    const Vec4 farClip = multiply(vp, Vec4{0.0f, 2.0f, -990.0f, 1.0f});
    const float farNdcZ = farClip.z / farClip.w;
    RYK_CHECK(std::fabs(farNdcZ - 0.0f) < 1e-3f);

    // Matrix inversion round-trip
    Mat4 invVp{};
    RYK_CHECK(invert(vp, invVp));
    const Vec4 worldTest{12.5f, 4.25f, -38.0f, 1.0f};
    const Vec4 clipTest = multiply(vp, worldTest);
    const Vec4 back = multiply(invVp, clipTest);
    RYK_CHECK(std::fabs(back.x / back.w - worldTest.x) < 1e-3f);
    RYK_CHECK(std::fabs(back.y / back.w - worldTest.y) < 1e-3f);
    RYK_CHECK(std::fabs(back.z / back.w - worldTest.z) < 1e-3f);

    // Singular matrix must fail cleanly without NaN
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

    // Must fail-closed on OOB read without advancing cursor
    uint32_t oob32 = 0U;
    RYK_CHECK(!reader.readPod(oob32));
    RYK_CHECK(reader.remaining() == 2U);

    // Overflow multiplication attack must fail-closed
    size_t outBytes = 0U;
    RYK_CHECK(!CheckedBufferReader::checkedArrayBytes(
        std::numeric_limits<size_t>::max() / 2U + 10U, 8U, 64U * 1024U * 1024U, outBytes));
    RYK_CHECK(!CheckedBufferReader::checkedArrayBytes(1000000U, 1024U, 1024U * 1024U, outBytes));
    RYK_CHECK(CheckedBufferReader::checkedArrayBytes(256U, 64U, 1024U * 1024U, outBytes));
    RYK_CHECK(outBytes == 16384U);

    // Path traversal rejection
    RYK_CHECK(CheckedBufferReader::isSafeRelativeAssetPath("shaders/gbuffer_city.frag.spv"));
    RYK_CHECK(!CheckedBufferReader::isSafeRelativeAssetPath("../etc/passwd"));
    RYK_CHECK(!CheckedBufferReader::isSafeRelativeAssetPath("/absolute/path.spv"));
    RYK_CHECK(!CheckedBufferReader::isSafeRelativeAssetPath("shaders/..\\evil.spv"));
    RYK_CHECK(!CheckedBufferReader::isSafeRelativeAssetPath(""));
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

    // Recycled slot must receive incremented generation, invalidating stale handle e1
    const Entity e2 = reg.create();
    RYK_CHECK(e2.index == e1.index);
    RYK_CHECK(e2.generation > e1.generation);
    RYK_CHECK(!reg.isAlive(e1));
    RYK_CHECK(reg.isAlive(e2));
    RYK_CHECK(reg.aliveCount() == 1U);
}

void testMemoryBudgetAndTrim() {
    using namespace ryokuen::core;
    // POCO F7 12 GiB baseline, Phase 1 hard cap 768 MiB
    MemoryBudgetManager mgr(12ULL * 1024ULL * 1024ULL * 1024ULL, 768ULL * 1024ULL * 1024ULL);
    RYK_CHECK(mgr.hardCapBytes() == 768ULL * 1024ULL * 1024ULL);

    RYK_CHECK(mgr.tryAllocate(MemoryCategory::Geometry, 200ULL * 1024ULL * 1024ULL));
    RYK_CHECK(mgr.tryAllocate(MemoryCategory::Textures, 450ULL * 1024ULL * 1024ULL));
    // Exceeding hard cap must be rejected
    RYK_CHECK(!mgr.tryAllocate(MemoryCategory::StreamingCache, 200ULL * 1024ULL * 1024ULL));

    const TrimAction act = mgr.evaluateTrim(TrimLevel::Critical);
    RYK_CHECK(act.evictStreamingCache);
    RYK_CHECK(act.dropNonVisibleCells);
    RYK_CHECK(act.textureMipBiasDelta == 2);
    RYK_CHECK(act.renderScaleCap <= 0.75f);

    mgr.release(MemoryCategory::Textures, 450ULL * 1024ULL * 1024ULL);
    RYK_CHECK(mgr.categoryBytes(MemoryCategory::Textures) == 0ULL);
}

void testThermalGovernorRateLimitAndHysteresis() {
    using namespace ryokuen::core;
    ThermalGovernor gov(60U);

    RYK_CHECK(gov.shouldPoll(0.0));
    gov.ingestSample(0.0, 0.55f, 0);
    RYK_CHECK(gov.state().tier == ThermalTier::Nominal);
    RYK_CHECK(gov.state().targetFps == 60U);

    // Must obey >= 10s ADPF Thermal API polling limit
    RYK_CHECK(!gov.shouldPoll(5.0));
    RYK_CHECK(gov.shouldPoll(11.0));

    // Escalate on severe thermal headroom even if platformStatus stays NONE (per Android ADPF docs)
    gov.ingestSample(11.0, 1.02f, 0);
    RYK_CHECK(gov.state().tier == ThermalTier::Severe);
    RYK_CHECK(gov.state().targetFps == 30U);
    RYK_CHECK(gov.state().drsScale <= 0.65f);
    RYK_CHECK(!gov.state().allowOptionalRayQuery);

    // Slight cool down to 0.94 stays Severe due to hysteresis
    gov.ingestSample(22.0, 0.94f, 0);
    RYK_CHECK(gov.state().tier == ThermalTier::Severe);

    // Substantial cool down steps back down gracefully
    gov.ingestSample(33.0, 0.80f, 0);
    RYK_CHECK(gov.state().tier == ThermalTier::Moderate);

    // Unsupported initial NaN disables polling cleanly
    ThermalGovernor unsupportedGov(30U);
    unsupportedGov.ingestSample(0.0, std::numeric_limits<float>::quiet_NaN(), 0);
    RYK_CHECK(!unsupportedGov.state().thermalApiSupported);
    RYK_CHECK(!unsupportedGov.shouldPoll(100.0));
}

void testSaveSerializationAndTamperDetection() {
    using namespace ryokuen::core;
    SaveStatePayload orig{};
    orig.activeChapter = 3U;
    orig.playerX = -18.5f;
    orig.playerY = 0.0f;
    orig.playerZ = 14.25f;
    orig.playerYaw = 1.2f;
    orig.playerPitch = -0.15f;
    orig.timeOfDayHours = 21.5f;
    orig.rainWetness = 0.90f;
    orig.preferredFps = 30U;
    orig.missionFlags = 0x1FU;

    auto bytes = SaveSerializer::serialize(orig);
    RYK_CHECK(bytes.size() == SaveSerializer::kSerializedSize);

    SaveStatePayload restored{};
    RYK_CHECK(SaveSerializer::deserialize(bytes, restored));
    RYK_CHECK(restored.activeChapter == 3U);
    RYK_CHECK(std::fabs(restored.playerX - orig.playerX) < 1e-5f);
    RYK_CHECK(restored.missionFlags == 0x1FU);

    // Flip 1 bit -> integrity checksum must fail-closed
    bytes[20] ^= std::byte{0x01};
    SaveStatePayload tampered{};
    RYK_CHECK(!SaveSerializer::deserialize(bytes, tampered));

    // Truncated buffer must fail-closed
    RYK_CHECK(!SaveSerializer::deserialize(std::span<const std::byte>(bytes).first(12U), tampered));
}

void testCityGeneratorAndFirstPersonCollision() {
    using namespace ryokuen::world;
    const CityMeshData city = generateRyokuenVerticalSlice(20290417U);
    RYK_CHECK(city.vertices.size() > 2000U);
    RYK_CHECK(city.indices.size() > 3000U);
    RYK_CHECK(!city.lights.empty() && city.lights.size() <= 32U);
    RYK_CHECK(!city.clusters.empty());
    RYK_CHECK(!city.colliders.empty());

    // Verify all index references are within vertex buffer bounds (zero OOB GPU draw risk)
    for (uint32_t idx : city.indices) {
        RYK_CHECK(idx < city.vertices.size());
    }

    FirstPersonController player;
    const auto startPos = player.footPosition();
    PlayerInputState in{};
    in.moveForward = 1.0f;
    in.sprint = true;
    for (int step = 0; step < 30; ++step) {
        player.update(1.0f / 30.0f, in, city.colliders);
    }
    // Player moved North (-Z) along main avenue
    RYK_CHECK(player.footPosition().z < startPos.z - 5.0f);

    // Toggle weather preset
    in.cycleWeather = true;
    player.update(1.0f / 30.0f, in, city.colliders);
    RYK_CHECK(player.weather().presetIndex == 1U);
}

void testVulkanCapabilityProbeAndTelemetry() {
    using namespace ryokuen::graphics;
    VulkanProbeInput flagship{};
    flagship.apiVersion = (1U << 22U) | (3U << 12U); // Vulkan 1.3
    flagship.deviceName = "Adreno (TM) 825";
    flagship.hasLazilyAllocatedMemory = true;
    flagship.hasDynamicRenderingLocalRead = true;
    flagship.hasDrawIndirectCount = true;
    flagship.hasRayQuery = true;
    flagship.hasHdr10PqSurface = true;
    flagship.hasAstcLdr = true;
    flagship.hasTimestampQueries = true;

    const auto decFlagship = evaluateVulkanCapabilities(flagship);
    RYK_CHECK(decFlagship.meetsMinimumBaseline);
    RYK_CHECK(decFlagship.useTransientLazilyAllocatedGBuffer);
    RYK_CHECK(decFlagship.enableHdr10PqOutput);
    RYK_CHECK(decFlagship.enableOptionalRayQueryReflections);
    RYK_CHECK(decFlagship.deferredPath == DeferredPathMode::DynamicRenderingLocalRead);

    VulkanProbeInput fallback{};
    fallback.apiVersion = (1U << 22U) | (1U << 12U); // Vulkan 1.1
    fallback.deviceName = "Generic Fallback GPU";
    const auto decFallback = evaluateVulkanCapabilities(fallback);
    RYK_CHECK(decFallback.meetsMinimumBaseline);
    RYK_CHECK(!decFallback.enableHdr10PqOutput);
    RYK_CHECK(!decFallback.enableOptionalRayQueryReflections);
    RYK_CHECK(decFallback.deferredPath == DeferredPathMode::TileSubpassFallback);

    ryokuen::core::FrameTelemetry tel;
    for (int i = 1; i <= 100; ++i) {
        tel.recordFrame(static_cast<float>(i) * 0.5f, 8.2f, 2U, 128ULL * 1024ULL * 1024ULL, 0.42f, 1.0f);
    }
    const auto summary = tel.summarize();
    RYK_CHECK(summary.p50FrameMs >= 24.0f && summary.p50FrameMs <= 26.0f);
    RYK_CHECK(summary.p99FrameMs >= 49.0f);
    RYK_CHECK(tel.toJson().find("\"p99_ms\"") != std::string::npos);
}

} // namespace

int main() {
    testMathReverseZAndInverse();
    testCheckedBufferSecurityBounds();
    testEcsGenerationSafety();
    testMemoryBudgetAndTrim();
    testThermalGovernorRateLimitAndHysteresis();
    testSaveSerializationAndTamperDetection();
    testCityGeneratorAndFirstPersonCollision();
    testVulkanCapabilityProbeAndTelemetry();

    std::printf("[Ryokuen Host ASan/UBSan Gate] Checks Run: %d, Failed: %d\n", gTestsRun, gTestsFailed);
    return (gTestsFailed == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
