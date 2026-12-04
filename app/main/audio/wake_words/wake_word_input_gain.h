#ifndef WAKE_WORD_INPUT_GAIN_H
#define WAKE_WORD_INPUT_GAIN_H

#include <cstddef>
#include <cstdint>

// A bounded detector-only copy: quiet input can be raised without clipping
// nearby speech, changing the microphone/AEC stream, or allocating per frame.
class WakeWordInputGain {
public:
    static uint32_t Apply(const int16_t* input, int16_t* output, size_t samples,
                          uint32_t max_gain_q8) {
        if (max_gain_q8 < 256)
            max_gain_q8 = 256;
        if (max_gain_q8 > 1024)
            max_gain_q8 = 1024;
        uint32_t peak = 0;
        for (size_t i = 0; i < samples; ++i) {
            const int32_t value = input[i];
            const uint32_t magnitude = value < 0 ? -value : value;
            if (magnitude > peak)
                peak = magnitude;
        }
        uint32_t gain = 256;
        if (peak > 0 && peak < 8000) {
            gain = 8000 * 256 / peak;
            if (gain > max_gain_q8)
                gain = max_gain_q8;
        }
        for (size_t i = 0; i < samples; ++i) {
            output[i] = static_cast<int16_t>(static_cast<int32_t>(input[i]) *
                                             static_cast<int32_t>(gain) / 256);
        }
        return gain;
    }
};

#endif
