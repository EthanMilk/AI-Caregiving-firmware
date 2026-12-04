"""Verify sample continuity and safe failures; not acoustic recognition accuracy."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from wake_frontend_stubs import write_frontend_stubs

ROOT = Path(__file__).resolve().parents[2]


class WakeWordFrontendTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest("requires a host C++17 compiler")
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        folder = Path(cls.temp.name)
        write_frontend_stubs(folder)
        source = folder / "frontend.cc"
        source.write_text(r'''
#include <cassert>
#include <string>
#include <vector>
#include "main/audio/wake_words/wake_word_frontend.h"
int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string scenario = argv[1];
    std::vector<int16_t> input(1920), output(1920);
    for (int i = 0; i < 1920; ++i) input[i] = i * 13 - 12000;
    const auto original = input;
    if (scenario == "range_config") {
        { WakeWordFrontend f; assert(f.Initialize(24)); assert(configured_gain == 24 && configured_mode == AGC_MODE_2); }
        { WakeWordFrontend f; assert(f.Initialize(24,true)); assert(configured_gain == 24 && configured_mode == AGC_MODE_3); }
        { WakeWordFrontend f; assert(f.Initialize(200)); assert(configured_gain == 30); }
        { WakeWordFrontend f; assert(f.Initialize(-5)); assert(configured_gain == 0); }
        return 0;
    }
    if (scenario == "unavailable") {
        { WakeWordFrontend f; fail_ns = true; assert(!f.Initialize());
          f.Process(input.data(), output.data(), input.size()); assert(output == input); }
        assert(ns_creates == 1 && ns_closes == 0 && agc_creates == 0);
        fail_ns = false; fail_agc = true;
        { WakeWordFrontend f; assert(!f.Initialize()); assert(!f.ready()); }
        assert(ns_creates == 2 && ns_closes == 1 && agc_creates == 1 && agc_closes == 0);
        return 0;
    }
    if (scenario == "gain_only") {
        fail_ns = true;  // This path must not depend on an NS allocation.
        {
            WakeWordFrontend f; assert(f.Initialize(24,true,false));
            assert(f.ready() && ns_creates==0 && configured_mode==AGC_MODE_3);
            f.Process(input.data(), output.data(), 181);
            f.Process(input.data()+181, output.data()+181, input.size()-181);
            for(int i=0;i<160;++i) assert(output[i]==0);
            for(int i=160;i<1920;++i) assert(output[i]==input[i-160]);
            assert(input==original && !f.failed());
            assert(configured_gain==24 && agc_processes==12);
        }
        assert(ns_closes==0 && agc_closes==1);
        return 0;
    }
    if (scenario == "gain_only_failure") {
        {
            WakeWordFrontend f; fail_agc=true;
            assert(!f.Initialize(24,true,false));
            assert(!f.ready() && ns_creates==0);
            f.Process(input.data(),output.data(),input.size());
            assert(output==input);
        }
        assert(ns_closes==0 && agc_closes==0);
        return 0;
    }
    {
        WakeWordFrontend f; assert(f.Initialize()); assert(f.Initialize());
        assert(ns_creates == 1 && agc_creates == 1);
        if (scenario == "frames" || scenario == "failure") {
            fail_process = scenario == "failure";
            const size_t sizes[] = {1, 13, 512, 7, 320, 29, 40, 17};
            size_t offset = 0, part = 0;
            while (offset < input.size()) {
                const size_t size = std::min(sizes[part++ % 8], input.size() - offset);
                f.Process(input.data() + offset, output.data() + offset, size);
                offset += size;
            }
            for (int i = 0; i < 160; ++i) assert(output[i] == 0);
            for (int i = 160; i < 1920; ++i) assert(output[i] == input[i - 160]);
            assert(f.failed() == fail_process);
            assert(agc_processes == (fail_process ? 1 : 12));
        } else if (scenario == "reset") {
            f.Process(input.data(), output.data(), 181);
            f.ResetFrames();
            f.Process(input.data() + 500, output.data(), 320);
            for (int i = 0; i < 160; ++i) assert(output[i] == 0);
            for (int i = 160; i < 320; ++i) assert(output[i] == input[500 + i - 160]);
        } else if (scenario == "alias") {
            output = input;
            f.Process(output.data(), output.data(), output.size());
            for (int i = 160; i < 1920; ++i) assert(output[i] == input[i - 160]);
        } else { return 2; }
        assert(input == original);
    }
    assert(ns_closes == 1 && agc_closes == 1);
}
''', encoding="utf-8")
        cls.binary = folder / ("frontend.exe" if os.name == "nt" else "frontend")
        result = subprocess.run(compiler + ["-std=c++17", "-I", str(folder), "-I", str(ROOT), str(source), "-o", str(cls.binary)], capture_output=True, text=True, timeout=300)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_scenario(self, scenario):
        result = subprocess.run([str(self.binary), scenario], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_arbitrary_input_chunks_preserve_sample_order(self):
        self.run_scenario("frames")

    def test_reactivation_cannot_replay_prior_delayed_audio(self):
        self.run_scenario("reset")

    def test_allocation_failures_release_resources_and_pass_raw_audio(self):
        self.run_scenario("unavailable")

    def test_processing_failure_falls_back_without_losing_samples(self):
        self.run_scenario("failure")

    def test_input_output_aliasing_preserves_samples(self):
        self.run_scenario("alias")

    def test_range_gain_keeps_limiter_target_and_rejects_unbounded_configuration(self):
        self.run_scenario("range_config")

    def test_gain_only_path_retains_weak_phonemes_without_an_ns_dependency(self):
        self.run_scenario("gain_only")

    def test_gain_only_allocation_failure_preserves_raw_audio(self):
        self.run_scenario("gain_only_failure")
