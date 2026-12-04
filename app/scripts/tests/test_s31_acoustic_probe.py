"""The optional local diagnostic cannot overrun storage or modify live input."""
import os,shlex,shutil,subprocess,tempfile,unittest
from pathlib import Path

ROOT=Path(__file__).resolve().parents[2]

class AcousticProbeTests(unittest.TestCase):
    def test_bounded_mono_capture_from_real_channel_layouts(self):
        compiler=shlex.split(os.environ.get('CXX','c++'))
        if not compiler or not shutil.which(compiler[0]):self.skipTest('host C++ compiler required')
        code=r'''
#include <cassert>
#include "main/boards/espressif/esp-vocat-s31/acoustic_probe_buffer.h"
int main() {
    S31AcousticProbeBuffer probe;
    int16_t output[5]={90,90,90,90,91};
    const int16_t input[]={10,100,20,200,30,300,40,400,50,500};
    probe.Push(input,10,2); assert(!probe.complete());
    probe.Arm(output,4); probe.Push(input,6,2);
    assert(probe.size()==3 && !probe.complete());
    probe.Push(input+6,4,2);
    assert(probe.complete() && probe.size()==4 && output[4]==91);
    assert(output[0]==10 && output[1]==20 && output[2]==30 && output[3]==40);
    probe.Push(input,10,2); assert(output[4]==91 && input[1]==100);
    probe.Detach(); probe.Push(input,10,1); assert(output[0]==10);
    probe.Arm(output,4); probe.Push(input,4,1);
    assert(probe.complete() && output[1]==100);
    probe.Arm(output,4); probe.Push(input,3,2); probe.Push(input,4,0);
    assert(probe.size()==0 && !probe.complete());
    probe.Push(input,4,1); assert(!probe.complete());
    probe.Arm(nullptr,4); probe.Push(input,4,1); assert(!probe.complete());
}
'''
        with tempfile.TemporaryDirectory() as folder:
            path=Path(folder);source=path/'probe.cc';binary=path/('probe.exe' if os.name=='nt' else 'probe')
            source.write_text(code,'utf8')
            build=subprocess.run(compiler+['-std=c++17','-I',str(ROOT),str(source),'-o',str(binary)],capture_output=True,text=True,timeout=120)
            self.assertEqual(build.returncode,0,build.stdout+build.stderr)
            result=subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
