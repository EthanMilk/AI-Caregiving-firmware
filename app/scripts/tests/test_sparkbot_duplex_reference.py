"""Exercise DMA time pairing, independent of ESP-IDF and physical audio."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class DuplexReferenceTests(unittest.TestCase):
    def test_clock_pairing_survives_callback_order_jitter_gaps_and_capture_backlog(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest('requires a host C++17 compiler')
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder)/'test.cc'
            source.write_text(r'''
#include "main/boards/espressif/esp-sparkbot/duplex_reference.h"
#include <cassert>
int main() {
    SparkBotDuplexReference<16,8,2> pair;
    int16_t tx[16],mic[16],out[64];
    auto push=[&](int block,int jitter=0){
        for(int i=0;i<16;++i){tx[i]=1+block*16+i;mic[i]=1000+block*16+i;}
        // RX callback can run before TX; consumer must wait for its reference.
        pair.PushMicrophone(mic,16,(block+1)*1000);
        pair.PushPlayback(tx,16,(block+1)*1000+jitter);
    };
    pair.EnableCapture(true);
    for(int i=0;i<16;++i)mic[i]=1000+i;
    pair.PushMicrophone(mic,16,1000);
    assert(!pair.Read(out,8));
    for(int i=0;i<16;++i)tx[i]=i+1;
    pair.PushPlayback(tx,16,1000);
    assert(pair.Read(out,8));
    for(int i=0;i<8;++i){assert(out[2*i]==1000+i);assert(out[2*i+1]==3+i);}
    assert(!pair.Read(out,8)); // last two reference samples are not sent yet
    push(1);
    assert(pair.Read(out,16));
    for(int i=0;i<16;++i){assert(out[2*i]==1008+i);assert(out[2*i+1]==11+i);}
    push(2,100); // interrupt latency must not move the sample clock
    assert(pair.Read(out,16));
    for(int i=0;i<16;++i){assert(out[2*i]==1024+i);assert(out[2*i+1]==27+i);}
    auto stats=pair.TakeStatistics();
    assert(stats.missing_reference_samples==0 && stats.read_samples==40);

    // Long idle/camera scheduling stalls discard OLD microphone blocks. They
    // never shift the reference FIFO independently or replay stale samples.
    for(int block=3;block<25;++block)push(block);
    assert(pair.Read(out,16));
    assert(out[0]==1000+17*16 && out[1]==17*16+3);
    stats=pair.TakeStatistics();assert(stats.microphone_dropped>0);

    // Disable/reactivate clears old capture, preserves no previous command.
    pair.EnableCapture(false);pair.PushMicrophone(mic,16,100000);
    assert(!pair.Read(out,1,true));pair.EnableCapture(true);
    for(int i=0;i<16;++i)mic[i]=2000+i;
    pair.PushMicrophone(mic,16,100000);
    assert(!pair.Read(out,16));
    assert(pair.Read(out,16,true));
    for(int i=0;i<16;++i){assert(out[2*i]==2000+i);assert(out[2*i+1]==0);}
    stats=pair.TakeStatistics();assert(stats.missing_reference_samples==16);
    pair.PushMicrophone(mic,17,101000);
    assert(pair.TakeStatistics().invalid_blocks==1);
    assert(!pair.Read(out,0,true));
}
''', encoding='utf-8')
            executable=Path(folder)/('test.exe' if os.name=='nt' else 'test')
            subprocess.run(compiler+['-std=c++17','-Wall','-Wextra','-Werror','-I',str(ROOT),str(source),'-o',str(executable)],check=True,timeout=120)
            subprocess.run([str(executable)],check=True,timeout=15)
