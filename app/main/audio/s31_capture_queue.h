#pragma once

#include <cstdint>
#include <cstring>
#include <vector>
#include "esp_heap_caps.h"

// Protected by AudioService::audio_queue_mutex_. The capture task never waits
// for the encoder or socket. Only one frame at a time needs internal heap.
class S31CaptureQueue {
public:
    struct Frame {
        uint32_t sequence, end, timestamp, epoch;
        uint16_t size;
    };

    bool Allocate(size_t frames, size_t max_bytes) {
        if (storage_) return true;
        if (!max_bytes || max_bytes > UINT16_MAX) return false;
        stride_ = (sizeof(Frame) + max_bytes + 3) & ~size_t(3);
        storage_ = static_cast<uint8_t*>(heap_caps_malloc(
            frames * stride_, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!storage_) return false;
        capacity_ = frames;
        return true;
    }

    ~S31CaptureQueue() { heap_caps_free(storage_); }
    bool Ready() const { return storage_ != nullptr; }
    bool Empty() const { return count_ == 0; }
    void Clear() { head_ = count_ = 0; }

    // A full queue loses exactly its oldest frame. Its sequence hole remains
    // visible to the transport when that position reaches the front.
    bool Push(Frame frame, const void* bytes) {
        bool intact = count_ < capacity_;
        if (!intact) Drop();
        auto* dst = Slot(count_);
        std::memcpy(dst, &frame, sizeof(frame));
        std::memcpy(dst + sizeof(frame), bytes, frame.size);
        ++count_;
        return intact;
    }

    template<typename T> Frame Pop(std::vector<T>& bytes) {
        auto* src = Slot(0);
        Frame frame;
        std::memcpy(&frame, src, sizeof(frame));
        bytes.resize(frame.size / sizeof(T));
        std::memcpy(bytes.data(), src + sizeof(frame), frame.size);
        Drop();
        return frame;
    }

private:
    uint8_t* Slot(size_t offset) { return storage_ + ((head_ + offset) % capacity_) * stride_; }
    void Drop() { head_ = (head_ + 1) % capacity_; --count_; }
    uint8_t* storage_ = nullptr;
    size_t head_ = 0, count_ = 0, capacity_ = 0, stride_ = 0;
};

