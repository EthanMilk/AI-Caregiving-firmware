#pragma once

#include <algorithm>
#include <cstdint>

namespace sparkbot {
// Paginate the measured label by complete lines. These windows stay inside a
// server page, so enlarging text does not change reading/audio page identities.
class LearningTextWindow {
public:
    void Configure(int text_height, int line_height, int available_height) {
        const int line = std::max(1, line_height);
        height_ = std::max(1, available_height / line) * line;
        count_ = std::max(1, (std::max(0, text_height) + height_ - 1) / height_);
    }
    int height() const { return height_; }
    unsigned count() const { return count_; }
    int Offset(unsigned page) const { return std::min(page, count_ - 1) * height_; }
    unsigned ForAudio(uint32_t position_ms, uint32_t duration_ms) const {
        if (!duration_ms)
            return std::min<uint32_t>(count_ - 1, position_ms / 6500);
        return std::min<uint64_t>(count_ - 1,
                                  static_cast<uint64_t>(position_ms) * count_ / duration_ms);
    }

private:
    int height_ = 1;
    unsigned count_ = 1;
};
}  // namespace sparkbot
