#pragma once

#include <esp_ns.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

// Standalone mild NS, after AEC and only for conversational uplink. It never
// mutates AFE buffers, the playback reference or the offline wake detector.
class UplinkNoiseSuppressor {
public:
    UplinkNoiseSuppressor() = default;
    UplinkNoiseSuppressor(const UplinkNoiseSuppressor&) = delete;
    UplinkNoiseSuppressor& operator=(const UplinkNoiseSuppressor&) = delete;
    ~UplinkNoiseSuppressor() {
        if (handle_ != nullptr)
            ns_destroy(handle_);
    }

    bool Initialize() {
        if (handle_ == nullptr)
            handle_ = ns_pro_create(10, 0, 16000);
        ResetFrames();
        return ready();
    }
    bool ready() const { return handle_ != nullptr; }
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
        // Exactly 10 ms of fixed delay, including arbitrary frame boundaries.
        // Read before writing so input/output may alias without losing samples.
        for (size_t i = 0; i < samples; ++i) {
            const auto sample = input[i];
            output[i] = output_[position_];
            input_[position_++] = sample;
            if (position_ == input_.size()) {
                position_ = 0;
                ns_process(handle_, input_.data(), output_.data());
            }
        }
    }

private:
    ns_handle_t handle_ = nullptr;
    std::array<int16_t, 160> input_{};
    std::array<int16_t, 160> output_{};
    size_t position_ = 0;
};
