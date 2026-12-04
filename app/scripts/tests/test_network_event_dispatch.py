"""Network callbacks must not render on ESP's small system-event stack."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class NetworkEventDispatchTests(unittest.TestCase):
    def test_callback_defers_rendering_and_owns_ssid(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest('requires host C++17 compiler')
        actual = (ROOT/'main/application.cc').read_text(encoding='utf-8')
        callback = definition(actual, 'board.SetNetworkEventCallback(') + ');'
        source = r'''
#include <cassert>
#include <functional>
#include <string>
#include <vector>
enum class NetworkEvent {Scanning,Connecting,Connected,Disconnected,WifiConfigModeEnter,
WifiConfigModeExit,ModemDetecting,ModemErrorNoSim,ModemErrorRegDenied,ModemErrorInitFailed,ModemErrorTimeout};
namespace Lang {namespace Strings {
const char* SCANNING_WIFI="scan";const char* REGISTERING_NETWORK="register";
const char* CONNECT_TO="connect ";const char* CONNECTED_TO="connected ";
const char* DETECTING_MODULE="detect";const char* ERROR="error";const char* PIN_ERROR="pin";
const char* REG_ERROR="reg";const char* MODEM_INIT_ERROR="init";
}namespace Sounds {const char* OGG_ERR_PIN="pin";const char* OGG_ERR_REG="reg";const char* OGG_EXCLAMATION="!";}}
constexpr int MAIN_EVENT_NETWORK_CONNECTED=1,MAIN_EVENT_NETWORK_DISCONNECTED=2;
int delivered=0;
void xEventGroupSetBits(int,int){++delivered;}
struct Display {std::string last;int calls=0;
void ShowNotification(const char* s,int){last=s;++calls;}
void SetStatus(const char* s){last=s;++calls;}};
struct Board {Display display;std::function<void(NetworkEvent,const std::string&)> callback;
static Board& GetInstance(){static Board value;return value;}
Display* GetDisplay(){return &display;}
void SetNetworkEventCallback(decltype(callback) value){callback=value;}};
struct Application {bool network_available_=true;int event_group_=0;
std::vector<std::function<void()>> queued;
template<class F>void Schedule(F value){queued.push_back(value);}
void Alert(const char*,const char*,const char*,const char*){}
void install(){auto& board=Board::GetInstance();
''' + callback + r'''
}
void drain(){auto copy=std::move(queued);queued.clear();for(auto& f:copy)f();}
};
int main(){Application app;app.install();auto& board=Board::GetInstance();
std::string transient="original ssid";
board.callback(NetworkEvent::Connected,transient);transient="changed";
assert(board.display.calls==0&&delivered==0&&app.queued.size()==1);
app.drain();assert(board.display.last=="connected original ssid"&&delivered==1&&app.network_available_);
board.callback(NetworkEvent::Scanning,{});assert(app.network_available_&&delivered==1);
app.drain();assert(!app.network_available_&&delivered==2&&board.display.last=="scan");
}
'''
        with tempfile.TemporaryDirectory() as directory:
            code=Path(directory)/'dispatch.cc';binary=Path(directory)/'dispatch.exe'
            code.write_text(source,encoding='utf-8')
            build=subprocess.run(compiler+['-std=c++17',str(code),'-o',str(binary)],capture_output=True,text=True,timeout=120)
            self.assertEqual(build.returncode,0,build.stdout+build.stderr)
            result=subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)


if __name__=='__main__':unittest.main()
