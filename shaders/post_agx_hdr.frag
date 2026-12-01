#version 460

layout(set = 0, binding = 0) uniform sampler2D uHdrScene;

layout(push_constant) uniform PostParams {
    vec2 invResolution;
    float exposureScale;
    float sharpness;      // Contrast Adaptive Sharpening (CAS) weight 0..1
    uint hdrOutputMode;   // 0 = sRGB, 1 = HDR10 ST.2084 PQ
    float maxNits;
} uPost;

layout(location = 0) in vec2 inUv;
layout(location = 0) out vec4 outColor;

vec3 agxToneMap(vec3 color) {
    const mat3 agxMat = mat3(
        0.842479062253094, 0.0423282422610123, 0.0423756549057051,
        0.0784335999999992, 0.878468636469772, 0.0784336,
        0.0792237451477643, 0.0791661274605434, 0.879142973793104
    );
    const mat3 agxInvMat = mat3(
        1.19687900512017, -0.0528968517574562, -0.0529716355144438,
        -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
        -0.0990297440797205, -0.0989611768448433, 1.15107367264116
    );
    vec3 v = max(agxMat * max(color, vec3(0.0)), vec3(1e-6));
    v = clamp((log2(v) + 12.47393) / (4.026069 + 12.47393), 0.0, 1.0);
    vec3 x2 = v * v;
    vec3 x4 = x2 * x2;
    vec3 curve = 15.5 * x4 * x2 - 40.14 * x4 * v + 31.96 * x4 - 6.868 * x2 * v + 0.4298 * x2 + 0.1191 * v - 0.00232;
    return clamp(agxInvMat * curve, 0.0, 1.0);
}

vec3 linearToPQ(vec3 linearNit) {
    vec3 Y = clamp(linearNit / 10000.0, vec3(0.0), vec3(1.0));
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 Ym1 = pow(Y, vec3(m1));
    return pow((c1 + c2 * Ym1) / (1.0 + c3 * Ym1), vec3(m2));
}

void main() {
    vec3 c = texture(uHdrScene, inUv).rgb;
    vec3 n = texture(uHdrScene, inUv + vec2(0.0, -uPost.invResolution.y)).rgb;
    vec3 s = texture(uHdrScene, inUv + vec2(0.0, uPost.invResolution.y)).rgb;
    vec3 e = texture(uHdrScene, inUv + vec2(uPost.invResolution.x, 0.0)).rgb;
    vec3 w = texture(uHdrScene, inUv + vec2(-uPost.invResolution.x, 0.0)).rgb;

    // Contrast-adaptive sharpening to recover sub-pixel detail after DRS/TAAU
    vec3 minRGB = min(c, min(min(n, s), min(e, w)));
    vec3 maxRGB = max(c, max(max(n, s), max(e, w)));
    vec3 amp = clamp(min(minRGB, 2.0 - maxRGB) / max(maxRGB, vec3(1e-4)), 0.0, 1.0);
    vec3 weight = -sqrt(amp) * mix(0.0, 0.125, clamp(uPost.sharpness, 0.0, 1.0));
    vec3 sharpened = max((c + (n + s + e + w) * weight) / (1.0 + 4.0 * weight), vec3(0.0));

    vec3 exposed = sharpened * uPost.exposureScale;
    if (uPost.hdrOutputMode == 1u) {
        vec3 mapped = agxToneMap(exposed * 0.55) * max(uPost.maxNits, 1000.0);
        outColor = vec4(linearToPQ(mapped), 1.0);
    } else {
        outColor = vec4(agxToneMap(exposed), 1.0);
    }
}
