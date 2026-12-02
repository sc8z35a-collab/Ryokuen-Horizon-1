#include "render_graph.hpp"

#include <algorithm>
#include <array>
#include <queue>
#include <unordered_set>

namespace ryokuen::graphics {

namespace {

// Vulkan 1.3 numeric constants (kept decoupled from vulkan.h for host-side DAG testing)
constexpr uint32_t kVkStageTopOfPipe = 0x00000001U;
constexpr uint32_t kVkStageDrawIndirect = 0x00000002U;
constexpr uint32_t kVkStageFragmentShader = 0x00000080U;
constexpr uint32_t kVkStageEarlyFragTests = 0x00000100U;
constexpr uint32_t kVkStageLateFragTests = 0x00000200U;
constexpr uint32_t kVkStageColorAttachmentOut = 0x00000400U;
constexpr uint32_t kVkStageComputeShader = 0x00000800U;
constexpr uint32_t kVkStageBottomOfPipe = 0x00002000U;

constexpr uint32_t kVkAccessIndirectRead = 0x00000001U;
constexpr uint32_t kVkAccessInputAttachmentRead = 0x00000010U;
constexpr uint32_t kVkAccessShaderRead = 0x00000020U;
constexpr uint32_t kVkAccessShaderWrite = 0x00000040U;
constexpr uint32_t kVkAccessColorWrite = 0x00000100U;
constexpr uint32_t kVkAccessDepthWrite = 0x00000400U;

constexpr uint32_t kVkLayoutUndefined = 0U;
constexpr uint32_t kVkLayoutGeneral = 1U;
constexpr uint32_t kVkLayoutColorAttachment = 2U;
constexpr uint32_t kVkLayoutDepthStencilAttachment = 3U;
constexpr uint32_t kVkLayoutDepthStencilReadOnly = 4U;
constexpr uint32_t kVkLayoutShaderReadOnly = 5U;
constexpr uint32_t kVkLayoutPresentSrcKhr = 1000001002U;

struct UsageBarrierInfo {
    uint32_t stageMask{kVkStageTopOfPipe};
    uint32_t accessMask{0U};
    uint32_t imageLayout{kVkLayoutUndefined};
};

UsageBarrierInfo usageToBarrierInfo(RgUsage usage, RgPassType passType, bool isDepth) noexcept {
    switch (usage) {
        case RgUsage::ColorWrite:
            return {kVkStageColorAttachmentOut, kVkAccessColorWrite, kVkLayoutColorAttachment};
        case RgUsage::DepthWrite:
            return {kVkStageEarlyFragTests | kVkStageLateFragTests, kVkAccessDepthWrite, kVkLayoutDepthStencilAttachment};
        case RgUsage::SubpassInputRead:
            return {kVkStageFragmentShader, kVkAccessInputAttachmentRead,
                    isDepth ? kVkLayoutDepthStencilReadOnly : kVkLayoutShaderReadOnly};
        case RgUsage::SampledRead:
            return {passType == RgPassType::Compute ? kVkStageComputeShader : kVkStageFragmentShader,
                    kVkAccessShaderRead,
                    isDepth ? kVkLayoutDepthStencilReadOnly : kVkLayoutShaderReadOnly};
        case RgUsage::StorageRead:
            return {passType == RgPassType::Compute ? kVkStageComputeShader : kVkStageFragmentShader,
                    kVkAccessShaderRead, kVkLayoutGeneral};
        case RgUsage::StorageWrite:
            return {kVkStageComputeShader, kVkAccessShaderWrite, kVkLayoutGeneral};
        case RgUsage::IndirectRead:
            return {kVkStageDrawIndirect, kVkAccessIndirectRead, kVkLayoutGeneral};
        case RgUsage::PresentSrc:
            return {kVkStageBottomOfPipe, 0U, kVkLayoutPresentSrcKhr};
        case RgUsage::Undefined:
        default:
            return {kVkStageTopOfPipe, 0U, kVkLayoutUndefined};
    }
}

uint64_t alignUp64(uint64_t value, uint64_t alignment) noexcept {
    if (alignment == 0ULL) return value;
    return (value + alignment - 1ULL) & ~(alignment - 1ULL);
}

} // namespace

RgResourceId RenderGraphBuilder::declareImage(std::string name,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t depth,
                                              uint32_t bytesPerPixel,
                                              bool isDepth,
                                              bool transient,
                                              bool external) {
    const RgResourceId id = static_cast<RgResourceId>(resources_.size());
    RgResourceDesc desc{};
    desc.id = id;
    desc.name = std::move(name);
    desc.width = std::max(width, 1U);
    desc.height = std::max(height, 1U);
    desc.depth = std::max(depth, 1U);
    desc.bytesPerPixel = std::max(bytesPerPixel, 1U);
    desc.isBuffer = false;
    desc.isDepth = isDepth;
    desc.transient = transient && !external;
    desc.external = external;
    resources_.push_back(std::move(desc));
    return id;
}

RgResourceId RenderGraphBuilder::declareBuffer(std::string name,
                                               uint64_t byteSize,
                                               bool transient,
                                               bool external) {
    const RgResourceId id = static_cast<RgResourceId>(resources_.size());
    RgResourceDesc desc{};
    desc.id = id;
    desc.name = std::move(name);
    desc.isBuffer = true;
    desc.bufferBytes = std::max<uint64_t>(byteSize, 64ULL);
    desc.transient = transient && !external;
    desc.external = external;
    resources_.push_back(std::move(desc));
    return id;
}

uint32_t RenderGraphBuilder::addPass(std::string name,
                                     RgPassType type,
                                     bool enabled,
                                     std::vector<RgAccess> reads,
                                     std::vector<RgAccess> writes) {
    const uint32_t id = static_cast<uint32_t>(passes_.size());
    RgPassNode node{};
    node.id = id;
    node.name = std::move(name);
    node.type = type;
    node.enabled = enabled;
    node.reads = std::move(reads);
    node.writes = std::move(writes);
    passes_.push_back(std::move(node));
    return id;
}

CompiledRenderGraph RenderGraphBuilder::compile() const {
    CompiledRenderGraph out{};
    out.resources = resources_;
    out.passes = passes_;

    const size_t resCount = resources_.size();
    const size_t passCount = passes_.size();

    // Validate all resource references fail-closed
    for (const auto& p : passes_) {
        for (const auto& r : p.reads) {
            if (r.resource >= resCount) {
                out.diagnostic = "Invalid read resource ID in pass: " + p.name;
                return out;
            }
        }
        for (const auto& w : p.writes) {
            if (w.resource >= resCount) {
                out.diagnostic = "Invalid write resource ID in pass: " + p.name;
                return out;
            }
        }
    }

    // Build dependency adjacency among enabled passes (RAW: writer -> reader, WAW: writer -> writer)
    std::vector<std::vector<uint32_t>> adj(passCount);
    std::vector<uint32_t> inDegree(passCount, 0U);
    std::vector<std::unordered_set<uint32_t>> edgeDedup(passCount);

    auto addEdge = [&](uint32_t u, uint32_t v) {
        if (u == v) return;
        if (edgeDedup[u].insert(v).second) {
            adj[u].push_back(v);
            ++inDegree[v];
        }
    };

    // Map each resource to all enabled writer passes and reader passes
    std::vector<std::vector<uint32_t>> writersPerRes(resCount);
    std::vector<std::vector<uint32_t>> readersPerRes(resCount);
    uint32_t enabledCount = 0U;

    for (const auto& p : passes_) {
        if (!p.enabled) continue;
        ++enabledCount;
        for (const auto& r : p.reads) {
            readersPerRes[r.resource].push_back(p.id);
        }
        for (const auto& w : p.writes) {
            writersPerRes[w.resource].push_back(p.id);
        }
    }

    // Check self-cycle (pass reads and writes same non-pingpong resource with conflicting usage)
    // and establish directed edges from writers to readers.
    for (size_t resIdx = 0; resIdx < resCount; ++resIdx) {
        const auto& writers = writersPerRes[resIdx];
        const auto& readers = readersPerRes[resIdx];
        for (size_t i = 1U; i < writers.size(); ++i) {
            addEdge(writers[i - 1U], writers[i]);
        }
        for (uint32_t wPass : writers) {
            for (uint32_t rPass : readers) {
                if (wPass != rPass) {
                    addEdge(wPass, rPass);
                }
            }
        }
    }

    // Detect explicit cyclic dependencies: if A writes X and reads Y, while B writes Y and reads X,
    // both edges A->B and B->A exist, causing Kahn's algorithm to visit fewer than enabledCount nodes.
    std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<uint32_t>> ready;
    for (const auto& p : passes_) {
        if (p.enabled && inDegree[p.id] == 0U) {
            ready.push(p.id);
        }
    }

    while (!ready.empty()) {
        const uint32_t u = ready.top();
        ready.pop();
        out.executionOrder.push_back(u);
        for (uint32_t v : adj[u]) {
            if (inDegree[v] > 0U) {
                --inDegree[v];
                if (inDegree[v] == 0U) {
                    ready.push(v);
                }
            }
        }
    }

    if (out.executionOrder.size() != enabledCount) {
        out.valid = false;
        out.diagnostic = "Cycle detected in Render Graph DAG (fail-closed)";
        out.executionOrder.clear();
        return out;
    }

    // Track resource lifetime intervals & generate automatic pipeline barriers / layout transitions
    std::vector<uint32_t> firstUse(resCount, UINT32_MAX);
    std::vector<uint32_t> lastUse(resCount, 0U);
    std::vector<RgUsage> currentUsage(resCount, RgUsage::Undefined);
    std::vector<RgPassType> lastPassType(resCount, RgPassType::Compute);

    out.prePassBarriers.resize(out.executionOrder.size());

    for (uint32_t orderIdx = 0U; orderIdx < static_cast<uint32_t>(out.executionOrder.size()); ++orderIdx) {
        const RgPassNode& pass = passes_[out.executionOrder[orderIdx]];

        auto processAccess = [&](const RgAccess& acc) {
            firstUse[acc.resource] = std::min(firstUse[acc.resource], orderIdx);
            lastUse[acc.resource] = std::max(lastUse[acc.resource], orderIdx);

            const RgResourceDesc& rDesc = resources_[acc.resource];
            const RgUsage prev = currentUsage[acc.resource];
            const bool needsBarrier = (prev != acc.usage) ||
                                      (prev == RgUsage::StorageWrite) ||
                                      (prev == RgUsage::ColorWrite) ||
                                      (prev == RgUsage::DepthWrite);
            if (needsBarrier) {
                const auto srcInfo = usageToBarrierInfo(prev, lastPassType[acc.resource], rDesc.isDepth);
                const auto dstInfo = usageToBarrierInfo(acc.usage, pass.type, rDesc.isDepth);
                RgBarrier b{};
                b.resource = acc.resource;
                b.beforeUsage = prev;
                b.afterUsage = acc.usage;
                b.srcStageMask = srcInfo.stageMask;
                b.dstStageMask = dstInfo.stageMask;
                b.srcAccessMask = srcInfo.accessMask;
                b.dstAccessMask = dstInfo.accessMask;
                b.oldLayout = srcInfo.imageLayout;
                b.newLayout = dstInfo.imageLayout;
                b.isBuffer = rDesc.isBuffer;
                out.prePassBarriers[orderIdx].push_back(b);
            }
            currentUsage[acc.resource] = acc.usage;
            lastPassType[acc.resource] = pass.type;
        };

        for (const auto& r : pass.reads) {
            processAccess(r);
        }
        for (const auto& w : pass.writes) {
            processAccess(w);
        }
    }

    // Transient Memory Aliasing Planner (first-fit interval coloring on 64KB aligned blocks)
    // Only non-overlapping transient non-depth 2D color images/buffers share an alias pool.
    struct TransientCandidate {
        RgResourceId id;
        uint64_t alignedSize;
        uint32_t firstOrder;
        uint32_t lastOrder;
        uint32_t poolClass; // 0 = transient color image, 1 = transient depth, 2 = transient buffer
    };
    std::vector<TransientCandidate> candidates;
    constexpr uint64_t kAliasAlignment = 65536ULL;

    for (const auto& r : resources_) {
        if (!r.transient || firstUse[r.id] == UINT32_MAX) continue;
        const uint64_t aligned = alignUp64(r.estimatedByteSize(), kAliasAlignment);
        out.unaliasedTransientBytes += aligned;
        uint32_t poolCls = r.isBuffer ? 2U : (r.isDepth ? 1U : 0U);
        candidates.push_back({r.id, aligned, firstUse[r.id], lastUse[r.id], poolCls});
    }

    std::sort(candidates.begin(), candidates.end(), [](const TransientCandidate& a, const TransientCandidate& b) {
        if (a.poolClass != b.poolClass) return a.poolClass < b.poolClass;
        if (a.alignedSize != b.alignedSize) return a.alignedSize > b.alignedSize;
        return a.firstOrder < b.firstOrder;
    });

    struct PlacedBlock {
        uint32_t poolClass;
        uint64_t offset;
        uint64_t size;
        uint32_t firstOrder;
        uint32_t lastOrder;
    };
    std::vector<PlacedBlock> placed;
    std::array<uint64_t, 3> poolHighWater{0ULL, 0ULL, 0ULL};

    for (const auto& cand : candidates) {
        // Find lowest non-overlapping offset in cand.poolClass
        uint64_t chosenOffset = 0ULL;
        bool conflict = true;
        while (conflict) {
            conflict = false;
            const uint64_t candEnd = chosenOffset + cand.alignedSize;
            for (const auto& p : placed) {
                if (p.poolClass != cand.poolClass) continue;
                const bool timeOverlap = !(cand.lastOrder < p.firstOrder || p.lastOrder < cand.firstOrder);
                if (!timeOverlap) continue;
                const uint64_t pEnd = p.offset + p.size;
                const bool memOverlap = !(candEnd <= p.offset || pEnd <= chosenOffset);
                if (memOverlap) {
                    chosenOffset = alignUp64(pEnd, kAliasAlignment);
                    conflict = true;
                    break;
                }
            }
        }

        placed.push_back({cand.poolClass, chosenOffset, cand.alignedSize, cand.firstOrder, cand.lastOrder});
        poolHighWater[cand.poolClass] = std::max(poolHighWater[cand.poolClass], chosenOffset + cand.alignedSize);

        RgMemoryAliasSlot slot{};
        slot.resource = cand.id;
        slot.poolIndex = cand.poolClass;
        slot.offsetBytes = chosenOffset;
        slot.sizeBytes = cand.alignedSize;
        slot.firstOrder = cand.firstOrder;
        slot.lastOrder = cand.lastOrder;
        out.aliasSlots.push_back(slot);
    }

    out.aliasedTransientBytes = poolHighWater[0] + poolHighWater[1] + poolHighWater[2];
    out.valid = true;
    out.diagnostic = "OK";
    return out;
}

CompiledRenderGraph buildRyokuenPhase3RenderGraph(uint32_t width,
                                                  uint32_t height,
                                                  const core::RenderGraphSchedule& schedule) {
    const uint32_t w = std::max(width, 64U);
    const uint32_t h = std::max(height, 64U);
    const uint32_t halfW = std::max(w / 2U, 32U);
    const uint32_t halfH = std::max(h / 2U, 32U);
    const uint32_t quarterW = std::max(w / 4U, 16U);
    const uint32_t quarterH = std::max(h / 4U, 16U);

    RenderGraphBuilder rg;

    // Buffers
    const auto skinnedVerts     = rg.declareBuffer("SkinnedPedestrianVerts", 512ULL * 1024ULL, true);
    const auto indirectCmds     = rg.declareBuffer("GpuCullIndirectCmds", 64ULL * 1024ULL, true);
    const auto histogramBuf     = rg.declareBuffer("AutoExposureHistogram", 256ULL * 4ULL, false, true);
    const auto exposureStateBuf = rg.declareBuffer("AutoExposureState", 64ULL, false, true);

    // Shadow & G-Buffer + Motion Vectors
    const auto csmDepthArr  = rg.declareImage("CsmShadowArray4x1024", 1024U, 1024U, 4U, 4U, true, false, true);
    const auto gbuf0        = rg.declareImage("Gbuf0_AlbedoMetallic", w, h, 1U, 4U, false, true);
    const auto gbuf1        = rg.declareImage("Gbuf1_NormalRoughness", w, h, 1U, 4U, false, true);
    const auto gbuf2        = rg.declareImage("Gbuf2_EmissiveInterior", w, h, 1U, 4U, false, true);
    const auto velocityTex  = rg.declareImage("Velocity_R16G16F", w, h, 1U, 4U, false, true);
    const auto sceneDepth   = rg.declareImage("Depth_D32F_ReverseZ", w, h, 1U, 4U, true, true);
    const auto hdrScene     = rg.declareImage("HdrScene_RGBA16F", w, h, 1U, 8U, false, true);

    // Compute Lighting / Atmosphere / Reflection / Upscale / Bloom targets
    const auto hiZTex       = rg.declareImage("HiZ_Depth_HalfRes", halfW, halfH, 1U, 4U, false, true);
    const auto gtaoTex      = rg.declareImage("Gtao_HalfRes_R8", halfW, halfH, 1U, 1U, false, true);
    const auto skyLutTex    = rg.declareImage("SkyViewLut_192x108", 192U, 108U, 1U, 8U, false, false, true);
    const auto froxelFogTex = rg.declareImage("FroxelFog_160x90x32", 160U, 90U, 32U, 8U, false, false, true);
    const auto ssrOutTex    = rg.declareImage("Ssr_HalfRes_RGBA16F", halfW, halfH, 1U, 8U, false, true);
    const auto rtReflOutTex = rg.declareImage("RtReflection_HalfRes", halfW, halfH, 1U, 8U, false, true);
    const auto denoisedRefl = rg.declareImage("ReflDenoised_HalfRes", halfW, halfH, 1U, 8U, false, true);
    const auto sgsrMdaTex   = rg.declareImage("Sgsr2_MotionDepthAlpha", w, h, 1U, 8U, false, true);
    const auto sgsrYcocgTex = rg.declareImage("Sgsr2_YCoCg_R32U", w, h, 1U, 4U, false, true);
    const auto upscaledTex  = rg.declareImage("UpscaledHdr_RGBA16F", w, h, 1U, 8U, false, true);
    const auto bloomMip0    = rg.declareImage("BloomMip0_Half", halfW, halfH, 1U, 8U, false, true);
    const auto bloomMip1    = rg.declareImage("BloomMip1_Quarter", quarterW, quarterH, 1U, 8U, false, true);
    const auto bloomUpTex   = rg.declareImage("BloomUpsample_Half", halfW, halfH, 1U, 8U, false, true);
    const auto swapchainOut = rg.declareImage("Swapchain_Present", w, h, 1U, 4U, false, false, true);

    // 1. Pre-geometry Compute: Skinning & GPU Frustum/LOD Cull
    rg.addPass("Compute_Skinning", RgPassType::Compute, schedule.enableSkinning,
               {}, {{skinnedVerts, RgUsage::StorageWrite}});
    rg.addPass("Compute_GpuCull", RgPassType::Compute, schedule.enableGpuCull,
               {}, {{indirectCmds, RgUsage::StorageWrite}});

    // 2. Sky-View Atmospheric Scattering LUT
    rg.addPass("Compute_SkyViewLut", RgPassType::Compute, schedule.enableSkyLut,
               {}, {{skyLutTex, RgUsage::StorageWrite}});

    // 3. 4-Cascade Stabilized Directional Shadow Maps
    rg.addPass("Shadow_4CascadeCSM", RgPassType::Shadow, schedule.enableCsm,
               {{skinnedVerts, RgUsage::StorageRead}},
               {{csmDepthArr, RgUsage::DepthWrite}});

    // 4. TBDR Subpass 0 + 1: G-Buffer + 3D Interior Mapping + Motion Vectors -> Linear HDR Deferred
    std::vector<RgAccess> tbdrReads;
    if (schedule.enableSkinning) tbdrReads.push_back({skinnedVerts, RgUsage::StorageRead});
    if (schedule.enableGpuCull) tbdrReads.push_back({indirectCmds, RgUsage::IndirectRead});
    if (schedule.enableCsm) tbdrReads.push_back({csmDepthArr, RgUsage::SampledRead});
    if (schedule.enableSkyLut) tbdrReads.push_back({skyLutTex, RgUsage::SampledRead});

    rg.addPass("TBDR_GBufferAndDeferred", RgPassType::Graphics, true,
               std::move(tbdrReads),
               {
                   {gbuf0, RgUsage::ColorWrite},
                   {gbuf1, RgUsage::ColorWrite},
                   {gbuf2, RgUsage::ColorWrite},
                   {velocityTex, RgUsage::ColorWrite},
                   {sceneDepth, RgUsage::DepthWrite},
                   {hdrScene, RgUsage::ColorWrite}
               });

    // 5. Hi-Z Reverse-Z Downsample
    rg.addPass("Compute_HiZDownsample", RgPassType::Compute, schedule.enableHiZ,
               {{sceneDepth, RgUsage::SampledRead}},
               {{hiZTex, RgUsage::StorageWrite}});

    // 6. Half-Res GTAO
    rg.addPass("Compute_HalfResGTAO", RgPassType::Compute, schedule.enableGtao,
               {{sceneDepth, RgUsage::SampledRead}, {gbuf1, RgUsage::SampledRead}},
               {{gtaoTex, RgUsage::StorageWrite}});

    // 7. 3D Froxel Volumetric Fog with optional 4-CSM shadowed god-rays (Q78:A)
    std::vector<RgAccess> fogReads;
    if (schedule.enableCsm) fogReads.push_back({csmDepthArr, RgUsage::SampledRead});
    rg.addPass("Compute_VolumetricFog", RgPassType::Compute, schedule.enableVolumetricFog,
               std::move(fogReads), {{froxelFogTex, RgUsage::StorageWrite}});

    // 8. Half-Res Stochastic SSR
    rg.addPass("Compute_StochasticSSR", RgPassType::Compute, schedule.enableSsr,
               {
                   {hdrScene, RgUsage::SampledRead},
                   {hiZTex, RgUsage::SampledRead},
                   {gbuf1, RgUsage::SampledRead}
               },
               {{ssrOutTex, RgUsage::StorageWrite}});

    // 9. Optional Selective Thermal-Budgeted VK_KHR_ray_query Micro-Reflections
    rg.addPass("Compute_SelectiveRayQuery", RgPassType::Compute, schedule.enableSelectiveRayQuery,
               {
                   {hiZTex, RgUsage::SampledRead},
                   {gbuf1, RgUsage::SampledRead},
                   {ssrOutTex, RgUsage::SampledRead}
               },
               {{rtReflOutTex, RgUsage::StorageWrite}});

    // 9b. 3x3 Depth/Normal/Roughness-Aware Joint-Bilateral Reflection Denoiser (Q80:A)
    const bool enableReflDenoise = schedule.enableSsr || schedule.enableSelectiveRayQuery;
    std::vector<RgAccess> denoiseReads{
        {hiZTex, RgUsage::SampledRead},
        {gbuf1, RgUsage::SampledRead}
    };
    if (schedule.enableSelectiveRayQuery) {
        denoiseReads.push_back({rtReflOutTex, RgUsage::SampledRead});
    } else if (schedule.enableSsr) {
        denoiseReads.push_back({ssrOutTex, RgUsage::SampledRead});
    }
    rg.addPass("Compute_ReflectionDenoise", RgPassType::Compute, enableReflDenoise,
               std::move(denoiseReads),
               {{denoisedRefl, RgUsage::StorageWrite}});

    // 10. Temporal Upscaler: Qualcomm SGSR 2.0 (2-pass) OR Generic TAAU Fallback
    if (schedule.useSgsr2Upscaler) {
        rg.addPass("Compute_SGSR2_Convert", RgPassType::Compute, true,
                   {
                       {hdrScene, RgUsage::SampledRead},
                       {sceneDepth, RgUsage::SampledRead},
                       {velocityTex, RgUsage::SampledRead}
                   },
                   {
                       {sgsrMdaTex, RgUsage::StorageWrite},
                       {sgsrYcocgTex, RgUsage::StorageWrite}
                   });
        rg.addPass("Compute_SGSR2_Upscale", RgPassType::Compute, true,
                   {
                       {sgsrMdaTex, RgUsage::SampledRead},
                       {sgsrYcocgTex, RgUsage::SampledRead}
                   },
                   {{upscaledTex, RgUsage::StorageWrite}});
    } else {
        rg.addPass("Compute_TAAU_Fallback", RgPassType::Compute, true,
                   {
                       {hdrScene, RgUsage::SampledRead},
                       {velocityTex, RgUsage::SampledRead}
                   },
                   {{upscaledTex, RgUsage::StorageWrite}});
    }

    // 11. 256-Bin Log-Luminance Auto-Exposure Histogram + Closed-Loop GPU Eye-Adaptation Reduce (Q79:A)
    rg.addPass("Compute_AutoExposureHist", RgPassType::Compute, schedule.enableAutoExposure,
               {{upscaledTex, RgUsage::SampledRead}},
               {{histogramBuf, RgUsage::StorageWrite}});
    rg.addPass("Compute_AutoExposureReduce", RgPassType::Compute, schedule.enableAutoExposure,
               {{histogramBuf, RgUsage::StorageRead}},
               {{exposureStateBuf, RgUsage::StorageWrite}});

    // 12. Dual-Kawase Bloom Chain (Downsample 0 -> Downsample 1 -> Upsample)
    rg.addPass("Compute_BloomDown0", RgPassType::Compute, schedule.enableBloom,
               {{upscaledTex, RgUsage::SampledRead}},
               {{bloomMip0, RgUsage::StorageWrite}});
    rg.addPass("Compute_BloomDown1", RgPassType::Compute, schedule.enableBloom,
               {{bloomMip0, RgUsage::SampledRead}},
               {{bloomMip1, RgUsage::StorageWrite}});
    rg.addPass("Compute_BloomUp", RgPassType::Compute, schedule.enableBloom,
               {{bloomMip1, RgUsage::SampledRead}},
               {{bloomUpTex, RgUsage::StorageWrite}});

    // 13. Final Post-Process Composite: GTAO + Denoised Fresnel Reflections + Exact Froxel Fog + GPU Eye Adaptation + Bloom + AgX + HDR10 PQ
    std::vector<RgAccess> postReads{
        {upscaledTex, RgUsage::SampledRead},
        {sceneDepth, RgUsage::SampledRead},
        {gbuf1, RgUsage::SampledRead}
    };
    if (schedule.enableAutoExposure) postReads.push_back({exposureStateBuf, RgUsage::StorageRead});
    if (schedule.enableBloom) postReads.push_back({bloomUpTex, RgUsage::SampledRead});
    if (schedule.enableGtao) postReads.push_back({gtaoTex, RgUsage::SampledRead});
    if (enableReflDenoise) postReads.push_back({denoisedRefl, RgUsage::SampledRead});
    if (schedule.enableVolumetricFog) postReads.push_back({froxelFogTex, RgUsage::SampledRead});

    rg.addPass("Graphics_PostAgxHdrPresent", RgPassType::Graphics, true,
               std::move(postReads),
               {{swapchainOut, RgUsage::PresentSrc}});

    return rg.compile();
}

} // namespace ryokuen::graphics
