"""The activated device must retain the transport used by standby polling."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class StandbyActivationTests(unittest.TestCase):
    def test_activation_keeps_companion_transport_available(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not shutil.which(compiler[0]):
            self.skipTest('requires host C++17 compiler')
        actual = (ROOT/'main/application.cc').read_text(encoding='utf8')
        method = definition(actual, 'void Application::HandleActivationDoneEvent()')
        source = r'''
#include <cassert>
#include <memory>
#include <string>
#define ESP_LOGI(...) ((void)0)
constexpr int kDeviceStateIdle=0;
namespace SystemInfo {void PrintHeapStats(){}}
namespace Lang {
namespace Strings {const char* VERSION="version ";}
namespace Sounds {const char* OGG_SUCCESS="ready";}
}
struct Display {void ShowNotification(const char*){} void SetChatMessage(const char*,const char*){}};
struct PowerSaveLevel {enum {LOW_POWER};};
struct Board {
 static Board& GetInstance(){static Board board;return board;}
 Display* GetDisplay(){static Display display;return &display;}
 void SetPowerSaveLevel(int){}
};
struct Ota {
 static int live;int confirmed=0;bool enrolled=false;
 Ota(){++live;}~Ota(){--live;}
 bool HasServerTime(){return true;}
 bool HasEnrollmentUpdate(){return enrolled;}
 std::string GetCurrentVersion(){return "test";}
 void MarkCurrentVersionValid(){++confirmed;}
 std::string PollCompanion(const std::string&){return "reachable";}
};int Ota::live=0;
struct Application {
 std::shared_ptr<Ota> ota_=std::make_shared<Ota>();
 void* protocol_=this;
 bool has_server_time_=false,startup_completed_=false,pending_startup_wake_word_hint_=false;
 std::string last_error_message_,announced_activation_code_;
 int control_opens=0;
 struct Audio {void PlaySound(const char*){}} audio_service_;
 void SetDeviceState(int){}
 template<class F>void Schedule(F action){action();}
 void OpenStandbyControl(){++control_opens;}
 void HandleActivationDoneEvent();
};
''' + method + r'''
int main(){
 {
  Application app;
  app.HandleActivationDoneEvent();
  assert(app.has_server_time_&&app.startup_completed_);
  // After startup, the same transport supplies the signed reminder poll.
  assert(app.ota_&&Ota::live==1);
  assert(app.ota_->confirmed==1);
  assert(app.control_opens==0);
  assert(app.ota_->PollCompanion("{}")=="reachable");
 }
 assert(Ota::live==0);
 {
  Application paired;
  paired.ota_->enrolled=true;
  paired.HandleActivationDoneEvent();
  assert(paired.control_opens==1);
  assert(paired.ota_&&paired.ota_->confirmed==1);
 }
 assert(Ota::live==0);
 {
  // Switching back to previously used hardware can reuse its stored key.
  // A real pairing-code recovery still needs a fresh readiness connection.
  Application recovered;
  recovered.announced_activation_code_="654321";
  recovered.HandleActivationDoneEvent();
  assert(recovered.control_opens==1);
  assert(recovered.ota_&&recovered.ota_->confirmed==1);
 }
 assert(Ota::live==0);
}
'''
        with tempfile.TemporaryDirectory() as folder:
            code=Path(folder)/'activation.cc';binary=Path(folder)/'activation'
            code.write_text(source,encoding='utf8')
            build=subprocess.run(compiler+['-std=c++17',str(code),'-o',str(binary)],capture_output=True,text=True,timeout=120)
            self.assertEqual(build.returncode,0,build.stdout+build.stderr)
            run=subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(run.returncode,0,run.stdout+run.stderr)


if __name__=='__main__':
    unittest.main()
