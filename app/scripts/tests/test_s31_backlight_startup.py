"""Exercise the actual shared LCD initializer with both backlight owners."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_s31_display_power import body

ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class S31BacklightStartupTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        display = (ROOT.parent / "shared/s31_display.c").read_text(encoding="utf-8")
        platform = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "s31_board.h"
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_ERR_INVALID_STATE=1,ESP_ERR_NO_MEM=2;
constexpr int GPIO_MODE_OUTPUT=1,SPI2_HOST=2,SPI_DMA_CH_AUTO=0;
constexpr int LCD_RGB_ELEMENT_ORDER_RGB=0,MALLOC_CAP_INTERNAL=1,MALLOC_CAP_8BIT=2;
#define ESP_RETURN_ON_FALSE(cond,err,...) do{if(!(cond))return err;}while(0)
#define ESP_RETURN_ON_ERROR(expr,...) do{int e=(expr);if(e)return e;}while(0)
#define ESP_LOGE(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
std::vector<std::string> events;
int steps=0,fail_at=0,levels[64]={},latches[64]={};bool locked=false,outputs_enabled=false;
int step(const std::string& name){events.push_back(name);return ++steps==fail_at?7:0;}
struct gpio_config_t{uint64_t pin_bit_mask;int mode;};
int gpio_config(const gpio_config_t* cfg){
 assert(cfg->pin_bit_mask==((1ULL<<S31_LCD_POWER)|(1ULL<<S31_LCD_BACKLIGHT)));
 int e=step("configure_gpio");if(!e){
  // A retained high latch would drive the backlight as soon as OE is enabled.
  assert(latches[S31_LCD_BACKLIGHT]==0&&latches[S31_LCD_POWER]==S31_LCD_POWER_ON);
  outputs_enabled=true;
  levels[S31_LCD_BACKLIGHT]=latches[S31_LCD_BACKLIGHT];
  levels[S31_LCD_POWER]=latches[S31_LCD_POWER];
 }return e;
}
int gpio_set_level(int pin,int value){
 int e=step("gpio"+std::to_string(pin)+"="+std::to_string(value));
 if(!e){latches[pin]=value;if(outputs_enabled)levels[pin]=value;}return e;
}
void vTaskDelay(int ms){assert(ms==30);events.push_back("settle_rail");}
struct spi_bus_config_t{int mosi_io_num,miso_io_num,sclk_io_num,quadwp_io_num,quadhd_io_num,max_transfer_sz;};
int spi_bus_initialize(int,const spi_bus_config_t* bus,int){
 assert(bus->sclk_io_num==S31_LCD_SCLK&&bus->mosi_io_num==S31_LCD_DATA0);
 return step("spi_bus");
}
using esp_lcd_panel_io_handle_t=void*;using esp_lcd_spi_bus_handle_t=int;
struct esp_lcd_panel_io_spi_config_t {
 int cs_gpio_num,dc_gpio_num,spi_mode,pclk_hz,trans_queue_depth,lcd_cmd_bits,lcd_param_bits;
 struct {bool quad_mode;} flags;
};
int esp_lcd_new_panel_io_spi(int,const esp_lcd_panel_io_spi_config_t* cfg,void** io){
 assert(cfg->pclk_hz==20000000&&cfg->flags.quad_mode);*io=reinterpret_cast<void*>(1);
 return step("panel_io");
}
const int s31_panel_commands[]={1,2};
struct st77916_vendor_config_t{const void* init_cmds;size_t init_cmds_size;struct {int use_qspi_interface;} flags;};
struct esp_lcd_panel_dev_config_t{int reset_gpio_num,rgb_ele_order,bits_per_pixel;void* vendor_config;};
void *panel=nullptr,*graphics=nullptr,*animation=nullptr;
int esp_lcd_new_panel_st77916(void*,const esp_lcd_panel_dev_config_t* cfg,void** value){
 assert(cfg->reset_gpio_num==S31_LCD_RESET);*value=reinterpret_cast<void*>(1);return step("panel");
}
int esp_lcd_panel_reset(void*){return step("reset_panel");}
int esp_lcd_panel_init(void*){return step("init_panel");}
int esp_lcd_panel_swap_xy(void*,bool){return step("orientation");}
int esp_lcd_panel_mirror(void*,bool,bool){return step("mirror");}
int esp_lcd_panel_disp_on_off(void*,bool on){assert(on);return step("display_on");}
int mount_bundle(){return step("assets");}
struct TaskConfig{int task_stack_caps;};
#define GFX_EMOTE_INIT_CONFIG() TaskConfig{0}
struct gfx_core_config_t{int fps;TaskConfig task;};
void* gfx_emote_init(const gfx_core_config_t* cfg){
 assert(cfg->fps==25);return step("renderer")?nullptr:reinterpret_cast<void*>(1);
}
struct gfx_disp_t{};gfx_disp_t screen;gfx_disp_t* display=nullptr;
void flush_pixels(gfx_disp_t*,int,int,int,int,const void*){}
struct gfx_disp_config_t {
 int h_res,v_res;decltype(&flush_pixels) flush_cb;
 struct {bool swap,buff_dma,double_buffer;} flags;struct {int buf_pixels;} buffers;
};
int gfx_emote_lock(void*){int e=step("lock");if(!e){assert(!locked);locked=true;}return e;}
int gfx_emote_unlock(void*){assert(locked);locked=false;events.push_back("unlock");return 0;}
gfx_disp_t* gfx_disp_add(void*,const gfx_disp_config_t* cfg){
 assert(locked&&cfg->h_res==360&&cfg->v_res==360);return step("display")?nullptr:&screen;
}
bool flush_done(void*,void*,void*){return false;}
struct esp_lcd_panel_io_callbacks_t{decltype(&flush_done) on_color_trans_done;};
int esp_lcd_panel_io_register_event_callbacks(void*,const esp_lcd_panel_io_callbacks_t* cfg,gfx_disp_t*){
 assert(locked&&cfg->on_color_trans_done==flush_done);return step("callback");
}
void* gfx_anim_create(gfx_disp_t*){assert(locked);return step("animation")?nullptr:reinterpret_cast<void*>(1);}
esp_err_t s31_display_init_with_backlight(bool);
'''
        actual = body(display, "esp_err_t s31_display_init(void)") + "\n"
        actual += body(display, "esp_err_t s31_display_init_with_backlight(bool")
        scenarios = r'''
void reset(){
 events.clear();steps=0;fail_at=0;locked=false;outputs_enabled=false;panel=graphics=animation=nullptr;display=nullptr;
 for(int& value:levels)value=0;
 // Model retained latch values, while neither output is driven by this owner yet.
 for(int& value:latches)value=1;levels[S31_LCD_POWER]=1;
}
int main(int argc,char** argv){
 assert(argc==2);std::string scenario=argv[1];reset();
 if(scenario=="legacy"){
  assert(s31_display_init()==ESP_OK&&levels[S31_LCD_BACKLIGHT]==1&&!locked);
  assert(events[0]=="gpio46=0"&&events[1]=="gpio9=0"&&events[2]=="configure_gpio");
  assert(events.back()=="gpio46=1");
  assert(levels[S31_LCD_POWER]==S31_LCD_POWER_ON);
 }else if(scenario=="pwm"){
  assert(s31_display_init_with_backlight(false)==ESP_OK&&!locked);
  assert(levels[S31_LCD_BACKLIGHT]==0&&levels[S31_LCD_POWER]==S31_LCD_POWER_ON);
  for(const auto& event:events)assert(event!="gpio46=1");
  assert(animation&&display&&graphics&&panel);
 }else if(scenario=="errors"){
  for(bool managed:{false,true}){
   reset();assert(s31_display_init_with_backlight(!managed)==ESP_OK);int total=steps;
   for(int failure=1;failure<=total;++failure){
    reset();fail_at=failure;
    assert(s31_display_init_with_backlight(!managed)!=ESP_OK);
    assert(levels[S31_LCD_BACKLIGHT]==0&&!locked);
    if(managed)for(const auto& event:events)assert(event!="gpio46=1");
   }
  }
 }else if(scenario=="duplicate"){
  assert(s31_display_init_with_backlight(false)==ESP_OK);auto count=events.size();
  assert(s31_display_init()==ESP_ERR_INVALID_STATE&&events.size()==count);
 }else return 2;
}
'''
        source = Path(cls.tmp.name) / "startup.cc"
        source.write_text(platform + actual + scenarios, encoding="utf-8")
        cls.binary = Path(cls.tmp.name) / "startup"
        result = subprocess.run(
            ["c++", "-std=c++20", "-I", str(ROOT.parent / "shared/include"),
             str(source), "-o", str(cls.binary)],
            capture_output=True, text=True, timeout=120,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def check(self, scenario):
        result = subprocess.run([str(self.binary), scenario], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_expression_firmware_retains_full_on_default(self):
        self.check("legacy")

    def test_pwm_owner_gets_an_initialized_panel_without_a_full_on_pulse(self):
        self.check("pwm")

    def test_initialization_errors_keep_backlight_off_and_release_renderer_lock(self):
        self.check("errors")

    def test_duplicate_initialization_does_not_change_power_or_backlight(self):
        self.check("duplicate")

    def test_voice_requests_pwm_ownership_before_constructing_pwm(self):
        voice = (ROOT / "main/boards/espressif/esp-vocat-s31/s31_learning_display.cc").read_text(encoding="utf-8")
        constructor = body(voice, "S31LearningDisplay::S31LearningDisplay()")
        self.assertIn("s31_display_init_with_backlight(false)", constructor)
        board = (ROOT / "main/boards/espressif/esp-vocat-s31/esp_vocat_s31.cc").read_text(encoding="utf-8")
        constructor = body(board, "EspVocatS31()")
        self.assertLess(constructor.index("new DeviceExpressionDisplay"), constructor.index("new PwmBacklight"))
        self.assertLess(constructor.index("new PwmBacklight"), constructor.index("RestoreBrightness()"))
