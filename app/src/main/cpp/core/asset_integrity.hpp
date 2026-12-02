#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace ryokuen::security {

// Self-contained FIPS 180-4 SHA-256 implementation for startup asset integrity verification
// without adding external cryptographic library dependencies to native C++ code.
class Sha256 {
public:
    static constexpr size_t kDigestBytes = 32U;

    class Hasher {
    public:
        Hasher() noexcept = default;

        void update(std::span<const std::byte> data) noexcept {
            const auto* ptr = reinterpret_cast<const uint8_t*>(data.data());
            size_t remaining = data.size();
            totalBytes_ += static_cast<uint64_t>(remaining);

            if (bufferLen_ > 0U) {
                const size_t take = std::min(64U - bufferLen_, remaining);
                std::memcpy(buffer_.data() + bufferLen_, ptr, take);
                bufferLen_ += take;
                ptr += take;
                remaining -= take;
                if (bufferLen_ == 64U) {
                    compressBlock(buffer_.data());
                    bufferLen_ = 0U;
                }
            }
            while (remaining >= 64U) {
                compressBlock(ptr);
                ptr += 64U;
                remaining -= 64U;
            }
            if (remaining > 0U) {
                std::memcpy(buffer_.data(), ptr, remaining);
                bufferLen_ = remaining;
            }
        }

        void updateBytes(const uint8_t* ptr, size_t len) noexcept {
            if (ptr == nullptr || len == 0U) {
                return;
            }
            update(std::span<const std::byte>(reinterpret_cast<const std::byte*>(ptr), len));
        }

        [[nodiscard]] std::array<uint8_t, kDigestBytes> finalize() noexcept {
            uint8_t tail[128]{};
            if (bufferLen_ > 0U) {
                std::memcpy(tail, buffer_.data(), bufferLen_);
            }
            tail[bufferLen_] = 0x80U;
            const size_t padBlocks = (bufferLen_ < 56U) ? 1U : 2U;
            const uint64_t bitLen = totalBytes_ * 8ULL;
            const size_t lenOffset = padBlocks * 64U - 8U;
            for (size_t i = 0; i < 8U; ++i) {
                tail[lenOffset + i] = static_cast<uint8_t>((bitLen >> (56U - i * 8U)) & 0xFFULL);
            }
            for (size_t p = 0; p < padBlocks; ++p) {
                compressBlock(tail + p * 64U);
            }

            std::array<uint8_t, kDigestBytes> out{};
            for (size_t i = 0; i < 8U; ++i) {
                out[i * 4U]     = static_cast<uint8_t>((h_[i] >> 24U) & 0xFFU);
                out[i * 4U + 1] = static_cast<uint8_t>((h_[i] >> 16U) & 0xFFU);
                out[i * 4U + 2] = static_cast<uint8_t>((h_[i] >> 8U) & 0xFFU);
                out[i * 4U + 3] = static_cast<uint8_t>(h_[i] & 0xFFU);
            }
            return out;
        }

    private:
        static constexpr uint32_t rotr(uint32_t x, uint32_t n) noexcept {
            return (x >> n) | (x << (32U - n));
        }

        void compressBlock(const uint8_t block[64]) noexcept {
            static constexpr std::array<uint32_t, 64> kK{
                0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
                0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
                0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
                0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
                0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
                0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
                0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
                0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
            };
            uint32_t w[64]{};
            for (size_t i = 0; i < 16U; ++i) {
                w[i] = (static_cast<uint32_t>(block[i * 4U]) << 24U) |
                       (static_cast<uint32_t>(block[i * 4U + 1U]) << 16U) |
                       (static_cast<uint32_t>(block[i * 4U + 2U]) << 8U) |
                       static_cast<uint32_t>(block[i * 4U + 3U]);
            }
            for (size_t i = 16; i < 64U; ++i) {
                const uint32_t s0 = rotr(w[i - 15U], 7U) ^ rotr(w[i - 15U], 18U) ^ (w[i - 15U] >> 3U);
                const uint32_t s1 = rotr(w[i - 2U], 17U) ^ rotr(w[i - 2U], 19U) ^ (w[i - 2U] >> 10U);
                w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
            }

            uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
            uint32_t e = h_[4], f = h_[5], g = h_[6], hh = h_[7];
            for (size_t i = 0; i < 64U; ++i) {
                const uint32_t S1 = rotr(e, 6U) ^ rotr(e, 11U) ^ rotr(e, 25U);
                const uint32_t ch = (e & f) ^ ((~e) & g);
                const uint32_t temp1 = hh + S1 + ch + kK[i] + w[i];
                const uint32_t S0 = rotr(a, 2U) ^ rotr(a, 13U) ^ rotr(a, 22U);
                const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                const uint32_t temp2 = S0 + maj;

                hh = g; g = f; f = e; e = d + temp1;
                d = c; c = b; b = a; a = temp1 + temp2;
            }
            h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
            h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += hh;
        }

        std::array<uint32_t, 8> h_{
            0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
            0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U
        };
        std::array<uint8_t, 64> buffer_{};
        size_t bufferLen_{0U};
        uint64_t totalBytes_{0ULL};
    };

    static std::array<uint8_t, kDigestBytes> compute(std::span<const std::byte> data) noexcept {
        Hasher hasher{};
        hasher.update(data);
        return hasher.finalize();
    }

    static std::string toHex(const std::array<uint8_t, kDigestBytes>& digest) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string s;
        s.reserve(64U);
        for (uint8_t byte : digest) {
            s.push_back(kHex[(byte >> 4U) & 0x0FU]);
            s.push_back(kHex[byte & 0x0FU]);
        }
        return s;
    }

    static bool constantTimeEquals(std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) return false;
        uint8_t diff = 0U;
        for (size_t i = 0; i < a.size(); ++i) {
            diff |= static_cast<uint8_t>(a[i]) ^ static_cast<uint8_t>(b[i]);
        }
        return diff == 0U;
    }

    static bool constantTimeEqualsBytes(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept {
        if (a.size() != b.size()) return false;
        uint8_t diff = 0U;
        for (size_t i = 0; i < a.size(); ++i) {
            diff |= a[i] ^ b[i];
        }
        return diff == 0U;
    }
};

// Startup fail-closed asset integrity verifier for bundled SPIR-V and data packages
class AssetIntegrityManifest {
public:
    bool parseManifestText(std::string_view text) {
        expectedHashes_.clear();
        manifestDigest_.fill(0U);
        size_t pos = 0U;
        while (pos < text.size()) {
            size_t end = text.find('\n', pos);
            if (end == std::string_view::npos) end = text.size();
            std::string_view line = text.substr(pos, end - pos);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1U);
            }
            if (!line.empty()) {
                const size_t sp = line.find(' ');
                if (sp != 64U || sp + 1U >= line.size()) {
                    expectedHashes_.clear();
                    return false;
                }
                const std::string_view hash = line.substr(0U, 64U);
                for (char ch : hash) {
                    const bool isHex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
                    if (!isHex) {
                        expectedHashes_.clear();
                        return false;
                    }
                }
                size_t pathStart = sp + 1U;
                while (pathStart < line.size() && line[pathStart] == ' ') {
                    ++pathStart;
                }
                if (pathStart >= line.size()) {
                    expectedHashes_.clear();
                    return false;
                }
                if (!expectedHashes_.emplace(std::string(line.substr(pathStart)), std::string(hash)).second) {
                    expectedHashes_.clear();
                    return false; // Fail-closed on duplicate manifest paths (Q138:A)
                }
            }
            pos = end + 1U;
        }
        if (expectedHashes_.empty()) {
            return false;
        }
        manifestDigest_ = Sha256::compute(std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(text.data()), text.size()));
        return true;
    }

    [[nodiscard]] bool verifyAsset(std::string_view assetPath, std::span<const std::byte> bytes) const {
        auto it = expectedHashes_.find(std::string(assetPath));
        if (it == expectedHashes_.end()) {
            return false; // Fail-closed on unlisted assets
        }
        const std::string actual = Sha256::toHex(Sha256::compute(bytes));
        return Sha256::constantTimeEquals(actual, it->second);
    }

    [[nodiscard]] size_t entryCount() const noexcept { return expectedHashes_.size(); }
    [[nodiscard]] const std::array<uint8_t, Sha256::kDigestBytes>& manifestDigest() const noexcept {
        return manifestDigest_;
    }

private:
    std::unordered_map<std::string, std::string> expectedHashes_;
    std::array<uint8_t, Sha256::kDigestBytes> manifestDigest_{};
};

} // namespace ryokuen::security
