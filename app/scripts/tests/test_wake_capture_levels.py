"""Exercise real signal accumulation and AFE mode changes with a host driver."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class WakeCaptureLevelTests(unittest.TestCase):
    def test_idle_phonemes_and_duplex_echo_use_distinct_modes(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++17 compiler")
        source = (ROOT / "main/audio/engines/afe_audio_engine.cc").read_text("utf-8")
        start = source.index("void AfeAudioEngine::ApplyAfeControls()")
        brace = source.index("{", start)
        depth, end = 1, brace + 1
        while depth:
            depth += (source[end] == "{") - (source[end] == "}")
            end += 1
        control = source[start:end]
        stub = r'''
#include "main/audio/signal_level.h"
#include <atomic>
#include <cassert>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
using EventBits_t = unsigned;
unsigned bits;
unsigned xEventGroupGetBits(void*) { return bits; }
struct Codec { bool reference = true; bool input_reference() { return reference; } };
struct Afe {
    int aec = -1, wake = -1;
    void enable_aec(void*) { aec = 1; }
    void disable_aec(void*) { aec = 0; }
    void enable_wakenet(void*) { wake = 1; }
    void disable_wakenet(void*) { wake = 0; }
};
class AfeAudioEngine {
public:
    enum class WakeDetector { kNone, kWakeNet, kMultiNet };
    static constexpr unsigned kWakeWordEnabled = 1, kVoiceProcessingEnabled = 2;
    WakeDetector wake_detector_ = WakeDetector::kMultiNet;
    Codec* codec_; Afe* afe_iface_; void* afe_data_ = nullptr; void* event_group_ = nullptr;
    std::atomic<bool> device_aec_enabled_{true};
    void ApplyAfeControls();
};
'''
        scenarios = r'''
int main() {
    AudioSignalLevel levels;
    assert(levels.samples() == 0 && levels.mean_abs() == 0);
    const int16_t samples[] = {-32768, 32767, -10, 10, 0};
    levels.Add(samples, 5);
    assert(levels.samples() == 5 && levels.peak() == 32768 && levels.clipped() == 2);
    assert(levels.mean_abs() == 13111);
    levels.Reset();
    assert(levels.samples() == 0 && levels.peak() == 0 && levels.clipped() == 0);
    Codec codec; Afe afe; AfeAudioEngine engine;
    engine.codec_ = &codec; engine.afe_iface_ = &afe;
    bits = 1; engine.ApplyAfeControls(); assert(afe.aec == 0);
    bits = 2; engine.ApplyAfeControls(); assert(afe.aec == 1);
    bits = 3; engine.ApplyAfeControls(); assert(afe.aec == 1);
    engine.device_aec_enabled_ = false;
    bits = 2; engine.ApplyAfeControls(); assert(afe.aec == 0);
    engine.wake_detector_ = AfeAudioEngine::WakeDetector::kWakeNet;
    bits = 1; engine.ApplyAfeControls(); assert(afe.aec == 1 && afe.wake == 1);
    bits = 0; engine.ApplyAfeControls(); assert(afe.aec == 0 && afe.wake == 0);
    codec.reference = false; afe.aec = -1;
    bits = 3; engine.ApplyAfeControls(); assert(afe.aec == -1 && afe.wake == 1);
}
'''
        with tempfile.TemporaryDirectory() as folder:
            test = Path(folder) / "wake.cc"
            test.write_text(stub + control + scenarios, "utf-8")
            executable = Path(folder) / ("wake.exe" if os.name == "nt" else "wake")
            subprocess.run(compiler + ["-std=c++17", "-I", str(ROOT), str(test), "-o", str(executable)], check=True, timeout=120)
            subprocess.run([str(executable)], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
