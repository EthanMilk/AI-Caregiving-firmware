"""Physical stereo playback must pair with mono ADC1 without changing its clock."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class S31DuplexReferenceTests(unittest.TestCase):
    def test_mono_capture_stereo_reference_jitter_gaps_and_overflow(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest('requires a host C++17 compiler')
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'check.cc'
            source.write_text(r'''
#include "main/boards/espressif/esp-vocat-s31/duplex_reference.h"
#include <cassert>
int main() {
    S31DuplexReference<16, 8, 2> pair;
    int16_t tx[32], mic[16], out[32];
    pair.EnableCapture(true);
    auto push = [&](int block, int jitter = 0) {
        for (int i = 0; i < 16; ++i) {
            tx[2*i] = block*16+i+1;
            tx[2*i+1] = -30000; // the other slot must not become another sample
            mic[i] = 1000+block*16+i;
        }
        pair.PushMicrophone(mic, 16, (block+1)*1000);
        pair.PushPlayback(tx, 16, (block+1)*1000+jitter, 2);
    };
    push(0);
    assert(pair.Read(out, 8));
    for (int i = 0; i < 8; ++i) {
        assert(out[2*i] == 1000+i);
        assert(out[2*i+1] == 3+i);
    }
    assert(!pair.Read(out, 8));
    push(1, 100);
    assert(pair.Read(out, 16));
    for (int i = 0; i < 16; ++i) {
        assert(out[2*i] == 1008+i);
        assert(out[2*i+1] == 11+i);
    }
    for (int block = 2; block < 24; ++block) push(block);
    assert(pair.Read(out, 16));
    assert(out[0] == 1000+16*16 && out[1] == 16*16+3);
    auto stats = pair.TakeStatistics();
    assert(stats.microphone_dropped > 0 && stats.invalid_blocks == 0);
    pair.EnableCapture(false);
    pair.PushMicrophone(mic, 16, 100000);
    assert(!pair.Read(out, 1, true));
    pair.EnableCapture(true);
    pair.PushMicrophone(mic, 16, 200000);
    assert(!pair.Read(out, 16));
    assert(pair.Read(out, 16, true));
    for (int i = 0; i < 16; ++i) assert(out[2*i] == mic[i] && out[2*i+1] == 0);
    assert(pair.TakeStatistics().missing_reference_samples == 16);
    pair.PushPlayback(tx, 16, 201000, 3);
    pair.PushPlayback(nullptr, 16, 201000, 2);
    pair.PushMicrophone(mic, 17, 201000);
    assert(pair.TakeStatistics().invalid_blocks == 3);
}
''', encoding='utf8')
            binary = Path(folder) / ('check.exe' if os.name == 'nt' else 'check')
            subprocess.run(compiler + ['-std=c++17', '-Wall', '-Wextra', '-Werror',
                           '-I', str(ROOT), str(source), '-o', str(binary)], check=True, timeout=120)
            subprocess.run([str(binary)], check=True, timeout=15)
