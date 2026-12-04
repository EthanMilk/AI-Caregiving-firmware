"""Untrusted learning cards must not allocate unbounded point buffers on a device."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class LearningStrokeTests(unittest.TestCase):
    def test_parser_preserves_strokes_and_rejects_malformed_or_oversized_cards(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest('requires host C++17 compiler')
        source = r'''
#include "main/boards/espressif/esp-sparkbot/learning_progress.h"
#include <cassert>
#include <string>
int main() {
    std::vector<std::vector<sparkbot::LearningPoint>> points;
    assert(sparkbot::ParseLearningStrokes("100:200,101:205|700:800",points));
    assert(points.size()==2 && points[0].size()==2 && points[0][1].y==205);
    for(const auto* bad : {"1", "1:", ":1", "1:2,", "1:2|", "1:2|x:3", "9999:2", "-129:1", "1:2:3", "1:2/3:4"}) {
        assert(!sparkbot::ParseLearningStrokes(bad,points)); assert(points.empty());
    }
    assert(sparkbot::ParseLearningStrokes("-128:1152",points));
    std::string many;
    for(int i=0;i<49;i++) { if(i)many+='|';many+="1:2"; }
    assert(!sparkbot::ParseLearningStrokes(many,points) && points.empty());
    many.clear();for(int i=0;i<49;i++) { if(i)many+=',';many+="1:2"; }
    assert(!sparkbot::ParseLearningStrokes(many,points) && points.empty());
    assert(!sparkbot::ParseLearningStrokes(std::string(12289,'1'),points));
    assert(sparkbot::ParseLearningStrokes("",points) && points.empty());
    std::vector<sparkbot::LearningPoint> trace;
    const std::vector<sparkbot::LearningPoint> path{{0,0},{100,0},{100,900}};
    sparkbot::TraceLearningStroke(path,32768,trace);
    assert(trace.size()==3 && trace.back().x==100 && trace.back().y>=399 && trace.back().y<=401);
    sparkbot::TraceLearningStroke(path,0,trace);assert(trace.back().x==0 && trace.back().y==0);
    sparkbot::TraceLearningStroke(path,65535,trace);assert(trace.size()==3 && trace.back().y==900);
    for(size_t count=1;count<=48;++count){
        size_t previous=0;
        for(const auto& page:sparkbot::LearningProcessPages(count)){
            assert(page.first==previous && page.second>page.first && page.second-page.first<=9);
            size_t objects=0;for(size_t i=page.first;i<page.second;++i)objects+=i+1;
            assert(objects<=96);previous=page.second;
        }
        assert(previous==count);
    }
    assert(sparkbot::LearningProcessPages(49).empty());
}
'''
        with tempfile.TemporaryDirectory() as folder:
            path=Path(folder);code=path/'strokes.cc';code.write_text(source,encoding='utf-8')
            binary=path/('strokes.exe' if os.name=='nt' else 'strokes')
            subprocess.run(compiler+['-std=c++17','-I',str(ROOT),str(code),'-o',str(binary)],check=True,timeout=120)
            subprocess.run([str(binary)],check=True,timeout=15)
