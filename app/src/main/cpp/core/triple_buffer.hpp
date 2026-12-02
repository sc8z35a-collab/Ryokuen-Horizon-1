#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace ryokuen::core {

// Phase 17 (Q135:A): Wait-free, zero-allocation SPSC 3-slot TripleBuffer for real-time audio/simulation exchange.
// Guarantees the producer (game thread) and consumer (AAudio RT callback) NEVER touch the same slot concurrently,
// eliminating 2-slot double-buffer torn-read data races regardless of producer/consumer cadence ratio.
template <typename T>
class TripleBuffer {
public:
    TripleBuffer() noexcept = default;

    explicit TripleBuffer(const T& initialValue) noexcept {
        slots_[0] = initialValue;
        slots_[1] = initialValue;
        slots_[2] = initialValue;
    }

    // Single-producer wait-free publish (game/main thread only)
    void write(const T& value) noexcept {
        slots_[backIdx_] = value;
        const uint8_t desired = static_cast<uint8_t>(backIdx_ | kDirtyBit);
        const uint8_t prev = middleState_.exchange(desired, std::memory_order_acq_rel);
        backIdx_ = static_cast<uint8_t>(prev & kIndexMask);
    }

    // Single-consumer wait-free acquire of the latest published snapshot (RT audio callback thread only)
    [[nodiscard]] const T& readLatest() noexcept {
        const uint8_t state = middleState_.load(std::memory_order_relaxed);
        if ((state & kDirtyBit) != 0U) {
            const uint8_t prev = middleState_.exchange(frontIdx_, std::memory_order_acq_rel);
            frontIdx_ = static_cast<uint8_t>(prev & kIndexMask);
        }
        return slots_[frontIdx_];
    }

    // Resets all 3 slots to a clean value when consumer is stopped (non-concurrent lifecycle only)
    void reset(const T& value) noexcept {
        slots_[0] = value;
        slots_[1] = value;
        slots_[2] = value;
        backIdx_ = 0U;
        frontIdx_ = 1U;
        middleState_.store(2U, std::memory_order_release);
    }

private:
    static constexpr uint8_t kIndexMask = 0x03U;
    static constexpr uint8_t kDirtyBit = 0x04U;

    std::array<T, 3> slots_{};
    uint8_t backIdx_{0U};
    uint8_t frontIdx_{1U};
    std::atomic<uint8_t> middleState_{2U};
};

} // namespace ryokuen::core
