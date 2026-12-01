#version 460

const float PI = 3.14159265359;
const int MAX_CITY_LIGHTS = 32;

struct CityLight {
    vec4 posRadius;      // xyz=worldPos, w=radius
    vec4 colorIntensity; // rgb=linearColor, w=luminousIntensity
};

layout(set = 0, binding = 0) uniform FrameUniforms {
    mat4 viewProj;
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 cameraPosTime;      // xyz=cameraPos, w=elapsedSeconds
    vec4 sunDirIntensity;    // xyz=sunDir, w=sunIlluminance
    vec4 weatherParams;      // x=timeOfDay(0..24), y=rainWetness(0..1), z=fogDensity, w=exposureEv
    vec4 screenParams;       // x=width, y=height, z=drsScale, w=hdrOutputMode(0=sRGB,1=PQ_HDR10)
    vec4 jitterParams;
    uint activeLightCount;
    uint qualityFlags;
    uint frameIndex;
    uint pad0;
} uFrame;

layout(set = 0, binding = 1) uniform LightBuffer {
    CityLight lights[MAX_CITY_LIGHTS];
} uLights;

// TBDR on-chip tile memory subpass inputs (zero DRAM round-trip on Adreno GMEM)
layout(input_attachment_index = 0, set = 1, binding = 0) uniform subpassInput inGbuf0;
layout(input_attachment_index = 1, set = 1, binding = 1) uniform subpassInput inGbuf1;
layout(input_attachment_index = 2, set = 1, binding = 2) uniform subpassInput inGbuf2;
layout(input_attachment_index = 3, set = 1, binding = 3) uniform subpassInput inDepth;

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

// Physical Rayleigh + Mie atmospheric sky approximation
vec3 evaluatePhysicalSky(vec3 rayDir, vec3 sunDir, float rainWetness, float time) {
    float cosTheta = dot(rayDir, sunDir);
    float sunElevation = clamp(sunDir.y, -0.25, 1.0);
    float dayAmount = smoothstep(-0.08, 0.25, sunElevation);
    float twilight = exp(-pow((sunElevation - 0.04) * 6.5, 2.0));

    vec3 zenithDay = vec3(0.11, 0.30, 0.72);
    vec3 horizonDay = vec3(0.58, 0.74, 0.92);
    vec3 twilightHorizon = vec3(0.98, 0.40, 0.18);
    vec3 zenithNight = vec3(0.012, 0.022, 0.055);
    vec3 horizonNight = vec3(0.055, 0.075, 0.13);

    vec3 zenith = mix(zenithNight, zenithDay, dayAmount);
    vec3 horizon = mix(horizonNight, horizonDay, dayAmount);
    horizon = mix(horizon, twilightHorizon, twilight * 0.78);

    // Overcast rain cloud desaturation
    vec3 overcastColor = mix(vec3(0.05, 0.06, 0.08), vec3(0.36, 0.40, 0.46), dayAmount);
    zenith = mix(zenith, overcastColor * 0.75, rainWetness * 0.70);
    horizon = mix(horizon, overcastColor, rainWetness * 0.65);

    float elev = clamp(rayDir.y, 0.0, 1.0);
    float rayleighCurve = pow(1.0 - elev, 3.2);
    vec3 sky = mix(zenith, horizon, rayleighCurve);

    // Henyey-Greenstein Mie forward scattering
    float g = 0.78;
    float g2 = g * g;
    float miePhase = (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * g * cosTheta, 0.001), 1.5));
    vec3 sunTint = mix(vec3(1.0, 0.45, 0.20), vec3(1.0, 0.96, 0.88), smoothstep(0.0, 0.35, sunElevation));
    sky += sunTint * miePhase * (0.28 + 0.75 * twilight) * dayAmount * (1.0 - rainWetness * 0.75);

    // Solar disk
    float sunDisk = smoothstep(0.99945, 0.99985, cosTheta) * dayAmount * (1.0 - rainWetness * 0.9);
    sky += sunTint * sunDisk * 28.0;

    // Subtle procedural high-altitude cloud band
    if (rayDir.y > 0.02) {
        vec2 cloudUv = rayDir.xz / (rayDir.y + 0.18) * 1.4 + vec2(time * 0.008, -time * 0.005);
        float c1 = sin(cloudUv.x * 2.1 + sin(cloudUv.y * 1.7)) * 0.5 + 0.5;
        float c2 = cos(cloudUv.y * 3.3 - cos(cloudUv.x * 2.7)) * 0.5 + 0.5;
        float cloud = smoothstep(0.52 - 0.25 * rainWetness, 0.88, c1 * c2);
        vec3 cloudLit = mix(vec3(0.06, 0.08, 0.12), mix(vec3(0.82, 0.85, 0.90), twilightHorizon * 1.2, twilight), dayAmount);
        sky = mix(sky, cloudLit, cloud * (0.35 + 0.45 * rainWetness) * smoothstep(0.02, 0.25, rayDir.y));
    }

    // Night urban light pollution glow near horizon
    sky += vec3(0.08, 0.11, 0.17) * pow(1.0 - elev, 5.0) * (1.0 - dayAmount);

    return max(sky, vec3(0.0));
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

    // Multi-scattering energy compensation approximation (Fdez-Aguera)
    vec3 energyComp = 1.0 + F0 * (roughness * 0.45);
    vec3 specular = (D * Vis) * F * energyComp;
    vec3 kD = (vec3(1.0) - F) * (1.0 - metallic);
    vec3 diffuse = kD * albedo / PI;

    vec3 result = (diffuse + specular) * NdotL;

    // Clear-Coat 2nd specular lobe (car paint / curtain glass / wet road film)
    if (shadingModel == 1 || shadingModel == 3) {
        float ccStrength = (shadingModel == 1) ? 0.9 : clamp(uFrame.weatherParams.y, 0.0, 1.0);
        float ccAlpha = 0.015;
        float Dcc = distributionGGX(NdotH, ccAlpha);
        float Viscc = geometrySmithGGX(NdotV, NdotL, ccAlpha);
        float Fcc = 0.04 + 0.96 * pow(1.0 - VdotH, 5.0);
        result += vec3(Dcc * Viscc * Fcc * ccStrength) * NdotL;
    }

    // Subsurface wrap lighting for foliage / organic shaders
    if (shadingModel == 2) {
        float wrap = clamp((dot(N, L) + 0.45) / 1.45, 0.0, 1.0);
        float backScatter = pow(clamp(dot(V, -L), 0.0, 1.0), 3.0) * 0.35;
        result += albedo * (wrap * 0.22 + backScatter) / PI;
    }

    return result;
}

// AgX filmic tone mapping (preserves high-saturation neon signs without hue skew)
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

// ST.2084 PQ EOTF inverse for Android HDR10 swapchains (1000-nit mastering reference)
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
    float depth = subpassLoad(inDepth).r;
    vec3 camPos = uFrame.cameraPosTime.xyz;
    float time = uFrame.cameraPosTime.w;
    vec3 sunDir = normalize(uFrame.sunDirIntensity.xyz);
    float sunIlluminance = uFrame.sunDirIntensity.w;
    float rainWetness = clamp(uFrame.weatherParams.y, 0.0, 1.0);
    float fogDensity = max(uFrame.weatherParams.z, 0.0);
    float exposureEv = uFrame.weatherParams.w;

    // Reconstruct world-space view ray from NDC
    vec2 ndc = inUv * 2.0 - 1.0;
    vec4 farWorld = uFrame.invViewProj * vec4(ndc, 0.0001, 1.0);
    vec3 rayDir = normalize(farWorld.xyz / farWorld.w - camPos);

    vec3 linearRadiance = vec3(0.0);

    // Reverse-Z: depth == 0.0 means sky background
    if (depth <= 1e-6) {
        linearRadiance = evaluatePhysicalSky(rayDir, sunDir, rainWetness, time);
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
        vec3 V = toCam / max(dist, 1e-5);

        // 1. Direct Sun / Moon lighting
        float dayAmount = smoothstep(-0.08, 0.25, sunDir.y);
        vec3 sunColor = mix(vec3(0.32, 0.44, 0.72),
                            mix(vec3(1.0, 0.52, 0.24), vec3(1.0, 0.96, 0.90), smoothstep(0.02, 0.35, sunDir.y)),
                            dayAmount);
        vec3 directLightDir = (sunDir.y > -0.05) ? sunDir : normalize(vec3(-sunDir.x, max(-sunDir.y, 0.25), -sunDir.z));
        float effectiveSunPower = mix(0.35, sunIlluminance * (1.0 - rainWetness * 0.65), dayAmount);
        linearRadiance += evaluateBRDF(N, V, directLightDir, albedo, metallic, roughness, shadingModel)
                          * sunColor * effectiveSunPower;

        // 2. Dynamic Urban Point Lights (Neon Signs, Sodium Streetlamps, Vehicle Headlights)
        uint count = min(uFrame.activeLightCount, uint(MAX_CITY_LIGHTS));
        for (uint i = 0u; i < count; ++i) {
            vec3 lPos = uLights.lights[i].posRadius.xyz;
            float radius = max(uLights.lights[i].posRadius.w, 0.5);
            vec3 lVec = lPos - worldPos;
            float d2 = dot(lVec, lVec);
            if (d2 < radius * radius) {
                float d = sqrt(d2);
                vec3 L = lVec / max(d, 1e-4);
                float falloff = clamp(1.0 - pow(d / radius, 4.0), 0.0, 1.0);
                float atten = (falloff * falloff) / (d2 + 1.0);
                vec3 lightRad = uLights.lights[i].colorIntensity.rgb * uLights.lights[i].colorIntensity.w * atten;
                linearRadiance += evaluateBRDF(N, V, L, albedo, metallic, roughness, shadingModel) * lightRad;
            }
        }

        // 3. Hemisphere Sky IBL + Hybrid Reflection Approximation (Wet Puddles & ClearCoat)
        vec3 R = reflect(-V, N);
        vec3 skyDiffuse = evaluatePhysicalSky(normalize(vec3(N.x, max(N.y, 0.15), N.z)), sunDir, rainWetness, time);
        vec3 skySpec = evaluatePhysicalSky(vec3(R.x, max(R.y, 0.02), R.z), sunDir, rainWetness, time);
        vec3 F0 = mix(vec3(0.04), albedo, metallic);
        vec3 Fenv = F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(clamp(1.0 - max(dot(N, V), 0.0), 0.0, 1.0), 5.0);

        // Ground bounce & urban neon ambient bounce
        vec3 groundBounce = mix(vec3(0.04, 0.05, 0.07), vec3(0.14, 0.13, 0.12), dayAmount);
        vec3 hemiIrradiance = mix(groundBounce, skyDiffuse * 0.55, N.y * 0.5 + 0.5);
        // Subtle crevice AO near street intersections / underpasses
        float heightAo = clamp(0.45 + 0.55 * smoothstep(0.0, 6.0, worldPos.y), 0.45, 1.0);
        linearRadiance += (1.0 - Fenv) * (1.0 - metallic) * albedo * hemiIrradiance * heightAo;
        linearRadiance += Fenv * skySpec * (1.0 - roughness * 0.72) * (0.45 + 0.55 * rainWetness);

        // 4. HDR Emissive (windows, neon billboards, headlights)
        linearRadiance += g2;

        // 5. Height + Distance Exponential Volumetric Fog with Mie Halo
        vec3 fogColor = evaluatePhysicalSky(normalize(vec3(rayDir.x, 0.08, rayDir.z)), sunDir, rainWetness, time);
        float heightFalloff = exp(-max(worldPos.y, 0.0) * 0.025);
        float fogAmount = 1.0 - exp(-dist * fogDensity * (0.65 + 0.55 * heightFalloff));
        fogAmount = clamp(fogAmount, 0.0, 0.94);
        linearRadiance = mix(linearRadiance, fogColor, fogAmount);
    }

    // Physical EV exposure scaling
    float exposure = exp2(-exposureEv + 1.0);
    vec3 exposed = linearRadiance * exposure;

    if (uFrame.screenParams.w > 0.5) {
        // HDR10 ST.2084 PQ path (preserves highlights up to 1600 nits for POCO F7 AMOLED)
        vec3 mapped = agxToneMap(exposed * 0.55) * 1400.0;
        outColor = vec4(linearToPQ(mapped), 1.0);
    } else {
        // Standard sRGB path (AgX tone-mapped linear -> hardware sRGB swapchain)
        vec3 ldr = agxToneMap(exposed);
        outColor = vec4(ldr, 1.0);
    }
}
