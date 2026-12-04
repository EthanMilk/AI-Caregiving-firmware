#ifndef WAKE_WORD_FRONTEND_H
#define WAKE_WORD_FRONTEND_H

#include <esp_agc.h>
#include <esp_ns.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

// Detector-only 16 kHz mono preprocessing. The standalone ESP-SR APIs avoid
// optional AFE control slots that are absent from some prebuilt FD libraries.
// A fixed 10 ms delay preserves every sample across arbitrary input boundaries.
class WakeWordFrontend {
public:
    ~WakeWordFrontend() {
        if (agc_ != nullptr)
            esp_agc_close(agc_);
        if (ns_ != nullptr)
            ns_destroy(ns_);
    }

    WakeWordFrontend() = default;
    WakeWordFrontend(const WakeWordFrontend&) = delete;
    WakeWordFrontend& operator=(const WakeWordFrontend&) = delete;

    bool Initialize(int compression_gain_db = 9, bool fixed_gain = false,
                    bool noise_suppression = true) {
        if (ready())
            return true;
        noise_suppression_ = noise_suppression;
        if (noise_suppression_) {
            ns_ = ns_pro_create(10, 0, 16000);
            if (ns_ == nullptr)
                return false;
        }
        // A two-syllable wake must not wait for adaptive gain to settle.
        agc_ = esp_agc_open(fixed_gain ? AGC_MODE_3 : AGC_MODE_2, 16000);
        if (agc_ == nullptr) {
            if (ns_ != nullptr) {
                ns_destroy(ns_);
                ns_ = nullptr;
            }
            return false;
        }
        set_agc_config(agc_, std::clamp(compression_gain_db, 0, 30), 1, 9);
        // Keep the limiter and -9 dBFS target for nearby/loud speech.
        ResetFrames();
        return true;
    }

    bool ready() const { return agc_ != nullptr && (!noise_suppression_ || ns_ != nullptr); }
    bool failed() const { return failed_; }

    // Called by the input owner when a new wake generation starts. Do not
    // retain a partial frame or delayed audio from the preceding conversation.
    void ResetFrames() {
        position_ = 0;
        input_.fill(0);
        output_.fill(0);
    }

    void Process(const int16_t* input, int16_t* output, size_t samples) {
        if (!ready()) {
            std::copy_n(input, samples, output);
            return;
        }
        for (size_t i = 0; i < samples; ++i) {
            const int16_t sample = input[i];
            output[i] = output_[position_];
            input_[position_++] = sample;
            if (position_ != kFrameSamples)
                continue;
            position_ = 0;
            if (!failed_) {
                if (ns_ != nullptr) {
                    ns_process(ns_, input_.data(), denoised_.data());
                } else {
                    // Weak short wake syllables must not be suppressed as
                    // stationary noise. Keep fixed gain and its limiter.
                    denoised_ = input_;
                }
                if (esp_agc_process(agc_, denoised_.data(), output_.data(), kFrameSamples, 16000) >=
                    0)
                    continue;
                failed_ = true;
            }
            // Keep the same delay and raw samples on an algorithm failure.
            output_ = input_;
        }
    }

private:
    static constexpr size_t kFrameSamples = 160;
    ns_handle_t ns_ = nullptr;
    void* agc_ = nullptr;
    std::array<int16_t, kFrameSamples> input_{};
    std::array<int16_t, kFrameSamples> denoised_{};
    std::array<int16_t, kFrameSamples> output_{};
    size_t position_ = 0;
    bool failed_ = false;
    bool noise_suppression_ = true;
};

#endif  // WAKE_WORD_FRONTEND_H
