#version 460

layout(location = 0) in vec3 inPosition;

layout(push_constant) uniform ShadowCascadePush {
    mat4 lightViewProj;
} uShadow;

void main() {
    gl_Position = uShadow.lightViewProj * vec4(inPosition, 1.0);
}
