"""Check detector gain headroom and isolation from real capture buffers."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class WakeWordInputGainTests(unittest.TestCase):
    def test_weak_signal_gain_near_voice_headroom_and_unchanged_input(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++17 compiler")
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / "gain.cc"
            source.write_text(r'''
#include "main/audio/wake_words/wake_word_input_gain.h"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdlib>
int main() {
    std::array<int16_t, 5> quiet{-1000, -10, 0, 10, 1000}, output{};
    auto original = quiet;
    assert(WakeWordInputGain::Apply(quiet.data(), output.data(), 5, 512) == 512);
    assert(output == (std::array<int16_t, 5>{-2000, -20, 0, 20, 2000}));
    assert(quiet == original);
    WakeWordInputGain::Apply(quiet.data(), output.data(), 5, 256);
    assert(output == quiet);
    WakeWordInputGain::Apply(quiet.data(), output.data(), 5, 0);
    assert(output == quiet);
    WakeWordInputGain::Apply(quiet.data(), output.data(), 5, UINT32_MAX);
    assert(output[0] == -4000 && output[4] == 4000);
    std::array<int16_t, 5> loud{-32768, -20000, 0, 20000, 32767};
    assert(WakeWordInputGain::Apply(loud.data(), output.data(), 5, 512) == 256);
    assert(output == loud);
    std::array<int16_t, 5> mid{-6000, -1000, 0, 1000, 6000};
    const auto gain = WakeWordInputGain::Apply(mid.data(), output.data(), 5, 512);
    assert(gain > 256 && gain < 512 && output[4] <= 8000 && output[0] >= -8000);
    std::array<int16_t, 5> silence{};
    assert(WakeWordInputGain::Apply(silence.data(), output.data(), 5, 512) == 256);
    assert(output == silence);
    assert(WakeWordInputGain::Apply(nullptr, nullptr, 0, 512) == 256);
    for (uint32_t max_gain : {512u, 1024u}) {
      for (int peak = 1; peak < 32768; peak += 127) {
        int16_t input[]{static_cast<int16_t>(peak), static_cast<int16_t>(-peak)};
        int16_t result[2];
        const auto applied = WakeWordInputGain::Apply(input, result, 2, max_gain);
        assert(applied >= 256 && applied <= max_gain);
        assert(result[0] >= input[0] && result[1] <= input[1]);
        assert(result[0] <= (peak > 8000 ? peak : 8000));
        assert(result[0] == -result[1]);
      }
    }
}
''', "utf-8")
            binary = Path(folder) / ("gain.exe" if os.name == "nt" else "gain")
            subprocess.run(compiler + ["-std=c++17", "-I", str(ROOT), str(source), "-o", str(binary)], check=True, timeout=300)
            subprocess.run([str(binary)], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
