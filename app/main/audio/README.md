# Audio Service Architecture

`AudioService` owns one input engine and keeps codec I/O, Opus encoding/decoding,
and network queues independent from the chip-specific speech pipeline.

## Input engines

The old `AudioProcessor + WakeWord` combinations have been replaced by a single
`AudioEngine` interface. `AudioInputTask` reads PCM once and feeds exactly one
engine.

| Target | Engine | Wake word | Uplink processing |
| --- | --- | --- | --- |
| ESP32-S3 / ESP32-P4 / ESP32-S31 | `AfeAudioEngine` | WakeNet inside AFE, or MultiNet fed from AFE output | FD AEC + VAD when audio processing is enabled |
| ESP32 / ESP32-C3 / ESP32-C5 / ESP32-C6 | `LiteAudioEngine` | Standalone WakeNet when configured | Raw mono PCM |

`AfeAudioEngine` owns a single FD AFE instance. WakeNet and voice uplink share
that instance, so enabling both no longer creates two AFE pipelines. For custom
MultiNet wake words, AFE fetch output is passed to `CustomWakeWord`; MultiNet is
not created on the smaller targets.

`AudioService::GetWakeWords()` returns the phrases supported by the initialized
engine, independently of the last detected phrase. WakeNet lists only active
models; MultiNet lists the display text of commands with the `wake` action.
After successful startup, the first idle state enables wake-word detection and
shows these phrases in an assistant chat message after idle UI cleanup. The
message is removed after five seconds on OLED and LCD displays. The timeout only
removes the matching hint, preserving newer messages and alerts. Disabled or failed
wake-word detection and startup errors suppress the hint; subsequent idle transitions
do not repeat it.

The AFE uses `FD_LOW_COST` AEC. Boards that require ASR-confirmed interruption
use `AEC_NLP_LEVEL_NORMAL` to preserve near-end speech during playback; other
boards retain `AEC_NLP_LEVEL_VERYAGGR`.

SparkBot opts into standalone mild WebRTC noise suppression and digital automatic
gain control for its custom MultiNet detector input. A fixed 10 ms frame adapter
preserves all samples across input block boundaries. It does not alter AFE output,
playback reference, conversational uplink, or the raw wake upload cache. The
additional per-block gain is bypassed when this frontend initializes; failed
initialization retains the bounded legacy gain. Processing failure retains raw
samples with the same delay. Reactivation discards partial/delayed old frames.

AFE NS/AGC initialization and optional runtime control slots remain unused: the
installed FD binary did not initialize `WEBRTC` NS and reset during candidate
startup. The standalone API is tested separately. Runtime logs report activation,
processed levels and failures; builds do not establish acoustic wake accuracy or
a usable distance.

SparkBot also re-aligns MultiNet's command window at a speech onset after at
least 900 ms of quiet. An adaptive energy estimate selects when to re-align;
it never suppresses PCM, changes the keyword threshold, or emits a wake event.
One preceding detector frame is replayed before the current frame to retain the
quiet beginning of a word. Pre-roll cannot trigger by itself, and activation
generation checks reject any old in-flight work. Natural pauses shorter than
the rearm interval retain the existing window. Only the input owner calls
`clean()`; the normal continuous recognition path remains active throughout.
Logs include onset resets, timeouts and inference time to test whether window
boundaries contribute to missed wakes. This remains an acoustic hypothesis
until verified with real normal-volume 0–3 m trials.

When wake-word audio upload is enabled, the most recent two seconds of PCM are
stored in a single 64 KB PSRAM ring buffer. WakeNet and MultiNet share the same
cache implementation, and the encoder reads it one Opus frame at a time. This
avoids the previous per-chunk internal-SRAM allocations and temporary PCM
concatenation buffer.

## Input data flow

### Board input layouts

Built-in boards default to one microphone: `M` without a playback reference, or
`MR` when the codec supplies a playback reference. `R` must contain playback
reference samples, not a second microphone. The channel declaration must match
the interleaved PCM returned by the codec.

Multiple-microphone input remains available for developer experiments; the AFE
still derives its format from the codec's microphone and reference counts.
For Box Lite, the final `BoxAudioCodecLite` constructor parameter is
`microphone_channels`, defaulting to `1`. Pass `2` explicitly to test `MMR`
with reference enabled, or `MM` without it. `EnableInput()` and `Read()` use this
count for capture and interleaving. On ESP32-S31-Korvo-1, developers can change
the board's `AUDIO_INPUT_CHANNELS` from `1` to `2` to test `MM`; its codec has no
playback reference. Neither experimental layout is enabled in default builds.

Single-microphone defaults do not imply that ESP-SR FD lacks dual-microphone
support, or guarantee hardware operation. Validate capture, playback, wake/VAD,
interruption, reconnect, and applicable AEC modes on the affected board before
releasing a change. Box Lite's software playback reference also needs timing
and concurrency validation.

```mermaid
flowchart LR
    Mic[Microphone] --> Codec[AudioCodec]
    Codec --> Input[AudioInputTask]
    Input --> Engine[One AudioEngine]
    Engine --> Wake[Wake-word event]
    Engine --> PCM[16 kHz mono PCM]
    PCM --> EncodeQueue[audio_encode_queue_]
    EncodeQueue --> Opus[OpusCodecTask]
    Opus --> SendQueue[audio_send_queue_]
    SendQueue --> App[Application / network]
```

Wake-word detection and voice processing are independent runtime states on the
same engine. Idle MultiNet detection bypasses AEC so quiet wake speech is not
suppressed before a voice channel exists. Other wake paths retain their AEC
behaviour. Conversational processing enables AEC when requested, including
playback and interruption capture.

## Output data flow

```mermaid
flowchart LR
    App[Application / network] --> DecodeQueue[audio_decode_queue_]
    DecodeQueue --> Opus[OpusCodecTask]
    Opus --> PlaybackQueue[audio_playback_queue_]
    PlaybackQueue --> Output[AudioOutputTask]
    Output --> Codec[AudioCodec]
    Codec --> Speaker[Speaker]
```

## Tasks and power management

- `AudioInputTask` reads codec input and feeds the selected engine.
- `AudioOutputTask` drains decoded PCM to the codec output.
- `OpusCodecTask` encodes uplink PCM and decodes downlink packets.
- `AfeAudioEngine` has its own AFE fetch task on S3/P4/S31.

The audio power timer still enables and disables codec ADC/DAC channels based on
activity; the engine refactor does not change that policy.

### Custom wake-word reactivation

MultiNet starts a fresh recognition window for each `CustomWakeWord::Start()`.
Start/Stop publish the running flag and a control generation without waiting for
an in-flight inference. The input owner clears its partial PCM and calls the
model's `clean()` before consuming the first frame of a new generation. A result
produced across a stop/restart is discarded before emitting a wake callback.
This preserves one wake event per activation without resetting a model from a
concurrent control task. The keyword, detection threshold, codec and upload cache
configuration are unchanged.

`scripts/tests/test_custom_wake_word_resume.py` runs the real control/feed methods
against a deterministic host detector. It checks stale input/model cleanup,
standby reactivation, and stopping/restarting during blocked inference. Passing
these tests does not establish acoustic wake accuracy; repeat voice wake-up,
capture, playback, interruption and reconnect checks on the actual device.

For codecs that opt into the detector-only frontend, onset alignment retains a
bounded ring of preceding frames (up to 2,560 samples, 160 ms at 16 kHz). A quiet
syllable before the energy rise is replayed after the model window is cleaned;
history cannot emit a callback on its own. Start/Stop invalidates that history,
including a change made inside a wake callback. The input owner then returns
without reusing cleared input or the previous recognition results.

The optional frontend compression gain defaults to 9 dB; SparkBot selects 24 dB
for the next wake-distance candidate. The limiter and -9 dBFS target remain
enabled. This affects the detector copy, not microphone ADC gain, conversational
capture, AEC, playback or uploaded wake audio. The command threshold remains
0.20 in the current SparkBot profile. Onset replay adds a bounded burst of model
work in the fetch task; monitor its inference time and input drops on hardware.
This candidate still requires near/far accuracy, false-wake and clipping checks;
it is not evidence of stable 0–3 m operation.

### Playback cancellation

The output task snapshots the playback generation when it dequeues PCM. It
checks again after enabling the output device, so a canceled buffer waiting
for codec startup is discarded. A reset during an already-running hardware
write cannot retract those samples; after the write, the old task must not
restore cleared server-AEC timestamps or publish progress for a newer playback.
Codec output remains outside the queue mutex. The host output-generation tests
exercise both cancellation points and normal drain/progress behavior; they do
not establish acoustic interruption delay or replace device validation.

### Network replacement

WebSocket channel attempts clear previous hello/disconnect events and reset
negotiation state. Only the current transport generation can deliver JSON,
audio or closure; a disconnected hello cannot announce an open channel.
Transport destruction completes before its callback event group is released.
Audio header lengths are checked without mutating the receive buffer. A
scheduled channel-close action in the application checks whether a replacement
channel has opened before entering idle or low-power state. This application
check applies to both WebSocket and MQTT channels without changing their wire
formats. Host lifecycle and delayed-callback tests do not replace Wi-Fi outage
or long-duration physical acceptance.

## Queue and allocation policy

The service queues use compile-time fixed-capacity storage. Their existing drop,
wait, and playback-drain policies remain unchanged, but queue growth no longer
allocates deque nodes. `AudioTask` values are stored directly, and Opus encoding
writes into the packet payload instead of allocating a second temporary output
buffer. Packet and PCM buffer pools should only be added after target-side heap
and latency measurements justify their additional ownership complexity.
