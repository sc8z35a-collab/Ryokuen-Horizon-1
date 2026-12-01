#version 460

// Phase 3 Render-Graph Final Post-Process Composite:
// Upscaled HDR Scene (SGSR2/TAAU) + Half-Res GTAO + Reflections (SSR/RayQuery)
// + 3D Froxel Volumetric Fog + Dual-Kawase Bloom + Selective DoF + CAS + AgX + HDR10 PQ / sRGB.

layout(set = 0, binding = 0) uniform sampler2D uHdrScene;
layout(set = 0, binding = 1) uniform sampler2D uBloomTex;
layout(set = 0, binding = 2) uniform sampler2D uDepthTex;
layout(set = 0, binding = 3) uniform sampler2D uGtaoTex;
layout(set = 0, binding = 4) uniform sampler2D uReflectionTex;
layout(set = 0, binding = 5) uniform sampler3D uFroxelFogTex;

layout(push_constant) uniform PostParams {
    vec2  invResolution;
    float exposureScale;
    float sharpness;       // CAS weight 0..1
    float bloomStrength;   // Physical bloom blend 0..0.35
    float dofFocusDepth;   // Reverse-Z focus plane (0 = DoF disabled)
    float dofAperture;     // Circle-of-confusion scale
    uint  hdrOutputMode;   // 0 = sRGB, 1 = HDR10 ST.2084 PQ
    float maxNits;
    float gtaoStrength;    // 0..1
    float reflectionBlend; // 0..1
    float fogBlend;        // 0..1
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
    vec3 c = textureLod(uHdrScene, inUv, 0.0).rgb;
    vec3 n = textureLod(uHdrScene, inUv + vec2(0.0, -uPost.invResolution.y), 0.0).rgb;
    vec3 s = textureLod(uHdrScene, inUv + vec2(0.0, uPost.invResolution.y), 0.0).rgb;
    vec3 e = textureLod(uHdrScene, inUv + vec2(uPost.invResolution.x, 0.0), 0.0).rgb;
    vec3 w = textureLod(uHdrScene, inUv + vec2(-uPost.invResolution.x, 0.0), 0.0).rgb;

    // Contrast-adaptive sharpening (CAS)
    vec3 minRGB = min(c, min(min(n, s), min(e, w)));
    vec3 maxRGB = max(c, max(max(n, s), max(e, w)));
    vec3 amp = clamp(min(minRGB, 2.0 - maxRGB) / max(maxRGB, vec3(1e-4)), 0.0, 1.0);
    vec3 weight = -sqrt(amp) * mix(0.0, 0.125, clamp(uPost.sharpness, 0.0, 1.0));
    vec3 scene = max((c + (n + s + e + w) * weight) / (1.0 + 4.0 * weight), vec3(0.0));

    float depth = textureLod(uDepthTex, inUv, 0.0).r;
    if (depth > 1e-6) {
        // Apply half-resolution GTAO crevice darkening
        float ao = textureLod(uGtaoTex, inUv, 0.0).r;
        scene *= mix(1.0, clamp(ao, 0.25, 1.0), clamp(uPost.gtaoStrength, 0.0, 1.0));

        // Composite half-resolution Stochastic SSR / Selective Ray Query reflections
        vec4 refl = textureLod(uReflectionTex, inUv, 0.0);
        scene = mix(scene, max(scene, refl.rgb), clamp(refl.a * uPost.reflectionBlend, 0.0, 0.85));

        // Composite 3D Froxel Volumetric Fog light shafts (Reverse-Z linear slice approximation)
        float sliceZ = clamp(1.0 - pow(clamp(depth, 0.0, 1.0), 0.35), 0.02, 0.98);
        vec4 froxel = textureLod(uFroxelFogTex, vec3(inUv, sliceZ), 0.0);
        vec3 fogged = scene * clamp(froxel.a, 0.15, 1.0) + max(froxel.rgb, vec3(0.0));
        scene = mix(scene, fogged, clamp(uPost.fogBlend, 0.0, 1.0));
    }

    // Selective cinematic/ADS Depth-of-Field (active only when dofFocusDepth > 0)
    if (uPost.dofFocusDepth > 1e-4 && uPost.dofAperture > 1e-4) {
        float coc = clamp(abs(depth - uPost.dofFocusDepth) * uPost.dofAperture, 0.0, 4.0);
        if (coc > 0.15) {
            vec2 off = uPost.invResolution * coc;
            vec3 blur = (scene
                        + textureLod(uHdrScene, inUv + vec2( off.x,  off.y), 0.0).rgb
                        + textureLod(uHdrScene, inUv + vec2(-off.x,  off.y), 0.0).rgb
                        + textureLod(uHdrScene, inUv + vec2( off.x, -off.y), 0.0).rgb
                        + textureLod(uHdrScene, inUv + vec2(-off.x, -off.y), 0.0).rgb) * 0.2;
            scene = mix(scene, blur, clamp(coc * 0.35, 0.0, 1.0));
        }
    }

    // Physical Dual-Kawase bloom composite
    vec3 bloom = max(textureLod(uBloomTex, inUv, 0.0).rgb, vec3(0.0));
    vec3 combined = mix(scene, bloom, clamp(uPost.bloomStrength, 0.0, 0.35));

    vec3 exposed = combined * uPost.exposureScale;
    if (uPost.hdrOutputMode == 1u) {
        vec3 mapped = agxToneMap(exposed * 0.55) * max(uPost.maxNits, 1000.0);
        outColor = vec4(linearToPQ(mapped), 1.0);
    } else {
        outColor = vec4(agxToneMap(exposed), 1.0);
    }
}
