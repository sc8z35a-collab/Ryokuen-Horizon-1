#version 460

// Dynamic instanced vehicle & GPU-skinned pedestrian vertex shader
// Outputs exact per-object current & previous clip positions for R16G16_SFLOAT Motion Vectors.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;
layout(location = 3) in vec4 inBaseColor;
layout(location = 4) in vec4 inMaterialParams;

struct DynamicInstance {
    mat4 currModel;
    mat4 prevModel;
    vec4 colorTint;
    uvec4 meta; // x=entityType(0=vehicle,1=pedestrian), y=flags, zw=reserved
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

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec2 outUv;
layout(location = 3) out vec4 outBaseColor;
layout(location = 4) out vec4 outMaterialParams;
layout(location = 5) out vec4 outCurrClipPos;
layout(location = 6) out vec4 outPrevClipPos;

void main() {
    DynamicInstance inst = instances[gl_InstanceIndex];
    vec4 currWorld = inst.currModel * vec4(inPosition, 1.0);
    vec4 prevWorld = inst.prevModel * vec4(inPosition, 1.0);

    vec4 unjitteredClip = uFrame.viewProj * currWorld;
    vec4 clipPos = unjitteredClip;
    clipPos.xy += uFrame.jitterParams.xy * clipPos.w;

    gl_Position = clipPos;
    outWorldPos = currWorld.xyz;
    outWorldNormal = normalize(mat3(inst.currModel) * inNormal);
    outUv = inUv;

    bool isVehicle = (inst.meta.x == 0u);
    bool isEmissiveLamp = (inMaterialParams.w > 1.0);
    bool isBraking = isVehicle && ((inst.meta.y & 4u) != 0u);
    bool isTaillightBar = isVehicle && isEmissiveLamp && (inPosition.z > 1.5);

    vec3 baseRgb = isEmissiveLamp ? inBaseColor.rgb : (inBaseColor.rgb * inst.colorTint.rgb);
    vec4 matParams = inMaterialParams;
    if (isBraking && isTaillightBar) {
        baseRgb = vec3(1.0, 0.14, 0.08);
        matParams.w = min(matParams.w * 2.4, 24.0);
    }

    outBaseColor = vec4(baseRgb, inBaseColor.a);
    outMaterialParams = matParams;
    outCurrClipPos = unjitteredClip;
    outPrevClipPos = uFrame.prevViewProj * prevWorld;
}
