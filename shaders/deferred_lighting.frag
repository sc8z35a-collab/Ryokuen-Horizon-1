#version 460

const float PI = 3.14159265359;
const int MAX_CITY_LIGHTS = 32;
const int NUM_CSM_CASCADES = 4;

struct CityLight {
    vec4 posRadius;       // xyz=worldPos, w=radius
    vec4 colorIntensity;  // rgb=linearColor, w=luminousIntensity
    vec4 spotDirCosAngle; // xyz=normalized light emission dir, w=cos(outerHalfAngle) or <=-1.0 for isotropic (Q86:A)
};

layout(set = 0, binding = 0) uniform FrameUniforms {
    mat4 viewProj;
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 cameraPosTime;      // xyz=cameraPos, w=elapsedSeconds
    vec4 sunDirIntensity;    // xyz=sunDir, w=sunIlluminance
    vec4 weatherParams;      // x=timeOfDay(0..24), y=rainWetness(0..1), z=fogDensity, w=exposureEv
    vec4 screenParams;        // x=width, y=height, z=drsScale, w=hdrOutputMode(0=sRGB,1=PQ_HDR10)
    vec4 jitterParams;
    vec4 audioReactiveParams; // x=rainImpact, y=lowFreqRumble, z=engineHarmonic, w=thermalFogFloor
    uint activeLightCount;
    uint qualityFlags;
    uint frameIndex;
    uint lightningFlashBits; // IEEE-754 float bits of safeLightningFlash [0..1] (zero-UBO expansion, Q112:A)
} uFrame;

layout(set = 0, binding = 1) uniform LightBuffer {
    CityLight lights[MAX_CITY_LIGHTS];
} uLights;

layout(set = 0, binding = 2) uniform CsmUniforms {
    mat4 cascadeViewProj[NUM_CSM_CASCADES];
    vec4 cascadeSplits;   // x,y,z,w = far view-space distance of cascades 0..3
    vec4 shadowSettings;  // x=texelSize, y=normalBias, z=enableCsm(0/1), w=contactShadowStrength
} uCsm;

layout(set = 0, binding = 3) uniform sampler2DArrayShadow uCsmShadowMap;
layout(set = 0, binding = 5) uniform sampler2D uSkyViewLut;

// TBDR on-chip tile memory subpass inputs (zero DRAM round-trip on Adreno GMEM)
layout(input_attachment_index = 0, set = 1, binding = 0) uniform subpassInput inGbuf0;
layout(input_attachment_index = 1, set = 1, binding = 1) uniform subpassInput inGbuf1;
layout(input_attachment_index = 2, set = 1, binding = 2) uniform subpassInput inGbuf2;
layout(input_attachment_index = 3, set = 1, binding = 3) uniform subpassInput inDepth;

layout(location = 0) in vec2 inUv;
layout(location = 0) out vec4 outColor;

const vec2 kPoissonDisk[8] = vec2[8](
    vec2(-0.613392,  0.617481),
    vec2( 0.170019, -0.040254),
    vec2(-0.299417,  0.791925),
    vec2( 0.645680,  0.493210),
    vec2(-0.651784,  0.717887),
    vec2( 0.421003,  0.027070),
    vec2(-0.817194, -0.271096),
    vec2( 0.777702, -0.453459)
);

float interleavedGradientNoise(vec2 pixel) {
    vec3 magic = vec3(0.06711056, 0.00583715, 52.9829189);
    return fract(magic.z * fract(dot(pixel, magic.xy)));
}

vec3 octDecode(vec2 f) {
    f = f * 2.0 - 1.0;
    vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    float t = clamp(-n.z, 0.0, 1.0);
    n.x += (n.x >= 0.0) ? -t : t;
    n.y += (n.y >= 0.0) ? -t : t;
    return normalize(n);
}

float sampleSingleCsmCascade(int cascadeIdx, vec3 worldPos, vec3 N, vec3 L, mat2 rot) {
    float slopeScale = clamp(1.0 - max(dot(N, L), 0.0), 0.1, 1.0);
    vec3 biasedPos = worldPos + N * (uCsm.shadowSettings.y * (1.0 + float(cascadeIdx) * 0.6) * slopeScale);
    vec4 lightClip = uCsm.cascadeViewProj[cascadeIdx] * vec4(biasedPos, 1.0);
    vec3 projCoords = lightClip.xyz / max(lightClip.w, 1e-5);
    vec2 shadowUv = projCoords.xy * 0.5 + 0.5;
    float compareDepth = projCoords.z;

    if (any(lessThan(shadowUv, vec2(0.002))) || any(greaterThan(shadowUv, vec2(0.998))) ||
        compareDepth <= 0.0 || compareDepth >= 1.0) {
        return 1.0;
    }

    float filterRadius = uCsm.shadowSettings.x * (1.35 + float(cascadeIdx) * 0.45);
    float shadowSum = 0.0;
    for (int i = 0; i < 8; ++i) {
        vec2 offset = (rot * kPoissonDisk[i]) * filterRadius;
        shadowSum += texture(uCsmShadowMap, vec4(shadowUv + offset, float(cascadeIdx), compareDepth));
    }
    return shadowSum * 0.125;
}

// 4-Cascade Stabilized PCF Soft Shadow with rotated Poisson kernel & seamless 15% border cascade blend (Q92:A)
float sampleCsmShadow(vec3 worldPos, vec3 N, vec3 L, float viewDist) {
    if (uCsm.shadowSettings.z < 0.5) {
        return 1.0;
    }

    int cascadeIdx = 3;
    float splitStart = uCsm.cascadeSplits.z;
    float splitEnd = uCsm.cascadeSplits.w;
    if (viewDist < uCsm.cascadeSplits.x) {
        cascadeIdx = 0;
        splitStart = 0.0;
        splitEnd = uCsm.cascadeSplits.x;
    } else if (viewDist < uCsm.cascadeSplits.y) {
        cascadeIdx = 1;
        splitStart = uCsm.cascadeSplits.x;
        splitEnd = uCsm.cascadeSplits.y;
    } else if (viewDist < uCsm.cascadeSplits.z) {
        cascadeIdx = 2;
        splitStart = uCsm.cascadeSplits.y;
        splitEnd = uCsm.cascadeSplits.z;
    }

    float ign = interleavedGradientNoise(gl_FragCoord.xy);
    float angle = ign * 2.0 * PI;
    float s = sin(angle);
    float c = cos(angle);
    mat2 rot = mat2(c, -s, s, c);

    float primaryShadow = sampleSingleCsmCascade(cascadeIdx, worldPos, N, L, rot);
    if (cascadeIdx < 3) {
        float range = max(splitEnd - splitStart, 1e-3);
        float blendStart = splitEnd - range * 0.15;
        if (viewDist > blendStart) {
            float blendT = smoothstep(blendStart, splitEnd, viewDist);
            float nextShadow = sampleSingleCsmCascade(cascadeIdx + 1, worldPos, N, L, rot);
            return mix(primaryShadow, nextShadow, blendT);
        }
    }
    return primaryShadow;
}

// Exact inverse of shaders/sky_lut.comp non-linear horizon-focused equirectangular projection (Q71:A)
vec2 skyDirToLutUv(vec3 dir) {
    vec3 d = normalize(dir);
    float azimuth = atan(d.z, d.x);
    if (azimuth < 0.0) {
        azimuth += 2.0 * PI;
    }
    float u = azimuth / (2.0 * PI);
    float elev = asin(clamp(d.y, -1.0, 1.0));
    float normElev = elev / (PI * 0.5);
    float vSigned = sign(normElev) * sqrt(abs(normElev));
    float v = clamp(vSigned * 0.5 + 0.5, 0.005, 0.995);
    return vec2(u, v);
}

vec3 sampleUnifiedSky(vec3 rayDir, vec3 sunDir, float rainWetness, bool includeDisk) {
    vec3 sky = textureLod(uSkyViewLut, skyDirToLutUv(rayDir), 0.0).rgb;
    if (includeDisk) {
        float cosTheta = dot(rayDir, sunDir);
        float sunElevation = clamp(sunDir.y, -0.25, 1.0);
        float dayAmount = smoothstep(-0.08, 0.25, sunElevation);
        vec3 sunTint = mix(vec3(1.0, 0.45, 0.20), vec3(1.0, 0.96, 0.88), smoothstep(0.0, 0.35, sunElevation));
        float sunDisk = smoothstep(0.99945, 0.99985, cosTheta) * dayAmount * (1.0 - rainWetness * 0.9);
        sky += sunTint * sunDisk * 28.0;
    }
    return clamp(sky, vec3(0.0), vec3(4096.0));
}

float distributionGGX(float NdotH, float alpha) {
    float a2 = alpha * alpha;
    float denom = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
    return a2 / max(PI * denom * denom, 1e-6);
}

float geometrySmithGGX(float NdotV, float NdotL, float alpha) {
    float a2 = alpha * alpha;
    float gv = NdotL * sqrt(NdotV * NdotV * (1.0 - a2) + a2);
    float gl = NdotV * sqrt(NdotL * NdotL * (1.0 - a2) + a2);
    return 0.5 / max(gv + gl, 1e-6);
}

vec3 fresnelSchlick(float cosTheta, vec3 F0) {
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

vec3 evaluateBRDF(vec3 N, vec3 V, vec3 L, vec3 albedo, float metallic, float roughness, int shadingModel) {
    vec3 H = normalize(V + L);
    float NdotL = max(dot(N, L), 0.0);
    float NdotV = max(dot(N, V), 1e-4);
    float NdotH = max(dot(N, H), 0.0);
    float VdotH = max(dot(V, H), 0.0);

    vec3 F0 = mix(vec3(0.04), albedo, metallic);
    float alpha = max(roughness * roughness, 0.002);

    float D = distributionGGX(NdotH, alpha);
    float Vis = geometrySmithGGX(NdotV, NdotL, alpha);
    vec3 F = fresnelSchlick(VdotH, F0);

    vec3 energyComp = 1.0 + F0 * (roughness * 0.45);
    vec3 specular = (D * Vis) * F * energyComp;
    vec3 kD = (vec3(1.0) - F) * (1.0 - metallic);
    vec3 diffuse = kD * albedo / PI;

    vec3 result = (diffuse + specular) * NdotL;

    if (shadingModel == 1 || shadingModel == 3) {
        float ccStrength = (shadingModel == 1) ? 0.9 : clamp(uFrame.weatherParams.y, 0.0, 1.0);
        float ccAlpha = 0.015;
        float Dcc = distributionGGX(NdotH, ccAlpha);
        float Viscc = geometrySmithGGX(NdotV, NdotL, ccAlpha);
        float Fcc = 0.04 + 0.96 * pow(1.0 - VdotH, 5.0);
        result += vec3(Dcc * Viscc * Fcc * ccStrength) * NdotL;
    }

    if (shadingModel == 2) {
        float wrap = clamp((dot(N, L) + 0.45) / 1.45, 0.0, 1.0);
        float backScatter = pow(clamp(dot(V, -L), 0.0, 1.0), 3.0) * 0.35;
        result += albedo * (wrap * 0.22 + backScatter) / PI;
    }

    return result;
}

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

bool isInsideUnderpassShelter(vec3 worldPos) {
    return (abs(worldPos.z + 55.0) < 9.5) && (worldPos.y < 10.5);
}

float computeUnderpassDryShelter(vec3 worldPos) {
    if (worldPos.y >= 10.5) {
        return 0.0;
    }
    return 1.0 - smoothstep(8.2, 10.2, abs(worldPos.z + 55.0));
}

// 3-Layer Depth-Occluded & Underpass-Masked World-Aligned Parallax Rain Sheets (Phase 10 / Q98:A)
float evaluateDepthOccludedParallaxRain(vec3 camPos, vec3 rayDir, float sceneDist, float time, float rainWetness) {
    if (rainWetness < 0.20) return 0.0;
    if (isInsideUnderpassShelter(camPos) && rayDir.y > 0.15) return 0.0;

    float azimuth = atan(rayDir.z, rayDir.x) / (2.0 * PI) + 0.5;
    float elev = rayDir.y;
    const float kLayerDists[3] = float[3](3.8, 9.5, 17.5);
    const float kScaleX[3] = float[3](140.0, 230.0, 340.0);
    const float kSpeedY[3] = float[3](4.2, 5.8, 7.4);
    const float kWeights[3] = float[3](0.10, 0.065, 0.04);

    float streakSum = 0.0;
    for (int layer = 0; layer < 3; ++layer) {
        if (sceneDist < kLayerDists[layer]) {
            continue;
        }
        vec3 samplePos = camPos + rayDir * kLayerDists[layer];
        if (isInsideUnderpassShelter(samplePos)) {
            continue;
        }
        vec2 p = vec2(azimuth * kScaleX[layer] + elev * 4.5, elev * 9.0 + time * kSpeedY[layer]);
        float colId = floor(p.x);
        float colPhase = fract(sin(colId * 127.1 + float(layer) * 31.7) * 43758.5453);
        float localX = abs(fract(p.x) - 0.5);
        float localY = fract(p.y + colPhase * 7.0);
        float drop = smoothstep(0.075, 0.0, localX) *
                     smoothstep(0.0, 0.22, localY) *
                     smoothstep(0.76, 0.22, localY);
        float depthFade = smoothstep(kLayerDists[layer], kLayerDists[layer] + 2.2, sceneDist);
        streakSum += drop * kWeights[layer] * depthFade;
    }
    return streakSum * smoothstep(0.20, 0.90, rainWetness);
}

// Dynamic vehicle wet-road rear tire spray plumes illuminated by crimson taillights (Phase 10 / Q98:A)
vec3 evaluateVehicleTireSpray(vec3 worldPos, float sceneDist, float time, float rainWetness, uint lightCount) {
    if (rainWetness < 0.20 || sceneDist > 55.0 || worldPos.y < -0.1 || worldPos.y > 2.4) {
        return vec3(0.0);
    }
    vec3 sprayGlow = vec3(0.0);
    for (uint i = 0u; i < lightCount; ++i) {
        vec4 spotParam = uLights.lights[i].spotDirCosAngle;
        vec4 colInt = uLights.lights[i].colorIntensity;
        // Identify directional vehicle crimson taillights (cosOuter ~= 0.57, red-dominant)
        if (spotParam.w > 0.20 && spotParam.w < 0.85 && colInt.r > colInt.g * 3.0) {
            vec3 rearDir = normalize(vec3(spotParam.x, 0.0, spotParam.z) + vec3(1e-5, 0.0, 0.0));
            vec3 rel = worldPos - uLights.lights[i].posRadius.xyz;
            float along = dot(rel, rearDir);
            if (along > 0.15 && along < 4.8) {
                vec3 lateralVec = rel - rearDir * along;
                float latDist = length(lateralVec.xz);
                float plumeRad = mix(0.75, 1.55, along / 4.8);
                if (latDist < plumeRad) {
                    float heightMask = smoothstep(1.65, 0.05, worldPos.y);
                    float alongFade = smoothstep(0.15, 0.9, along) * smoothstep(4.8, 1.2, along);
                    float radialFade = 1.0 - smoothstep(0.0, plumeRad, latDist);
                    float swirl = 0.65 + 0.35 * sin(along * 6.5 - time * 14.0 + latDist * 9.0);
                    float density = heightMask * alongFade * radialFade * swirl * smoothstep(0.20, 0.95, rainWetness);
                    sprayGlow += (colInt.rgb * 0.45 + vec3(0.18, 0.22, 0.28)) * density * 0.32;
                }
            }
        }
    }
    return clamp(sprayGlow, vec3(0.0), vec3(2.5));
}

void main() {
    float depth = subpassLoad(inDepth).r;
    vec3 camPos = uFrame.cameraPosTime.xyz;
    float time = uFrame.cameraPosTime.w;
    vec3 sunDir = normalize(uFrame.sunDirIntensity.xyz);
    float sunIlluminance = uFrame.sunDirIntensity.w;
    float rainWetness = clamp(uFrame.weatherParams.y, 0.0, 1.0);
    float fogDensity = max(uFrame.weatherParams.z, 0.0);
    float exposureEv = uFrame.weatherParams.w;
    float rawFlash = uintBitsToFloat(uFrame.lightningFlashBits);
    float lightningFlash = (isnan(rawFlash) || isinf(rawFlash)) ? 0.0 : clamp(rawFlash, 0.0, 1.5);

    vec2 ndc = inUv * 2.0 - 1.0;
    vec4 farWorld = uFrame.invViewProj * vec4(ndc, 0.0001, 1.0);
    vec3 rayDir = normalize(farWorld.xyz / farWorld.w - camPos);

    vec3 linearRadiance = vec3(0.0);
    float sceneDist = 1000.0;
    vec3 rainTint = vec3(0.68, 0.78, 0.92) + vec3(0.45, 0.56, 0.78) * lightningFlash;

    if (depth <= 1e-6) {
        linearRadiance = sampleUnifiedSky(rayDir, sunDir, rainWetness, true);
    } else {
        vec4 g0 = subpassLoad(inGbuf0);
        vec4 g1 = subpassLoad(inGbuf1);
        vec3 g2 = subpassLoad(inGbuf2).rgb;

        vec3 albedo = g0.rgb;
        float metallic = g0.a;
        vec3 N = octDecode(g1.rg);
        float roughness = clamp(g1.b, 0.04, 1.0);
        int shadingModel = int(round(g1.a * 3.0));

        vec4 worldH = uFrame.invViewProj * vec4(ndc, depth, 1.0);
        vec3 worldPos = worldH.xyz / worldH.w;
        vec3 toCam = camPos - worldPos;
        float dist = length(toCam);
        sceneDist = dist;
        vec3 V = toCam / max(dist, 1e-5);

        // 1. Direct Sun / Moon with 4-Cascade Stabilized PCF Soft Shadows
        float dayAmount = smoothstep(-0.08, 0.25, sunDir.y);
        vec3 sunColor = mix(vec3(0.32, 0.44, 0.72),
                            mix(vec3(1.0, 0.52, 0.24), vec3(1.0, 0.96, 0.90), smoothstep(0.02, 0.35, sunDir.y)),
                            dayAmount);
        vec3 directLightDir = (sunDir.y > -0.05) ? sunDir : normalize(vec3(-sunDir.x, max(-sunDir.y, 0.25), -sunDir.z));
        float shadowFactor = sampleCsmShadow(worldPos, N, directLightDir, dist);
        float effectiveSunPower = mix(0.38, sunIlluminance * (1.0 - rainWetness * 0.62), dayAmount);
        linearRadiance += evaluateBRDF(N, V, directLightDir, albedo, metallic, roughness, shadingModel)
                          * sunColor * effectiveSunPower * shadowFactor;

        // 2. Dynamic Urban Lights + Directional Vehicle Headlight/Taillight Spot Cones (Q86:A)
        uint count = min(uFrame.activeLightCount, uint(MAX_CITY_LIGHTS));
        vec3 neonBounceGI = vec3(0.0);
        for (uint i = 0u; i < count; ++i) {
            vec3 lPos = uLights.lights[i].posRadius.xyz;
            float radius = max(uLights.lights[i].posRadius.w, 0.5);
            vec3 lVec = lPos - worldPos;
            float d2 = dot(lVec, lVec);
            if (d2 < radius * radius) {
                float d = sqrt(d2);
                vec3 L = lVec / max(d, 1e-4);
                float spotFactor = 1.0;
                vec4 spotParam = uLights.lights[i].spotDirCosAngle;
                if (spotParam.w > -0.99) {
                    float cosOuter = clamp(spotParam.w, -0.95, 0.995);
                    float cosInner = min(cosOuter + (1.0 - cosOuter) * 0.35, 0.999);
                    float cosTheta = dot(-L, normalize(spotParam.xyz));
                    spotFactor = smoothstep(cosOuter, cosInner, cosTheta);
                }
                if (spotFactor > 0.001) {
                    float falloff = clamp(1.0 - pow(d / radius, 4.0), 0.0, 1.0);
                    float atten = ((falloff * falloff) / (d2 + 1.0)) * spotFactor;
                    vec3 lightRad = uLights.lights[i].colorIntensity.rgb * uLights.lights[i].colorIntensity.w * atten;
                    linearRadiance += evaluateBRDF(N, V, L, albedo, metallic, roughness, shadingModel) * lightRad;
                    // Indirect urban neon color bleed (cascaded probe approximation)
                    neonBounceGI += lightRad * 0.14;
                }
            }
        }
        rainTint = clamp(vec3(0.62, 0.72, 0.86) + neonBounceGI * 0.35 + vec3(0.42, 0.52, 0.72) * lightningFlash,
                         vec3(0.2), vec3(2.8));

        // 3. Hemisphere Sky LUT IBL + Wet Surface Mirror Reflection + Crevice AO
        vec3 R = reflect(-V, N);
        vec3 skyDiffuse = sampleUnifiedSky(normalize(vec3(N.x, max(N.y, 0.15), N.z)), sunDir, rainWetness, false);
        vec3 skySpec = sampleUnifiedSky(vec3(R.x, max(R.y, 0.02), R.z), sunDir, rainWetness, false);
        vec3 F0 = mix(vec3(0.04), albedo, metallic);
        vec3 Fenv = F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(clamp(1.0 - max(dot(N, V), 0.0), 0.0, 1.0), 5.0);

        vec3 groundBounce = mix(vec3(0.04, 0.05, 0.07), vec3(0.14, 0.13, 0.12), dayAmount) + neonBounceGI;
        vec3 hemiIrradiance = mix(groundBounce, skyDiffuse * 0.55, N.y * 0.5 + 0.5);
        // Underpass & street-level crevice occlusion
        float underpassShelter = computeUnderpassDryShelter(worldPos);
        float underpassShade = mix(1.0, 0.42, underpassShelter);
        float heightAo = clamp(0.45 + 0.55 * smoothstep(0.0, 6.0, worldPos.y), 0.45, 1.0) * underpassShade;
        linearRadiance += (1.0 - Fenv) * (1.0 - metallic) * albedo * hemiIrradiance * heightAo;
        linearRadiance += Fenv * skySpec * (1.0 - roughness * 0.72) * (0.45 + 0.55 * rainWetness * (1.0 - underpassShelter * 0.85));

        // 3b. Phase 13 Storm Lightning Zenith Irradiance & Wet Specular Sheen (zero-UBO expansion, Q112:A)
        if (lightningFlash > 0.005) {
            float skyExpose = clamp(1.0 - underpassShelter * 0.85, 0.15, 1.0);
            vec3 flashTint = vec3(0.72, 0.86, 1.15);
            float upVis = clamp(N.y * 0.5 + 0.5, 0.15, 1.0);
            vec3 zenithDir = normalize(vec3(0.08, 0.99, -0.10));
            vec3 flashDiff = (1.0 - Fenv) * (1.0 - metallic) * albedo * flashTint * (lightningFlash * 0.58 * upVis * skyExpose * heightAo);
            vec3 flashSpec = evaluateBRDF(N, V, zenithDir, albedo, metallic, max(roughness, 0.08), shadingModel)
                             * flashTint * (lightningFlash * (0.45 + 0.75 * rainWetness * (1.0 - underpassShelter)) * skyExpose);
            linearRadiance += clamp(flashDiff + flashSpec, vec3(0.0), vec3(12.0));
        }

        // 4. HDR Emissive (3D Interior Mapping windows, neon billboards, headlights) + Wet-Road Tire Spray (Q98:A)
        linearRadiance += g2;
        linearRadiance += evaluateVehicleTireSpray(worldPos, dist, time, rainWetness, count);

        // 5. Horizon-Matched Aerial Perspective (smooth continuity from 3D Froxel Fog into distant HLOD & Sky LUT, Q98:A)
        vec3 horizonDir = normalize(vec3(rayDir.x, clamp(rayDir.y, 0.015, 0.22), rayDir.z));
        vec3 fogColor = sampleUnifiedSky(horizonDir, sunDir, rainWetness, false);
        float heightFalloff = exp(-max(worldPos.y, 0.0) * 0.025);
        if ((uFrame.qualityFlags & 0x100u) != 0u) {
            // 0..180m is integrated physically by 3D Froxel Fog; blend distant skyline (>150m) cleanly into sky LUT horizon
            float farDist = max(dist - 150.0, 0.0);
            float farAerial = clamp(1.0 - exp(-farDist * max(fogDensity, 0.0025) * 0.62 * (0.65 + 0.55 * heightFalloff)), 0.0, 0.90);
            linearRadiance = mix(linearRadiance, fogColor, farAerial);
        } else {
            float fogAmount = 1.0 - exp(-dist * fogDensity * (0.65 + 0.55 * heightFalloff));
            fogAmount = clamp(fogAmount, 0.0, 0.95);
            linearRadiance = mix(linearRadiance, fogColor, fogAmount);
        }
    }

    // 6. Depth-Occluded & Underpass-Masked Parallax Rain modulated by lock-free audio rain-impact energy (Q98:A)
    float audioRainGain = 1.0 + clamp(uFrame.audioReactiveParams.x, 0.0, 1.0) * 0.45;
    float rainGlow = evaluateDepthOccludedParallaxRain(camPos, rayDir, sceneDist, time, rainWetness) * audioRainGain;
    linearRadiance += rainTint * rainGlow;

    // When Phase 3 Render Graph HDR Post pipeline is active (bit 0x100u), emit linear HDR radiance
    // into RGBA16F for Hi-Z/GTAO/SSR/SGSR2/Bloom/AutoExposure/PostAgX processing.
    if ((uFrame.qualityFlags & 0x100u) != 0u) {
        outColor = vec4(clamp(linearRadiance, vec3(0.0), vec3(4096.0)), 1.0);
        return;
    }

    float exposure = exp2(-exposureEv + 1.0);
    vec3 exposed = linearRadiance * exposure;

    if (uFrame.screenParams.w > 0.5) {
        vec3 mapped = agxToneMap(exposed * 0.55) * 1400.0;
        outColor = vec4(linearToPQ(mapped), 1.0);
    } else {
        outColor = vec4(agxToneMap(exposed), 1.0);
    }
}
