#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

#if ESP_PLATFORM
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#endif

// Bounded playback loopback. The DMA ISR writes while the capture task reads;
// an underrun emits silence, and an overrun discards the oldest reference.
template <size_t Capacity>
class SparkBotPlaybackReference {
public:
    void Push(const int16_t* samples, size_t count) {
#if ESP_PLATFORM
        portENTER_CRITICAL(&mutex_);
        PushUnlocked(samples, count);
        portEXIT_CRITICAL(&mutex_);
#else
        std::lock_guard<std::mutex> lock(mutex_);
        PushUnlocked(samples, count);
#endif
    }

#if ESP_PLATFORM
    void IRAM_ATTR PushFromISR(const int16_t* samples, size_t count) {
        portENTER_CRITICAL_ISR(&mutex_);
        PushUnlocked(samples, count);
        portEXIT_CRITICAL_ISR(&mutex_);
    }
#else
    void PushFromISR(const int16_t* samples, size_t count) { Push(samples, count); }
#endif

    void Interleave(const int16_t* microphone, int16_t* output, size_t count) {
#if ESP_PLATFORM
        portENTER_CRITICAL(&mutex_);
#else
        std::lock_guard<std::mutex> lock(mutex_);
#endif
        for (size_t i = 0; i < count; ++i) {
            output[2 * i] = microphone[i];
            output[2 * i + 1] = size_ ? data_[read_] : 0;
            if (size_) {
                if (++read_ == Capacity)
                    read_ = 0;
                --size_;
            }
        }
#if ESP_PLATFORM
        portEXIT_CRITICAL(&mutex_);
#endif
    }

private:
#if ESP_PLATFORM
    __attribute__((always_inline))
#endif
    inline void PushUnlocked(const int16_t* samples, size_t count) {
        if (count > Capacity) {
            samples += count - Capacity;
            count = Capacity;
        }
        for (size_t i = 0; i < count; ++i) {
            data_[write_] = samples[i];
            if (++write_ == Capacity)
                write_ = 0;
            if (size_ == Capacity) {
                if (++read_ == Capacity)
                    read_ = 0;
            } else {
                ++size_;
            }
        }
    }

    std::array<int16_t, Capacity> data_{};
    size_t read_ = 0;
    size_t write_ = 0;
    size_t size_ = 0;
#if ESP_PLATFORM
    portMUX_TYPE mutex_ = portMUX_INITIALIZER_UNLOCKED;
#else
    std::mutex mutex_;
#endif
};
