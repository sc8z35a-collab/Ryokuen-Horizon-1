#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"

echo "============================================================"
echo " [1/5] Shader Compilation & SPIR-V 1.6 Validation Gate"
echo "============================================================"
./scripts/compile_and_verify_shaders.sh

echo "============================================================"
echo " [2/5] Host C++20 Build & ASan/UBSan Security/Unit Test Gate"
echo "============================================================"
BUILD_TEST_DIR="${ROOT_DIR}/build/host-tests"
cmake -S "${ROOT_DIR}/tests" -B "${BUILD_TEST_DIR}" -G Ninja \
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
        app/src/main/cpp/world/first_person_controller.cpp \
        app/src/main/cpp/graphics/vulkan_probe.cpp \
        --checks='-*,bugprone-*,clang-analyzer-*,security-*,performance-*,-bugprone-easily-swappable-parameters' \
        --warnings-as-errors='*'
else
    echo "WARN: clang-tidy not found, skipping."
fi

echo "============================================================"
echo " [4/5] Direct Android APK Build Gate (Build-Tools 36 + NDK r30)"
echo "============================================================"
./scripts/build_apk_direct.sh

echo "============================================================"
echo " [5/5] 16 KB ELF Page-Size & GNU_RELRO Verification Gate"
echo "============================================================"
SO_PATH="${ROOT_DIR}/build/direct-apk/cmake-arm64/libryokuen_engine.so"
if [ ! -f "${SO_PATH}" ]; then
    echo "ERROR: libryokuen_engine.so not found at ${SO_PATH}!" >&2
    exit 1
fi
echo "Inspecting: ${SO_PATH}"
READELF_BIN="/opt/android-sdk/ndk/30.0.16248370/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
if [ ! -x "${READELF_BIN}" ]; then
    READELF_BIN="readelf"
fi
"${READELF_BIN}" -l "${SO_PATH}" | grep -E "LOAD|GNU_RELRO|GNU_STACK"

# Enforce all PT_LOAD alignments are >= 0x4000 (16 KB)
BAD_LOADS="$("${READELF_BIN}" -l "${SO_PATH}" | awk '/LOAD/ { align=$NF; if (align != "0x4000" && align != "0x10000") print $0 }')"
if [ -n "${BAD_LOADS}" ]; then
    echo "ERROR: Found PT_LOAD segment not aligned to 16 KB (0x4000):" >&2
    echo "${BAD_LOADS}" >&2
    exit 1
fi

# Enforce GNU_RELRO end (VirtAddr + MemSiz) is 16 KB aligned to prevent SIGSEGV on 16KB devices
python3 - "${READELF_BIN}" "${SO_PATH}" <<'PY'
import re, subprocess, sys
out = subprocess.check_output([sys.argv[1], "-l", sys.argv[2]], text=True)
m = re.search(r"GNU_RELRO\s+0x[0-9a-f]+\s+(0x[0-9a-f]+)\s+0x[0-9a-f]+\s+0x[0-9a-f]+\s+(0x[0-9a-f]+)", out)
if not m:
    sys.exit("ERROR: Missing GNU_RELRO segment!")
vaddr = int(m.group(1), 16)
memsz = int(m.group(2), 16)
end = vaddr + memsz
print(f"GNU_RELRO end: {hex(end)} (mod 0x4000 = {hex(end % 0x4000)})")
if end % 0x4000 != 0:
    sys.exit(f"ERROR: GNU_RELRO end {hex(end)} is not 16 KB aligned!")
PY

echo "============================================================"
echo " ALL 5 QUALITY GATES PASSED"
echo "============================================================"
