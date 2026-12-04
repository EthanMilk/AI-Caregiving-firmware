#ifndef WAKE_SPEECH_WINDOW_H
#define WAKE_SPEECH_WINDOW_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

// Re-align an already-running command recognizer after a quiet interval.
// This never gates audio or declares a keyword: MultiNet still validates every
// trigger with its original command and threshold. Time is measured in samples.
class WakeSpeechWindow {
public:
    void Reset() {
        quiet_samples_ = kRearmSamples;
        noise_q8_ = 64 * 256;
        calibration_samples_ = 0;
        calibration_histogram_.fill(0);
    }

    bool Observe(const int16_t* data, size_t samples) {
        if (data == nullptr || samples == 0)
            return false;
        uint64_t sum = 0;
        for (size_t i = 0; i < samples; ++i) {
            const int32_t value = data[i];
            sum += value < 0 ? -value : value;
        }
        const uint32_t mean = sum / samples;
        // A steady room level above the initial threshold used to stay
        // "speech" forever, so the noise estimate could never rise or rearm.
        // Calibrate only after two seconds of mostly stationary level. This never gates
        // PCM or declares a wake; the command model still makes that decision.
        const uint32_t observed = std::min<size_t>(samples, 32000 - calibration_samples_);
        calibration_histogram_[std::min<size_t>(mean / 64, 63)] += observed;
        calibration_samples_ += observed;
        if (calibration_samples_ >= 32000) {
            const auto percentile = [this](uint32_t target) {
                uint32_t cumulative = 0;
                for (size_t i = 0; i < calibration_histogram_.size(); ++i) {
                    cumulative += calibration_histogram_[i];
                    if (cumulative >= target) return static_cast<uint32_t>(i * 64 + 32);
                }
                return uint32_t{4096};
            };
            // A single click or a quiet trough must not prevent calibration
            // forever. A bounded interquartile range rejects changing speech
            // while allowing fan/room levels that vary across audio frames.
            if (percentile(24000) <= 3 * std::max<uint32_t>(32, percentile(8000))) {
                noise_q8_ =
                    std::max(noise_q8_, std::clamp<uint32_t>(percentile(16000), 8, 2048) * 256);
            }
            calibration_samples_ = 0;
            calibration_histogram_.fill(0);
        }
        const uint32_t threshold = std::max<uint32_t>(48, noise_q8_ / 128);
        if (mean > threshold) {
            const bool start = quiet_samples_ >= kRearmSamples;
            quiet_samples_ = 0;
            return start;
        }
        quiet_samples_ += std::min<size_t>(samples, kRearmSamples - quiet_samples_);
        if (quiet_samples_ >= 4000) {
            const uint32_t target = std::clamp<uint32_t>(mean, 8, 2048) * 256;
            noise_q8_ = (noise_q8_ * 31 + target) / 32;
        }
        return false;
    }

private:
    static constexpr uint32_t kRearmSamples = 14400;  // 900 ms at 16 kHz.
    uint32_t quiet_samples_ = kRearmSamples;
    uint32_t noise_q8_ = 64 * 256;
    uint32_t calibration_samples_ = 0;
    std::array<uint32_t, 64> calibration_histogram_{};
};

#endif  // WAKE_SPEECH_WINDOW_H
