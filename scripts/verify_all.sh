#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"

echo "============================================================"
echo " [1/5] Shader Compilation, SPIR-V 1.6 Validation & SHA-256 Gate"
echo "============================================================"
./scripts/compile_and_verify_shaders.sh

echo "============================================================"
echo " [2/5] Host C++20/C11 Build & ASan/UBSan Security/Unit Test Gate"
echo "============================================================"
BUILD_TEST_DIR="${ROOT_DIR}/build/host-tests"
cmake -S "${ROOT_DIR}/tests" -B "${BUILD_TEST_DIR}" -G Ninja \
    -DCMAKE_C_COMPILER=clang \
    -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build "${BUILD_TEST_DIR}"
"${BUILD_TEST_DIR}/test_engine_core"

echo "============================================================"
echo " [3/5] C++ Static Analysis Gate (clang-tidy --warnings-as-errors)"
echo "============================================================"
if command -v clang-tidy >/dev/null 2>&1; then
    clang-tidy -p "${BUILD_TEST_DIR}" \
        app/src/main/cpp/world/city_generator.cpp \
        app/src/main/cpp/world/world_streamer.cpp \
        app/src/main/cpp/world/first_person_controller.cpp \
        app/src/main/cpp/world/vehicle_physics.cpp \
        app/src/main/cpp/world/crowd_traffic_ai.cpp \
        app/src/main/cpp/world/dynamic_entities.cpp \
        app/src/main/cpp/gameplay/mission_director.cpp \
        app/src/main/cpp/graphics/vulkan_probe.cpp \
        app/src/main/cpp/graphics/csm_calculator.cpp \
        app/src/main/cpp/graphics/render_graph.cpp \
        app/src/main/cpp/graphics/scene_lighting_culler.cpp \
        app/src/main/cpp/graphics/vk_memory_pool.cpp \
        app/src/main/cpp/graphics/vk_geometry_arena.cpp \
        app/src/main/cpp/assets/asset_loader.cpp \
        app/src/main/cpp/audio/spatial_audio_engine.cpp \
        --checks='-*,bugprone-*,clang-analyzer-*,security-*,performance-*,-bugprone-easily-swappable-parameters' \
        --warnings-as-errors='*'
else
    echo "WARN: clang-tidy not found, skipping."
fi

# Android 17 Safer Native DCL, APK v3.2 PQC Script & APA Perfetto Config Compliance Check (Q67:A, Q75:A, Q76:A)
if grep -rnE "System\.load\(|DexClassLoader|PathClassLoader|dlopen\(" app/src/main/java app/src/main/cpp; then
    echo "ERROR: Forbidden dynamic code loading call found (violates Android 17 Safer Native DCL policy)!" >&2
    exit 1
fi
bash -n scripts/device_bench_poco_f7.sh
bash -n scripts/sign_apk_v32_pqc.sh
./scripts/sign_apk_v32_pqc.sh --check-env
python3 - "${ROOT_DIR}/scripts/apa_perfetto_poco_f7.pbtxt" <<'PY'
import sys
txt = open(sys.argv[1], "r", encoding="utf-8").read()
required = ["RING_BUFFER", "com.ryokuen.horizon", "android.gpu.memory", "gpu.renderstages", "gpu.counters", "android.surfaceflinger.frametimeline"]
missing = [r for r in required if r not in txt]
if missing:
    sys.exit(f"ERROR: apa_perfetto_poco_f7.pbtxt missing required APA entries: {missing}")
if txt.count("{") != txt.count("}"):
    sys.exit("ERROR: apa_perfetto_poco_f7.pbtxt has unbalanced braces!")
print("[APA Perfetto Gate] scripts/apa_perfetto_poco_f7.pbtxt validated OK.")
PY
echo "[Compliance Gate] Android 17 Safer Native DCL, v3.2 PQC script, APA Perfetto config & device harness OK."

echo "============================================================"
echo " [4/5] Direct Android Debug & Stripped Release APK Gate"
echo "============================================================"
./scripts/build_apk_direct.sh

# Live JVM cryptographic & host-shell self-test: KeystoreSaveVault RGEN lock + AsyncSaveDispatcher + AnomalyProfilerBridge + DesktopGamepadInputMapper (Q110:A, Q115:A, Q118:A-Q121:A)
if command -v java >/dev/null 2>&1; then
    RGEN_TEST_DIR="${ROOT_DIR}/build/direct-apk/rgen-test"
    rm -rf "${RGEN_TEST_DIR}"
    mkdir -p "${RGEN_TEST_DIR}"
    cat > "${RGEN_TEST_DIR}/RgenCodecSelfTest.java" <<'JAVA'
import android.app.ApplicationExitInfo;
import com.ryokuen.horizon.haptics.HapticsRateLimiter;
import com.ryokuen.horizon.input.DesktopGamepadInputMapper;
import com.ryokuen.horizon.security.AsyncSaveDispatcher;
import com.ryokuen.horizon.security.KeystoreSaveVault;
import com.ryokuen.horizon.telemetry.AnomalyProfilerBridge;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.security.GeneralSecurityException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;

public final class RgenCodecSelfTest {
    private static void writeRaw(File f, byte[] data) throws Exception {
        try (FileOutputStream fos = new FileOutputStream(f, false)) {
            fos.write(data);
        }
    }

    public static void main(String[] args) throws Exception {
        KeyGenerator kg = KeyGenerator.getInstance("AES");
        kg.init(256);
        SecretKey key = kg.generateKey();

        // 1. Authenticated RGEN v1 round-trip
        byte[] blob = KeystoreSaveVault.encodeAuthenticatedGenerationBlob("autosave", 42L, key);
        if (blob.length != 44) {
            throw new AssertionError("Expected 44-byte RGEN blob, got " + blob.length);
        }
        long decoded = KeystoreSaveVault.decodeAuthenticatedGenerationBlob("autosave", blob, key);
        if (decoded != 42L) {
            throw new AssertionError("Round-trip mismatch: " + decoded);
        }

        // 2. Single-bit ciphertext tamper must fail closed
        byte[] tampered = blob.clone();
        tampered[25] ^= 0x01;
        try {
            KeystoreSaveVault.decodeAuthenticatedGenerationBlob("autosave", tampered, key);
            throw new AssertionError("Tampered RGEN blob was not rejected!");
        } catch (GeneralSecurityException expected) {
            // Expected fail-closed rejection
        }

        // 3. Cross-slot AAD replay must fail closed
        try {
            KeystoreSaveVault.decodeAuthenticatedGenerationBlob("slot2", blob, key);
            throw new AssertionError("Cross-slot RGEN replay was not rejected!");
        } catch (GeneralSecurityException expected) {
            // Expected fail-closed rejection
        }

        // 4. Legacy 8-byte .gen backward-compatible migration decode
        ByteBuffer legacy = ByteBuffer.allocate(8);
        legacy.putLong(19L);
        long legacyDecoded = KeystoreSaveVault.decodeAuthenticatedGenerationBlob("autosave", legacy.array(), key);
        if (legacyDecoded != 19L) {
            throw new AssertionError("Legacy 8-byte .gen decode mismatch: " + legacyDecoded);
        }

        // 5. Truncated / malformed length must fail closed
        try {
            KeystoreSaveVault.decodeAuthenticatedGenerationBlob("autosave", new byte[16], key);
            throw new AssertionError("Malformed length .gen was not rejected!");
        } catch (GeneralSecurityException expected) {
            // Expected fail-closed rejection
        }

        // 6. Phase 13 (Q115:A) Monotonic RGEN v1 upgrade lock & legacy 8-byte downgrade rejection on filesystem
        File tempDir = Files.createTempDirectory("ryokuen_rgen_lock_").toFile();
        File genFile = new File(tempDir, "autosave.gen");
        File genBakFile = new File(tempDir, "autosave.gen.bak");

        writeRaw(genFile, legacy.array());
        KeystoreSaveVault.GenerationReadResult mig = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (mig.tampered || !mig.migratedLegacy || mig.generation != 19L) {
            throw new AssertionError("Legacy migration failed: gen=" + mig.generation + " tampered=" + mig.tampered);
        }
        if (genFile.length() != 44L || !genBakFile.exists() || genBakFile.length() != 44L) {
            throw new AssertionError("Expected 44B .gen & .gen.bak after migration");
        }
        KeystoreSaveVault.GenerationReadResult postMig = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (postMig.tampered || postMig.migratedLegacy || postMig.generation != 19L) {
            throw new AssertionError("Post-migration read mismatch");
        }
        byte[] savedPrimary44 = Files.readAllBytes(genFile.toPath());
        writeRaw(genFile, legacy.array());
        if (!KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key).tampered) {
            throw new AssertionError("Post-upgrade legacy 8B downgrade was NOT rejected fail-closed!");
        }
        if (!genFile.delete()) {
            throw new AssertionError("Failed to delete test .gen");
        }
        if (!KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key).tampered) {
            throw new AssertionError("Primary .gen deletion was NOT rejected fail-closed!");
        }
        writeRaw(genFile, savedPrimary44);
        writeRaw(genBakFile, savedPrimary44);
        if (!KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key).tampered) {
            throw new AssertionError("Primary->Backup AAD domain replay was NOT rejected fail-closed!");
        }
        if (!KeystoreSaveVault.writeAuthenticatedGenerationFloor(tempDir, "autosave", 25L, key)) {
            throw new AssertionError("writeAuthenticatedGenerationFloor(25) failed");
        }
        writeRaw(genFile, KeystoreSaveVault.encodeAuthenticatedGenerationBlob("autosave", 26L, key));
        KeystoreSaveVault.GenerationReadResult healed = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (healed.tampered || healed.generation != 26L) {
            throw new AssertionError("Split-write heal failed: gen=" + healed.generation + " tampered=" + healed.tampered);
        }
        writeRaw(genFile, KeystoreSaveVault.encodeAuthenticatedGenerationBlob("autosave", 24L, key));
        if (!KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key).tampered) {
            throw new AssertionError("Primary rollback (24 < bak 26) was NOT rejected fail-closed!");
        }

        // 7. Phase 14+17 (Q118:A, Q120:A, Q133:A) AsyncSaveDispatcher distinct-slot FIFO, defensive clone,
        //    same-slot coalescing (latest snapshot always wins), MAX_PENDING_SLOTS=16 fail-closed cap & post-shutdown rejection
        AsyncSaveDispatcher fifoDisp = new AsyncSaveDispatcher();
        List<Integer> observedOrder = Collections.synchronizedList(new ArrayList<>());
        byte[] mutableBuf = new byte[] { 1 };
        for (int i = 1; i <= 5; i++) {
            mutableBuf[0] = (byte) i;
            final int expectedSeq = i;
            boolean enqueued = fifoDisp.enqueueSave("slot_" + i, mutableBuf, (slot, data) -> {
                if (expectedSeq == 1) {
                    try { Thread.sleep(8L); } catch (InterruptedException ignored) {}
                }
                observedOrder.add((int) data[0]);
                return expectedSeq != 3; // Inject single failure on save #3
            });
            if (!enqueued) {
                throw new AssertionError("enqueueSave failed for distinct slot_" + i);
            }
            mutableBuf[0] = (byte) 99; // Mutate caller buffer immediately to prove defensive clone
        }
        if (!fifoDisp.flushAndShutdown(1500L)) {
            throw new AssertionError("AsyncSaveDispatcher failed to flush distinct slots within 1500ms");
        }
        if (observedOrder.size() != 5 || observedOrder.get(0) != 1 || observedOrder.get(4) != 5) {
            throw new AssertionError("Distinct-slot FIFO save order violated: " + observedOrder);
        }
        if (fifoDisp.getCompletedSaveCount() != 4L || fifoDisp.getFailedSaveCount() != 1L || fifoDisp.hasLastSaveFailed()) {
            throw new AssertionError("Unexpected save counters: ok=" + fifoDisp.getCompletedSaveCount()
                    + " fail=" + fifoDisp.getFailedSaveCount() + " lastFail=" + fifoDisp.hasLastSaveFailed());
        }
        if (fifoDisp.enqueueSave("autosave", new byte[] { 7 }, (s, d) -> true)) {
            throw new AssertionError("Post-shutdown enqueueSave must be rejected");
        }

        // 7b. Phase 17 same-slot burst coalescing & MAX_PENDING_SLOTS=16 bounded queue fail-closed cap
        AsyncSaveDispatcher coalDisp = new AsyncSaveDispatcher();
        CountDownLatch workerStarted = new CountDownLatch(1);
        CountDownLatch releaseWorker = new CountDownLatch(1);
        List<Integer> coalObserved = Collections.synchronizedList(new ArrayList<>());
        if (!coalDisp.enqueueSave("blocker", new byte[] { 0 }, (s, d) -> {
            workerStarted.countDown();
            try { releaseWorker.await(1500L, TimeUnit.MILLISECONDS); } catch (InterruptedException ignored) {}
            return true;
        })) {
            throw new AssertionError("Failed to enqueue blocker save");
        }
        if (!workerStarted.await(1500L, TimeUnit.MILLISECONDS)) {
            throw new AssertionError("Save worker did not start within 1500ms");
        }
        // Enqueue 6 rapid updates on the same "autosave" slot while worker is busy -> 5 must coalesce, latest (6) wins!
        for (int v = 1; v <= 6; v++) {
            if (!coalDisp.enqueueSave("autosave", new byte[] { (byte) v }, (s, d) -> {
                coalObserved.add((int) d[0]);
                return true;
            })) {
                throw new AssertionError("Same-slot coalesced enqueue failed at v=" + v);
            }
        }
        // Fill remaining 15 distinct slots (total 16 pending including "autosave")
        for (int sIdx = 1; sIdx < AsyncSaveDispatcher.MAX_PENDING_SLOTS; sIdx++) {
            if (!coalDisp.enqueueSave("cap_slot_" + sIdx, new byte[] { 1 }, (s, d) -> true)) {
                throw new AssertionError("Distinct slot within MAX_PENDING_SLOTS rejected at " + sIdx);
            }
        }
        // 17th distinct queued slot MUST be rejected fail-closed to bound heap usage
        if (coalDisp.enqueueSave("overflow_slot_17", new byte[] { 1 }, (s, d) -> true)) {
            throw new AssertionError("Distinct slot above MAX_PENDING_SLOTS=16 was NOT rejected fail-closed!");
        }
        if (coalDisp.getFailedSaveCount() != 1L || !coalDisp.hasLastSaveFailed()) {
            throw new AssertionError("Queue overflow did not record failure telemetry");
        }
        releaseWorker.countDown();
        if (!coalDisp.flushAndShutdown(1500L)) {
            throw new AssertionError("Coalescing dispatcher failed to flush within 1500ms");
        }
        if (coalDisp.getCoalescedSaveCount() != 5L || coalObserved.size() != 1 || coalObserved.get(0) != 6) {
            throw new AssertionError("Coalescing mismatch: coalesced=" + coalDisp.getCoalescedSaveCount()
                    + " observed=" + coalObserved);
        }

        // 8. Phase 14+18 (Q118:A, Q137:A) Android 17 QPR2 ApplicationExitInfo classifier + 24h recency + SIGKILL fallback + unregister
        if (AnomalyProfilerBridge.classifyExitReason(17, "cgroup limit", 17) != AnomalyProfilerBridge.ExitDiagnosis.MEMORY_LIMITER) {
            throw new AssertionError("Explicit REASON_MEMORY_LIMITER not classified");
        }
        if (AnomalyProfilerBridge.classifyExitReason(ApplicationExitInfo.REASON_OTHER, "MemoryLimiter:AnonSwap", -1)
                != AnomalyProfilerBridge.ExitDiagnosis.MEMORY_LIMITER) {
            throw new AssertionError("MemoryLimiter:AnonSwap description not classified");
        }
        if (AnomalyProfilerBridge.classifyExitReason(ApplicationExitInfo.REASON_LOW_MEMORY, "lmk", -1)
                != AnomalyProfilerBridge.ExitDiagnosis.LOW_MEMORY) {
            throw new AssertionError("REASON_LOW_MEMORY not classified");
        }
        if (AnomalyProfilerBridge.classifyExitReason(ApplicationExitInfo.REASON_EXIT_SELF, "clean exit", -1)
                != AnomalyProfilerBridge.ExitDiagnosis.NORMAL) {
            throw new AssertionError("Normal exit misclassified");
        }
        long nowMs = 1_800_000_000_000L;
        long stale25hMs = nowMs - (25L * 60L * 60L * 1000L);
        long fresh1hMs = nowMs - (1L * 60L * 60L * 1000L);
        if (AnomalyProfilerBridge.classifyExitReason(
                ApplicationExitInfo.REASON_LOW_MEMORY, "stale lmk", -1, 0, true,
                stale25hMs, nowMs, AnomalyProfilerBridge.DEFAULT_MAX_EXIT_AGE_MS) != AnomalyProfilerBridge.ExitDiagnosis.NORMAL) {
            throw new AssertionError("Stale 25h REASON_LOW_MEMORY was NOT filtered out by 24h recency cutoff!");
        }
        if (AnomalyProfilerBridge.classifyExitReason(
                ApplicationExitInfo.REASON_LOW_MEMORY, "fresh lmk", -1, 0, true,
                fresh1hMs, nowMs, AnomalyProfilerBridge.DEFAULT_MAX_EXIT_AGE_MS) != AnomalyProfilerBridge.ExitDiagnosis.LOW_MEMORY) {
            throw new AssertionError("Fresh 1h REASON_LOW_MEMORY was wrongly filtered out!");
        }
        if (AnomalyProfilerBridge.classifyExitReason(
                ApplicationExitInfo.REASON_SIGNALED, "killed", -1, AnomalyProfilerBridge.SIGKILL_STATUS, false,
                fresh1hMs, nowMs, AnomalyProfilerBridge.DEFAULT_MAX_EXIT_AGE_MS) != AnomalyProfilerBridge.ExitDiagnosis.LOW_MEMORY) {
            throw new AssertionError("SIGKILL on !isLowMemoryKillReportSupported() device was NOT classified as LOW_MEMORY!");
        }
        if (AnomalyProfilerBridge.classifyExitReason(
                ApplicationExitInfo.REASON_SIGNALED, "killed", -1, AnomalyProfilerBridge.SIGKILL_STATUS, true,
                fresh1hMs, nowMs, AnomalyProfilerBridge.DEFAULT_MAX_EXIT_AGE_MS) != AnomalyProfilerBridge.ExitDiagnosis.NORMAL) {
            throw new AssertionError("SIGKILL on LMK-reporting device was wrongly classified as LOW_MEMORY!");
        }
        AnomalyProfilerBridge bridge = new AnomalyProfilerBridge();
        bridge.unregister(null);
        if (bridge.isRegistered()) {
            throw new AssertionError("AnomalyProfilerBridge.unregister(null) must leave bridge unregistered");
        }

        // 9. Phase 14 (Q119:A) DesktopGamepadInputMapper triggers, keyboard WASD cancellation, NaN clamp & focus-loss reset
        DesktopGamepadInputMapper mapper = new DesktopGamepadInputMapper();
        mapper.updateGamepadMotion(0.05f, -0.05f, 0f, 0f, 0f, 0f, 0.80f, 0f, 0f, 0f);
        if (Math.abs(mapper.getEffectiveMoveForward() - 0.80f) > 1e-4f || Math.abs(mapper.getEffectiveMoveRight()) > 1e-4f) {
            throw new AssertionError("Analog RTRIGGER throttle or stick deadzone failed");
        }
        mapper.updateGamepadMotion(0f, 0f, 0f, 0f, 0f, 0f, 0f, 0f, 0f, 0.65f);
        if (Math.abs(mapper.getEffectiveMoveForward() - (-0.65f)) > 1e-4f) {
            throw new AssertionError("AXIS_BRAKE reverse/brake mapping failed");
        }
        mapper.updateGamepadMotion(Float.NaN, Float.POSITIVE_INFINITY, Float.NaN, Float.NEGATIVE_INFINITY,
                0f, 0f, Float.NaN, 0f, 0f, 0f);
        if (!Float.isFinite(mapper.getEffectiveMoveForward()) || !Float.isFinite(mapper.getEffectiveMoveRight())) {
            throw new AssertionError("NaN/Inf gamepad axis was not sanitized");
        }
        mapper.setKeyForward(true);
        mapper.setKeyBackward(true);
        mapper.setKeySprint(true);
        mapper.setKeyHandbrake(true);
        if (Math.abs(mapper.getEffectiveMoveForward()) > 1e-4f || !mapper.isSprintActive() || !mapper.isCrouchOrHandbrakeActive()) {
            throw new AssertionError("Opposite keyboard key cancellation or modifier state failed");
        }
        mapper.setKeyBackward(false);
        mapper.setGamepadR2(true);
        mapper.triggerVehicleToggle();
        mapper.resetAllOnFocusLoss();
        if (mapper.getEffectiveMoveForward() != 0f || mapper.getEffectiveMoveRight() != 0f ||
                mapper.isSprintActive() || mapper.isCrouchOrHandbrakeActive() || mapper.consumeVehicleTogglePulse()) {
            throw new AssertionError("Focus-loss failsafe reset leaked active input state");
        }

        // 10. Phase 16 (Q131:A) HapticsRateLimiter per-channel cooldown, clock-regression safety & NaN sanitization
        HapticsRateLimiter limiter = new HapticsRateLimiter();
        if (!limiter.allowTrigger(HapticsRateLimiter.Channel.GEAR_SHIFT, 1000L)) {
            throw new AssertionError("First GEAR_SHIFT trigger must be allowed");
        }
        if (limiter.allowTrigger(HapticsRateLimiter.Channel.GEAR_SHIFT, 1050L)) {
            throw new AssertionError("GEAR_SHIFT inside 75ms cooldown must be suppressed");
        }
        // Cross-channel independence: IMPACT must not be blocked by GEAR_SHIFT cooldown
        if (!limiter.allowTrigger(HapticsRateLimiter.Channel.IMPACT, 1050L)) {
            throw new AssertionError("Independent IMPACT channel was wrongly blocked");
        }
        if (limiter.allowTrigger(HapticsRateLimiter.Channel.IMPACT, 1099L)) {
            throw new AssertionError("IMPACT inside 50ms cooldown must be suppressed");
        }
        if (!limiter.allowTrigger(HapticsRateLimiter.Channel.IMPACT, 1100L)) {
            throw new AssertionError("IMPACT at exact 50ms cooldown boundary must be allowed");
        }
        if (!limiter.allowTrigger(HapticsRateLimiter.Channel.GEAR_SHIFT, 1075L)) {
            throw new AssertionError("GEAR_SHIFT at exact 75ms cooldown boundary must be allowed");
        }
        // Monotonic clock regression must never permanently lock out haptics
        if (!limiter.allowTrigger(HapticsRateLimiter.Channel.UI_CLICK, 5000L) ||
                !limiter.allowTrigger(HapticsRateLimiter.Channel.UI_CLICK, 4000L)) {
            throw new AssertionError("Clock regression recovery failed for UI_CLICK");
        }
        if (limiter.allowTrigger(null, 6000L)) {
            throw new AssertionError("Null haptics channel must be rejected");
        }
        if (Math.abs(HapticsRateLimiter.sanitizeIntensity01(Float.NaN, 0.15f) - 0.15f) > 1e-6f ||
                Math.abs(HapticsRateLimiter.sanitizeIntensity01(Float.POSITIVE_INFINITY, 0.15f) - 0.15f) > 1e-6f ||
                Math.abs(HapticsRateLimiter.sanitizeIntensity01(Float.NEGATIVE_INFINITY, 0.15f) - 0.15f) > 1e-6f ||
                Math.abs(HapticsRateLimiter.sanitizeIntensity01(-2.0f, 0.15f) - 0.15f) > 1e-6f ||
                Math.abs(HapticsRateLimiter.sanitizeIntensity01(3.5f, 0.15f) - 1.0f) > 1e-6f ||
                Math.abs(HapticsRateLimiter.sanitizeIntensity01(0.62f, 0.15f) - 0.62f) > 1e-6f) {
            throw new AssertionError("HapticsRateLimiter.sanitizeIntensity01 failed boundary/NaN checks");
        }

        // 11. Phase 17 (Q132:A) Crash-consistent POSIX ATOMIC_MOVE + parent dir fsync repeated overwrites (zero .tmp residue)
        File atomicDir = Files.createTempDirectory("ryokuen_atomic_sync_").toFile();
        File atomicTarget = new File(atomicDir, "slot_atomic.ryks");
        for (int gen = 1; gen <= 12; gen++) {
            byte[] payload = new byte[] { (byte) gen, (byte) (gen * 7), 0x5A, (byte) 0xA5 };
            if (!KeystoreSaveVault.atomicWriteWithDirectorySync(atomicDir, atomicTarget, payload)) {
                throw new AssertionError("atomicWriteWithDirectorySync failed at gen=" + gen);
            }
            byte[] readBack = Files.readAllBytes(atomicTarget.toPath());
            if (!Arrays.equals(payload, readBack)) {
                throw new AssertionError("Atomic overwrite payload mismatch at gen=" + gen);
            }
            if (!KeystoreSaveVault.writeAuthenticatedGenerationFloor(atomicDir, "slot_atomic", gen, key)) {
                throw new AssertionError("RGEN atomic commit with dir sync failed at gen=" + gen);
            }
            File[] leftovers = atomicDir.listFiles((d, name) -> name.endsWith(".tmp"));
            if (leftovers != null && leftovers.length > 0) {
                throw new AssertionError("Stale .tmp residue left after atomic commit at gen=" + gen);
            }
        }
        KeystoreSaveVault.GenerationReadResult finalFloor =
                KeystoreSaveVault.readAndEnforceGenerationFloor(atomicDir, "slot_atomic", key);
        if (finalFloor.tampered || finalFloor.generation != 12L) {
            throw new AssertionError("Final atomic RGEN floor mismatch: gen=" + finalFloor.generation);
        }

        System.out.println("[Phase 18 Host JVM Gate] Crash-safe RGEN/AtomicSync + Bounded Coalescing AsyncSaveDispatcher + 24h-Recency/SIGKILL ExitInfo + Gamepad/Desktop + HapticsRateLimiter PASSED.");
    }
}
JAVA
    PLATFORM_JAR="${ANDROID_HOME:-/opt/android-sdk}/platforms/android-36/android.jar"
    javac --release 17 -cp "${ROOT_DIR}/build/direct-apk/classes:${PLATFORM_JAR}" -d "${RGEN_TEST_DIR}" "${RGEN_TEST_DIR}/RgenCodecSelfTest.java"
    java -cp "${RGEN_TEST_DIR}:${ROOT_DIR}/build/direct-apk/classes:${PLATFORM_JAR}" RgenCodecSelfTest
fi

echo "============================================================"
echo " [5/5] 16 KB ELF Page-Size & GNU_RELRO Verification Gate"
echo "============================================================"
READELF_BIN="${ANDROID_HOME:-/opt/android-sdk}/ndk/30.0.16248370/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
if [ ! -x "${READELF_BIN}" ]; then
    READELF_BIN="readelf"
fi

for SO_PATH in "${ROOT_DIR}/build/direct-apk/cmake-arm64/libryokuen_engine.so" \
               "${ROOT_DIR}/build/direct-apk/libryokuen_engine.stripped.so"; do
    echo "Inspecting: ${SO_PATH}"
    "${READELF_BIN}" -lW "${SO_PATH}" | grep -E "LOAD|GNU_RELRO|GNU_STACK"

    BAD_LOADS="$("${READELF_BIN}" -lW "${SO_PATH}" | awk '/LOAD/ { align=$NF; if (align != "0x4000" && align != "0x10000") print $0 }')"
    if [ -n "${BAD_LOADS}" ]; then
        echo "ERROR: Found PT_LOAD segment not aligned to 16 KB (0x4000):" >&2
        echo "${BAD_LOADS}" >&2
        exit 1
    fi

    python3 - "${READELF_BIN}" "${SO_PATH}" <<'PY'
import re, subprocess, sys
out = subprocess.check_output([sys.argv[1], "-lW", sys.argv[2]], text=True)
loads = []
for m in re.finditer(r"LOAD\s+0x[0-9a-f]+\s+(0x[0-9a-f]+)\s+0x[0-9a-f]+\s+0x[0-9a-f]+\s+(0x[0-9a-f]+)\s+([RWE ]+?)\s+(0x[0-9a-f]+)", out):
    v, ms, flg, align = int(m.group(1), 16), int(m.group(2), 16), m.group(3).strip(), int(m.group(4), 16)
    loads.append((v, v + ms, flg, align))
m = re.search(r"GNU_RELRO\s+0x[0-9a-f]+\s+(0x[0-9a-f]+)\s+0x[0-9a-f]+\s+0x[0-9a-f]+\s+(0x[0-9a-f]+)", out)
if not m:
    sys.exit("ERROR: Missing GNU_RELRO segment!")
rv = int(m.group(1), 16)
rms = int(m.group(2), 16)
rend = rv + rms
containing = [ld for ld in loads if ld[0] <= rv and rend <= ld[1]]
dedicated_load = any(ld[0] == rv and ld[1] == rend for ld in containing)
next_rw_disjoint = all(
    (ld[0] // 0x4000) > ((rend - 1) // 0x4000)
    for ld in loads if ld[0] >= rend and "W" in ld[2]
)
aligned_16k = (rend % 0x4000 == 0)
print(f"GNU_RELRO end: {hex(rend)} (mod 0x4000 = {hex(rend % 0x4000)}, dedicated_LOAD={dedicated_load}, next_RW_page_disjoint={next_rw_disjoint})")
if not (aligned_16k or (dedicated_load and next_rw_disjoint)):
    sys.exit(f"ERROR: GNU_RELRO {hex(rv)}..{hex(rend)} violates 16 KB page-size RELRO rules!")
PY
done

echo "============================================================"
echo " ALL 5 PHASE 18 QUALITY GATES PASSED"
echo "============================================================"
