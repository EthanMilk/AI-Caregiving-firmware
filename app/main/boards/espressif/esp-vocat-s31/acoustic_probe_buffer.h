#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

// Storage belongs to the explicitly started USB diagnostic worker. The audio
// task only copies samples into this bounded buffer; it never allocates or
// writes to USB. The caller serializes Arm/Push/Detach.
class S31AcousticProbeBuffer {
public:
    void Arm(int16_t* storage, size_t capacity) {
        storage_ = storage;
        capacity_ = storage ? capacity : 0;
        used_ = invalid_ = 0;
    }
    void Push(const int16_t* data, size_t samples, size_t stride) {
        if (storage_ == nullptr || used_ == capacity_)
            return;
        if (data == nullptr || stride == 0 || samples % stride != 0) {
            ++invalid_;
            return;
        }
        const size_t count = std::min(samples / stride, capacity_ - used_);
        for (size_t i = 0; i < count; ++i)
            storage_[used_++] = data[i * stride];
    }
    bool complete() const { return capacity_ != 0 && used_ == capacity_ && invalid_ == 0; }
    size_t size() const { return used_; }
    void Detach() { storage_ = nullptr; }

private:
    int16_t* storage_ = nullptr;
    size_t capacity_ = 0;
    size_t used_ = 0;
    size_t invalid_ = 0;
};
