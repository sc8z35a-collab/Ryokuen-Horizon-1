#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>

namespace ryokuen::core {

enum class MemoryCategory : uint8_t {
    Geometry = 0,
    Textures = 1,
    RenderTargets = 2,
    StreamingCache = 3,
    GameplayEcs = 4,
    Count = 5
};

enum class TrimLevel : uint8_t {
    None = 0,
    Moderate = 1,   // TRIM_MEMORY_RUNNING_MODERATE / UI_HIDDEN
    Low = 2,        // TRIM_MEMORY_RUNNING_LOW / BACKGROUND
    Critical = 3    // TRIM_MEMORY_RUNNING_CRITICAL / COMPLETE
};

struct TrimAction {
    bool evictStreamingCache{false};
    bool dropNonVisibleCells{false};
    int32_t textureMipBiasDelta{0};
    float renderScaleCap{1.0f};
};

// Enforces hard RAM/VRAM caps for Android 17 App Memory Limits & HyperOS LMK resilience.
class MemoryBudgetManager {
public:
    // Default Phase 1 hard cap: 768 MiB; dynamically bounded by <=45% of device RAM.
    explicit MemoryBudgetManager(uint64_t totalDeviceRamBytes, uint64_t appHardCapBytes = 768ULL * 1024ULL * 1024ULL) noexcept {
        const uint64_t ratioCap = (totalDeviceRamBytes * 45ULL) / 100ULL;
        hardCapBytes_ = (ratioCap > 0ULL) ? std::min(appHardCapBytes, ratioCap) : appHardCapBytes;
        usageBytes_.fill(0ULL);
    }

    [[nodiscard]] uint64_t hardCapBytes() const noexcept { return hardCapBytes_; }

    [[nodiscard]] uint64_t totalUsedBytes() const noexcept {
        uint64_t sum = 0ULL;
        for (uint64_t v : usageBytes_) {
            sum += v;
        }
        return sum;
    }

    [[nodiscard]] uint64_t categoryBytes(MemoryCategory cat) const noexcept {
        return usageBytes_[static_cast<size_t>(cat)];
    }

    bool tryAllocate(MemoryCategory cat, uint64_t bytes) noexcept {
        const uint64_t used = totalUsedBytes();
        if (bytes > hardCapBytes_ || used > (hardCapBytes_ - bytes)) {
            return false;
        }
        usageBytes_[static_cast<size_t>(cat)] += bytes;
        return true;
    }

    void release(MemoryCategory cat, uint64_t bytes) noexcept {
        auto& slot = usageBytes_[static_cast<size_t>(cat)];
        slot = (bytes >= slot) ? 0ULL : (slot - bytes);
    }

    [[nodiscard]] float utilizationRatio() const noexcept {
        if (hardCapBytes_ == 0ULL) return 1.0f;
        return static_cast<float>(static_cast<double>(totalUsedBytes()) / static_cast<double>(hardCapBytes_));
    }

    [[nodiscard]] TrimAction evaluateTrim(TrimLevel level) const noexcept {
        TrimAction act{};
        const float util = utilizationRatio();
        if (level == TrimLevel::Critical || util >= 0.92f) {
            act.evictStreamingCache = true;
            act.dropNonVisibleCells = true;
            act.textureMipBiasDelta = 2;
            act.renderScaleCap = 0.72f;
        } else if (level == TrimLevel::Low || util >= 0.80f) {
            act.evictStreamingCache = true;
            act.dropNonVisibleCells = true;
            act.textureMipBiasDelta = 1;
            act.renderScaleCap = 0.85f;
        } else if (level == TrimLevel::Moderate || util >= 0.68f) {
            act.evictStreamingCache = true;
            act.textureMipBiasDelta = 0;
            act.renderScaleCap = 0.92f;
        }
        return act;
    }

private:
    uint64_t hardCapBytes_{0ULL};
    std::array<uint64_t, static_cast<size_t>(MemoryCategory::Count)> usageBytes_{};
};

// Phase 16 (Q129:A): Idempotent per-subsystem GPU budget ledger ensuring zero MemoryBudgetManager
// accounting leaks across renderer/arena shutdown, surface recreation, and partial init rollback.
class GpuBudgetTracker {
public:
    GpuBudgetTracker() noexcept {
        allocated_.fill(0ULL);
    }

    bool tryAllocate(MemoryBudgetManager& budget, MemoryCategory cat, uint64_t bytes) noexcept {
        const size_t idx = static_cast<size_t>(cat);
        if (idx >= allocated_.size()) {
            return false;
        }
        if (bytes == 0ULL) {
            return true;
        }
        if (bytes > (std::numeric_limits<uint64_t>::max() - allocated_[idx])) {
            return false;
        }
        if (!budget.tryAllocate(cat, bytes)) {
            return false;
        }
        allocated_[idx] += bytes;
        return true;
    }

    void releaseCategory(MemoryBudgetManager& budget, MemoryCategory cat) noexcept {
        const size_t idx = static_cast<size_t>(cat);
        if (idx >= allocated_.size()) {
            return;
        }
        const uint64_t bytes = allocated_[idx];
        if (bytes > 0ULL) {
            budget.release(cat, bytes);
            allocated_[idx] = 0ULL;
        }
    }

    void releaseAll(MemoryBudgetManager& budget) noexcept {
        for (size_t i = 0U; i < allocated_.size(); ++i) {
            if (allocated_[i] > 0ULL) {
                budget.release(static_cast<MemoryCategory>(i), allocated_[i]);
                allocated_[i] = 0ULL;
            }
        }
    }

    [[nodiscard]] uint64_t trackedCategoryBytes(MemoryCategory cat) const noexcept {
        const size_t idx = static_cast<size_t>(cat);
        return (idx < allocated_.size()) ? allocated_[idx] : 0ULL;
    }

    [[nodiscard]] uint64_t trackedTotalBytes() const noexcept {
        uint64_t sum = 0ULL;
        for (uint64_t v : allocated_) {
            sum += v;
        }
        return sum;
    }

private:
    std::array<uint64_t, static_cast<size_t>(MemoryCategory::Count)> allocated_{};
};

struct AndroidTrimPolicyAction {
    TrimLevel mappedLevel{TrimLevel::None};
    bool evictStreamingCache{false};
    bool flushPsoCache{false};
    bool notifyMemoryAnomaly{false};
    bool shrinkScratchBuffers{false};
};

// Android 15-17 (API 35-37) ComponentCallbacks2.onTrimMemory constants:
// - TRIM_MEMORY_UI_HIDDEN (20): UI no longer visible -> evict reconstructible streaming cache &
//   persist PSO cache while preserving warm resume quality tier (no forced anomaly downgrade).
// - TRIM_MEMORY_BACKGROUND (40+): Background LMK / Android 17 Memory Limiter candidate ->
//   aggressive eviction, PSO persistence, scratch shrink, and RenderGraphGovernor anomaly step-down.
// - Legacy < 20 (RUNNING_MODERATE=5, RUNNING_LOW=10, RUNNING_CRITICAL=15) remain safely mapped.
[[nodiscard]] inline AndroidTrimPolicyAction evaluateAndroidTrimMemory(int32_t androidTrimLevel) noexcept {
    AndroidTrimPolicyAction out{};
    if (androidTrimLevel >= 40) {
        out.mappedLevel = TrimLevel::Critical;
        out.evictStreamingCache = true;
        out.flushPsoCache = true;
        out.notifyMemoryAnomaly = true;
        out.shrinkScratchBuffers = true;
    } else if (androidTrimLevel >= 20) {
        out.mappedLevel = TrimLevel::Moderate;
        out.evictStreamingCache = true;
        out.flushPsoCache = true;
        out.notifyMemoryAnomaly = false;
        out.shrinkScratchBuffers = false;
    } else if (androidTrimLevel >= 15) {
        out.mappedLevel = TrimLevel::Critical;
        out.evictStreamingCache = true;
        out.flushPsoCache = true;
        out.notifyMemoryAnomaly = true;
        out.shrinkScratchBuffers = true;
    } else if (androidTrimLevel >= 10) {
        out.mappedLevel = TrimLevel::Low;
        out.evictStreamingCache = true;
        out.flushPsoCache = false;
        out.notifyMemoryAnomaly = false;
        out.shrinkScratchBuffers = false;
    } else if (androidTrimLevel >= 5) {
        out.mappedLevel = TrimLevel::Moderate;
        out.evictStreamingCache = true;
        out.flushPsoCache = false;
        out.notifyMemoryAnomaly = false;
        out.shrinkScratchBuffers = false;
    }
    return out;
}

} // namespace ryokuen::core
