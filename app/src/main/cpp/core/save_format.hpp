#pragma once

#include "checked_reader.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ryokuen::core {

// Versioned save payload wrapped by Android Keystore AES-256-GCM at rest.
// Includes an explicit magic header, schema version, and FNV-1a 64-bit integrity check
// for cross-platform host unit verification and corrupt-blob detection.
struct SaveStatePayload {
    uint32_t schemaVersion{1U};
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
};

class SaveSerializer {
public:
    static constexpr uint32_t kMagic = 0x52594B53U; // "RYKS"
    static constexpr uint32_t kCurrentSchemaVersion = 1U;
    static constexpr size_t kSerializedSize = 56U;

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
        out.reserve(kSerializedSize);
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

        const uint64_t checksum = fnv1a64(std::span<const std::byte>(out.data(), out.size()));
        appendPod(checksum);
        return out;
    }

    static bool deserialize(std::span<const std::byte> raw, SaveStatePayload& out) noexcept {
        if (raw.size() != kSerializedSize) {
            return false;
        }

        const size_t bodyLen = kSerializedSize - sizeof(uint64_t);
        const uint64_t expectedChecksum = fnv1a64(raw.first(bodyLen));

        security::CheckedBufferReader reader(raw);
        uint32_t magic = 0U;
        uint32_t schema = 0U;
        SaveStatePayload parsed{};
        uint64_t storedChecksum = 0ULL;

        if (!reader.readPod(magic) || magic != kMagic) return false;
        if (!reader.readPod(schema) || schema != kCurrentSchemaVersion) return false;
        parsed.schemaVersion = schema;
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
        if (!reader.readPod(storedChecksum)) return false;

        if (storedChecksum != expectedChecksum) {
            return false;
        }

        // Domain sanity validation (fail-closed on tampered values)
        if (parsed.activeChapter == 0U || parsed.activeChapter > 5U) return false;
        if (!(parsed.timeOfDayHours >= 0.0f && parsed.timeOfDayHours <= 24.0f)) return false;
        if (!(parsed.rainWetness >= 0.0f && parsed.rainWetness <= 1.0f)) return false;
        if (parsed.preferredFps != 30U && parsed.preferredFps != 60U) return false;

        out = parsed;
        return true;
    }
};

} // namespace ryokuen::core
