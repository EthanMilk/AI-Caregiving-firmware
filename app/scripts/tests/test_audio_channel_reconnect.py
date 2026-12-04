"""Late close notifications must not idle a newly opened audio channel."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT=Path(__file__).resolve().parents[2]


class AudioChannelReconnectTests(unittest.TestCase):
    def test_scheduled_close_keeps_reopened_channels_and_closes_genuinely_offline_ones(self):
        compiler=shlex.split(os.environ.get('CXX','c++'))
        if not compiler or not shutil.which(compiler[0]):self.skipTest('requires C++17')
        actual=definition((ROOT/'main/application.cc').read_text(encoding='utf-8'),
                          'protocol_->OnAudioChannelClosed(')+');'
        with tempfile.TemporaryDirectory() as folder:
            source=Path(folder)/'close.cc'
            source.write_text(r'''
#include <cassert>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <cstdint>
#include <vector>
#undef assert
#define assert(value) do{if(!(value))std::exit(1);}while(0)
enum class PowerSaveLevel{LOW_POWER};
enum State{kDeviceStateIdle};
struct Display{int clears=0,stopped=0;void SetChatMessage(const char*,const char*){++clears;}void StopLearningAudio(){++stopped;}};
struct Camera{int stopped=0;void StopPreview(){++stopped;}};
struct Board{
    Display display;Camera camera;int low=0;bool has_camera=true;
    static Board&GetInstance(){static Board board;return board;}
    Display*GetDisplay(){return &display;}void SetPowerSaveLevel(PowerSaveLevel){++low;}
    Camera*GetCamera(){return has_camera?&camera:nullptr;}
};
struct Protocol{
    bool opened=false;std::function<void()>closed;
    bool IsAudioChannelOpened(){return opened;}
    void OnAudioChannelClosed(std::function<void()>callback){closed=callback;}
};
class App{
public:
    Protocol*protocol_;std::vector<std::function<void()>>work;int idled=0;
    std::atomic<uint64_t> protocol_generation_{0};int ended_reminders=0;
    std::atomic<bool> receiving_tts_{true},aborted_{false};
    struct Fence {int resets=0;void Reset(){++resets;}}audio_stop_fence_;
    struct Audio {int resets=0;void ResetDecoder(){++resets;}}audio_service_;
    std::mutex learning_audio_mutex_;uint32_t incoming_learning_audio_id_=7,incoming_learning_audio_ms_=90;
    uint32_t reading_first_id_=7,reading_last_id_=8,reading_finish_id_=9;
    void EndStandbyReminder(bool,bool){++ended_reminders;}
    void Schedule(std::function<void()>f){work.push_back(f);}
    void SetDeviceState(State){++idled;}
    void Install(){auto&board=Board::GetInstance();const auto protocol_generation=protocol_generation_.load();
'''+actual+r'''
    }
    void Drain(){for(auto&f:work)f();work.clear();}
};
int main(){
    Protocol protocol;App app;app.protocol_=&protocol;app.Install();
    protocol.closed();protocol.opened=true;app.Drain();
    assert(app.idled==0 && Board::GetInstance().display.clears==0 && Board::GetInstance().low==0);
    assert(app.incoming_learning_audio_id_==7&&app.incoming_learning_audio_ms_==90&&Board::GetInstance().display.stopped==0);
    assert(app.receiving_tts_&&!app.aborted_);
    assert(Board::GetInstance().camera.stopped==0);
    auto old_closed=protocol.closed;
    protocol.opened=false;old_closed();++app.protocol_generation_;app.Install();app.Drain();
    old_closed();app.Drain();
    assert(app.idled==0&&app.ended_reminders==0&&app.incoming_learning_audio_id_==7);
    assert(app.reading_first_id_==7&&app.reading_last_id_==8&&app.reading_finish_id_==9);
    assert(app.receiving_tts_&&!app.aborted_);
    protocol.opened=false;protocol.closed();app.Drain();
    assert(app.idled==1 && Board::GetInstance().display.clears==1 && Board::GetInstance().low==1);
    assert(app.incoming_learning_audio_id_==0&&app.incoming_learning_audio_ms_==0&&Board::GetInstance().display.stopped==1);
    assert(app.ended_reminders==1&&app.reading_first_id_==0&&app.reading_last_id_==0&&app.reading_finish_id_==0);
    assert(!app.receiving_tts_&&app.aborted_);
    assert(Board::GetInstance().camera.stopped==1);
    Board::GetInstance().has_camera=false;protocol.closed();app.Drain();
    assert(app.idled==2&&Board::GetInstance().camera.stopped==1);
}
''',encoding='utf-8')
            binary=Path(folder)/('close.exe' if os.name=='nt' else 'close')
            compiled=subprocess.run(compiler+['-std=c++17',str(source),'-o',str(binary)],capture_output=True,text=True,timeout=300)
            self.assertEqual(compiled.returncode,0,compiled.stdout+compiled.stderr)
            run=subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(run.returncode,0,run.stdout+run.stderr)
