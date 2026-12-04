"""Execute actual board controls to keep boosted calibration local and bounded."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT=Path(__file__).resolve().parents[2]

class S31MicrophoneCalibrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler=shlex.split(os.environ.get('CXX','c++'))
        if not compiler or not shutil.which(compiler[0]):
            raise unittest.SkipTest('requires a host C++17 compiler')
        cls.tmp=tempfile.TemporaryDirectory();cls.addClassCleanup(cls.tmp.cleanup)
        folder=Path(cls.tmp.name)
        board=(ROOT/'main/boards/espressif/esp-vocat-s31/esp_vocat_s31.cc').read_text('utf8')
        program=r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <string>
class Controls {
public:
    std::atomic<bool> single_ended_input_{true};
    std::atomic<int> single_ended_microphone_{1},digital_input_gain_{12};
    bool enabled=true,applied_single=true;
    int applied_source=1,applied_gain=12,hardware_writes=0;
    bool input_enabled()const{return enabled;}
    void SetInputSingleEnded(bool value){applied_single=value;++hardware_writes;}
    void SelectInputMicrophone(int value){applied_source=value;++hardware_writes;}
    void RefreshCaptureGain(){if(enabled){applied_gain=digital_input_gain_.load();++hardware_writes;}}
'''
        for method in ['void SetMicrophoneMode(', 'void SelectMicrophone(', 'void SetMicrophoneGain(']:
            program+=definition(board,method)+'\n'
        program+=r'''
};
int main(int argc,char** argv){
    assert(argc==2);std::string scenario=argv[1];Controls c;
    if(scenario=="single_ceiling"){
        c.SetMicrophoneGain(32);assert(c.applied_gain==12);
        c.SetMicrophoneGain(-7);assert(c.applied_gain==0);
    }else if(scenario=="differential_range"){
        c.SetMicrophoneMode(false);c.SetMicrophoneGain(100);
        assert(!c.applied_single && c.applied_gain==32);
        c.SetMicrophoneGain(6);assert(c.applied_gain==6);
    }else if(scenario=="single_restores_ceiling"){
        c.SetMicrophoneMode(false);c.SetMicrophoneGain(32);c.SetMicrophoneMode(true);
        assert(c.applied_single && c.applied_gain==12 && c.digital_input_gain_==12);
    }else if(scenario=="selection_restores_ceiling"){
        c.SetMicrophoneMode(false);c.SetMicrophoneGain(32);c.SelectMicrophone(2);
        assert(c.applied_single && c.applied_source==2 && c.applied_gain==12);
    }else if(scenario=="disabled_defers_io"){
        c.enabled=false;c.SetMicrophoneMode(false);c.SetMicrophoneGain(32);
        assert(c.digital_input_gain_==32 && c.hardware_writes==0);
        c.SelectMicrophone(1);assert(c.single_ended_input_ && c.digital_input_gain_==12 && c.hardware_writes==0);
    }else if(scenario=="invalid_selection"){
        c.SetMicrophoneMode(false);c.SetMicrophoneGain(32);int before=c.hardware_writes;
        c.SelectMicrophone(0);c.SelectMicrophone(3);
        assert(!c.single_ended_input_ && c.digital_input_gain_==32 && c.hardware_writes==before);
    }else return 2;
}
'''
        source=folder/'controls.cc';source.write_text(program,'utf8');cls.binary=folder/'controls'
        subprocess.run(compiler+['-std=c++17',str(source),'-o',str(cls.binary)],check=True,capture_output=True)

    def run_scenario(self,name):
        subprocess.run([str(self.binary),name],check=True,capture_output=True)

    def test_single_ceiling(self):self.run_scenario('single_ceiling')
    def test_differential_range(self):self.run_scenario('differential_range')
    def test_single_restores_ceiling(self):self.run_scenario('single_restores_ceiling')
    def test_selection_restores_ceiling(self):self.run_scenario('selection_restores_ceiling')
    def test_disabled_defers_io(self):self.run_scenario('disabled_defers_io')
    def test_invalid_selection(self):self.run_scenario('invalid_selection')
