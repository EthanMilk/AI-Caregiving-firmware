"""Exercise onset alignment without gating PCM or deciding whether a word matches."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class WakeSpeechWindowTests(unittest.TestCase):
    def test_quiet_rearm_natural_pauses_noise_and_extreme_samples(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++17 compiler")
        source = r'''
#include <array>
#include <cassert>
#include "main/audio/wake_words/wake_speech_window.h"
int main() {
    WakeSpeechWindow window;
    std::array<int16_t, 512> quiet, voice;
    quiet.fill(30); voice.fill(700);
    assert(!window.Observe(nullptr, 512));
    assert(!window.Observe(voice.data(), 0));
    for (int i = 0; i < 160; ++i) assert(!window.Observe(quiet.data(), quiet.size()));
    assert(window.Observe(voice.data(), voice.size()));
    for (int i = 0; i < 30; ++i) assert(!window.Observe(voice.data(), voice.size()));
    // Half-second word/phrase pauses must not clean an in-progress keyword.
    for (int i = 0; i < 15; ++i) assert(!window.Observe(quiet.data(), quiet.size()));
    assert(!window.Observe(voice.data(), voice.size()));
    // A genuinely new utterance after a long gap starts a fresh command window.
    for (int i = 0; i < 29; ++i) assert(!window.Observe(quiet.data(), quiet.size()));
    assert(window.Observe(voice.data(), voice.size()));
    window.Reset();
    // High-amplitude nearby input and INT16_MIN remain well-defined.
    voice.fill(-32768); assert(window.Observe(voice.data(), voice.size()));
    assert(!window.Observe(voice.data(), voice.size()));
    // Several seconds of steady background should not continually reset a model.
    window.Reset(); quiet.fill(300);
    int starts = 0;
    for (int i = 0; i < 400; ++i) starts += window.Observe(quiet.data(), quiet.size());
    assert(starts <= 1);
    // The same background must also let the next real utterance rearm.
    voice.fill(900);
    assert(window.Observe(voice.data(), voice.size()));
    assert(!window.Observe(voice.data(), voice.size()));
    // Room/fan noise fluctuates by more than 2x and may contain rare clicks.
    // A min/max stability test never learns this floor and misses rearming.
    window.Reset();
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < 320; ++i) {
            quiet.fill(i % 79 == 0 ? 2200 : (i % 3 == 0 ? 240 : i % 3 == 1 ? 380 : 550));
            window.Observe(quiet.data(), quiet.size());
        }
        // A click may reset quiet accounting; give a bounded ordinary gap.
        for (int i = 0; i < 40; ++i) {
            quiet.fill(i % 2 ? 380 : 550);
            assert(!window.Observe(quiet.data(), quiet.size()));
        }
        voice.fill(1800);
        assert(window.Observe(voice.data(), voice.size()));
        for (int i = 0; i < 20; ++i) assert(!window.Observe(voice.data(), voice.size()));
    }
    // Arbitrary frame boundaries do not change the 900 ms rearm requirement.
    window.Reset(); voice.fill(700); quiet.fill(0);
    assert(window.Observe(voice.data(), 1));
    for (int i = 0; i < 14399; ++i) assert(!window.Observe(quiet.data(), 1));
    assert(!window.Observe(voice.data(), 1));
    for (int i = 0; i < 14400; ++i) assert(!window.Observe(quiet.data(), 1));
    assert(window.Observe(voice.data(), 1));
}
'''
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            code = path / "wake-window.cc"
            code.write_text(source, encoding="utf-8")
            binary = path / ("wake-window.exe" if os.name == "nt" else "wake-window")
            result = subprocess.run(compiler + ["-std=c++17", "-I", str(ROOT), str(code), "-o", str(binary)], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
