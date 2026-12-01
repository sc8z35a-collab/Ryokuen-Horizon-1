#version 460

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;
layout(location = 3) in vec4 inBaseColor;
layout(location = 4) in vec4 inMaterialParams; // x=metallic, y=roughness, z=shadingModel(0..3), w=emissiveIntensity

layout(set = 0, binding = 0) uniform FrameUniforms {
    mat4 viewProj;
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 cameraPosTime;       // xyz=cameraPos, w=elapsedSeconds
    vec4 sunDirIntensity;     // xyz=sunDir(normalized), w=sunIlluminance
    vec4 weatherParams;       // x=timeOfDay(0..24), y=rainWetness(0..1), z=fogDensity, w=exposureEv
    vec4 screenParams;        // x=width, y=height, z=drsScale, w=hdrOutputMode(0=sRGB,1=PQ_HDR10)
    vec4 jitterParams;        // xy=currentJitter, zw=prevJitter
    vec4 audioReactiveParams; // x=rainImpact, y=lowFreqRumble, z=engineHarmonic, w=thermalFogFloor
    uint activeLightCount;
    uint qualityFlags;
    uint frameIndex;
    uint pad0;
} uFrame;

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec2 outUv;
layout(location = 3) out vec4 outBaseColor;
layout(location = 4) out vec4 outMaterialParams;
layout(location = 5) out vec4 outCurrClipPos;
layout(location = 6) out vec4 outPrevClipPos;

void main() {
    vec4 worldPos = vec4(inPosition, 1.0);
    vec4 unjitteredClip = uFrame.viewProj * worldPos;
    vec4 clipPos = unjitteredClip;
    // Apply temporal sub-pixel jitter in NDC space
    clipPos.xy += uFrame.jitterParams.xy * clipPos.w;

    gl_Position = clipPos;
    outWorldPos = inPosition;
    outWorldNormal = normalize(inNormal);
    outUv = inUv;
    outBaseColor = inBaseColor;
    outMaterialParams = inMaterialParams;
    outCurrClipPos = unjitteredClip;
    outPrevClipPos = uFrame.prevViewProj * worldPos;
}
