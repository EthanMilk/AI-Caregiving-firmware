#pragma once

#include <algorithm>
#include <cstdint>

// Serialized by the codec's capture-gain mutex. Keep attenuation beyond the
// final write while queued I2S audio and its acoustic tail drain.
class S31PlaybackCaptureGain {
public:
    explicit S31PlaybackCaptureGain(bool enabled) : enabled_(enabled) {}
    void PlaybackAt(uint32_t now_ms) {
        if (enabled_) {
            last_playback_ms_ = now_ms;
            active_ = true;
        }
    }
    int GainAt(uint32_t now_ms, int baseline_db) {
        if (active_ && static_cast<uint32_t>(now_ms - last_playback_ms_) >= kTailMs)
            active_ = false;
        return active_ ? std::min(baseline_db, kPlaybackGainDb) : baseline_db;
    }
    void Reset() { active_ = false; }

private:
    // Retain speech headroom during AEC playback without dropping a quiet
    // interruption by the full 12dB listening-to-playback gain difference.
    static constexpr int kPlaybackGainDb = 6;
    static constexpr uint32_t kTailMs = 250;
    const bool enabled_;
    bool active_ = false;
    uint32_t last_playback_ms_ = 0;
};
