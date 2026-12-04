"""Exercise actual STOP ownership without a device, socket, audio or model."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class AudioStopFenceTests(unittest.TestCase):
    def test_duplicate_stop_stale_owner_session_and_reconnect(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest('requires a host C++17 compiler')
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'fence.cc'
            source.write_text(r'''
#include "audio_stop_fence.h"
#include <cassert>
int main() {
    AudioStopFence fence;
    const std::string a(32,'a'), b(32,'b'), stop(32,'c'), next(32,'d');
    uint64_t old=0, current=0;
    assert(!fence.Begin("bad",old));
    assert(fence.Begin(a,old));
    assert(!fence.Request("session","other",a,stop).accepted);
    assert(fence.Current(old) && fence.Matches(a));
    const auto first=fence.Request("session","session",a,stop);
    assert(first.accepted && !first.duplicate && !fence.Current(old));
    const auto duplicate=fence.Request("session","session",a,stop);
    assert(duplicate.accepted && duplicate.duplicate && duplicate.generation==first.generation);
    assert(!fence.Begin(a,current));  // cannot revive the canceled sentence
    assert(fence.Begin(b,current));
    assert(!fence.Request("session","session",a,next).accepted);
    assert(fence.Current(current) && fence.Matches(b));
    fence.Cancel();  // local interrupt may precede the matching server STOP
    assert(fence.Request("session","session",b,next).accepted);
    fence.Reset();
    assert(!fence.Request("session","session",b,next).accepted);
    assert(fence.Begin("",current) && fence.Matches(""));  // legacy
    fence.Cancel();
    assert(!fence.Matches(""));
}
''', encoding='utf-8')
            binary = Path(folder) / ('fence.exe' if os.name == 'nt' else 'fence')
            compiled = subprocess.run(compiler + ['-std=c++17', '-pthread',
                '-I' + str(ROOT / 'main/protocols'), str(source), '-o', str(binary)],
                capture_output=True, text=True, timeout=120)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
