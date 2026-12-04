#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace s31 {
constexpr size_t kPreviewWidth = 280, kPreviewHeight = 210;

inline std::pair<size_t, size_t> PreviewSize(size_t width, size_t height) {
    if (!width || !height || width > 1280 || height > 720)
        return {};
    size_t out_width = std::min(width, kPreviewWidth);
    size_t out_height = std::max(size_t{1}, height * out_width / width);
    if (out_height > kPreviewHeight) {
        out_height = kPreviewHeight;
        out_width = std::max(size_t{1}, width * out_height / height);
    }
    return {out_width, out_height};
}

// Downsample once to the panel's exact pixel grid. Preserve RGB565 component
// values and average the covered source pixels instead of scaling again in LVGL.
inline bool ResizePreview(const uint8_t* source, size_t bytes, size_t width, size_t height,
                          size_t stride, uint16_t* output, size_t out_width, size_t out_height) {
    if (!source || !output || !width || !height || width > 1280 || height > 720 ||
        stride < width * 2 || stride > bytes / height || !out_width || !out_height ||
        out_width > std::min(width, kPreviewWidth) || out_height > std::min(height, kPreviewHeight))
        return false;
    for (size_t y = 0; y < out_height; ++y) {
        const size_t first_y = y * height / out_height;
        const size_t end_y = (y + 1) * height / out_height;
        for (size_t x = 0; x < out_width; ++x) {
            const size_t first_x = x * width / out_width;
            const size_t end_x = (x + 1) * width / out_width;
            unsigned red = 0, green = 0, blue = 0, count = 0;
            for (size_t sy = first_y; sy < end_y; ++sy) {
                for (size_t sx = first_x; sx < end_x; ++sx) {
                    const auto* pixel = source + sy * stride + sx * 2;
                    const uint16_t value = uint16_t(pixel[0]) | (uint16_t(pixel[1]) << 8);
                    red += (value >> 11) & 31;
                    green += (value >> 5) & 63;
                    blue += value & 31;
                    ++count;
                }
            }
            output[y * out_width + x] =
                uint16_t((((red + count / 2) / count) << 11) |
                         (((green + count / 2) / count) << 5) | ((blue + count / 2) / count));
        }
    }
    return true;
}
}  // namespace s31
