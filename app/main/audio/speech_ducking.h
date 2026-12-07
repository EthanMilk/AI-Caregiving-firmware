#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

// Protected by AudioService's playback queue mutex. A candidate only changes
// gain. The tagged server STOP exclusively owns cancellation and queue reset.
class SpeechDucking {
public:
    void Reset() { *this = SpeechDucking{}; }
    void Observe(bool voice, bool real_pair, const int16_t* clean, size_t samples, int64_t now) {
        if (!voice || !real_pair || samples == 0) {
            voiced_samples_ = 0;
            if (last_proof_ != 0 && now - last_proof_ > 350000 && !Active(now))
                latched_ = false;
            return;
        }
        int64_t energy = 0;
        for (size_t i = 0; i < samples; ++i)
            energy += static_cast<int32_t>(clean[i]) * clean[i];
        if (energy < static_cast<int64_t>(samples) * 260 * 260) {
            voiced_samples_ = 0;
            return;
        }
        if (last_proof_ && now - last_proof_ > 130000)
            voiced_samples_ = 0;
        last_proof_ = now;
        voiced_samples_ = std::min<size_t>(16000, voiced_samples_ + samples);
        if (!latched_ && voiced_samples_ >= 960) {
            latched_ = true;
            began_ = now;
        }
        if (latched_)
            until_ = std::min<int64_t>(began_ + 2600000, now + 800000);
    }
    bool Active(int64_t now) const { return now < until_; }
    void Scale(int16_t* pcm, size_t samples, int64_t now) {
        // The output worker supplies at most 10 ms per slice. Ramp transitions
        // inside the slice to avoid a click and keep the stored user volume.
        const int target = Active(now) ? 32 : 256;
        const int next = target < gain_ ? std::max(target, gain_ - 112) : std::min(target, gain_ + 40);
        if (gain_ != 256 || next != 256) {
            for (size_t i = 0; i < samples; ++i) {
                const int g = gain_ + (next - gain_) * static_cast<int>(i + 1) / static_cast<int>(samples);
                pcm[i] = static_cast<int16_t>(static_cast<int>(pcm[i]) * g / 256);
            }
        }
        gain_ = next;
    }
private:
    size_t voiced_samples_ = 0;
    int64_t last_proof_ = 0, began_ = 0, until_ = 0;
    int gain_ = 256;
    bool latched_ = false;
};
