#!/usr/bin/env bash
set -euo pipefail

# Ryokuen Horizon Phase 6 Android 17 APK Signature Scheme v3.2 Dual-Signer Script (Q75:A)
# Reference: https://source.android.com/docs/security/features/apksigning/v3-2 (Block ID 0x70e1c89f)
# Pairs Classical (ECDSA/RSA) + Post-Quantum (ML-DSA-65 / ML-DSA-87) signers with shared lineage and
# stripping protection attributes (0xbf940529 / 0x9f06b79c), while preserving Scheme v3.0/v3.1 fallback
# for Android 16 (API 36) devices. Requires Android SDK Build-Tools 37+.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK_ROOT="${ANDROID_SDK_ROOT:-/opt/android-sdk}"

find_apksigner() {
    if [ -d "${SDK_ROOT}/build-tools" ]; then
        local latest_dir
        latest_dir="$(find "${SDK_ROOT}/build-tools" -maxdepth 1 -mindepth 1 -type d | sort -V | tail -n 1)"
        if [ -n "${latest_dir}" ] && [ -x "${latest_dir}/apksigner" ]; then
            echo "${latest_dir}/apksigner"
            return 0
        fi
    fi
    if command -v apksigner >/dev/null 2>&1; then
        command -v apksigner
        return 0
    fi
    return 1
}

APKSIGNER_BIN="$(find_apksigner || true)"
BUILD_TOOLS_VER="unknown"
if [ -n "${APKSIGNER_BIN}" ]; then
    BUILD_TOOLS_VER="$(basename "$(dirname "${APKSIGNER_BIN}")")"
fi

MODE="sign"
APK_IN=""
APK_OUT=""
CLASSICAL_KS=""
CLASSICAL_ALIAS="ryokuen_classical"
PQC_KS=""
PQC_ALIAS="ryokuen_mldsa65"
LINEAGE=""
DRY_RUN=0

while [ $# -gt 0 ]; do
    case "$1" in
        --check-env)
            MODE="check-env"
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --apk)
            APK_IN="${2:-}"
            shift 2
            ;;
        --out)
            APK_OUT="${2:-}"
            shift 2
            ;;
        --classical-ks)
            CLASSICAL_KS="${2:-}"
            shift 2
            ;;
        --classical-alias)
            CLASSICAL_ALIAS="${2:-}"
            shift 2
            ;;
        --pqc-ks)
            PQC_KS="${2:-}"
            shift 2
            ;;
        --pqc-alias)
            PQC_ALIAS="${2:-}"
            shift 2
            ;;
        --lineage)
            LINEAGE="${2:-}"
            shift 2
            ;;
        -h|--help)
            cat <<'USAGE'
Usage:
  sign_apk_v32_pqc.sh --check-env
  sign_apk_v32_pqc.sh --apk <in.apk> --out <out.apk> \
      --classical-ks <classical.jks> --pqc-ks <mldsa65.p12> \
      [--classical-alias <alias>] [--pqc-alias <alias>] [--lineage <lineage.bin>] [--dry-run]

Environment variables for non-interactive CI key passwords:
  RYOKUEN_CLASSICAL_KS_PASS (e.g. pass:...)
  RYOKUEN_PQC_KS_PASS       (e.g. pass:...)
USAGE
            exit 0
            ;;
        *)
            echo "ERROR: Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

detect_v32_support() {
    if [ -z "${APKSIGNER_BIN}" ]; then
        return 1
    fi
    local major_ver
    major_ver="$(echo "${BUILD_TOOLS_VER}" | awk -F. '{print $1}')"
    local help_txt
    help_txt="$("${APKSIGNER_BIN}" sign --help 2>&1 || true)"
    if [[ "${major_ver}" =~ ^[0-9]+$ ]] && [ "${major_ver}" -ge 37 ]; then
        if echo "${help_txt}" | grep -qiE "v3\.2|v3-2|ml-dsa|pqc|next-signer"; then
            return 0
        fi
    fi
    return 1
}

if [ "${MODE}" = "check-env" ]; then
    echo "[APK v3.2 PQC Probe] apksigner='${APKSIGNER_BIN:-missing}' build_tools='${BUILD_TOOLS_VER}'"
    if detect_v32_support; then
        echo "[APK v3.2 PQC Probe] READY: Build-Tools >= 37 with APK Signature Scheme v3.2 (Block 0x70e1c89f) detected."
    else
        echo "[APK v3.2 PQC Probe] STANDBY: Installed Build-Tools '${BUILD_TOOLS_VER}' supports v2/v3/v3.1/v4 only; v3.2 Classical+ML-DSA-65 signing activates automatically once Build-Tools 37+ is installed."
    fi
    exit 0
fi

if [ -z "${APK_IN}" ] || [ -z "${APK_OUT}" ] || [ -z "${CLASSICAL_KS}" ] || [ -z "${PQC_KS}" ]; then
    echo "ERROR: --apk, --out, --classical-ks, and --pqc-ks are all required." >&2
    exit 2
fi
if [ ! -f "${APK_IN}" ]; then
    echo "ERROR: Input APK not found: ${APK_IN}" >&2
    exit 2
fi
if [ ! -f "${CLASSICAL_KS}" ] || [ ! -f "${PQC_KS}" ]; then
    echo "ERROR: Both classical and ML-DSA-65 keystores must exist on disk." >&2
    exit 2
fi

if ! detect_v32_support; then
    echo "ERROR: Fail-closed — installed apksigner ('${BUILD_TOOLS_VER}') does not support Android 17 APK Signature Scheme v3.2 (requires Build-Tools 37+)." >&2
    echo "       Keep Scheme v3.0/v3.1 via ./scripts/build_apk_direct.sh until Build-Tools 37+ is provisioned." >&2
    exit 3
fi

CLASSICAL_PASS="${RYOKUEN_CLASSICAL_KS_PASS:-}"
PQC_PASS="${RYOKUEN_PQC_KS_PASS:-}"
if [ "${DRY_RUN}" -eq 0 ] && { [ -z "${CLASSICAL_PASS}" ] || [ -z "${PQC_PASS}" ]; }; then
    echo "ERROR: Set RYOKUEN_CLASSICAL_KS_PASS and RYOKUEN_PQC_KS_PASS (or pass --dry-run)." >&2
    exit 2
fi

CMD=(
    "${APKSIGNER_BIN}" sign
    --v2-signing-enabled true
    --v3-signing-enabled true
    --ks "${CLASSICAL_KS}"
    --ks-key-alias "${CLASSICAL_ALIAS}"
    --ks-pass "${CLASSICAL_PASS:-env:RYOKUEN_CLASSICAL_KS_PASS}"
    --next-signer
    --ks "${PQC_KS}"
    --ks-key-alias "${PQC_ALIAS}"
    --ks-pass "${PQC_PASS:-env:RYOKUEN_PQC_KS_PASS}"
)
if [ -n "${LINEAGE}" ]; then
    CMD+=(--lineage "${LINEAGE}")
fi
CMD+=(--out "${APK_OUT}" "${APK_IN}")

if [ "${DRY_RUN}" -eq 1 ]; then
    echo "[APK v3.2 PQC DRY-RUN] ${CMD[*]}"
    exit 0
fi

"${CMD[@]}"
"${APKSIGNER_BIN}" verify --verbose --print-certs "${APK_OUT}"
echo "[APK v3.2 PQC] Signed and verified hybrid Classical + ML-DSA-65 APK: ${APK_OUT}"
