#pragma once

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ryokuen::ecs {

// Generation-tagged entity handle preventing use-after-free / stale handle aliasing
struct Entity {
    uint32_t index{0U};
    uint32_t generation{0U};

    constexpr bool operator==(const Entity& other) const noexcept = default;
};

constexpr Entity kNullEntity{0U, 0U};

// Pure generation advancement contract (Q141:A / Idea 3):
// Returns false and permanently retires the slot once generation reaches UINT32_MAX,
// guaranteeing a recycled slot can NEVER wrap to 0 (kNullEntity) or alias stale handles.
[[nodiscard]] inline bool advanceEntityGenerationOrRetire(uint32_t currentGen, uint32_t& outNextGen) noexcept {
    if (currentGen == 0U || currentGen == std::numeric_limits<uint32_t>::max()) {
        outNextGen = std::numeric_limits<uint32_t>::max();
        return false;
    }
    outNextGen = currentGen + 1U;
    return true;
}

class Registry {
public:
    static constexpr uint32_t kMaxEntities = 1048576U;
    static constexpr uint32_t kInvalidDenseIndex = std::numeric_limits<uint32_t>::max();

    Entity create() {
        uint32_t idx = 0U;
        if (!freeIndices_.empty()) {
            idx = freeIndices_.back();
            freeIndices_.pop_back();
            alive_[idx] = 1U;
            ++aliveCount_;
            return {idx, generations_[idx]};
        }
        if (generations_.empty()) {
            generations_.push_back(0U);
            alive_.push_back(0U);
        }
        if (generations_.size() >= kMaxEntities) {
            return kNullEntity;
        }
        idx = static_cast<uint32_t>(generations_.size());
        generations_.push_back(1U);
        alive_.push_back(1U);
        ++aliveCount_;
        return {idx, 1U};
    }

    bool isAlive(Entity e) const noexcept {
        if (e.index == 0U || e.generation == 0U || e.index >= generations_.size()) {
            return false;
        }
        return alive_[e.index] != 0U && generations_[e.index] == e.generation;
    }

    bool destroy(Entity e) {
        if (!isAlive(e)) {
            return false;
        }
        alive_[e.index] = 0U;
        if (aliveCount_ > 0U) {
            --aliveCount_;
        }
        for (auto& [typeKey, pool] : pools_) {
            pool->remove(e.index);
        }
        uint32_t nextGen = 0U;
        if (advanceEntityGenerationOrRetire(generations_[e.index], nextGen)) {
            generations_[e.index] = nextGen;
            freeIndices_.push_back(e.index);
        } else {
            generations_[e.index] = nextGen;
            ++retiredSlotCount_;
        }
        return true;
    }

    template <typename T, typename... Args>
    T* emplace(Entity e, Args&&... args) {
        if (!isAlive(e)) {
            return nullptr;
        }
        return &getOrCreatePool<T>().emplace(e.index, std::forward<Args>(args)...);
    }

    template <typename T>
    T* get(Entity e) {
        if (!isAlive(e)) {
            return nullptr;
        }
        auto* pool = findPool<T>();
        return pool ? pool->find(e.index) : nullptr;
    }

    template <typename T>
    const T* get(Entity e) const {
        if (!isAlive(e)) {
            return nullptr;
        }
        const auto* pool = findPool<T>();
        return pool ? pool->find(e.index) : nullptr;
    }

    // Reverse dense iteration makes calling destroy(currentEntity) inside fn swap-and-pop safe without skipping elements.
    template <typename T, typename Fn>
    void each(Fn&& fn) {
        auto* pool = findPool<T>();
        if (!pool) return;
        for (size_t rev = pool->denseEntities.size(); rev > 0U; --rev) {
            const size_t i = rev - 1U;
            if (i >= pool->denseEntities.size()) {
                continue;
            }
            const uint32_t idx = pool->denseEntities[i];
            if (idx < alive_.size() && alive_[idx] != 0U) {
                fn(Entity{idx, generations_[idx]}, pool->denseData[i]);
            }
        }
    }

    [[nodiscard]] size_t aliveCount() const noexcept { return aliveCount_; }
    [[nodiscard]] size_t retiredSlotCount() const noexcept { return retiredSlotCount_; }

private:
    static uint32_t nextTypeId() noexcept {
        static std::atomic<uint32_t> counter{1U};
        return counter.fetch_add(1U, std::memory_order_relaxed);
    }

    template <typename T>
    static uint32_t typeId() noexcept {
        static const uint32_t id = nextTypeId();
        return id;
    }

    struct IPool {
        virtual ~IPool() = default;
        virtual void remove(uint32_t entityIndex) = 0;
    };

    // Zero-node flat dense/sparse-set pool (eliminates per-component std::unordered_map heap allocations)
    template <typename T>
    struct SparsePool final : IPool {
        std::vector<uint32_t> denseEntities;
        std::vector<T> denseData;
        std::vector<uint32_t> sparse;

        template <typename... Args>
        T& emplace(uint32_t entityIndex, Args&&... args) {
            if (entityIndex < sparse.size() && sparse[entityIndex] != kInvalidDenseIndex) {
                const uint32_t denseIdx = sparse[entityIndex];
                denseData[denseIdx] = T{std::forward<Args>(args)...};
                return denseData[denseIdx];
            }
            if (entityIndex >= sparse.size()) {
                sparse.resize(static_cast<size_t>(entityIndex) + 1U, kInvalidDenseIndex);
            }
            const uint32_t pos = static_cast<uint32_t>(denseData.size());
            denseEntities.push_back(entityIndex);
            denseData.emplace_back(std::forward<Args>(args)...);
            sparse[entityIndex] = pos;
            return denseData.back();
        }

        T* find(uint32_t entityIndex) noexcept {
            if (entityIndex >= sparse.size()) return nullptr;
            const uint32_t denseIdx = sparse[entityIndex];
            return (denseIdx != kInvalidDenseIndex) ? &denseData[denseIdx] : nullptr;
        }

        const T* find(uint32_t entityIndex) const noexcept {
            if (entityIndex >= sparse.size()) return nullptr;
            const uint32_t denseIdx = sparse[entityIndex];
            return (denseIdx != kInvalidDenseIndex) ? &denseData[denseIdx] : nullptr;
        }

        void remove(uint32_t entityIndex) override {
            if (entityIndex >= sparse.size()) return;
            const uint32_t idx = sparse[entityIndex];
            if (idx == kInvalidDenseIndex) return;
            const uint32_t last = static_cast<uint32_t>(denseData.size() - 1U);
            if (idx != last) {
                denseData[idx] = std::move(denseData[last]);
                const uint32_t movedEntity = denseEntities[last];
                denseEntities[idx] = movedEntity;
                sparse[movedEntity] = idx;
            }
            denseData.pop_back();
            denseEntities.pop_back();
            sparse[entityIndex] = kInvalidDenseIndex;
        }
    };

    template <typename T>
    SparsePool<T>& getOrCreatePool() {
        const uint32_t key = typeId<T>();
        auto it = pools_.find(key);
        if (it == pools_.end()) {
            auto ptr = std::make_unique<SparsePool<T>>();
            auto* raw = ptr.get();
            pools_.emplace(key, std::move(ptr));
            return *raw;
        }
        return *static_cast<SparsePool<T>*>(it->second.get());
    }

    template <typename T>
    SparsePool<T>* findPool() noexcept {
        auto it = pools_.find(typeId<T>());
        return (it != pools_.end()) ? static_cast<SparsePool<T>*>(it->second.get()) : nullptr;
    }

    template <typename T>
    const SparsePool<T>* findPool() const noexcept {
        auto it = pools_.find(typeId<T>());
        return (it != pools_.end()) ? static_cast<const SparsePool<T>*>(it->second.get()) : nullptr;
    }

    std::vector<uint32_t> generations_;
    std::vector<uint8_t> alive_;
    std::vector<uint32_t> freeIndices_;
    std::unordered_map<uint32_t, std::unique_ptr<IPool>> pools_;
    size_t aliveCount_{0U};
    size_t retiredSlotCount_{0U};
};

} // namespace ryokuen::ecs
