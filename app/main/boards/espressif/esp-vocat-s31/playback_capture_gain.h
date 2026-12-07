#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

class S31PlaybackCaptureGain {
public:
    static constexpr float kLinearPgaDb = 12.5f;
    static constexpr float kOriginalPgaDb = 24.5f;
    static constexpr int kUnity = 256;

    static S31PlaybackCaptureGain& Get() {
        static S31PlaybackCaptureGain gain;
        return gain;
    }

    void Configure(float pga_db, int digital_db, bool paired) {
        const float correction = kOriginalPgaDb - pga_db;
        const unsigned idle = paired ? GainDb(correction + digital_db) : kUnity;
        const unsigned playing = paired ? GainDb(correction + std::min(digital_db, 6)) : kUnity;
        gains_.store((playing << 16) | idle, std::memory_order_relaxed);
    }

    void PlaybackAt(uint32_t now_ms) {
        last_render_.store(now_ms, std::memory_order_relaxed);
    }

    void ResetPlayback() { last_render_.store(0, std::memory_order_relaxed); }

    bool Playing(uint32_t now_ms) const {
        // Include the I2S DMA and acoustic tail after the final write.
        const auto last = last_render_.load(std::memory_order_relaxed);
        return last && now_ms - last < 250;
    }

    int GainAt(uint32_t now_ms) const {
        const auto gains = gains_.load(std::memory_order_relaxed);
        return Playing(now_ms) ? (gains >> 16) : (gains & 0xffffu);
    }

    // Normalize the AEC residual after using fixed physical capture gain.
    // Bound the whole frame uniformly so the original waveform is retained.
    static void Apply(const int16_t* input, int16_t* output, size_t samples, int gain) {
        int peak = 1;
        for (size_t i = 0; i < samples; ++i) {
            const int value = input[i];
            peak = std::max(peak, std::max(value, -value));
        }
        gain = std::min(gain, (29490 * kUnity) / peak);
        for (size_t i = 0; i < samples; ++i)
            output[i] = static_cast<int16_t>(int(input[i]) * gain / kUnity);
    }

private:
    static unsigned GainDb(float db) {
        return static_cast<unsigned>(std::clamp(
            std::lround(kUnity * std::pow(10.0f, db / 20.0f)), 1L, 16384L));
    }

    std::atomic<uint32_t> last_render_{0};
    std::atomic<uint32_t> gains_{(kUnity << 16) | kUnity};
};
