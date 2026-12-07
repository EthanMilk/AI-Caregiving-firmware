#pragma once

// The LCD reads the latest successful voice write without taking the audio
// queue lock. Scope checks belong to the writer that owns the PCM.
namespace S31PlaybackFace {
enum class Source { Silent, Greeting, Cue, Answer };
Source Current();
}
