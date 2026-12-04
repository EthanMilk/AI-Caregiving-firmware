#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

// Detector-frame history only. Allocate once; feeding never allocates.
class WakePreroll {
public:
    bool Initialize(size_t frame_samples) {
        if (frame_samples == 0 || frame_samples > 2560)
            return false;
        frame_samples_ = frame_samples;
        capacity_ = std::clamp<size_t>(5120 / frame_samples, 1, 16);  // Up to 320 ms.
        data_.resize(frame_samples_ * capacity_);
        Reset();
        return true;
    }
    void Reset() { count_ = next_ = 0; }
    size_t samples() const { return count_ * frame_samples_; }
    void Push(const int16_t* frame) {
        if (capacity_ == 0 || frame == nullptr)
            return;
        std::copy_n(frame, frame_samples_, data_.data() + next_ * frame_samples_);
        next_ = (next_ + 1) % capacity_;
        count_ = std::min(count_ + 1, capacity_);
    }
    template <class Callback>
    bool Replay(Callback callback) const {
        if (capacity_ == 0)
            return true;
        const size_t first = (next_ + capacity_ - count_) % capacity_;
        for (size_t i = 0; i < count_; ++i)
            if (!callback(data_.data() + ((first + i) % capacity_) * frame_samples_))
                return false;
        return true;
    }

private:
    std::vector<int16_t> data_;
    size_t frame_samples_ = 0, capacity_ = 0, next_ = 0, count_ = 0;
};
