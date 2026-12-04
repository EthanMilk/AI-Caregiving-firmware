"""Run real application lifecycle handlers with controlled connection outcomes."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class OnboardingLifecycleTests(unittest.TestCase):
    def test_waiting_cancellation_completion_and_replay_are_distinct(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest('requires host C++17 compiler')
        actual = (ROOT/'main/application.cc').read_text(encoding='utf-8')
        handlers = '\n'.join(definition(actual, name) for name in (
            'void Application::ActivationTask()', 'void Application::ResetProtocol(',
            'void Application::RepeatActivationCode()'))
        source = r'''
#include <atomic>
#include <cassert>
#include <functional>
#include <memory>
#include <string>
#define pdMS_TO_TICKS(x) (x)
constexpr int MAIN_EVENT_ACTIVATION_DONE=1;
enum State {kDeviceStateActivating,kDeviceStateIdle,kDeviceStateNotifying,kDeviceStateWifiConfiguring};
std::function<void()> on_delay;
void vTaskDelay(int){if(on_delay)on_delay();}
int completed=0;
void xEventGroupSetBits(int,int){++completed;}
struct Ota {};
struct Protocol {bool IsAudioChannelOpened(){return true;}void CloseAudioChannel(){}};
struct Application {
 State state=kDeviceStateActivating;
 std::atomic<unsigned long long> activation_generation_{0};
 bool network_available_=true,ready=false,cancel_during_check=false;
 int initializations=0,event_group_=0,replays=0;
 std::string announced_activation_code_="123456",announced_activation_message_="physical code";
 std::shared_ptr<Ota> ota_;
 std::shared_ptr<Protocol> protocol_;
 State GetDeviceState()const{return state;}
 void SetDeviceState(State value){state=value;}
 void CheckAssetsVersion(){}
 bool CheckNewVersion(const std::shared_ptr<Ota>&){if(cancel_during_check)++activation_generation_;return ready;}
 void InitializeProtocol(){++initializations;}
 template<class F>void Schedule(F action){action();}
 void StopNotification(){state=kDeviceStateIdle;}
 void ShowActivationCode(const std::string& code,const std::string& message){assert(code=="123456");assert(message.find("physical code")!=std::string::npos);++replays;}
 void ActivationTask();void ResetProtocol(bool configure_wifi=false);void RepeatActivationCode();
};
''' + handlers + r'''
int main(){
 {Application pending;completed=0;on_delay=[&]{pending.state=kDeviceStateIdle;};
  pending.ActivationTask();assert(pending.initializations==0&&completed==0);}
 {Application changed;completed=0;changed.ready=true;changed.cancel_during_check=true;
  changed.ActivationTask();assert(changed.initializations==0&&completed==0);}
 {Application ready;completed=0;ready.ready=true;
  ready.ActivationTask();assert(ready.initializations==1&&completed==1);}
 {Application offline;completed=0;offline.network_available_=false;on_delay=[&]{offline.state=kDeviceStateIdle;};
  offline.ActivationTask();assert(offline.initializations==0&&completed==0);}
 {Application setup;setup.state=kDeviceStateNotifying;setup.protocol_=std::make_shared<Protocol>();
  setup.ResetProtocol(true);assert(setup.state==kDeviceStateWifiConfiguring&&!setup.protocol_);
  assert(setup.activation_generation_==1&&setup.announced_activation_code_.empty());}
 {Application repeat;repeat.RepeatActivationCode();assert(repeat.replays==1);
  repeat.state=kDeviceStateIdle;repeat.RepeatActivationCode();assert(repeat.replays==1);}
}
'''
        with tempfile.TemporaryDirectory() as directory:
            code=Path(directory)/'onboarding.cc';binary=Path(directory)/'onboarding.exe'
            code.write_text(source,encoding='utf-8')
            build=subprocess.run(compiler+['-std=c++17',str(code),'-o',str(binary)],capture_output=True,text=True,timeout=120)
            self.assertEqual(build.returncode,0,build.stdout+build.stderr)
            result=subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)


if __name__=='__main__':unittest.main()
