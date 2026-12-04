#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

// One full-duplex S31. The capture task publishes only timestamps. The output
// task applies the envelope to fresh PCM before the DAC reference is built.
class S31WakePlaybackGain {
public:
    static S31WakePlaybackGain& Get() {
        static S31WakePlaybackGain instance;
        return instance;
    }

    // Called for each independent, pitched 32 ms microphone/DAC window.
    void NearWindow(uint32_t now) {
        if (previous_near_ && now - previous_near_ <= 82)
            near_at_.store(now, std::memory_order_relaxed);
        previous_near_ = now;
    }

    bool RecentNearVoice(uint32_t now) const {
        const auto stamp = near_at_.load(std::memory_order_relaxed);
        return stamp && now - stamp <= 110;
    }

    // Only the ADC channel can report saturation. The second channel is the
    // physically clocked DAC reference and must be active in the same block.
    void ObserveInput(const int16_t* paired, size_t frames, uint32_t now) {
        unsigned peaks = 0;
        int render_peak = 0;
        for (size_t i = 0; i < frames; ++i) {
            const int input = paired[i * 2];
            const int render = paired[i * 2 + 1];
            peaks += input >= 32760 || input <= -32760;
            render_peak = std::max(render_peak, std::max(render, -render));
        }
        if (!peaks || render_peak < 256) return;
        if (peaks >= 2 || (previous_peak_ && now - previous_peak_ <= 125))
            clipped_at_.store(now, std::memory_order_relaxed);
        previous_peak_ = now;
    }

    // Begin and Scale are serialized by the audio queue mutex.
    void Begin(uint32_t now) {
        began_ = now;
        last_step_ = now - 260;
        ceiling_ = gain_ = 256;
        lowered_for_voice_ = false;
    }

    enum Event { Steady = 0, Headroom = 1, Voice = 2 };
    int Scale(int16_t* pcm, size_t frames, uint32_t now) {
        if (!frames) return Steady;
        auto current = [this, now](uint32_t stamp, uint32_t age) {
            return stamp && now - stamp <= age && now - stamp <= now - began_;
        };
        int events = Steady;
        if (ceiling_ > 128 && now - last_step_ >= 260 &&
            current(clipped_at_.load(std::memory_order_relaxed), 90)) {
            // Hold each 3 dB step for this answer so loud syllables do not pump.
            ceiling_ = ceiling_ == 256 ? 181 : 128;
            last_step_ = now;
            events |= Headroom;
        }
        const bool near = current(near_at_.load(std::memory_order_relaxed), 190);
        if (near && !lowered_for_voice_) events |= Voice;
        lowered_for_voice_ = near;
        const int target = near ? std::min(ceiling_, 72) : ceiling_;
        // 16 kHz, at most 10 ms per output slice. Ramp for quiet transitions.
        const int attack = std::max(1, int(frames) * 64 / 160);
        const int release = std::max(1, int(frames) * 12 / 160);
        const int next = std::clamp(target, gain_ - attack, gain_ + release);
        if (gain_ != 256 || next != 256) {
            for (size_t i = 0; i < frames; ++i) {
                const int gain = gain_ + (next - gain_) * int(i + 1) / int(frames);
                pcm[i] = int16_t(int(pcm[i]) * gain / 256);
            }
        }
        gain_ = next;
        return events;
    }

    int Ceiling() const { return ceiling_; }

private:
    uint32_t previous_near_ = 0, previous_peak_ = 0;
    std::atomic<uint32_t> near_at_{0}, clipped_at_{0};
    uint32_t began_ = 0, last_step_ = 0;
    int ceiling_ = 256, gain_ = 256;
    bool lowered_for_voice_ = false;
};
