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

# Live JVM AES-256-GCM cryptographic self-test of KeystoreSaveVault RGEN v1 .gen counter & monotonic upgrade lock (Q110:A, Q115:A)
if command -v java >/dev/null 2>&1; then
    RGEN_TEST_DIR="${ROOT_DIR}/build/direct-apk/rgen-test"
    rm -rf "${RGEN_TEST_DIR}"
    mkdir -p "${RGEN_TEST_DIR}"
    cat > "${RGEN_TEST_DIR}/RgenCodecSelfTest.java" <<'JAVA'
import com.ryokuen.horizon.security.KeystoreSaveVault;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.security.GeneralSecurityException;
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

        // 6a. First read of legacy 8B .gen succeeds AND immediately upgrades both .gen and .gen.bak to 44B RGEN v1
        writeRaw(genFile, legacy.array());
        KeystoreSaveVault.GenerationReadResult mig = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (mig.tampered || !mig.migratedLegacy || mig.generation != 19L) {
            throw new AssertionError("Legacy migration failed: gen=" + mig.generation + " tampered=" + mig.tampered);
        }
        if (genFile.length() != 44L || !genBakFile.exists() || genBakFile.length() != 44L) {
            throw new AssertionError("Expected 44B .gen & .gen.bak after migration");
        }

        // 6b. Second read returns upgraded generation without re-migrating
        KeystoreSaveVault.GenerationReadResult postMig = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (postMig.tampered || postMig.migratedLegacy || postMig.generation != 19L) {
            throw new AssertionError("Post-migration read mismatch");
        }

        // 6c. Plaintext downgrade attack (overwriting .gen back to legacy 8B after upgrade) MUST fail closed
        byte[] savedPrimary44 = Files.readAllBytes(genFile.toPath());
        writeRaw(genFile, legacy.array());
        KeystoreSaveVault.GenerationReadResult downgradeRes = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (!downgradeRes.tampered) {
            throw new AssertionError("Post-upgrade legacy 8B downgrade was NOT rejected fail-closed!");
        }

        // 6d. Single-file primary .gen deletion while .gen.bak survives MUST fail closed
        if (!genFile.delete()) {
            throw new AssertionError("Failed to delete test .gen");
        }
        KeystoreSaveVault.GenerationReadResult deletedRes = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (!deletedRes.tampered) {
            throw new AssertionError("Primary .gen deletion was NOT rejected fail-closed!");
        }

        // 6e. Domain-separated AAD replay (copying primary .gen over .gen.bak) MUST fail closed
        writeRaw(genFile, savedPrimary44);
        writeRaw(genBakFile, savedPrimary44);
        KeystoreSaveVault.GenerationReadResult domainReplayRes = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (!domainReplayRes.tampered) {
            throw new AssertionError("Primary->Backup AAD domain replay was NOT rejected fail-closed!");
        }

        // 6f. Monotonic write + crash split heal (primary=26, bak=25 -> heals to 26) + rollback rejection (primary=24 < bak=26)
        if (!KeystoreSaveVault.writeAuthenticatedGenerationFloor(tempDir, "autosave", 25L, key)) {
            throw new AssertionError("writeAuthenticatedGenerationFloor(25) failed");
        }
        byte[] primary26 = KeystoreSaveVault.encodeAuthenticatedGenerationBlob("autosave", 26L, key);
        writeRaw(genFile, primary26);
        KeystoreSaveVault.GenerationReadResult healed = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (healed.tampered || healed.generation != 26L) {
            throw new AssertionError("Split-write heal failed: gen=" + healed.generation + " tampered=" + healed.tampered);
        }
        byte[] primary24 = KeystoreSaveVault.encodeAuthenticatedGenerationBlob("autosave", 24L, key);
        writeRaw(genFile, primary24);
        KeystoreSaveVault.GenerationReadResult rolledBack = KeystoreSaveVault.readAndEnforceGenerationFloor(tempDir, "autosave", key);
        if (!rolledBack.tampered) {
            throw new AssertionError("Primary rollback (24 < bak 26) was NOT rejected fail-closed!");
        }

        System.out.println("[SaveVault RGEN Gate] AES-256-GCM .gen round-trip, tamper, cross-slot AAD, monotonic upgrade lock & 8B downgrade rejection PASSED.");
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
READELF_BIN="/opt/android-sdk/ndk/30.0.16248370/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
if [ ! -x "${READELF_BIN}" ]; then
    READELF_BIN="readelf"
fi

for SO_PATH in "${ROOT_DIR}/build/direct-apk/cmake-arm64/libryokuen_engine.so" \
               "${ROOT_DIR}/build/direct-apk/libryokuen_engine.stripped.so"; do
    echo "Inspecting: ${SO_PATH}"
    "${READELF_BIN}" -l "${SO_PATH}" | grep -E "LOAD|GNU_RELRO|GNU_STACK"

    BAD_LOADS="$("${READELF_BIN}" -l "${SO_PATH}" | awk '/LOAD/ { align=$NF; if (align != "0x4000" && align != "0x10000") print $0 }')"
    if [ -n "${BAD_LOADS}" ]; then
        echo "ERROR: Found PT_LOAD segment not aligned to 16 KB (0x4000):" >&2
        echo "${BAD_LOADS}" >&2
        exit 1
    fi

    python3 - "${READELF_BIN}" "${SO_PATH}" <<'PY'
import re, subprocess, sys
out = subprocess.check_output([sys.argv[1], "-l", sys.argv[2]], text=True)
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
echo " ALL 5 PHASE 13 QUALITY GATES PASSED"
echo "============================================================"
