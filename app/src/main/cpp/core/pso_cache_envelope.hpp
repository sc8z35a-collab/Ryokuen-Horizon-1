#pragma once

#include "asset_integrity.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace ryokuen::security {

// Physical device identity matching Khronos VkPipelineCacheHeaderVersionOne (32 bytes):
//   uint32_t headerSize;
//   uint32_t headerVersion (VK_PIPELINE_CACHE_HEADER_VERSION_ONE == 1);
//   uint32_t vendorID;
//   uint32_t deviceID;
//   uint8_t  pipelineCacheUUID[16];
struct VulkanDeviceCacheIdentity {
    uint32_t vendorId{0U};
    uint32_t deviceId{0U};
    std::array<uint8_t, 16> pipelineCacheUuid{};
};

// Phase 15 (Q123:A): Self-verifying Vulkan PSO cache envelope ("RYKPSO1")
// Binds cached driver binaries to (1) current integrity.sha256 shader/asset manifest digest,
// (2) VkPhysicalDeviceProperties vendorID/deviceID/pipelineCacheUUID, and (3) FIPS 180-4 SHA-256.
// Eliminates stale-driver Adreno crashes across HyperOS OTA updates, partial disk writes,
// cache tampering, and manual filename version bump drift.
class PsoCacheEnvelope {
public:
    static constexpr std::array<uint8_t, 8> kMagic{'R', 'Y', 'K', 'P', 'S', 'O', '1', '\0'};
    static constexpr size_t kEnvelopeHeaderBytes = 48U; // 8B magic + 4B size + 4B reserved + 32B SHA-256
    static constexpr size_t kVkHeaderV1Bytes = 32U;
    static constexpr uint32_t kVkHeaderVersionOne = 1U;
    static constexpr size_t kMaxPayloadBytes = 16U * 1024U * 1024U;

    [[nodiscard]] static bool validateVulkanHeaderV1(
        std::span<const std::byte> payload,
        const VulkanDeviceCacheIdentity& expected) noexcept {
        if (payload.size() < kVkHeaderV1Bytes || payload.size() > kMaxPayloadBytes) {
            return false;
        }
        const auto* p = reinterpret_cast<const uint8_t*>(payload.data());
        const uint32_t headerSize = readLe32(p + 0U);
        const uint32_t headerVersion = readLe32(p + 4U);
        const uint32_t vendorId = readLe32(p + 8U);
        const uint32_t deviceId = readLe32(p + 12U);

        if (headerSize < kVkHeaderV1Bytes || static_cast<size_t>(headerSize) > payload.size()) {
            return false;
        }
        if (headerVersion != kVkHeaderVersionOne) {
            return false;
        }
        if (vendorId != expected.vendorId || deviceId != expected.deviceId) {
            return false;
        }
        return Sha256::constantTimeEqualsBytes(
            std::span<const uint8_t>(p + 16U, 16U),
            std::span<const uint8_t>(expected.pipelineCacheUuid.data(), expected.pipelineCacheUuid.size()));
    }

    [[nodiscard]] static std::array<uint8_t, Sha256::kDigestBytes> computeDigest(
        const std::array<uint8_t, Sha256::kDigestBytes>& manifestDigest,
        const VulkanDeviceCacheIdentity& devId,
        std::span<const std::byte> payload) noexcept {
        Sha256::Hasher h{};
        static constexpr std::array<uint8_t, 8> kDomain{'R', 'Y', 'K', 'P', 'S', 'O', '1', ':'};
        h.updateBytes(kDomain.data(), kDomain.size());
        h.updateBytes(manifestDigest.data(), manifestDigest.size());

        std::array<uint8_t, 8> ids{};
        writeLe32(ids.data() + 0U, devId.vendorId);
        writeLe32(ids.data() + 4U, devId.deviceId);
        h.updateBytes(ids.data(), ids.size());
        h.updateBytes(devId.pipelineCacheUuid.data(), devId.pipelineCacheUuid.size());
        h.update(payload);
        return h.finalize();
    }

    // Packs validated Vulkan pipeline cache bytes into a self-verifying RYKPSO1 envelope.
    // Returns empty vector (fail-closed) if the Vulkan header or size bounds are invalid.
    [[nodiscard]] static std::vector<std::byte> pack(
        std::span<const std::byte> rawVkCacheBytes,
        const std::array<uint8_t, Sha256::kDigestBytes>& manifestDigest,
        const VulkanDeviceCacheIdentity& devId) {
        if (!validateVulkanHeaderV1(rawVkCacheBytes, devId)) {
            return {};
        }
        const auto digest = computeDigest(manifestDigest, devId, rawVkCacheBytes);
        std::vector<std::byte> out(kEnvelopeHeaderBytes + rawVkCacheBytes.size());
        auto* dst = reinterpret_cast<uint8_t*>(out.data());
        std::memcpy(dst + 0U, kMagic.data(), kMagic.size());
        writeLe32(dst + 8U, static_cast<uint32_t>(rawVkCacheBytes.size()));
        writeLe32(dst + 12U, 0U);
        std::memcpy(dst + 16U, digest.data(), digest.size());
        std::memcpy(dst + kEnvelopeHeaderBytes, rawVkCacheBytes.data(), rawVkCacheBytes.size());
        return out;
    }

    // Zero-copy fail-closed verification of a RYKPSO1 disk cache blob.
    // Sets outPayload to the inner raw VkPipelineCache slice only if all checks succeed.
    [[nodiscard]] static bool unpackAndVerify(
        std::span<const std::byte> envelopeBytes,
        const std::array<uint8_t, Sha256::kDigestBytes>& expectedManifestDigest,
        const VulkanDeviceCacheIdentity& expectedDevId,
        std::span<const std::byte>& outPayload) noexcept {
        outPayload = {};
        if (envelopeBytes.size() < kEnvelopeHeaderBytes + kVkHeaderV1Bytes ||
            envelopeBytes.size() > kEnvelopeHeaderBytes + kMaxPayloadBytes) {
            return false;
        }
        const auto* src = reinterpret_cast<const uint8_t*>(envelopeBytes.data());
        if (!Sha256::constantTimeEqualsBytes(
                std::span<const uint8_t>(src, kMagic.size()),
                std::span<const uint8_t>(kMagic.data(), kMagic.size()))) {
            return false;
        }
        const uint32_t payloadSize = readLe32(src + 8U);
        const uint32_t reserved = readLe32(src + 12U);
        if (reserved != 0U ||
            payloadSize < kVkHeaderV1Bytes ||
            payloadSize > kMaxPayloadBytes ||
            static_cast<size_t>(payloadSize) + kEnvelopeHeaderBytes != envelopeBytes.size()) {
            return false;
        }

        const std::span<const std::byte> payload = envelopeBytes.subspan(kEnvelopeHeaderBytes, payloadSize);
        if (!validateVulkanHeaderV1(payload, expectedDevId)) {
            return false;
        }

        const auto computed = computeDigest(expectedManifestDigest, expectedDevId, payload);
        if (!Sha256::constantTimeEqualsBytes(
                std::span<const uint8_t>(src + 16U, Sha256::kDigestBytes),
                std::span<const uint8_t>(computed.data(), computed.size()))) {
            return false;
        }

        outPayload = payload;
        return true;
    }

private:
    static uint32_t readLe32(const uint8_t* p) noexcept {
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8U) |
               (static_cast<uint32_t>(p[2]) << 16U) |
               (static_cast<uint32_t>(p[3]) << 24U);
    }

    static void writeLe32(uint8_t* p, uint32_t v) noexcept {
        p[0] = static_cast<uint8_t>(v & 0xFFU);
        p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
        p[2] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
        p[3] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
    }
};

} // namespace ryokuen::security
