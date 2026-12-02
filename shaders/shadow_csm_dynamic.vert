#version 460

// Dynamic Vehicle & Live 16-Bone GPU-Skinned Pedestrian CSM Shadow Caster Vertex Shader (Phase 8 / Q85:A)
// Renders instanced rigid vehicles (useSkinnedVerts == 0) and live-skinned crowd pedestrians
// (useSkinnedVerts == 1 reading pedSkinnedOutBuffer_ at binding 6) into Cascades 0..1 (0..45m).

layout(location = 0) in vec3 inPosition;

struct DynamicInstance {
    mat4 currModel;
    mat4 prevModel;
    vec4 colorTint;
    uvec4 meta; // x=entityType, y=flags, z=skinnedVertexBaseOffset, w=maxSkinnedVertexIdx
};

struct SkinnedOutputVertex {
    vec4 posUvX;
    vec4 normalUvY;
};

layout(std430, set = 0, binding = 4) readonly buffer DynamicInstanceBuffer {
    DynamicInstance instances[];
};

layout(std430, set = 0, binding = 6) readonly buffer SkinnedPedestrianVertices {
    SkinnedOutputVertex skinnedVerts[];
};

layout(push_constant) uniform ShadowDynamicPush {
    mat4 lightViewProj;
    uint useSkinnedVerts;
    uint pad0;
    uint pad1;
    uint pad2;
} uShadow;

void main() {
    DynamicInstance inst = instances[gl_InstanceIndex];
    vec3 localPos = inPosition;
    if (uShadow.useSkinnedVerts != 0u) {
        uint skinIdx = min(inst.meta.z + uint(gl_VertexIndex), inst.meta.w);
        localPos = skinnedVerts[skinIdx].posUvX.xyz;
    }
    vec4 worldPos = inst.currModel * vec4(localPos, 1.0);
    gl_Position = uShadow.lightViewProj * worldPos;
}
