"""Run the real receive/start/state/abort code with a delayed main task."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT=Path(__file__).resolve().parents[2]


class TtsPrebufferOrderingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler=shlex.split(os.environ.get('CXX','c++'))
        if not compiler or not shutil.which(compiler[0]):
            raise unittest.SkipTest('requires a host C++17 compiler')
        cls.tmp=tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        folder=Path(cls.tmp.name)
        source=(ROOT/'main/application.cc').read_text('utf8')
        header=(ROOT/'main/application.h').read_text('utf8')
        receive=definition(source,'protocol_->OnIncomingAudio(')+');'
        start=definition(source,'if (strcmp(state->valuestring, "start") == 0)')
        stop=definition(source,'else if (strcmp(state->valuestring, "stop") == 0)').removeprefix('else ')
        stop='if (true) {'+stop[stop.index('// Legacy STOP remains supported'):]
        listen=definition(source,'void Application::StartListeningAudio()')
        begin=source.index('case kDeviceStateSpeaking:')
        speaking=source[begin:source.index('case kDeviceStateNotifying:',begin)]
        abort=definition(source,'void Application::AbortSpeaking(AbortReason reason)')
        aborted=re.search(r'std::atomic<bool> aborted_\{[^}]+\};',header).group()
        receiving=re.search(r'std::atomic<bool> receiving_tts_\{[^}]+\};',header).group()
        stubs=r'''
#include <atomic>
#include "audio_stop_fence.h"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#define ESP_LOGI(...) ((void)0)
constexpr int OPUS_FRAME_DURATION_MS=60,MAIN_EVENT_LEARNING_AUDIO_PROGRESS=1;
enum DeviceState {kDeviceStateListening,kDeviceStateSpeaking,kDeviceStateIdle};
enum ListeningMode {kListeningModeRealtime,kListeningModeManualStop};
enum AbortReason {kAbortReasonNone};
namespace Lang {namespace Strings {constexpr const char* SPEAKING="speaking";}namespace Sounds{constexpr const char* OGG_POPUP="popup";}}
struct Json {const char* valuestring;};
bool interrupted_stop=false;
const Json* cJSON_GetObjectItem(const Json*,const char*) {
 static const Json reason{"interrupted"};return interrupted_stop?&reason:nullptr;
}
bool cJSON_IsString(const Json* value) {return value!=nullptr;}
void xEventGroupSetBits(int,int) {}
struct AudioStreamPacket {int frame_duration=60;uint32_t playback_id=0,media_position_ms=0;};
struct Audio {
 int resets=0;std::vector<AudioStreamPacket> queue;
 struct Status{uint32_t generation;};Status GetPlaybackStatus(){return {uint32_t(resets)};}
 std::function<void()> during_reset;
 void ResetDecoder(){++resets;queue.clear();auto callback=std::move(during_reset);during_reset={};if(callback)callback();}
 bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet,bool,uint32_t generation){if(generation!=uint32_t(resets))return false;queue.push_back(*packet);return true;}
 void EnableVoiceProcessing(bool enable,bool preserve=false){if(enable&&!preserve)ResetDecoder();} void EnableWakeWordDetection(bool){}
 void PlaySound(const char*){}
 bool IsAfeWakeWord(){return false;}
};
struct Display {
 void SetStatus(const char*){} void StopLearningAudio(){}
};
struct Protocol {
 std::function<void(std::unique_ptr<AudioStreamPacket>)> receive;
 void OnIncomingAudio(decltype(receive) callback){receive=std::move(callback);}
 void SendAbortSpeaking(AbortReason){}
 int listens=0;std::function<void()> during_listen;void SendStartListening(ListeningMode){++listens;if(during_listen)during_listen();}
};
class Application {
public:
 Protocol transport;Protocol* protocol_=&transport;Audio audio_service_;Display display_;
 uint64_t protocol_generation_=1;AudioStopFence audio_stop_fence_;bool play_popup_on_listening_=false;
 std::mutex learning_audio_mutex_;
 uint32_t incoming_learning_audio_id_=0,incoming_learning_audio_ms_=0;
 uint32_t reading_first_id_=0,reading_last_id_=0,reading_finish_id_=0,reading_finish_ms_=0;
 bool reading_audio_failed_=false,standby_reminder_started_=false,standby_reminder_done_=false;
 std::string standby_reminder_id_;
 ListeningMode listening_mode_=kListeningModeRealtime;
 DeviceState state_=kDeviceStateListening;
 int event_group_=0;
 std::vector<std::function<void()>> jobs;
 std::vector<DeviceState> visited;
 ABORTED_DECLARATION
 RECEIVING_DECLARATION
 void Schedule(std::function<void()> job){jobs.push_back(std::move(job));}
 void RunJobs(){auto pending=std::move(jobs);jobs.clear();for(auto& job:pending)job();}
 DeviceState GetDeviceState(){return state_;}
 void SetDeviceState(DeviceState state){state_=state;visited.push_back(state);HandleSpeaking();}
 void HandleSpeaking(){auto* display=&display_;switch(state_){SPEAKING_BODY default:break;}}
 void MarkReadingAudioFailed(uint32_t){reading_audio_failed_=true;}
 void Install(){uint64_t protocol_generation=protocol_generation_; RECEIVE_BODY }
 void Begin(){Json object{"start"};auto* state=&object;std::string sentence_id;START_BODY}
 void Stop(){Json object{"stop"};auto* state=&object;const Json* root=nullptr;auto* display=&display_;std::string sentence_id;bool interrupted=interrupted_stop;STOP_BODY}
 void AbortSpeaking(AbortReason reason);void StartListeningAudio();void ConfigureWakeWordForListening(){}
 void Packet(){transport.receive(std::make_unique<AudioStreamPacket>());}
};
ABORT_BODY
LISTEN_BODY
int main(){
 Application app;app.Install();
 app.Packet();assert(app.audio_service_.queue.empty());
 app.Begin();app.incoming_learning_audio_id_=0x80000001u;
 assert(app.GetDeviceState()==kDeviceStateListening);
 for(int i=0;i<5;i++)app.Packet();
 assert(app.audio_service_.queue.size()==5);
 assert(app.incoming_learning_audio_ms_==300);
 assert(app.audio_service_.resets==1);
 app.RunJobs();
 assert(app.GetDeviceState()==kDeviceStateSpeaking);
 assert(app.audio_service_.queue.size()==5 && app.audio_service_.resets==1);
 for(int i=0;i<30;i++)app.Packet();
 assert(app.audio_service_.queue.size()==35);
 assert(app.audio_service_.queue.back().media_position_ms==2100);
 app.Stop();app.Packet();
 assert(app.audio_service_.queue.size()==35);
 app.RunJobs();assert(app.GetDeviceState()==kDeviceStateListening);
 // A complete short stream may arrive before the main task runs either job.
 app.visited.clear();app.Begin();app.Packet();app.Stop();app.Packet();app.RunJobs();
 assert(app.audio_service_.queue.size()==1);
 assert(app.visited.size()==2 && app.visited[0]==kDeviceStateSpeaking);
 assert(app.visited[1]==kDeviceStateListening);
 // An interrupted STOP in that same window must never restart speaking.
 app.visited.clear();app.Begin();app.Packet();interrupted_stop=true;app.Stop();
 interrupted_stop=false;app.Packet();app.RunJobs();
 assert(app.audio_service_.queue.empty() && app.visited.empty());
 app.Begin();app.Packet();app.AbortSpeaking(kAbortReasonNone);app.Packet();
 app.RunJobs();
 assert(app.audio_service_.queue.empty());
 assert(app.GetDeviceState()==kDeviceStateListening);
 app.Begin();app.RunJobs();app.Packet();
 assert(app.audio_service_.queue.size()==1);
 // A main-task abort during transport reset must win over deferred START.
 app.visited.clear();
 app.audio_service_.during_reset=[&app](){app.AbortSpeaking(kAbortReasonNone);};
 app.Begin();app.Packet();app.RunJobs();
 assert(app.audio_service_.queue.empty() && app.visited.empty());
 app.Begin();app.RunJobs();app.Packet();
 assert(app.audio_service_.queue.size()==1);
 // RX START may win after the listening guard but before EnableVoiceProcessing.
 app.receiving_tts_=false;app.aborted_=true;app.state_=kDeviceStateListening;
 const int before=app.audio_service_.resets;
 app.transport.during_listen=[&]{app.Begin();app.Packet();};
 app.StartListeningAudio();app.transport.during_listen={};
 assert(app.audio_service_.resets==before+1 && app.audio_service_.queue.size()==1);
 app.RunJobs();assert(app.GetDeviceState()==kDeviceStateSpeaking);
 // A deferred old Listening transition must not even send a new listen command.
 app.state_=kDeviceStateListening;const int listens=app.transport.listens;
 app.StartListeningAudio();assert(app.transport.listens==listens && app.audio_service_.queue.size()==1);
 ++app.protocol_generation_;app.Packet();
 assert(app.audio_service_.queue.size()==1);
}
'''
        for token,value in [('ABORTED_DECLARATION',aborted),('RECEIVING_DECLARATION',receiving),('SPEAKING_BODY',speaking),
                            ('RECEIVE_BODY',receive),('START_BODY',start),('STOP_BODY',stop),('ABORT_BODY',abort),('LISTEN_BODY',listen)]:
            stubs=stubs.replace(token,value)
        path=folder/'tts_prebuffer.cpp';path.write_text(stubs,'utf8')
        cls.exe=folder/('tts_prebuffer.exe' if os.name=='nt' else 'tts_prebuffer')
        built=subprocess.run([*compiler,'-std=c++17','-I'+str(ROOT/'main/protocols'),str(path),'-o',str(cls.exe)],capture_output=True,text=True)
        if built.returncode:raise AssertionError(built.stderr)

    def test_early_frames_survive_deferred_ui_and_abort_does_not_reopen_playback(self):
        result=subprocess.run([str(self.exe)],capture_output=True,text=True)
        self.assertEqual(result.returncode,0,result.stderr)
