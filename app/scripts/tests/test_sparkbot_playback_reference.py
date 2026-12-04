"""Compile and exercise the real bounded playback reference used by SparkBot."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


class PlaybackReferenceTests(unittest.TestCase):
    def test_reference_preserves_microphone_and_handles_underrun_overrun_and_concurrency(self):
        compiler=shlex.split(os.environ.get("CXX","c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++17 compiler")
        with tempfile.TemporaryDirectory() as folder:
            source=Path(folder)/"test.cc"
            source.write_text(r'''
#include "main/boards/espressif/esp-sparkbot/playback_reference.h"
#include <cassert>
#include <thread>
#include <atomic>
int main() {
    SparkBotPlaybackReference<4> ref;
    const int16_t mic[]={10,20,30}; int16_t out[6];
    ref.Interleave(mic,out,3);
    for(int i=0;i<3;++i){assert(out[2*i]==mic[i]);assert(out[2*i+1]==0);}
    const int16_t playback[]={1,2,3,4,5,6};ref.Push(playback,6);
    ref.Interleave(mic,out,3);
    for(int i=0;i<3;++i){assert(out[2*i]==mic[i]);assert(out[2*i+1]==3+i);}
    ref.Interleave(mic,out,3);assert(out[1]==6 && out[3]==0 && out[5]==0);
    ref.Push(playback,3);ref.Push(playback+3,3);ref.Interleave(mic,out,3);
    assert(out[1]==3 && out[3]==4 && out[5]==5);
    SparkBotPlaybackReference<160> concurrent;
    std::atomic<bool> done=false;
    std::thread writer([&]{for(int16_t i=1;i<20000;++i)concurrent.PushFromISR(&i,1);done=true;});
    int previous=0;
    do {
        concurrent.Interleave(mic,out,3);
        for(int i=0;i<3;++i){assert(out[2*i]==mic[i]);if(out[2*i+1]){assert(out[2*i+1]>previous);previous=out[2*i+1];}}
    }while(!done);
    writer.join();
}
''',encoding="utf-8")
            executable=Path(folder)/("test.exe" if os.name=="nt" else "test")
            subprocess.run(compiler+["-std=c++17","-pthread","-I",str(ROOT),str(source),"-o",str(executable)],check=True,timeout=120)
            subprocess.run([str(executable)],check=True,timeout=15)
