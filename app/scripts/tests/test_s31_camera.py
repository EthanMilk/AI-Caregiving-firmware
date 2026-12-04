"""Exercise the actual S31 capture/cleanup code with GPIO, I2C and V4L2 doubles."""
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
CAMERA = ROOT / "main/boards/espressif/esp-vocat-s31/s31_camera.cc"


def body(source, signature):
    start = source.index(signature)
    pos = source.index("{", start)
    depth, end = 1, pos + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class S31CameraTests(unittest.TestCase):
    def test_preview_lease_cannot_revive_expired_cancelled_or_replaced_requests(self):
        source = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <mutex>
#include <string>
int64_t clock_us=1000000;
std::atomic<bool> gLivePreviewExpired{false};
int64_t esp_timer_get_time(){return clock_us;}
class S31Camera { public:
 std::mutex local_preview_mutex_;
 unsigned local_preview_id_=7;
 std::string preview_mode_="live";
 std::atomic<unsigned> live_seconds_{0};
 std::atomic<bool> live_active_{true},live_stop_{false};
 std::atomic<int64_t> live_deadline_us_{2000000};
 bool RenewLivePreviewLease(unsigned request_id,unsigned seconds);
};
'''
        source += body(CAMERA.read_text(encoding="utf-8"), "bool S31Camera::RenewLivePreviewLease(")
        source += r'''
int main(){
 S31Camera c;
 assert(!c.RenewLivePreviewLease(6,15)&&c.live_deadline_us_==2000000);
 assert(!c.RenewLivePreviewLease(7,16));assert(!c.RenewLivePreviewLease(7,4));
 assert(c.RenewLivePreviewLease(7,15)&&c.live_deadline_us_==16000000);
 clock_us=16000000;assert(!c.RenewLivePreviewLease(7,15));
 clock_us=1000000;c.live_stop_=true;assert(!c.RenewLivePreviewLease(7,15));
 c.live_stop_=false;c.live_active_=false;assert(!c.RenewLivePreviewLease(7,15));
 c.live_active_=true;c.live_seconds_=15;assert(!c.RenewLivePreviewLease(7,15));
 c.live_seconds_=0;gLivePreviewExpired=true;assert(!c.RenewLivePreviewLease(7,15));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp=pathlib.Path(tmp)/"lease.cc";cpp.write_text(source,encoding="utf-8")
            executable=pathlib.Path(tmp)/"lease"
            built=subprocess.run(["c++","-std=c++23",str(cpp),"-o",str(executable)],capture_output=True,text=True,timeout=120)
            self.assertEqual(built.returncode,0,built.stdout+built.stderr)
            ran=subprocess.run([str(executable)],capture_output=True,text=True,timeout=20)
            self.assertEqual(ran.returncode,0,ran.stdout+ran.stderr)

    def test_uncompressed_preview_conversion_uses_uyvy_little_endian_and_releases_handles(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
constexpr size_t kWidth=640,kHeight=480,frame_bytes=kWidth*kHeight*2;
constexpr int ESP_IMGFX_ERR_OK=0,ESP_IMGFX_PIXEL_FMT_UYVY=1;
constexpr int ESP_IMGFX_PIXEL_FMT_RGB565_LE=2,ESP_IMGFX_COLOR_SPACE_STD_BT601=3;
using esp_imgfx_color_convert_handle_t=void*;
struct esp_imgfx_color_convert_cfg_t{
  struct{int width,height;}in_res;int in_pixel_fmt,out_pixel_fmt,color_space_std;
};
struct esp_imgfx_data_t{uint8_t*data;size_t data_len;};
int stage=0,opens=0,processes=0,closes=0,live=0;
int esp_imgfx_color_convert_open(esp_imgfx_color_convert_cfg_t*c,void**h){
  ++opens;assert(c->in_res.width==640&&c->in_res.height==480);
  assert(c->in_pixel_fmt==1&&c->out_pixel_fmt==2&&c->color_space_std==3);
  if(stage==1)return -1;if(stage==4)return 0;
  *h=reinterpret_cast<void*>(1);++live;return 0;
}
int esp_imgfx_color_convert_process(void*h,esp_imgfx_data_t*in,esp_imgfx_data_t*out){
  ++processes;assert(h&&live==1&&in->data_len==frame_bytes&&out->data_len==frame_bytes);
  assert(in->data[0]==128&&in->data[frame_bytes-1]==128);
  if(stage==2)return -1;
  for(size_t i=0;i<frame_bytes;i+=2){out->data[i]=0x1f;out->data[i+1]=0;}
  if(stage==3)--out->data_len;return 0;
}
int esp_imgfx_color_convert_close(void*h){++closes;if(h)--live;return 0;}
'''
        source += body(camera, "bool ConvertUyvyPreview(")
        source += r'''
int main(){
  std::vector<uint8_t> input(frame_bytes,128);std::string output="stale frame";
  assert(!ConvertUyvyPreview(nullptr,output)&&output.empty()&&!opens&&!closes);
  for(stage=0;stage<5;++stage){
    opens=processes=closes=live=0;output="stale frame";
    bool ok=ConvertUyvyPreview(input.data(),output);
    assert(ok==(stage==0)&&opens==1&&closes==1&&live==0);
    assert(processes==((stage==1||stage==4)?0:1));
    if(ok){
      assert(output.size()==frame_bytes);
      for(size_t i=0;i<frame_bytes;i+=2)assert(uint8_t(output[i])==0x1f&&output[i+1]==0);
    }else assert(output.empty());
    for(auto value:input)assert(value==128);
  }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp)/"raw.cc"
            executable = pathlib.Path(tmp)/"raw"
            cpp.write_text(source, encoding="utf-8")
            built = subprocess.run(["c++", "-std=c++20", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout+ran.stderr)

    def test_clock_drive_uses_gpio_oe_for_the_simple_gpio_matrix_signal(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <cassert>
#include <cstring>
constexpr int PIN_FUNC_GPIO=1,SIG_GPIO_OUT_IDX=256;
struct gpio_io_config_t {int fun_sel,sig_out;bool oe_ctrl_by_periph,oe;};
'''
        source += body(camera, "const char* DescribeClockDrive(")
        source += r'''
int main(){
 assert(!std::strcmp(DescribeClockDrive({1,256,true,false}),"gpio_output_disabled"));
 assert(!std::strcmp(DescribeClockDrive({1,256,true,true}),"gpio_output_enabled"));
 assert(!std::strcmp(DescribeClockDrive({1,55,true,false}),"peripheral_controlled"));
 assert(!std::strcmp(DescribeClockDrive({1,55,false,false}),"gpio_output_disabled"));
 assert(!std::strcmp(DescribeClockDrive({1,55,false,true}),"gpio_output_enabled"));
 assert(!std::strcmp(DescribeClockDrive({0,256,false,false}),"iomux_controlled"));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "drive.cc"
            cpp.write_text(source, encoding="utf-8")
            executable = pathlib.Path(tmp) / "drive"
            built = subprocess.run(["c++", "-std=c++20", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_interlocks_and_every_capture_failure_release_power_clock_dma_and_bus(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <cassert>
#include <atomic>
#include <array>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <linux/videodev2.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#define ESP_LOGW(...)
#define ESP_LOGI(...)
#define pdMS_TO_TICKS(x) (x)
#define CAMERA_POWER_GPIO 10
#define ESP_ERR_INVALID_STATE -4
#define CAMERA_XCLK_GPIO 52
#define CAMERA_POWER_OFF_LEVEL 1
#define CAMERA_POWER_ON_LEVEL 0
#define GPIO_NUM_NC -1
#define CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH 1
using gpio_num_t=int;
constexpr int GPIO_NUM_57=57,GPIO_NUM_49=49,GPIO_NUM_50=50,GPIO_NUM_48=48;
constexpr int GPIO_NUM_56=56,GPIO_NUM_55=55,GPIO_NUM_54=54,GPIO_NUM_47=47;
constexpr int GPIO_NUM_8=8,GPIO_NUM_53=53,GPIO_NUM_51=51;
#define GPIO_MODE_INPUT 1
#define MALLOC_CAP_SPIRAM 1
#define CAM_CTLR_DATA_WIDTH_8 8
#define ESP_VIDEO_INIT_FLAGS_DVP 2
#define ESP_VIDEO_DVP_DEVICE_NAME "/dev/video2"
#define VIDIOC_S_DQBUF_TIMEOUT _IOWR('V', BASE_VIDIOC_PRIVATE + 6, struct timeval)
constexpr const char* kTag="test";
constexpr uint8_t kAddress=0x68;
constexpr size_t kWidth=640,kHeight=480;
constexpr size_t kNativeWidth=1280,kNativeHeight=720;
constexpr unsigned kXclkHz=20000000,kSlowReferenceXclkHz=8000000;
constexpr unsigned kSlowInputWindowUs=450000;
constexpr int kDvpPclk=51,kDvpHref=53,kDvpVsync=8;
constexpr int kDvpData[]={57,49,50,48,56,55,54,47};
constexpr int ESP_CAM_SENSOR_DVP=1,ESP_CAM_SENSOR_PIXFORMAT_YUV422_UYVY=2;
constexpr unsigned V4L2_CTRL_CLASS_ESP_CAM_IOCTL=0x00a70000;
constexpr unsigned ESP_CAM_SENSOR_IOC_S_REG=7,ESP_CAM_SENSOR_IOC_G_REG=8;
constexpr unsigned ESP_CAM_SENSOR_IOC_SW_RESET=2,ESP_CAM_SENSOR_IOC_S_STREAM=4,ESP_CAM_SENSOR_IOC_G_CHIP_ID=6;
struct esp_cam_sensor_id_t {uint16_t pid;};
struct esp_cam_sensor_reg_val_t {uint32_t regaddr,value;};
struct esp_cam_sensor_format_t {int port; unsigned width,height,xclk,fps; int format;const char* name;};
struct v4l2_sensor_format_enum {unsigned index;esp_cam_sensor_format_t format;};
constexpr unsigned VIDIOC_G_SENSOR_FMT=0x200,VIDIOC_S_SENSOR_FMT=0x201,VIDIOC_ENUM_SENSOR_FMT=0x202;
bool kElectricalVerified=false;
bool kReferenceBench=false;
std::atomic<bool> gIdentityProbeExpired{false},gLivePreviewExpired{false};
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_ERR_NOT_FOUND=1,ESP_FAIL=2;
int stage=0,power=1,starts=0,stops=0,closes=0,unmaps=0,deinits=0,probes=0;
int probe_result=ESP_ERR_NOT_FOUND;
bool clock_running=false,stream_running=false,sensor_running=false,reset_id_read=false;
size_t psram=3*1024*1024;
constexpr size_t native_bytes=1280*720*2;
constexpr size_t crop_first=(120*1280+320)*2,crop_last=((120+479)*1280+320+640)*2-1;
std::vector<uint8_t> pixels(native_bytes), second_pixels(native_bytes);
bool native_mode=false;
unsigned marker_samples=0;
unsigned adc_phases=0;
unsigned parallel_probes=0;
unsigned sensor_page=0, pclk_config=0x8c, sync_config=6, pclk_writes=0, sync_writes=0;
struct gpio_config_t { uint64_t pin_bit_mask; int mode; };
int gpio_get_level(int pin){assert(pin==10);return stage==31&&clock_running?1:power;}
int gpio_set_level(int pin,int level){
 assert(pin==10);
 if(level==0){if(stage==1)return ESP_FAIL;starts++;if(stage==30)return ESP_OK;}
 if(level==1)assert(!clock_running);
 power=level;return ESP_OK;
}
int gpio_config(const gpio_config_t* c){assert(c->pin_bit_mask==(1ULL<<52));clock_running=false;return stage==22?ESP_FAIL:ESP_OK;}
int gpio_output_disable(int pin){assert(pin==52);clock_running=false;return stage==22?ESP_FAIL:ESP_OK;}
int gpio_pullup_dis(int pin){assert(pin==52);return 0;}
int gpio_pulldown_dis(int pin){assert(pin==52);return 0;}
int gpio_input_enable(int pin){assert(pin==52);return 0;}
bool esp_gpio_is_reserved(uint64_t mask){assert(mask==(1ULL<<52));return stage==28;}
void esp_gpio_revoke(uint64_t mask){assert(mask==(1ULL<<52));}
int i2c_master_probe(void* bus,int address,int timeout){assert(bus==(void*)1&&address==0x68&&timeout==30);probes++;return power==0?(stage==21?ESP_ERR_NOT_FOUND:ESP_OK):probe_result;}
using i2c_master_dev_handle_t=void*;
using esp_timer_handle_t=void*;
constexpr int ESP_TIMER_TASK=1,I2C_ADDR_BIT_LEN_7=0;
constexpr int portMAX_DELAY=-1;
struct esp_timer_create_args_t{void(*callback)(void*);int dispatch_method;const char* name;};
struct i2c_device_config_t{int dev_addr_length;int device_address;int scl_speed_hz;};
int timers=0,devices=0;
void(*off_callback)(void*)=nullptr;
int esp_timer_create(const esp_timer_create_args_t* a,void** timer){if(stage==23)return ESP_FAIL;*timer=(void*)2;off_callback=a->callback;timers++;return 0;}
int64_t esp_timer_get_time(){return 0;}
std::vector<uint64_t> timer_arms;
int esp_timer_start_once(void*,uint64_t us){assert(us==500000||(us>=5000000&&us<=15000000));timer_arms.push_back(us);return stage==24?ESP_FAIL:ESP_OK;}
int esp_timer_stop(void*){return 0;}
int esp_timer_stop_blocking(void*,int timeout){assert(timeout==portMAX_DELAY||timeout==100);return 0;}
int esp_timer_delete(void*){timers--;return 0;}
int i2c_master_bus_add_device(void* bus,const i2c_device_config_t* c,void** device){assert(bus==(void*)1&&c->device_address==0x68&&c->scl_speed_hz==100000&&clock_running);if(stage==16)return ESP_FAIL;*device=(void*)3;devices++;return 0;}
int i2c_master_bus_rm_device(void*){assert(power==1);devices--;return 0;}
int i2c_master_transmit(void*,const uint8_t* p,size_t n,int timeout){assert(n==2&&p[0]==0xf0&&p[1]==0x31&&timeout==50&&clock_running);return stage==17?ESP_FAIL:ESP_OK;}
int i2c_master_transmit_receive(void*,const uint8_t* reg,size_t n,uint8_t* out,size_t bytes,int timeout){assert(n==1&&bytes==1&&timeout==50&&clock_running);if((stage==18&&*reg==0xf7)||(stage==19&&*reg==0xf8))return ESP_FAIL;*out=*reg==0xf7?(stage==20?0xff:0xda):0x4a;return 0;}
using esp_cam_sensor_xclk_handle_t=void*;
constexpr int ESP_CAM_SENSOR_XCLK_LEDC=0,LEDC_TIMER_3=3,LEDC_CHANNEL_7=7,LEDC_AUTO_CLK=0,LEDC_LOW_SPEED_MODE=0;
struct clock_config {int timer,clk_cfg,channel,xclk_freq_hz,xclk_pin;};
struct esp_cam_sensor_xclk_config_t {clock_config ledc_cfg;};
int clocks=0;bool driver_channel_recorded=false;
unsigned active_xclk_hz=0;
int esp_cam_sensor_xclk_allocate(int source,void** clock){assert(source==ESP_CAM_SENSOR_XCLK_LEDC);if(stage==25)return ESP_FAIL;*clock=(void*)4;clocks++;return 0;}
int esp_cam_sensor_xclk_start(void* clock,const esp_cam_sensor_xclk_config_t* c){assert(clock==(void*)4&&power==0);assert(c->ledc_cfg.timer==3&&c->ledc_cfg.channel==7&&c->ledc_cfg.xclk_pin==52);active_xclk_hz=c->ledc_cfg.xclk_freq_hz;assert(active_xclk_hz==kXclkHz||active_xclk_hz==kSlowReferenceXclkHz);clock_running=true;if(stage==26)return ESP_FAIL;driver_channel_recorded=true;return 0;}
int esp_cam_sensor_xclk_stop(void*){assert(driver_channel_recorded);clock_running=false;driver_channel_recorded=false;return 0;}
int ledc_stop(int mode,int channel,int idle){assert(mode==0&&channel==7&&idle==0&&!driver_channel_recorded);clock_running=false;return 0;}
int esp_cam_sensor_xclk_free(void*){clocks--;return 0;}
unsigned ledc_get_freq(int mode,int timer){assert(mode==0&&timer==3);return stage==27?19000000:active_xclk_hz;}
size_t heap_caps_get_free_size(int){return psram;}
void vTaskDelay(int ticks){assert(ticks==20);if(stage==29&&clock_running)off_callback(nullptr);}
struct sccb { bool init_sccb;void* i2c_handle;int freq; };
struct pins { int data_width,data_io[16],vsync_io,de_io,pclk_io,xclk_io; };
struct esp_video_init_dvp_config_t { sccb sccb_config;int reset_pin,pwdn_pin;pins dvp_pin;int xclk_freq; };
struct esp_video_init_config_t {const esp_video_init_dvp_config_t* dvp;};
void LogDvpInputActivity(const char* phase,unsigned window_us){
 assert(sensor_running);
 assert(window_us==(active_xclk_hz==kSlowReferenceXclkHz?450000U:150000U));
 if(std::strcmp(phase,"capture")==0){
  assert(stream_running&&pclk_config==0x8c&&sync_config==6);
 }else{
  assert(std::strcmp(phase,"static_pclk_inverted_href")==0);
  assert(!stream_running&&pclk_config==0x80&&sync_config==0x16);
  marker_samples++;
 }
}
void LogDvpAdcSamples(const char* phase,unsigned polls,bool pulled_down=false){
 assert(active_xclk_hz==kSlowReferenceXclkHz&&!stream_running);
 if(std::strcmp(phase,"standby")==0){
  assert(!sensor_running&&pclk_config==0x8c&&sync_config==6&&polls==12&&!pulled_down);
 }else if(std::strcmp(phase,"normal_output")==0){
  assert(sensor_running&&pclk_config==0x8c&&sync_config==6&&polls==48&&!pulled_down);
 }else{
  assert(std::strcmp(phase,pulled_down?"static_pclk_inverted_href_pulldown":"static_pclk_inverted_href")==0);
  assert(sensor_running&&pclk_config==0x80&&sync_config==0x16&&polls==48);
 }
 adc_phases++;
}
void ProbeParallelDvp(int fd){
 assert(fd==7&&active_xclk_hz==kSlowReferenceXclkHz&&!stream_running&&!sensor_running);
 assert(pclk_config==0x8c&&sync_config==6);
 parallel_probes++;
}
int esp_video_init_with_flags(const esp_video_init_config_t* c,int flag){
 auto& d=*c->dvp;
 assert(flag==2&&power==0&&!d.sccb_config.init_sccb&&d.sccb_config.i2c_handle==(void*)1);
 assert(d.reset_pin==-1&&d.pwdn_pin==-1&&d.xclk_freq==0&&d.sccb_config.freq==100000&&clock_running);
 const int expected[]={57,49,50,48,56,55,54,47};
 for(int i=0;i<8;i++)assert(d.dvp_pin.data_io[i]==expected[i]);
 assert(d.dvp_pin.vsync_io==8&&d.dvp_pin.de_io==53&&d.dvp_pin.pclk_io==51&&d.dvp_pin.xclk_io==-1);
 return stage==2?ESP_FAIL:ESP_OK;
}
int esp_video_deinit_with_flags(int flag){assert(flag==2&&!stream_running&&!sensor_running&&(clock_running||(gLivePreviewExpired&&power==1)));deinits++;return 0;}
int fake_open(const char*,int){native_mode=false;reset_id_read=false;pclk_config=0x8c;sync_config=6;return stage==3?-1:7;}
int fake_close(int fd){assert(fd==7);closes++;return 0;}
void* fake_mmap(void*,size_t,int,int,int,long offset){
 if(stage==8||(stage==33&&offset))return MAP_FAILED;
 return offset?second_pixels.data():pixels.data();
}
int fake_munmap(void* p,size_t){assert((p==pixels.data()||p==second_pixels.data())&&!stream_running);unmaps++;return 0;}
int fake_ioctl(int fd,unsigned long op,void* arg){
 assert(fd==7);
 if(op==VIDIOC_ENUM_SENSOR_FMT){
  auto f=(v4l2_sensor_format_enum*)arg;
  if(stage==32||f->index>2)return -1;
  f->format={1,f->index?1280U:640U,f->index?720U:480U,20000000,f->index==2?25U:15U,2,"test"};return 0;
 }
 if(op==VIDIOC_S_SENSOR_FMT){
  auto f=(esp_cam_sensor_format_t*)arg;
  assert(reset_id_read&&f->width==1280&&f->height==720&&f->fps==(active_xclk_hz==kSlowReferenceXclkHz?15U:25U));
  native_mode=true;pclk_config=0x84;return 0;
 }
 if(op==VIDIOC_G_SENSOR_FMT){
  unsigned fps=native_mode&&active_xclk_hz==kXclkHz?25U:15U;
  *(esp_cam_sensor_format_t*)arg={1,native_mode?1280U:640U,native_mode?720U:480U,20000000,fps,2,"test"};return 0;
 }
 if(op==VIDIOC_G_EXT_CTRLS||op==VIDIOC_S_EXT_CTRLS){
  auto cs=(v4l2_ext_controls*)arg;assert(cs->ctrl_class==V4L2_CTRL_CLASS_ESP_CAM_IOCTL&&cs->count==1);
  auto& c=cs->controls[0];
  if(c.id==ESP_CAM_SENSOR_IOC_SW_RESET){
   assert(op==VIDIOC_S_EXT_CTRLS&&c.size==0&&!c.p_u8&&clock_running&&!sensor_running);
   pclk_config=0x80;
   return stage==35?-1:0;
  }
  if(c.id==ESP_CAM_SENSOR_IOC_G_CHIP_ID){
   assert(op==VIDIOC_G_EXT_CTRLS&&c.size==sizeof(esp_cam_sensor_id_t)&&pclk_config==0x80);
   ((esp_cam_sensor_id_t*)c.p_u8)->pid=stage==36?0:0xda4a;
   reset_id_read=true;return 0;
  }
  if(c.id==ESP_CAM_SENSOR_IOC_S_STREAM){
   assert(op==VIDIOC_S_EXT_CTRLS&&c.size==sizeof(int)&&!stream_running);
   sensor_running=*(int*)c.p_u8!=0;
   assert((pclk_config==0x80&&sync_config==0x16)||
          (active_xclk_hz==kSlowReferenceXclkHz&&pclk_config==0x8c&&sync_config==6));
   return stage==37&&sensor_running?-1:0;
  }
  auto reg=(esp_cam_sensor_reg_val_t*)c.p_u8;
  assert(c.size==sizeof(*reg));
  if(c.id==ESP_CAM_SENSOR_IOC_S_REG){
   if(reg->regaddr==0xf0)sensor_page=reg->value;
   else if(reg->regaddr==0x77){
    assert(sensor_page==1&&!sensor_running&&(reg->value==0x8c||reg->value==0x80));
    pclk_config=reg->value;pclk_writes++;
   }else{
    assert(sensor_page==1&&!sensor_running&&reg->regaddr==0x7a);
    assert(reg->value==0x16||reg->value==6);sync_config=reg->value;sync_writes++;
   }
  }else{
   assert(c.id==ESP_CAM_SENSOR_IOC_G_REG);
   reg->value=sensor_page==1&&reg->regaddr==0x77?pclk_config:
              sensor_page==1&&reg->regaddr==0x7a?sync_config:
              sensor_page==0x31&&reg->regaddr==0?sensor_running:0;
  }
  return 0;
 }
 const unsigned width=native_mode?1280:640,height=native_mode?720:480;
 if(op==VIDIOC_S_DQBUF_TIMEOUT){auto t=(timeval*)arg;assert(t->tv_sec==2);return stage==4?-1:0;}
 if(op==VIDIOC_S_FMT){auto f=(v4l2_format*)arg;assert(f->fmt.pix.width==width&&f->fmt.pix.height==height&&f->fmt.pix.pixelformat==V4L2_PIX_FMT_UYVY);return stage==15?-1:0;}
 if(op==VIDIOC_G_FMT){auto f=(v4l2_format*)arg;f->fmt.pix.width=stage==5?320:width;f->fmt.pix.height=height;f->fmt.pix.pixelformat=V4L2_PIX_FMT_UYVY;f->fmt.pix.bytesperline=width*2;return 0;}
 if(op==VIDIOC_REQBUFS){assert(((v4l2_requestbuffers*)arg)->count==(native_mode?2U:1U));return stage==6?-1:0;}
 if(op==VIDIOC_QUERYBUF){auto b=(v4l2_buffer*)arg;b->length=width*height*2;b->m.offset=b->index*b->length;return stage==7?-1:0;}
 if(op==VIDIOC_QBUF)return stage==9?-1:0;
 if(op==VIDIOC_STREAMON){if(stage==10)return -1;stream_running=sensor_running=true;return 0;}
 if(op==VIDIOC_STREAMOFF){stream_running=sensor_running=false;stops++;return 0;}
 if(op==VIDIOC_DQBUF){
  auto b=(v4l2_buffer*)arg;if(stage==11||stage==37)return -1;
  b->bytesused=stage==12?1:width*height*2;b->index=stage==34?2:(native_mode?1:0);
  if(native_mode){second_pixels[crop_first]=0xa5;second_pixels[crop_last]=0x5a;}
  return 0;
 }
 assert(false);return -1;
}
bool image_to_jpeg_cb(const uint8_t* data,size_t bytes,size_t w,size_t h,unsigned long fmt,int,
 size_t(*cb)(void*,size_t,const void*,size_t),void* ctx){
 assert(bytes==640*480*2&&w==640&&h==480&&fmt==V4L2_PIX_FMT_UYVY&&ctx);
 if(native_mode)assert(data==second_pixels.data()&&data[0]==0xa5&&data[bytes-1]==0x5a);
 if(stage==13)return false;
 const uint8_t jpg[]={0xff,0xd8,0xff,0xd9};
 if(stage==14)return true;
 return cb(ctx,0,jpg,sizeof(jpg))==sizeof(jpg);
}
#define open fake_open
#define close fake_close
#define mmap fake_mmap
#define munmap fake_munmap
#define ioctl fake_ioctl
class S31Camera {
public:
 void* bus_=(void*)1;
 std::string jpeg_,preview_rgb565_,error_;
 std::string operation_,operation_result_,failure_stage_,preview_result_,preview_error_,preview_source_;
 std::mutex status_mutex_;
 std::atomic<int> idle_address_{-1};
 std::atomic<unsigned> frame_count_{0};
 std::atomic<uint16_t> identity_pid_{0};
 std::atomic<bool> identity_ok_{false};
 std::atomic<bool> reference_identity_ok_{false},identity_clock_started_{false};
 void BeginOperation(const char*);
 bool Fail(const std::string&,const char* stage="capture");
 bool ProbeIdleBus(bool documented_reference=false);
 std::atomic<bool> live_stop_{false};std::atomic<unsigned> live_frames_{0},live_dropped_{0};
 std::atomic<int64_t> live_deadline_us_{0};
 bool ShowPreview(unsigned frame=0){assert(power==0&&clock_running&&frame==live_frames_+1);return true;}
 bool CaptureJpeg(int,size_t,bool documented_reference=false,bool slow_reference=false,
                  bool local_rgb565_only=false,unsigned live_seconds=0,bool continuous_live=false);
 bool ProbeIdentityUnderPower(bool documented_reference=false);
};
'''
        source += body(camera, "esp_err_t ParkCameraClock(") + "\n"
        source += body(camera, "esp_cam_sensor_xclk_config_t CameraClockConfig(") + "\n"
        source += body(camera, "struct CaptureSession") + ";\n"
        source += body(camera, "struct CameraPowerSession") + ";\n"
        source += body(camera, "bool RenewContinuousCameraWatchdog(") + "\n"
        source += body(camera, "struct ParallelLiveHooks") + ";\n"
        source += r'''
bool ConvertUyvyPreview(uint8_t*,std::string&){return true;}
bool parallel_success = false;
bool TryCaptureParallelFrame(int fd, std::string& jpeg, int, size_t, std::string&, bool,
                             ParallelLiveHooks* live = nullptr, std::string* failure = nullptr){
 if(failure && !parallel_success)*failure="Camera DMA samples are discontinuous";
 assert(fd==7 && active_xclk_hz==kSlowReferenceXclkHz && !stream_running && !sensor_running);
 if(live && parallel_success){
  assert(live->keep_running(live->context));uint8_t pixels[4]={};
  assert(live->present(live->context,pixels));
  assert(off_callback);off_callback(nullptr); // independent deadline, without waiting for worker cleanup
  assert(power==1 && gLivePreviewExpired && !live->keep_running(live->context));
  return true;
 }
 if(parallel_success) jpeg.assign("\xff\xd8\xff\xd9", 4);
 return parallel_success;
}
'''
        for signature in ["bool SensorIoctl(", "int ReadSensorRegister(", "bool WriteSensorRegister(",
                          "bool ResetSc101(", "bool EnsureSc101Pclk(", "bool SelectNativeSc101Format(", "void LogSensorOutput(",
                          "void ProbeDvpOutputLevels(", "void CropUyvyToPreview(", "bool EncodeUyvyJpeg("]:
            source += body(camera, signature) + "\n"
        for signature in ["void S31Camera::BeginOperation(", "bool S31Camera::Fail(", "bool S31Camera::ProbeIdleBus(",
                          "bool S31Camera::CaptureJpeg(","bool S31Camera::ProbeIdentityUnderPower("]:
            source += body(camera, signature) + "\n"
        source += r'''
int main(){
 S31Camera c;
 // Nothing, including I2C probing, can start an unverified added module.
 assert(!c.CaptureJpeg(75,1024)&&starts==0&&probes==0&&power==1);
 assert(c.operation_=="capture"&&c.operation_result_=="blocked"&&c.failure_stage_=="electrical_guard");
 assert(!c.ProbeIdleBus()&&starts==0&&probes==0&&power==1);
 c.identity_ok_=true;c.identity_pid_=0xda4a;
 assert(!c.ProbeIdentityUnderPower());
 assert(c.identity_ok_&&c.identity_pid_==0xda4a&&starts==0&&probes==0); // blocked command preserves prior evidence
 assert(power==1&&!clock_running&&timers==0&&devices==0);
 kElectricalVerified=true;
 power=0;assert(!c.CaptureJpeg(75,1024)&&starts==0&&probes==0);power=1;
 probe_result=ESP_OK;assert(!c.CaptureJpeg(75,1024)&&starts==0&&c.idle_address_==1);
 probe_result=ESP_FAIL;assert(!c.CaptureJpeg(75,1024)&&starts==0&&c.idle_address_==2);
 probe_result=ESP_ERR_NOT_FOUND;psram=1000;assert(!c.CaptureJpeg(75,1024)&&starts==0);psram=3*1024*1024;
 const char* failure_stages[]={"capture_power","sensor_init","video_open","frame_timeout_setup",
  "format_validation","frame_allocation","frame_buffer","frame_queue","frame_queue",
  "stream_start","frame_dequeue","frame_validation","jpeg_encoding","jpeg_encoding","format_negotiation"};
 for(stage=1;stage<=15;stage++){
  int before=deinits;
  assert(!c.CaptureJpeg(75,1024));
  assert(power==1&&!clock_running&&!stream_running&&c.jpeg_.empty());
  assert(clocks==0&&!driver_channel_recorded);
  assert(c.operation_result_=="failed"&&c.failure_stage_==failure_stages[stage-1]);
  if(stage>=3)assert(deinits==before+1);
 }
 stage=0;
 assert(!c.CaptureJpeg(75,3)&&power==1&&!clock_running&&c.jpeg_.empty());
 for(int i=0;i<30;i++){
  assert(c.CaptureJpeg(75,1024)&&c.jpeg_.size()==4);
  assert(power==1&&!clock_running&&!stream_running&&c.frame_count_==unsigned(i+1));
  assert(c.operation_result_=="succeeded"&&c.failure_stage_.empty());
 }
 assert(closes==unmaps+6); // timeout/G_FMT/REQBUFS/QUERYBUF/mmap/S_FMT failures
 assert(c.error_.empty());
 // Capture uses the same independent clock as ID and releases partial starts.
 for(int fail_stage: {22,25,26,27,28,30,31}){
  stage=fail_stage;assert(!c.CaptureJpeg(75,1024));
  assert(power==1&&!clock_running&&clocks==0&&!driver_channel_recorded);
 }
 // ID reads now require a clock. Each failure still parks it before power-off.
 assert(kElectricalVerified);
 for(stage=16;stage<=31;stage++){
  assert(!c.ProbeIdentityUnderPower());
  assert(power==1&&!clock_running&&!stream_running&&timers==0&&devices==0&&clocks==0);
 }
 stage=0;
 assert(c.ProbeIdentityUnderPower());
 assert(c.identity_ok_&&c.identity_pid_==0xda4a&&power==1&&!clock_running);
 assert(timers==0&&devices==0&&c.frame_count_==30);
 // Reference mode is explicit and still does not unlock normal capture/probes.
 kElectricalVerified=false;kReferenceBench=true;
 int before=starts;
 assert(!c.ProbeIdentityUnderPower()&&starts==before);
 assert(!c.CaptureJpeg(75,1024,true));
 assert(c.ProbeIdentityUnderPower(true)&&c.reference_identity_ok_);
 assert(!c.CaptureJpeg(75,1024));
 psram=7*1024*1024;
 stage=30;
 int before_deinits=deinits;
 assert(!c.CaptureJpeg(75,1024,true)&&c.failure_stage_=="capture_power");
 assert(power==1&&!clock_running&&deinits==before_deinits);
 for(int fail_stage: {32,33,34}){
  stage=fail_stage;assert(!c.CaptureJpeg(75,1024,true));
  assert(power==1&&!clock_running&&!stream_running&&clocks==0);
 }
 stage=0;
 assert(c.CaptureJpeg(75,1024,true)&&power==1&&!clock_running);
 assert(pclk_config==0x8c&&pclk_writes==3);
 stage=11;
 assert(!c.CaptureJpeg(75,1024,true)&&power==1&&!clock_running&&!stream_running);
 assert(pclk_config==0x8c&&sync_config==6&&pclk_writes==6&&sync_writes==2&&marker_samples==1);
 for(int fail_stage: {35,36,37}){
  stage=fail_stage;
  assert(!c.CaptureJpeg(75,1024,true)&&power==1&&!clock_running&&!stream_running&&!sensor_running);
  assert(c.failure_stage_==(stage==37?"frame_dequeue":"sensor_reset"));
  assert(marker_samples==1);
 }
 assert(pclk_config==0x8c&&sync_config==6);
 stage=0;parallel_success=true;
 assert(c.CaptureJpeg(75,1024,true,true)&&power==1&&!clock_running&&!sensor_running);
 assert(active_xclk_hz==kSlowReferenceXclkHz);
 stage=11;parallel_success=false;
 int before_adc=adc_phases,before_parallel=parallel_probes,before_marker=marker_samples;
 assert(!c.CaptureJpeg(75,1024,true,true)&&power==1&&!clock_running&&!sensor_running);
 assert(c.failure_stage_=="parallel_frame"&&c.jpeg_.empty());
 assert(c.error_=="Camera DMA samples are discontinuous");
 assert(adc_phases==before_adc&&parallel_probes==before_parallel&&marker_samples==before_marker);
 assert(pclk_config==0x8c&&sync_config==6); // no fallback register probing on local-preview failure
 stage=0;parallel_success=true;
 const unsigned before_live=c.frame_count_;
 assert(c.CaptureJpeg(75,1024,true,true,true,5));
 assert(c.frame_count_==before_live+1 && c.live_frames_==1 && gLivePreviewExpired);
 assert(power==1&&!clock_running&&!sensor_running&&timers==0);
 assert(!c.CaptureJpeg(75,1024,true,true,true,16)&&c.failure_stage_=="live_config");
 for(int fail_stage:{23,24}){
  stage=fail_stage;assert(!c.CaptureJpeg(75,1024,true,true,true,5));
  assert(c.failure_stage_=="live_timer"&&power==1&&!clock_running&&timers==0);
 }
 stage=0;
 timer_arms.clear();c.live_frames_=0;
 assert(c.CaptureJpeg(75,1024,true,true,true,0,true));
 assert(timer_arms==std::vector<uint64_t>({15000000,5000000}));
 assert(c.live_frames_==1&&power==1&&!clock_running&&gLivePreviewExpired);
 const auto arm_count=timer_arms.size();
 assert(!RenewContinuousCameraWatchdog((void*)2)&&timer_arms.size()==arm_count);
 kReferenceBench=false;
 assert(!c.ProbeIdentityUnderPower(true)&&power==1);
 // The independent watchdog callback itself can remove power.
 power=0;assert(off_callback);off_callback(nullptr);assert(power==1);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "camera.cc"
            cpp.write_text(source, encoding="utf-8")
            executable = pathlib.Path(tmp) / "camera"
            built = subprocess.run(["c++", "-std=c++20", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=20)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_parallel_calibration_requires_measured_row_spacing(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#define ESP_LOGW(...)
constexpr size_t kNativeWidth = 1280, kNativeHeight = 720;
'''
        source += body(camera, "bool ParallelFrameLengthMatches(") + "\n"
        source += body(camera, "size_t CalibratedParallelStride(") + "\n"
        source += body(camera, "size_t FindParallelActiveRow(")
        source += r'''
int main() {
    constexpr size_t stride = 3200, width = kNativeWidth * 2, offset = 7;
    std::vector<uint8_t> frame(stride * 720);
    for (size_t row = 0; row < 720; ++row) {
        const uint8_t luma = 80 + row / 80;
        const std::array<uint8_t, 4> uyvy = {92, luma, 210, luma};
        for (size_t col = 0; col < width; ++col)
            frame[row * stride + offset + col] = uyvy[col % uyvy.size()];
    }
    assert(FindParallelActiveRow(frame.data(), frame.size(), stride) == offset);
    assert(FindParallelActiveRow(frame.data(), frame.size(), 3332) == frame.size());
    for(int delta : {-1, 0, 1}) {
        auto boundary=frame;boundary.resize(frame.size()+delta);
        const auto measured=CalibratedParallelStride(boundary.size(),3332);
        assert(measured==stride);
        assert(ParallelFrameLengthMatches(boundary.size(),measured*720));
        assert(FindParallelActiveRow(boundary.data(),boundary.size(),measured)==offset);
    }
    for(int delta : {-3200, -2, 2, 3200}) {
        assert(!ParallelFrameLengthMatches(frame.size()+delta,frame.size()));
        assert(CalibratedParallelStride(frame.size()+delta,3332)==3332);
    }
    assert(!ParallelFrameLengthMatches(0,frame.size()));
    assert(!ParallelFrameLengthMatches(1,0));
    for (size_t row : {16, 64, 160})
        frame[row * stride + offset + width / 2] ^= 1;
    assert(FindParallelActiveRow(frame.data(), frame.size(), stride) == frame.size());
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "parallel.cc"
            cpp.write_text(source, encoding="utf-8")
            executable = pathlib.Path(tmp) / "parallel"
            built = subprocess.run(["c++", "-std=c++20", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_local_rgb565_preview_does_not_require_an_unused_jpeg_encoder(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <cassert>
#include <cstdint>
#include <string>
#define ESP_LOGW(...)
bool convert_ok=true, encode_ok=false;
unsigned conversions=0,encodings=0;
bool ConvertUyvyPreview(uint8_t* scene,std::string& out) {
    assert(scene && *scene==123);++conversions;out=convert_ok?"rgb565":"";return convert_ok;
}
bool EncodeUyvyJpeg(uint8_t* scene,std::string& out,int quality,size_t limit) {
    assert(scene && *scene==123 && quality==65 && limit==98304);++encodings;
    out=encode_ok?"jpeg":"";return encode_ok;
}
'''
        source += body(camera, "bool FinishParallelFrame(")
        source += r'''
int main() {
    uint8_t scene=123;std::string jpeg,rgb;
    assert(FinishParallelFrame(&scene,jpeg,65,98304,rgb,true));
    assert(rgb=="rgb565" && jpeg.empty() && conversions==1 && encodings==0);
    assert(!FinishParallelFrame(&scene,jpeg,65,98304,rgb,false) && encodings==1);
    convert_ok=false;
    assert(!FinishParallelFrame(&scene,jpeg,65,98304,rgb,true) && rgb.empty() && encodings==2);
    encode_ok=true;
    assert(FinishParallelFrame(&scene,jpeg,65,98304,rgb,true) && jpeg=="jpeg" && encodings==3);
    convert_ok=true;
    assert(FinishParallelFrame(&scene,jpeg,65,98304,rgb,false) && jpeg=="jpeg" && encodings==4);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "finish.cc"
            executable = pathlib.Path(tmp) / "finish"
            cpp.write_text(source, encoding="utf-8")
            built = subprocess.run(["c++", "-std=c++20", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_parallel_scene_aligns_each_line_and_rejects_invalid_blank_boundaries(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>
#define ESP_LOGW(...)
constexpr size_t kNativeWidth=1280,kNativeHeight=720,kWidth=640,kHeight=480;
'''
        for signature in ("size_t ParallelActiveStart(", "std::pair<size_t, size_t> CalibratedParallelOrigin(",
                          "bool CropAlignedParallelScene("):
            source += body(camera, signature) + "\n"
        source += r'''
int main() {
    constexpr size_t stride=3200,size=stride*720,top=120;
    auto make_frame=[&](bool shifted) {
        std::vector<uint8_t> data(size);
        for(size_t row=0;row<720;++row) {
            const size_t start=shifted?5+row%3:6;
            const uint8_t luma=20+row%180;
            const std::array<uint8_t,4> color={luma,92,luma,210};
            for(size_t col=0;col<2560;++col)data[row*stride+start+col]=color[col%4];
        }
        return data;
    };
    auto pattern=make_frame(false);
    const auto origin=std::pair<size_t,size_t>(6,1);
    assert(CalibratedParallelOrigin(pattern.data(),size,stride,7)==origin);
    assert(ParallelActiveStart(pattern.data(),stride)==6);
    auto scene=make_frame(true);
    assert(CropAlignedParallelScene(scene.data(),size,stride,6,1));
    for(size_t row=0;row<480;++row)for(size_t col=0;col<1280;col+=4) {
        const size_t pos=row*1280+col;const uint8_t luma=20+(row+top)%180;
        assert(scene[pos]==92 && scene[pos+1]==luma && scene[pos+2]==210 && scene[pos+3]==luma);
    }
    scene=make_frame(true);
    assert(!CropAlignedParallelScene(scene.data(),(top+480)*stride-1,stride,6,1));
    assert(!CropAlignedParallelScene(nullptr,size,stride,6,1));
    assert(!CropAlignedParallelScene(scene.data(),size,stride,6,4));
    assert(!CropAlignedParallelScene(scene.data(),size,2560,6,1));
    scene=make_frame(false);scene[(top+10)*stride+2800]=1;
    const auto rejected_scene=scene;
    assert(!CropAlignedParallelScene(scene.data(),size,stride,6,1));
    assert(scene==rejected_scene); // the next DMA attempt must not race dirty CPU writes
    scene=make_frame(false);scene[(top+20)*stride+6+2559]=0;
    assert(!CropAlignedParallelScene(scene.data(),size,stride,6,1));
    scene=make_frame(false);
    std::fill(scene.begin()+(top+30)*stride,scene.begin()+(top+31)*stride,0);
    assert(!CropAlignedParallelScene(scene.data(),size,stride,6,1));
    for(size_t row:{16,64,160})pattern[row*stride+2800]=1;
    assert(CalibratedParallelOrigin(pattern.data(),size,stride,7)==std::make_pair(stride,stride));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "row-align.cc"
            executable = pathlib.Path(tmp) / "row-align"
            cpp.write_text(source, encoding="utf-8")
            built = subprocess.run(["c++", "-std=c++20", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_raw_parallel_crop_matches_packed_pixels_and_rejects_before_writing(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>
#define ESP_LOGW(...)
constexpr size_t kNativeWidth=1280,kNativeHeight=720,kWidth=640,kHeight=480;
'''
        for signature in ("size_t ParallelActiveStart(", "bool CropAlignedParallelScene(",
                          "bool ValidateParallelSampleRows(", "void CompactParallelSamples(",
                          "bool CropAlignedParallelSamples("):
            source += body(camera, signature) + "\n"
        source += r'''
int main(){
 constexpr size_t stride=3200,count=stride*720,prefix=4096,output_bytes=640*480*2;
 auto make_frame=[&](){
  std::vector<uint16_t> raw(prefix+count+1,0x700);
  for(size_t row=0;row<720;++row){
   const size_t start=5+row%3;
   for(size_t col=0;col<2560;++col)
    raw[prefix+row*stride+start+col]=0x700|((row*17+col)%250+1);
  }
  return raw;
 };
 for(size_t phase=0;phase<4;++phase)for(int delta:{-1,0,1}){
  const size_t received=count+delta;
  auto raw=make_frame();std::vector<uint8_t> packed(received);
  for(size_t i=0;i<received;++i)packed[i]=uint8_t(raw[prefix+i]);
  assert(CropAlignedParallelScene(packed.data(),received,stride,6,phase));
  auto* destination=reinterpret_cast<uint8_t*>(raw.data());
  assert(CropAlignedParallelSamples(destination,raw.data()+prefix,received,stride,6,phase));
  assert(!std::memcmp(destination,packed.data(),output_bytes));
 }
 for(int error=0;error<7;++error){
  auto raw=make_frame();
  if(error==0)raw[prefix+130*stride+2800]=0x701; // corrupt blank, including late row
  if(error==1)raw[prefix+599*stride+5+599%3+2559]=0x700; // lost last active sample
  if(error==2)std::fill(raw.begin()+prefix+300*stride,raw.begin()+prefix+301*stride,0x700);
  const auto before=raw;auto* out=reinterpret_cast<uint8_t*>(raw.data());
  const uint16_t* in=error==3?nullptr:raw.data()+prefix;
  assert(!CropAlignedParallelSamples(out,in,error==4?600*stride-1:count-1,
                                     error==5?2560:stride,6,error==6?4:1));
  assert(raw==before);
 }
 auto raw=make_frame();
 assert(!CropAlignedParallelSamples(nullptr,raw.data()+prefix,count,stride,6,0));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp)/"raw-crop.cc"
            executable = pathlib.Path(tmp)/"raw-crop"
            cpp.write_text(source, encoding="utf-8")
            built = subprocess.run(["c++", "-std=c++20", "-O2", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout+ran.stderr)

    def test_lens_frame_validates_rows_before_accepting_one_sample_vsync_variation(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <cassert>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>
#define ESP_LOGW(...)
bool expect_raw=false;
struct ParallelDvpProbe {
    std::vector<size_t> results;
    size_t calls = 0;
    uint8_t* payload = nullptr;
    const uint16_t* frame_samples = nullptr;
    std::string last_error;
    size_t ReceiveFrame(const char* phase, size_t target, bool unpack=true) {
        assert(unpack != expect_raw);
        assert(target == 5157936);
        assert(std::strcmp(phase, calls ? "lens_retry" : "lens") == 0);
        assert(calls < results.size() && calls < 2);
        return results[calls++];
    }
};
bool accept_alignment = true;
bool CropAlignedParallelScene(uint8_t*, size_t, size_t stride, size_t start, size_t phase) {
    assert(stride == 3200 && start == 6 && phase == 1);
    return accept_alignment;
}
bool CropAlignedParallelSamples(uint8_t* out, const uint16_t*, size_t bytes, size_t stride,
                                size_t start, size_t phase) {
    assert(expect_raw);return CropAlignedParallelScene(out,bytes,stride,start,phase);
}
'''
        source = source.replace('#include <cstddef>', '#include <cstddef>\n#include <cstdint>')
        source += body(camera, "bool ParallelFrameLengthMatches(") + "\n"
        source += body(camera, "size_t ReceiveCalibratedLensFrame(")
        source += r'''
int main() {
    constexpr size_t frame = 2304000, target = 5157936;
    ParallelDvpProbe first{{frame}};
    assert(ReceiveCalibratedLensFrame(first, target, frame, 3200, 6, 1) == frame && first.calls == 1);
    for (size_t boundary : {frame-1, frame+1}) {
        ParallelDvpProbe accepted{{boundary}};
        assert(ReceiveCalibratedLensFrame(accepted,target,frame,3200,6,1)==frame);
        assert(accepted.calls==1);
    }
    for (size_t invalid : {size_t(0), frame-2, frame+2, frame-3200, frame+3200}) {
        ParallelDvpProbe recovered{{invalid, frame}};
        assert(ReceiveCalibratedLensFrame(recovered, target, frame, 3200, 6, 1) == frame);
        assert(recovered.calls == 2);
        ParallelDvpProbe rejected{{invalid, invalid, frame}};
        assert(ReceiveCalibratedLensFrame(rejected, target, frame, 3200, 6, 1) == 0);
        assert(rejected.calls == 2);
    }
    ParallelDvpProbe empty{{0, 0}};
    assert(ReceiveCalibratedLensFrame(empty, target, 0, 3200, 6, 1) == 0 && empty.calls == 2);
    accept_alignment = false;
    ParallelDvpProbe bad_rows{{frame-1, frame+1}};
    assert(ReceiveCalibratedLensFrame(bad_rows, target, frame, 3200, 6, 1) == 0 && bad_rows.calls == 2);
    expect_raw=true;accept_alignment=true;
    ParallelDvpProbe raw_recovered{{frame-1,frame}};
    assert(ReceiveCalibratedLensFrame(raw_recovered,target,frame,3200,6,1,true)==frame);
    assert(raw_recovered.calls==1);
    accept_alignment=false;
    ParallelDvpProbe raw_bad{{frame-1,frame+1}};
    assert(!ReceiveCalibratedLensFrame(raw_bad,target,frame,3200,6,1,true)&&raw_bad.calls==2);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "retry.cc"
            executable = pathlib.Path(tmp) / "retry"
            cpp.write_text(source, encoding="utf-8")
            built = subprocess.run(["c++", "-std=c++20", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_parallel_frame_skips_short_sync_pulse_before_complete_frame(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <utility>
#include <vector>
constexpr size_t kNativeWidth = 1280, kNativeHeight = 720;
'''
        # The scalar reference is kept inline below so this test is portable.
        reference = r'''
std::pair<size_t,size_t> ScalarFrameWindow(const uint16_t* samples,size_t count){
 size_t cursor=0;
 while(cursor<count){
  const size_t blank=cursor;
  while(cursor<count&&!(samples[cursor]&256))++cursor;
  const size_t start=cursor;size_t end=cursor;
  while(cursor<count){
   while(cursor<count&&(samples[cursor]&256))++cursor;
   end=cursor;while(cursor<count&&!(samples[cursor]&256))++cursor;
   if(cursor-end>=256||cursor==count)break;
  }
  if(start-blank>=256&&end<count&&end-start>=2*kNativeWidth*kNativeHeight)return{start,end};
  cursor=end;
 }
 return{count,count};
}
'''
        source += reference
        window = body(camera, "std::pair<size_t, size_t> FindParallelFrameWindow(")
        source += window
        source += '\ntemplate<size_t kNativeWidth=16,size_t kNativeHeight=8>\n'
        source += window.replace('FindParallelFrameWindow(', 'SmallWindow(')
        source += '\ntemplate<size_t kNativeWidth=16,size_t kNativeHeight=8>\n'
        source += reference.replace('ScalarFrameWindow(', 'ScalarSmallWindow(')
        source += r'''
int main() {
    constexpr size_t count = 2600000, start = 83000, end = start + 2304000;
    std::vector<uint16_t> samples(count);
    std::fill(samples.begin() + 32331, samples.begin() + 32440, 1 << 8);
    std::fill(samples.begin() + start, samples.begin() + end, 1 << 8);
    const auto frame = std::pair<size_t, size_t>(start, end);
    assert(FindParallelFrameWindow(samples.data(), count) == frame);
    std::fill(samples.begin() + start + 100000, samples.begin() + start + 100109, 0);
    assert(FindParallelFrameWindow(samples.data(), count) == frame);
    const auto missing = std::pair<size_t, size_t>(count, count);
    std::fill(samples.begin() + start + 1152000, samples.begin() + start + 1152500, 0);
    assert(FindParallelFrameWindow(samples.data(), count) == missing);
    std::fill(samples.begin(), samples.end(), 0);
    assert(FindParallelFrameWindow(samples.data(), count) == missing);
    std::fill(samples.begin(), samples.begin() + 2304000, 1 << 8);
    assert(FindParallelFrameWindow(samples.data(), count) == missing);
    std::fill(samples.begin(), samples.end(), 0);
    std::fill(samples.begin() + start, samples.end(), 1 << 8);
    assert(FindParallelFrameWindow(samples.data(), count) == missing);
    // Compare exact boundaries with the scalar implementation. Randomize
    // data bits, run lengths, odd address alignment and truncation; never
    // skip a short VSYNC pulse or read beyond the supplied sample count.
    std::mt19937 random(0x531);
    for(unsigned trial=0;trial<48;++trial){
        std::vector<uint16_t> raw(count+1);
        const size_t skew=trial%2;
        auto* data=raw.data()+skew;
        for(size_t i=0;i<count;++i)data[i]=random()&0xfeff;
        const size_t first=256+random()%10000,last=first+1900000+random()%400000;
        for(size_t i=first;i<last;++i)data[i]|=256;
        for(unsigned glitch=0;glitch<8;++glitch){
            size_t pos=first+random()%(last-first-400),length=random()%300;
            for(size_t i=pos;i<pos+length;++i)data[i]&=~256;
        }
        const size_t length=trial%3?count:random()%count;
        assert(FindParallelFrameWindow(data,length)==ScalarFrameWindow(data,length));
    }
    for(size_t length=0;length<512;++length){
        assert(FindParallelFrameWindow(samples.data()+1,length)==
               ScalarFrameWindow(samples.data()+1,length));
    }
    // Live ROI acquisition may stop after all requested rows, while native
    // still/calibration acquisition continues to require a real frame end.
    constexpr size_t region=600*3200;
    std::vector<uint16_t> roi(start+region+512,0);
    std::fill(roi.begin()+start,roi.end(),256);
    const size_t complete=start+region;
    assert(FindParallelFrameWindow(roi.data(),complete,region)==std::make_pair(start,complete));
    assert(FindParallelFrameWindow(roi.data(),complete)==std::make_pair(complete,complete));
    assert(FindParallelFrameWindow(roi.data(),complete-1,region)==std::make_pair(complete-1,complete-1));
    std::fill(roi.begin()+complete-512,roi.begin()+complete-256,0);
    assert(FindParallelFrameWindow(roi.data(),complete,region)==std::make_pair(complete,complete));
    // A qualifying low run must be found at EVERY position relative to the
    // coarse probe lattice. Check adjacent lengths, trailing short blanks,
    // truncated high runs and odd memory alignment against the scalar oracle.
    std::vector<uint16_t> blocks(8193);
    for(size_t skew:{0,1})for(size_t align=0;align<256;++align)
      for(size_t blank:{1,255,256,257}){
        auto* data=blocks.data()+skew;std::fill(data,data+8192,0);
        const size_t first=513, last=first+2048+align, second=last+blank;
        std::fill(data+first,data+last,256);
        std::fill(data+second,data+second+1024,256);
        for(size_t count:{last, last+1, second+1024, second+1025, second+1280})
          assert(SmallWindow<>(data,count)==ScalarSmallWindow<>(data,count));
      }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "frame_window.cc"
            cpp.write_text(source, encoding="utf-8")
            executable = pathlib.Path(tmp) / "frame_window"
            built = subprocess.run(["c++", "-std=c++20", "-O2", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_calibration_waits_for_verified_pattern_without_restarting_the_stream(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#define ESP_LOGW(...)
constexpr size_t kNativeWidth=1280,kNativeHeight=720;
struct Frame { size_t bytes; int kind; };
struct ParallelDvpProbe {
 std::vector<Frame> frames;std::vector<uint8_t> data;uint8_t* payload;
 std::string last_error;unsigned calls=0;bool cancelled=false,cancel_on_receive=false;
 ParallelDvpProbe(std::vector<Frame> values):frames(values),data(2304001),payload(data.data()){}
 size_t ReceiveFrame(const char* phase,size_t target){
  assert(target==5157936&&calls<2&&calls<frames.size());
  assert(!std::strcmp(phase,calls?"solid_pattern_retry":"solid_pattern"));
  auto frame=frames[calls++];std::fill(data.begin(),data.end(),0);last_error.clear();
  if(frame.kind){
   const size_t start=frame.kind==2?40:7;
   for(size_t row=0;row<720;++row){
    uint8_t luma=80+row/80;uint8_t uyvy[]={92,luma,210,luma};
    for(size_t col=0;col<2560;++col)data[row*3200+start+col]=uyvy[col%4];
   }
  }
  if(cancel_on_receive)cancelled=true;
  if(!frame.bytes)last_error="No complete VSYNC frame";
  return frame.bytes;
 }
};
'''
        for signature in ('size_t FindParallelActiveRow(', 'size_t ParallelActiveStart(',
                          'std::pair<size_t, size_t> CalibratedParallelOrigin(',
                          'bool ParallelFrameLengthMatches(', 'size_t CalibratedParallelStride(',
                          'void LogParallelPattern(', 'struct ParallelLiveHooks',
                          'struct ParallelCalibration', 'bool ReceiveParallelCalibration('):
            source += body(camera, signature) + (';\n' if signature.startswith('struct ') else '\n')
        source += r'''
int main(){
 constexpr size_t frame=2304000,target=5157936;
 ParallelCalibration calibration;
 ParallelDvpProbe ready{{{frame,1}}};
 assert(ReceiveParallelCalibration(ready,target,3332,1,calibration)&&ready.calls==1);
 assert(calibration.bytes==frame&&calibration.stride==3200&&calibration.offset==7&&
        calibration.start==7&&calibration.phase==0);
 for(int delta:{-1,0,1}){
  ParallelDvpProbe warming{{{frame,0},{size_t(frame+delta),1}}};
  assert(ReceiveParallelCalibration(warming,target,3332,1,calibration)&&warming.calls==2);
  assert(calibration.bytes==frame&&calibration.stride==3200&&calibration.start==7);
 }
 ParallelDvpProbe unavailable{{{0,0},{frame,1}}};
 assert(ReceiveParallelCalibration(unavailable,target,3332,0,calibration)&&unavailable.calls==2);
 for(auto invalid:std::vector<Frame>{{frame,0},{frame-2,1},{frame,2}}){
  ParallelDvpProbe bad{{invalid,invalid,{frame,1}}};
  assert(!ReceiveParallelCalibration(bad,target,3332,1,calibration)&&bad.calls==2);
  assert(calibration.bytes==0&&!bad.last_error.empty());
 }
 auto hooks=[](ParallelDvpProbe& rx){return ParallelLiveHooks{&rx,
  [](void* p){return !static_cast<ParallelDvpProbe*>(p)->cancelled;},nullptr,nullptr};};
 ParallelDvpProbe cancelled{{{frame,1}}};cancelled.cancelled=true;auto stopped=hooks(cancelled);
 assert(!ReceiveParallelCalibration(cancelled,target,3332,1,calibration,&stopped)&&cancelled.calls==0);
 ParallelDvpProbe expired{{{frame,1}}};expired.cancel_on_receive=true;auto deadline=hooks(expired);
 assert(!ReceiveParallelCalibration(expired,target,3332,1,calibration,&deadline)&&expired.calls==1);
 assert(calibration.bytes==0);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp)/'calibration.cc'
            exe = pathlib.Path(tmp)/'calibration'
            cpp.write_text(source, encoding='utf-8')
            built = subprocess.run(['c++', '-std=c++20', '-O2', str(cpp), '-o', str(exe)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout+ran.stderr)

    def test_video_exchange_never_overwrites_a_reader_and_discards_stale_ready_frames(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <array>
#include <cassert>
#include <cstdint>
#include <mutex>
'''
        source += body(camera, "struct ParallelVideoFrameExchange") + ";\n"
        source += r'''
int main(){
 std::array<uint8_t,16> a{},b{};
 ParallelVideoFrameExchange q{{{a.data()},{b.data()}}};
 assert(q.BeginRead()==-1&&!q.Publish(-1)&&!q.Publish(2)&&!q.Publish(0));
 int writing=q.BeginWrite();assert(writing>=0&&q.BeginRead()==-1);
 q.slots[writing].pixels[0]=1;assert(q.Publish(writing));
 int reading=q.BeginRead();assert(reading==writing);
 int next=q.BeginWrite();assert(next>=0&&next!=reading);
 q.slots[next].pixels[0]=2;assert(q.Publish(next));
 int latest=q.BeginWrite();assert(latest==next&&q.superseded==1);
 q.slots[latest].pixels[0]=3;assert(q.Publish(latest));
 assert(q.slots[reading].pixels[0]==1);q.EndRead(reading);
 int newest=q.BeginRead();assert(newest==latest&&q.slots[newest].pixels[0]==3);
 q.EndRead(newest);
 int older=q.BeginWrite();assert(q.Publish(older));
 int newer=q.BeginWrite();assert(newer!=older&&q.Publish(newer)&&q.superseded==2);
 assert(q.BeginRead()==newer);
 q.Close();assert(q.BeginRead()==-1&&q.BeginWrite()==-1);
 q.EndRead(newer);q.Close();
 ParallelVideoFrameExchange closing{{{a.data()},{b.data()}}};
 int pending=closing.BeginWrite();closing.Close();assert(!closing.Publish(pending));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp)/"frame-exchange.cc"
            executable = pathlib.Path(tmp)/"frame-exchange"
            cpp.write_text(source, encoding="utf-8")
            built = subprocess.run(["c++", "-std=c++20", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout+ran.stderr)

    def test_native_video_owns_frames_and_joins_renderer_on_stop_failure_and_allocation_errors(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <cassert>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#define ESP_LOGI(...)
constexpr size_t kWidth=640,kHeight=480,frame_bytes=kWidth*kHeight*2;
constexpr int MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2,pdPASS=1;
std::atomic<unsigned> gLivePipeline{0};
std::thread panel;bool task_allocate=true;int fail_alloc=0,allocations=0,live_allocations=0;
std::atomic<unsigned> task_deletes{0};
void* heap_caps_malloc(size_t bytes,int caps){
 assert(bytes==frame_bytes&&caps==3);if(++allocations==fail_alloc)return nullptr;
 ++live_allocations;return std::malloc(bytes);
}
void heap_caps_free(void*p){if(p){--live_allocations;std::free(p);}}
int xTaskCreate(void(*work)(void*),const char* name,unsigned stack,void* ctx,int priority,void*){
 assert(!std::strcmp(name,"s31_video_panel")&&stack==16384&&priority==1);
 if(!task_allocate)return 0;panel=std::thread([=]{work(ctx);});return 1;
}
void vTaskDelete(void*p){assert(!p);++task_deletes;}
void vTaskDelay(unsigned ticks){assert(ticks==1);std::this_thread::sleep_for(std::chrono::microseconds(50));}
struct ParallelDvpProbe {
 std::vector<size_t> results;std::atomic<size_t> next{0};std::vector<uint8_t> storage;uint8_t* payload;
 std::string last_error;
 std::atomic<bool> stop{false},present_failed{false},reader_entered{false};
 std::atomic<unsigned> shown{0},drops{0};bool pipeline_test=false;
 unsigned stop_at=0,present_limit=100,issued=0;
 ParallelDvpProbe(std::vector<size_t> values):results(values),storage(frame_bytes),payload(storage.data()){}
};
size_t ReceiveCalibratedLensFrame(ParallelDvpProbe& rx,size_t,size_t,size_t,size_t,size_t,bool raw){
 assert(raw);
 auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
 while(((rx.pipeline_test&&rx.issued==1&&!rx.reader_entered)||
        (!rx.pipeline_test&&rx.issued>rx.shown))&&!rx.present_failed&&!rx.stop){
  assert(std::chrono::steady_clock::now()<deadline);vTaskDelay(1);
 }
 if(rx.present_failed)return 0;
 const size_t index=rx.next.fetch_add(1);assert(index<rx.results.size());
 const auto value=rx.results[index];
 if(value){++rx.issued;std::fill(rx.storage.begin(),rx.storage.end(),0x40+rx.issued);}
 if(rx.stop_at&&rx.next==rx.stop_at)rx.stop=true;return value;
}
'''
        source += body(camera, "struct ParallelLiveHooks") + ";\n"
        source += body(camera, "struct ParallelVideoFrameExchange") + ";\n"
        source += body(camera, "bool PumpCopiedParallelLiveFrames(")
        source += r'''
bool run(ParallelDvpProbe&rx){
 ParallelLiveHooks hooks{
  &rx,[](void*p){auto&r=*static_cast<ParallelDvpProbe*>(p);if(r.stop)return false;
    return r.next<r.results.size();},
  [](void*p,uint8_t*pixels){auto&r=*static_cast<ParallelDvpProbe*>(p);assert(pixels!=r.payload);
    if(r.shown>=r.present_limit){r.present_failed=true;return false;}
    const uint8_t marker=0x40+r.shown+1;
    assert(std::all_of(pixels,pixels+frame_bytes,[=](uint8_t b){return b==marker;}));
    if(r.pipeline_test){
      r.reader_entered=true;auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
      while(r.next<5){assert(std::chrono::steady_clock::now()<deadline);vTaskDelay(1);}
      assert(r.issued==4); // acquisition progressed while this renderer was blocked
    }else std::fill(r.storage.begin(),r.storage.end(),0xee);
    assert(std::all_of(pixels,pixels+frame_bytes,[=](uint8_t b){return b==marker;}));
    ++r.shown;return true;},
  [](void*p){++static_cast<ParallelDvpProbe*>(p)->drops;}
 };
 bool ok=PumpCopiedParallelLiveFrames(rx,5157936,2304000,3200,7,0,hooks);
 if(panel.joinable())panel.join();assert(live_allocations==0);return ok;
}
int main(){
 constexpr size_t good=2304000;
 for(int failing:{1,2}){
  allocations=0;fail_alloc=failing;ParallelDvpProbe no_memory{{good,0}};
  assert(!run(no_memory)&&no_memory.next==0&&task_deletes==0);
  assert(no_memory.last_error=="Cannot allocate two camera video buffers");
 }
 fail_alloc=0;allocations=0;task_allocate=false;ParallelDvpProbe no_task{{good,0}};
 assert(!run(no_task)&&no_task.next==0&&task_deletes==0);
 assert(no_task.last_error=="Cannot allocate camera video renderer task");task_allocate=true;
 ParallelDvpProbe brief{{good,0,0,good,0,good,0}};
 assert(run(brief)&&brief.shown==3&&brief.drops==3&&brief.next==7);
 ParallelDvpProbe permanent{{0,0,0,good}};
 assert(!run(permanent)&&permanent.shown==0&&permanent.drops==3&&permanent.next==3);
 ParallelDvpProbe fails_later{{good,0,0,0,good,0}};
 assert(!run(fails_later)&&fails_later.shown==1&&fails_later.next==4);
 ParallelDvpProbe display_error{{good,good,good,0}};display_error.present_limit=1;
 assert(!run(display_error)&&display_error.shown==1);
 assert(display_error.last_error=="Camera video conversion, LCD delivery or progress watchdog failed");
 ParallelDvpProbe cancelled{{good,good,good,0}};cancelled.stop_at=2;
 assert(run(cancelled)&&cancelled.shown==1&&cancelled.next==2);
 ParallelDvpProbe overlapped{{good,good,good,good,0}};overlapped.pipeline_test=true;overlapped.stop_at=5;
 assert(run(overlapped)&&overlapped.shown==1&&overlapped.next==5);
 assert(task_deletes==6);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp)/"live-drops.cc"
            executable = pathlib.Path(tmp)/"live-drops"
            cpp.write_text(source, encoding="utf-8")
            built = subprocess.run(["c++", "-std=c++23", "-pthread", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout+ran.stderr)

    def test_roi_receive_uses_existing_blank_but_rejects_unmeasured_short_prefix(self):
        camera = CAMERA.read_text(encoding='utf-8')
        source = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#define ESP_LOGI(...)
constexpr int ESP_OK=0,pdTRUE=1;
constexpr int ESP_CACHE_MSYNC_FLAG_DIR_C2M=1,ESP_CACHE_MSYNC_FLAG_INVALIDATE=2,ESP_CACHE_MSYNC_FLAG_DIR_M2C=4;
constexpr size_t kNativeWidth=16,kNativeHeight=8;constexpr int kDvpVsync=8;
long long now=0;unsigned gpio_calls=0;bool dma_on=false;
std::vector<int> signals,cache_order;
long long esp_timer_get_time(){return now+=100;}
void esp_rom_delay_us(int us){now+=us;}
int gpio_get_level(int pin){assert(pin==8);return signals[std::min<size_t>(gpio_calls++,signals.size()-1)];}
int esp_cache_msync(void*,size_t size,int flags){assert(size==4096&&!dma_on);cache_order.push_back(flags);return 0;}
int parlio_rx_unit_enable(int,bool reset){assert(reset&&!dma_on);return 0;}
int parlio_rx_unit_disable(int){dma_on=false;return 0;}
int parlio_rx_soft_delimiter_start_stop(int,int,bool){return 0;}
int xSemaphoreTake(int,int){return 0;}
struct parlio_receive_config_t{int delimiter;struct{bool partial_rx_en;}flags;};
struct ParallelDvpProbe;ParallelDvpProbe* receiving=nullptr;
int parlio_rx_unit_receive(int,void*,size_t,const parlio_receive_config_t*);
'''
        source += body(camera, 'std::pair<size_t, size_t> FindParallelFrameWindow(') + '\n'
        source += r'''
struct ParallelDvpProbe {
 std::vector<uint16_t> data=std::vector<uint16_t>(2048);
 uint8_t* payload=reinterpret_cast<uint8_t*>(data.data());size_t storage_bytes=4096;
 const uint16_t* frame_samples=nullptr;std::string last_error;
 int ready=1,rx=2,delimiter=3;bool enabled=false,quiet=true;
 std::atomic<size_t> received{0},first_block{0},receive_target{0};std::atomic<bool> discontinuous{false};
 unsigned frame_queries=0,reused_blank_starts=0;long long last_sync_wait_us=0;
'''
        source += body(camera, 'size_t ReceiveFrame(') + '\n};\n'
        source += r'''
int parlio_rx_unit_receive(int,void* payload,size_t size,const parlio_receive_config_t*config){
 assert(receiving&&payload==receiving->payload&&size==4096&&config->flags.partial_rx_en);
 assert(cache_order.size()==1&&cache_order[0]==3);
 dma_on=true;receiving->received=2000;receiving->first_block=64;return 0;
}
size_t run(size_t region,size_t prefix,bool never_high=false){
 ParallelDvpProbe rx;receiving=&rx;cache_order.clear();gpio_calls=0;now=0;dma_on=false;
 signals=never_high?std::vector<int>{0}:std::vector<int>{0,0,1,0};
 std::fill(rx.data.begin()+prefix,rx.data.begin()+prefix+600,0x141);
 size_t result=rx.ReceiveFrame("test",1900,false,region);
 assert(!dma_on&&!rx.enabled&&rx.receive_target==0);
 if(result){assert(rx.frame_samples==rx.data.data()+prefix&&cache_order==std::vector<int>({3,4}));}
 else assert(!rx.frame_samples&&!rx.last_error.empty());
 if(region)assert(gpio_calls==1&&rx.reused_blank_starts==1);
 else if(!never_high)assert(gpio_calls==4&&rx.reused_blank_starts==0);
 return result;
}
int main(){
 assert(run(0,300)==600); // full native/calibration mode still waits for the falling edge
 assert(run(384,300)==600); // region mode starts immediately in an existing blank
 assert(run(384,255)==0); // GPIO observation cannot fabricate the measured low preamble
 assert(run(0,300,true)==0); // full-frame mode times out instead of reusing a partial blank
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp)/'roi-receive.cc'
            exe = pathlib.Path(tmp)/'roi-receive'
            cpp.write_text(source, encoding='utf-8')
            built = subprocess.run(['c++', '-std=c++20', '-O2', str(cpp), '-o', str(exe)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout+ran.stderr)

    def test_raw_storage_is_borrowed_only_when_inactive_and_retained_on_close_failure(self):
        camera = CAMERA.read_text(encoding='utf-8')
        source = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#define ESP_LOGE(...)
constexpr int ESP_OK=0;int freed=0,events_deleted=0;
bool close_ok=true,disable_ok=true;
int parlio_rx_unit_disable(void*){return disable_ok?0:-1;}
int parlio_del_rx_unit(void*){return close_ok?0:-1;}
int parlio_del_rx_delimiter(void*){return 0;}
void heap_caps_free(void*p){if(p)++freed;}
void vSemaphoreDelete(int){++events_deleted;}
struct ParallelDvpProbe {
 static constexpr size_t kFrameBytes=4096,kDmaBlock=64;
 bool enabled=false;void* rx=reinterpret_cast<void*>(1);void* delimiter=reinterpret_cast<void*>(2);int ready=3;
 uint8_t* payload=nullptr;uint8_t* owned_payload=nullptr;uint8_t* retained_payload=nullptr;
 const uint16_t* frame_samples=nullptr;size_t storage_bytes=4096;
'''
        for signature in ('bool ReleaseOwnedStorage(', 'bool UseFrameStorage(', 'bool CloseReceiver(',
                          'void RetainFrameStorage(', '~ParallelDvpProbe()'):
            source += body(camera, signature) + '\n'
        source += r'''
};
int main(){
 alignas(64)uint8_t first[4096]{},second[4096]{};
 {ParallelDvpProbe rx;rx.payload=rx.owned_payload=first;rx.enabled=true;
  assert(!rx.ReleaseOwnedStorage()&&!rx.UseFrameStorage(second,4096)&&freed==0);
  rx.enabled=false;assert(rx.ReleaseOwnedStorage()&&freed==1&&!rx.payload);
  assert(!rx.UseFrameStorage(second+1,4096)&&!rx.UseFrameStorage(nullptr,4096));
  assert(!rx.UseFrameStorage(second,4097)&&!rx.UseFrameStorage(second,0));
  assert(rx.UseFrameStorage(second,4096)&&rx.payload==second&&rx.storage_bytes==4096);
 }
 assert(freed==1&&events_deleted==1); // borrowed pixels never freed by receiver
 {ParallelDvpProbe rx;close_ok=false;rx.enabled=true;
  rx.RetainFrameStorage(first,second);assert(!rx.CloseReceiver()&&rx.rx);
 }
 assert(freed==1&&events_deleted==1); // retain every DMA resource if hardware cannot quiesce
 close_ok=true;
 {ParallelDvpProbe rx;rx.RetainFrameStorage(first,second);rx.enabled=true;
  assert(rx.CloseReceiver()&&!rx.rx&&!rx.delimiter&&!rx.enabled);
 }
 assert(freed==3&&events_deleted==2);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp)/'raw-storage.cc'
            exe = pathlib.Path(tmp)/'raw-storage'
            cpp.write_text(source, encoding='utf-8')
            built = subprocess.run(['c++', '-std=c++20', str(cpp), '-o', str(exe)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout+ran.stderr)

    def test_raw_dma_pipeline_owns_buffers_validates_rows_and_joins_before_release(self):
        camera = CAMERA.read_text(encoding='utf-8')
        source = r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#define ESP_LOGI(...)
constexpr size_t kWidth=640,kHeight=480,kNativeWidth=1280,kNativeHeight=720;
constexpr int MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2,pdPASS=1;
std::atomic<unsigned> gLivePipeline{0};std::thread panel;
int allocations=0,live_allocations=0,fail_alloc=0;bool task_ok=true,headroom=true;
void* heap_caps_aligned_alloc(size_t alignment,size_t bytes,int caps){
 assert(alignment==64&&bytes%64==0&&caps==3);
 if(++allocations==fail_alloc)return nullptr;
 ++live_allocations;return std::aligned_alloc(alignment,bytes);
}
void heap_caps_free(void*p){if(p){--live_allocations;std::free(p);}}
size_t heap_caps_get_free_size(int caps){assert(caps==3);return headroom?32*1024*1024:0;}
size_t heap_caps_get_largest_free_block(int caps){assert(caps==3);return 16*1024*1024;}
long long esp_timer_get_time(){return std::chrono::duration_cast<std::chrono::microseconds>(
 std::chrono::steady_clock::now().time_since_epoch()).count();}
void vTaskDelay(int ticks){assert(ticks==1);std::this_thread::sleep_for(std::chrono::microseconds(50));}
void vTaskDelete(void*p){assert(!p);}
int xTaskCreate(void(*fn)(void*),const char*name,unsigned stack,void*ctx,int priority,void*){
 assert(!std::strcmp(name,"s31_video_raw")&&stack==16384&&priority==1);
 if(!task_ok)return 0;panel=std::thread([=]{fn(ctx);});return 1;
}
struct ParallelDvpProbe {
 static constexpr size_t kDmaBlock=4096,kFrameBytes=1536*kDmaBlock;
 uint8_t* owned=nullptr;uint8_t* payload=nullptr;const uint16_t* frame_samples=nullptr;
 size_t storage_bytes=kFrameBytes;std::string last_error;std::vector<int> plan;
 std::atomic<unsigned> calls{0},issued{0},shown{0},drops{0};
 std::atomic<bool> stop{false},present_failed{false},reader_entered{false};
 std::atomic<uint8_t*> reader{nullptr};
 bool pipeline=false,close_ok=true,closed=false,fallback=false;
 unsigned stop_at=0,present_limit=100,reused_blank_starts=0;uint8_t* retained[2]{};
 ParallelDvpProbe(std::initializer_list<int> values):plan(values){
  owned=payload=static_cast<uint8_t*>(heap_caps_aligned_alloc(64,kFrameBytes,3));assert(owned);
 }
 ~ParallelDvpProbe(){assert(close_ok);heap_caps_free(owned);for(auto*p:retained)heap_caps_free(p);}
 bool ReleaseOwnedStorage(){heap_caps_free(owned);owned=payload=nullptr;storage_bytes=0;return true;}
 bool UseFrameStorage(uint8_t*p,size_t bytes){assert(p&&p!=reader.load());payload=p;storage_bytes=bytes;return true;}
 bool CloseReceiver(){assert(!reader.load());if(close_ok)closed=true;return close_ok;}
 void RetainFrameStorage(uint8_t*a,uint8_t*b){assert(!close_ok);retained[0]=a;retained[1]=b;}
 size_t ReceiveFrame(const char*phase,size_t target,bool unpack,size_t region){
  assert(!unpack&&region==600*3200&&target==2*(600+54)*3200);
  assert(!std::strcmp(phase,"live_roi")||!std::strcmp(phase,"live_roi_retry"));
  auto deadline=esp_timer_get_time()+2000000;
  while(((pipeline&&issued==1&&!reader_entered)||(!pipeline&&issued>shown))&&
         !stop&&!present_failed){assert(esp_timer_get_time()<deadline);vTaskDelay(1);}
  if(present_failed||stop)return 0;
  const unsigned index=calls.fetch_add(1);assert(index<plan.size());
  if(stop_at&&index+1==stop_at)stop=true;
  const int kind=plan[index];if(!kind){last_error="Injected receive failure";return 0;}
  assert(payload!=reader.load());std::memset(payload,0,storage_bytes);
  auto* samples=reinterpret_cast<uint16_t*>(payload+128);frame_samples=samples;
  const uint8_t marker=0x41+index;
  for(size_t row=0;row<600;++row)for(size_t col=0;col<2560;++col)
    samples[row*3200+7+col]=0x100|marker;
  if(kind==2)samples[599*3200+2800]=0x101;
  if(kind==1)++issued;
  return region;
 }
};
'''
        for signature in ('bool ValidateParallelSampleRows(', 'void CompactParallelSamples(',
                          'struct ParallelLiveHooks', 'struct ParallelVideoFrameExchange'):
            source += body(camera, signature) + (';\n' if signature.startswith('struct ') else '\n')
        source += r'''
bool PumpCopiedParallelLiveFrames(ParallelDvpProbe& rx,size_t,size_t,size_t,size_t,size_t,ParallelLiveHooks&){
 rx.fallback=true;return true;
}
'''
        source += body(camera, 'bool PumpParallelLiveFrames(')
        source += r'''
bool run(ParallelDvpProbe&rx){
 ParallelLiveHooks hooks{&rx,
  [](void*p){return !static_cast<ParallelDvpProbe*>(p)->stop.load();},
  [](void*p,uint8_t*pixels){auto&r=*static_cast<ParallelDvpProbe*>(p);r.reader=pixels;
    if(r.shown>=r.present_limit){r.present_failed=true;r.reader=nullptr;return false;}
    const auto marker=pixels[0];assert(marker>=0x41);
    assert(std::all_of(pixels,pixels+kWidth*kHeight*2,[=](uint8_t b){return b==marker;}));
    if(r.pipeline){r.reader_entered=true;auto deadline=esp_timer_get_time()+2000000;
      while(r.calls<4){assert(esp_timer_get_time()<deadline);vTaskDelay(1);}r.stop=true;}
    assert(std::all_of(pixels,pixels+kWidth*kHeight*2,[=](uint8_t b){return b==marker;}));
    ++r.shown;r.reader=nullptr;return true;},
  [](void*p){++static_cast<ParallelDvpProbe*>(p)->drops;}};
 bool ok=PumpParallelLiveFrames(rx,5157936,2304000,3200,7,0,hooks);
 if(panel.joinable())panel.join();return ok;
}
int main(){
 {headroom=false;ParallelDvpProbe rx{1};assert(run(rx)&&rx.fallback&&rx.calls==0);headroom=true;}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{1};fail_alloc=allocations+1;assert(run(rx)&&rx.fallback);fail_alloc=0;}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{1};fail_alloc=allocations+2;assert(!run(rx)&&rx.calls==0);fail_alloc=0;}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{1};task_ok=false;assert(!run(rx)&&rx.calls==0);task_ok=true;}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{1,1,1,0};rx.stop_at=4;assert(run(rx)&&rx.shown==3&&rx.closed);}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{0,1,2,1,0};rx.stop_at=5;assert(run(rx)&&rx.shown==2&&rx.drops==0&&rx.closed);}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{0,0,2,2,0,0,1};assert(!run(rx)&&rx.drops==3&&rx.calls==6&&rx.closed);}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{1,1,1,0};rx.present_limit=1;assert(!run(rx)&&rx.shown==1&&rx.closed);}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{1,1,1};rx.stop_at=2;assert(run(rx)&&rx.shown==1&&rx.closed);}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{1,1,1,1,0};rx.pipeline=true;assert(run(rx)&&rx.calls>=4&&rx.shown==1&&rx.closed);}
 assert(live_allocations==0);
 {ParallelDvpProbe rx{1,0};rx.stop_at=2;rx.close_ok=false;
  assert(!run(rx)&&rx.retained[0]&&rx.retained[1]&&live_allocations==2);rx.close_ok=true;}
 assert(live_allocations==0);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp)/'raw-pipeline.cc'
            exe = pathlib.Path(tmp)/'raw-pipeline'
            cpp.write_text(source, encoding='utf-8')
            built = subprocess.run(['c++', '-std=c++23', '-O1', '-pthread', '-fsanitize=address,undefined',
                                    str(cpp), '-o', str(exe)], capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stdout+ran.stderr)

    def test_native_live_worker_has_bounded_start_stop_busy_and_failure_cleanup(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <expected>
#include <mutex>
#include <string>
#define ESP_LOGI(...)
bool kReferenceBench=true;
using BaseType_t=int;constexpr int pdPASS=1;
void (*worker)(void*)=nullptr;void* context=nullptr;
bool allocate=true,identity_ok=true,capture_ok=true,cancel_during_capture=false;
int probes=0,captures=0,deleted=0;
int64_t esp_timer_get_time(){return 1000000;}
int xTaskCreate(void(*f)(void*),const char*,unsigned stack,void*p,unsigned priority,void*){
 assert(stack==40960&&priority==1);if(!allocate)return 0;worker=f;context=p;return pdPASS;
}
void vTaskDelete(void*){++deleted;}
struct Display{
 int cleared=0;std::expected<void,std::string> ShowCameraPreview(std::nullptr_t){++cleared;return {};}
};
struct S31Camera{
 std::mutex local_preview_mutex_,operation_mutex_,status_mutex_;
 struct {void Cancel(int64_t){}} remote_preview_lease_;
 std::mutex remote_frame_mutex_;std::string remote_frame_id_,remote_frame_jpeg_,remote_frame_error_;
 unsigned local_preview_id_=0;std::string local_preview_state_="idle",local_preview_error_,preview_mode_;
 std::string jpeg_,preview_rgb565_,error_;
 std::atomic<bool> live_stop_{false},live_active_{false};
 std::atomic<unsigned> live_frames_{0},live_seconds_{0},live_dropped_{0};
 Display*display_;
 std::expected<unsigned,std::string> RequestLivePreview(unsigned seconds=0);
 bool StopLivePreview();std::expected<void,std::string> RunLivePreview();
 void BeginOperation(const char*){error_.clear();}
 bool ProbeIdentityUnderPower(bool reference){++probes;assert(reference);error_="identity failed";return identity_ok;}
 bool CaptureJpeg(int quality,size_t bytes,bool ref,bool slow,bool rgb,unsigned seconds,bool continuous){
  ++captures;assert(quality==65&&bytes==98304&&ref&&slow&&rgb&&seconds==0&&continuous);
  if(cancel_during_capture){StopLivePreview();return false;}
  if(!capture_ok){error_="capture failed";return false;}
  live_frames_=4;return true;
 }
};
'''
        for signature in ("std::expected<unsigned, std::string> S31Camera::RequestLivePreview(",
                          "bool S31Camera::StopLivePreview(",
                          "std::expected<void, std::string> S31Camera::RunLivePreview("):
            source += body(camera, signature) + "\n"
        source += r'''
int main(){
 Display display;S31Camera c;c.display_=&display;
 for(unsigned seconds:{1,4,16,100})assert(!c.RequestLivePreview(seconds));
 assert(!probes&&!captures&&!c.live_active_);
 assert(c.RequestLivePreview()&&c.live_active_&&c.local_preview_state_=="queued");
 const auto queued_id=c.local_preview_id_;
 assert(c.RequestLivePreview()&&c.local_preview_id_==queued_id&&!probes&&!captures);
 assert(!c.RequestLivePreview(15)); // changing a running mode does not create or restart a worker
 c.StopLivePreview();assert(c.live_stop_&&c.live_active_&&display.cleared==0);
 worker(context);assert(!probes&&!captures&&!c.live_active_&&c.local_preview_state_=="stopped");
 assert(c.RequestLivePreview()&&!c.live_stop_);worker(context);
 assert(probes==1&&captures==1&&c.live_frames_==4&&!c.live_active_&&c.local_preview_state_=="stopped");
 assert(display.cleared==2);
 capture_ok=false;assert(c.RequestLivePreview());worker(context);
 assert(c.local_preview_state_=="failed"&&c.local_preview_error_=="capture failed"&&!c.live_active_);
 cancel_during_capture=true;assert(c.RequestLivePreview());worker(context);
 assert(c.local_preview_state_=="stopped"&&c.local_preview_error_.empty()&&!c.live_active_);
 cancel_during_capture=false;identity_ok=false;const int previous_captures=captures;
 assert(c.RequestLivePreview());worker(context);assert(captures==previous_captures&&!c.live_active_);
 assert(c.local_preview_error_=="identity failed");
 allocate=false;assert(!c.RequestLivePreview()&&!c.live_active_&&c.local_preview_state_=="failed");
 kReferenceBench=false;assert(!c.RequestLivePreview());
 assert(deleted==5&&display.cleared==5);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp)/"live.cc"
            executable = pathlib.Path(tmp)/"live"
            cpp.write_text(source, encoding="utf-8")
            built = subprocess.run(["c++", "-std=c++23", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout+built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout+ran.stderr)

    def test_local_preview_queues_once_and_reports_worker_failure(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <cassert>
#include <atomic>
#include <expected>
#include <mutex>
#include <string>
#define ESP_LOGI(...)
constexpr bool kReferenceBench = true;
using BaseType_t = int;
constexpr int pdPASS = 1;
void (*pending_task)(void*) = nullptr;
void* pending_context = nullptr;
bool task_allocation = true, capture_success = true;
unsigned captures = 0, deleted = 0;
int xTaskCreate(void (*task)(void*), const char*, unsigned stack, void* context,
                unsigned priority, void*) {
    assert(stack == 40960 && priority == 1);
    if (!task_allocation) return 0;
    pending_task = task;
    pending_context = context;
    return pdPASS;
}
void vTaskDelete(void*) { ++deleted; }
class S31Camera {
public:
    std::mutex local_preview_mutex_;
    unsigned local_preview_id_ = 0;
    std::string local_preview_state_ = "idle", local_preview_error_,preview_mode_;
    std::atomic<bool> live_stop_{false};
    std::expected<unsigned, std::string> RequestLocalPreview();
    std::expected<void, std::string> RunLocalPreview() {
        ++captures;
        if (!capture_success) return std::unexpected("capture failed");
        return {};
    }
};
'''
        source += body(camera, "std::expected<unsigned, std::string> S31Camera::RequestLocalPreview(")
        source += r'''
int main() {
    S31Camera camera;
    auto first = camera.RequestLocalPreview();
    assert(first && *first == 1 && captures == 0 && camera.local_preview_state_ == "queued");
    assert(!camera.RequestLocalPreview() && camera.local_preview_id_ == 1);
    pending_task(pending_context);
    assert(captures == 1 && deleted == 1 && camera.local_preview_state_ == "succeeded");
    capture_success = false;
    assert(camera.RequestLocalPreview());
    pending_task(pending_context);
    assert(captures == 2 && camera.local_preview_state_ == "failed");
    assert(camera.local_preview_error_ == "capture failed");
    task_allocation = false;
    assert(!camera.RequestLocalPreview());
    assert(captures == 2 && camera.local_preview_state_ == "failed");
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "local_preview.cc"
            cpp.write_text(source, encoding="utf-8")
            executable = pathlib.Path(tmp) / "local_preview"
            built = subprocess.run(["c++", "-std=c++23", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_preview_failure_is_reported_without_losing_a_photo_for_vision(self):
        camera = CAMERA.read_text(encoding="utf-8")
        source = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#define ESP_LOGW(...)
#define ESP_LOGI(...)
#define pdMS_TO_TICKS(x) (x)
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define LV_COLOR_FORMAT_RAW 0
#define LV_COLOR_FORMAT_RGB565 1
#define LV_IMAGE_HEADER_MAGIC 0x19
constexpr const char* kTag="test";
constexpr size_t kWidth=640,kHeight=480,kJpegLimit=256*1024;
bool fail_allocation=false;unsigned allocation_calls=0;
void vTaskDelay(int ticks){assert(ticks==100);}
void* heap_caps_malloc(size_t n,int){++allocation_calls;return fail_allocation?nullptr:std::malloc(n);}
struct lv_img_dsc_t {
 struct {unsigned magic=0,cf=0,w=0,h=0,stride=0;}header;
 const uint8_t* data=nullptr;size_t data_size=0;
};
struct LvglImage {virtual const lv_img_dsc_t* image_dsc()const=0;virtual ~LvglImage()=default;};
struct LvglAllocatedImage:LvglImage {
 lv_img_dsc_t image;
 LvglAllocatedImage(void* p,size_t n,size_t w,size_t h,size_t s,int f){
  image.data=static_cast<uint8_t*>(p);image.data_size=n;image.header={0x19,unsigned(f),unsigned(w),unsigned(h),unsigned(s)};
 }
 const lv_img_dsc_t* image_dsc()const override{return &image;}
 ~LvglAllocatedImage(){std::free(const_cast<uint8_t*>(image.data));}
};
struct Display {
 bool reject=false;int submissions=0,last_format=0;size_t last_size=0,last_stride=0;
 const uint8_t* last_source=nullptr;
 std::expected<void,std::string> ShowCameraPreview(std::unique_ptr<LvglImage> image,unsigned=0){
  assert(image&&image->image_dsc()->data);submissions++;
  const auto* dsc=image->image_dsc();last_source=dsc->data;
  last_format=dsc->header.cf;last_size=dsc->data_size;last_stride=dsc->header.stride;
  if(fail_allocation)return std::unexpected("Panel allocation unavailable");
  if(reject)return std::unexpected("Injected JPEG decoding rejection");
  return {};
 }
};
struct S31Camera {
 Display* display_;std::string jpeg_,preview_rgb565_,error_,preview_error_,preview_result_,preview_source_,operation_result_,failure_stage_;
 std::mutex status_mutex_,operation_mutex_;
 int captures=0,attempts=0,timeouts=0,slow_attempts=0;
 bool CaptureJpeg(int,size_t,bool reference=false,bool slow=false){
  attempts++;
  if(slow){assert(reference);slow_attempts++;}
  if(timeouts>0){timeouts--;failure_stage_="frame_dequeue";error_="Camera frame timed out";return false;}
  captures++;jpeg_="valid jpeg";error_.clear();operation_result_="succeeded";failure_stage_.clear();return true;
 }
 bool ShowPreview(unsigned live_frame=0);bool Capture();std::expected<std::string,std::string> PreviewFrame();
 std::expected<std::string,std::string> ReferencePreviewFrame(),PreviewFrameInternal(bool);
};
'''
        source += body(camera, 'class BorrowedCameraImage final') + ';\n'
        for signature in ["bool S31Camera::ShowPreview(", "bool S31Camera::Capture(",
                          "std::expected<std::string, std::string> S31Camera::PreviewFrame(",
                          "std::expected<std::string, std::string> S31Camera::ReferencePreviewFrame(",
                          "std::expected<std::string, std::string> S31Camera::PreviewFrameInternal("]:
            source += body(camera, signature) + "\n"
        source += r'''
int main(){
 Display d;S31Camera c;c.display_=&d;
 fail_allocation=true;
 assert(c.Capture()); // A valid photo remains available to Explain(), even without an LCD copy.
 assert(c.jpeg_=="valid jpeg"&&c.captures==1&&d.submissions==0);
 assert(c.preview_result_=="failed"&&c.failure_stage_=="display_preview"&&c.operation_result_=="partial_success");
 assert(!c.preview_error_.empty());
 auto no_memory=c.PreviewFrame();
 assert(!no_memory&&no_memory.error().find("Frame captured;")==0&&c.jpeg_.empty());
 fail_allocation=false;d.reject=true;
 auto decode_error=c.PreviewFrame();
 assert(!decode_error&&decode_error.error().find("Injected JPEG decoding rejection")!=std::string::npos);
 assert(c.preview_result_=="failed"&&c.jpeg_.empty()&&d.submissions==1);
 d.reject=false;
 auto ok=c.PreviewFrame();
 assert(ok&&*ok=="valid jpeg"&&c.jpeg_.empty());
 assert(c.preview_result_=="submitted"&&c.preview_error_.empty());
 assert(c.operation_result_=="succeeded"&&c.failure_stage_.empty());
 assert(c.preview_source_=="jpeg"&&d.last_format==LV_COLOR_FORMAT_RAW);
 c.jpeg_="valid jpeg";c.preview_rgb565_.assign(kWidth*kHeight*2,'x');
 assert(c.ShowPreview()&&c.preview_source_=="uncompressed_rgb565");
 assert(d.last_format==LV_COLOR_FORMAT_RGB565&&d.last_size==kWidth*kHeight*2&&d.last_stride==kWidth*2);
 assert(c.jpeg_=="valid jpeg"&&c.preview_rgb565_.empty());
 c.jpeg_.clear();c.preview_rgb565_.assign(kWidth*kHeight*2,'x');
 assert(c.ShowPreview()&&c.preview_result_=="submitted"&&c.preview_source_=="uncompressed_rgb565");
 assert(c.jpeg_.empty()&&c.preview_rgb565_.empty()); // raw-only preview has no JPEG dependency
 c.preview_rgb565_.assign(kWidth*kHeight*2,'x');
 const auto* borrowed=reinterpret_cast<const uint8_t*>(c.preview_rgb565_.data());
 const auto before_allocations=allocation_calls;
 assert(c.ShowPreview(1)&&d.last_source==borrowed&&allocation_calls==before_allocations);
 assert(c.preview_rgb565_.size()==kWidth*kHeight*2); // reuse storage without zero-filling each frame
 fail_allocation=true;
 assert(!c.ShowPreview(2)&&allocation_calls==before_allocations);
 fail_allocation=false;
 c.preview_rgb565_.assign(kWidth*kHeight*2-1,'x');
 const int before_incomplete=d.submissions;
 assert(!c.ShowPreview()&&d.submissions==before_incomplete&&c.preview_rgb565_.empty());
 c.timeouts=1;
 int attempts=c.attempts;
 auto slow=c.ReferencePreviewFrame();
 assert(slow&&*slow=="valid jpeg"&&c.attempts==attempts+2&&c.slow_attempts==1);
 c.timeouts=2;attempts=c.attempts;
 assert(!c.ReferencePreviewFrame()&&c.attempts==attempts+2&&c.slow_attempts==2);
 c.timeouts=1;attempts=c.attempts;
 assert(!c.PreviewFrame()&&c.attempts==attempts+1&&c.slow_attempts==2);
 d.reject=true;
 auto saved_photo=c.ReferencePreviewFrame();
 assert(saved_photo&&*saved_photo=="valid jpeg"&&c.preview_result_=="failed"&&c.jpeg_.empty());
 c.display_=nullptr;
 auto no_display=c.PreviewFrame();
 assert(!no_display&&no_display.error().find("unavailable")!=std::string::npos);
 int captures=c.captures;
 {std::lock_guard lock(c.operation_mutex_);auto busy=c.PreviewFrame();assert(!busy&&busy.error()=="Camera is busy");}
 assert(c.captures==captures);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            cpp = pathlib.Path(tmp) / "preview.cc"
            cpp.write_text(source, encoding="utf-8")
            executable = pathlib.Path(tmp) / "preview"
            built = subprocess.run(["c++", "-std=c++23", str(cpp), "-o", str(executable)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(executable)], capture_output=True, text=True, timeout=20)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
