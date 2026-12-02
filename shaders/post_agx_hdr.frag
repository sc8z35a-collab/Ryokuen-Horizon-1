#version 460
precision highp float;
precision highp int;

// Phase 7 Render-Graph Final Post-Process Composite:
// Upscaled HDR Scene (SGSR2/TAAU) + Half-Res GTAO + 3x3 Joint-Bilateral Denoised Reflections (Energy-Conserving Fresnel)
// + Exact Inverse-Exponential 3D Froxel Volumetric God-Rays + Closed-Loop GPU Auto-Exposure
// + Dual-Kawase Bloom + Selective DoF + Diegetic Horizon-Log Visor Scanner + CAS + AgX + HDR10 PQ / sRGB.

layout(set = 0, binding = 0) uniform sampler2D uHdrScene;
layout(set = 0, binding = 1) uniform sampler2D uBloomTex;
layout(set = 0, binding = 2) uniform sampler2D uDepthTex;
layout(set = 0, binding = 3) uniform sampler2D uGtaoTex;
layout(set = 0, binding = 4) uniform sampler2D uReflectionTex;
layout(set = 0, binding = 5) uniform sampler3D uFroxelFogTex;
layout(set = 0, binding = 6) uniform sampler2D uGbuf1;
layout(std430, set = 0, binding = 7) readonly buffer ExposureStateBuffer {
    float adaptedExposure;
    float avgLuminance;
    float targetExposure;
    float pad0;
} uExposure;

layout(push_constant) uniform PostParams {
    vec2  invResolution;
    float exposureScale;
    float sharpness;       // CAS weight 0..1
    float bloomStrength;   // Physical bloom blend 0..0.35
    float dofFocusDepth;   // Reverse-Z focus plane (0 = DoF disabled)
    float dofAperture;     // Circle-of-confusion scale
    uint  hdrOutputMode;   // bit0 = HDR10 ST.2084 PQ, bits 8..23 = 16-bit rain lens phase (Q93:A)
    float maxNits;
    float gtaoStrength;    // 0..1
    float reflectionBlend; // 0..1
    float fogBlend;        // 0..1
    vec4  scannerParams;   // x=pulseIntensity(0..1), y=pulseRadiusNorm(0..1), zw=targetScreenUv(-1 if offscreen)
    vec4  fogRangeParams;  // x=cameraNear(0.12), y=fogNear(0.25), z=fogMaxDist(180.0), w=gpuAutoExposureBlend(0..1)
    vec4  cameraForward;   // xyz=worldCameraForward, w=rainLensStrength(0..0.65) (Q93:A)
    vec4  drsFullUvBounds; // xy=fullUvScale, zw=fullUvMax for uDepthTex & uGbuf1 (Q84:A)
    vec4  drsHalfUvBounds; // xy=halfUvScale, zw=halfUvMax for uGtaoTex & uReflectionTex (Q84:A)
} uPost;

layout(location = 0) in vec2 inUv;
layout(location = 0) out vec4 outColor;

vec3 octDecode(vec2 f) {
    f = f * 2.0 - 1.0;
    vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    float t = clamp(-n.z, 0.0, 1.0);
    n.x += (n.x >= 0.0) ? -t : t;
    n.y += (n.y >= 0.0) ? -t : t;
    return normalize(n);
}

float hash21(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

mediump vec3 agxToneMap(mediump vec3 color) {
    const mediump mat3 agxMat = mat3(
        0.84247906, 0.04232824, 0.04237565,
        0.07843360, 0.87846864, 0.07843360,
        0.07922374, 0.07916613, 0.87914297
    );
    const mediump mat3 agxInvMat = mat3(
        1.19687901, -0.05289685, -0.05297164,
        -0.09802088, 1.15190313, -0.09804345,
        -0.09902974, -0.09896118, 1.15107367
    );
    mediump vec3 v = max(agxMat * max(color, vec3(0.0)), vec3(1e-5));
    v = clamp((log2(v) + 12.47393) / (4.026069 + 12.47393), 0.0, 1.0);
    mediump vec3 x2 = v * v;
    mediump vec3 x4 = x2 * x2;
    mediump vec3 curve = 15.5 * x4 * x2 - 40.14 * x4 * v + 31.96 * x4 - 6.868 * x2 * v + 0.4298 * x2 + 0.1191 * v - 0.00232;
    return clamp(agxInvMat * curve, 0.0, 1.0);
}

vec3 linearToPQ(vec3 linearNit) {
    // Keep ST.2084 PQ encoding in highp FP32 to prevent dark-tone banding on HDR10+ AMOLED
    vec3 Y = clamp(linearNit / 10000.0, vec3(0.0), vec3(1.0));
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 Ym1 = pow(Y, vec3(m1));
    return pow((c1 + c2 * Ym1) / (1.0 + c3 * Ym1), vec3(m2));
}

mediump vec3 safeFiniteRgb(mediump vec3 v) {
    return (any(isnan(v)) || any(isinf(v))) ? vec3(0.0) : clamp(v, vec3(0.0), vec3(4096.0));
}

mediump vec4 safeFiniteRgba(mediump vec4 v) {
    return (any(isnan(v)) || any(isinf(v))) ? vec4(0.0) : clamp(v, vec4(0.0), vec4(4096.0, 4096.0, 4096.0, 1.0));
}

void main() {
    highp vec2 sampleUv = inUv;
    mediump float rainRimSpec = 0.0;
    mediump float rainLens = clamp(uPost.cameraForward.w, 0.0, 0.65);

    // Subtle perimeter-only raindrop lens micro-refraction (keeps center 50% visor crisp, Nominal tier only, Q93:A)
    if (rainLens > 0.005) {
        highp float radial = length((inUv - vec2(0.5)) * 2.0);
        mediump float rimMask = smoothstep(0.52, 0.96, radial) * rainLens;
        if (rimMask > 0.005) {
            highp float rainPhase = float((uPost.hdrOutputMode >> 8u) & 0xFFFFu) / 120.0;
            highp vec2 grid = vec2(18.0, 10.0);
            highp vec2 cellId = floor(inUv * grid);
            highp float seed = hash21(cellId);
            highp float slideY = fract(rainPhase * (0.09 + seed * 0.11) + seed);
            highp vec2 local = fract(inUv * grid) - vec2(0.5);
            local.y -= (slideY - 0.5) * 0.65;
            local.x += sin(rainPhase * 0.7 + seed * 19.0) * 0.12;
            highp float dropDist = length(local * vec2(1.0, 1.45));
            mediump float dropMask = smoothstep(0.24, 0.06, dropDist) * step(0.45, seed) * rimMask;
            sampleUv = clamp(inUv - local * dropMask * 0.0085, vec2(0.001), vec2(0.999));
            rainRimSpec = dropMask * smoothstep(0.18, 0.03, length(local - vec2(-0.05, -0.05))) * 0.18;
        }
    }

    mediump vec3 c = safeFiniteRgb(textureLod(uHdrScene, sampleUv, 0.0).rgb);
    mediump vec3 n = safeFiniteRgb(textureLod(uHdrScene, sampleUv + vec2(0.0, -uPost.invResolution.y), 0.0).rgb);
    mediump vec3 s = safeFiniteRgb(textureLod(uHdrScene, sampleUv + vec2(0.0, uPost.invResolution.y), 0.0).rgb);
    mediump vec3 e = safeFiniteRgb(textureLod(uHdrScene, sampleUv + vec2(uPost.invResolution.x, 0.0), 0.0).rgb);
    mediump vec3 w = safeFiniteRgb(textureLod(uHdrScene, sampleUv + vec2(-uPost.invResolution.x, 0.0), 0.0).rgb);

    // Contrast-adaptive sharpening (CAS) in selective FP16
    mediump vec3 minRGB = min(c, min(min(n, s), min(e, w)));
    mediump vec3 maxRGB = max(c, max(max(n, s), max(e, w)));
    mediump vec3 amp = clamp(min(minRGB, 2.0 - maxRGB) / max(maxRGB, vec3(1e-4)), 0.0, 1.0);
    mediump vec3 weight = -sqrt(amp) * mix(0.0, 0.125, clamp(uPost.sharpness, 0.0, 1.0));
    mediump vec3 scene = safeFiniteRgb((c + (n + s + e + w) * weight) / max(1.0 + 4.0 * weight, vec3(1e-4)));

    // Map full-screen display UV to active Zero-Reallocation DRS sub-rects for pre-upscale targets (Q84:A)
    highp vec2 fullSubUv = clamp(sampleUv * uPost.drsFullUvBounds.xy, vec2(0.0), uPost.drsFullUvBounds.zw);
    highp vec2 halfSubUv = clamp(sampleUv * uPost.drsHalfUvBounds.xy, vec2(0.0), uPost.drsHalfUvBounds.zw);

    // Keep Reverse-Z depth read in highp FP32
    highp float depth = textureLod(uDepthTex, fullSubUv, 0.0).r;
    if (depth > 1e-6) {
        // Phase 17 (Q134:A): Gate aliased compute target fetches behind >0.005 weights so thermally skipped
        // passes (whose physical VkDeviceMemory may be overwritten by earlier aliased stages) are never sampled.
        mediump float aoWeight = clamp(uPost.gtaoStrength, 0.0, 1.0);
        if (aoWeight > 0.005) {
            mediump vec2 aoContact = textureLod(uGtaoTex, halfSubUv, 0.0).rg;
            if (!any(isnan(aoContact)) && !any(isinf(aoContact))) {
                scene *= mix(1.0, clamp(aoContact.r, 0.25, 1.0), aoWeight);
                // Reverse-Z Screen-Space Contact Shadows packed in channel G (Q92:A)
                scene *= mix(1.0, clamp(aoContact.g, 0.35, 1.0), aoWeight);
            }
        }

        // Energy-conserving Fresnel composite of 3x3 denoised SSR/RT reflections (Q80:A, gated Q134:A)
        if (uPost.reflectionBlend > 0.005) {
            mediump vec4 refl = safeFiniteRgba(textureLod(uReflectionTex, halfSubUv, 0.0));
            if (refl.a > 0.005) {
                vec4 g1 = textureLod(uGbuf1, fullSubUv, 0.0);
                vec3 worldN = octDecode(g1.rg);
                mediump float roughness = clamp(g1.b, 0.0, 1.0);
                bool isClearCoat = (int(round(g1.a * 3.0)) == 1);
                vec3 viewDir = normalize(-uPost.cameraForward.xyz);
                mediump float nDotV = clamp(dot(worldN, viewDir), 0.05, 1.0);
                mediump float f0 = isClearCoat ? 0.08 : 0.04;
                mediump float oneMinusNv = 1.0 - nDotV;
                mediump float pow5 = oneMinusNv * oneMinusNv * oneMinusNv * oneMinusNv * oneMinusNv;
                mediump float fresnel = f0 + (max(1.0 - roughness, f0) - f0) * pow5;
                mediump float specWeight = clamp(refl.a * uPost.reflectionBlend * mix(0.28, 1.0, fresnel) * (1.0 - roughness * 0.75), 0.0, 0.85);
                scene = safeFiniteRgb(scene * (1.0 - specWeight * 0.55) + refl.rgb * specWeight);
            }
        }

        // Exact inverse-exponential Froxel Z coordinate matching volumetric_fog.comp (Q78:A, gated Q134:A)
        highp float camNear = max(uPost.fogRangeParams.x, 0.01);
        highp float linearDist = camNear / max(depth, 1e-5);
        mediump float fogWeight = clamp(uPost.fogBlend, 0.0, 1.0);
        if (fogWeight > 0.005) {
            highp float fogNear = max(uPost.fogRangeParams.y, 0.05);
            highp float fogMax = max(uPost.fogRangeParams.z, fogNear + 1.0);
            highp float sliceZ = clamp(log(clamp(linearDist, fogNear, fogMax) / fogNear) / log(fogMax / fogNear), 0.0, 1.0);
            mediump vec4 froxel = safeFiniteRgba(textureLod(uFroxelFogTex, vec3(sampleUv, sliceZ), 0.0));
            mediump vec3 fogged = scene * clamp(froxel.a, 0.15, 1.0) + max(froxel.rgb, vec3(0.0));
            scene = mix(scene, fogged, fogWeight);
        }

        // Diegetic "Horizon-Log" Cryptographic Visor Scanner (zero extra render passes, Q58:A)
        mediump float scanIntensity = clamp(uPost.scannerParams.x, 0.0, 1.0);
        if (scanIntensity > 0.005) {
            highp float linearDistNorm = clamp(linearDist / 48.0, 0.0, 1.0);
            highp float ringBand = smoothstep(0.06, 0.0, abs(linearDistNorm - uPost.scannerParams.y));
            highp float depthEdge = clamp((abs(dFdx(depth)) + abs(dFdy(depth))) * 180.0, 0.0, 1.0);
            mediump vec3 scanCyan = vec3(0.06, 0.92, 1.05);
            scene += scanCyan * (ringBand * 0.85 + depthEdge * 0.45) * scanIntensity;
        }
    }

    // Diegetic target relay reticle in visor space using exact dynamic surface aspect (large-screen & pre-rotation safe, Q67:A)
    if (uPost.scannerParams.x > 0.005 && uPost.scannerParams.z >= 0.0 && uPost.scannerParams.z <= 1.0) {
        highp float surfaceAspect = clamp(uPost.invResolution.y / max(uPost.invResolution.x, 1e-6), 0.35, 3.5);
        highp vec2 delta = (inUv - uPost.scannerParams.zw) * vec2(surfaceAspect, 1.0);
        highp float r = length(delta);
        mediump float reticle = smoothstep(0.006, 0.0, abs(r - 0.042)) * uPost.scannerParams.x;
        scene += vec3(1.15, 0.68, 0.14) * reticle;
    }

    // Context-driven shallow DoF (scanner focus or high-speed driving, Nominal tier only, readability-clamped, Q93:A)
    if (depth > 1e-6 && uPost.dofFocusDepth > 1e-4 && uPost.dofAperture > 1e-4) {
        highp float coc = clamp(abs(depth - uPost.dofFocusDepth) * uPost.dofAperture, 0.0, 2.2);
        if (coc > 0.18) {
            highp vec2 off = uPost.invResolution * coc;
            mediump vec3 blur = (scene
                        + safeFiniteRgb(textureLod(uHdrScene, clamp(sampleUv + vec2( off.x,  off.y), vec2(0.001), vec2(0.999)), 0.0).rgb)
                        + safeFiniteRgb(textureLod(uHdrScene, clamp(sampleUv + vec2(-off.x,  off.y), vec2(0.001), vec2(0.999)), 0.0).rgb)
                        + safeFiniteRgb(textureLod(uHdrScene, clamp(sampleUv + vec2( off.x, -off.y), vec2(0.001), vec2(0.999)), 0.0).rgb)
                        + safeFiniteRgb(textureLod(uHdrScene, clamp(sampleUv + vec2(-off.x, -off.y), vec2(0.001), vec2(0.999)), 0.0).rgb)) * 0.2;
            scene = mix(scene, blur, clamp(coc * 0.20, 0.0, 0.45));
        }
    }

    scene += vec3(0.75, 0.86, 1.0) * rainRimSpec;

    mediump vec3 combined = scene;
    mediump float bloomWeight = clamp(uPost.bloomStrength, 0.0, 0.35);
    if (bloomWeight > 0.005) {
        mediump vec3 bloom = safeFiniteRgb(textureLod(uBloomTex, sampleUv, 0.0).rgb);
        combined = mix(scene, bloom, bloomWeight);
    }

    // Closed-loop GPU auto-exposure SSBO with pre-clamp NaN/Inf firewall & safe CPU fallback (Q79:A, Q90:A, Phase 16 Q131:A)
    highp float safeCpuExposure = (isnan(uPost.exposureScale) || isinf(uPost.exposureScale))
        ? 1.0
        : clamp(uPost.exposureScale, 0.25, 4.0);
    highp float rawGpuExposure = uExposure.adaptedExposure;
    highp float gpuExposure = (isnan(rawGpuExposure) || isinf(rawGpuExposure))
        ? safeCpuExposure
        : clamp(rawGpuExposure, 0.25, 4.0);
    highp float effectiveExposure = mix(safeCpuExposure, gpuExposure, clamp(uPost.fogRangeParams.w, 0.0, 1.0));
    mediump vec3 exposed = safeFiniteRgb(combined * effectiveExposure);

    // Bit-depth-aware Triangular-PDF OLED dithering (8-bit sRGB: +/-1/255, 10-bit ST.2084 PQ: +/-1/1023, Q107:A)
    highp float framePhase = float((uPost.hdrOutputMode >> 8u) & 0xFFFFu);
    highp float phaseShift = fract(framePhase * 0.61803398875) * 64.0;
    highp vec2 ditherCoord0 = gl_FragCoord.xy + vec2(phaseShift, phaseShift * 0.73);
    highp vec2 ditherCoord1 = gl_FragCoord.xy + vec2(phaseShift * 0.73 + 17.0, phaseShift + 31.0);
    highp float ign0 = fract(52.9829189 * fract(dot(ditherCoord0, vec2(0.06711056, 0.00583715))));
    highp float ign1 = fract(52.9829189 * fract(dot(ditherCoord1, vec2(0.06711056, 0.00583715))));
    highp float triDither = ign0 - ign1; // Symmetric Triangular PDF in [-1, +1] with zero mean bias

    if ((uPost.hdrOutputMode & 1u) == 1u) {
        vec3 mapped = vec3(agxToneMap(exposed * 0.55)) * max(uPost.maxNits, 1000.0);
        vec3 pqOut = clamp(linearToPQ(mapped) + vec3(triDither * (1.0 / 1023.0)), vec3(0.0), vec3(1.0));
        outColor = vec4(pqOut, 1.0);
    } else {
        vec3 sdrOut = clamp(vec3(agxToneMap(exposed)) + vec3(triDither * (1.0 / 255.0)), vec3(0.0), vec3(1.0));
        outColor = vec4(sdrOut, 1.0);
    }
}
