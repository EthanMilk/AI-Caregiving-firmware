#pragma once

#include "learning_strokes.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace sparkbot {
inline void TraceLearningStroke(const std::vector<LearningPoint>& source, uint32_t fraction,
                                std::vector<LearningPoint>& result) {
    result.clear();
    if (source.empty())
        return;
    if (fraction >= 65535) {
        result = source;
        return;
    }
    double length = 0;
    for (size_t i = 1; i < source.size(); ++i)
        length += std::hypot(source[i].x - source[i - 1].x, source[i].y - source[i - 1].y);
    double remaining = length * fraction / 65535.0;
    result.push_back(source.front());
    for (size_t i = 1; i < source.size(); ++i) {
        const double segment =
            std::hypot(source[i].x - source[i - 1].x, source[i].y - source[i - 1].y);
        if (remaining >= segment) {
            result.push_back(source[i]);
            remaining -= segment;
            continue;
        }
        const double ratio = segment > 0 ? remaining / segment : 0;
        result.push_back({static_cast<int16_t>(std::lround(
                              source[i - 1].x + ratio * (source[i].x - source[i - 1].x))),
                          static_cast<int16_t>(std::lround(
                              source[i - 1].y + ratio * (source[i].y - source[i - 1].y)))});
        break;
    }
    if (result.size() == 1)
        result.push_back(result.front());
}

// Bound both tiles and LVGL line objects even for a complex character.
inline std::vector<std::pair<size_t, size_t>> LearningProcessPages(size_t strokes) {
    std::vector<std::pair<size_t, size_t>> pages;
    if (strokes > 48)
        return pages;
    for (size_t index = 0; index < strokes;) {
        const size_t begin = index;
        size_t lines = 0;
        while (index < strokes && index - begin < 9 && lines + index + 1 <= 96)
            lines += ++index;
        pages.emplace_back(begin, index);
    }
    return pages;
}
}  // namespace sparkbot
