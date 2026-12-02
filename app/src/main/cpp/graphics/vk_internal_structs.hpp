#pragma once

#include <cstdint>

namespace ryokuen::graphics {

struct alignas(16) CullUniformsGpu {
    float frustumPlanes[6][4];
    float cameraPosLodBias[4];
    uint32_t clusterCount;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};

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
    float resolutionParams[4];
    float gtaoSettings[4];
};
static_assert(sizeof(GtaoUniformsGpu) <= 256U, "GtaoUniformsGpu must fit within kComputeSlotStride");

struct alignas(16) FroxelUniformsGpu {
    float invViewProj[16];
    float cameraPosNear[4];
    float sunDirDensity[4];
    float weatherParams[4];
    uint32_t gridDimsLights[4];
};

struct alignas(16) SsrUniformsGpu {
    float viewProj[16];
    float invViewProj[16];
    float cameraPosFrame[4];
    float resRoughness[4];
};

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
};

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

struct ClusterBoundsGpu {
    float sphereCenterRadius[4];
    uint32_t indexCount;
    uint32_t firstIndex;
    int32_t vertexOffset;
    uint32_t lodMaxDistancePacked;
};

} // namespace ryokuen::graphics
