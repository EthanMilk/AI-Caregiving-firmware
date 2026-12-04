"""Run actual ES8389 control methods against swallowed I/O errors and idle events."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class Es8389ControlTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        component = ROOT / "managed_components/espressif__esp_codec_dev"
        if not compiler or not shutil.which(compiler[0]):
            raise unittest.SkipTest("requires a host C++17 compiler")
        if not (component / "esp_codec_dev.c").exists():
            raise unittest.SkipTest("requires the resolved esp_codec_dev component")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        folder = Path(cls.tmp.name)
        (folder / "esp_err.h").write_text(r'''
#pragma once
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_TIMEOUT 0x107
''', encoding="utf-8")
        wrapper = (ROOT / "main/audio/codecs/es8389_audio_codec.cc").read_text(encoding="utf-8")
        header = (ROOT / "main/audio/codecs/es8389_audio_codec.h").read_text(encoding="utf-8")
        service = (ROOT / "main/audio/audio_service.cc").read_text(encoding="utf-8")
        vendor = (component / "esp_codec_dev.c").read_text(encoding="utf-8")
        platform = r'''
#include <cassert>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include "checked_codec_io.h"
#include "audio_codec_if.h"
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_ERROR_CHECK(expr) do { int value=(expr); if(value!=0) throw value; } while(0)
constexpr int GPIO_NUM_NC=-1;
int pa=0, output_opens=0, saved_volumes=0, stop_requests=0;
int fail_format=0,fail_enable=0,fail_register=0,fail_gain=0,fail_pcm=0;
bool tx=true,rx=false;
uint8_t registers[256]={};
CheckedCodecIo* checked=nullptr;
int gpio_set_level(int pin,int level){assert(pin==2);pa=level;return 0;}
using esp_codec_dev_handle_t=void*;
struct Volume { void (*open)(Volume*,esp_codec_dev_sample_info_t*,int); };
struct codec_dev_t {
    bool input_opened=false,output_opened=false;
    esp_codec_dev_type_t dev_caps;
    const audio_codec_if_t* codec_if;
    const audio_codec_data_if_t* data_if;
    Volume* sw_vol=nullptr;bool sw_vol_alloced=false;
};
constexpr int VOL_TRANSITION_TIME=0;
bool _verify_drv_ready(codec_dev_t*,bool){return true;}
Volume* audio_codec_new_sw_vol(){return nullptr;}
void _update_codec_setting(codec_dev_t* dev){
    if(dev->output_opened) dev->codec_if->set_vol(dev->codec_if,0);
}
'''
        platform += definition(vendor, "int esp_codec_dev_open(")
        platform += r'''
int esp_codec_dev_close(void* h){
    auto* dev=static_cast<codec_dev_t*>(h);
    dev->data_if->enable(dev->data_if,dev->dev_caps,false);
    dev->input_opened=dev->output_opened=false;return 0;
}
int esp_codec_dev_set_in_gain(void* h,float gain){
    auto* dev=static_cast<codec_dev_t*>(h);
    return dev->codec_if->set_mic_gain(dev->codec_if,gain);
}
int esp_codec_dev_set_out_vol(void* h,int volume){
    auto* dev=static_cast<codec_dev_t*>(h);
    dev->codec_if->set_vol(dev->codec_if,volume);return 0;
}
int esp_codec_dev_set_out_mute(void* h,bool mute){
    auto* dev=static_cast<codec_dev_t*>(h);
    return dev->codec_if->mute(dev->codec_if,mute);
}
int esp_codec_dev_read_reg(void*,int reg,int* value){
    *value=0;return checked->control()->read_reg(checked->control(),reg,1,value,1);
}
int esp_codec_dev_write_reg(void*,int reg,int value){
    return checked->control()->write_reg(checked->control(),reg,1,&value,1);
}
class AudioCodec {
public:
    float input_gain_=40;
    bool input_enabled_=false,output_enabled_=false;
    virtual ~AudioCodec()=default;
    virtual void EnableInput(bool value){input_enabled_=value;}
    virtual void EnableOutput(bool value){output_enabled_=value;}
    void SetOutputVolume(int){++saved_volumes;}
    virtual void SetInputGain(float gain){input_gain_=gain;}
    bool input_enabled()const{return input_enabled_;}
    bool output_enabled()const{return output_enabled_;}
    bool duplex()const{return true;}
    virtual bool keeps_output_clock_when_disabled()const{return false;}
};
class Es8389AudioCodec:public AudioCodec {
public:
    std::mutex data_if_mutex_;
    std::unique_ptr<CheckedCodecIo> checked_io_;
    int input_channels_=1,output_channels_=2,input_sample_rate_=16000,output_sample_rate_=16000;
    int pa_pin_=2,output_volume_=70;
    bool output_device_opened_=false;
    void *input_dev_=nullptr,*output_dev_=nullptr;
    void CheckOperation(int,const char*);void SetDacMute(bool);void SetInputSingleEnded(bool);void SetInputDigitalGain(int);
    void SelectInputMicrophone(int);
    void EnableInput(bool) override;void EnableOutput(bool) override;
    void SetOutputVolume(int);
    void SetInputGain(float) override;
'''
        platform += definition(header, "bool keeps_output_clock_when_disabled()") + "\n};\n"
        platform += r'''
constexpr int AUDIO_POWER_TIMEOUT_MS=15000,AS_EVENT_AUDIO_INPUT_STOP_REQUEST=1;
void xEventGroupSetBits(int,int){++stop_requests;}void esp_timer_stop(int){}
class AudioService {
public:
    AudioCodec* codec_=nullptr;
    std::mutex audio_queue_mutex_;
    bool drained=true;
    std::chrono::steady_clock::time_point last_input_time_,last_output_time_;
    int event_group_=0,audio_power_timer_=0;
    bool IsPlaybackDrainedLocked()const{return drained;}
    void CheckAndUpdateAudioPowerState();
};
audio_codec_ctrl_if_t raw_ctrl{};
audio_codec_data_if_t raw_data{};
audio_codec_if_t raw_codec{};
int write_register(int result=0){
    uint8_t value=0;
    if(result) return result;
    return checked->control()->write_reg(checked->control(),4,1,&value,1);
}
struct Fixture {
    Es8389AudioCodec codec;
    codec_dev_t input{},output{};
    Fixture(){
        raw_ctrl.open=[](const audio_codec_ctrl_if_t* h,void*,int){assert(h==&raw_ctrl);return 0;};
        raw_ctrl.is_open=[](const audio_codec_ctrl_if_t* h){assert(h==&raw_ctrl);return true;};
        raw_ctrl.read_reg=[](const audio_codec_ctrl_if_t* h,int reg,int,void* value,int){assert(h==&raw_ctrl);if(!fail_register)*static_cast<uint8_t*>(value)=registers[reg];return fail_register;};
        raw_ctrl.write_reg=[](const audio_codec_ctrl_if_t* h,int reg,int,void* value,int){assert(h==&raw_ctrl);if(!fail_register)registers[reg]=*static_cast<uint8_t*>(value);return fail_register;};
        raw_ctrl.get_info=[](const audio_codec_ctrl_if_t* h,audio_codec_ctrl_info_t* info){assert(h==&raw_ctrl);info->i2c.addr=0x20;return 0;};
        raw_ctrl.close=[](const audio_codec_ctrl_if_t* h){assert(h==&raw_ctrl);return 0;};
        raw_data.open=[](const audio_codec_data_if_t* h,void*,int){assert(h==&raw_data);return 0;};
        raw_data.is_open=[](const audio_codec_data_if_t* h){assert(h==&raw_data);return true;};
        raw_data.set_fmt=[](const audio_codec_data_if_t* h,esp_codec_dev_type_t,esp_codec_dev_sample_info_t*){assert(h==&raw_data);return fail_format;};
        raw_data.enable=[](const audio_codec_data_if_t* h,esp_codec_dev_type_t type,bool on){
            assert(h==&raw_data);if(fail_enable)return fail_enable;
            if(type==ESP_CODEC_DEV_TYPE_IN)rx=on;else tx=on;return 0;};
        raw_data.read=[](const audio_codec_data_if_t* h,uint8_t*,int){assert(h==&raw_data);return fail_pcm;};
        raw_data.write=[](const audio_codec_data_if_t* h,uint8_t*,int){assert(h==&raw_data);return fail_pcm;};
        raw_data.close=[](const audio_codec_data_if_t* h){assert(h==&raw_data);return 0;};
        codec.checked_io_=std::make_unique<CheckedCodecIo>(&raw_ctrl,&raw_data);
        checked=codec.checked_io_.get();
        registers[0x20]=registers[0x40]=0x60;
        raw_codec.set_fs=[](const audio_codec_if_t*,esp_codec_dev_sample_info_t*){write_register();return 0;};
        raw_codec.enable=[](const audio_codec_if_t*,bool){return 0;};
        raw_codec.set_vol=[](const audio_codec_if_t*,float){return write_register();};
        raw_codec.set_mic_gain=[](const audio_codec_if_t*,float gain){
            registers[0x72]=registers[0x73]=gain<21 ? 0x18 : gain<27 ? 0x1a : 0x1e;
            write_register(fail_gain);return 0;};
        raw_codec.mute=[](const audio_codec_if_t*,bool){return write_register();};
        input.dev_caps=ESP_CODEC_DEV_TYPE_IN;output.dev_caps=ESP_CODEC_DEV_TYPE_OUT;
        input.codec_if=output.codec_if=&raw_codec;
        input.data_if=output.data_if=checked->data();
        codec.input_dev_=&input;codec.output_dev_=&output;
    }
};
'''
        # Gain deliberately fails through the checked I2C layer, while its
        # public codec operation still returns success, like the real driver.
        platform = platform.replace("write_register(fail_gain);return 0;", "int old=fail_register;fail_register=fail_gain;write_register();fail_register=old;return 0;")
        actual = "\n".join(definition(wrapper, signature) for signature in (
            "void Es8389AudioCodec::SelectInputMicrophone(",
            "void Es8389AudioCodec::CheckOperation(", "void Es8389AudioCodec::SetDacMute(", "void Es8389AudioCodec::SetInputSingleEnded(", "void Es8389AudioCodec::SetInputDigitalGain(", "void Es8389AudioCodec::EnableInput(",
            "void Es8389AudioCodec::EnableOutput(", "void Es8389AudioCodec::SetOutputVolume(", "void Es8389AudioCodec::SetInputGain("))
        actual += definition(service, "void AudioService::CheckAndUpdateAudioPowerState(")
        scenarios = r'''
int main(int argc,char**argv){
    assert(argc==2);std::string scenario=argv[1];Fixture f;auto& codec=f.codec;
    if(scenario=="pa"){
        codec.EnableInput(true);assert(pa==0 && rx && !codec.output_enabled());
        codec.EnableOutput(true);assert(pa==1 && tx && rx);
        codec.EnableOutput(false);assert(pa==0 && tx && rx && !codec.output_enabled());
        assert(registers[0x20]==0x60 && registers[0x40]==0x63);
        codec.EnableInput(false);codec.EnableInput(true);assert(pa==0 && tx && rx);
        codec.EnableOutput(true);assert(pa==1 && tx && rx);
        assert(registers[0x20]==0x60 && registers[0x40]==0x60);
        codec.SetOutputVolume(50);assert(saved_volumes==1);
    } else if(scenario=="idle" || scenario=="busy"){
        codec.EnableInput(true);codec.EnableOutput(true);
        AudioService audio;audio.codec_=&codec;
        audio.last_input_time_=std::chrono::steady_clock::now();
        audio.last_output_time_=audio.last_input_time_-std::chrono::seconds(20);
        audio.drained=scenario=="idle";
        audio.CheckAndUpdateAudioPowerState();
        assert(rx && tx && pa==(scenario=="busy"?1:0));
        assert(codec.output_enabled()==(scenario=="busy"));
    } else if(scenario=="legacy"){
        struct Legacy:AudioCodec{} legacy;legacy.EnableInput(true);legacy.EnableOutput(true);
        AudioService audio;audio.codec_=&legacy;
        audio.last_input_time_=std::chrono::steady_clock::now();
        audio.last_output_time_=audio.last_input_time_-std::chrono::seconds(20);
        audio.CheckAndUpdateAudioPowerState();assert(legacy.output_enabled());
    } else if(scenario=="format" || scenario=="enable" || scenario=="register" || scenario=="gain"){
        if(scenario=="format")fail_format=41;
        if(scenario=="enable")fail_enable=42;
        if(scenario=="register")fail_register=43;
        if(scenario=="gain")fail_gain=44;
        bool rejected=false;try{codec.EnableInput(true);}catch(int){rejected=true;}
        assert(rejected && !codec.input_enabled() && pa==0);
    } else if(scenario=="volume"){
        codec.EnableOutput(true);fail_register=45;
        bool rejected=false;try{codec.SetOutputVolume(90);}catch(int){rejected=true;}
        assert(rejected && saved_volumes==0);
    } else if(scenario=="input_mode"){
        registers[0x72]=0x1e;
        codec.SetInputSingleEnded(true);assert(registers[0x72]==0x5e);
        codec.SetInputSingleEnded(false);assert(registers[0x72]==0x1e);
        assert(registers[0x20]==0x60 && registers[0x40]==0x60);
    } else if(scenario=="microphone_selector"){
        registers[0x72]=0x9e;registers[0x73]=0x6a;
        codec.SelectInputMicrophone(1);assert(registers[0x72]==0xde);
        codec.SelectInputMicrophone(2);assert(registers[0x72]==0xee);
        codec.SelectInputMicrophone(0);codec.SelectInputMicrophone(3);
        assert(registers[0x72]==0xee && registers[0x73]==0x6a);
        assert(registers[0x20]==0x60 && registers[0x40]==0x60);
    } else if(scenario=="microphone_selector_failure"){
        fail_register=49;
        bool rejected=false;try{codec.SelectInputMicrophone(2);}catch(int){rejected=true;}
        assert(rejected);
    } else if(scenario=="digital_gain"){
        for(auto [gain,expected]:{std::pair{0,0xbf},std::pair{6,0xcb},std::pair{12,0xd7},std::pair{32,0xff},std::pair{100,0xff},std::pair{-5,0xbf}}){
            codec.SetInputDigitalGain(gain);assert(registers[0x27]==expected);
        }
        assert(registers[0x20]==0x60 && registers[0x40]==0x60);
    } else if(scenario=="live_gain"){
        codec.EnableInput(true);registers[0x72]=0x5e;registers[0x73]=0x6e;
        codec.SetInputGain(24.5f);
        assert(registers[0x72]==0x5a && registers[0x73]==0x6a && codec.input_gain_==24.5f);
        codec.SetInputGain(18.5f);
        assert(registers[0x72]==0x58 && registers[0x73]==0x68 && codec.input_gain_==18.5f);
        codec.SetInputGain(NAN);assert(codec.input_gain_==18.5f && registers[0x72]==0x58);
        assert(pa==0 && rx && tx && registers[0x20]==0x60);
    } else if(scenario=="live_gain_failure"){
        codec.EnableInput(true);fail_gain=47;
        bool rejected=false;try{codec.SetInputGain(18.5f);}catch(int){rejected=true;}
        assert(rejected && codec.input_gain_==40);
    } else if(scenario=="deferred_gain"){
        fail_register=48;codec.SetInputGain(24.5f);assert(codec.input_gain_==24.5f);
        fail_register=0;codec.EnableInput(true);assert(registers[0x72]==0x1a);
    } else if(scenario=="forwarding"){
        auto* c=checked->control();auto* d=checked->data();audio_codec_ctrl_info_t info{};
        assert(c->is_open(c) && d->is_open(d));
        assert(c->open(c,nullptr,0)==0 && d->open(d,nullptr,0)==0);
        assert(c->get_info(c,&info)==0 && info.i2c.addr==0x20);
        fail_format=41;fail_enable=42;
        esp_codec_dev_sample_info_t fs{};
        d->set_fmt(d,ESP_CODEC_DEV_TYPE_IN,&fs);d->enable(d,ESP_CODEC_DEV_TYPE_IN,true);
        assert(checked->Result()==41 && checked->Result(99)==99);
        checked->Reset();fail_pcm=46;uint8_t pcm=0;
        assert(d->read(d,&pcm,1)==46 && d->write(d,&pcm,1)==46 && checked->Result()==0);
        assert(c->close(c)==0 && d->close(d)==0);
    } else return 2;
}
'''
        source = folder / "controls.cc"
        source.write_text(platform + actual + scenarios, encoding="utf-8")
        cls.binary = folder / ("controls.exe" if os.name == "nt" else "controls")
        command = compiler + ["-std=c++17", "-pthread", "-I", str(folder),
                              "-I", str(component / "include"), "-I", str(component / "interface"),
                              "-I", str(ROOT / "main/audio/codecs"), str(source), "-o", str(cls.binary)]
        result = subprocess.run(command, capture_output=True, text=True, timeout=180)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def check(self, scenario):
        result = subprocess.run([str(self.binary), scenario], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_capture_and_reopen_never_enable_pa(self): self.check("pa")
    def test_idle_mutes_pa_without_stopping_capture_or_tx(self): self.check("idle")
    def test_pending_playback_is_not_muted(self): self.check("busy")
    def test_other_duplex_codecs_retain_the_existing_clock_guard(self): self.check("legacy")
    def test_hidden_i2s_format_error_rejects_input(self): self.check("format")
    def test_hidden_i2s_enable_error_rejects_input(self): self.check("enable")
    def test_hidden_clock_register_error_rejects_input(self): self.check("register")
    def test_hidden_gain_error_rejects_input(self): self.check("gain")
    def test_failed_volume_is_not_persisted_as_success(self): self.check("volume")
    def test_interface_context_and_first_error_are_preserved(self): self.check("forwarding")
    def test_single_ended_input_mode_preserves_gain_and_other_channels(self): self.check("input_mode")
    def test_microphone_selector_preserves_gain_polarity_adc2_and_dac(self): self.check("microphone_selector")
    def test_microphone_selector_rejects_failed_io(self): self.check("microphone_selector_failure")
    def test_adc_digital_gain_is_bounded_and_read_back(self): self.check("digital_gain")
    def test_live_pga_gain_preserves_both_input_modes(self): self.check("live_gain")
    def test_failed_live_pga_does_not_update_requested_gain(self): self.check("live_gain_failure")
    def test_disabled_input_defers_pga_until_open(self): self.check("deferred_gain")
