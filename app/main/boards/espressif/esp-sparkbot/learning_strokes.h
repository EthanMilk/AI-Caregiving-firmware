#pragma once

#include <charconv>
#include <cstdint>
#include <string_view>
#include <vector>

namespace sparkbot {
struct LearningPoint {
    int16_t x;
    int16_t y;
};
// A compact, bounded trajectory format avoids thousands of cJSON heap nodes.
inline bool ParseLearningStrokes(std::string_view input,
                                 std::vector<std::vector<LearningPoint>>& output) {
    output.clear();
    if (input.size() > 12288)
        return false;
    if (input.empty())
        return true;
    std::vector<std::vector<LearningPoint>> parsed(1);
    const char* position = input.data();
    const char* end = position + input.size();
    while (position < end) {
        int x = 0, y = 0;
        auto a = std::from_chars(position, end, x);
        if (a.ec != std::errc() || a.ptr == end || *a.ptr != ':')
            return false;
        auto b = std::from_chars(a.ptr + 1, end, y);
        if (b.ec != std::errc() || x < -128 || x > 1152 || y < -128 || y > 1152)
            return false;
        parsed.back().push_back({static_cast<int16_t>(x), static_cast<int16_t>(y)});
        if (parsed.back().size() > 48)
            return false;
        position = b.ptr;
        if (position == end)
            break;
        if (*position == '|') {
            if (parsed.size() == 48)
                return false;
            parsed.emplace_back();
        } else if (*position != ',') {
            return false;
        }
        if (++position == end)
            return false;
    }
    output = std::move(parsed);
    return true;
}
}  // namespace sparkbot
