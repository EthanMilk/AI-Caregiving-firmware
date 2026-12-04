#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

#if ESP_PLATFORM
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#endif

// S31 adaptation of the SparkBot DMA pairing helper. The ES8389's physical
// output is stereo (duplicated mono); input remains the existing mono ADC1.
// Match DMA-completed microphone and playback samples by capture time, rather
// than independently draining two FIFOs. The TX/RX clocks are shared at 16 kHz.
// A small reference lead covers ISR ordering; the input task may wait for that
// TX block, but neither ISR ever waits, allocates, or calls the audio engine.
template <size_t FrameSamples, size_t Blocks, int ReferenceLeadSamples = 32>
class S31DuplexReference {
    static_assert(FrameSamples > 0 && Blocks >= 4);
    struct Block {
        std::array<int16_t, FrameSamples> samples{};
        int64_t end = 0;
        size_t size = 0;
    };

public:
    struct Statistics {
        uint32_t microphone_dropped = 0;
        uint32_t invalid_blocks = 0;
        uint32_t missing_reference_samples = 0;
        uint32_t read_samples = 0;
    };

    void PushPlayback(const int16_t* samples, size_t count, int64_t end_us, size_t stride = 1) {
        Lock();
        PushPlaybackUnlocked(samples, count, end_us, stride);
        Unlock();
    }

    void PushMicrophone(const int16_t* samples, size_t count, int64_t end_us, size_t stride = 1) {
        Lock();
        PushMicrophoneUnlocked(samples, count, end_us, stride);
        Unlock();
    }

#if ESP_PLATFORM
    void IRAM_ATTR PushPlaybackFromISR(const int16_t* samples, size_t count, int64_t end_us,
                                       size_t stride) {
        portENTER_CRITICAL_ISR(&mutex_);
        PushPlaybackUnlocked(samples, count, end_us, stride);
        portEXIT_CRITICAL_ISR(&mutex_);
    }
    void IRAM_ATTR PushMicrophoneFromISR(const int16_t* samples, size_t count, int64_t end_us,
                                         size_t stride) {
        portENTER_CRITICAL_ISR(&mutex_);
        PushMicrophoneUnlocked(samples, count, end_us, stride);
        portEXIT_CRITICAL_ISR(&mutex_);
    }
#endif

    void EnableCapture(bool enable) {
        Lock();
        capture_enabled_ = enable;
        microphone_read_ = microphone_write_ = microphone_size_ = microphone_offset_ = 0;
        last_microphone_end_ = 0;
        Unlock();
    }

    // Return a complete requested frame or nothing. A bounded caller timeout
    // may request silence for missing reference; raw microphone is never muted.
    bool Read(int16_t* interleaved, size_t count, bool allow_missing_reference = false,
              bool* complete = nullptr, uint32_t* capture_end = nullptr) {
        if (complete) *complete = false;
        Lock();
        size_t available = 0;
        int64_t needed_end = 0;
        bool continuous = true;
        for (size_t i = 0; i < microphone_size_; ++i) {
            const auto& block = microphone_[(microphone_read_ + i) % Blocks];
            const size_t offset = i == 0 ? microphone_offset_ : 0;
            const size_t take = count > available ? count - available : 0;
            const size_t step = take < block.size - offset ? take : block.size - offset;
            if (step) {
                const int64_t end = block.end - static_cast<int64_t>(block.size - offset - step) * 125;
                if (i && end - needed_end != static_cast<int64_t>(step) * 125)
                    continuous = false;
                needed_end = end;
            }
            available += block.size - offset;
            if (available >= count)
                break;
        }
        if (!count || available < count ||
            (!allow_missing_reference &&
             latest_playback_end_ < needed_end + ReferenceLeadSamples * 125)) {
            Unlock();
            return false;
        }
        const auto missing_before = statistics_.missing_reference_samples;
        for (size_t i = 0; i < count; ++i) {
            const auto& mic = microphone_[microphone_read_];
            const auto position =
                mic.end - static_cast<int64_t>(mic.size - microphone_offset_) * 125;
            interleaved[2 * i] = mic.samples[microphone_offset_];
            interleaved[2 * i + 1] = PlaybackAt(position + ReferenceLeadSamples * 125);
            if (++microphone_offset_ == mic.size) {
                microphone_offset_ = 0;
                microphone_read_ = (microphone_read_ + 1) % Blocks;
                --microphone_size_;
            }
        }
        if (complete) *complete = continuous && statistics_.missing_reference_samples == missing_before;
        if (capture_end) *capture_end = uint32_t(needed_end / 125);
        statistics_.read_samples += count;
        Unlock();
        return true;
    }

    Statistics TakeStatistics() {
        Lock();
        const auto result = statistics_;
        statistics_ = {};
        Unlock();
        return result;
    }

private:
#if ESP_PLATFORM
    __attribute__((always_inline))
#endif
    static inline void Fill(Block& block, const int16_t* samples, size_t count, int64_t end_us,
                            int64_t& last_end, size_t stride) {
        for (size_t i = 0; i < count; ++i)
            block.samples[i] = samples[i * stride];
        block.size = count;
        // Half-microsecond units: 16 kHz is exactly 125 units per sample.
        // No 64-bit division (flash-resident helper) runs in either DMA ISR.
        const int64_t measured = end_us * 2;
        const int64_t expected = last_end + static_cast<int64_t>(count) * 125;
        const int64_t error = measured - expected;
        // Both channels run from one sample clock. Do not turn interrupt
        // scheduling jitter into random sample insertions in the AEC reference.
        block.end = last_end && error > -static_cast<int64_t>(count) * 125 / 2 &&
                            error < static_cast<int64_t>(count) * 125 / 2
                        ? expected
                        : measured;
        last_end = block.end;
    }

#if ESP_PLATFORM
    __attribute__((always_inline))
#endif
    inline void PushPlaybackUnlocked(const int16_t* samples, size_t count, int64_t end_us,
                                     size_t stride) {
        if (!samples || !count || count > FrameSamples || (stride != 1 && stride != 2)) {
            ++statistics_.invalid_blocks;
            return;
        }
        Fill(playback_[playback_write_], samples, count, end_us, latest_playback_end_, stride);
        latest_playback_end_ = playback_[playback_write_].end;
        playback_write_ = (playback_write_ + 1) % Blocks;
    }

#if ESP_PLATFORM
    __attribute__((always_inline))
#endif
    inline void PushMicrophoneUnlocked(const int16_t* samples, size_t count, int64_t end_us,
                                       size_t stride) {
        if (!capture_enabled_)
            return;
        if (!samples || !count || count > FrameSamples || (stride != 1 && stride != 2)) {
            ++statistics_.invalid_blocks;
            return;
        }
        if (microphone_size_ == Blocks) {
            microphone_read_ = (microphone_read_ + 1) % Blocks;
            microphone_offset_ = 0;
            --microphone_size_;
            ++statistics_.microphone_dropped;
        }
        Fill(microphone_[microphone_write_], samples, count, end_us, last_microphone_end_, stride);
        microphone_write_ = (microphone_write_ + 1) % Blocks;
        ++microphone_size_;
    }

    int16_t PlaybackAt(int64_t position) {
        // Newest first: callback jitter may make adjacent timestamp ranges
        // overlap by a sample. Never reuse stale data after an actual gap.
        for (size_t i = 0; i < Blocks; ++i) {
            const auto& ref = playback_[(playback_write_ + Blocks - 1 - i) % Blocks];
            const int64_t start = ref.end - static_cast<int64_t>(ref.size) * 125;
            if (ref.size && position >= start && position < ref.end) {
                return ref.samples[static_cast<size_t>((position - start) / 125)];
            }
        }
        ++statistics_.missing_reference_samples;
        return 0;
    }

    void Lock() {
#if ESP_PLATFORM
        portENTER_CRITICAL(&mutex_);
#else
        mutex_.lock();
#endif
    }
    void Unlock() {
#if ESP_PLATFORM
        portEXIT_CRITICAL(&mutex_);
#else
        mutex_.unlock();
#endif
    }

    std::array<Block, Blocks> playback_{};
    std::array<Block, Blocks> microphone_{};
    size_t playback_write_ = 0;
    size_t microphone_read_ = 0, microphone_write_ = 0, microphone_size_ = 0,
           microphone_offset_ = 0;
    int64_t latest_playback_end_ = 0;
    int64_t last_microphone_end_ = 0;
    bool capture_enabled_ = false;
    Statistics statistics_;
#if ESP_PLATFORM
    portMUX_TYPE mutex_ = portMUX_INITIALIZER_UNLOCKED;
#else
    std::mutex mutex_;
#endif
};
