#version 460

layout(set = 0, binding = 0) uniform FrameUniforms {
    mat4 viewProj;
    mat4 invViewProj;
    mat4 prevViewProj;
    vec4 cameraPosTime;      // xyz=cameraPos, w=elapsedSeconds
    vec4 sunDirIntensity;    // xyz=sunDir, w=sunIlluminance
    vec4 weatherParams;      // x=timeOfDay(0..24), y=rainWetness(0..1), z=fogDensity, w=exposureEv
    vec4 screenParams;        // x=width, y=height, z=drsScale, w=hdrOutputMode
    vec4 jitterParams;
    vec4 audioReactiveParams; // x=rainImpact, y=lowFreqRumble, z=engineHarmonic, w=thermalFogFloor
    uint activeLightCount;
    uint qualityFlags;
    uint frameIndex;
    uint pad0;
} uFrame;

// Live GPU-uploaded 3-mip KTX2 ASTC 4x4 UNORM (or RGBA8 fallback) wet-asphalt detail texture (Phase 10 / Q99:A)
layout(set = 0, binding = 7) uniform sampler2D uAsphaltDetailTex;

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inWorldNormal;
layout(location = 2) in vec2 inUv;
layout(location = 3) in vec4 inBaseColor;
layout(location = 4) in vec4 inMaterialParams; // x=metallic, y=roughness, z=shadingModel, w=emissiveIntensity
layout(location = 5) in vec4 inCurrClipPos;
layout(location = 6) in vec4 inPrevClipPos;

// Compact TBDR G-Buffer + R16G16_SFLOAT Full-Object Motion Vector target
layout(location = 0) out vec4 outGbuf0;     // RGB: Albedo, A: Metallic
layout(location = 1) out vec4 outGbuf1;     // RG: Octahedral World Normal (10b+10b), B: Roughness (10b), A: ShadingModel (2b)
layout(location = 2) out vec3 outGbuf2;     // RGB: HDR Emissive / Interior Mapping Radiance (B10G11R11_UFLOAT)
layout(location = 3) out vec2 outVelocity;  // RG: Screen-space UV velocity (currUv - prevUv, R16G16_SFLOAT)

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

// Tile-local Analytical 3D Interior Mapping (zero extra geometry or DRAM bandwidth)
// Raycasts inside a unit room box [0..1]^3 behind each building window pane.
vec3 evaluateInteriorMapping(vec2 localUv, vec3 viewDirWorld, vec3 faceNormal, float roomSeed, float nightFactor) {
    vec3 up = vec3(0.0, 1.0, 0.0);
    vec3 tangent = normalize(cross(up, faceNormal));
    vec3 bitangent = cross(faceNormal, tangent);

    // Transform incoming view ray into room-local coordinates (Z points inward)
    vec3 rayDir = vec3(
        dot(viewDirWorld, tangent),
        dot(viewDirWorld, bitangent),
        -dot(viewDirWorld, faceNormal)
    );
    rayDir.z = max(rayDir.z, 0.05);

    // Room entry point on front window plane (z = 0), room depth = 1.15 units
    vec3 rayOrigin = vec3(localUv, 0.0);
    vec3 roomMax = vec3(1.0, 1.0, 1.15);

    vec3 invDir = 1.0 / (rayDir + vec3(1e-5));
    vec3 tMaxSide = (step(vec3(0.0), rayDir) * roomMax - rayOrigin) * invDir;
    float tHit = min(min(tMaxSide.x, tMaxSide.y), tMaxSide.z);
    vec3 hitPos = rayOrigin + rayDir * tHit;

    // Identify surface hit: ceiling, floor, back wall, or side walls
    bool hitCeiling = (abs(hitPos.y - 1.0) < 0.015);
    bool hitFloor   = (abs(hitPos.y) < 0.015);
    bool hitBack    = (abs(hitPos.z - roomMax.z) < 0.015);

    vec3 warmTone = vec3(1.0, 0.76, 0.44);
    vec3 officeTone = vec3(0.76, 0.89, 1.0);
    vec3 neonAccent = vec3(0.20, 0.90, 1.0);
    vec3 lampColor = mix(warmTone, officeTone, step(0.45, fract(roomSeed * 13.7)));
    if (fract(roomSeed * 29.3) > 0.88) {
        lampColor = mix(lampColor, neonAccent, 0.55);
    }

    vec3 wallAlbedo = mix(vec3(0.32, 0.30, 0.28), vec3(0.24, 0.27, 0.31), fract(roomSeed * 5.3));
    float roomGlow = 0.12 + 0.88 * nightFactor * step(0.38, roomSeed);

    vec3 interior = wallAlbedo * 0.35;
    if (hitCeiling) {
        // Recessed ceiling fluorescent / pendant fixture in center of room
        float lampMask = smoothstep(0.32, 0.14, length(hitPos.xz - vec2(0.5, 0.55)));
        interior = mix(wallAlbedo * 0.45, lampColor * 4.8, lampMask);
    } else if (hitFloor) {
        // Wood / office tile pattern + subtle desk shadow
        float tile = step(0.5, fract(hitPos.x * 4.0)) * 0.08;
        interior = (wallAlbedo * 0.40 + tile) * (0.65 + 0.35 * (1.0 - hitPos.z / roomMax.z));
    } else if (hitBack) {
        // Back wall silhouette (shelving / monitor glow / framed picture)
        float deskBand = step(hitPos.y, 0.36);
        float monitorGlow = step(0.35, hitPos.x) * step(hitPos.x, 0.65) * step(0.38, hitPos.y) * step(hitPos.y, 0.62);
        interior = mix(wallAlbedo * 0.55, wallAlbedo * 0.22, deskBand);
        interior += vec3(0.35, 0.68, 1.0) * monitorGlow * 1.4 * step(0.60, fract(roomSeed * 19.1));
    } else {
        // Side wall depth gradient
        interior = wallAlbedo * mix(0.62, 0.30, hitPos.z / roomMax.z);
    }

    // Venetian blinds / curtain occlusion on upper window band
    float blindHeight = 0.68 + 0.25 * fract(roomSeed * 11.3);
    float blindMask = step(blindHeight, localUv.y) * (0.55 + 0.45 * sin(localUv.y * 95.0));
    interior = mix(interior, wallAlbedo * 0.18, clamp(blindMask * 0.7, 0.0, 0.85));

    return interior * lampColor * roomGlow * (0.75 + 2.1 * fract(roomSeed * 7.3));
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
    vec3 viewDir = normalize(inWorldPos - uFrame.cameraPosTime.xyz);

    vec3 emissive = albedo * emissiveIntensity;

    // -----------------------------------------------------------------
    // Shading Model 0: Concrete Architecture + 3D Interior Mapping Windows
    // -----------------------------------------------------------------
    if (shadingModel == 0) {
        float verticalWall = 1.0 - abs(N.y);
        if (verticalWall > 0.65 && emissiveIntensity < 0.05) {
            vec2 wallCoord = abs(N.x) > abs(N.z) ? inWorldPos.zy : inWorldPos.xy;
            vec2 cell = floor(wallCoord / vec2(2.8, 3.6));
            vec2 local = fract(wallCoord / vec2(2.8, 3.6));

            float macroDirt = fbm(wallCoord * 0.08);
            float grain = valueNoise(wallCoord * 6.5);
            albedo *= mix(0.84, 1.08, grain) * mix(0.76, 1.02, macroDirt);

            bool isWindow = (inWorldPos.y > 4.2) &&
                            (local.x > 0.14 && local.x < 0.86) &&
                            (local.y > 0.20 && local.y < 0.82);
            if (isWindow) {
                float roomSeed = hash12(cell + floor(inWorldPos.xz * 0.05));
                vec2 winUv = (local - vec2(0.14, 0.20)) / vec2(0.72, 0.62);
                albedo = vec3(0.04, 0.06, 0.08);
                metallic = 0.12;
                roughness = mix(0.05, 0.12, rainWetness);
                emissive += evaluateInteriorMapping(winUv, viewDir, N, roomSeed, nightFactor);
            } else {
                // Rain streak darkening on vertical concrete walls
                float streak = valueNoise(vec2(wallCoord.x * 2.2, wallCoord.y * 0.18));
                albedo *= mix(1.0, mix(0.68, 0.84, streak), rainWetness * 0.7);
                roughness = mix(roughness, 0.28, rainWetness * 0.6);

                // Phase 5 Procedural Neon Holographic Commercial Signage (lower-mid street facades, Q64:A)
                if (inWorldPos.y > 4.6 && inWorldPos.y < 16.5) {
                    vec2 signCell = floor(wallCoord / vec2(7.5, 5.2));
                    vec2 signUv = fract(wallCoord / vec2(7.5, 5.2));
                    float signSeed = hash12(signCell + floor(inWorldPos.xz * 0.02));
                    bool hasSign = (signSeed > 0.76) &&
                                   (signUv.x > 0.12 && signUv.x < 0.88) &&
                                   (signUv.y > 0.24 && signUv.y < 0.76);
                    if (hasSign) {
                        float border = step(signUv.x, 0.16) + step(0.84, signUv.x) +
                                       step(signUv.y, 0.29) + step(0.71, signUv.y);
                        float glyphBar = step(0.45, valueNoise(vec2(signUv.x * 16.0, signUv.y * 8.0) + signCell));
                        float scanline = 0.78 + 0.22 * sin(signUv.y * 72.0 + time * 4.5);
                        vec3 cyanSign = vec3(0.08, 0.90, 1.0);
                        vec3 amberSign = vec3(1.0, 0.46, 0.12);
                        vec3 magentaSign = vec3(1.0, 0.16, 0.58);
                        vec3 signCol = (signSeed > 0.91) ? magentaSign : ((signSeed > 0.84) ? amberSign : cyanSign);
                        float glowMask = clamp(border * 0.9 + glyphBar * 0.65, 0.0, 1.0) * scanline;
                        albedo = vec3(0.03, 0.04, 0.06);
                        roughness = 0.10;
                        emissive += signCol * glowMask * (0.45 + 2.8 * nightFactor);
                    }
                }
            }
        } else if (N.y > 0.7 && emissiveIntensity < 0.05) {
            float n = fbm(inWorldPos.xz * 0.35);
            albedo *= mix(0.80, 1.05, n);
            float puddle = smoothstep(0.56, 0.72, n) * rainWetness;
            albedo *= mix(1.0, 0.48, puddle);
            roughness = mix(roughness, 0.05, puddle);
        }
    }
    // -----------------------------------------------------------------
    // Shading Model 1: ClearCoat Car Paint & High-Rise 3D Curtain Glass
    // -----------------------------------------------------------------
    else if (shadingModel == 1) {
        if (abs(N.y) < 0.5 && inWorldPos.y > 6.0) {
            vec2 wallCoord = abs(N.x) > abs(N.z) ? inWorldPos.zy : inWorldPos.xy;
            vec2 cell = floor(wallCoord / vec2(2.4, 3.8));
            vec2 mullion = fract(wallCoord / vec2(2.4, 3.8));
            float frame = step(mullion.x, 0.05) + step(0.95, mullion.x) + step(mullion.y, 0.07) + step(0.93, mullion.y);
            if (frame > 0.5) {
                albedo = vec3(0.10, 0.11, 0.13);
                metallic = 0.88;
                roughness = 0.30;
            } else {
                float r = hash12(cell);
                roughness = mix(0.04, 0.09, r);
                vec2 paneUv = (mullion - vec2(0.05, 0.07)) / vec2(0.90, 0.86);
                emissive += evaluateInteriorMapping(paneUv, viewDir, N, r, nightFactor) * 0.85;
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
        vec3 astcSample = texture(uAsphaltDetailTex, p * 0.22).rgb;
        float astcLuma = clamp(dot(astcSample, vec3(0.299, 0.587, 0.114)) * 5.2, 0.72, 1.24);
        float aggregate = valueNoise(p * 18.0);
        float wear = fbm(p * 0.14);
        albedo *= mix(0.86, 1.12, aggregate) * mix(0.82, 1.06, wear) * mix(1.0, astcLuma, 0.55);
        albedo = mix(albedo, astcSample * 1.15, 0.18);

        float nx = valueNoise(p * 16.0 + vec2(0.15, 0.0)) - valueNoise(p * 16.0 - vec2(0.15, 0.0));
        float nz = valueNoise(p * 16.0 + vec2(0.0, 0.15)) - valueNoise(p * 16.0 - vec2(0.0, 0.15));

        // Phase 13 (Q112:A): Concrete highway underpass dry-shelter mask matching rain occlusion & acoustic zone
        float underpassDry = (inWorldPos.y < 10.5)
            ? (1.0 - smoothstep(8.2, 10.2, abs(inWorldPos.z + 55.0)))
            : 0.0;
        float surfaceWetness = rainWetness * (1.0 - underpassDry * 0.92);

        float puddleHeight = fbm(p * 0.09 + vec2(4.2, -2.7));
        float puddleMask = smoothstep(0.62 - 0.32 * surfaceWetness, 0.72 - 0.25 * surfaceWetness, puddleHeight)
                           * surfaceWetness * (1.0 - underpassDry);

        // Phase 5 Urban Street Micro-Details: lane markings, zebra crosswalks & cast-iron manhole covers (Q64:A)
        vec2 roadLocal = mod(p + vec2(150.0), vec2(300.0)) - vec2(150.0);
        float nearMainX = abs(roadLocal.x);
        float nearMainZ = abs(roadLocal.y);
        float centerDashZ = step(nearMainX, 0.14) * step(0.45, fract(p.y * 0.18)) * step(18.0, nearMainZ);
        float centerDashX = step(nearMainZ, 0.14) * step(0.45, fract(p.x * 0.18)) * step(18.0, nearMainX);
        float edgeLineZ = step(abs(nearMainX - 7.8), 0.11) * step(18.0, nearMainZ);
        float edgeLineX = step(abs(nearMainZ - 7.8), 0.11) * step(18.0, nearMainX);

        float crossZ = step(abs(nearMainZ - 15.5), 1.9) * step(nearMainX, 7.6) * step(0.45, fract(p.x * 0.95));
        float crossX = step(abs(nearMainX - 15.5), 1.9) * step(nearMainZ, 7.6) * step(0.45, fract(p.y * 0.95));
        float paintMask = clamp(centerDashZ + centerDashX + edgeLineZ + edgeLineX + crossZ + crossX, 0.0, 1.0);
        vec3 paintColor = ((centerDashZ + centerDashX) > 0.5) ? vec3(0.82, 0.64, 0.14) : vec3(0.76, 0.78, 0.80);
        float paintWear = mix(0.65, 1.0, aggregate);
        albedo = mix(albedo, paintColor * paintWear, paintMask * 0.82);

        // Cast-iron drainage manhole covers along boulevard curbs
        vec2 manholeGrid = floor(p / 22.0);
        vec2 manholeLocal = fract(p / 22.0) * 22.0 - vec2(11.0);
        float manholeDist = length(manholeLocal);
        float manholeMask = (1.0 - smoothstep(0.46, 0.52, manholeDist)) * step(0.62, hash12(manholeGrid));
        if (manholeMask > 0.05) {
            float ridge = 0.5 + 0.5 * sin(manholeDist * 42.0);
            albedo = mix(albedo, vec3(0.14, 0.15, 0.17) * (0.8 + 0.25 * ridge), manholeMask);
            metallic = mix(metallic, 0.80, manholeMask);
            roughness = mix(roughness, mix(0.34, 0.16, surfaceWetness), manholeMask);
        }

        float dampFactor = mix(1.0, 0.52, surfaceWetness * 0.75);
        albedo *= mix(dampFactor, 0.36, puddleMask);

        float audioRainBoost = 1.0 + clamp(uFrame.audioReactiveParams.x, 0.0, 1.0) * 0.65;
        float audioRumble = clamp(uFrame.audioReactiveParams.y, 0.0, 1.0);
        vec2 rippleCell = floor(p * (2.6 + audioRumble * 0.45));
        vec2 rippleLocal = fract(p * (2.6 + audioRumble * 0.45)) - 0.5;
        float phase = fract(time * (1.35 + audioRainBoost * 0.25) + hash12(rippleCell));
        float dist = length(rippleLocal);
        float ring = sin((dist - phase * 0.45) * 48.0) * exp(-dist * 8.0) * (1.0 - phase) * surfaceWetness * audioRainBoost;
        vec2 rippleGrad = normalize(rippleLocal + vec2(1e-4)) * ring * (0.065 + audioRumble * 0.025) * puddleMask * (1.0 - underpassDry);

        vec3 perturbed = normalize(N + vec3(nx * 0.16 * (1.0 - puddleMask) + rippleGrad.x,
                                            0.0,
                                            nz * 0.16 * (1.0 - puddleMask) + rippleGrad.y));
        N = perturbed;
        roughness = mix(mix(roughness, 0.26, surfaceWetness * 0.65), 0.04, puddleMask);
    }

    // Subtle lock-free audio-reactive neon micro-pulsation driven by engine/urban low-frequency energy
    // Clamped well below FP16 max (65504) to prevent Inf/NaN propagation into mediump post passes
    float neonPulse = 1.0 + clamp(uFrame.audioReactiveParams.z, 0.0, 1.0) * 0.08 * sin(time * 24.0 + inWorldPos.x * 0.3);
    emissive = clamp(emissive * neonPulse, vec3(0.0), vec3(24.0));

    // Unjittered UV-space motion vector (currUv - prevUv) for SGSR 2.0 & TAAU
    vec2 currNdc = inCurrClipPos.xy / max(inCurrClipPos.w, 1e-5);
    vec2 prevNdc = inPrevClipPos.xy / max(inPrevClipPos.w, 1e-5);
    vec2 velocityUv = (currNdc - prevNdc) * 0.5;

    outGbuf0 = vec4(clamp(albedo, 0.0, 1.0), metallic);
    outGbuf1 = vec4(octEncode(N), roughness, float(shadingModel) / 3.0);
    outGbuf2 = emissive;
    outVelocity = velocityUv;
}
