"""Run the actual feed receipt state machine without an ESP32 attached."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]


class PetProgressTests(unittest.TestCase):
    def test_idempotence_cancel_reboot_and_tick_wrap(self):
        compiler=shlex.split(os.environ.get('CXX','c++'))
        if not shutil.which(compiler[0]):self.skipTest('host C++17 compiler required')
        with tempfile.TemporaryDirectory() as folder:
            source=Path(folder)/'test.cc';exe=Path(folder)/('test.exe' if os.name=='nt' else 'test')
            source.write_text(r'''
#include "main/boards/espressif/esp-sparkbot/pet_progress.h"
#include <cassert>
int main(){
 sparkbot::PetProgress p;
 const std::string a(32,'a'),b(32,'b');
 assert(!p.Start("bad",0));assert(p.Start(a,100));assert(!p.Start(a,101));assert(!p.Start(b,101));
 assert(!p.Tick(200,1000));assert(p.Tick(1100,1000));assert(p.Query(a)=="COMPLETED");assert(!p.Start(a,2000));
 assert(p.Start(b,0xfffffff0));assert(!p.Tick(5,100));assert(p.Tick(100,100));
 p.Restore(a,"STARTED");assert(p.Query(a)=="UNKNOWN");assert(!p.Start(a,0));
 p.Restore(a,"COMPLETED");assert(p.Query(a)=="COMPLETED");assert(p.Query(b)=="UNKNOWN");
 assert(p.Start(b,0));p.Cancel();assert(p.Query(b)=="INTERRUPTED");assert(!p.Tick(9999,1));
 p.Restore("invalid","COMPLETED");assert(p.id.empty());
}
''',encoding='utf-8')
            subprocess.run(compiler+['-std=c++17','-I',str(ROOT),str(source),'-o',str(exe)],check=True,timeout=120)
            subprocess.run([str(exe)],check=True,timeout=15)
