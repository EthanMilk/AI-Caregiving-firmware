"""Exercise the real English card parser and timeline, not a rewritten model of them."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class EnglishStepsTests(unittest.TestCase):
    def test_letters_digraphs_split_vowels_and_unknown_phonics_stay_distinct(self):
        compiler=shlex.split(os.environ.get('CXX','c++'))
        cjson=Path(os.environ.get('XIAOZHI_CJSON_SOURCE',str(ROOT/'managed_components/espressif__cjson/cJSON')))
        if not shutil.which(compiler[0]) or not (cjson/'cJSON.c').is_file():
            self.skipTest('host compiler and cJSON sources required')
        code=r'''
#include "main/boards/espressif/esp-sparkbot/english_steps.h"
#include "main/display/learning_audio.h"
#include <cassert>
bool parse(const char* raw,sparkbot::EnglishSteps& out){auto* j=cJSON_Parse(raw);bool ok=sparkbot::ParseEnglishSteps(j,out);cJSON_Delete(j);return ok;}
int main(){
 LearningAudioCue cue;
 auto* audio=cJSON_Parse(R"({"cardId":"cat-card","word":"cat","kind":"spell","durationMs":1800,"steps":[{"phase":"spell","index":0,"startMs":0,"endMs":400},{"phase":"spell","index":1,"startMs":400,"endMs":800},{"phase":"spell","index":2,"startMs":800,"endMs":1200},{"phase":"blend","index":0,"startMs":1200,"endMs":1800}]})");
 assert(LearningAudioCue::Parse(audio,cue));
 assert(cue.StepAt(0)->index==0&&cue.StepAt(400)->index==1&&cue.StepAt(900)->index==2);
 assert(cue.StepAt(400)->index==1); // A paused output clock never advances the diagram.
 assert(cue.StepAt(1200)->phase==LearningAudioPhase::Blend&&cue.StepAt(1800)==nullptr);
 cJSON_ReplaceItemInObject(audio,"durationMs",cJSON_CreateNumber(60001));assert(!LearningAudioCue::Parse(audio,cue));
 cJSON_ReplaceItemInObject(audio,"durationMs",cJSON_CreateNumber(1800));
 cJSON_ReplaceItemInObject(cJSON_GetArrayItem(cJSON_GetObjectItem(audio,"steps"),0),"index",cJSON_CreateNumber(16));
 assert(!LearningAudioCue::Parse(audio,cue));cJSON_Delete(audio);
 auto* py=cJSON_Parse(R"({"cardId":"pinyin","word":"ming2","kind":"pinyin","durationMs":800,"steps":[{"phase":"blend","index":0,"startMs":0,"endMs":800}]})");assert(LearningAudioCue::Parse(py,cue));cJSON_Delete(py);
 using namespace sparkbot;EnglishSteps steps;
 assert(parse(R"({"word":"mother-in-law","phonemes":[]})",steps));
 assert(parse(R"({"word":"ice cream"})",steps));
 assert(parse(R"({"word":"ship","phonics":["sh","i","p"],"englishLesson":true})",steps));
 assert(steps.word.size()==4 && steps.groups.size()==3 && steps.lesson);
 assert(steps.Frame(0).phase==EnglishPhase::Spell && steps.Frame(0).index==0);
 assert(steps.Frame(2250).index==3);
 const uint32_t spelled=4*750+800;
 assert(steps.Frame(spelled).phase==EnglishPhase::Phonics && steps.Frame(spelled).index==0);
 assert(steps.groups[0]=="sh" && steps.Frame(spelled+950).index==1);
 assert(steps.Frame(spelled+3*950+800).phase==EnglishPhase::Blend);
 assert(steps.Frame(steps.Duration()).phase==EnglishPhase::Spell);
 assert(parse(R"({"word":"CAKE","phonics":["c","a_e","k"],"englishMode":"phonics"})",steps));
 assert(steps.word=="cake" && steps.Frame(950).index==1 && steps.groups[1]=="a_e");
 assert(parse(R"({"word":"window","englishMode":"phonics"})",steps));
 assert(steps.Frame(0).phase==EnglishPhase::NoPhonics && steps.groups.empty());
 assert(parse(R"({"word":"abcdefghijklmnop","englishMode":"spell"})",steps));
 for(uint32_t t=0;t<40000;t+=50){auto f=steps.Frame(t);if(f.phase==EnglishPhase::Spell)assert(f.index<16);}
 for(const char* bad:{R"({"word":"../../etc"})",R"({"word":"猫"})",R"({"word":""})",R"({"word":"abcdefghijklmnopqrstuvwxyzabcdefg"})",R"({"word":"cat","englishMode":"execute"})",R"({"word":"cat","phonics":["xxxxxxxxx"]})",R"({"word":"cat","phonics":["<script>"]})",R"({"word":"cat","phonics":[1]})"})assert(!parse(bad,steps));
}
'''
        with tempfile.TemporaryDirectory() as directory:
            directory=Path(directory);source=directory/'english.cc';source.write_text(code,encoding='utf-8');binary=directory/('english.exe' if os.name=='nt' else 'english')
            subprocess.run(compiler+['-std=c++17','-I',str(ROOT),'-I',str(cjson),str(source),str(cjson/'cJSON.c'),'-o',str(binary)],check=True,timeout=120)
            subprocess.run([str(binary)],check=True,timeout=15)
