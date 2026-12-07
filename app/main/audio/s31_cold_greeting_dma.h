#pragma once

#include <cstdint>

// The writer arms one existing PCM write. The S31 I2S callback timestamps
// completion of the corresponding DMA slot without holding up later audio.
namespace S31ColdGreetingDma {
void Begin(uint32_t ticket);
void WatchWrite(uint32_t ticket);
int64_t CompletedUs(uint32_t ticket);

struct CuePlayback {
    int64_t first = 0;
    int64_t last = 0;
    int64_t answer = 0;
};
void BeginCue(uint32_t token);
void WatchCueWrite(uint32_t token);
void WatchAnswerWrite(uint32_t token);
CuePlayback CueTimes(uint32_t token);
}
