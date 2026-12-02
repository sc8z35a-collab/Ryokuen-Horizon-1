#!/usr/bin/env bash
set -euo pipefail

# Ryokuen Horizon Phase 6 Real-Device Verification Harness (POCO F7 / Android 16-17+ / HyperOS 3+, Q70:A, Q76:A)
# Installs Debug+Validation+APA or Release APK onto a connected arm64-v8a Android device via adb,
# optionally records an APA-compatible Perfetto trace (scripts/apa_perfetto_poco_f7.pbtxt),
# collects Vulkan Validation Layer error count, dumpsys gfxinfo framestats (p50/p90/p95/p99),
# ADPF/thermal status, meminfo PSS/RSS, and Android 17 ApplicationExitInfo MemoryLimiter audit,
# and evaluates strict pass/fail budget thresholds in build/device-bench/poco_f7_report.json.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PKG="com.ryokuen.horizon"
ACT="${PKG}/.MainActivity"
APK_PATH="${ROOT_DIR}/build/direct-apk/RyokuenHorizon-debug.apk"
SOAK_SECONDS="${SOAK_SECONDS:-30}"
OUT_DIR="${ROOT_DIR}/build/device-bench"
REPORT_JSON="${OUT_DIR}/poco_f7_report.json"
PERFETTO_CFG="${ROOT_DIR}/scripts/apa_perfetto_poco_f7.pbtxt"
ENABLE_PERFETTO=0
ENFORCE_BUDGET=0
P95_BUDGET_MS="${P95_BUDGET_MS:-16.67}"
MAX_THERMAL_STATUS="${MAX_THERMAL_STATUS:-2}"

while [ $# -gt 0 ]; do
    case "$1" in
        --perfetto)
            ENABLE_PERFETTO=1
            shift
            ;;
        --enforce-budget)
            ENFORCE_BUDGET=1
            shift
            ;;
        --soak)
            SOAK_SECONDS="${2:-30}"
            shift 2
            ;;
        --apk)
            APK_PATH="${2:-}"
            shift 2
            ;;
        -h|--help)
            cat <<'USAGE'
Usage: device_bench_poco_f7.sh [--apk <path.apk>] [--soak <sec>] [--perfetto] [--enforce-budget]
  --perfetto        Record APA-compatible Perfetto trace using scripts/apa_perfetto_poco_f7.pbtxt
  --enforce-budget  Exit non-zero if p95 > 16.67ms, thermalStatus > 2, VkValidation > 0, or MemoryLimiter > 0
USAGE
            exit 0
            ;;
        *)
            APK_PATH="$1"
            shift
            ;;
    esac
done

if ! command -v adb >/dev/null 2>&1; then
    echo "ERROR: adb not found in PATH. Install Android SDK Platform-Tools first." >&2
    exit 2
fi
if [ ! -f "${APK_PATH}" ]; then
    echo "ERROR: APK not found at ${APK_PATH}. Run ./scripts/build_apk_direct.sh first." >&2
    exit 2
fi
if [ "${ENABLE_PERFETTO}" -eq 1 ] && [ ! -f "${PERFETTO_CFG}" ]; then
    echo "ERROR: Perfetto config missing at ${PERFETTO_CFG}." >&2
    exit 2
fi

DEVICE_STATE="$(adb get-state 2>/dev/null || true)"
if [ "${DEVICE_STATE}" != "device" ]; then
    echo "ERROR: No authorized Android device connected via adb (state='${DEVICE_STATE}')." >&2
    exit 2
fi

mkdir -p "${OUT_DIR}"

DEVICE_MODEL="$(adb shell getprop ro.product.model | tr -d '\r')"
SOC_MODEL="$(adb shell getprop ro.soc.model | tr -d '\r')"
API_LEVEL="$(adb shell getprop ro.build.version.sdk | tr -d '\r')"
ABI_LIST="$(adb shell getprop ro.product.cpu.abilist | tr -d '\r')"

echo "[Device Bench] Connected: model='${DEVICE_MODEL}' soc='${SOC_MODEL}' api='${API_LEVEL}' abi='${ABI_LIST}'"
if [ "${API_LEVEL}" -lt 35 ]; then
    echo "ERROR: Device API ${API_LEVEL} < minSdk 35 (Android 15/16+ required)." >&2
    exit 1
fi
if [[ "${ABI_LIST}" != *"arm64-v8a"* ]]; then
    echo "ERROR: Device does not support arm64-v8a." >&2
    exit 1
fi

echo "[Device Bench] Installing ${APK_PATH}..."
adb install -r "${APK_PATH}"

adb logcat -c
adb shell dumpsys gfxinfo "${PKG}" reset >/dev/null || true

echo "[Device Bench] Launching ${ACT} for ${SOAK_SECONDS}s soak..."
adb shell am force-stop "${PKG}" || true
adb shell am start -W -n "${ACT}" >/dev/null

PERFETTO_PID=""
REMOTE_TRACE="/data/misc/perfetto-traces/ryokuen_apa.perfetto-trace"
LOCAL_TRACE="${OUT_DIR}/ryokuen_apa.perfetto-trace"
if [ "${ENABLE_PERFETTO}" -eq 1 ]; then
    echo "[Device Bench] Starting APA Perfetto capture (${PERFETTO_CFG})..."
    adb shell perfetto --txt -c - -o "${REMOTE_TRACE}" < "${PERFETTO_CFG}" >/dev/null 2>&1 &
    PERFETTO_PID="$!"
fi

sleep "${SOAK_SECONDS}"

if [ -n "${PERFETTO_PID}" ]; then
    wait "${PERFETTO_PID}" || true
    adb pull "${REMOTE_TRACE}" "${LOCAL_TRACE}" >/dev/null 2>&1 || true
    adb shell rm -f "${REMOTE_TRACE}" >/dev/null 2>&1 || true
fi

LOG_FILE="${OUT_DIR}/logcat_soak.txt"
GFX_FILE="${OUT_DIR}/gfxinfo.txt"
MEM_FILE="${OUT_DIR}/meminfo.txt"
THERMAL_FILE="${OUT_DIR}/thermalservice.txt"
EXIT_FILE="${OUT_DIR}/exit_info.txt"

adb logcat -d -s RyokuenVk RyokuenVkCtx RyokuenVkPass RyokuenBridge vulkan Validation:* > "${LOG_FILE}" || true
adb shell dumpsys gfxinfo "${PKG}" framestats > "${GFX_FILE}" || true
adb shell dumpsys meminfo "${PKG}" > "${MEM_FILE}" || true
adb shell dumpsys thermalservice > "${THERMAL_FILE}" || true
adb shell dumpsys activity exit-info "${PKG}" > "${EXIT_FILE}" || true

adb shell am force-stop "${PKG}" || true

python3 - "${REPORT_JSON}" "${DEVICE_MODEL}" "${SOC_MODEL}" "${API_LEVEL}" "${SOAK_SECONDS}" \
           "${LOG_FILE}" "${GFX_FILE}" "${MEM_FILE}" "${THERMAL_FILE}" "${EXIT_FILE}" \
           "${ENFORCE_BUDGET}" "${P95_BUDGET_MS}" "${MAX_THERMAL_STATUS}" "${LOCAL_TRACE}" <<'PY'
import json, os, re, sys

(report_path, model, soc, api_level, soak_sec,
 log_path, gfx_path, mem_path, thermal_path, exit_path,
 enforce_budget, p95_budget_ms, max_thermal, trace_path) = sys.argv[1:15]

enforce_budget = (int(enforce_budget) == 1)
p95_budget_ms = float(p95_budget_ms)
max_thermal = int(max_thermal)

def read_text(p):
    try:
        with open(p, "r", encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""

log_txt = read_text(log_path)
gfx_txt = read_text(gfx_path)
mem_txt = read_text(mem_path)
thermal_txt = read_text(thermal_path)
exit_txt = read_text(exit_path)

val_errors = len(re.findall(r"VUID-|Validation Error", log_txt))
val_warnings = len(re.findall(r"Validation Warning", log_txt))
integrity_errors = len(re.findall(r"Startup integrity failure|SHA-256 integrity mismatch|Rejected unsafe relative asset path", log_txt))
mem_limiter_kills = len(re.findall(r"REASON_MEMORY_LIMITER|MemoryLimiter", exit_txt))
low_memory_kills = len(re.findall(r"REASON_LOW_MEMORY", exit_txt))

def extract_ms(pattern, text):
    m = re.search(pattern, text)
    return float(m.group(1)) if m else None

p50 = extract_ms(r"50th percentile:\s*([0-9.]+)ms", gfx_txt)
p90 = extract_ms(r"90th percentile:\s*([0-9.]+)ms", gfx_txt)
p95 = extract_ms(r"95th percentile:\s*([0-9.]+)ms", gfx_txt)
p99 = extract_ms(r"99th percentile:\s*([0-9.]+)ms", gfx_txt)

janky_m = re.search(r"Janky frames:\s*(\d+)\s*\(([0-9.]+)%\)", gfx_txt)
janky_pct = float(janky_m.group(2)) if janky_m else None

pss_m = re.search(r"TOTAL PSS:\s*(\d+)", mem_txt)
rss_m = re.search(r"TOTAL RSS:\s*(\d+)", mem_txt)
pss_kb = int(pss_m.group(1)) if pss_m else None
rss_kb = int(rss_m.group(1)) if rss_m else None

thermal_m = re.search(r"Current Status:\s*(\d+)", thermal_txt)
thermal_status = int(thermal_m.group(1)) if thermal_m else None

failures = []
if val_errors > 0:
    failures.append(f"vulkanValidationErrors={val_errors} > 0")
if integrity_errors > 0:
    failures.append(f"assetIntegrityErrors={integrity_errors} > 0")
if mem_limiter_kills > 0:
    failures.append(f"memoryLimiterExits={mem_limiter_kills} > 0")
if p95 is not None and p95 > p95_budget_ms:
    failures.append(f"p95_ms={p95} > budget {p95_budget_ms}")
if thermal_status is not None and thermal_status > max_thermal:
    failures.append(f"thermalStatus={thermal_status} > budget {max_thermal}")

report = {
    "deviceModel": model,
    "socModel": soc,
    "androidApiLevel": int(api_level),
    "soakSeconds": int(soak_sec),
    "vulkanValidationErrors": val_errors,
    "vulkanValidationWarnings": val_warnings,
    "assetIntegrityErrors": integrity_errors,
    "memoryLimiterExits": mem_limiter_kills,
    "lowMemoryExits": low_memory_kills,
    "gfxinfoFrameTimeMs": {
        "p50": p50,
        "p90": p90,
        "p95": p95,
        "p99": p99,
        "jankyFramePercent": janky_pct,
    },
    "memoryKb": {
        "totalPss": pss_kb,
        "totalRss": rss_kb,
    },
    "thermalStatus": thermal_status,
    "apaPerfettoTrace": trace_path if os.path.isfile(trace_path) else None,
    "budgetVerdict": {
        "enforced": enforce_budget,
        "p95BudgetMs": p95_budget_ms,
        "maxThermalStatus": max_thermal,
        "passed": len(failures) == 0,
        "failures": failures,
    },
    "passed": (val_errors == 0 and integrity_errors == 0 and mem_limiter_kills == 0 and (not enforce_budget or len(failures) == 0)),
}

with open(report_path, "w", encoding="utf-8") as f:
    json.dump(report, f, indent=2)

print(json.dumps(report, indent=2))
if not report["passed"]:
    sys.exit("FAIL: Real-device verification gate failed: " + "; ".join(failures))
PY

echo "[Device Bench] PASS: Report written to ${REPORT_JSON}"
