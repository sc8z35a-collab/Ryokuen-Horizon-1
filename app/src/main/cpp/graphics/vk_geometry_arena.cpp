#include "vk_geometry_arena.hpp"

#include <algorithm>
#include <cstring>

namespace ryokuen::graphics {

void GeometryArenaPlanner::reset() noexcept {
    slots_.fill(ArenaSlotState{});
    pendingUploads_ = 0U;
    totalUploads_ = 0ULL;
    totalEvictions_ = 0ULL;
}

uint32_t GeometryArenaPlanner::occupiedSlotCount() const noexcept {
    uint32_t count = 0U;
    for (const auto& s : slots_) {
        if (s.occupied && s.indexCount > 0U) {
            ++count;
        }
    }
    return count;
}

uint32_t GeometryArenaPlanner::quarantinedSlotCount() const noexcept {
    uint32_t count = 0U;
    for (const auto& s : slots_) {
        if (s.retired) {
            ++count;
        }
    }
    return count;
}

std::vector<ArenaUploadJob> GeometryArenaPlanner::syncWithStreamer(const world::WorldStreamer& streamer,
                                                                   uint64_t frameTick,
                                                                   uint32_t maxUploadsPerFrame) {
    const auto& active = streamer.activeCells();

    // 0. Graduate quarantined slots whose kQuarantineFrames (kFramesInFlight=2) window has elapsed
    for (auto& slot : slots_) {
        if (slot.retired && frameTick >= slot.retiredAtFrame &&
            (frameTick - slot.retiredAtFrame) >= kQuarantineFrames) {
            slot = ArenaSlotState{};
        }
    }

    // 1. Retire any GPU slot whose cell was evicted by WorldStreamer into kFramesInFlight quarantine
    //    so Frame N-1 in-flight vertex/RT reads are never overwritten by Frame N staging DMA.
    for (auto& slot : slots_) {
        if (!slot.occupied) {
            continue;
        }
        if (active.find(slot.cellKey) == active.end()) {
            slot = ArenaSlotState{};
            slot.retired = true;
            slot.retiredAtFrame = frameTick;
            ++totalEvictions_;
        } else {
            slot.lastUsedFrame = frameTick;
        }
    }

    // 2. Collect missing active cells in deterministic key order
    std::vector<uint64_t> missingKeys;
    missingKeys.reserve(active.size());
    for (const auto& kv : active) {
        if (!kv.second.verified || kv.second.mesh.vertices.empty() || kv.second.mesh.indices.empty()) {
            continue;
        }
        if (kv.second.mesh.vertices.size() > kMaxVerticesPerSlot ||
            kv.second.mesh.indices.size() > kMaxIndicesPerSlot) {
            continue;
        }
        bool found = false;
        for (const auto& slot : slots_) {
            if (slot.occupied && slot.cellKey == kv.first) {
                found = true;
                break;
            }
        }
        if (!found) {
            missingKeys.push_back(kv.first);
        }
    }
    std::sort(missingKeys.begin(), missingKeys.end());

    const uint32_t budget = std::max(maxUploadsPerFrame, 1U);
    std::vector<ArenaUploadJob> jobs;
    jobs.reserve(std::min<size_t>(missingKeys.size(), budget));

    for (uint64_t key : missingKeys) {
        if (jobs.size() >= budget) {
            break;
        }
        // Pick first clean (neither occupied nor in-flight quarantined) slot.
        // If all non-occupied slots are still quarantined, defer upload to pendingUploads_ until safe.
        uint32_t chosenSlot = kSlotCount;
        for (uint32_t i = 0U; i < kSlotCount; ++i) {
            if (!slots_[i].occupied && !slots_[i].retired) {
                chosenSlot = i;
                break;
            }
        }
        if (chosenSlot == kSlotCount) {
            break;
        }

        const auto& cell = active.at(key);
        const uint32_t vCount = static_cast<uint32_t>(cell.mesh.vertices.size());
        const uint32_t iCount = static_cast<uint32_t>(cell.mesh.indices.size());

        slots_[chosenSlot].occupied = true;
        slots_[chosenSlot].retired = false;
        slots_[chosenSlot].cellKey = key;
        slots_[chosenSlot].coord = cell.coord;
        slots_[chosenSlot].vertexCount = vCount;
        slots_[chosenSlot].indexCount = iCount;
        slots_[chosenSlot].lastUsedFrame = frameTick;
        slots_[chosenSlot].retiredAtFrame = 0ULL;

        ArenaUploadJob job{};
        job.slotIndex = chosenSlot;
        job.cellKey = key;
        job.coord = cell.coord;
        job.vertexCount = vCount;
        job.indexCount = iCount;
        job.vertexByteOffset = static_cast<uint64_t>(chosenSlot) * kSlotVertexStrideBytes;
        job.indexByteOffset = static_cast<uint64_t>(chosenSlot) * kSlotIndexStrideBytes;
        jobs.push_back(job);
        ++totalUploads_;
    }

    pendingUploads_ = (missingKeys.size() > jobs.size())
                          ? static_cast<uint32_t>(missingKeys.size() - jobs.size())
                          : 0U;
    return jobs;
}

uint32_t GeometryArenaPlanner::packHlodInstances(
    const std::vector<world::OctahedralHlodProxy>& proxies,
    std::array<HlodInstanceGpu, kMaxHlodInstances>& outInstances) noexcept {
    const uint32_t count = static_cast<uint32_t>(std::min<size_t>(proxies.size(), kMaxHlodInstances));
    for (uint32_t i = 0U; i < count; ++i) {
        const auto& p = proxies[i];
        HlodInstanceGpu g{};
        g.centerAndHalfExtent[0] = p.centerWorld.x;
        g.centerAndHalfExtent[1] = p.centerWorld.y;
        g.centerAndHalfExtent[2] = p.centerWorld.z;
        g.centerAndHalfExtent[3] = p.halfExtentXZ;

        g.tintAndHeight[0] = p.dominantTint[0];
        g.tintAndHeight[1] = p.dominantTint[1];
        g.tintAndHeight[2] = p.dominantTint[2];
        g.tintAndHeight[3] = p.skylineHeight;

        const float octAngle = (static_cast<float>(p.activeOctantDir & 7U) / 8.0f) * 2.0f * math::kPi;
        const float emissiveScale = (p.district == world::DistrictType::NeonCore ||
                                     p.district == world::DistrictType::OldArcade)
                                        ? 1.45f
                                        : 0.75f;
        g.octantAndDistrict[0] = static_cast<float>(p.activeOctantDir & 7U);
        g.octantAndDistrict[1] = static_cast<float>(static_cast<uint32_t>(p.district));
        g.octantAndDistrict[2] = octAngle;
        g.octantAndDistrict[3] = emissiveScale;
        outInstances[i] = g;
    }
    return count;
}

#ifdef __ANDROID__

namespace {

// Unit stepped 3-tower cluster massing used for instanced distant Octahedral HLOD skyline rendering
struct HlodUnitVertex {
    float pos[3];    // normalized [-1..1] XZ, [0..1] Y
    float normal[3];
    float uv[2];
};

void appendUnitTower(std::vector<HlodUnitVertex>& verts,
                     std::vector<uint32_t>& indices,
                     float cx, float cz, float hx, float hz, float hNorm) {
    const float x0 = cx - hx;
    const float x1 = cx + hx;
    const float y0 = 0.0f;
    const float y1 = hNorm;
    const float z0 = cz - hz;
    const float z1 = cz + hz;

    auto pushQuad = [&](const std::array<math::Vec3, 4>& pts, const math::Vec3& n) {
        const uint32_t base = static_cast<uint32_t>(verts.size());
        const std::array<math::Vec2, 4> uvs{{{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}}};
        for (size_t i = 0; i < 4U; ++i) {
            HlodUnitVertex v{};
            v.pos[0] = pts[i].x; v.pos[1] = pts[i].y; v.pos[2] = pts[i].z;
            v.normal[0] = n.x;   v.normal[1] = n.y;   v.normal[2] = n.z;
            v.uv[0] = uvs[i].x;  v.uv[1] = uvs[i].y;
            verts.push_back(v);
        }
        indices.push_back(base);
        indices.push_back(base + 1U);
        indices.push_back(base + 2U);
        indices.push_back(base);
        indices.push_back(base + 2U);
        indices.push_back(base + 3U);
    };

    pushQuad({{{x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}}}, {0.0f, 0.0f, 1.0f});
    pushQuad({{{x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}}}, {0.0f, 0.0f, -1.0f});
    pushQuad({{{x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}}}, {-1.0f, 0.0f, 0.0f});
    pushQuad({{{x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}}}, {1.0f, 0.0f, 0.0f});
    pushQuad({{{x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}}}, {0.0f, 1.0f, 0.0f});
}

} // namespace

uint32_t VulkanGeometryArena::findMemoryType(VkPhysicalDevice physDevice,
                                             uint32_t typeFilter,
                                             VkMemoryPropertyFlags properties) const {
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physDevice, &memProps);
    for (uint32_t i = 0U; i < memProps.memoryTypeCount; ++i) {
        if ((typeFilter & (1U << i)) != 0U &&
            (memProps.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool VulkanGeometryArena::createBuffer(VkPhysicalDevice physDevice,
                                       VkDevice device,
                                       VkDeviceSize size,
                                       VkBufferUsageFlags usage,
                                       VkMemoryPropertyFlags properties,
                                       bool keepMapped,
                                       ArenaBuffer& out) {
    out = ArenaBuffer{};
    out.size = size;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &bci, nullptr, &out.buffer) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, out.buffer, &req);
    const uint32_t memIdx = findMemoryType(physDevice, req.memoryTypeBits, properties);
    if (memIdx == UINT32_MAX) {
        destroyBuffer(device, out);
        return false;
    }

    VkMemoryAllocateFlagsInfo flagsInfo{};
    flagsInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.pNext = ((usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0U) ? &flagsInfo : nullptr;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memIdx;
    if (vkAllocateMemory(device, &mai, nullptr, &out.memory) != VK_SUCCESS ||
        vkBindBufferMemory(device, out.buffer, out.memory, 0U) != VK_SUCCESS) {
        destroyBuffer(device, out);
        return false;
    }
    if (keepMapped) {
        if (vkMapMemory(device, out.memory, 0U, size, 0U, &out.mapped) != VK_SUCCESS) {
            destroyBuffer(device, out);
            return false;
        }
    }
    return true;
}

void VulkanGeometryArena::destroyBuffer(VkDevice device, ArenaBuffer& buf) noexcept {
    if (buf.mapped != nullptr && buf.memory != VK_NULL_HANDLE) {
        vkUnmapMemory(device, buf.memory);
        buf.mapped = nullptr;
    }
    if (buf.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, buf.buffer, nullptr);
        buf.buffer = VK_NULL_HANDLE;
    }
    if (buf.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, buf.memory, nullptr);
        buf.memory = VK_NULL_HANDLE;
    }
    buf.size = 0ULL;
}

bool VulkanGeometryArena::buildHlodUnitSkylineMesh(VkPhysicalDevice physDevice, VkDevice device) {
    std::vector<HlodUnitVertex> verts;
    std::vector<uint32_t> indices;
    // 4 stepped architectural massings inside unit cell [-1..1] XZ for rich multi-tower horizon skyline
    appendUnitTower(verts, indices, -0.42f, -0.35f, 0.28f, 0.26f, 0.96f);
    appendUnitTower(verts, indices,  0.38f, -0.22f, 0.25f, 0.30f, 0.78f);
    appendUnitTower(verts, indices, -0.18f,  0.40f, 0.32f, 0.24f, 0.64f);
    appendUnitTower(verts, indices,  0.46f,  0.44f, 0.22f, 0.22f, 0.52f);

    const VkMemoryPropertyFlags hostFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkDeviceSize vbBytes = static_cast<VkDeviceSize>(verts.size()) * sizeof(HlodUnitVertex);
    const VkDeviceSize ibBytes = static_cast<VkDeviceSize>(indices.size()) * sizeof(uint32_t);
    if (!createBuffer(physDevice, device, vbBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, hostFlags, true, hlodUnitVb_) ||
        !createBuffer(physDevice, device, ibBytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, hostFlags, true, hlodUnitIb_)) {
        return false;
    }
    std::memcpy(hlodUnitVb_.mapped, verts.data(), static_cast<size_t>(vbBytes));
    std::memcpy(hlodUnitIb_.mapped, indices.data(), static_cast<size_t>(ibBytes));
    hlodUnitIndexCount_ = static_cast<uint32_t>(indices.size());
    return true;
}

bool VulkanGeometryArena::initialize(VkPhysicalDevice physDevice,
                                     VkDevice device,
                                     core::MemoryBudgetManager& budget,
                                     bool enableRayTracingInput) {
    shutdown(device);
    planner_.reset();
    budgetRef_ = &budget;
    rtInputEnabled_ = enableRayTracingInput;

    const VkDeviceSize totalRequired =
        GeometryArenaPlanner::kTotalVertexArenaBytes +
        GeometryArenaPlanner::kTotalIndexArenaBytes +
        kFramesInFlight * GeometryArenaPlanner::kStagingSlotBytes +
        kFramesInFlight * GeometryArenaPlanner::kMaxHlodInstances * sizeof(HlodInstanceGpu);
    if (!budgetTracker_.tryAllocate(budget, core::MemoryCategory::Geometry, totalRequired)) {
        budgetRef_ = nullptr;
        return false;
    }

    const VkMemoryPropertyFlags devFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkMemoryPropertyFlags hostFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkBufferUsageFlags rtGeoExtra = enableRayTracingInput
        ? (VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
           VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)
        : 0U;

    if (!createBuffer(physDevice, device,
                      GeometryArenaPlanner::kTotalVertexArenaBytes,
                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | rtGeoExtra,
                      devFlags, false, vertexArena_) ||
        !createBuffer(physDevice, device,
                      GeometryArenaPlanner::kTotalIndexArenaBytes,
                      VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | rtGeoExtra,
                      devFlags, false, indexArena_)) {
        shutdown(device);
        return false;
    }

    for (uint32_t i = 0U; i < kFramesInFlight; ++i) {
        if (!createBuffer(physDevice, device,
                          GeometryArenaPlanner::kStagingSlotBytes,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          hostFlags, true, stagingRing_[i]) ||
            !createBuffer(physDevice, device,
                          GeometryArenaPlanner::kMaxHlodInstances * sizeof(HlodInstanceGpu),
                          VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                          hostFlags, true, hlodInstanceBuffers_[i])) {
            shutdown(device);
            return false;
        }
    }

    if (!buildHlodUnitSkylineMesh(physDevice, device)) {
        shutdown(device);
        return false;
    }

    initialized_ = true;
    return true;
}

void VulkanGeometryArena::shutdown(VkDevice device) noexcept {
    if (device != VK_NULL_HANDLE) {
        for (uint32_t i = 0U; i < kFramesInFlight; ++i) {
            destroyBuffer(device, hlodInstanceBuffers_[i]);
            destroyBuffer(device, stagingRing_[i]);
        }
        destroyBuffer(device, hlodUnitIb_);
        destroyBuffer(device, hlodUnitVb_);
        destroyBuffer(device, indexArena_);
        destroyBuffer(device, vertexArena_);
    }
    if (budgetRef_ != nullptr) {
        budgetTracker_.releaseAll(*budgetRef_);
        budgetRef_ = nullptr;
    }
    hlodUnitIndexCount_ = 0U;
    activeHlodCount_ = 0U;
    rtInputEnabled_ = false;
    planner_.reset();
    initialized_ = false;
}

void VulkanGeometryArena::recordUploadsAndSync(VkCommandBuffer cmd,
                                               uint32_t frameIdx,
                                               const world::WorldStreamer& streamer,
                                               uint64_t frameTick) {
    if (!initialized_) return;
    const uint32_t f = frameIdx % kFramesInFlight;

    // 1. Pack distant octahedral HLOD skyline instances for 1-draw-call rendering
    std::array<HlodInstanceGpu, GeometryArenaPlanner::kMaxHlodInstances> hlodHost{};
    activeHlodCount_ = GeometryArenaPlanner::packHlodInstances(streamer.distantHlodProxies(), hlodHost);
    if (activeHlodCount_ > 0U && hlodInstanceBuffers_[f].mapped != nullptr) {
        std::memcpy(hlodInstanceBuffers_[f].mapped,
                    hlodHost.data(),
                    static_cast<size_t>(activeHlodCount_) * sizeof(HlodInstanceGpu));
    }

    // 2. Plan & execute at most 1 cell DMA transfer per frame into pre-allocated device-local arena
    const auto jobs = planner_.syncWithStreamer(streamer, frameTick, 1U);
    if (jobs.empty() || stagingRing_[f].mapped == nullptr) {
        return;
    }

    const auto& job = jobs[0];
    const auto& active = streamer.activeCells();
    const auto it = active.find(job.cellKey);
    if (it == active.end()) {
        return;
    }

    const auto& mesh = it->second.mesh;
    const VkDeviceSize vbBytes = static_cast<VkDeviceSize>(job.vertexCount) * sizeof(world::CityVertex);
    const VkDeviceSize ibBytes = static_cast<VkDeviceSize>(job.indexCount) * sizeof(uint32_t);
    auto* stagePtr = static_cast<uint8_t*>(stagingRing_[f].mapped);
    std::memcpy(stagePtr, mesh.vertices.data(), static_cast<size_t>(vbBytes));
    std::memcpy(stagePtr + GeometryArenaPlanner::kSlotVertexStrideBytes, mesh.indices.data(), static_cast<size_t>(ibBytes));

    VkBufferCopy vbCopy{0ULL, job.vertexByteOffset, vbBytes};
    VkBufferCopy ibCopy{GeometryArenaPlanner::kSlotVertexStrideBytes, job.indexByteOffset, ibBytes};
    vkCmdCopyBuffer(cmd, stagingRing_[f].buffer, vertexArena_.buffer, 1U, &vbCopy);
    vkCmdCopyBuffer(cmd, stagingRing_[f].buffer, indexArena_.buffer, 1U, &ibCopy);

    const VkPipelineStageFlags dstStages = rtInputEnabled_
        ? (VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR)
        : VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    const VkAccessFlags rtReadAccess = rtInputEnabled_ ? VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR : 0U;

    std::array<VkBufferMemoryBarrier, 2> barriers{{
        {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | rtReadAccess,
         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
         vertexArena_.buffer, job.vertexByteOffset, vbBytes},
        {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDEX_READ_BIT | rtReadAccess,
         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
         indexArena_.buffer, job.indexByteOffset, ibBytes}
    }};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         dstStages,
                         0U, 0U, nullptr,
                         static_cast<uint32_t>(barriers.size()), barriers.data(),
                         0U, nullptr);
}

void VulkanGeometryArena::recordDrawStreamedCells(VkCommandBuffer cmd, uint32_t& ioDrawCalls) const {
    if (!initialized_) return;
    bool bound = false;
    const VkDeviceSize zeroOffset = 0ULL;
    const auto& slots = planner_.slots();
    for (uint32_t i = 0U; i < GeometryArenaPlanner::kSlotCount; ++i) {
        const auto& s = slots[i];
        if (!s.occupied || s.indexCount == 0U) {
            continue;
        }
        if (!bound) {
            vkCmdBindVertexBuffers(cmd, 0U, 1U, &vertexArena_.buffer, &zeroOffset);
            vkCmdBindIndexBuffer(cmd, indexArena_.buffer, 0U, VK_INDEX_TYPE_UINT32);
            bound = true;
        }
        const uint32_t firstIndex = i * GeometryArenaPlanner::kMaxIndicesPerSlot;
        const int32_t vertexOffset = static_cast<int32_t>(i * GeometryArenaPlanner::kMaxVerticesPerSlot);
        vkCmdDrawIndexed(cmd, s.indexCount, 1U, firstIndex, vertexOffset, 0U);
        ++ioDrawCalls;
    }
}

void VulkanGeometryArena::recordDrawStreamedCellsIndirectCount(
    VkCommandBuffer cmd,
    VkBuffer indirectCmdBuffer,
    VkBuffer drawCountBuffer,
    uint32_t maxDrawCount,
    PFN_vkCmdDrawIndexedIndirectCount pfnDrawIndirectCount,
    uint32_t& ioDrawCalls) const {
    if (!initialized_ || maxDrawCount == 0U) return;
    if (pfnDrawIndirectCount == nullptr || indirectCmdBuffer == VK_NULL_HANDLE || drawCountBuffer == VK_NULL_HANDLE) {
        recordDrawStreamedCells(cmd, ioDrawCalls);
        return;
    }
    const VkDeviceSize zeroOffset = 0ULL;
    vkCmdBindVertexBuffers(cmd, 0U, 1U, &vertexArena_.buffer, &zeroOffset);
    vkCmdBindIndexBuffer(cmd, indexArena_.buffer, 0U, VK_INDEX_TYPE_UINT32);
    pfnDrawIndirectCount(cmd, indirectCmdBuffer, 0ULL, drawCountBuffer, 0ULL,
                         maxDrawCount, static_cast<uint32_t>(sizeof(VkDrawIndexedIndirectCommand)));
    ++ioDrawCalls;
}

void VulkanGeometryArena::recordDrawHlodSkyline(VkCommandBuffer cmd,
                                                uint32_t frameIdx,
                                                VkPipeline hlodPipeline,
                                                VkPipelineLayout pipelineLayout,
                                                VkDescriptorSet frameDescSet,
                                                uint32_t& ioDrawCalls) const {
    if (!initialized_ || activeHlodCount_ == 0U || hlodUnitIndexCount_ == 0U ||
        hlodPipeline == VK_NULL_HANDLE) {
        return;
    }
    const uint32_t f = frameIdx % kFramesInFlight;
    std::array<VkBuffer, 2> vbs{hlodUnitVb_.buffer, hlodInstanceBuffers_[f].buffer};
    std::array<VkDeviceSize, 2> offs{0ULL, 0ULL};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, hlodPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0U, 1U, &frameDescSet, 0U, nullptr);
    vkCmdBindVertexBuffers(cmd, 0U, 2U, vbs.data(), offs.data());
    vkCmdBindIndexBuffer(cmd, hlodUnitIb_.buffer, 0U, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cmd, hlodUnitIndexCount_, activeHlodCount_, 0U, 0, 0U);
    ++ioDrawCalls;
}

#endif // __ANDROID__

} // namespace ryokuen::graphics
