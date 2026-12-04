#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <esp_heap_caps.h>
#include <miniz.h>

namespace sparkbot::s31_assets {

// The image descriptors keep these addresses while LVGL draws or caches them.
// Decode each compiled bitmap on first use and retain it in PSRAM.
class PackedBitmap {
public:
    template <size_t CompressedBytes>
    constexpr PackedBitmap(const uint8_t (&compressed)[CompressedBytes], size_t pixel_bytes)
        : compressed_(compressed), compressed_bytes_(CompressedBytes), pixel_bytes_(pixel_bytes) {}

    [[gnu::noinline]] const uint8_t* Pixels() const {
        auto* pixels = pixels_.load(std::memory_order_acquire);
        if (pixels != nullptr)
            return pixels;

        constexpr uint32_t capabilities = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        auto* output = static_cast<uint8_t*>(heap_caps_malloc(pixel_bytes_, capabilities));
        if (output == nullptr)
            return nullptr;
        void* scratch = heap_caps_malloc(sizeof(tinfl_decompressor), capabilities);
        if (scratch == nullptr) {
            heap_caps_free(output);
            return nullptr;
        }

        // The ROM convenience function needs a decoder-sized stack buffer.
        // The LVGL and application tasks keep the decoder state in PSRAM.
        auto* decoder = ::new (scratch) tinfl_decompressor;
        tinfl_init(decoder);
        size_t consumed = compressed_bytes_;
        size_t produced = pixel_bytes_;
        const auto status = tinfl_decompress(
            decoder, compressed_, &consumed, output, output, &produced,
            TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
        heap_caps_free(decoder);
        if (status != TINFL_STATUS_DONE || produced != pixel_bytes_ || consumed != compressed_bytes_) {
            heap_caps_free(output);
            return nullptr;
        }

        if (!pixels_.compare_exchange_strong(pixels, output, std::memory_order_acq_rel)) {
            heap_caps_free(output);
            return pixels;
        }
        return output;
    }

private:
    const uint8_t* const compressed_;
    const size_t compressed_bytes_;
    const size_t pixel_bytes_;
    mutable std::atomic<uint8_t*> pixels_{nullptr};
};

}  // namespace sparkbot::s31_assets

