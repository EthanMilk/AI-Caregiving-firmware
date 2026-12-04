"""Run the real 10 ms adapter against a deterministic standalone NS API."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from wake_frontend_stubs import write_frontend_stubs

ROOT = Path(__file__).resolve().parents[2]


class UplinkNoiseSuppressorTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest('requires a host C++17 compiler')
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        folder = Path(cls.temp.name)
        write_frontend_stubs(folder)
        source = folder / 'uplink_ns.cc'
        source.write_text(r'''
#include <cassert>
#include <string>
#include <vector>
#include <esp_agc.h>
#include "main/audio/uplink_noise_suppressor.h"
int main(int argc,char** argv) {
    assert(argc==2);const std::string scenario=argv[1];
    std::vector<int16_t> input(1920),output(1920);
    for(int i=0;i<1920;++i)input[i]=i*13-12000;
    const auto original=input;
    {
        UplinkNoiseSuppressor ns;
        if(scenario=="unavailable") {
            fail_ns=true;assert(!ns.Initialize());
            ns.Process(input.data(),output.data(),input.size());
            assert(output==original && ns_processes==0);
            fail_ns=false;assert(ns.Initialize());
        } else {
            assert(ns.Initialize());assert(ns.Initialize());
            assert(ns_creates==1);
            if(scenario=="reset") {
                ns.Process(input.data(),output.data(),181);ns.ResetFrames();
                ns.Process(input.data()+500,output.data(),320);
                for(int i=0;i<160;++i)assert(output[i]==0);
                for(int i=160;i<320;++i)assert(output[i]==input[500+i-160]);
            } else {
                const size_t sizes[]={1,13,512,7,320,29,40,17};
                if(scenario=="alias")output=input;
                size_t offset=0,part=0;
                while(offset<input.size()) {
                    const auto n=std::min(sizes[part++%8],input.size()-offset);
                    ns.Process((scenario=="alias"?output.data():input.data())+offset,output.data()+offset,n);
                    offset+=n;
                }
                for(int i=0;i<160;++i)assert(output[i]==0);
                for(int i=160;i<1920;++i)assert(output[i]==original[i-160]);
                assert(ns_processes==12);
            }
        }
        assert(input==original);
    }
    assert(ns_closes==1 && agc_creates==0);
}
''', encoding='utf8')
        cls.binary = folder / ('uplink_ns.exe' if os.name == 'nt' else 'uplink_ns')
        compiled = subprocess.run(compiler + ['-std=c++17','-I',str(folder),'-I',str(ROOT),str(source),'-o',str(cls.binary)],
                                  capture_output=True,text=True,timeout=300)
        if compiled.returncode:
            raise AssertionError(compiled.stdout+compiled.stderr)

    def check_scenario(self, scenario):
        result=subprocess.run([str(self.binary),scenario],capture_output=True,text=True,timeout=10)
        self.assertEqual(result.returncode,0,result.stdout+result.stderr)

    def test_arbitrary_blocks_preserve_samples_and_never_apply_agc(self):
        self.check_scenario('frames')

    def test_in_place_buffers_preserve_sample_order(self):
        self.check_scenario('alias')

    def test_reset_drops_old_partial_and_delayed_audio(self):
        self.check_scenario('reset')

    def test_allocation_failure_passes_raw_audio_and_retry_releases_handle(self):
        self.check_scenario('unavailable')
