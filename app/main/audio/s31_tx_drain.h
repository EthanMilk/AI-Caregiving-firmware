#pragma once

#include <cstdint>

// A TX completion denotes a DMA descriptor, not a speaker measurement.
namespace S31TxDrain {
constexpr unsigned kDescriptorCount = 6;
// Include the descriptor currently on the wire and the callback/clear edge.
constexpr bool Complete(uint32_t start, uint32_t completed) {
    return uint32_t(completed - start) >= kDescriptorCount + 1;
}
void DescriptorSent();
uint32_t Completed();
bool StopReady(int64_t command_started_us);
uint32_t StopMarker();
}
