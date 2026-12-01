#pragma once

#include "checked_reader.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ryokuen::core {

// Versioned save payload wrapped by Android Keystore AES-256-GCM at rest (Q60:A).
// Schema v2 adds monotonic saveGeneration (anti-rollback counter), scannedNodeMask,
// and totalScansCompleted while seamlessly auto-migrating legacy v1 blobs.
struct SaveStatePayload {
    uint32_t schemaVersion{2U};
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
};

class SaveSerializer {
public:
    static constexpr uint32_t kMagic = 0x52594B53U; // "RYKS"
    static constexpr uint32_t kLegacySchemaVersion = 1U;
    static constexpr uint32_t kCurrentSchemaVersion = 2U;
    static constexpr size_t kV1SerializedSize = 56U;
    static constexpr size_t kV2SerializedSize = 72U;
    static constexpr size_t kSerializedSize = kV2SerializedSize;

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
        out.reserve(kV2SerializedSize);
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

        const uint64_t checksum = fnv1a64(std::span<const std::byte>(out.data(), out.size()));
        appendPod(checksum);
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
        appendPod(kLegacySchemaVersion);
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

    static bool deserialize(std::span<const std::byte> raw, SaveStatePayload& out) noexcept {
        return deserializeWithAntiRollback(raw, 0ULL, out);
    }

    // Deserializes v1 (auto-migrated to v2) or v2, rejecting rolled-back generations (< minGeneration)
    static bool deserializeWithAntiRollback(std::span<const std::byte> raw,
                                            uint64_t minAcceptedGeneration,
                                            SaveStatePayload& out) noexcept {
        if (raw.size() != kV1SerializedSize && raw.size() != kV2SerializedSize) {
            return false;
        }

        const size_t bodyLen = raw.size() - sizeof(uint64_t);
        const uint64_t expectedChecksum = fnv1a64(raw.first(bodyLen));

        security::CheckedBufferReader reader(raw);
        uint32_t magic = 0U;
        uint32_t schema = 0U;
        SaveStatePayload parsed{};
        uint64_t storedChecksum = 0ULL;

        if (!reader.readPod(magic) || magic != kMagic) return false;
        if (!reader.readPod(schema)) return false;

        if (schema == kLegacySchemaVersion && raw.size() != kV1SerializedSize) return false;
        if (schema == kCurrentSchemaVersion && raw.size() != kV2SerializedSize) return false;
        if (schema != kLegacySchemaVersion && schema != kCurrentSchemaVersion) return false;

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

        if (schema == kCurrentSchemaVersion) {
            if (!reader.readPod(parsed.saveGeneration)) return false;
            if (!reader.readPod(parsed.scannedNodeMask)) return false;
            if (!reader.readPod(parsed.totalScansCompleted)) return false;
        } else {
            // Auto-migrate legacy v1 blob cleanly to v2 defaults
            parsed.saveGeneration = 1ULL;
            parsed.scannedNodeMask = 0U;
            parsed.totalScansCompleted = 0U;
        }

        if (!reader.readPod(storedChecksum)) return false;
        if (storedChecksum != expectedChecksum) return false;

        // Domain sanity & anti-rollback validation (fail-closed)
        if (parsed.activeChapter == 0U || parsed.activeChapter > 5U) return false;
        if (!(parsed.timeOfDayHours >= 0.0f && parsed.timeOfDayHours <= 24.0f)) return false;
        if (!(parsed.rainWetness >= 0.0f && parsed.rainWetness <= 1.0f)) return false;
        if (parsed.preferredFps != 30U && parsed.preferredFps != 60U) return false;
        if (parsed.saveGeneration == 0ULL || parsed.saveGeneration < minAcceptedGeneration) return false;
        if (parsed.totalScansCompleted > 100000U) return false;

        parsed.schemaVersion = kCurrentSchemaVersion;
        out = parsed;
        return true;
    }
};

} // namespace ryokuen::core
