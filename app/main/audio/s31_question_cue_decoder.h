#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

class S31QuestionCueDecoder {
public:
    int16_t Next(const uint8_t* data, size_t sample) {
        static constexpr int kSteps[] = {
            7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
            34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
            157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
            724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
            3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
            11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
        };
        static constexpr int kIndexChange[] = {-1, -1, -1, -1, 2, 4, 6, 8};
        const unsigned packed = data[sample / 2];
        const unsigned code = sample % 2 == 0 ? packed >> 4 : packed & 15;
        const int step = kSteps[index_];
        int delta = step >> 3;
        if (code & 4) delta += step;
        if (code & 2) delta += step >> 1;
        if (code & 1) delta += step >> 2;
        predictor_ = std::clamp(predictor_ + (code & 8 ? -delta : delta), -32768, 32767);
        index_ = std::clamp(index_ + kIndexChange[code & 7], 0, 88);
        return static_cast<int16_t>(predictor_);
    }

private:
    int predictor_ = 0;
    int index_ = 0;
};
