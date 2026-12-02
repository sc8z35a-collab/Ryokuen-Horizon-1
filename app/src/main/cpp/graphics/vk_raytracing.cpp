#include "vk_raytracing.hpp"

#include <algorithm>
#include <cstring>

namespace ryokuen::graphics {

namespace {

struct RayReflectionParamsGpu {
    float invViewProj[16];
    float cameraPosMaxDist[4];
    float sunDirWetness[4];
    float sunColorAndLightCount[4]; // rgb=sunColor, w=uintBitsToFloat(activeLightCount)
    uint32_t resAndFlags[4];
    float drsFullUvBounds[4];       // xy=fullUvScale, zw=fullUvMax (Q84:A)
    float drsHalfUvBounds[4];       // xy=halfUvScale, zw=halfUvMax (Q84:A)
};

uint32_t divUpRt(uint32_t v, uint32_t g) noexcept {
    return (v + g - 1U) / g;
}

} // namespace

uint32_t VulkanRayQueryContext::findMemoryType(VkPhysicalDevice physDevice,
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

bool VulkanRayQueryContext::createRtBuffer(VkPhysicalDevice physDevice,
                                           VkDevice device,
                                           VkDeviceSize size,
                                           VkBufferUsageFlags usage,
                                           VkMemoryPropertyFlags properties,
                                           bool keepMapped,
                                           RtBufferSlice& out,
                                           VkDeviceSize requiredDeviceAddressAlign,
                                           bool trackInPersistentBudget) {
    destroyRtBuffer(device, out);
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = std::max<VkDeviceSize>(size, 64ULL);
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &bci, nullptr, &out.buffer) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, out.buffer, &req);
    const uint32_t memIdx = findMemoryType(physDevice, req.memoryTypeBits, properties);
    if (memIdx == UINT32_MAX) {
        destroyRtBuffer(device, out);
        return false;
    }

    if (trackInPersistentBudget && budgetRef_ != nullptr &&
        !rtBudgetTracker_.tryAllocate(*budgetRef_, core::MemoryCategory::Geometry, req.size)) {
        destroyRtBuffer(device, out);
        return false;
    }

    VkMemoryAllocateFlagsInfo flagsInfo{};
    flagsInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memIdx;
    if ((usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0U) {
        mai.pNext = &flagsInfo;
    }

    if (vkAllocateMemory(device, &mai, nullptr, &out.memory) != VK_SUCCESS) {
        destroyRtBuffer(device, out);
        return false;
    }
    if (vkBindBufferMemory(device, out.buffer, out.memory, 0U) != VK_SUCCESS) {
        destroyRtBuffer(device, out);
        return false;
    }

    if (keepMapped) {
        if (vkMapMemory(device, out.memory, 0U, bci.size, 0U, &out.mapped) != VK_SUCCESS) {
            destroyRtBuffer(device, out);
            return false;
        }
    }

    if ((usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0U && pfnGetBufferDeviceAddress_ != nullptr) {
        VkBufferDeviceAddressInfo bdai{};
        bdai.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        bdai.buffer = out.buffer;
        out.deviceAddress = pfnGetBufferDeviceAddress_(device, &bdai);
        const uint64_t alignedAddr = alignDeviceAddressUp(out.deviceAddress, requiredDeviceAddressAlign);
        if (out.deviceAddress == 0ULL || alignedAddr == 0ULL ||
            (alignedAddr - out.deviceAddress) >= bci.size) {
            destroyRtBuffer(device, out);
            return false;
        }
        out.alignedDeviceAddress = alignedAddr;
    }

    out.size = bci.size;
    out.allocatedBytes = req.size;
    return true;
}

void VulkanRayQueryContext::destroyRtBuffer(VkDevice device, RtBufferSlice& buf) noexcept {
    if (device != VK_NULL_HANDLE) {
        if (buf.mapped != nullptr && buf.memory != VK_NULL_HANDLE) {
            vkUnmapMemory(device, buf.memory);
        }
        if (buf.buffer != VK_NULL_HANDLE) {
            vkDestroyBuffer(device, buf.buffer, nullptr);
        }
        if (buf.memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, buf.memory, nullptr);
        }
    }
    buf = {};
}

bool VulkanRayQueryContext::buildStaticBlas(VkPhysicalDevice physDevice,
                                            VkDevice device,
                                            VkQueue queue,
                                            VkCommandPool cmdPool,
                                            VkBuffer vertexBuffer,
                                            uint32_t vertexCount,
                                            uint32_t vertexStride,
                                            VkBuffer indexBuffer,
                                            uint32_t indexCount,
                                            VkAccelerationStructureKHR& outAs,
                                            RtBufferSlice& outAsBuf,
                                            VkDeviceAddress& outAsAddr) {
    outAs = VK_NULL_HANDLE;
    outAsAddr = 0ULL;
    auto rollbackOut = [&]() noexcept {
        if (outAs != VK_NULL_HANDLE && pfnDestroyAs_ != nullptr) {
            pfnDestroyAs_(device, outAs, nullptr);
            outAs = VK_NULL_HANDLE;
        }
        destroyRtBuffer(device, outAsBuf);
        outAsAddr = 0ULL;
    };

    if (vertexBuffer == VK_NULL_HANDLE || indexBuffer == VK_NULL_HANDLE ||
        vertexCount == 0U || indexCount < 3U) {
        return false;
    }

    VkBufferDeviceAddressInfo vAddrInfo{};
    vAddrInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    vAddrInfo.buffer = vertexBuffer;
    const VkDeviceAddress vAddr = pfnGetBufferDeviceAddress_(device, &vAddrInfo);

    VkBufferDeviceAddressInfo iAddrInfo{};
    iAddrInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    iAddrInfo.buffer = indexBuffer;
    const VkDeviceAddress iAddr = pfnGetBufferDeviceAddress_(device, &iAddrInfo);

    if (vAddr == 0ULL || iAddr == 0ULL) {
        return false;
    }

    VkAccelerationStructureGeometryTrianglesDataKHR triData{};
    triData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    triData.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    triData.vertexData.deviceAddress = vAddr;
    triData.vertexStride = vertexStride;
    triData.maxVertex = vertexCount - 1U;
    triData.indexType = VK_INDEX_TYPE_UINT32;
    triData.indexData.deviceAddress = iAddr;

    VkAccelerationStructureGeometryKHR geom{};
    geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    geom.geometry.triangles = triData;

    const uint32_t primCount = indexCount / 3U;
    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
    buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1U;
    buildInfo.pGeometries = &geom;

    VkAccelerationStructureBuildSizesInfoKHR sizeInfo{};
    sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    pfnGetAsBuildSizes_(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                        &buildInfo, &primCount, &sizeInfo);

    const RtAlignedScratchPlan scratchPlan = computeAlignedScratchPlan(sizeInfo.buildScratchSize, minScratchAlign_);
    if (!scratchPlan.valid || sizeInfo.accelerationStructureSize == 0ULL) {
        return false;
    }

    if (!createRtBuffer(physDevice, device, sizeInfo.accelerationStructureSize,
                        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, outAsBuf)) {
        rollbackOut();
        return false;
    }

    VkAccelerationStructureCreateInfoKHR asCi{};
    asCi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    asCi.buffer = outAsBuf.buffer;
    asCi.size = sizeInfo.accelerationStructureSize;
    asCi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (pfnCreateAs_(device, &asCi, nullptr, &outAs) != VK_SUCCESS) {
        rollbackOut();
        return false;
    }

    // Transient one-shot static BLAS scratch: aligned strictly to minAccelerationStructureScratchOffsetAlignment
    RtBufferSlice scratch{};
    if (!createRtBuffer(physDevice, device, scratchPlan.allocBytes,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, scratch,
                        scratchPlan.alignmentBytes, false)) {
        rollbackOut();
        return false;
    }

    buildInfo.dstAccelerationStructure = outAs;
    buildInfo.scratchData.deviceAddress = scratch.alignedDeviceAddress;

    VkAccelerationStructureBuildRangeInfoKHR rangeInfo{};
    rangeInfo.primitiveCount = primCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pRangeInfo = &rangeInfo;

    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1U;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(device, &cbai, &cmd) != VK_SUCCESS) {
        destroyRtBuffer(device, scratch);
        rollbackOut();
        return false;
    }

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    pfnCmdBuildAs_(cmd, 1U, &buildInfo, &pRangeInfo);
    vkEndCommandBuffer(cmd);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1U;
    si.pCommandBuffers = &cmd;
    const bool submitted = (vkQueueSubmit(queue, 1U, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    if (submitted) {
        vkQueueWaitIdle(queue);
    }
    vkFreeCommandBuffers(device, cmdPool, 1U, &cmd);
    destroyRtBuffer(device, scratch);
    if (!submitted) {
        rollbackOut();
        return false;
    }

    VkAccelerationStructureDeviceAddressInfoKHR asAddrInfo{};
    asAddrInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    asAddrInfo.accelerationStructure = outAs;
    outAsAddr = pfnGetAsDeviceAddress_(device, &asAddrInfo);
    if (outAsAddr == 0ULL) {
        rollbackOut();
        return false;
    }
    return true;
}

void VulkanRayQueryContext::initializeArenaBlasPool(VkPhysicalDevice physDevice,
                                                    VkDevice device,
                                                    VkBuffer arenaVertexBuffer,
                                                    VkBuffer arenaIndexBuffer,
                                                    uint32_t vertexStride) {
    allocatedArenaBlasSlots_ = 0U;
    arenaVbAddr_ = 0ULL;
    arenaIbAddr_ = 0ULL;
    arenaVertexStride_ = vertexStride;
    arenaBlasPlanner_.reset();

    if (arenaVertexBuffer == VK_NULL_HANDLE || arenaIndexBuffer == VK_NULL_HANDLE) {
        return;
    }

    VkBufferDeviceAddressInfo vInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, arenaVertexBuffer};
    VkBufferDeviceAddressInfo iInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, arenaIndexBuffer};
    arenaVbAddr_ = pfnGetBufferDeviceAddress_(device, &vInfo);
    arenaIbAddr_ = pfnGetBufferDeviceAddress_(device, &iInfo);
    if (arenaVbAddr_ == 0ULL || arenaIbAddr_ == 0ULL) {
        return;
    }

    // Query worst-case per-slot AS size for GeometryArenaPlanner::kMaxIndicesPerSlot / 3 triangles
    const uint32_t maxSlotPrims = GeometryArenaPlanner::kMaxIndicesPerSlot / 3U;
    VkAccelerationStructureGeometryTrianglesDataKHR triData{};
    triData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    triData.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    triData.vertexData.deviceAddress = arenaVbAddr_;
    triData.vertexStride = vertexStride;
    triData.maxVertex = GeometryArenaPlanner::kMaxVerticesPerSlot - 1U;
    triData.indexType = VK_INDEX_TYPE_UINT32;
    triData.indexData.deviceAddress = arenaIbAddr_;

    VkAccelerationStructureGeometryKHR geom{};
    geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    geom.geometry.triangles = triData;

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
    buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1U;
    buildInfo.pGeometries = &geom;

    VkAccelerationStructureBuildSizesInfoKHR sizeInfo{};
    sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    pfnGetAsBuildSizes_(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                        &buildInfo, &maxSlotPrims, &sizeInfo);

    const RtAlignedScratchPlan scratchPlan = computeAlignedScratchPlan(sizeInfo.buildScratchSize, minScratchAlign_);
    if (!scratchPlan.valid) {
        return;
    }
    const BoundedArenaBlasPoolPlan poolPlan = computeBoundedArenaBlasBudget(
        sizeInfo.accelerationStructureSize, scratchPlan.allocBytes,
        kFramesInFlight, kMaxArenaBlasSlots, ArenaBlasBudgetPlanner::kMaxArenaBlasTotalBytes);
    if (!poolPlan.valid) {
        return;
    }

    for (uint32_t f = 0U; f < kFramesInFlight; ++f) {
        if (!createRtBuffer(physDevice, device, scratchPlan.allocBytes,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, arenaBlasScratchBufs_[f],
                            scratchPlan.alignmentBytes)) {
            for (uint32_t prev = 0U; prev < f; ++prev) {
                destroyRtBuffer(device, arenaBlasScratchBufs_[prev]);
            }
            return;
        }
    }

    for (uint32_t i = 0U; i < poolPlan.slotCount; ++i) {
        if (!createRtBuffer(physDevice, device, sizeInfo.accelerationStructureSize,
                            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, arenaBlasBufs_[i])) {
            break;
        }
        VkAccelerationStructureCreateInfoKHR asCi{};
        asCi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        asCi.buffer = arenaBlasBufs_[i].buffer;
        asCi.size = sizeInfo.accelerationStructureSize;
        asCi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if (pfnCreateAs_(device, &asCi, nullptr, &arenaBlas_[i]) != VK_SUCCESS) {
            destroyRtBuffer(device, arenaBlasBufs_[i]);
            break;
        }
        VkAccelerationStructureDeviceAddressInfoKHR addrCi{};
        addrCi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
        addrCi.accelerationStructure = arenaBlas_[i];
        arenaBlasAddrs_[i] = pfnGetAsDeviceAddress_(device, &addrCi);
        if (arenaBlasAddrs_[i] == 0ULL) {
            pfnDestroyAs_(device, arenaBlas_[i], nullptr);
            arenaBlas_[i] = VK_NULL_HANDLE;
            destroyRtBuffer(device, arenaBlasBufs_[i]);
            break;
        }
        ++allocatedArenaBlasSlots_;
    }
}

bool VulkanRayQueryContext::initialize(VkPhysicalDevice physDevice,
                                       VkDevice device,
                                       VkQueue graphicsQueue,
                                       VkCommandPool commandPool,
                                       VkPipelineCache pipelineCache,
                                       std::span<const std::byte> rtShaderSpv,
                                       VkBuffer cityVertexBuffer,
                                       uint32_t cityVertexCount,
                                       uint32_t cityVertexStride,
                                       VkBuffer cityIndexBuffer,
                                       uint32_t cityIndexCount,
                                       VkBuffer vehicleVertexBuffer,
                                       uint32_t vehicleVertexCount,
                                       VkBuffer vehicleIndexBuffer,
                                       uint32_t vehicleIndexCount,
                                       VkBuffer arenaVertexBuffer,
                                       VkBuffer arenaIndexBuffer,
                                       core::MemoryBudgetManager* budget) {
    shutdown(device);
    if (device == VK_NULL_HANDLE || rtShaderSpv.empty() || (rtShaderSpv.size() % 4U) != 0U) {
        return false;
    }
    budgetRef_ = budget;

    // Query Khronos VkPhysicalDeviceAccelerationStructurePropertiesKHR::minAccelerationStructureScratchOffsetAlignment (Q139:A)
    VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps{};
    asProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &asProps;
    vkGetPhysicalDeviceProperties2(physDevice, &props2);
    const uint64_t queriedAlign = normalizePowerOfTwoAlignment(
        std::max<uint64_t>(asProps.minAccelerationStructureScratchOffsetAlignment, 1ULL));
    minScratchAlign_ = (queriedAlign > 0ULL) ? queriedAlign : 256ULL;

    pfnGetBufferDeviceAddress_ = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(
        vkGetDeviceProcAddr(device, "vkGetBufferDeviceAddress"));
    pfnCreateAs_ = reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(
        vkGetDeviceProcAddr(device, "vkCreateAccelerationStructureKHR"));
    pfnDestroyAs_ = reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(
        vkGetDeviceProcAddr(device, "vkDestroyAccelerationStructureKHR"));
    pfnGetAsBuildSizes_ = reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(
        vkGetDeviceProcAddr(device, "vkGetAccelerationStructureBuildSizesKHR"));
    pfnGetAsDeviceAddress_ = reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(
        vkGetDeviceProcAddr(device, "vkGetAccelerationStructureDeviceAddressKHR"));
    pfnCmdBuildAs_ = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(
        vkGetDeviceProcAddr(device, "vkCmdBuildAccelerationStructuresKHR"));

    if (!pfnGetBufferDeviceAddress_ || !pfnCreateAs_ || !pfnDestroyAs_ ||
        !pfnGetAsBuildSizes_ || !pfnGetAsDeviceAddress_ || !pfnCmdBuildAs_) {
        shutdown(device);
        return false;
    }

    if (!buildStaticBlas(physDevice, device, graphicsQueue, commandPool,
                         cityVertexBuffer, cityVertexCount, cityVertexStride,
                         cityIndexBuffer, cityIndexCount,
                         cityBlas_, cityBlasBuf_, cityBlasAddr_)) {
        shutdown(device);
        return false;
    }

    // Vehicle BLAS is optional if vehicle geometry is absent; buildStaticBlas cleans up cleanly on failure
    if (vehicleVertexCount > 0U && vehicleIndexCount >= 3U) {
        (void)buildStaticBlas(physDevice, device, graphicsQueue, commandPool,
                              vehicleVertexBuffer, vehicleVertexCount, cityVertexStride,
                              vehicleIndexBuffer, vehicleIndexCount,
                              vehicleBlas_, vehicleBlasBuf_, vehicleBlasAddr_);
    }

    // Pre-allocate bounded per-slot Arena BLAS pool (gracefully 0 slots if device AS exceeds 16 MiB cap)
    initializeArenaBlasPool(physDevice, device, arenaVertexBuffer, arenaIndexBuffer, cityVertexStride);

    // Allocate persistent host-visible per-frame TLAS instances buffers (1 hero + 9 arena + 24 dynamic = 34, Q90:A, Q139:A)
    const VkDeviceSize instBytes = sizeof(VkAccelerationStructureInstanceKHR) * kMaxTotalTlasInstances;
    const RtAlignedScratchPlan instBufPlan = computeAlignedScratchPlan(instBytes, 16ULL);
    if (!instBufPlan.valid) {
        shutdown(device);
        return false;
    }
    for (uint32_t f = 0U; f < kFramesInFlight; ++f) {
        if (!createRtBuffer(physDevice, device, instBufPlan.allocBytes,
                            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            true, tlasInstancesBufs_[f], instBufPlan.alignmentBytes)) {
            shutdown(device);
            return false;
        }
    }

    VkAccelerationStructureGeometryInstancesDataKHR instData{};
    instData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instData.arrayOfPointers = VK_FALSE;
    instData.data.deviceAddress = tlasInstancesBufs_[0].alignedDeviceAddress;

    VkAccelerationStructureGeometryKHR tlasGeom{};
    tlasGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlasGeom.geometry.instances = instData;

    VkAccelerationStructureBuildGeometryInfoKHR tlasBuildInfo{};
    tlasBuildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    tlasBuildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlasBuildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    tlasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlasBuildInfo.geometryCount = 1U;
    tlasBuildInfo.pGeometries = &tlasGeom;

    const uint32_t maxPrim = kMaxTotalTlasInstances;
    VkAccelerationStructureBuildSizesInfoKHR tlasSizes{};
    tlasSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    pfnGetAsBuildSizes_(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                        &tlasBuildInfo, &maxPrim, &tlasSizes);

    const RtAlignedScratchPlan tlasScratchPlan = computeAlignedScratchPlan(tlasSizes.buildScratchSize, minScratchAlign_);
    if (!tlasScratchPlan.valid || tlasSizes.accelerationStructureSize == 0ULL) {
        shutdown(device);
        return false;
    }

    for (uint32_t f = 0U; f < kFramesInFlight; ++f) {
        if (!createRtBuffer(physDevice, device, tlasSizes.accelerationStructureSize,
                            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, tlasBufs_[f]) ||
            !createRtBuffer(physDevice, device, tlasScratchPlan.allocBytes,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, tlasScratchBufs_[f],
                            tlasScratchPlan.alignmentBytes) ||
            !createRtBuffer(physDevice, device, sizeof(RayReflectionParamsGpu),
                            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            true, rtParamsUbos_[f])) {
            shutdown(device);
            return false;
        }

        VkAccelerationStructureCreateInfoKHR tlasCi{};
        tlasCi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        tlasCi.buffer = tlasBufs_[f].buffer;
        tlasCi.size = tlasSizes.accelerationStructureSize;
        tlasCi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        if (pfnCreateAs_(device, &tlasCi, nullptr, &tlas_[f]) != VK_SUCCESS) {
            shutdown(device);
            return false;
        }
    }

    // Build compute pipeline for upgraded shaders/rt_reflections_rq.comp.spv (8 bindings incl. Sky LUT & uLights)
    const std::vector<VkDescriptorSetLayoutBinding> bindings{
        {0U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4U, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5U, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6U, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {7U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1U, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslCi{};
    dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslCi.bindingCount = static_cast<uint32_t>(bindings.size());
    dslCi.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(device, &dslCi, nullptr, &descLayout_) != VK_SUCCESS) {
        shutdown(device);
        return false;
    }

    const std::vector<VkDescriptorPoolSize> poolSizes{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2U * kFramesInFlight},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4U * kFramesInFlight},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kFramesInFlight},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kFramesInFlight},
    };
    VkDescriptorPoolCreateInfo dpCi{};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = kFramesInFlight;
    dpCi.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
    dpCi.pPoolSizes = poolSizes.data();
    if (vkCreateDescriptorPool(device, &dpCi, nullptr, &descPool_) != VK_SUCCESS) {
        shutdown(device);
        return false;
    }

    std::array<VkDescriptorSetLayout, kFramesInFlight> setLayouts{};
    setLayouts.fill(descLayout_);
    VkDescriptorSetAllocateInfo dsAi{};
    dsAi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAi.descriptorPool = descPool_;
    dsAi.descriptorSetCount = kFramesInFlight;
    dsAi.pSetLayouts = setLayouts.data();
    if (vkAllocateDescriptorSets(device, &dsAi, descSets_.data()) != VK_SUCCESS) {
        shutdown(device);
        return false;
    }

    VkPipelineLayoutCreateInfo plCi{};
    plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plCi.setLayoutCount = 1U;
    plCi.pSetLayouts = &descLayout_;
    if (vkCreatePipelineLayout(device, &plCi, nullptr, &pipelineLayout_) != VK_SUCCESS) {
        shutdown(device);
        return false;
    }

    VkShaderModuleCreateInfo smCi{};
    smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smCi.codeSize = rtShaderSpv.size();
    smCi.pCode = reinterpret_cast<const uint32_t*>(rtShaderSpv.data());
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &smCi, nullptr, &mod) != VK_SUCCESS) {
        shutdown(device);
        return false;
    }

    VkComputePipelineCreateInfo cpCi{};
    cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpCi.stage.module = mod;
    cpCi.stage.pName = "main";
    cpCi.layout = pipelineLayout_;
    const VkResult pr = vkCreateComputePipelines(device, pipelineCache, 1U, &cpCi, nullptr, &pipeline_);
    vkDestroyShaderModule(device, mod, nullptr);
    if (pr != VK_SUCCESS) {
        shutdown(device);
        return false;
    }

    ready_ = true;
    return true;
}

void VulkanRayQueryContext::updateDescriptorSet(VkDevice device,
                                                VkSampler linearSampler,
                                                VkSampler nearestSampler,
                                                VkSampler skyLutSampler,
                                                VkImageView hiZView,
                                                VkImageView gbuf1View,
                                                VkImageView ssrFallbackView,
                                                VkImageView rtReflectionOutView,
                                                VkImageView skyLutView,
                                                const std::array<VkBuffer, kFramesInFlight>& lightBuffers,
                                                VkDeviceSize lightBufferBytes) {
    if (!ready_) {
        return;
    }

    VkDescriptorImageInfo hiZInfo{nearestSampler, hiZView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo gbuf1Info{nearestSampler, gbuf1View, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo ssrInfo{linearSampler, ssrFallbackView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo outInfo{VK_NULL_HANDLE, rtReflectionOutView, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo skyInfo{skyLutSampler, skyLutView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    for (uint32_t f = 0U; f < kFramesInFlight; ++f) {
        if (descSets_[f] == VK_NULL_HANDLE) {
            continue;
        }
        VkDescriptorBufferInfo uboInfo{rtParamsUbos_[f].buffer, 0U, sizeof(RayReflectionParamsGpu)};
        VkDescriptorBufferInfo lightInfo{lightBuffers[f], 0U, lightBufferBytes};

        VkWriteDescriptorSetAccelerationStructureKHR asWrite{};
        asWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        asWrite.accelerationStructureCount = 1U;
        asWrite.pAccelerationStructures = &tlas_[f];

        VkWriteDescriptorSet writes[8]{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets_[f], 0U, 0U, 1U,
                     VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr};
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets_[f], 1U, 0U, 1U,
                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hiZInfo, nullptr, nullptr};
        writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets_[f], 2U, 0U, 1U,
                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &gbuf1Info, nullptr, nullptr};
        writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets_[f], 3U, 0U, 1U,
                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ssrInfo, nullptr, nullptr};
        writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &asWrite, descSets_[f], 4U, 0U, 1U,
                     VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr, nullptr};
        writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets_[f], 5U, 0U, 1U,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outInfo, nullptr, nullptr};
        writes[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets_[f], 6U, 0U, 1U,
                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &skyInfo, nullptr, nullptr};
        writes[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSets_[f], 7U, 0U, 1U,
                     VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &lightInfo, nullptr};
        vkUpdateDescriptorSets(device, 8U, writes, 0U, nullptr);
    }
}

void VulkanRayQueryContext::recordBuildTlasAndDispatch(
    VkCommandBuffer cmd,
    uint32_t frameSlot,
    const math::Mat4& invViewProj,
    const math::Vec3& cameraPos,
    const math::Vec3& sunDir,
    const math::Vec3& sunColor,
    float rainWetness,
    uint32_t activeLightCount,
    uint32_t halfWidth,
    uint32_t halfHeight,
    const std::array<float, 4>& drsFullUvBounds,
    const std::array<float, 4>& drsHalfUvBounds,
    uint32_t frameIndex,
    bool enableRayQuery,
    bool enableSkyVisBounce,
    const world::DynamicEntitySceneSync& dynamicScene,
    const std::array<ArenaSlotState, kMaxArenaBlasSlots>& arenaSlots) {
    const uint32_t f = frameSlot % kFramesInFlight;
    if (!ready_ || !tlasInstancesBufs_[f].mapped || !rtParamsUbos_[f].mapped) {
        return;
    }

    // 1. Async per-slot Arena BLAS build (max 1 closest unbuilt cell/frame, inline on GPU without stalls, Q74:A, Q122:A)
    bool builtArenaBlasThisFrame = false;
    if (allocatedArenaBlasSlots_ > 0U && arenaVbAddr_ != 0ULL && arenaIbAddr_ != 0ULL &&
        arenaBlasScratchBufs_[f].alignedDeviceAddress != 0ULL) {
        const auto jobs = arenaBlasPlanner_.planBuilds(
            cameraPos, arenaSlots, frameIndex, 1U, allocatedArenaBlasSlots_);
        if (!jobs.empty()) {
            const auto& job = jobs[0];
            if (job.slotIndex < allocatedArenaBlasSlots_ && arenaBlas_[job.slotIndex] != VK_NULL_HANDLE) {
                VkAccelerationStructureGeometryTrianglesDataKHR triData{};
                triData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
                triData.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
                triData.vertexData.deviceAddress = arenaVbAddr_ + job.vertexByteOffset;
                triData.vertexStride = arenaVertexStride_;
                triData.maxVertex = std::max(job.vertexCount, 1U) - 1U;
                triData.indexType = VK_INDEX_TYPE_UINT32;
                triData.indexData.deviceAddress = arenaIbAddr_ + job.indexByteOffset;

                VkAccelerationStructureGeometryKHR geom{};
                geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
                geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
                geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
                geom.geometry.triangles = triData;

                VkAccelerationStructureBuildGeometryInfoKHR blasBuild{};
                blasBuild.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
                blasBuild.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
                blasBuild.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
                blasBuild.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
                blasBuild.dstAccelerationStructure = arenaBlas_[job.slotIndex];
                blasBuild.geometryCount = 1U;
                blasBuild.pGeometries = &geom;
                blasBuild.scratchData.deviceAddress = arenaBlasScratchBufs_[f].alignedDeviceAddress;

                VkAccelerationStructureBuildRangeInfoKHR blasRange{};
                blasRange.primitiveCount = job.indexCount / 3U;
                const VkAccelerationStructureBuildRangeInfoKHR* pBlasRange = &blasRange;
                pfnCmdBuildAs_(cmd, 1U, &blasBuild, &pBlasRange);
                builtArenaBlasThisFrame = true;
            }
        }
    }

    // 2. Populate per-frame TLAS instances: slot 0 = hero city + built arena cells + <=24 dynamic 35m bubble entities
    const VkDeviceSize instAlignOffset =
        (tlasInstancesBufs_[f].alignedDeviceAddress >= tlasInstancesBufs_[f].deviceAddress)
            ? (tlasInstancesBufs_[f].alignedDeviceAddress - tlasInstancesBufs_[f].deviceAddress)
            : 0ULL;
    auto* dstInstances = reinterpret_cast<VkAccelerationStructureInstanceKHR*>(
        static_cast<uint8_t*>(tlasInstancesBufs_[f].mapped) + instAlignOffset);
    uint32_t count = 0U;

    VkAccelerationStructureInstanceKHR cityInst{};
    cityInst.transform.matrix[0][0] = 1.0f;
    cityInst.transform.matrix[1][1] = 1.0f;
    cityInst.transform.matrix[2][2] = 1.0f;
    cityInst.instanceCustomIndex = 0U;
    cityInst.mask = 0xFFU;
    cityInst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    cityInst.accelerationStructureReference = cityBlasAddr_;
    dstInstances[count++] = cityInst;

    const auto& blasRecords = arenaBlasPlanner_.records();
    for (uint32_t s = 0U; s < allocatedArenaBlasSlots_; ++s) {
        if (count >= kMaxTotalTlasInstances) break;
        if (!blasRecords[s].built || arenaBlasAddrs_[s] == 0ULL) continue;
        VkAccelerationStructureInstanceKHR cellInst{};
        cellInst.transform.matrix[0][0] = 1.0f;
        cellInst.transform.matrix[1][1] = 1.0f;
        cellInst.transform.matrix[2][2] = 1.0f;
        cellInst.instanceCustomIndex = 16U + s;
        cellInst.mask = 0xFFU;
        cellInst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        cellInst.accelerationStructureReference = arenaBlasAddrs_[s];
        dstInstances[count++] = cellInst;
    }

    if (vehicleBlasAddr_ != 0ULL) {
        const auto bubble = selectRayQueryBubbleInstances(
            cameraPos, kBubbleRadiusMeters, kMaxDynamicBubbleInstances,
            dynamicScene.vehicleInstances(), dynamicScene.pedestrianInstances());
        for (const auto& entry : bubble.dynamicInstances) {
            if (count >= kMaxTotalTlasInstances) break;
            VkAccelerationStructureInstanceKHR dynInst{};
            std::memcpy(&dynInst.transform.matrix[0][0], entry.rowMajor3x4, sizeof(entry.rowMajor3x4));
            dynInst.instanceCustomIndex = 1U + entry.entityType;
            dynInst.mask = 0xFFU;
            dynInst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
            dynInst.accelerationStructureReference = vehicleBlasAddr_;
            dstInstances[count++] = dynInst;
        }
    }
    lastInstanceCount_ = count;

    // 3. Synchronize Host instance writes (+ optional inline Arena BLAS build) -> TLAS build
    VkMemoryBarrier preTlasBarrier{};
    preTlasBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    preTlasBarrier.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT |
        (builtArenaBlasThisFrame ? VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR : 0U);
    preTlasBarrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    const VkPipelineStageFlags srcStages = VK_PIPELINE_STAGE_HOST_BIT |
        (builtArenaBlasThisFrame ? VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR : 0U);
    vkCmdPipelineBarrier(cmd, srcStages,
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         0U, 1U, &preTlasBarrier, 0U, nullptr, 0U, nullptr);

    VkAccelerationStructureGeometryInstancesDataKHR instData{};
    instData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instData.arrayOfPointers = VK_FALSE;
    instData.data.deviceAddress = tlasInstancesBufs_[f].alignedDeviceAddress;

    VkAccelerationStructureGeometryKHR tlasGeom{};
    tlasGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlasGeom.geometry.instances = instData;

    VkAccelerationStructureBuildGeometryInfoKHR tlasBuild{};
    tlasBuild.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    tlasBuild.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlasBuild.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    tlasBuild.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlasBuild.dstAccelerationStructure = tlas_[f];
    tlasBuild.geometryCount = 1U;
    tlasBuild.pGeometries = &tlasGeom;
    tlasBuild.scratchData.deviceAddress = tlasScratchBufs_[f].alignedDeviceAddress;

    VkAccelerationStructureBuildRangeInfoKHR rangeInfo{};
    rangeInfo.primitiveCount = count;
    const VkAccelerationStructureBuildRangeInfoKHR* pRangeInfo = &rangeInfo;
    pfnCmdBuildAs_(cmd, 1U, &tlasBuild, &pRangeInfo);

    VkMemoryBarrier asToCompute{};
    asToCompute.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    asToCompute.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    asToCompute.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0U, 1U, &asToCompute, 0U, nullptr, 0U, nullptr);

    // 4. Upload per-frame UBO and dispatch shaders/rt_reflections_rq.comp (8x8 workgroups)
    RayReflectionParamsGpu ubo{};
    std::memcpy(ubo.invViewProj, invViewProj.m.data(), sizeof(ubo.invViewProj));
    ubo.cameraPosMaxDist[0] = cameraPos.x;
    ubo.cameraPosMaxDist[1] = cameraPos.y;
    ubo.cameraPosMaxDist[2] = cameraPos.z;
    ubo.cameraPosMaxDist[3] = kBubbleRadiusMeters;
    ubo.sunDirWetness[0] = sunDir.x;
    ubo.sunDirWetness[1] = sunDir.y;
    ubo.sunDirWetness[2] = sunDir.z;
    ubo.sunDirWetness[3] = rainWetness;
    ubo.sunColorAndLightCount[0] = sunColor.x;
    ubo.sunColorAndLightCount[1] = sunColor.y;
    ubo.sunColorAndLightCount[2] = sunColor.z;
    const uint32_t clampedLights = std::min(activeLightCount, 32U);
    std::memcpy(&ubo.sunColorAndLightCount[3], &clampedLights, sizeof(uint32_t));
    ubo.resAndFlags[0] = halfWidth;
    ubo.resAndFlags[1] = halfHeight;
    ubo.resAndFlags[2] = (enableRayQuery ? 1U : 0U) | ((enableRayQuery && enableSkyVisBounce) ? 2U : 0U);
    ubo.resAndFlags[3] = frameIndex;
    std::memcpy(ubo.drsFullUvBounds, drsFullUvBounds.data(), sizeof(ubo.drsFullUvBounds));
    std::memcpy(ubo.drsHalfUvBounds, drsHalfUvBounds.data(), sizeof(ubo.drsHalfUvBounds));
    std::memcpy(rtParamsUbos_[f].mapped, &ubo, sizeof(ubo));

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0U, 1U, &descSets_[f], 0U, nullptr);
    vkCmdDispatch(cmd, divUpRt(halfWidth, 8U), divUpRt(halfHeight, 8U), 1U);
}

void VulkanRayQueryContext::shutdown(VkDevice device) noexcept {
    if (device != VK_NULL_HANDLE) {
        if (pipeline_ != VK_NULL_HANDLE) {
            vkDestroyPipeline(device, pipeline_, nullptr);
        }
        if (pipelineLayout_ != VK_NULL_HANDLE) {
            vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
        }
        if (descPool_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(device, descPool_, nullptr);
        }
        if (descLayout_ != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device, descLayout_, nullptr);
        }
        if (pfnDestroyAs_ != nullptr) {
            for (uint32_t f = 0U; f < kFramesInFlight; ++f) {
                if (tlas_[f] != VK_NULL_HANDLE) pfnDestroyAs_(device, tlas_[f], nullptr);
            }
            for (uint32_t i = 0U; i < kMaxArenaBlasSlots; ++i) {
                if (arenaBlas_[i] != VK_NULL_HANDLE) {
                    pfnDestroyAs_(device, arenaBlas_[i], nullptr);
                }
            }
            if (vehicleBlas_ != VK_NULL_HANDLE) pfnDestroyAs_(device, vehicleBlas_, nullptr);
            if (cityBlas_ != VK_NULL_HANDLE) pfnDestroyAs_(device, cityBlas_, nullptr);
        }
        for (uint32_t i = 0U; i < kMaxArenaBlasSlots; ++i) {
            destroyRtBuffer(device, arenaBlasBufs_[i]);
        }
        for (uint32_t f = 0U; f < kFramesInFlight; ++f) {
            destroyRtBuffer(device, arenaBlasScratchBufs_[f]);
        }
        for (uint32_t f = 0U; f < kFramesInFlight; ++f) {
            destroyRtBuffer(device, rtParamsUbos_[f]);
            destroyRtBuffer(device, tlasInstancesBufs_[f]);
            destroyRtBuffer(device, tlasScratchBufs_[f]);
            destroyRtBuffer(device, tlasBufs_[f]);
        }
        destroyRtBuffer(device, vehicleBlasBuf_);
        destroyRtBuffer(device, cityBlasBuf_);
    }
    if (budgetRef_ != nullptr) {
        rtBudgetTracker_.releaseAll(*budgetRef_);
        budgetRef_ = nullptr;
    }
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descPool_ = VK_NULL_HANDLE;
    descLayout_ = VK_NULL_HANDLE;
    descSets_.fill(VK_NULL_HANDLE);
    tlas_.fill(VK_NULL_HANDLE);
    vehicleBlas_ = VK_NULL_HANDLE;
    cityBlas_ = VK_NULL_HANDLE;
    arenaBlas_.fill(VK_NULL_HANDLE);
    arenaBlasAddrs_.fill(0ULL);
    arenaVbAddr_ = 0ULL;
    arenaIbAddr_ = 0ULL;
    allocatedArenaBlasSlots_ = 0U;
    arenaBlasPlanner_.reset();
    cityBlasAddr_ = 0ULL;
    vehicleBlasAddr_ = 0ULL;
    lastInstanceCount_ = 0U;
    ready_ = false;
}

} // namespace ryokuen::graphics
