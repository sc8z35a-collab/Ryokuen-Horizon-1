#pragma once

#include <atomic>
#include <cstdint>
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

class Registry {
public:
    Entity create() {
        uint32_t idx = 0U;
        if (!freeIndices_.empty()) {
            idx = freeIndices_.back();
            freeIndices_.pop_back();
            alive_[idx] = true;
            return {idx, generations_[idx]};
        }
        if (generations_.empty()) {
            generations_.push_back(0U);
            alive_.push_back(false);
        }
        idx = static_cast<uint32_t>(generations_.size());
        generations_.push_back(1U);
        alive_.push_back(true);
        return {idx, 1U};
    }

    bool isAlive(Entity e) const noexcept {
        if (e.index == 0U || e.index >= generations_.size()) {
            return false;
        }
        return alive_[e.index] && generations_[e.index] == e.generation;
    }

    bool destroy(Entity e) {
        if (!isAlive(e)) {
            return false;
        }
        alive_[e.index] = false;
        ++generations_[e.index];
        freeIndices_.push_back(e.index);
        for (auto& [typeKey, pool] : pools_) {
            pool->remove(e.index);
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

    template <typename T, typename Fn>
    void each(Fn&& fn) {
        auto* pool = findPool<T>();
        if (!pool) return;
        for (size_t i = 0; i < pool->denseEntities.size(); ++i) {
            const uint32_t idx = pool->denseEntities[i];
            if (idx < alive_.size() && alive_[idx]) {
                fn(Entity{idx, generations_[idx]}, pool->denseData[i]);
            }
        }
    }

    [[nodiscard]] size_t aliveCount() const noexcept {
        size_t count = 0U;
        for (bool a : alive_) {
            if (a) ++count;
        }
        return count;
    }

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

    template <typename T>
    struct SparsePool final : IPool {
        std::vector<uint32_t> denseEntities;
        std::vector<T> denseData;
        std::unordered_map<uint32_t, size_t> sparse;

        template <typename... Args>
        T& emplace(uint32_t entityIndex, Args&&... args) {
            auto it = sparse.find(entityIndex);
            if (it != sparse.end()) {
                denseData[it->second] = T{std::forward<Args>(args)...};
                return denseData[it->second];
            }
            const size_t pos = denseData.size();
            denseEntities.push_back(entityIndex);
            denseData.emplace_back(std::forward<Args>(args)...);
            sparse.emplace(entityIndex, pos);
            return denseData.back();
        }

        T* find(uint32_t entityIndex) {
            auto it = sparse.find(entityIndex);
            return (it != sparse.end()) ? &denseData[it->second] : nullptr;
        }

        const T* find(uint32_t entityIndex) const {
            auto it = sparse.find(entityIndex);
            return (it != sparse.end()) ? &denseData[it->second] : nullptr;
        }

        void remove(uint32_t entityIndex) override {
            auto it = sparse.find(entityIndex);
            if (it == sparse.end()) return;
            const size_t idx = it->second;
            const size_t last = denseData.size() - 1U;
            if (idx != last) {
                denseData[idx] = std::move(denseData[last]);
                const uint32_t movedEntity = denseEntities[last];
                denseEntities[idx] = movedEntity;
                sparse[movedEntity] = idx;
            }
            denseData.pop_back();
            denseEntities.pop_back();
            sparse.erase(it);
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
    SparsePool<T>* findPool() {
        auto it = pools_.find(typeId<T>());
        return (it != pools_.end()) ? static_cast<SparsePool<T>*>(it->second.get()) : nullptr;
    }

    template <typename T>
    const SparsePool<T>* findPool() const {
        auto it = pools_.find(typeId<T>());
        return (it != pools_.end()) ? static_cast<const SparsePool<T>*>(it->second.get()) : nullptr;
    }

    std::vector<uint32_t> generations_;
    std::vector<bool> alive_;
    std::vector<uint32_t> freeIndices_;
    std::unordered_map<uint32_t, std::unique_ptr<IPool>> pools_;
};

} // namespace ryokuen::ecs
