#pragma once

#include <cstdint>

// Transport-independent: a gap must be acknowledged before any suffix audio
// is sent. MQTT control and UDP audio are not assumed to arrive in order.
class AudioCaptureContinuity {
public:
    enum class Decision { kSend, kNotifyGap, kAwaitAck };

    void Reset(bool enabled) {
        enabled_ = enabled;
        waiting_ = have_sequence_ = false;
        sequence_ = dropped_generation_ = gap_id_ = 0;
    }

    Decision Inspect(uint32_t sequence, uint32_t dropped_generation) {
        if (!enabled_ || sequence == 0) {
            return Decision::kSend;
        }
        if (waiting_) {
            return Decision::kAwaitAck;
        }
        uint32_t next = sequence_ + 1;
        if (next == 0) {
            next = 1;
        }
        if (dropped_generation != dropped_generation_ || (have_sequence_ && sequence != next)) {
            dropped_generation_ = dropped_generation;
            waiting_ = true;
            have_sequence_ = false;
            if (++gap_id_ == 0) {
                ++gap_id_;
            }
            return Decision::kNotifyGap;
        }
        sequence_ = sequence;
        have_sequence_ = true;
        return Decision::kSend;
    }

    bool Acknowledge(uint32_t gap_id) {
        if (!enabled_ || !waiting_ || gap_id != gap_id_) {
            return false;
        }
        waiting_ = false;
        return true;
    }

    uint32_t gap_id() const { return gap_id_; }

private:
    bool enabled_ = false;
    bool waiting_ = false;
    bool have_sequence_ = false;
    uint32_t sequence_ = 0;
    uint32_t dropped_generation_ = 0;
    uint32_t gap_id_ = 0;
};
