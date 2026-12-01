#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SHADER_DIR="${ROOT_DIR}/shaders"
OUT_DIR="${ROOT_DIR}/app/src/main/assets/shaders"
MANIFEST="${OUT_DIR}/integrity.sha256"

mkdir -p "${OUT_DIR}"
rm -f "${OUT_DIR}"/*.spv "${MANIFEST}"

if ! command -v glslangValidator >/dev/null 2>&1; then
    echo "ERROR: glslangValidator not found in PATH" >&2
    exit 1
fi
if ! command -v spirv-val >/dev/null 2>&1; then
    echo "ERROR: spirv-val not found in PATH" >&2
    exit 1
fi

echo "[Shader Gate] Compiling and validating GLSL -> SPIR-V 1.6 (Vulkan 1.3)..."
COUNT=0
for src in $(find "${SHADER_DIR}" -maxdepth 1 -type f \( -name '*.vert' -o -name '*.frag' -o -name '*.comp' \) | sort); do
    base="$(basename "$src")"
    out="${OUT_DIR}/${base}.spv"
    echo "  -> ${base}"
    glslangValidator -V --target-env vulkan1.3 -o "${out}" "${src}"
    spirv-val --target-env vulkan1.3 "${out}"
    HASH="$(sha256sum "${out}" | awk '{print $1}')"
    printf "%s shaders/%s.spv\n" "${HASH}" "${base}" >> "${MANIFEST}"
    COUNT=$((COUNT + 1))
done

echo "[Shader Gate] PASS: ${COUNT} shaders compiled, spirv-val verified, and SHA-256 manifest generated."
