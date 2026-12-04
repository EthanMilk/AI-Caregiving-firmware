"""Bound wake onset history, preserve weak frames, and isolate activations."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class WakePrerollTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest('requires a host C++17 compiler')
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        folder = Path(cls.tmp.name)
        source = folder / 'preroll.cc'
        source.write_text(r'''
#include <cassert>
#include <string>
#include <vector>
#include "main/audio/wake_words/wake_preroll.h"
int main(int argc, char** argv) {
    assert(argc==2);
    const std::string scenario=argv[1];
    WakePreroll history;
    if(scenario=="bounds") {
        assert(!history.Initialize(0)); assert(!history.Initialize(2561));
        assert(history.samples()==0);
        assert(history.Replay([](const int16_t*) { assert(false); return true; }));
        assert(history.Initialize(512));
        std::vector<int16_t> frame(512);
        for(int n=0;n<20;++n) { std::fill(frame.begin(),frame.end(),n);history.Push(frame.data()); }
        assert(history.samples()==5120);
        std::fill(frame.begin(),frame.end(),-1);
        int expected=10;
        assert(history.Replay([&](const int16_t* item) {
            for(int i=0;i<512;++i)assert(item[i]==expected);
            ++expected;return true;
        }));
        assert(expected==20);
    } else if(scenario=="weak_syllable") {
        assert(history.Initialize(512));
        std::vector<int16_t> frame(512);
        for(int n=0;n<8;++n) { std::fill(frame.begin(),frame.end(),n+1);history.Push(frame.data()); }
        int expected=1;
        assert(history.Replay([&](const int16_t* item) { assert(item[0]==expected++);return true; }));
        assert(expected==9);
    } else if(scenario=="reset_cancel") {
        assert(history.Initialize(512));
        std::vector<int16_t> frame(512,7);
        for(int i=0;i<6;++i)history.Push(frame.data());
        int called=0;
        assert(!history.Replay([&](const int16_t*) { return ++called<2; }));
        assert(called==2);
        history.Reset();history.Push(nullptr);assert(history.samples()==0);
        assert(history.Replay([](const int16_t*) { assert(false);return true; }));
        std::fill(frame.begin(),frame.end(),9);history.Push(frame.data());
        assert(history.Replay([&](const int16_t* item) {
            ++called;assert(item[0]==9 && item[511]==9);return true;
        }));
        assert(called==3);
    } else return 2;
}
''', encoding='utf-8')
        cls.binary = folder / ('preroll.exe' if os.name == 'nt' else 'preroll')
        result = subprocess.run(compiler + ['-std=c++17', '-I', str(ROOT), str(source), '-o', str(cls.binary)],
                                capture_output=True, text=True, timeout=300)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_scenario(self, scenario):
        result = subprocess.run([str(self.binary), scenario], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_history_is_bounded_to_320ms_and_owns_frames_in_order(self):
        self.run_scenario('bounds')

    def test_delayed_onset_retains_the_complete_weak_first_syllable(self):
        self.run_scenario('weak_syllable')

    def test_reactivation_discards_old_audio_and_replay_cancellation_stops_promptly(self):
        self.run_scenario('reset_cancel')
