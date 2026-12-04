"""Run the actual output/reset methods across cancellation and DMA-write boundaries."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class AudioOutputGenerationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]):
            raise unittest.SkipTest('requires a host C++17 compiler')
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        folder = Path(cls.tmp.name)
        code = (ROOT / 'main/audio/audio_service.cc').read_text(encoding='utf-8')
        actual = '\n'.join(definition(code, signature) for signature in [
            'void AudioService::AudioOutputTask()', 'void AudioService::ResetDecoder()',
            'bool AudioService::IsPlaybackDrainedLocked() const',
            'bool AudioService::MarkPlaybackDrainedLocked()', 'AudioPlaybackStatus AudioService::GetPlaybackStatus()',
            'bool AudioService::PrimeLocalReply(', 'bool AudioService::PlayPrimedLocalReply(',
            'LocalReplyTiming AudioService::GetLocalReplyTiming()', 'bool AudioService::PushPacketToDecodeQueue('])
        stubs = r'''
#include <atomic>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <memory>
#include <string>
#include <vector>
#define ESP_LOGW(...) ((void)0)
#define CONFIG_USE_SERVER_AEC 1
#define AUDIO_POWER_CHECK_INTERVAL_MS 1000
void esp_timer_stop(int) {}
void esp_timer_start_periodic(int,int) {}
void esp_opus_dec_reset(void*) {}
int64_t esp_timer_get_time(){static int64_t tick=1000;return ++tick;}
struct Codec {
    bool enabled=false;int writes=0;
    std::function<void()> on_enable,on_write;
    int output_sample_rate()const{return 16000;}
    bool output_enabled()const{return enabled;}
    void EnableOutput(bool value){enabled=value;if(on_enable)on_enable();}
    void OutputData(std::vector<int16_t>&){++writes;if(on_write)on_write();}
};
struct Task { int type=0;std::vector<int16_t> pcm=std::vector<int16_t>(960,123);uint32_t timestamp=7,playback_id=8,media_position_ms=60,local_reply_token=0; };
using AudioTask=Task;
constexpr int kAudioTaskTypeDecodeToPlaybackQueue=1,MAX_DECODE_PACKETS_IN_QUEUE=3;
struct AudioStreamPacket {};
struct AudioPlaybackStatus {uint32_t generation;bool queues_cleared,decode_in_flight,output_in_flight,audio_idle;};
struct LocalReplyTiming {uint32_t token=0,playback_generation=0;int64_t queued_us=0,first_write_started_us=0;};
struct Timestamps:std::deque<uint32_t>{bool full()const{return size()==8;}};
class AudioService {
public:
    void AudioOutputTask();void ResetDecoder();AudioPlaybackStatus GetPlaybackStatus();
    bool PrimeLocalReply(const std::string&,const std::string&,int,const int16_t*,size_t);
    bool PlayPrimedLocalReply(const std::string&,const std::string&,uint32_t);LocalReplyTiming GetLocalReplyTiming();
    bool IsPlaybackDrainedLocked()const;bool MarkPlaybackDrainedLocked();
    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket>,bool,uint32_t);
    std::mutex audio_queue_mutex_,decoder_mutex_,local_reply_mutex_;
    std::string local_reply_id_,local_reply_approval_;std::vector<int16_t> local_reply_pcm_;
    int local_reply_sample_rate_=0;LocalReplyTiming local_reply_timing_;bool decoder_reset_pending_=false;std::condition_variable audio_queue_cv_;
    std::atomic<bool> service_stopped_{false};
    std::deque<Task> audio_playback_queue_;
    std::deque<std::unique_ptr<AudioStreamPacket>> audio_decode_queue_;std::deque<int> audio_testing_queue_;
    bool decode_in_flight_=false,output_in_flight_=false,playback_drained_notified_=false;
    uint32_t playback_generation_=0;void* opus_decoder_=nullptr;
    Timestamps timestamp_queue_;Codec* codec_=nullptr;int audio_power_timer_=0;
    std::chrono::steady_clock::time_point last_output_time_;
    struct {unsigned playback_count=0;}debug_statistics_;
    struct {std::function<void()> on_playback_drained;std::function<void(uint32_t,uint32_t)> on_playback_progress;}callbacks_;
};
'''
        driver = r'''
int main(int argc,char**argv){
    assert(argc==2);std::string scenario=argv[1];
    AudioService audio;Codec codec;audio.codec_=&codec;int progress=0,drained=0;
    audio.callbacks_.on_playback_drained=[&]{++drained;audio.service_stopped_=true;};
    audio.callbacks_.on_playback_progress=[&](uint32_t,uint32_t){++progress;};
    if(scenario=="stale_admission"){
        audio.callbacks_.on_playback_drained={};
        auto generation=audio.GetPlaybackStatus().generation;audio.ResetDecoder();
        assert(!audio.PushPacketToDecodeQueue(std::make_unique<AudioStreamPacket>(),false,generation));
        assert(audio.audio_decode_queue_.empty());
        assert(audio.PushPacketToDecodeQueue(std::make_unique<AudioStreamPacket>(),false,audio.GetPlaybackStatus().generation));
        return 0;
    }
    if(scenario=="local_cache"){
        int16_t pcm[480]={};const std::string approval(64,'a');
        assert(!audio.PlayPrimedLocalReply("sum_one_one",approval,1));
        assert(!audio.PrimeLocalReply("sum_one_one",approval,8000,pcm,480));
        assert(audio.PrimeLocalReply("sum_one_one",approval,16000,pcm,480));
        assert(!audio.PlayPrimedLocalReply("sum_one_one",std::string(64,'b'),1));
        assert(!audio.PlayPrimedLocalReply("sum_one_one",approval,0));
        assert(audio.PlayPrimedLocalReply("sum_one_one",approval,7));
        assert(!audio.PlayPrimedLocalReply("sum_one_one",approval,8));
        audio.AudioOutputTask();auto timing=audio.GetLocalReplyTiming();
        assert(codec.writes==3&&timing.token==7&&timing.first_write_started_us>=timing.queued_us);
        return 0;
    }
    audio.audio_playback_queue_.push_back(Task{});
    if(scenario=="cancel_enable")codec.on_enable=[&]{audio.ResetDecoder();};
    else if(scenario=="cancel_write")codec.on_write=[&]{audio.ResetDecoder();};
    else if(scenario=="cancel_second_slice")codec.on_write=[&]{if(codec.writes==2)audio.ResetDecoder();};
    else if(scenario!="normal")return 2;
    audio.AudioOutputTask();
    assert(drained==1 && !audio.output_in_flight_);
    if(scenario=="normal")assert(codec.writes==6 && progress==1 && audio.timestamp_queue_.size()==1);
    else {
        assert(codec.writes==(scenario=="cancel_enable"?0:scenario=="cancel_second_slice"?2:1));
        assert(audio.decoder_reset_pending_);
        assert(progress==0 && audio.timestamp_queue_.empty());
    }
}
'''
        source=folder/'output.cc';source.write_text(stubs+actual+driver,encoding='utf-8')
        cls.binary=folder/('output.exe' if os.name=='nt' else 'output')
        result=subprocess.run(compiler+['-std=c++17','-pthread',str(source),'-o',str(cls.binary)],
                              capture_output=True,text=True,timeout=300)
        if result.returncode:raise AssertionError(result.stdout+result.stderr)

    def check(self, scenario):
        result=subprocess.run([str(self.binary),scenario],capture_output=True,text=True,timeout=10)
        self.assertEqual(result.returncode,0,result.stdout+result.stderr)

    def test_reset_while_enabling_output_discards_the_old_pcm(self):self.check('cancel_enable')
    def test_reset_during_write_cannot_restore_old_aec_timestamps_or_progress(self):self.check('cancel_write')
    def test_normal_output_keeps_timestamps_progress_and_drain(self):self.check('normal')
    def test_cancellation_stops_appending_the_remaining_ten_ms_slices(self):self.check('cancel_second_slice')
    def test_predecoded_cache_rejects_wrong_approval_rate_and_busy_playback(self):self.check('local_cache')

    def test_packet_captured_before_stop_cannot_enter_new_decode_generation(self):self.check('stale_admission')
