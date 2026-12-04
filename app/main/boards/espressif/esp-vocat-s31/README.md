# ESP-VoCat-S31 voice-assistant build

Continuous preview is authorized by a renewable 15-second lease. The voice
server must advertise/use `self.camera.renew_live_preview` for the current
request ID; an expired or canceled request cannot be renewed. Loss of the
audio channel also cancels preview through the optional `Camera::StopPreview`
interface. The electrical verification guard remains a prerequisite. S31
reports no offline-course capability; local wake detection remains available.
Normal unverified builds do not advertise the generic photo tool. Read-only
USB diagnostics remain available; enabling a camera permission in the manager
cannot bypass the board's electrical verification guard.

This board selects ESP32-S31, the ES8389 codec, 360×360 ST77916 QSPI LCD,
Wi-Fi provisioning, offline wake words, the normal XiaoZhi voice/protocol
pipeline, MCP audio controls, and the 22 expression assets preserved from COM6.
Audio is captured at 16 kHz and mono output is duplicated to the stereo codec.
LCD initialization preloads the backlight and power levels before enabling
their GPIO outputs. Voice startup keeps the backlight off, then hands it
to the existing PWM driver for a gradual brightness restore. It avoids a brief
full-on GPIO request during that handoff. The expression firmware's no-argument
display initializer retains its original backlight behavior. This change alone
does not establish the cause or resolution of a PWR_GLITCH reset.
S31 keeps microphone upload active during playback for server-confirmed voice
interruption. This uses the existing realtime listening mode; it does not claim
hardware AEC or enable VAD-only interruption. The paired voice server must use
ASR confirmation and playback-echo checks. Ordinary non-duplex boards retain
their automatic stop mode. Playback capture gain remains bounded at 0 dB and
returns to the configured listening gain after the speaker tail.
The `esp-vocat-s31-yuanzai` variant enables device AEC with a software reference
copied from completed TX DMA blocks. The RX DMA callback retains ADC1 samples
on the same 16 kHz clock; a bounded timestamp queue supplies microphone/reference
pairs to the AFE. The stereo playback slot is reduced to one reference sample
per frame. Physical codec channel configuration and pins remain unchanged.
Pairing counters report missing reference, dropped capture and invalid blocks;
a missing reference becomes silence without muting the microphone. AEC remains
disabled during idle MultiNet detection. The original variant retains raw capture.
The round LCD retains the original expressions and adds learning cards: Chinese
dictionary entries, animated strokes, pinyin/tone diagrams, English words and
letter/phonics steps, reading pages and chat text. LVGL draws at native pixel
resolution into a centered 252×252 content area within the 360×360 panel; text uses
the 30-pixel, 4-bit antialiased font and black ink. Content is clipped to the
safe area so the round panel does not cut off the corners of a square layout.
Text uses the font's full line height. Long text advances through windows of
complete lines within each server page; reading audio progress selects the
corresponding window without changing server page/audio indices. The redundant
status header is hidden during learning, and English and pinyin diagrams leave
space for the larger Chinese text. Small illustrations remain at native size.
The added SC101IOT camera has an on-demand DVP/JPEG path and a centered round-screen
preview. SD-card, touch, IMU and battery telemetry remain disabled. Frame capture
and XCLK remain disabled until `S31_CAMERA_ELECTRICAL_VERIFIED` is enabled after actual
module/pinout/supply/logic-level and power-off-isolation verification. The same
interlock blocks all camera SCCB probes and identity-probe power. This is a hardware
prerequisite, not a software authorization switch. Both variants default to disabled.
An OFF-state 0x68 probe rejects capture if another device already responds (the
schematic's BMI270 shares that address). Do not bypass it: an uninitialized IMU
can still acknowledge SCCB. GPIO10 controls only the active-low camera PMOS;
fixed FPC reset/power-down signals are not driven as MCU GPIOs.

Capture uses the existing I2C0 handle, the schematic's DVP pins, 20MHz XCLK,
640x480 UYVY and a bounded two-second frame dequeue. Each shot stops the stream,
releases buffers/controller and removes camera power before uploading the JPEG.
The LCD photo preview preserves aspect ratio within a centered 280x210 area
inside the 360-pixel circle. It is downsampled once to exact panel pixels and
displayed without fractional LVGL scaling. It expires after eight seconds,
restoring learning content or the expression. The GFX opaque RGB565 image path
expects panel-native big-endian pixels even when its display swap flag is set;
the adapter converts CPU-native learning/photo pixels at that boundary. The
completed-transfer snapshot converts wire bytes back to little-endian RGB565
for JPEG encoding. A software snapshot is not optical verification of the LCD.
Camera status also exposes the ESP-IDF `resetReason` value and monotonic
`uptimeMs`, so a later status query can distinguish a new boot from preview expiry.
New learning/chat pages and previews reset the board idle timer. A queued sleep
callback rechecks current activity and rearms itself while content is visible;
idle blanking remains enabled. Preview status reports software sleep/brightness
separately from LCD DMA completion: a frame snapshot alone does not prove that
the physical backlight is on.
`self.camera.get_status` and `self.camera.check_idle_bus` are user-only diagnostics.
`self.camera.probe_identity` / USB `camera-id` require the same electrical check;
the normal entry has no unverified-module exception. Once allowed, the identity
sequence parks XCLK, enables the rail, waits 20ms, starts a 20MHz clock on LEDC
timer 3/channel 7, waits another 20ms, then reads SCCB ID 0x31F7/0x31F8. The clock
does not reuse the backlight's timer/channel 0. A 500ms software timer disables
GPIO output before removing power. Cleanup waits for any callback to complete,
stops/frees the clock, parks the pad without gpio_config's reserved-pin skip,
and removes power. This is software fault containment, not a hard electrical
limit. A successful ID is not a voltage measurement and sends no image to a model.
The supplied manufacturer image and module drawing support an SC101IoT-family
78mm DVP module; the exact RH101C-M78-V0 assembly marking remains unconfirmed.
Both the module drawing and SC101IoT V0.5 manual specify AVDD/DOVDD as 2.8V.
An earlier unscoped report of 1.8V XCLK/IO does not establish a different supply
rating. The reference schematic directly connects 3.3V GPIO52 to XCLK and pulls
SCCB up to 3.3V. The supplied camera manual does not establish that this clock
connection is tolerated. Software frequency/drive changes cannot convert logic
voltages; do not lower the shared analog/IO rail based on the 1.8V report.
Software power-off cannot isolate external pull-ups or certify an unpowered rail.
`self.camera.capture_preview` takes a local preview after the same electrical
checks; normal vision uses `self.camera.take_photo` and existing server consent.
USB commands `camera-status`, `camera-check`, `camera-preview` and
`camera-display-test` support staged tests. The last command displays synthetic
color bars and emits a bounded LCD snapshot over USB; it does not activate the
sensor and must not be reported as a successful camera capture.

`camera-preflight` only reads status and GPIO configuration; it does not probe
SCCB, enable the camera rail or start XCLK. Status diagnostic version 4 separates
`configuredSensor` from `detectedSensor`; identity evidence refers specifically
to the explicit SCCB ID probe. `powerGateOff` is retained for compatibility and
means the GPIO10 pad is at the configured off level, not a voltage measurement.
`xclkDriveState` reports the IO configuration, not an oscilloscope measurement.
The raw mux, matrix signal and GPIO output-enable fields are included. Matrix
signal `SIG_GPIO_OUT_IDX` is the ordinary GPIO path; its output state follows the
GPIO OE register even when the peripheral-OE selector is set. Do not label that
selector alone as evidence of a connected or running camera clock.
Operation results and `failureStage` distinguish an electrical-guard refusal
from bus, ID, format, frame and JPEG errors. Display failure is reported separately
through `previewResult`/`previewError`: a valid photo remains usable for vision,
while a preview request fails explicitly when it cannot submit the image. A
`submitted` result is distinct from LCD DMA completion and physical visibility.
`camera-display-reject-test` submits only a truncated RGB565 RAM image to verify
that display validation returns an error; it never accesses the camera sensor.

The separately selected `esp-vocat-s31-yuanzai-sc101-reference` release is a local
reference-circuit bench profile. Normal releases explicitly disable it. The
basis is Espressif's SC101IoT CameraBoard V1.4A schematic (2026-09-21): AVDD/DOVDD
are 2.8V, while its 20MHz oscillator is powered at 3.3V:
https://dl.espressif.com/ae/mosaico/hardware/SCH_SCH_ESP_Mosaico_SC101IOT_CameraBoard_V1_4A_2026-09-21.pdf
This corroborates a documented SC101IoT application; it does not certify an
arbitrary replacement module or measure this unit's rails. Bench mode does not
set `electricalVerified` and starts with camera power off. Explicit USB
`camera-reference-id` uses the reference exception. A matching clocked 0xDA4A is required before explicit USB
`camera-reference-preview` can take one local frame. Failed ID, clock setup,
format, capture or encoding attempts return the controls to OFF. The actual
sensor JPEG is returned with `S31_CAMERA_JPEG_*` markers, distinct from the
synthetic display-test markers. Never call a synthetic image a sensor frame.
This profile also advertises `self.camera.open_preview` and
`self.camera.get_preview_status`. A local preview request starts one 40KB-stack
worker, checks the sensor ID again, captures at the tested 8MHz XCLK, submits
the circular-screen preview and returns the clock and power controls to OFF.
The reference receiver synchronizes DMA-written PSRAM before CPU reads, keeps
sensor streaming while switching from its calibration pattern to the lens,
allows 1.2 seconds for lens exposure to settle, and releases its large DMA
buffer before encoding the separate 640x480 scene copy at JPEG quality 65.
For local display, that scene copy is also converted directly from UYVY to
little-endian RGB565. The preview uses these uncompressed pixels, avoiding a
JPEG encode/decode round trip; the JPEG remains available to explicit photo
diagnostics. `previewSource` distinguishes this path from the JPEG fallback.
The local native-preview request does not encode an unused JPEG when its RGB565
conversion succeeds. Explicit USB/photo requests still require the JPEG.
The receive-only fallback verifies each scene row's zero-blank boundary and
applies the pattern-calibrated UYVY phase relative to that row. It only accepts
origins within one sample of the calibration, a complete native active span,
and the expected blank suffix; ambiguous/truncated rows fail closed. Validation
finishes before any in-place copy, keeping a rejected DMA buffer unmodified.
The measured native frame length may differ by one sample at the asynchronously
sampled VSYNC boundary. Calibration rounds only this one-sample variation to the
validated row geometry. A lens frame with that variation still passes every
cropped row's boundary and UYVY phase check before use. Larger length errors,
missing rows or invalid row boundaries are retried at most once on the same
sample edge. The reference local-preview path does not
automatically run the separate output-register diagnostics after a failed frame.
Calibration keeps the sensor test pattern running for at most two received
frames on each sample edge. It verifies row geometry and UYVY origin before
restoring lens output, so an unready startup frame cannot become a calibration.
Cancellation/deadline checks stop the retry; a known power-off deadline also
prevents subsequent register restoration. Failure samples are limited to 32
bytes on each of two rows, including in live mode.
The task ID separates acceptance from completion, and concurrent requests fail
as busy. The local server uses these tools for explicit open-camera voice
commands after its existing camera authorization, waiting for the matching LCD
revision before acknowledging completion. Image interpretation keeps using the
existing vision endpoint and its permission checks.

`self.camera.start_live_preview(seconds)` runs a native continuous-preview
worker, rather than asking the PC for another photo each time. It reuses one
8MHz sensor/controller/receive session and updates the existing 280x210 image
and black frame-number title. The default `seconds=0` keeps the camera running
until explicitly stopped. Values 5-15 retain timed diagnostic sessions.
Continuous mode gives initialization up to 15 seconds, then each validated,
converted and submitted frame renews a five-second stall watchdog. An expired
watchdog cannot be renewed or turn power back on. Ordinary task cleanup also
releases the receiver, video driver and display overlay. `self.camera.stop_live_preview`
requests a stop. USB `camera-stop` provides a network-independent stop request.
Status reports `previewMode`, `liveActive`, `liveContinuous`, `liveFrames`
and `liveLimitSeconds`; `liveDroppedFrames` counts rejected acquisitions, and
the display reports its current `liveFrame`.
Repeated DMA receives synchronize CPU-dirtied PSRAM before DMA starts and
invalidate it again after DMA stops. A corrupt frame is retried once. Short input
failures keep the last validated picture while waiting for a fresh frame; three
consecutive failed acquisitions end the session. Display/allocation errors stop
immediately. Only valid frames renew the continuous-mode watchdog; retries never
extend a timed diagnostic session. Live acquisition validates the same complete
VSYNC window and every cropped row directly from the stopped 16-bit DMA buffer,
then unpacks only the 640x480 center. Calibration and still capture keep the
original packed path. This avoids unpacking the entire 1280x720 scene on every
screen update without changing the input rate or sensor timing. Periodic
receive/conversion/presentation timings distinguish processing cost from the
sensor frame period. The VSYNC scan uses probes no farther apart than the
minimum accepted blank (256 samples), which guarantees hitting every qualifying
blank. Each encountered low run and the trailing boundary are resolved exactly;
initial blanks still use complete aligned load groups to retain brief high
pulses. Scalar-oracle tests check every probe alignment, adjacent blank lengths,
short glitches and truncated tails. Acquisition, calibration,
allocation and renderer failures populate the existing `lastError` /
`requestError` status fields, available over Wi-Fi even if USB logging stops.
A separate 16KB renderer task converts/presents from two
owned frame slots while the capture worker acquires the next scene. A slow
renderer receives the newest complete frame; older pending frames are replaced
instead of creating a latency queue. An actively read slot is never overwritten.
Stop/error paths join the renderer before releasing pixels or clock/power owners.
The live path now captures the complete 640x480 display region into alternating
raw DMA buffers. Full native-frame capture remains in calibration and still
photos. The region must have a real qualifying VSYNC blank, continuous sync
through all requested rows, and the same 480 native row-boundary/UYVY checks.
It stops receiving after the region and its blank margin, allowing conversion
and LCD work to run from the other owned raw buffer. A Reading slot cannot be
selected as a DMA destination. Reception uses an ISR completion event instead
of waiting for the next polling tick after the target byte count is reached.
Live reception may enter an already-low VSYNC interval, but accepts it only
when the actual DMA samples contain the complete minimum blank preamble.
A late/short blank is rejected. Calibration and still photos continue to wait
for a fresh falling edge and a complete native frame.
The two DMA destinations are freed only after the renderer joins and the
receiver is quiescent; an exceptional close failure retains their ownership.
The original copied-frame path is used when raw-buffer headroom is unavailable.
Status includes `livePipeline`, `freePsramBytes`, and `largestPsramBlockBytes`.

Live RGB565 submission borrows conversion pixels only for the synchronous
panel resize. The LCD retains its own panel-sized image, never the borrowed
source. This removes the intermediate 640x480 allocation/copy, and the conversion
string keeps its size/capacity between frames to avoid repeated zero fills.
BT.601 conversion, covered-pixel averaging, viewport size and RGB565 byte order
remain the same. Declared RGB565 is handled as pixels even when its first two
bytes happen to match a JPEG signature.
Allocation/task creation failure stops capture. This is local camera display, not video recording
or an electrical-compatibility certification. It does not change pins, supply or
clock frequency, and it does not start automatically at boot. The local server
starts continuous mode for explicit open-camera speech and waits for a displayed frame
before acknowledging it. Repeating the same start request returns the existing
task ID without creating another worker. Close-camera speech waits for clock/power controls and
the preview to be off. Explicit image interpretation remains a separate operation.
Before enabling a clock or the video driver, the test reads back the GPIO10
control pad and refuses an unexpected level; this is not a rail measurement.
An allocated but unstarted vendor XCLK handle must not be stopped: its LEDC
channel is recorded only after successful startup and otherwise defaults to
the backlight channel. Partial startup cleanup explicitly stops only channel 7.
ID and capture both supply GPIO52 from LEDC timer 3/channel 7. DVP is configured
for an externally supplied XCLK (`xclk_io=NC`); the physical clock pin remains
GPIO52. This keeps receiver setup independent of the already established clock.
On a bench dequeue timeout, a bounded 100ms passive PCLK/HREF/VSYNC pad sample
and GPIO routing dump precede cleanup. These observations neither drive the
sensor inputs nor measure waveform frequency or voltage.
The 2026-11-11 COM6 trials both read SC101IoT ID 0xDA4A and returned the
power-control and XCLK outputs to their OFF states. VGA frame dequeue timed out
with both DVP-generated and independent LEDC XCLK. The LEDC trial observed both
VSYNC levels but only low levels on PCLK/HREF within the 100ms sample window.
No sensor JPEG or real-camera preview was obtained. See the distribution's
`audit/camera-startup-20261111` for the two USB results and post-trial status.
The follow-up reference capture selects the sensor's native 1280x720 UYVY
15 FPS mode, queues two DVP buffers, and center-crops a completed frame to the
existing 640x480 JPEG size. It reads the sensor's output registers and counts
PCLK, HREF, and VSYNC edges without driving the receiver pins. On the first
dequeue timeout it briefly selects the documented PCLK static level and HREF
polarity test, then restores both register values before stopping the session.
The two follow-up USB trials in `audit/camera-dvp-20261111` still timed out.
GPIO51 and GPIO53 remained low during the output-state test, although the
sensor accepted the settings and the other DVP inputs showed activity.

See `../../../../../HARDWARE.md` for the pin map, schematic evidence and fixes.
The voice build has been flashed to COM6 with all five segments verified and NVS
preserved. The user confirmed expressions, the direct PCM tone, and acceptable
microphone record/replay volume and clarity at speaker volume 85. Official service
provisioning/binding, wake, multi-turn conversation and wake-word interruption
passed on the device. Controlled restart preserved Wi-Fi credentials and volume
85, reconnected to the official service, and verified timed display blanking and
voice wake with backlight restoration. Forced router-outage recovery, electrical
measurements and extended endurance are not tested.
Those earlier audio/service results are in `../../../../../hardware-test-report.json`.
Learning-display results and the current firmware identity are recorded separately
in `../../../../../audit/learning-display-20261110.json`.

Learning pages require an enabled learning profile associated with this device's
agent. The user-only MCP tools `self.education.show_card`,
`self.education.get_card_status` and `self.education.clear_card` display and clear
bounded cards. `lcdReady` confirms that the first frame of the current card has
completed LCD DMA; later animation frames do not invalidate that confirmation.
`self.screen.snapshot` captures the completed LCD transfer buffer. Card expiry or
clearing restores the last expression. Existing speech-progress callbacks drive
the letter and reading-page indicators without a second LCD driver.

The board uses single-ended MIC1, +12dB ADC digital gain and a default output volume
of 85 (a saved NVS preference takes precedence). USB serial commands `diag`, `chat`, `tone`,
`record`, `mic-single`, `mic-diff`, `gain-0`, `gain-6`, `gain-12` and `volume-0..100`
support local testing without finding BOOT. Record 4–7 seconds, then issue `record`
again for playback while in Wi-Fi provisioning mode.
`chat` performs the same state-machine action as a short BOOT press, allowing
local connection testing when the physical button is inaccessible.

The local-only USB commands `mic-primary` and `mic-secondary` select MIC1P or
MIC2P through the ADC1 input mux for controlled acoustic comparisons. They
preserve the PGA gain, polarity, ADC2 and DAC settings. Selection lasts until
reboot; MIC1P remains the default. These commands are not exposed over MCP.

`gain-32` additionally permits +32dB only in the explicit `mic-diff` diagnostic
mode, to compare weak differential input before AFE/Opus quantization. Selecting
either single-ended microphone or `mic-single` caps the gain back to +12dB.
The default input mode/gain and the 0dB playback protection remain unchanged.
These temporary settings are never written to NVS.

For the custom MultiNet variant, actual PCM playback temporarily caps the ADC
digital gain at 0dB to prevent the speaker from clipping microphone capture and
masking the wake phrase. The configured listening gain returns 250ms after the
last output write, including the queued I2S tail. This control is serialized in
the board codec, preserves speaker volume, and is disabled for the original
WakeNet variant. No LCD, PA, codec power, or I2S pins are changed.

Build from the distribution root:

```powershell
python build.py voice
```

The default voice variant is now `esp-vocat-s31-yuanzai`, using the offline
MultiNet7 Chinese command `yuan zai zai ma` (displayed as `元仔在吗`). Its
`wake-yuanzai.json` profile is passed through the normal build configuration.
The custom variant has a 4 MiB application and 6 MiB assets partition so the
model and 30-pixel Chinese font both fit. NVS, PHY, and the original expression
partition retain their addresses. `validate.py` checks actual image sizes,
the bundled model, command, and the single board factory before flashing.
The original `esp-vocat-s31` variant remains available with `你好小智`:

```powershell
python build.py voice --voice-variant esp-vocat-s31
```

Or activate ESP-IDF 6.1 and use the canonical entry point from `voice/`:

```powershell
python scripts/build.py espressif/esp-vocat-s31 --name esp-vocat-s31-yuanzai --language zh-CN --wake-word @main/boards/espressif/esp-vocat-s31/wake-yuanzai.json --zip
```

This layout uses a factory application, standard XiaoZhi model/font assets, and
a separate expression partition. It does not provide dual-slot OTA. Automatic
updates are disabled for this custom board; Wi-Fi provisioning and server activation
remain part of the normal XiaoZhi application.

ESP-SR is pinned to 2.5.5 for ESP32-S31. The RTC/LP fast-memory heap is disabled
for this board so speech-accelerator buffers are allocated in supported internal RAM.

The experimental `esp-vocat-s31-yuanzai-uplink-ns` variant uses the same pins,
partitions and wake profile. It applies standalone mild WebRTC suppression after
AEC, only to conversational uplink, with no AGC and a 10 ms frame adapter. The
USB-only `diag-ns-on` / `diag-ns-off` commands allow a comparison within one
image; unsupported builds explicitly reject these controls. Wake input and the
playback reference bypass this processor. Release variants leave the option off
until physical speech tests establish an improvement. A build alone is not
evidence of better recognition.
