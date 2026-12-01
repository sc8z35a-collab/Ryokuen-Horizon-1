#version 460

// Instanced 8-Direction Octahedral HLOD Skyline Vertex Shader (1 draw call for all distant outer cells, Q63:A)
layout(location = 0) in vec3 inUnitPos;
layout(location = 1) in vec3 inUnitNormal;
layout(location = 2) in vec2 inUnitUv;

layout(location = 3) in vec4 inCenterAndHalfExtent; // xyz=cellCenter, w=halfExtentXZ
layout(location = 4) in vec4 inTintAndHeight;       // rgb=districtTint, w=skylineHeight
layout(location = 5) in vec4 inOctantAndDistrict;   // x=octant(0..7), y=district(0..4), z=azimuthRad, w=emissiveScale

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

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec2 outUv;
layout(location = 3) out vec4 outTintHeight;
layout(location = 4) out vec4 outOctantDistrict;
layout(location = 5) out vec4 outCurrClipPos;
layout(location = 6) out vec4 outPrevClipPos;

void main() {
    // Orient stepped skyline proxy using discrete 8-octant yaw so distant silhouette shifts coherently
    float octYaw = inOctantAndDistrict.x * 0.78539816; // pi / 4 per octant
    float c = cos(octYaw);
    float s = sin(octYaw);

    vec3 localScaled = vec3(
        inUnitPos.x * inCenterAndHalfExtent.w,
        inUnitPos.y * inTintAndHeight.w,
        inUnitPos.z * inCenterAndHalfExtent.w
    );
    vec3 rotPos = vec3(
        localScaled.x * c - localScaled.z * s,
        localScaled.y,
        localScaled.x * s + localScaled.z * c
    );
    vec3 rotNormal = normalize(vec3(
        inUnitNormal.x * c - inUnitNormal.z * s,
        inUnitNormal.y,
        inUnitNormal.x * s + inUnitNormal.z * c
    ));

    vec3 worldPos = inCenterAndHalfExtent.xyz + rotPos;
    vec4 unjitteredClip = uFrame.viewProj * vec4(worldPos, 1.0);
    vec4 clipPos = unjitteredClip;
    clipPos.xy += uFrame.jitterParams.xy * clipPos.w;

    gl_Position = clipPos;
    outWorldPos = worldPos;
    outWorldNormal = rotNormal;
    outUv = inUnitUv;
    outTintHeight = inTintAndHeight;
    outOctantDistrict = inOctantAndDistrict;
    outCurrClipPos = unjitteredClip;
    outPrevClipPos = uFrame.prevViewProj * vec4(worldPos, 1.0);
}
