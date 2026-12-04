"""Run S31's actual scheduled sleep callback against activity arriving late."""
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def body(source, signature):
    start = source.index(signature)
    brace = source.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class S31DisplayPowerTests(unittest.TestCase):
    def test_queued_sleep_cannot_blank_new_content_or_latch_sleep_during_activity(self):
        board = (ROOT / "main/boards/espressif/esp-vocat-s31/esp_vocat_s31.cc").read_text(encoding="utf-8")
        source = r'''
#include <cassert>
#include <functional>
#include <vector>
constexpr int DISPLAY_IDLE_TIMEOUT_SECONDS=60;
class Application {
public:
 bool sleep_allowed=true;
 std::vector<std::function<void()>> pending;
 static Application& GetInstance(){static Application a;return a;}
 void Schedule(std::function<void()> callback){pending.push_back(callback);}
 bool CanEnterSleepMode(){return sleep_allowed;}
 void Drain(){while(!pending.empty()){auto c=pending.front();pending.erase(pending.begin());c();}}
};
class Display {
public:
 bool active=false;
 std::vector<bool> sleep_calls;
 bool HasActiveContent(){return active;}
 void SetPowerSaveMode(bool on){sleep_calls.push_back(on);}
};
class PowerSaveTimer {
public:
 bool sleeping=false,enabled=false;
 int wake_count=0;
 std::function<void()> enter,exit;
 PowerSaveTimer(int cpu,int sleep,int shutdown){assert(cpu==-1&&sleep==60&&shutdown==-1);}
 void OnEnterSleepMode(std::function<void()> cb){enter=cb;}
 void OnExitSleepMode(std::function<void()> cb){exit=cb;}
 void SetEnabled(bool value){enabled=value;}
 void WakeUp(){wake_count++;bool was=sleeping;sleeping=false;if(was&&exit)exit();}
 void SignalSleep(){sleeping=true;enter();}
};
class TestBoard {
public:
 Display* display_;
 PowerSaveTimer* power_save_timer_=nullptr;
'''
        source += body(board, "void InitializePowerSaveTimer()")
        source += r'''
};
int main(){
 auto& app=Application::GetInstance();
 for(int test=0;test<4;test++){
  Display d;TestBoard b;b.display_=&d;b.InitializePowerSaveTimer();
  assert(b.power_save_timer_->enabled);
  app.sleep_allowed=true;
  d.active=test==1;
  b.power_save_timer_->SignalSleep();
  // The timer task queued sleep before a preview arrived on the UI task.
  if(test==2)d.active=true;
  // Or speech/network activity resumed before the app drained the callback.
  if(test==3)app.sleep_allowed=false;
  app.Drain();
  if(test==0){assert(d.sleep_calls.size()==1&&d.sleep_calls[0]);assert(b.power_save_timer_->sleeping);}
  else{
   assert(!b.power_save_timer_->sleeping&&b.power_save_timer_->wake_count==1);
   assert(d.sleep_calls.size()==1&&!d.sleep_calls[0]);
  }
  delete b.power_save_timer_;
 }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "display.cc"
            cpp.write_text(source, encoding="utf-8")
            executable = pathlib.Path(tmp) / "display"
            built = subprocess.run(["c++", "-std=c++20", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
