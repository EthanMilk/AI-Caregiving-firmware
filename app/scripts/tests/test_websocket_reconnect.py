"""Exercise actual channel lifecycle methods with delayed/failed transports."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class WebsocketReconnectTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler=shlex.split(os.environ.get('CXX','c++'))
        if not compiler or not shutil.which(compiler[0]):raise unittest.SkipTest('requires C++17 and cJSON')
        cls.tmp=tempfile.TemporaryDirectory();cls.addClassCleanup(cls.tmp.cleanup)
        folder=Path(cls.tmp.name)
        code=(ROOT/'main/protocols/websocket_protocol.cc').read_text(encoding='utf-8')
        methods='\n'.join(definition(code,s) for s in ['WebsocketProtocol::WebsocketProtocol(std::string auth_ota_url)',
            'WebsocketProtocol::~WebsocketProtocol()', 'bool WebsocketProtocol::SendText(',
            'bool WebsocketProtocol::IsAudioChannelOpened() const', 'void WebsocketProtocol::CloseAudioChannel(',
            'bool WebsocketProtocol::OpenAudioChannel()', 'void WebsocketProtocol::ParseServerHello('])
        shared=(ROOT/'main/protocols/protocol.cc').read_text(encoding='utf-8')
        methods += '\n' + definition(shared, 'void Protocol::ConfigureAudioContinuity(').replace(
            'Protocol::ConfigureAudioContinuity', 'WebsocketProtocol::ConfigureAudioContinuity')
        stubs=r'''
#include <cjson/cJSON.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>
#include "main/protocols/websocket_audio.h"
#include "main/protocols/audio_capture_continuity.h"
#include "main/protocols/ota_url.h"
#define CONFIG_OTA_URL "http://test/ota/"
#undef assert
#define assert(value) do { if(!(value)){std::cerr<<"check failed: "<<#value<<"\n";std::exit(1);} } while(0)
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT 1
#define WEBSOCKET_PROTOCOL_DISCONNECTED_EVENT 2
#define pdTRUE true
#define pdFALSE false
#define pdMS_TO_TICKS(v) (v)
using EventBits_t=unsigned;
struct Events{unsigned bits=0;bool alive=true;};
using EventGroupHandle_t=Events*;
std::vector<std::unique_ptr<Events>> events;
Events* xEventGroupCreate(){events.emplace_back(new Events);return events.back().get();}
void vEventGroupDelete(Events* e){e->alive=false;}
unsigned xEventGroupSetBits(Events*e,unsigned bits){assert(e->alive);return e->bits|=bits;}
unsigned xEventGroupClearBits(Events*e,unsigned bits){assert(e->alive);auto old=e->bits;e->bits&=~bits;return old;}
unsigned xEventGroupWaitBits(Events*e,unsigned mask,bool clear,bool,int){assert(e->alive);unsigned v=e->bits&mask;if(clear)e->bits&=~mask;return v;}
bool destructor_data=false;
struct Result{operator bool()const{return true;}struct Error{std::string ToString()const{return "error";}};Error error()const{return {};}};
struct WebSocket {
    inline static int live=0;
    WebSocket(){++live;}
    bool connected=true,hello=true,disconnect_after_hello=false;std::string session="fresh",hello_body;
    std::function<void(const char*,size_t,bool)> data;
    std::function<void()> disconnected;
    ~WebSocket(){--live;if(destructor_data && data)emit("{\"type\":\"hello\",\"transport\":\"websocket\",\"session_id\":\"late\"}");if(connected && disconnected)disconnected();}
    void emit(const std::string&v){data(v.data(),v.size(),false);}
    void SetHeader(const char*,const char*){}
    bool IsConnected()const{return connected;}
    bool Send(const std::string&){return true;}
    bool SendPong(const void*,size_t){return true;}
    void OnData(std::function<void(const char*,size_t,bool)> f){data=f;}
    void OnPing(std::function<void(const char*,size_t)>){ }
    void OnDisconnected(std::function<void()> f){disconnected=f;}
    Result Connect(const char*){if(hello)emit(hello_body.empty()?"{\"type\":\"hello\",\"transport\":\"websocket\",\"session_id\":\""+session+"\"}":hello_body);if(disconnect_after_hello){connected=false;disconnected();}return {};}
};
struct Network{std::shared_ptr<WebSocket> next;std::shared_ptr<WebSocket> CreateWebSocket(int){auto v=next;next.reset();return v;}};
struct Board{Network network;static Board&GetInstance(){static Board b;return b;}Network*GetNetwork(){return &network;}std::string GetUuid(){return "client";}};
struct Settings{Settings(const char*,bool){}std::string GetString(const char*key){return std::string(key)=="url"?"ws://test":"";}int GetInt(const char*){return 1;}};
namespace SystemInfo{std::string GetMacAddress(){return "00:11:22:33:44:55";}}
namespace DeviceAuth{
std::string RecoveryOtaUrl(const std::string&){return {};}
bool Prepare(const char*,const std::string&,std::string&,std::string&,const std::string&){return true;}
}
namespace Lang{namespace Strings{const char*SERVER_ERROR="error";const char*SERVER_NOT_CONNECTED="offline";const char*SERVER_TIMEOUT="timeout";}}
struct Application{static Application&GetInstance(){static Application a;return a;}void Schedule(std::function<void()> f){f();}};
struct AudioStreamPacket{int sample_rate=0,frame_duration=0;uint32_t timestamp=0;std::vector<uint8_t>payload;};
struct BinaryProtocol2{uint16_t version,type;uint32_t reserved,timestamp,payload_size;uint8_t payload[1];};
struct BinaryProtocol3{uint8_t type,reserved;uint16_t payload_size;uint8_t payload[1];};
uint16_t ntohs(uint16_t v){return (v>>8)|(v<<8);}uint32_t ntohl(uint32_t v){return __builtin_bswap32(v);}
class WebsocketProtocol{
public:
    enum class ChannelState{kClosed,kConnecting,kOpen};
    WebsocketProtocol(std::string auth_ota_url={});~WebsocketProtocol();bool OpenAudioChannel();void CloseAudioChannel(bool=true);
    bool IsAudioChannelOpened()const;bool SendText(const std::string&);void ParseServerHello(const cJSON*);
    void ConfigureAudioContinuity(const cJSON*);AudioCaptureContinuity capture_continuity_;
    std::string GetHelloMessage(){return "{}";}bool IsTimeout()const{return false;}
    void SetError(const std::string&,const std::string&=""){error_occurred_=true;}
    EventGroupHandle_t event_group_handle_;std::shared_ptr<WebSocket>websocket_;
    int version_=1,server_sample_rate_=24000,server_frame_duration_=60;bool error_occurred_=false;
    std::string session_id_,auth_ota_url_;std::chrono::steady_clock::time_point last_incoming_time_;
    std::atomic<uint32_t>connection_generation_{0};std::atomic<ChannelState>channel_state_{ChannelState::kClosed};
    std::function<void()>on_audio_channel_closed_,on_audio_channel_opened_;
    std::function<void(const cJSON*)>on_incoming_json_;
    std::function<void(std::unique_ptr<AudioStreamPacket>)>on_incoming_audio_;
};
'''
        # Separate '& =' to avoid the &= token in a defaulted reference parameter.
        stubs=stubs.replace('std::string&=""','std::string& = ""')
        driver=r'''
size_t json_blocks=0;
void* tracked_json_malloc(size_t size){void* value=std::malloc(size);if(value)++json_blocks;return value;}
void tracked_json_free(void* value){if(value){assert(json_blocks>0);--json_blocks;}std::free(value);}
int main(int argc,char**argv){
    assert(argc==2);const std::string test=argv[1];
    if(test=="destruction"){
        destructor_data=true;{WebsocketProtocol p;Board::GetInstance().network.next=std::make_shared<WebSocket>();assert(p.OpenAudioChannel());}return 0;
    }
    WebsocketProtocol p;int opened=0,closed=0;p.on_audio_channel_opened_=[&]{++opened;};p.on_audio_channel_closed_=[&]{++closed;};
    if(test=="continuity"){
        auto ws=std::make_shared<WebSocket>();
        ws->hello_body=R"({"type":"hello","transport":"websocket","session_id":"one","features":{"audio_continuity":true}})";
        Board::GetInstance().network.next=ws;assert(p.OpenAudioChannel());
        assert(p.capture_continuity_.Inspect(4,1)==AudioCaptureContinuity::Decision::kNotifyGap);
        p.CloseAudioChannel();Board::GetInstance().network.next=std::make_shared<WebSocket>();
        assert(p.OpenAudioChannel());
        assert(p.capture_continuity_.Inspect(4,1)==AudioCaptureContinuity::Decision::kSend);return 0;
    }
    if(test=="stale_hello"){
        p.event_group_handle_->bits=1;auto ws=std::make_shared<WebSocket>();ws->hello=false;Board::GetInstance().network.next=ws;
        assert(!p.OpenAudioChannel() && opened==0);return 0;
    }
    if(test=="disconnect_hello"){
        auto ws=std::make_shared<WebSocket>();ws->disconnect_after_hello=true;Board::GetInstance().network.next=ws;
        assert(!p.OpenAudioChannel() && opened==0);return 0;
    }
    if(test=="invalid_audio_hello"){
        auto ws=std::make_shared<WebSocket>();ws->hello_body="{\"type\":\"hello\",\"transport\":\"websocket\",\"audio_params\":{\"sample_rate\":999999,\"frame_duration\":99999}}";
        Board::GetInstance().network.next=ws;assert(!p.OpenAudioChannel() && opened==0);return 0;
    }
    if(test=="binary_valid"||test=="binary_invalid"){
        auto ws=std::make_shared<WebSocket>();Board::GetInstance().network.next=ws;assert(p.OpenAudioChannel());p.version_=2;
        std::vector<uint8_t> bytes{0,2,0,0,0,0,0,0,1,2,3,4,0,0,0,5,11,12,13,14,15};const auto original=bytes;int packets=0;
        p.on_incoming_audio_=[&](std::unique_ptr<AudioStreamPacket> packet){++packets;assert(packet->timestamp==0x01020304 && packet->payload==std::vector<uint8_t>({11,12,13,14,15}));};
        ws->data(reinterpret_cast<const char*>(bytes.data()),test=="binary_valid"?21:17,true);
        assert(packets==(test=="binary_valid"?1:0) && bytes==original);return 0;
    }
    if(test=="raw_and_v3"){
        auto ws=std::make_shared<WebSocket>();Board::GetInstance().network.next=ws;assert(p.OpenAudioChannel());int packets=0;
        p.on_incoming_audio_=[&](std::unique_ptr<AudioStreamPacket> packet){++packets;assert(packet->timestamp==0 && packet->payload==std::vector<uint8_t>({11,12,13}));};
        const char raw[]={11,12,13};ws->data(raw,3,true);assert(packets==1);
        p.version_=3;char bytes[]={0,0,0,3,11,12,13};
        ws->data(bytes,6,true);assert(packets==1);
        bytes[0]=1;ws->data(bytes,7,true);assert(packets==1);
        bytes[0]=0;ws->data(bytes,7,true);assert(packets==2);
        assert(bytes[2]==0 && bytes[3]==3);return 0;
    }
    if(test=="reconnect"){
        auto old=std::make_shared<WebSocket>();old->session="old";Board::GetInstance().network.next=old;assert(p.OpenAudioChannel());
        auto next=std::make_shared<WebSocket>();next->session="new";Board::GetInstance().network.next=next;assert(p.OpenAudioChannel());
        old->emit("{\"type\":\"hello\",\"transport\":\"websocket\",\"session_id\":\"late-old\"}");old->disconnected();
        assert(p.session_id_=="new" && p.IsAudioChannelOpened() && closed==0);
        p.CloseAudioChannel();p.CloseAudioChannel();assert(closed==1);return 0;
    }
    if(test=="cycles" || test=="stress_cycles"){
        const char* configured=std::getenv("XIAOZHI_FIRMWARE_STRESS_CYCLES");
        const int cycles=test=="cycles"?100:(configured?std::atoi(configured):0);
        assert(cycles>0 && cycles<=1000000);
        cJSON_Hooks hooks{tracked_json_malloc,tracked_json_free};cJSON_InitHooks(&hooks);
        for(int i=0;i<cycles;++i){
            Board::GetInstance().network.next=std::make_shared<WebSocket>();
            assert(p.OpenAudioChannel());p.CloseAudioChannel();
            assert(!p.IsAudioChannelOpened());
            assert(WebSocket::live==0 && json_blocks==0);
        }
        cJSON_InitHooks(nullptr);
        assert(opened==cycles && closed==cycles);return 0;
    }
    return 2;
}
'''
        source=folder/'ws.cc';source.write_text(stubs+methods+driver,encoding='utf-8')
        cls.binary=folder/('ws.exe' if os.name=='nt' else 'ws')
        result=subprocess.run(compiler+['-std=c++20','-pthread','-I',str(ROOT),str(source),'-lcjson','-o',str(cls.binary)],capture_output=True,text=True,timeout=300)
        if result.returncode:raise AssertionError(result.stdout+result.stderr)

    def check(self,case):
        result=subprocess.run([str(self.binary),case],capture_output=True,text=True,timeout=60 if case=='stress_cycles' else 10)
        self.assertEqual(result.returncode,0,result.stdout+result.stderr)
    def test_old_hello_event_cannot_complete_a_new_connection(self):self.check('stale_hello')
    def test_capture_continuity_is_negotiated_and_reset_when_reconnecting_to_legacy_server(self):self.check('continuity')
    def test_disconnect_at_hello_cannot_announce_an_open_channel(self):self.check('disconnect_hello')
    def test_old_transport_callbacks_cannot_overwrite_a_reconnected_session(self):self.check('reconnect')
    def test_transport_callbacks_finish_before_event_group_is_destroyed(self):self.check('destruction')
    def test_100_reconnect_close_cycles_have_one_close_per_open(self):self.check('cycles')
    @unittest.skipUnless(os.getenv('XIAOZHI_FIRMWARE_STRESS_CYCLES'), 'opt-in firmware lifecycle stress')
    def test_extended_cycles_release_every_transport_and_json_allocation(self):self.check('stress_cycles')
    def test_invalid_audio_parameters_cannot_complete_hello(self):self.check('invalid_audio_hello')
    def test_valid_binary_audio_does_not_mutate_the_transport_buffer(self):self.check('binary_valid')
    def test_declared_audio_length_cannot_read_beyond_the_received_frame(self):self.check('binary_invalid')
    def test_raw_and_v3_audio_keep_their_wire_format_and_reject_incomplete_frames(self):self.check('raw_and_v3')
