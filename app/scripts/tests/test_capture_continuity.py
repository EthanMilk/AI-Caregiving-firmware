"""Run capture-loss recovery against the shared WS/MQTT continuity state."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class CaptureContinuityTests(unittest.TestCase):
    def test_missing_audio_requires_matching_ack_before_any_command_suffix(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest('requires a host C++17 compiler')
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'capture.cc'
            source.write_text(r'''
#include "audio_capture_continuity.h"
#include <cstdlib>
#define CHECK(x) do { if (!(x)) std::exit(1); } while (0)
int main() {
    using Decision = AudioCaptureContinuity::Decision;
    AudioCaptureContinuity state;
    // Older servers do not negotiate the extension.
    state.Reset(false);
    CHECK(state.Inspect(9, 4) == Decision::kSend);
    for (int transport = 0; transport != 2; ++transport) {
        state.Reset(true);
        CHECK(state.Inspect(1, 0) == Decision::kSend);
        CHECK(state.Inspect(2, 0) == Decision::kSend);
        CHECK(state.Inspect(5, 0) == Decision::kNotifyGap);
        auto gap = state.gap_id();
        CHECK(!state.Acknowledge(gap + 1));
        for (uint32_t i = 6; i != 1006; ++i) CHECK(state.Inspect(i, 0) == Decision::kAwaitAck);
        CHECK(state.Acknowledge(gap));
        CHECK(!state.Acknowledge(gap));
        CHECK(state.Inspect(1006, 0) == Decision::kSend);
        // Drop notification on the FIRST packet also invalidates suffix audio.
        state.Reset(true);
        CHECK(state.Inspect(1009, 1) == Decision::kNotifyGap);
        CHECK(state.Acknowledge(state.gap_id()));
        CHECK(state.Inspect(1011, 1) == Decision::kSend);
        // Another loss while waiting for ACK needs another boundary.
        CHECK(state.Inspect(1012, 2) == Decision::kNotifyGap);
        CHECK(state.Inspect(1013, 3) == Decision::kAwaitAck);
        CHECK(state.Acknowledge(state.gap_id()));
        CHECK(state.Inspect(1014, 3) == Decision::kNotifyGap);
        CHECK(state.Acknowledge(state.gap_id()));
        CHECK(state.Inspect(1015, 3) == Decision::kSend);
        state.Reset(true);
        CHECK(state.Inspect(UINT32_MAX, 0) == Decision::kSend);
        CHECK(state.Inspect(1, 0) == Decision::kSend);
    }
}
''', encoding='utf-8')
            binary = Path(folder) / ('capture.exe' if os.name == 'nt' else 'capture')
            built = subprocess.run(compiler + ['-std=c++17', '-I' + str(ROOT / 'main/protocols'),
                str(source), '-o', str(binary)], capture_output=True, text=True, timeout=300)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
