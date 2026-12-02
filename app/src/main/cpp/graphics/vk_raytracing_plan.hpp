#pragma once

#include "../core/math.hpp"
#include "../world/dynamic_entities.hpp"
#include "vk_geometry_arena.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace ryokuen::graphics {

struct RtBubbleInstanceEntry {
    uint32_t entityType{0U}; // 0=vehicle, 1=pedestrian
    uint32_t sourceIndex{0U};
    float distanceMeters{0.0f};
    float rowMajor3x4[12]{};
};

struct RtBubbleSelection {
    std::vector<RtBubbleInstanceEntry> dynamicInstances;
    uint32_t totalEvaluated{0U};
    uint32_t culledOutsideBubble{0U};
};

// Host-testable 35m Dynamic Bubble TLAS Selector (Q55:A)
// Filters dynamic vehicles & pedestrians to a strict thermal-safe radius around the camera,
// clamping total TLAS instances to kMaxDynamicRtInstances to bound mobile BVH rebuild time.
inline RtBubbleSelection selectRayQueryBubbleInstances(
    const math::Vec3& cameraPos,
    float maxRadiusMeters,
    uint32_t maxDynamicInstances,
    const std::vector<world::DynamicInstanceGpu>& vehicles,
    const std::vector<world::DynamicInstanceGpu>& pedestrians) {
    RtBubbleSelection out{};
    const float radius = std::clamp(maxRadiusMeters, 5.0f, 60.0f);
    const uint32_t cap = std::min(maxDynamicInstances, 32U);

    auto collect = [&](uint32_t entityType, const std::vector<world::DynamicInstanceGpu>& list) {
        for (uint32_t i = 0U; i < static_cast<uint32_t>(list.size()); ++i) {
            ++out.totalEvaluated;
            const auto& inst = list[i];
            // Column-major mat4 translation lives in indices 12, 13, 14
            const math::Vec3 pos{inst.currModel[12], inst.currModel[13], inst.currModel[14]};
            const float dist = math::length(pos - cameraPos);
            if (dist > radius) {
                ++out.culledOutsideBubble;
                continue;
            }
            RtBubbleInstanceEntry e{};
            e.entityType = entityType;
            e.sourceIndex = i;
            e.distanceMeters = dist;
            // Convert column-major 4x4 to Vulkan VkTransformMatrixKHR row-major 3x4
            e.rowMajor3x4[0]  = inst.currModel[0];  e.rowMajor3x4[1]  = inst.currModel[4];
            e.rowMajor3x4[2]  = inst.currModel[8];  e.rowMajor3x4[3]  = inst.currModel[12];
            e.rowMajor3x4[4]  = inst.currModel[1];  e.rowMajor3x4[5]  = inst.currModel[5];
            e.rowMajor3x4[6]  = inst.currModel[9];  e.rowMajor3x4[7]  = inst.currModel[13];
            e.rowMajor3x4[8]  = inst.currModel[2];  e.rowMajor3x4[9]  = inst.currModel[6];
            e.rowMajor3x4[10] = inst.currModel[10]; e.rowMajor3x4[11] = inst.currModel[14];
            out.dynamicInstances.push_back(e);
        }
    };

    collect(0U, vehicles);
    collect(1U, pedestrians);

    std::sort(out.dynamicInstances.begin(), out.dynamicInstances.end(),
              [](const RtBubbleInstanceEntry& a, const RtBubbleInstanceEntry& b) {
                  return a.distanceMeters < b.distanceMeters;
              });
    if (out.dynamicInstances.size() > cap) {
        out.culledOutsideBubble += static_cast<uint32_t>(out.dynamicInstances.size() - cap);
        out.dynamicInstances.resize(cap);
    }
    return out;
}

// Host-testable 9-Slot Async Arena BLAS Budget Planner (Phase 6 / Q74:A)
// Schedules at most 1 closest unbuilt/stale arena cell BLAS build per frame while strictly
// enforcing a hard memory ceiling to stay safe under Android 17 MemoryLimiter.
struct ArenaBlasBuildJob {
    uint32_t slotIndex{0U};
    uint64_t cellKey{0ULL};
    uint32_t vertexCount{0U};
    uint32_t indexCount{0U};
    uint64_t vertexByteOffset{0ULL};
    uint64_t indexByteOffset{0ULL};
    float distanceMeters{0.0f};
};

struct ArenaBlasSlotRecord {
    bool built{false};
    bool retired{false};
    uint64_t cellKey{0ULL};
    uint32_t indexCount{0U};
    uint64_t estimatedAsBytes{0ULL};
    uint64_t lastBuiltFrame{0ULL};
    uint64_t retiredAtFrame{0ULL};
};

class ArenaBlasBudgetPlanner {
public:
    static constexpr uint32_t kSlotCount = GeometryArenaPlanner::kSlotCount;
    static constexpr uint64_t kQuarantineFrames = 2ULL; // Matches kFramesInFlight=2 to protect in-flight TLAS reads
    static constexpr uint64_t kMaxArenaBlasTotalBytes = 16ULL * 1024ULL * 1024ULL; // 16 MiB cap

    void reset() noexcept {
        records_.fill(ArenaBlasSlotRecord{});
        totalBuilds_ = 0ULL;
        totalInvalidations_ = 0ULL;
    }

    // Returns up to maxBuildsPerFrame (default 1) closest resident arena slots needing BLAS build.
    std::vector<ArenaBlasBuildJob> planBuilds(
        const math::Vec3& cameraPos,
        const std::array<ArenaSlotState, kSlotCount>& arenaSlots,
        uint64_t frameTick,
        uint32_t maxBuildsPerFrame = 1U,
        uint32_t maxSupportedSlots = kSlotCount) {
        const uint32_t slotLimit = std::min(maxSupportedSlots, kSlotCount);

        // 0. Graduate retired BLAS slots once kQuarantineFrames have elapsed since invalidation
        for (auto& r : records_) {
            if (r.retired && frameTick >= r.retiredAtFrame &&
                (frameTick - r.retiredAtFrame) >= kQuarantineFrames) {
                r = ArenaBlasSlotRecord{};
            }
        }

        // 1. Invalidate any BLAS slot whose GeometryArena cell was evicted or replaced into quarantine
        uint64_t residentBytes = 0ULL;
        for (uint32_t i = 0U; i < kSlotCount; ++i) {
            const auto& a = arenaSlots[i];
            auto& r = records_[i];
            const bool matches = (i < slotLimit) && a.occupied && (a.indexCount >= 3U) &&
                                 r.built && (r.cellKey == a.cellKey) && (r.indexCount == a.indexCount);
            if (r.built && !matches) {
                r = ArenaBlasSlotRecord{};
                r.retired = true;
                r.retiredAtFrame = frameTick;
                ++totalInvalidations_;
            } else if (r.built) {
                residentBytes += r.estimatedAsBytes;
            }
        }

        // 2. Gather unbuilt, non-quarantined resident arena slots sorted by distance to camera (closest first)
        struct Pending {
            uint32_t slot;
            float dist;
            uint64_t estBytes;
        };
        std::vector<Pending> pending;
        pending.reserve(slotLimit);
        for (uint32_t i = 0U; i < slotLimit; ++i) {
            const auto& a = arenaSlots[i];
            if (!a.occupied || a.vertexCount == 0U || a.indexCount < 3U ||
                records_[i].built || records_[i].retired) {
                continue;
            }
            const math::Vec3 center{
                static_cast<float>(a.coord.x) * world::WorldStreamer::kCellSizeMeters,
                0.0f,
                static_cast<float>(a.coord.z) * world::WorldStreamer::kCellSizeMeters
            };
            const uint64_t estBytes = static_cast<uint64_t>(a.indexCount) * 24ULL;
            pending.push_back({i, math::length(center - cameraPos), estBytes});
        }
        std::sort(pending.begin(), pending.end(), [](const Pending& lhs, const Pending& rhs) {
            if (lhs.dist != rhs.dist) {
                return lhs.dist < rhs.dist;
            }
            return lhs.slot < rhs.slot;
        });

        const uint32_t budget = std::max(maxBuildsPerFrame, 1U);
        std::vector<ArenaBlasBuildJob> jobs;
        jobs.reserve(std::min<size_t>(pending.size(), budget));
        for (const auto& p : pending) {
            if (jobs.size() >= budget) {
                break;
            }
            if (residentBytes + p.estBytes > kMaxArenaBlasTotalBytes) {
                continue;
            }
            const auto& a = arenaSlots[p.slot];
            ArenaBlasBuildJob job{};
            job.slotIndex = p.slot;
            job.cellKey = a.cellKey;
            job.vertexCount = a.vertexCount;
            job.indexCount = a.indexCount;
            job.vertexByteOffset = static_cast<uint64_t>(p.slot) * GeometryArenaPlanner::kSlotVertexStrideBytes;
            job.indexByteOffset = static_cast<uint64_t>(p.slot) * GeometryArenaPlanner::kSlotIndexStrideBytes;
            job.distanceMeters = p.dist;

            records_[p.slot].built = true;
            records_[p.slot].retired = false;
            records_[p.slot].cellKey = a.cellKey;
            records_[p.slot].indexCount = a.indexCount;
            records_[p.slot].estimatedAsBytes = p.estBytes;
            records_[p.slot].lastBuiltFrame = frameTick;
            records_[p.slot].retiredAtFrame = 0ULL;
            residentBytes += p.estBytes;
            ++totalBuilds_;
            jobs.push_back(job);
        }
        return jobs;
    }

    [[nodiscard]] const std::array<ArenaBlasSlotRecord, kSlotCount>& records() const noexcept { return records_; }
    [[nodiscard]] uint32_t builtSlotCount() const noexcept {
        uint32_t n = 0U;
        for (const auto& r : records_) {
            if (r.built) ++n;
        }
        return n;
    }
    [[nodiscard]] uint32_t quarantinedSlotCount() const noexcept {
        uint32_t n = 0U;
        for (const auto& r : records_) {
            if (r.retired) ++n;
        }
        return n;
    }
    [[nodiscard]] uint64_t estimatedResidentBytes() const noexcept {
        uint64_t bytes = 0ULL;
        for (const auto& r : records_) {
            if (r.built) bytes += r.estimatedAsBytes;
        }
        return bytes;
    }
    [[nodiscard]] uint64_t totalBuilds() const noexcept { return totalBuilds_; }
    [[nodiscard]] uint64_t totalInvalidations() const noexcept { return totalInvalidations_; }

private:
    std::array<ArenaBlasSlotRecord, kSlotCount> records_{};
    uint64_t totalBuilds_{0ULL};
    uint64_t totalInvalidations_{0ULL};
};

// Phase 18 (Q139:A / Idea 2): Host-Testable Vulkan VK_KHR_acceleration_structure Scratch Alignment Contract.
// Satisfies VUID-vkCmdBuildAccelerationStructuresKHR-pInfos-03804 (minAccelerationStructureScratchOffsetAlignment)
// with overflow-safe 64-bit arithmetic verified under host ASan/UBSan across arbitrary power-of-two alignments.
struct RtAlignedScratchPlan {
    bool valid{false};
    uint64_t requiredBytes{0ULL};
    uint64_t alignmentBytes{256ULL};
    uint64_t allocBytes{0ULL};
};

[[nodiscard]] inline uint64_t normalizePowerOfTwoAlignment(uint64_t align) noexcept {
    if (align <= 1ULL) {
        return 1ULL;
    }
    if ((align & (align - 1ULL)) == 0ULL) {
        return align;
    }
    uint64_t p = 1ULL;
    while (p < align) {
        if (p > (UINT64_MAX / 2ULL)) {
            return 0ULL; // Overflow
        }
        p <<= 1ULL;
    }
    return p;
}

[[nodiscard]] inline uint64_t alignDeviceAddressUp(uint64_t baseAddress, uint64_t alignmentBytes) noexcept {
    if (baseAddress == 0ULL) {
        return 0ULL;
    }
    const uint64_t align = normalizePowerOfTwoAlignment(alignmentBytes);
    if (align == 0ULL) {
        return 0ULL;
    }
    const uint64_t mask = align - 1ULL;
    if (baseAddress > (UINT64_MAX - mask)) {
        return 0ULL;
    }
    return (baseAddress + mask) & ~mask;
}

[[nodiscard]] inline RtAlignedScratchPlan computeAlignedScratchPlan(uint64_t requiredBytes,
                                                                    uint64_t minScratchAlignment) noexcept {
    RtAlignedScratchPlan out{};
    const uint64_t req = std::max<uint64_t>(requiredBytes, 256ULL);
    const uint64_t align = normalizePowerOfTwoAlignment(std::max<uint64_t>(minScratchAlignment, 1ULL));
    if (align == 0ULL) {
        return out;
    }
    const uint64_t pad = align - 1ULL;
    if (req > (UINT64_MAX - pad)) {
        return out;
    }
    out.valid = true;
    out.requiredBytes = req;
    out.alignmentBytes = align;
    out.allocBytes = req + pad;
    return out;
}

struct BoundedArenaBlasPoolPlan {
    bool valid{false};
    uint32_t slotCount{0U};
    uint64_t totalScratchBytes{0ULL};
    uint64_t totalPoolBytes{0ULL};
};

[[nodiscard]] inline BoundedArenaBlasPoolPlan computeBoundedArenaBlasBudget(
    uint64_t perSlotAsBytes,
    uint64_t perFrameScratchAllocBytes,
    uint32_t framesInFlight,
    uint32_t maxSlots,
    uint64_t budgetCapBytes) noexcept {
    BoundedArenaBlasPoolPlan out{};
    if (perSlotAsBytes == 0ULL || perFrameScratchAllocBytes == 0ULL || framesInFlight == 0U || maxSlots == 0U) {
        return out;
    }
    if (perFrameScratchAllocBytes > (UINT64_MAX / static_cast<uint64_t>(framesInFlight))) {
        return out;
    }
    const uint64_t totalScratch = perFrameScratchAllocBytes * static_cast<uint64_t>(framesInFlight);
    if (totalScratch > budgetCapBytes) {
        return out;
    }
    const uint64_t remaining = budgetCapBytes - totalScratch;
    const uint64_t fitSlots = remaining / perSlotAsBytes;
    if (fitSlots == 0ULL) {
        return out;
    }
    const uint32_t chosenSlots = static_cast<uint32_t>(std::min<uint64_t>(fitSlots, maxSlots));
    out.valid = true;
    out.slotCount = chosenSlots;
    out.totalScratchBytes = totalScratch;
    out.totalPoolBytes = totalScratch + static_cast<uint64_t>(chosenSlots) * perSlotAsBytes;
    return out;
}

} // namespace ryokuen::graphics
