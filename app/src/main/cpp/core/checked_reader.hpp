#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace ryokuen::security {

// Hardened zero-UB binary reader enforcing strict bounds and integer-overflow checks.
// Used for external glTF/KTX2 metadata, SPIR-V headers, and versioned save payloads.
class CheckedBufferReader {
public:
    explicit CheckedBufferReader(std::span<const std::byte> data) noexcept : data_(data) {}

    [[nodiscard]] size_t size() const noexcept { return data_.size(); }
    [[nodiscard]] size_t offset() const noexcept { return offset_; }
    [[nodiscard]] size_t remaining() const noexcept { return data_.size() - offset_; }

    bool seek(size_t newOffset) noexcept {
        if (newOffset > data_.size()) {
            return false;
        }
        offset_ = newOffset;
        return true;
    }

    bool skip(size_t count) noexcept {
        if (count > remaining()) {
            return false;
        }
        offset_ += count;
        return true;
    }

    template <typename T>
        requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
    bool readPod(T& out) noexcept {
        if (sizeof(T) > remaining()) {
            return false;
        }
        auto* dst = reinterpret_cast<std::byte*>(&out);
        for (size_t i = 0; i < sizeof(T); ++i) {
            dst[i] = data_[offset_ + i];
        }
        offset_ += sizeof(T);
        return true;
    }

    bool readBytes(std::span<std::byte> dst) noexcept {
        if (dst.size() > remaining()) {
            return false;
        }
        for (size_t i = 0; i < dst.size(); ++i) {
            dst[i] = data_[offset_ + i];
        }
        offset_ += dst.size();
        return true;
    }

    // Overflow-safe array slice reservation check before allocating asset buffers
    static bool checkedArrayBytes(size_t elementCount, size_t elementSize, size_t maxAllowedBytes, size_t& outBytes) noexcept {
        if (elementSize == 0U) {
            outBytes = 0U;
            return true;
        }
        if (elementCount > (std::numeric_limits<size_t>::max() / elementSize)) {
            return false;
        }
        const size_t total = elementCount * elementSize;
        if (total > maxAllowedBytes) {
            return false;
        }
        outBytes = total;
        return true;
    }

    // Strict asset-relative path validation preventing path traversal attacks
    static bool isSafeRelativeAssetPath(std::string_view relPath) noexcept {
        if (relPath.empty() || relPath.size() > 256U) {
            return false;
        }
        if (relPath.front() == '/' || relPath.front() == '\\') {
            return false;
        }
        for (size_t i = 0; i < relPath.size(); ++i) {
            const char c = relPath[i];
            if (c == '\0' || c == '\\' || c == ':') {
                return false;
            }
            if (c == '.' && i + 1U < relPath.size() && relPath[i + 1U] == '.') {
                return false;
            }
        }
        return true;
    }

private:
    std::span<const std::byte> data_;
    size_t offset_{0U};
};

} // namespace ryokuen::security
