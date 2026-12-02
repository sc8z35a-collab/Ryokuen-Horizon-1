#version 460

// Live 16-Bone GPU-Skinned Pedestrian Vertex Shader (Phase 6 / Q73:A)
// Consumes per-pedestrian skinned positions & normals produced by shaders/skinning.comp
// while reusing CityVertex baseColor & materialParams (coat, subsurface skin, umbrella)
// and emitting exact per-object R16G16_SFLOAT Motion Vectors in a single instanced draw call.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;
layout(location = 3) in vec4 inBaseColor;
layout(location = 4) in vec4 inMaterialParams;

struct DynamicInstance {
    mat4 currModel;
    mat4 prevModel;
    vec4 colorTint;
    uvec4 meta; // x=entityType(1=ped), y=flags(bit0=umbrella), z=skinnedVertexBaseOffset, w=maxSkinnedVertexIdx
};

struct SkinnedOutputVertex {
    vec4 posUvX;
    vec4 normalUvY;
};

layout(set = 0, binding = 0) uniform FrameUniforms {
    mat4 viewProj;
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 cameraPosTime;
    vec4 sunDirIntensity;
    vec4 weatherParams;
    vec4 screenParams;
    vec4 jitterParams;
    vec4 audioReactiveParams;
    uint activeLightCount;
    uint qualityFlags;
    uint frameIndex;
    uint pad0;
} uFrame;

layout(std430, set = 0, binding = 4) readonly buffer DynamicInstanceBuffer {
    DynamicInstance instances[];
};

layout(std430, set = 0, binding = 6) readonly buffer SkinnedPedestrianVertices {
    SkinnedOutputVertex skinnedVerts[];
};

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec2 outUv;
layout(location = 3) out vec4 outBaseColor;
layout(location = 4) out vec4 outMaterialParams;
layout(location = 5) out vec4 outCurrClipPos;
layout(location = 6) out vec4 outPrevClipPos;

void main() {
    DynamicInstance inst = instances[gl_InstanceIndex];
    uint skinIdx = min(inst.meta.z + uint(gl_VertexIndex), inst.meta.w);
    SkinnedOutputVertex sv = skinnedVerts[skinIdx];

    vec3 localPos = sv.posUvX.xyz;
    vec3 localNorm = sv.normalUvY.xyz;
    float normLen = length(localNorm);
    localNorm = (normLen > 1e-5) ? (localNorm / normLen) : inNormal;

    vec4 currWorld = inst.currModel * vec4(localPos, 1.0);
    vec4 prevWorld = inst.prevModel * vec4(localPos, 1.0);

    vec4 unjitteredClip = uFrame.viewProj * currWorld;
    vec4 clipPos = unjitteredClip;
    clipPos.xy += uFrame.jitterParams.xy * clipPos.w;

    gl_Position = clipPos;
    outWorldPos = currWorld.xyz;
    outWorldNormal = normalize(mat3(inst.currModel) * localNorm);
    outUv = vec2(sv.posUvX.w, sv.normalUvY.w);
    outBaseColor = vec4(inBaseColor.rgb * inst.colorTint.rgb, inBaseColor.a);
    outMaterialParams = inMaterialParams;
    outCurrClipPos = unjitteredClip;
    outPrevClipPos = uFrame.prevViewProj * prevWorld;
}
