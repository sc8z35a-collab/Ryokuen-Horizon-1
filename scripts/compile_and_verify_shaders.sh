#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SHADER_DIR="${ROOT_DIR}/shaders"
OUT_DIR="${ROOT_DIR}/app/src/main/assets/shaders"

mkdir -p "${OUT_DIR}"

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
for src in "${SHADER_DIR}"/*.vert "${SHADER_DIR}"/*.frag "${SHADER_DIR}"/*.comp; do
    [ -e "$src" ] || continue
    base="$(basename "$src")"
    out="${OUT_DIR}/${base}.spv"
    echo "  -> ${base}"
    glslangValidator -V --target-env vulkan1.3 -o "${out}" "${src}"
    spirv-val --target-env vulkan1.3 "${out}"
    COUNT=$((COUNT + 1))
done

echo "[Shader Gate] PASS: ${COUNT} shaders compiled and validated cleanly."
