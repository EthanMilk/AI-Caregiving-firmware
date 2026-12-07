#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include "s31_local_barge.h"
#include "audio/s31_near_voice.h"
#include "audio/s31_playback_flow.h"

// Compare the microphone with actual DMA playback over a short range of acoustic
// delays. A missing DMA reference cannot establish double talk. A near-speech
// hint does not execute a wake command.
class S31NearSpeech {
public:
    void Reset() { *this = S31NearSpeech{}; }

    void Feed(const int16_t* data, size_t frames, bool paired, uint32_t now_ms,
              uint32_t capture_end, float microphone_gain) {
        if (!paired || (have_capture_ && capture_end - previous_end_ != frames)) {
            S31LocalBarge::Get().Raw(now_ms, capture_end, 0, 0, false, false, false);
            Reset();
            if (!paired)
                return;
        }
        have_capture_ = true;
        previous_end_ = capture_end;
        for (size_t i = 0; i < frames; ++i) {
            mic_sum_ += data[2 * i];
            far_sum_ += data[2 * i + 1];
            if (++downsample_ != 8)
                continue;
            mic_[index_ % kWindow] = mic_sum_ / 8;
            far_[index_ % kRing] = far_sum_ / 8;
            ++index_;
            downsample_ = 0;
            mic_sum_ = far_sum_ = 0;
            if (++collected_ < kWindow)
                continue;
            collected_ = 0;
            if (filled_windows_ < 3)
                ++filled_windows_;
            const uint32_t end = capture_end - uint32_t(frames - i - 1);
            if (filled_windows_ >= 3 && ObserveWindow(now_ms, end, microphone_gain)) {
                last_near_ms_ = now_ms;
                window_end_ = end;
                valid_ = true;
            }
        }
    }

    bool Recent(uint32_t now_ms) const { return valid_ && now_ms - last_near_ms_ <= 110; }
    uint32_t WindowEnd() const { return window_end_; }

private:
    static constexpr unsigned kWindow = S31LocalBarge::kRawWindowSamples / 8;
    static constexpr unsigned kRing = 256, kDelay = 96;
    bool ObserveWindow(uint32_t stamp, uint32_t end, float microphone_gain) const {
        float mic_power = 0, recent_far = 0;
        for (unsigned i = 0; i < kWindow; ++i) {
            const auto j = index_ - kWindow + i;
            const float m = mic_[j % kWindow], r = far_[j % kRing];
            mic_power += m * m;
            recent_far += r * r;
        }
        // Once physical DAC samples are quiet, the listening microphone can
        // carry a soft syllable below the ordinary double-talk trigger level.
        // Continue searching all echo delays and keep the pitch/voice checks.
        const bool render_quiet = recent_far <= kWindow * 65.f * 65.f;
        // Preserve the thresholds after moving gain out of the ADC. The
        // correlation below uses the actual paired PCM.
        const float rated_power = mic_power * microphone_gain * microphone_gain;
        const float floor = render_quiet && rated_power > 4.f * recent_far ? 72.5f : 145.f;
        bool independent = rated_power >= kWindow * floor * floor;
        float strongest = 0, strongest_far = 1;
        for (unsigned lag = 0; independent && lag <= kDelay; ++lag) {
            float cross = 0, far_power = 0;
            for (unsigned i = 0; i < kWindow; ++i) {
                const auto j = index_ - kWindow + i;
                const float ref = far_[(j - lag) % kRing];
                cross += mic_[j % kWindow] * ref;
                far_power += ref * ref;
            }
            if (far_power > kWindow * 12.f * 12.f) {
                const float squared = cross * cross;
                if (squared * strongest_far > strongest * far_power) {
                    strongest = squared;
                    strongest_far = far_power;
                }
                if (squared > .46f * mic_power * far_power) independent = false;
            }
        }
        bool pitched = false;
        if (independent) {
            // At 2 kHz these lags span adult and child voices. Ignore level
            // offsets so a single DC step cannot qualify as pitched speech.
            for (unsigned lag = 4; lag <= 28 && !pitched; ++lag) {
                float xx = 0, yy = 0, xy = 0;
                for (unsigned i = lag + 1; i < kWindow; ++i) {
                    const unsigned j = index_ - kWindow + i;
                    const int x = mic_[j % kWindow] - mic_[(j - 1) % kWindow];
                    const int y = mic_[(j - lag) % kWindow] - mic_[(j - lag - 1) % kWindow];
                    xx += float(x) * x;
                    yy += float(y) * y;
                    xy += float(x) * y;
                }
                pitched = xy > 0 && xy * xy > .38f * xx * yy;
            }
        }
        S31LocalBarge::Get().Raw(stamp, end, rated_power / kWindow, recent_far / kWindow,
                                 independent, pitched, true);
        if (independent && pitched && recent_far >= kWindow * 55.f * 55.f) {
            S31NearVoice::Get().NearWindow(stamp);
            S31PlaybackFlow::Get().EchoVote(stamp, end, unsigned(1024.f * strongest / (mic_power * strongest_far)),
                                           unsigned(mic_power / kWindow), unsigned(recent_far / kWindow));
        }
        return independent && rated_power >= kWindow * 260.f * 260.f &&
               recent_far >= kWindow * 55.f * 55.f;
    }
    std::array<int16_t, kWindow> mic_{};
    std::array<int16_t, kRing> far_{};
    unsigned index_ = 0, downsample_ = 0, collected_ = 0, filled_windows_ = 0;
    int32_t mic_sum_ = 0, far_sum_ = 0;
    uint32_t last_near_ms_ = 0, previous_end_ = 0, window_end_ = 0;
    bool valid_ = false, have_capture_ = false;
};
