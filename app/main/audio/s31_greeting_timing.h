#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

// All stamps use the low 32 bits of the board's microsecond clock. A greeting
// is much shorter than the wrap period. The TX callback must use lock-free
// words and never allocate or print.
class S31GreetingTiming {
public:
    void Start() {
        first_dma_ = 0;
        first_near_ = 0;
        previous_dma_ = 0;
        max_gap_ = 0;
        active_ = true;
    }
    void End() { active_ = false; }
    void Muted(bool muted) { muted_ = muted; }
    bool IsMuted() const { return muted_.load(std::memory_order_relaxed); }
    uint32_t FirstDma() const { return first_dma_; }
    uint32_t NearOnset() const { return first_near_; }
    uint32_t MaxDmaGap() const { return max_gap_; }

    void NearWindow(uint32_t start, uint32_t end) {
        const uint32_t first = first_dma_;
        if (active_ && first && uint32_t(end - first) < 3500000) {
            uint32_t unused = 0;
            first_near_.compare_exchange_strong(unused, start);
        }
    }

#if ESP_PLATFORM
    __attribute__((always_inline))
#endif
    inline void Sent(const int16_t* stereo, size_t samples, uint32_t end) {
        if (!active_.load(std::memory_order_relaxed) || IsMuted() || samples != 240) return;
        const uint32_t previous = previous_dma_.exchange(end, std::memory_order_relaxed);
        if (previous) {
            const auto gap = uint32_t(end - previous);
            if (gap > max_gap_.load(std::memory_order_relaxed))
                max_gap_.store(gap, std::memory_order_relaxed);
        }
        if (first_dma_.load(std::memory_order_relaxed)) return;
        for (size_t i = 0; i < samples; ++i) {
            const int value = stereo[2 * i];
            if (value >= 16 || value <= -16) {
                first_dma_.store(end - uint32_t((samples - i) * 125 / 2), std::memory_order_relaxed);
                break;
            }
        }
    }

private:
    std::atomic<bool> active_{false};
    std::atomic<bool> muted_{false};
    std::atomic<uint32_t> first_dma_{0}, first_near_{0}, previous_dma_{0}, max_gap_{0};
};

extern S31GreetingTiming s31_greeting_timing;
