"""Exercise actual S31 display power, camera startup and backlight retargeting."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class S31PowerStateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            raise unittest.SkipTest("requires a host C++17 compiler")
        shared = ROOT.parent / "shared/s31_display.c"
        if not shared.exists():
            raise unittest.SkipTest("requires the S31 distribution's shared display adapter")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        folder = Path(cls.tmp.name)
        display = shared.read_text(encoding="utf-8")
        board = (ROOT / "main/boards/espressif/esp-vocat-s31/esp_vocat_s31.cc").read_text(encoding="utf-8")
        backlight = (ROOT / "main/boards/common/backlight.cc").read_text(encoding="utf-8")
        platform = r'''
#include <cassert>
#include <cstdint>
#include <mutex>
#include <string>
using esp_err_t=int;using gpio_num_t=int;
constexpr int ESP_OK=0,ESP_ERR_INVALID_STATE=1,ESP_ERR_INVALID_ARG=2;
#define ESP_RETURN_ON_FALSE(cond,err,...) do{if(!(cond))return err;}while(0)
#define ESP_RETURN_ON_ERROR(expr,...) do{int result=(expr);if(result)return result;}while(0)
#define ESP_ERROR_CHECK(expr) assert((expr)==0)
#define ESP_LOGI(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
void vTaskDelay(int){}
constexpr int S31_LCD_WIDTH=360,S31_LCD_HEIGHT=360;
constexpr int S31_CODEC_POWER=17,S31_CODEC_POWER_ON=1,S31_CODEC_PA=2;
constexpr int CAMERA_POWER_GPIO=10,CAMERA_POWER_OFF_LEVEL=1,GPIO_MODE_OUTPUT=1;
constexpr int CAMERA_XCLK_GPIO=52,GPIO_MODE_INPUT_OUTPUT=2;
bool clock_output=true,clock_input=false,clock_pu=true,clock_pd=true;
int gpio_output_disable(int p){assert(p==52);clock_output=false;return 0;}
int gpio_pullup_dis(int p){assert(p==52);clock_pu=false;return 0;}
int gpio_pulldown_dis(int p){assert(p==52);clock_pd=false;return 0;}
int gpio_input_enable(int p){assert(p==52);clock_input=true;return 0;}
int levels[64]={},configured[64]={};
struct gpio_config_t{uint64_t pin_bit_mask;int mode;};
int gpio_set_level(int pin,int value){levels[pin]=value;return 0;}
int gpio_config(const gpio_config_t* cfg){
    for(int pin=0;pin<64;++pin)if(cfg->pin_bit_mask&(1ULL<<pin)){
        if(pin==10)assert(levels[10]==1);configured[pin]=1;}
    return 0;
}
class BoardPower{public:void InitializeAudioPower();};
using gfx_obj_t=void;using gfx_disp_t=void;
void *animation=reinterpret_cast<void*>(1),*panel=animation,*graphics=animation;
bool power_save=false,panel_on=true,playing=true,learning_active=false;
int locks=0,starts=0,stops=0,panel_calls=0,fail_panel=0;
uint8_t bundle_storage[32]={};const uint8_t* bundle=bundle_storage;
struct s31_expression_t{const char* name;int offset,size,x,y;};
s31_expression_t s31_expressions[]={{"one",0,8,0,0},{"two",8,8,0,0}};
size_t s31_display_expression_count(){return 2;}
int gfx_emote_lock(void*){assert(locks==0);++locks;return 0;}
int gfx_emote_unlock(void*){assert(locks==1);--locks;return 0;}
int gfx_anim_stop(void*){assert(locks==1);++stops;playing=false;return 0;}
int gfx_anim_start(void*){assert(locks==1);++starts;playing=true;return 0;}
int esp_lcd_panel_disp_on_off(void*,bool on){
    assert(locks==1);++panel_calls;if(fail_panel)return fail_panel;panel_on=on;return 0;}
int gfx_anim_set_src(void*,const uint8_t*,int){assert(locks==1);return 0;}
void gfx_obj_set_size(void*,int,int){}void gfx_obj_set_pos(void*,int,int){}
void gfx_anim_set_auto_mirror(void*,bool){}
int gfx_anim_set_segment(void*,int,uint32_t,int,bool){return 0;}
struct Timer{bool active=false;}timer;
int esp_timer_stop(Timer* t){t->active=false;return 0;}
int esp_timer_start_periodic(Timer* t,int){t->active=true;return 0;}
int saved=0;
struct Settings{Settings(const char*,bool){}void SetInt(const char*,int){++saved;}};
class Backlight{
public:
    Timer* transition_timer_=&timer;
    std::recursive_mutex brightness_mutex_;
    uint8_t brightness_=75,target_brightness_=75,step_=1;
    int last=75;
    void SetBrightness(uint8_t,bool=false);void OnTransitionTimer();
    void SetBrightnessImpl(uint8_t value){last=value;}
    void Tick(int count){while(count-- && timer.active)OnTransitionTimer();}
};
'''
        camera = definition(board, "void InitializeAudioPower()")
        camera = camera.replace("void InitializeAudioPower()", "void BoardPower::InitializeAudioPower()", 1)
        actual = camera + "\n".join((
            definition(display, "esp_err_t s31_display_play("),
            definition(display, "esp_err_t s31_display_set_power_save("),
            definition(backlight, "void Backlight::SetBrightness("),
            definition(backlight, "void Backlight::OnTransitionTimer("),
        ))
        scenarios = r'''
int main(int argc,char**argv){
    assert(argc==2);std::string scenario=argv[1];
    if(scenario=="camera"){
        BoardPower b;b.InitializeAudioPower();
        assert(configured[10] && levels[10]==1 && levels[17]==1 && levels[2]==0);
        assert(!clock_output&&clock_input&&!clock_pu&&!clock_pd);
    }else if(scenario=="sleep"){
        assert(s31_display_set_power_save(true)==0 && power_save && !panel_on && !playing);
        assert(s31_display_set_power_save(true)==0 && stops==1 && panel_calls==1);
        assert(s31_display_play(1)==0 && !playing && starts==0);
        assert(s31_display_set_power_save(false)==0 && !power_save && panel_on && playing);
        assert(locks==0 && starts==1);
    }else if(scenario=="learning_sleep"){
        learning_active=true;
        assert(s31_display_set_power_save(true)==0 && !playing && !panel_on);
        assert(s31_display_play(1)==0 && !playing);
        assert(s31_display_set_power_save(false)==0 && panel_on && !playing && starts==0);
        assert(locks==0);
    }else if(scenario=="sleep_error"){
        fail_panel=7;assert(s31_display_set_power_save(true)==7);
        assert(!power_save && playing && panel_on && locks==0);
    }else if(scenario=="wake_during_fade"){
        Backlight b;b.SetBrightness(0);assert(timer.active);
        b.SetBrightness(75);b.Tick(100);assert(!timer.active && b.brightness_==75);
        b.SetBrightness(0);b.Tick(3);assert(b.brightness_==72);
        b.SetBrightness(75);b.Tick(100);assert(!timer.active && b.brightness_==75 && b.last==75);
    }else if(scenario=="off_restore"){
        Backlight b;b.SetBrightness(0);b.Tick(100);assert(b.brightness_==0 && b.last==0);
        b.SetBrightness(75);b.Tick(100);assert(b.brightness_==75 && b.last==75);
        b.SetBrightness(75,true);assert(saved==1 && !timer.active);
    }else return 2;
}
'''
        source = folder / "power.cc"
        source.write_text(platform + actual + scenarios, encoding="utf-8")
        cls.binary = folder / ("power.exe" if os.name == "nt" else "power")
        result = subprocess.run(compiler + ["-std=c++17", "-pthread", str(source), "-o", str(cls.binary)],
                                capture_output=True, text=True, timeout=180)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def check(self, scenario):
        result = subprocess.run([str(self.binary), scenario], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_camera_is_off_before_output_enable_and_pa_starts_off(self): self.check("camera")
    def test_sleep_pauses_animation_and_wake_uses_latest_expression(self): self.check("sleep")
    def test_learning_overlay_survives_sleep_without_restarting_the_expression(self): self.check("learning_sleep")
    def test_failed_panel_blank_restores_animation_and_unlocks(self): self.check("sleep_error")
    def test_wake_cancels_an_immediate_or_partial_backlight_fade(self): self.check("wake_during_fade")
    def test_backlight_off_restore_and_persistence(self): self.check("off_restore")
