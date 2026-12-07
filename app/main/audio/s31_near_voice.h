#pragma once

#include <atomic>
#include <cstdint>

class S31NearVoice {
public:
    static S31NearVoice& Get() {
        static S31NearVoice instance;
        return instance;
    }

    // The capture task publishes a hint only after two distinct windows.
    void NearWindow(uint32_t now) {
        if (previous_near_ && now - previous_near_ <= 82)
            near_at_.store(now, std::memory_order_relaxed);
        previous_near_ = now;
    }

    bool Recent(uint32_t now) const {
        const auto stamp = near_at_.load(std::memory_order_relaxed);
        return stamp && now - stamp <= 110;
    }

private:
    uint32_t previous_near_ = 0;
    std::atomic<uint32_t> near_at_{0};
};
