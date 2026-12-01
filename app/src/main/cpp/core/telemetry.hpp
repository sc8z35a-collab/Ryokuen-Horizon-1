#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace ryokuen::core {

struct TelemetrySummary {
    float p50FrameMs{0.0f};
    float p95FrameMs{0.0f};
    float p99FrameMs{0.0f};
    float avgGpuPassMs{0.0f};
    uint32_t drawCalls{0U};
    uint64_t usedRamBytes{0ULL};
    float thermalHeadroom{0.0f};
    float drsScale{1.0f};
};

class FrameTelemetry {
public:
    static constexpr size_t kWindowSize = 300U;

    void recordFrame(float frameMs, float gpuPassMs, uint32_t drawCalls,
                     uint64_t usedRamBytes, float thermalHeadroom, float drsScale) noexcept {
        frameWindow_[writeCursor_] = std::max(frameMs, 0.0f);
        gpuWindow_[writeCursor_] = std::max(gpuPassMs, 0.0f);
        writeCursor_ = (writeCursor_ + 1U) % kWindowSize;
        if (sampleCount_ < kWindowSize) {
            ++sampleCount_;
        }
        lastDrawCalls_ = drawCalls;
        lastUsedRamBytes_ = usedRamBytes;
        lastThermalHeadroom_ = thermalHeadroom;
        lastDrsScale_ = drsScale;
    }

    [[nodiscard]] TelemetrySummary summarize() const {
        TelemetrySummary out{};
        out.drawCalls = lastDrawCalls_;
        out.usedRamBytes = lastUsedRamBytes_;
        out.thermalHeadroom = lastThermalHeadroom_;
        out.drsScale = lastDrsScale_;
        if (sampleCount_ == 0U) {
            return out;
        }

        std::vector<float> sorted(sampleCount_);
        float gpuSum = 0.0f;
        for (size_t i = 0; i < sampleCount_; ++i) {
            sorted[i] = frameWindow_[i];
            gpuSum += gpuWindow_[i];
        }
        std::sort(sorted.begin(), sorted.end());

        auto percentile = [&](double p) -> float {
            const size_t idx = std::min(sampleCount_ - 1U, static_cast<size_t>(p * static_cast<double>(sampleCount_ - 1U)));
            return sorted[idx];
        };

        out.p50FrameMs = percentile(0.50);
        out.p95FrameMs = percentile(0.95);
        out.p99FrameMs = percentile(0.99);
        out.avgGpuPassMs = gpuSum / static_cast<float>(sampleCount_);
        return out;
    }

    [[nodiscard]] std::string toJson() const {
        const auto s = summarize();
        char buf[384]{};
        std::snprintf(buf, sizeof(buf),
                      "{\"p50_ms\":%.3f,\"p95_ms\":%.3f,\"p99_ms\":%.3f,"
                      "\"gpu_pass_ms\":%.3f,\"draw_calls\":%u,\"ram_mb\":%.2f,"
                      "\"thermal_headroom\":%.3f,\"drs_scale\":%.2f}",
                      s.p50FrameMs, s.p95FrameMs, s.p99FrameMs,
                      s.avgGpuPassMs, s.drawCalls,
                      static_cast<double>(s.usedRamBytes) / (1024.0 * 1024.0),
                      s.thermalHeadroom, s.drsScale);
        return std::string(buf);
    }

private:
    std::array<float, kWindowSize> frameWindow_{};
    std::array<float, kWindowSize> gpuWindow_{};
    size_t writeCursor_{0U};
    size_t sampleCount_{0U};
    uint32_t lastDrawCalls_{0U};
    uint64_t lastUsedRamBytes_{0ULL};
    float lastThermalHeadroom_{0.0f};
    float lastDrsScale_{1.0f};
};

} // namespace ryokuen::core
