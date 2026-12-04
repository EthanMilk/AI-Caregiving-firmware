#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

// Only AudioService touches these frames, under its queue mutex. Allocation is
// done once, before standby. Exactly one authenticated listen.start can take them.
class S31WakePrefix {
public:
    static constexpr size_t kSamples = 320;
    static constexpr size_t kFrames = 500;
    static constexpr size_t kLeadFrames = 32;
    static constexpr size_t kTailFrames = 80;
    static constexpr int64_t kWaitUs = 26000000;
    struct Frame { int64_t at; int16_t samples[kSamples]; };
    void Attach(Frame* memory) { frames_ = memory; }
    bool Begin(uint32_t token, int64_t now) {
        Clear();
        if (!token || !frames_) return false;
        token_ = token;
        begin_ = now;
        return true;
    }
    bool Owns(uint32_t token) const { return token && token_ == token; }
    bool Current(int64_t now) const {
        return token_ && !lost_ && now >= begin_ && now - begin_ <= kWaitUs;
    }
    bool Store(const int16_t* data, size_t size, int64_t now, bool voice) {
        if (!token_) return false;
        if (!Current(now) || size != kSamples) {
            lost_ = true;
            return true;
        }
        if (sealed_) return true;
        if (!heard_voice_ && !voice && used_ == kLeadFrames) {
            std::memset(&frames_[head_], 0, sizeof(Frame));
            head_ = (head_ + 1) % kFrames;
            --used_;
        }
        if (used_ == kFrames) {
            lost_ = true;
            return true;
        }
        auto& frame = frames_[(head_ + used_++) % kFrames];
        frame.at = now;
        std::memcpy(frame.samples, data, sizeof(frame.samples));
        if (voice) {
            heard_voice_ = true;
            quiet_after_voice_ = 0;
        } else if (heard_voice_ && ++quiet_after_voice_ == kTailFrames) {
            // Waiting for the network must not evict a completed first question.
            sealed_ = true;
        }
        return true;
    }
    template<class Consumer>
    bool Finish(uint32_t token, int64_t now, Consumer push) {
        if (!Owns(token)) return false;
        const bool valid = Current(now);
        if (valid) {
            for (size_t index = 0; index < used_; ++index)
                push(frames_[(head_ + index) % kFrames]);
        }
        Clear();
        return valid;
    }
    size_t Count() const { return used_; }
    bool Sealed() const { return sealed_; }
    void Clear() {
        for (size_t index = 0; index < used_; ++index)
            std::memset(&frames_[(head_ + index) % kFrames], 0, sizeof(Frame));
        head_ = 0;
        used_ = 0;
        token_ = 0;
        lost_ = false;
        heard_voice_ = false;
        sealed_ = false;
        quiet_after_voice_ = 0;
    }
private:
    Frame* frames_ = nullptr;
    size_t head_ = 0;
    size_t used_ = 0;
    int64_t begin_ = 0;
    uint32_t token_ = 0;
    bool lost_ = false;
    bool heard_voice_ = false;
    bool sealed_ = false;
    size_t quiet_after_voice_ = 0;
};
