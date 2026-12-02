#pragma once

#include <cstdint>

namespace ryokuen::graphics {

struct alignas(16) CullUniformsGpu {
    float frustumPlanes[6][4];
    float prevViewProj[16];
    float cameraPosLodBias[4];
    float prevDrsHalfUvBounds[4]; // xy=prevHalfUvScale, zw=prevHalfUvMax (Q91:A)
    float hizParams[4];           // xy=prevHalfRenderSize, z=maxHiZMip, w=enableOcclusion(0/1) (Q91:A)
    uint32_t clusterCount;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};
static_assert(sizeof(CullUniformsGpu) == 224U, "CullUniformsGpu must match gpu_cull.comp");
static_assert(sizeof(CullUniformsGpu) <= 512U, "CullUniformsGpu must fit within kComputeSlotStride");

struct alignas(16) SkyLutUniformsGpu {
    float sunDirTurbidity[4];
    float weatherParams[4];
    uint32_t lutSize[2];
    uint32_t pad0[2];
};

struct alignas(16) GtaoUniformsGpu {
    float view[16];
    float proj[16];
    float invProj[16];
    float resolutionParams[4];     // xy=halfRenderSize, zw=invHalfRenderSize
    float gtaoSettings[4];
    float drsUvBounds[4];          // xy=fullUvScale, zw=fullUvMax (Q84:A zero-realloc DRS)
    float sunDirViewAndContact[4]; // xyz=view-space sunDir, w=contactShadowStrength (Q92:A)
};
static_assert(sizeof(GtaoUniformsGpu) == 256U, "GtaoUniformsGpu must match gtao_halfres.comp");
static_assert(sizeof(GtaoUniformsGpu) <= 512U, "GtaoUniformsGpu must fit within kComputeSlotStride");

struct alignas(16) FroxelUniformsGpu {
    float invViewProj[16];
    float prevViewProj[16];    // Q97:A previous froxel-update VP for 3D temporal reprojection
    float cameraPosNear[4];
    float sunDirDensity[4];
    float weatherParams[4];
    float temporalParams[4];   // x=blendAlpha(0.15..1.0), y=prevFogNear, z=prevFogMaxDist, w=enableTemporal(0/1)
    uint32_t gridDimsLights[4];
    uint32_t shadowFlags[4];   // x=enableCsmGodRays(0/1), y=frameIndex, z=bit_cast<u32>(lightningFlash), w=reserved (Q78:A, Q112:A)
};
static_assert(sizeof(FroxelUniformsGpu) == 224U, "FroxelUniformsGpu must match volumetric_fog.comp");
static_assert(sizeof(FroxelUniformsGpu) <= 512U, "FroxelUniformsGpu must fit within kComputeSlotStride");

struct alignas(16) SsrUniformsGpu {
    float viewProj[16];
    float invViewProj[16];
    float cameraPosFrame[4];
    float resRoughness[4];
    float drsFullUvBounds[4]; // xy=fullUvScale, zw=fullUvMax (Q84:A)
    float drsHalfUvBounds[4]; // xy=halfUvScale, zw=halfUvMax (Q84:A)
    float hizParams[4];       // x=maxHiZMip, y=halfAllocW, z=halfAllocH, w=maxTraceDist (Q102:A)
    uint32_t stepParams[4];   // x=dynamicMaxSteps [4..32] from RenderGraphSchedule::ssrMaxSteps, yzw=reserved (Q107:A)
};
static_assert(sizeof(SsrUniformsGpu) == 224U, "SsrUniformsGpu must match ssr_stochastic.comp");
static_assert(sizeof(SsrUniformsGpu) <= 512U, "SsrUniformsGpu must fit within kComputeSlotStride");

struct alignas(16) Sgsr2UniformsGpu {
    uint32_t renderSize[2];
    uint32_t displaySize[2];
    float renderSizeRcp[2];
    float displaySizeRcp[2];
    float jitterOffset[2];
    float padBeforeMat[2];
    float clipToPrevClip[16];
    float preExposure;
    float cameraFovAngleHor;
    float cameraNear;
    float minLerpContribution;
    uint32_t sameCameraFrmNum;
    uint32_t reset;
    uint32_t padTail[2];
};

struct alignas(16) TaauUniformsGpu {
    uint32_t renderSize[2];
    uint32_t displaySize[2];
    float invRenderSize[2];
    float invDisplaySize[2];
    float blendAlpha;
    float varianceGamma;
    uint32_t resetHistory;
    uint32_t pad0;
};

struct SkinPushGpu {
    uint32_t vertexCount;
    uint32_t pedestrianCount;
    uint32_t bonesPerPedestrian;
    uint32_t totalOutputVertices;
};

struct HiZPushGpu {
    uint32_t dstWidth;
    uint32_t dstHeight;
    float invSrcW;
    float invSrcH;
    float maxSrcU;
    float maxSrcV;
    uint32_t isFirstMip; // 1 = depth_ -> mip0 (max/min), 0 = mip(N-1) -> mipN (Q91:A)
    uint32_t pad0;
};
static_assert(sizeof(HiZPushGpu) == 32U, "HiZPushGpu must match hiz_downsample.comp");

struct BloomPushGpu {
    uint32_t dstWidth;
    uint32_t dstHeight;
    float invSrcW;
    float invSrcH;
    float threshold;
    float knee;
    float filterRadius;
    uint32_t passMode;
};

struct HistPushGpu {
    uint32_t width;
    uint32_t height;
    float minLogLum;
    float invLogLumRange;
};

// Closed-loop GPU auto-exposure reduction push constants (Q79:A, 48B <= 128B)
struct ExposureReducePushGpu {
    float minLogLum;
    float logLumRange;
    float dtSeconds;
    float adaptUpSpeed;
    float adaptDownSpeed;
    float lowPercentile;
    float highPercentile;
    float keyValue;
    float minExposure;
    float maxExposure;
    float cpuFallbackExposure;
    uint32_t enableGpuAdaptation;
};
static_assert(sizeof(ExposureReducePushGpu) == 48U, "ExposureReducePushGpu must match auto_exposure_reduce.comp");

struct alignas(16) ExposureStateGpu {
    float adaptedExposure;
    float avgLuminance;
    float targetExposure;
    float pad0;
};
static_assert(sizeof(ExposureStateGpu) == 16U, "ExposureStateGpu must match std430 layout");

// 3x3 Joint-Bilateral + Temporal Variance-Clipped Reflection Denoiser push constants (Q80:A, Q84:A, Q96:A, 96B <= 128B)
struct ReflDenoisePushGpu {
    uint32_t width;
    uint32_t height;
    float invWidth;
    float invHeight;
    float cameraNear;
    float depthSigma;
    float normalPower;
    float roughnessSigma;
    float fullUvScale[2];
    float fullUvMax[2];
    float halfUvScale[2];
    float halfUvMax[2];
    float prevHalfUvScale[2];
    float prevHalfUvMax[2];
    float temporalAlpha;
    float varianceGamma;
    uint32_t resetHistory;
    float pad0;
};
static_assert(sizeof(ReflDenoisePushGpu) == 96U, "ReflDenoisePushGpu must match reflection_denoise.comp");

// Dynamic vehicle & 16-bone skinned pedestrian CSM shadow caster push constants (Q85:A, 80B <= 128B)
struct ShadowDynamicPushGpu {
    float lightViewProj[16];
    uint32_t useSkinnedVerts;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};
static_assert(sizeof(ShadowDynamicPushGpu) == 80U, "ShadowDynamicPushGpu must match shadow_csm_dynamic.vert");

struct ClusterBoundsGpu {
    float sphereCenterRadius[4];
    uint32_t indexCount;
    uint32_t firstIndex;
    int32_t vertexOffset;
    uint32_t lodMaxDistancePacked;
};

} // namespace ryokuen::graphics
