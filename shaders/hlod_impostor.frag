#version 460
precision highp float;
precision highp int;

// Instanced Octahedral HLOD Distant Skyline G-Buffer Fragment Shader (Q63:A)
// Writes directly into the same 4 TBDR G-Buffer + Velocity targets as foreground geometry.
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

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inWorldNormal;
layout(location = 2) in vec2 inUv;
layout(location = 3) in vec4 inTintHeight;
layout(location = 4) in vec4 inOctantDistrict;
layout(location = 5) in vec4 inCurrClipPos;
layout(location = 6) in vec4 inPrevClipPos;

layout(location = 0) out vec4 outGbuf0;
layout(location = 1) out vec4 outGbuf1;
layout(location = 2) out vec3 outGbuf2;
layout(location = 3) out vec2 outVelocity;

float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec2 octEncode(vec3 n) {
    n /= (abs(n.x) + abs(n.y) + abs(n.z) + 1e-6);
    if (n.z < 0.0) {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return n.xy * 0.5 + 0.5;
}

void main() {
    vec3 N = normalize(inWorldNormal);
    float timeOfDay = uFrame.weatherParams.x;
    float rainWetness = clamp(uFrame.weatherParams.y, 0.0, 1.0);
    float nightFactor = clamp(1.0 - smoothstep(5.5, 8.0, timeOfDay) + smoothstep(17.0, 19.5, timeOfDay), 0.0, 1.0);

    mediump vec3 baseAlbedo = clamp(inTintHeight.rgb * 0.42, vec3(0.04), vec3(0.55));
    mediump float metallic = 0.25;
    mediump float roughness = mix(0.45, 0.22, rainWetness);
    mediump vec3 emissive = vec3(0.0);

    // Distant procedural skyline lit window grid & rooftop aviation beacons
    if (abs(N.y) < 0.5) {
        vec2 winGrid = floor(vec2(inUv.x * 16.0, inUv.y * 28.0) + inOctantDistrict.xy * 3.0);
        vec2 winLocal = fract(vec2(inUv.x * 16.0, inUv.y * 28.0));
        float pane = step(0.18, winLocal.x) * step(winLocal.x, 0.82) * step(0.22, winLocal.y) * step(winLocal.y, 0.78);
        float lit = step(0.46, hash12(winGrid));
        mediump vec3 winCol = mix(vec3(1.0, 0.76, 0.44), vec3(0.24, 0.84, 1.0), step(0.55, hash12(winGrid + 19.3)));
        emissive = winCol * pane * lit * nightFactor * inOctantDistrict.w * 1.85;

        // Horizontal skyline neon crown band near roof ridge
        float crown = smoothstep(0.90, 0.96, inUv.y) * (1.0 - smoothstep(0.96, 0.99, inUv.y));
        emissive += inTintHeight.rgb * crown * nightFactor * inOctantDistrict.w * 2.6;
    } else if (N.y > 0.7) {
        // Pulsing red rooftop aviation beacon for tall skyline districts
        float pulse = 0.5 + 0.5 * sin(uFrame.cameraPosTime.w * 3.1 + inOctantDistrict.x);
        float beacon = smoothstep(0.14, 0.04, length(inUv - vec2(0.5, 0.5)));
        emissive = vec3(1.0, 0.16, 0.12) * beacon * (0.4 + 0.6 * pulse) * step(35.0, inTintHeight.w) * 4.0;
    }

    // Phase 10 (Q98:A): Distance- & altitude-aware horizon aerial perspective continuity into sky_lut.comp
    float camDist = length(inWorldPos - uFrame.cameraPosTime.xyz);
    float distT = clamp((camDist - 140.0) / 420.0, 0.0, 1.0);
    float baseMist = 1.0 - clamp(inWorldPos.y / 32.0, 0.0, 1.0);
    float horizonFade = clamp(distT * (0.45 + 0.35 * baseMist + 0.20 * rainWetness), 0.0, 0.85);
    mediump vec3 mistAlbedo = mix(vec3(0.10, 0.14, 0.22), vec3(0.32, 0.38, 0.46), 1.0 - nightFactor);
    baseAlbedo = mix(baseAlbedo, mistAlbedo, horizonFade * 0.65);
    emissive *= mix(1.0, 0.42, horizonFade);

    vec2 currNdc = inCurrClipPos.xy / max(inCurrClipPos.w, 1e-5);
    vec2 prevNdc = inPrevClipPos.xy / max(inPrevClipPos.w, 1e-5);
    vec2 velocityUv = (currNdc - prevNdc) * 0.5;

    outGbuf0 = vec4(baseAlbedo, metallic);
    outGbuf1 = vec4(octEncode(N), roughness, 0.0);
    outGbuf2 = clamp(emissive, vec3(0.0), vec3(12.0));
    outVelocity = velocityUv;
}
