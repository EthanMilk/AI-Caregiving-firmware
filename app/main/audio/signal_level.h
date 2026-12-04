#ifndef AUDIO_SIGNAL_LEVEL_H
#define AUDIO_SIGNAL_LEVEL_H

#include <cstddef>
#include <cstdint>

// Aggregate levels only. Never retain microphone samples or speech content.
class AudioSignalLevel {
public:
    void Add(const int16_t* data, size_t samples) {
        for (size_t i = 0; i < samples; ++i) {
            const int32_t sample = data[i];
            const uint32_t magnitude = sample < 0 ? -sample : sample;
            total_ += magnitude;
            ++samples_;
            if (magnitude > peak_)
                peak_ = magnitude;
            if (magnitude >= 32760)
                ++clipped_;
        }
    }

    uint64_t samples() const { return samples_; }
    uint32_t mean_abs() const { return samples_ ? total_ / samples_ : 0; }
    uint32_t peak() const { return peak_; }
    uint32_t clipped() const { return clipped_; }
    void Reset() { samples_ = total_ = peak_ = clipped_ = 0; }

private:
    uint64_t samples_ = 0;
    uint64_t total_ = 0;
    uint32_t peak_ = 0;
    uint32_t clipped_ = 0;
};

#endif
