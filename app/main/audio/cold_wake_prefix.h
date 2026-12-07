#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

// PCM stays local after the wake detector has fired. Codec framing is chosen
// only after the channel handshake. Never send the surviving half of an input
// that overflowed the one-second capture, or a prefix owned by a different wake.
class ColdWakePrefix {
public:
    struct Frame { std::vector<int16_t> samples; int64_t at_us; };
    uint32_t Begin(int64_t now) {
        Clear();
        if (++epoch_ == 0) ++epoch_;
        token_ = epoch_;
        born_ = now;
        return token_;
    }
    bool Owns(uint32_t token) const { return token && token == token_; }
    uint32_t Token() const { return token_; }
    void Clear() {
        token_ = 0;
        frames_.clear();
        samples_ = 0;
        lost_ = false;
    }
    bool Store(std::vector<int16_t>&& pcm, int64_t now) {
        if (!token_) return false;
        if (!lost_ && (!Timely(now) || frames_.size() >= 50 || pcm.empty() ||
                       pcm.size() > 16000 - samples_)) {
            lost_ = true;
            frames_.clear();
        }
        if (!lost_) {
            samples_ += pcm.size();
            frames_.push_back({std::move(pcm), now});
        }
        return true;
    }
    template<typename Queue>
    bool Finish(uint32_t token, int64_t now, Queue queue) {
        if (!Owns(token)) return false;
        bool intact = !lost_ && Timely(now);
        if (intact)
            for (auto& f : frames_) queue(std::move(f.samples), f.at_us);
        Clear();
        return intact;
    }
private:
    bool Timely(int64_t now) const { return now >= born_ && now - born_ <= 1800000; }
    uint32_t epoch_ = 0, token_ = 0;
    size_t samples_ = 0;
    int64_t born_ = 0;
    bool lost_ = false;
    std::vector<Frame> frames_;
};
