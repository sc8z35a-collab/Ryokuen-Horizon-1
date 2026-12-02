#pragma once

#include "asset_integrity.hpp"
#include "checked_reader.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ryokuen::core {

// Versioned save payload wrapped by Android Keystore AES-256-GCM (+ Android 17 ML-DSA-65 PQC
// hardware signature in Envelope v3) at rest (Q60:A, Q66:A, Q68:A, Q114:A).
// Schema v4 upgrades inner integrity from FNV-1a64 to FIPS 180-4 SHA-256 (32B constant-time verify)
// and persists validated player vehicle pose & inVehicle state while auto-migrating v1/v2/v3 blobs.
struct SaveStatePayload {
    uint32_t schemaVersion{4U};
    uint32_t activeChapter{1U};
    float playerX{0.0f};
    float playerY{1.75f};
    float playerZ{0.0f};
    float playerYaw{0.0f};
    float playerPitch{0.0f};
    float timeOfDayHours{20.5f};
    float rainWetness{0.78f};
    uint32_t preferredFps{30U};
    uint32_t missionFlags{0U};
    uint64_t saveGeneration{1ULL};
    uint32_t scannedNodeMask{0U};
    uint32_t totalScansCompleted{0U};
    uint32_t verdictChoice{0U};       // 0=None, 1=PublicBroadcast, 2=SyndicateBargain, 3=QuietBurial
    uint32_t tamperRecoveryCount{0U}; // Incremented when primary vault fails integrity and falls back
    float vehicleX{-19.5f};           // Schema v4 persisted vehicle world pose (Q114:A)
    float vehicleY{0.0f};
    float vehicleZ{20.0f};
    float vehicleYaw{0.0f};
    uint32_t inVehicle{0U};           // 0=on foot, 1=driving
};

class SaveSerializer {
public:
    static constexpr uint32_t kMagic = 0x52594B53U; // "RYKS"
    static constexpr uint32_t kLegacyV1SchemaVersion = 1U;
    static constexpr uint32_t kLegacyV2SchemaVersion = 2U;
    static constexpr uint32_t kLegacyV3SchemaVersion = 3U;
    static constexpr uint32_t kLegacySchemaVersion = kLegacyV1SchemaVersion;
    static constexpr uint32_t kCurrentSchemaVersion = 4U;
    static constexpr size_t kV1SerializedSize = 56U;
    static constexpr size_t kV2SerializedSize = 72U;
    static constexpr size_t kV3SerializedSize = 80U;
    static constexpr size_t kV4SerializedSize = 124U; // 92B body + 32B FIPS 180-4 SHA-256 digest
    static constexpr size_t kSerializedSize = kV4SerializedSize;

    static uint64_t fnv1a64(std::span<const std::byte> data) noexcept {
        uint64_t hash = 14695981039346656037ULL;
        for (std::byte b : data) {
            hash ^= static_cast<uint64_t>(std::to_integer<uint8_t>(b));
            hash *= 1099511628211ULL;
        }
        return hash;
    }

    static std::vector<std::byte> serialize(const SaveStatePayload& p) {
        std::vector<std::byte> out;
        out.reserve(kV4SerializedSize);
        auto appendPod = [&](const auto& v) {
            const auto* bytes = reinterpret_cast<const std::byte*>(&v);
            out.insert(out.end(), bytes, bytes + sizeof(v));
        };

        appendPod(kMagic);
        appendPod(kCurrentSchemaVersion);
        appendPod(p.activeChapter);
        appendPod(p.playerX);
        appendPod(p.playerY);
        appendPod(p.playerZ);
        appendPod(p.playerYaw);
        appendPod(p.playerPitch);
        appendPod(p.timeOfDayHours);
        appendPod(p.rainWetness);
        appendPod(p.preferredFps);
        appendPod(p.missionFlags);
        appendPod(p.saveGeneration);
        appendPod(p.scannedNodeMask);
        appendPod(p.totalScansCompleted);
        appendPod(p.verdictChoice);
        appendPod(p.tamperRecoveryCount);
        appendPod(p.vehicleX);
        appendPod(p.vehicleY);
        appendPod(p.vehicleZ);
        appendPod(p.vehicleYaw);
        appendPod(p.inVehicle);

        const auto digest = security::Sha256::compute(std::span<const std::byte>(out.data(), out.size()));
        const auto* digestBytes = reinterpret_cast<const std::byte*>(digest.data());
        out.insert(out.end(), digestBytes, digestBytes + digest.size());
        return out;
    }

    // Legacy v1 encoder kept for deterministic host migration unit testing
    static std::vector<std::byte> serializeLegacyV1(const SaveStatePayload& p) {
        std::vector<std::byte> out;
        out.reserve(kV1SerializedSize);
        auto appendPod = [&](const auto& v) {
            const auto* bytes = reinterpret_cast<const std::byte*>(&v);
            out.insert(out.end(), bytes, bytes + sizeof(v));
        };

        appendPod(kMagic);
        appendPod(kLegacyV1SchemaVersion);
        appendPod(p.activeChapter);
        appendPod(p.playerX);
        appendPod(p.playerY);
        appendPod(p.playerZ);
        appendPod(p.playerYaw);
        appendPod(p.playerPitch);
        appendPod(p.timeOfDayHours);
        appendPod(p.rainWetness);
        appendPod(p.preferredFps);
        appendPod(p.missionFlags);

        const uint64_t checksum = fnv1a64(std::span<const std::byte>(out.data(), out.size()));
        appendPod(checksum);
        return out;
    }

    // Legacy v2 encoder kept for deterministic host migration unit testing
    static std::vector<std::byte> serializeLegacyV2(const SaveStatePayload& p) {
        std::vector<std::byte> out;
        out.reserve(kV2SerializedSize);
        auto appendPod = [&](const auto& v) {
            const auto* bytes = reinterpret_cast<const std::byte*>(&v);
            out.insert(out.end(), bytes, bytes + sizeof(v));
        };

        appendPod(kMagic);
        appendPod(kLegacyV2SchemaVersion);
        appendPod(p.activeChapter);
        appendPod(p.playerX);
        appendPod(p.playerY);
        appendPod(p.playerZ);
        appendPod(p.playerYaw);
        appendPod(p.playerPitch);
        appendPod(p.timeOfDayHours);
        appendPod(p.rainWetness);
        appendPod(p.preferredFps);
        appendPod(p.missionFlags);
        appendPod(p.saveGeneration);
        appendPod(p.scannedNodeMask);
        appendPod(p.totalScansCompleted);

        const uint64_t checksum = fnv1a64(std::span<const std::byte>(out.data(), out.size()));
        appendPod(checksum);
        return out;
    }

    // Legacy v3 encoder kept for deterministic host migration unit testing
    static std::vector<std::byte> serializeLegacyV3(const SaveStatePayload& p) {
        std::vector<std::byte> out;
        out.reserve(kV3SerializedSize);
        auto appendPod = [&](const auto& v) {
            const auto* bytes = reinterpret_cast<const std::byte*>(&v);
            out.insert(out.end(), bytes, bytes + sizeof(v));
        };

        appendPod(kMagic);
        appendPod(kLegacyV3SchemaVersion);
        appendPod(p.activeChapter);
        appendPod(p.playerX);
        appendPod(p.playerY);
        appendPod(p.playerZ);
        appendPod(p.playerYaw);
        appendPod(p.playerPitch);
        appendPod(p.timeOfDayHours);
        appendPod(p.rainWetness);
        appendPod(p.preferredFps);
        appendPod(p.missionFlags);
        appendPod(p.saveGeneration);
        appendPod(p.scannedNodeMask);
        appendPod(p.totalScansCompleted);
        appendPod(p.verdictChoice);
        appendPod(p.tamperRecoveryCount);

        const uint64_t checksum = fnv1a64(std::span<const std::byte>(out.data(), out.size()));
        appendPod(checksum);
        return out;
    }

    static bool deserialize(std::span<const std::byte> raw, SaveStatePayload& out) noexcept {
        return deserializeWithAntiRollback(raw, 0ULL, out);
    }

    // Deserializes v1/v2/v3 (auto-migrated to v4) or v4 (FIPS 180-4 SHA-256), rejecting rollbacks fail-closed
    static bool deserializeWithAntiRollback(std::span<const std::byte> raw,
                                            uint64_t minAcceptedGeneration,
                                            SaveStatePayload& out) noexcept {
        if (raw.size() != kV1SerializedSize &&
            raw.size() != kV2SerializedSize &&
            raw.size() != kV3SerializedSize &&
            raw.size() != kV4SerializedSize) {
            return false;
        }

        security::CheckedBufferReader reader(raw);
        uint32_t magic = 0U;
        uint32_t schema = 0U;
        SaveStatePayload parsed{};

        if (!reader.readPod(magic) || magic != kMagic) return false;
        if (!reader.readPod(schema)) return false;

        if (schema == kLegacyV1SchemaVersion && raw.size() != kV1SerializedSize) return false;
        if (schema == kLegacyV2SchemaVersion && raw.size() != kV2SerializedSize) return false;
        if (schema == kLegacyV3SchemaVersion && raw.size() != kV3SerializedSize) return false;
        if (schema == kCurrentSchemaVersion && raw.size() != kV4SerializedSize) return false;
        if (schema != kLegacyV1SchemaVersion &&
            schema != kLegacyV2SchemaVersion &&
            schema != kLegacyV3SchemaVersion &&
            schema != kCurrentSchemaVersion) {
            return false;
        }

        if (!reader.readPod(parsed.activeChapter)) return false;
        if (!reader.readPod(parsed.playerX)) return false;
        if (!reader.readPod(parsed.playerY)) return false;
        if (!reader.readPod(parsed.playerZ)) return false;
        if (!reader.readPod(parsed.playerYaw)) return false;
        if (!reader.readPod(parsed.playerPitch)) return false;
        if (!reader.readPod(parsed.timeOfDayHours)) return false;
        if (!reader.readPod(parsed.rainWetness)) return false;
        if (!reader.readPod(parsed.preferredFps)) return false;
        if (!reader.readPod(parsed.missionFlags)) return false;

        if (schema >= kLegacyV2SchemaVersion) {
            if (!reader.readPod(parsed.saveGeneration)) return false;
            if (!reader.readPod(parsed.scannedNodeMask)) return false;
            if (!reader.readPod(parsed.totalScansCompleted)) return false;
        } else {
            // Auto-migrate legacy v1 blob cleanly to v4 defaults
            parsed.saveGeneration = 1ULL;
            parsed.scannedNodeMask = 0U;
            parsed.totalScansCompleted = 0U;
        }

        if (schema >= kLegacyV3SchemaVersion) {
            if (!reader.readPod(parsed.verdictChoice)) return false;
            if (!reader.readPod(parsed.tamperRecoveryCount)) return false;
        } else {
            parsed.verdictChoice = 0U;
            parsed.tamperRecoveryCount = 0U;
        }

        constexpr float kMaxSavedCoordXZ = 735.0f;
        if (schema == kCurrentSchemaVersion) {
            if (!reader.readPod(parsed.vehicleX)) return false;
            if (!reader.readPod(parsed.vehicleY)) return false;
            if (!reader.readPod(parsed.vehicleZ)) return false;
            if (!reader.readPod(parsed.vehicleYaw)) return false;
            if (!reader.readPod(parsed.inVehicle)) return false;

            std::array<uint8_t, security::Sha256::kDigestBytes> storedDigest{};
            for (uint8_t& byteOut : storedDigest) {
                if (!reader.readPod(byteOut)) return false;
            }
            const size_t bodyLen = raw.size() - security::Sha256::kDigestBytes;
            const auto expectedDigest = security::Sha256::compute(raw.first(bodyLen));
            uint8_t diff = 0U;
            for (size_t i = 0U; i < security::Sha256::kDigestBytes; ++i) {
                diff |= static_cast<uint8_t>(storedDigest[i] ^ expectedDigest[i]);
            }
            if (diff != 0U) return false;
        } else {
            uint64_t storedChecksum = 0ULL;
            if (!reader.readPod(storedChecksum)) return false;
            const size_t bodyLen = raw.size() - sizeof(uint64_t);
            const uint64_t expectedChecksum = fnv1a64(raw.first(bodyLen));
            if (storedChecksum != expectedChecksum) return false;

            // Auto-migrate legacy v1/v2/v3 vehicle state cleanly; bridge still validates against colliders
            parsed.vehicleX = std::isfinite(parsed.playerX)
                ? std::clamp(parsed.playerX + 3.0f, -kMaxSavedCoordXZ, kMaxSavedCoordXZ)
                : -19.5f;
            parsed.vehicleY = 0.0f;
            parsed.vehicleZ = std::isfinite(parsed.playerZ)
                ? std::clamp(parsed.playerZ, -kMaxSavedCoordXZ, kMaxSavedCoordXZ)
                : 20.0f;
            parsed.vehicleYaw = std::isfinite(parsed.playerYaw) ? parsed.playerYaw : 0.0f;
            parsed.inVehicle = 0U;
        }

        // Domain sanity, finite-float, 2.25 km^2 world bounds & anti-rollback validation (fail-closed, Q82:A, Q114:A)
        if (!std::isfinite(parsed.playerX) || !std::isfinite(parsed.playerY) || !std::isfinite(parsed.playerZ) ||
            !std::isfinite(parsed.playerYaw) || !std::isfinite(parsed.playerPitch) ||
            !std::isfinite(parsed.timeOfDayHours) || !std::isfinite(parsed.rainWetness) ||
            !std::isfinite(parsed.vehicleX) || !std::isfinite(parsed.vehicleY) ||
            !std::isfinite(parsed.vehicleZ) || !std::isfinite(parsed.vehicleYaw)) {
            return false;
        }
        if (std::fabs(parsed.playerX) > kMaxSavedCoordXZ || std::fabs(parsed.playerZ) > kMaxSavedCoordXZ) return false;
        if (parsed.playerY < -5.0f || parsed.playerY > 120.0f) return false;
        if (std::fabs(parsed.playerPitch) > 1.57f) return false;
        if (std::fabs(parsed.vehicleX) > kMaxSavedCoordXZ || std::fabs(parsed.vehicleZ) > kMaxSavedCoordXZ) return false;
        if (parsed.vehicleY < -5.0f || parsed.vehicleY > 50.0f) return false;
        if (parsed.inVehicle > 1U) return false;
        if (parsed.activeChapter == 0U || parsed.activeChapter > 5U) return false;
        if (!(parsed.timeOfDayHours >= 0.0f && parsed.timeOfDayHours <= 24.0f)) return false;
        if (!(parsed.rainWetness >= 0.0f && parsed.rainWetness <= 1.0f)) return false;
        if (parsed.preferredFps != 30U && parsed.preferredFps != 60U) return false;
        if (parsed.saveGeneration == 0ULL || parsed.saveGeneration < minAcceptedGeneration) return false;
        if (parsed.totalScansCompleted > 100000U) return false;
        if (parsed.verdictChoice > 3U) return false;
        if (parsed.tamperRecoveryCount > 10000U) return false;

        parsed.schemaVersion = kCurrentSchemaVersion;
        out = parsed;
        return true;
    }
};

} // namespace ryokuen::core
