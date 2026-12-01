#version 460

layout(set = 0, binding = 0) uniform FrameUniforms {
    mat4 viewProj;
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 cameraPosTime;      // xyz=cameraPos, w=elapsedSeconds
    vec4 sunDirIntensity;    // xyz=sunDir, w=sunIlluminance
    vec4 weatherParams;      // x=timeOfDay(0..24), y=rainWetness(0..1), z=fogDensity, w=exposureEv
    vec4 screenParams;       // x=width, y=height, z=drsScale, w=hdrOutputMode
    vec4 jitterParams;
    uint activeLightCount;
    uint qualityFlags;
    uint frameIndex;
    uint pad0;
} uFrame;

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inWorldNormal;
layout(location = 2) in vec2 inUv;
layout(location = 3) in vec4 inBaseColor;
layout(location = 4) in vec4 inMaterialParams; // x=metallic, y=roughness, z=shadingModel, w=emissiveIntensity
layout(location = 5) in vec4 inPrevClipPos;

// Compact TBDR G-Buffer (128-bit/px with D32_SFLOAT depth)
layout(location = 0) out vec4 outGbuf0; // RGB: Albedo, A: Metallic
layout(location = 1) out vec4 outGbuf1; // RG: Octahedral World Normal (10b+10b), B: Roughness (10b), A: ShadingModel (2b)
layout(location = 2) out vec3 outGbuf2; // RGB: HDR Emissive / Wetness Specular Hint (B10G11R11_UFLOAT)

float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

float valueNoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    float a = hash12(i);
    float b = hash12(i + vec2(1.0, 0.0));
    float c = hash12(i + vec2(0.0, 1.0));
    float d = hash12(i + vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

float fbm(vec2 p) {
    float v = 0.0;
    float a = 0.5;
    for (int i = 0; i < 4; ++i) {
        v += a * valueNoise(p);
        p = p * 2.03 + vec2(17.1, 31.7);
        a *= 0.5;
    }
    return v;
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
    vec3 albedo = inBaseColor.rgb;
    float metallic = clamp(inMaterialParams.x, 0.0, 1.0);
    float roughness = clamp(inMaterialParams.y, 0.04, 1.0);
    int shadingModel = int(round(clamp(inMaterialParams.z, 0.0, 3.0)));
    float emissiveIntensity = max(inMaterialParams.w, 0.0);

    float time = uFrame.cameraPosTime.w;
    float timeOfDay = uFrame.weatherParams.x;
    float rainWetness = clamp(uFrame.weatherParams.y, 0.0, 1.0);
    float nightFactor = clamp(1.0 - smoothstep(5.5, 8.0, timeOfDay) + smoothstep(17.0, 19.5, timeOfDay), 0.0, 1.0);

    vec3 emissive = albedo * emissiveIntensity;

    // -----------------------------------------------------------------
    // Shading Model 0: Concrete Architecture, Facades, Industrial Steel
    // -----------------------------------------------------------------
    if (shadingModel == 0) {
        float verticalWall = 1.0 - abs(N.y);
        if (verticalWall > 0.65 && emissiveIntensity < 0.05) {
            // World-space architectural window grid & concrete weathering
            vec2 wallCoord = abs(N.x) > abs(N.z) ? inWorldPos.zy : inWorldPos.xy;
            vec2 cell = floor(wallCoord / vec2(2.8, 3.6));
            vec2 local = fract(wallCoord / vec2(2.8, 3.6));

            float macroDirt = fbm(wallCoord * 0.08);
            float grain = valueNoise(wallCoord * 6.5);
            albedo *= mix(0.84, 1.08, grain) * mix(0.76, 1.02, macroDirt);

            // Structural facade window panes above ground floor
            bool isWindow = (inWorldPos.y > 4.2) &&
                            (local.x > 0.14 && local.x < 0.86) &&
                            (local.y > 0.20 && local.y < 0.82);
            if (isWindow) {
                float roomSeed = hash12(cell + floor(inWorldPos.xz * 0.05));
                // Interior room parallax tint + night lighting
                vec3 glassTint = mix(vec3(0.05, 0.08, 0.11), vec3(0.11, 0.14, 0.16), roomSeed);
                albedo = glassTint;
                metallic = 0.15;
                roughness = mix(0.06, 0.14, rainWetness);

                float litProb = step(0.48, roomSeed) * nightFactor;
                vec3 warmOrCool = mix(vec3(1.0, 0.74, 0.42), vec3(0.75, 0.88, 1.0), fract(roomSeed * 13.7));
                // Subtle interior blinds bands
                float blinds = smoothstep(0.25, 0.32, local.y);
                emissive += warmOrCool * litProb * (1.2 + 2.4 * fract(roomSeed * 7.3)) * blinds;
            } else {
                // Rain darkening on vertical concrete
                albedo *= mix(1.0, 0.72, rainWetness * 0.6);
                roughness = mix(roughness, 0.32, rainWetness * 0.55);
            }
        } else if (N.y > 0.7 && emissiveIntensity < 0.05) {
            // Rooftop concrete / tar gravel + puddle accumulation
            float n = fbm(inWorldPos.xz * 0.35);
            albedo *= mix(0.80, 1.05, n);
            float puddle = smoothstep(0.56, 0.72, n) * rainWetness;
            albedo *= mix(1.0, 0.48, puddle);
            roughness = mix(roughness, 0.05, puddle);
        }
    }
    // -----------------------------------------------------------------
    // Shading Model 1: ClearCoat Car Paint & High-Rise Curtain Glass
    // -----------------------------------------------------------------
    else if (shadingModel == 1) {
        if (abs(N.y) < 0.5 && inWorldPos.y > 6.0) {
            // High-rise glass curtain wall mullions
            vec2 wallCoord = abs(N.x) > abs(N.z) ? inWorldPos.zy : inWorldPos.xy;
            vec2 mullion = fract(wallCoord / vec2(2.2, 3.8));
            float frame = step(mullion.x, 0.05) + step(0.95, mullion.x) + step(mullion.y, 0.07) + step(0.93, mullion.y);
            if (frame > 0.5) {
                albedo = vec3(0.10, 0.11, 0.13);
                metallic = 0.88;
                roughness = 0.32;
            } else {
                vec2 floorId = floor(wallCoord / vec2(2.2, 3.8));
                float r = hash12(floorId);
                roughness = mix(0.05, 0.10, r);
                float officeGlow = step(0.55, r) * nightFactor;
                emissive += mix(vec3(0.85, 0.92, 1.0), vec3(1.0, 0.84, 0.58), fract(r * 9.1)) * officeGlow * 1.6;
            }
        }
    }
    // -----------------------------------------------------------------
    // Shading Model 2: Subsurface Foliage / Organic Detail
    // -----------------------------------------------------------------
    else if (shadingModel == 2) {
        float leafVar = fbm(inWorldPos.xz * 2.2 + inWorldPos.yy * 1.5);
        albedo *= mix(0.75, 1.25, leafVar);
        roughness = mix(0.55, 0.22, rainWetness);
    }
    // -----------------------------------------------------------------
    // Shading Model 3: Wet Asphalt Roads, Lane Markings & Puddle Ripples
    // -----------------------------------------------------------------
    else if (shadingModel == 3) {
        vec2 p = inWorldPos.xz;
        float aggregate = valueNoise(p * 18.0);
        float wear = fbm(p * 0.14);
        albedo *= mix(0.86, 1.12, aggregate) * mix(0.82, 1.06, wear);

        // Micro-normal perturbation for coarse asphalt grain
        float nx = valueNoise(p * 16.0 + vec2(0.15, 0.0)) - valueNoise(p * 16.0 - vec2(0.15, 0.0));
        float nz = valueNoise(p * 16.0 + vec2(0.0, 0.15)) - valueNoise(p * 16.0 - vec2(0.0, 0.15));

        // Puddle mask driven by world-space depressions & dynamic rainWetness
        float puddleHeight = fbm(p * 0.09 + vec2(4.2, -2.7));
        float puddleMask = smoothstep(0.62 - 0.32 * rainWetness, 0.72 - 0.25 * rainWetness, puddleHeight) * rainWetness;

        // Porous asphalt darkening when wet (physically lower diffuse reflectance)
        float dampFactor = mix(1.0, 0.52, rainWetness * 0.75);
        albedo *= mix(dampFactor, 0.36, puddleMask);

        // Raindrop concentric ripples inside puddles
        vec2 rippleCell = floor(p * 2.6);
        vec2 rippleLocal = fract(p * 2.6) - 0.5;
        float phase = fract(time * 1.35 + hash12(rippleCell));
        float dist = length(rippleLocal);
        float ring = sin((dist - phase * 0.45) * 48.0) * exp(-dist * 8.0) * (1.0 - phase) * rainWetness;
        vec2 rippleGrad = normalize(rippleLocal + vec2(1e-4)) * ring * 0.06 * puddleMask;

        vec3 perturbed = normalize(N + vec3(nx * 0.16 * (1.0 - puddleMask) + rippleGrad.x,
                                            0.0,
                                            nz * 0.16 * (1.0 - puddleMask) + rippleGrad.y));
        N = perturbed;
        roughness = mix(mix(roughness, 0.28, rainWetness * 0.65), 0.04, puddleMask);
    }

    // Clamp emissive to B10G11R11_UFLOAT safe positive range
    emissive = clamp(emissive, vec3(0.0), vec3(64.0));

    outGbuf0 = vec4(clamp(albedo, 0.0, 1.0), metallic);
    outGbuf1 = vec4(octEncode(N), roughness, float(shadingModel) / 3.0);
    outGbuf2 = emissive;
}
