"""Exercise the playback gain policy used by the actual S31 codec."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class PlaybackCaptureGainTests(unittest.TestCase):
    def test_tail_restore_repeated_writes_wrap_and_legacy_mode(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not shutil.which(compiler[0]): self.skipTest('requires a host C++17 compiler')
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            source = folder/'gain.cc'
            source.write_text(r'''
#include "main/boards/espressif/esp-vocat-s31/playback_capture_gain.h"
#include <cassert>
#include <cstdint>
int main() {
    S31PlaybackCaptureGain custom(true), legacy(false);
    assert(custom.GainAt(100, 12) == 12);
    custom.PlaybackAt(100);
    assert(custom.GainAt(100, 12) == 6);
    assert(custom.GainAt(100, 0) == 0);
    assert(custom.GainAt(100, 3) == 3);
    assert(custom.GainAt(349, 12) == 6);
    assert(custom.GainAt(350, 12) == 12);
    custom.PlaybackAt(500);
    custom.PlaybackAt(700);
    assert(custom.GainAt(750, 12) == 6);
    assert(custom.GainAt(949, 6) == 6);
    assert(custom.GainAt(950, 6) == 6);
    custom.PlaybackAt(UINT32_MAX - 100);
    assert(custom.GainAt(99, 12) == 6);
    assert(custom.GainAt(149, 12) == 12);
    custom.PlaybackAt(1000);
    assert(custom.GainAt(1010, -6) == -6);
    custom.Reset();
    assert(custom.GainAt(1010, 12) == 12);
    legacy.PlaybackAt(1);
    assert(legacy.GainAt(2, 12) == 12);
    assert(legacy.GainAt(999, 6) == 6);
}
''', encoding='utf8')
            binary = folder/'gain.exe'
            result = subprocess.run(compiler+['-std=c++17','-I',str(ROOT),str(source),'-o',str(binary)],
                                    capture_output=True,text=True,timeout=120)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            result = subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
