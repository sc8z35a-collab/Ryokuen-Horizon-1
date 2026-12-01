#!/usr/bin/env bash
set -euo pipefail

# Zero-Maven / Zero-Third-Party Direct Android APK Builder
# Uses official Android SDK Build-Tools 36.0.0 (aapt2, d8, zipalign -P 16, apksigner)
# and Android NDK r30 LTS (30.0.16248370) to produce a reproducible, 16KB-aligned arm64-v8a APK.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK_DIR="${ANDROID_HOME:-/opt/android-sdk}"
BUILD_TOOLS="${SDK_DIR}/build-tools/36.0.0"
PLATFORM_JAR="${SDK_DIR}/platforms/android-36/android.jar"
NDK_DIR="${SDK_DIR}/ndk/30.0.16248370"

OUT_DIR="${ROOT_DIR}/build/direct-apk"
NATIVE_BUILD_DIR="${OUT_DIR}/cmake-arm64"
JAVA_CLASSES_DIR="${OUT_DIR}/classes"
DEX_DIR="${OUT_DIR}/dex"
RES_DIR="${OUT_DIR}/res-compiled"
STAGE_DIR="${OUT_DIR}/stage"
APK_UNALIGNED="${OUT_DIR}/RyokuenHorizon-unaligned.apk"
APK_ALIGNED="${OUT_DIR}/RyokuenHorizon-aligned.apk"
APK_SIGNED="${OUT_DIR}/RyokuenHorizon-debug.apk"

rm -rf "${OUT_DIR}"
mkdir -p "${NATIVE_BUILD_DIR}" "${JAVA_CLASSES_DIR}" "${DEX_DIR}" "${RES_DIR}" "${STAGE_DIR}"

echo "[Direct APK 1/6] Compiling & validating SPIR-V 1.6 shaders..."
"${ROOT_DIR}/scripts/compile_and_verify_shaders.sh"

echo "[Direct APK 2/6] Cross-compiling C++20 Vulkan engine (arm64-v8a, NDK r30, 16KB ELF)..."
cmake -S "${ROOT_DIR}/app/src/main/cpp" -B "${NATIVE_BUILD_DIR}" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="${NDK_DIR}/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-35 \
    -DANDROID_STL=c++_static \
    -DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON \
    -DCMAKE_BUILD_TYPE=Release
cmake --build "${NATIVE_BUILD_DIR}"

echo "[Direct APK 3/6] Compiling Android resources & linking manifest via aapt2..."
"${BUILD_TOOLS}/aapt2" compile --dir "${ROOT_DIR}/app/src/main/res" -o "${RES_DIR}/res.zip"
MERGED_MANIFEST="${OUT_DIR}/AndroidManifest.merged.xml"
sed 's/<manifest /<manifest package="com.ryokuen.horizon" /' \
    "${ROOT_DIR}/app/src/main/AndroidManifest.xml" > "${MERGED_MANIFEST}"
"${BUILD_TOOLS}/aapt2" link \
    -I "${PLATFORM_JAR}" \
    --manifest "${MERGED_MANIFEST}" \
    --min-sdk-version 35 \
    --target-sdk-version 36 \
    --version-code 1 \
    --version-name "0.1.0-phase1" \
    -A "${ROOT_DIR}/app/src/main/assets" \
    --auto-add-overlay \
    -o "${APK_UNALIGNED}" \
    "${RES_DIR}/res.zip"

echo "[Direct APK 4/6] Compiling Java 17/21 host shell & dexing via d8..."
javac --release 17 -Xlint:all -Werror \
    -cp "${PLATFORM_JAR}" \
    -d "${JAVA_CLASSES_DIR}" \
    "${ROOT_DIR}/app/src/main/java/com/ryokuen/horizon/security/KeystoreSaveVault.java" \
    "${ROOT_DIR}/app/src/main/java/com/ryokuen/horizon/MainActivity.java"

find "${JAVA_CLASSES_DIR}" -name '*.class' -print0 | xargs -0 \
    "${BUILD_TOOLS}/d8" --min-api 35 --lib "${PLATFORM_JAR}" --output "${DEX_DIR}"

echo "[Direct APK 5/6] Packaging classes.dex & uncompressed arm64-v8a .so into APK..."
cp "${DEX_DIR}/classes.dex" "${STAGE_DIR}/classes.dex"
mkdir -p "${STAGE_DIR}/lib/arm64-v8a"
cp "${NATIVE_BUILD_DIR}/libryokuen_engine.so" "${STAGE_DIR}/lib/arm64-v8a/libryokuen_engine.so"

# Store classes.dex (deflated) and native .so (STORE / uncompressed for 16KB direct mmap)
python3 - "${APK_UNALIGNED}" "${STAGE_DIR}/classes.dex" "${STAGE_DIR}/lib/arm64-v8a/libryokuen_engine.so" <<'PY'
import sys, zipfile
apk_path, dex_path, so_path = sys.argv[1:4]
with zipfile.ZipFile(apk_path, 'a') as zf:
    zf.write(dex_path, 'classes.dex', compress_type=zipfile.ZIP_DEFLATED)
    zf.write(so_path, 'lib/arm64-v8a/libryokuen_engine.so', compress_type=zipfile.ZIP_STORED)
PY

echo "[Direct APK 6/6] Aligning to 16KB page boundaries (zipalign -P 16) & signing (v2/v3)..."
"${BUILD_TOOLS}/zipalign" -f -P 16 4 "${APK_UNALIGNED}" "${APK_ALIGNED}"
"${BUILD_TOOLS}/zipalign" -c -P 16 -v 4 "${APK_ALIGNED}" | grep -E "libryokuen_engine\.so|Verification"

KEYSTORE="${HOME}/.android/debug.keystore"
mkdir -p "${HOME}/.android"
if [ ! -f "${KEYSTORE}" ]; then
    keytool -genkeypair -v -keystore "${KEYSTORE}" -storepass android \
        -alias androiddebugkey -keypass android -keyalg RSA -keysize 2048 \
        -validity 10000 -dname "CN=Ryokuen Debug,O=RyokuenLocal,C=JP" >/dev/null 2>&1
fi

"${BUILD_TOOLS}/apksigner" sign \
    --ks "${KEYSTORE}" \
    --ks-key-alias androiddebugkey \
    --ks-pass pass:android \
    --key-pass pass:android \
    --v1-signing-enabled false \
    --v2-signing-enabled true \
    --v3-signing-enabled true \
    --out "${APK_SIGNED}" \
    "${APK_ALIGNED}"

"${BUILD_TOOLS}/apksigner" verify --verbose "${APK_SIGNED}"
echo "[Direct APK] SUCCESS: ${APK_SIGNED} ($(stat -c%s "${APK_SIGNED}") bytes)"
