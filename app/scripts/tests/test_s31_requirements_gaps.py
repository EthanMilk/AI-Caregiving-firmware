"""Exercise passive idle clock, unsupported OTA and camera authorization gates."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/espressif/esp-vocat-s31"


class S31RequirementsGapTests(unittest.TestCase):
    def compile_and_run(self, source):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not shutil.which(compiler[0]):
            self.skipTest("requires host C++23 compiler")
        with tempfile.TemporaryDirectory() as temporary:
            cpp = Path(temporary) / "probe.cc"
            binary = Path(temporary) / "probe.exe"
            cpp.write_text(source, encoding="utf8")
            built = subprocess.run(compiler + ["-std=c++23", str(cpp), "-o", str(binary)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=20)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_idle_clock_yields_to_content_and_never_keeps_device_awake(self):
        actual = (BOARD / "s31_learning_display.cc").read_text(encoding="utf8")
        methods = "\n".join(definition(actual, signature).replace("S31LearningDisplay::", "")
                            for signature in (
                                "void S31LearningDisplay::ClearIdleClockLocked()",
                                "void S31LearningDisplay::UpdateStatusBar(bool update_all)",
                                "bool S31LearningDisplay::HasActiveContent()"))
        self.compile_and_run(r'''
#include <cassert>
#include <ctime>
#include <string>
std::time_t clock_now=0;
#define time fake_time
namespace std { time_t fake_time(time_t*) { return clock_now; } }
struct Widget { std::string text; };
using lv_obj_t=Widget;
constexpr int kDeviceStateIdle=0;
struct Application {int state=0;static Application& GetInstance(){static Application a;return a;}
 int GetDeviceState(){return state;}};
struct DisplayLockGuard { explicit DisplayLockGuard(void*){} explicit operator bool()const{return true;} };
constexpr int LV_OPA_COVER=1,LV_OBJ_FLAG_SCROLLABLE=2,LV_TEXT_ALIGN_CENTER=3;
int rendered=0,cleared=0,emotions=0;
Widget* lv_obj_create(void*){return new Widget;}
Widget* lv_label_create(Widget*){return new Widget;}
void lv_obj_delete(Widget* p){delete p;}
void lv_obj_remove_style_all(Widget*){}void lv_obj_set_size(Widget*,int,int){}
void lv_obj_set_style_bg_color(Widget*,int,int){}int lv_color_white(){return 0;}
void lv_obj_set_style_bg_opa(Widget*,int,int){}void lv_obj_remove_flag(Widget*,int){}
void lv_obj_set_width(Widget*,int){}void lv_obj_set_pos(Widget*,int,int){}
void lv_obj_set_style_text_align(Widget*,int,int){}
void lv_label_set_text(Widget* p,const char* text){p->text=text;}
void lv_refr_now(void*){++rendered;}
unsigned s31_display_learning_revision(){return rendered;}
void s31_display_clear_learning(){++cleared;}
void s31_display_set_emotion(const char*){++emotions;}
struct Probe {
 static constexpr int kContentSize=252;
 Widget *idle_clock_root_=nullptr,*idle_clock_time_=nullptr,*idle_clock_date_=nullptr,
 *idle_clock_name_=nullptr,*camera_preview_=nullptr,*pet_root_=nullptr,*system_root_=nullptr;
 void* content_=this;void* display_=this;bool screen_sleeping_=false;
 struct {bool value=false;bool active()const{return value;}}learning_;
 std::string idle_clock_value_,last_emotion_="neutral",pet_name_="元仔";
 unsigned idle_clock_revision_=0;
''' + methods + r'''
};
int main(){
 Probe p;p.UpdateStatusBar(false);
 assert(p.idle_clock_time_->text=="--:--"&&p.idle_clock_name_->text=="时间待同步");
 assert(p.idle_clock_date_->text.empty()&&!p.HasActiveContent());
 clock_now=1794866400;p.UpdateStatusBar(false);
 assert(p.idle_clock_time_->text!="--:--"&&p.idle_clock_date_->text=="2026-11-17");
 assert(p.idle_clock_name_->text=="元仔"&&p.idle_clock_revision_==2);
 p.UpdateStatusBar(false);assert(rendered==2);
 clock_now+=60;p.UpdateStatusBar(false);assert(rendered==3);
 Application::GetInstance().state=1;p.UpdateStatusBar(false);
 assert(!p.idle_clock_root_&&cleared==1&&emotions==1);
 Application::GetInstance().state=0;p.UpdateStatusBar(false);assert(rendered==4);
 p.learning_.value=true;p.UpdateStatusBar(false);
 assert(!p.idle_clock_root_&&rendered==4&&cleared==1&&p.HasActiveContent());
 p.learning_.value=false;p.UpdateStatusBar(false);assert(rendered==5);
 p.screen_sleeping_=true;p.UpdateStatusBar(false);assert(!p.idle_clock_root_&&rendered==5);
 p.UpdateStatusBar(false);assert(rendered==5);
 p.screen_sleeping_=false;p.system_root_=reinterpret_cast<Widget*>(1);p.UpdateStatusBar(false);
 assert(!p.idle_clock_root_&&p.HasActiveContent());
 p.system_root_=nullptr;p.camera_preview_=reinterpret_cast<Widget*>(1);p.UpdateStatusBar(false);
 assert(!p.idle_clock_root_);p.camera_preview_=nullptr;
 p.pet_root_=reinterpret_cast<Widget*>(1);p.UpdateStatusBar(false);assert(!p.idle_clock_root_);
}
''')

    def test_factory_only_upgrade_rejects_before_board_audio_or_state_access(self):
        actual = (ROOT / "main/application.cc").read_text(encoding="utf8")
        method = definition(actual, "bool Application::UpgradeFirmware(")
        preflight = method[method.index("{") + 1:method.index("    auto& board")]
        self.compile_and_run(r'''
#include <cassert>
bool slot=false;int accessed=0;
void* esp_ota_get_next_update_partition(void*){return slot?reinterpret_cast<void*>(1):nullptr;}
#define ESP_LOGW(...) ((void)0)
bool attempt(){
''' + preflight + r'''
 ++accessed;return true;
}
int main(){assert(!attempt()&&accessed==0);slot=true;assert(attempt()&&accessed==1);}
''')
        mcp = (ROOT / "main/mcp_server.cc").read_text(encoding="utf8")
        start = mcp.index("if (esp_ota_get_next_update_partition(nullptr) != nullptr)")
        guarded = definition(mcp, mcp[start:mcp.index("{", start)].strip())
        self.assertIn('"self.upgrade_firmware"', guarded)

    def test_camera_preview_tool_is_absent_in_unverified_and_reference_only_builds(self):
        actual = (BOARD / "esp_vocat_s31.cc").read_text(encoding="utf8")
        marker = '"self.camera.preview_frame"'
        index = actual.index(marker)
        begin = actual.rfind("#if CONFIG_S31_CAMERA_ELECTRICAL_VERIFIED", 0, index)
        self.assertGreaterEqual(begin, 0)
        block = actual[begin:actual.index("#endif", index) + len("#endif")]
        self.assertNotIn("ReferencePreviewFrame", block)
        # Compile the actual gated registration and execute its callback. Only
        # an electrically verified build can publish the manager's frame tool.
        prefix = r'''
#include <algorithm>
#include <cassert>
#include <expected>
#include <functional>
#include <memory>
#include <string>
struct cJSON{std::string jpeg,request;bool waiting=false,stopped=false;};
cJSON* cJSON_CreateObject(){return new cJSON;}
bool cJSON_AddStringToObject(cJSON* j,const char* key,const char* value){
 if(std::string(key)=="jpeg")j->jpeg=value;else j->request=value;return true;}
bool cJSON_AddBoolToObject(cJSON* j,const char* key,bool value){
 if(std::string(key)=="waiting")j->waiting=value;else j->stopped=value;return true;}
using CJsonUniquePtr=std::unique_ptr<cJSON>;
struct Property {Property(const char*,int){}Property& SetMaxLength(int){return *this;}};
constexpr int kPropertyTypeString=0;
struct PropertyList{PropertyList(){}PropertyList(std::initializer_list<Property>){}
 const PropertyList& operator[](const char*)const{return *this;}
 template<typename T>T value()const{return T("12345678-1234-1234-1234-123456789abc");}};
using ToolResult=std::expected<cJSON*,std::string>;
int mbedtls_base64_encode(unsigned char* out,size_t size,size_t* written,const unsigned char*,size_t len){
 *written=4*((len+2)/3);assert(size>*written);std::fill(out,out+*written,'A');out[*written]=0;return 0;}
struct Camera{std::expected<std::string,std::string> image=std::string(16,'x');
 bool stopped=false;bool RemotePreviewStopped(const std::string&){return stopped;}
 auto PollRemotePreviewFrame(const std::string& id){assert(id.size()==36);return image;}};
struct Tools{std::function<ToolResult(const PropertyList&)> callback;
 void AddUserOnlyTool(const char*,const char*,PropertyList,std::function<ToolResult(const PropertyList&)> f){callback=f;}};
struct Probe{Camera camera;Camera* camera_=&camera;Tools tools;
 void Register(){
'''
        suffix = r'''
 }};
int main(){Probe p;p.Register();
#if CONFIG_S31_CAMERA_ELECTRICAL_VERIFIED
 assert(p.tools.callback);auto good=p.tools.callback({});assert(good&&(*good)->jpeg.size()==24&&(*good)->request.size()==36);delete *good;
 p.camera.image=std::string(98305,'x');assert(!p.tools.callback({}));
 p.camera.image=std::string();auto waiting=p.tools.callback({});assert(waiting&&(*waiting)->waiting);delete *waiting;
 p.camera.image=std::unexpected("electrical guard");assert(!p.tools.callback({}));
 p.camera.stopped=true;auto stopped=p.tools.callback({});assert(stopped&&(*stopped)->stopped&&!(*stopped)->waiting&&(*stopped)->request.size()==36);delete *stopped;
#else
 assert(!p.tools.callback);
#endif
}
'''
        for verified, reference in ((0, 0), (0, 1), (1, 0)):
            with self.subTest(verified=verified, reference=reference):
                self.compile_and_run(
                    f"#define CONFIG_S31_CAMERA_ELECTRICAL_VERIFIED {verified}\n"
                    f"#define CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH {reference}\n"
                    + prefix + block + suffix)

    def test_remote_lease_stop_cancels_all_ids_and_drops_inflight_capture(self):
        camera = (BOARD / "s31_camera.cc").read_text(encoding="utf8")
        methods = "\n".join(definition(camera, signature).replace("S31Camera::", "")
                            for signature in (
                                "bool S31Camera::StopLivePreview()",
                                "std::expected<std::string, std::string> S31Camera::RemotePreviewFrame("))
        header = (BOARD / "remote_preview_lease.h").read_text(encoding="utf8").replace("#pragma once", "")
        self.compile_and_run(header + r'''
#include <atomic>
#include <cassert>
#include <expected>
#include <utility>
bool kElectricalVerified=true;int64_t now=1000000;
int64_t esp_timer_get_time(){return now;}
const std::string a="12345678-1234-1234-1234-123456789abc";
const std::string b="12345678-1234-1234-1234-123456789abd";
const std::string c="12345678-1234-1234-1234-123456789abe";
struct Display {int clears=0;void ShowCameraPreview(void*){++clears;}};
struct Probe {
 s31::RemotePreviewLease remote_preview_lease_;
 std::mutex remote_frame_mutex_;std::string remote_frame_id_,remote_frame_jpeg_,remote_frame_error_;
 std::mutex operation_mutex_,status_mutex_;std::string jpeg_,preview_rgb565_,error_="capture failed";
 std::atomic<bool>live_stop_{false},live_active_{false};Display display;Display*display_=&display;
 bool cancel_in_capture=false;int captures=0,presented=0;
 bool CaptureJpeg(int,size_t,bool reference){assert(!reference);++captures;jpeg_="actual-jpeg";
  if(cancel_in_capture)StopLivePreview();return true;}
 bool ShowPreview(){++presented;return true;}
''' + methods + r'''
};
int main(){
 Probe p;auto first=p.RemotePreviewFrame(a);assert(first&&*first=="actual-jpeg"&&p.presented==1);
 assert(p.RemotePreviewFrame(b));p.StopLivePreview();assert(!p.remote_preview_lease_.Active(now));
 assert(p.remote_preview_lease_.Stopped(a,now)&&p.remote_preview_lease_.Stopped(b,now));
 auto count=p.captures;assert(!p.RemotePreviewFrame(a)&&!p.RemotePreviewFrame(b)&&p.captures==count);
 assert(!p.RemotePreviewFrame("12345678-1234-1234-1234-123456789ABC"));
 assert(p.RemotePreviewFrame(c));
 Probe interrupted;interrupted.cancel_in_capture=true;
 assert(!interrupted.RemotePreviewFrame(a)&&interrupted.jpeg_.empty()&&interrupted.presented==0);
 assert(!interrupted.RemotePreviewFrame(a)&&interrupted.captures==1);
 Probe guarded;kElectricalVerified=false;assert(!guarded.RemotePreviewFrame(a)&&guarded.captures==0);
 kElectricalVerified=true;Probe expired;assert(expired.RemotePreviewFrame(a));
 now+=s31::RemotePreviewLease::kFrameLeaseUs;
 assert(!expired.RemotePreviewFrame(a)&&expired.captures==1);
 assert(expired.remote_preview_lease_.Stopped(a,now));
 assert(!expired.RemotePreviewFrame("not-a-uuid"));
 s31::RemotePreviewLease full;
 for(size_t i=0;i<s31::RemotePreviewLease::kCapacity;++i){auto id=a;id.back()="0123456789abcdef"[i];assert(full.Begin(id,now));}
 auto extra=a;extra[0]='2';assert(!full.Begin(extra,now));
 full.Cancel(now);assert(!full.Begin(a,now));
}
''')

    def test_remote_poll_uses_one_worker_and_stop_discards_queued_result(self):
        camera = (BOARD / "s31_camera.cc").read_text(encoding="utf8")
        method = definition(camera, "std::expected<std::string, std::string> S31Camera::PollRemotePreviewFrame(")
        header = (BOARD / "remote_preview_lease.h").read_text(encoding="utf8").replace("#pragma once", "")
        self.compile_and_run(header + r'''
#include <cassert>
#include <expected>
#include <memory>
#include <utility>
constexpr bool kElectricalVerified=true;constexpr int pdPASS=1;
int64_t now=1000000;int64_t esp_timer_get_time(){return now;}
void(*worker)(void*)=nullptr;void* worker_context=nullptr;bool allocate=true;int tasks=0,deleted=0;
int xTaskCreate(void(*f)(void*),const char*,unsigned stack,void* context,int,void*){
 assert(stack==16384);if(!allocate)return 0;++tasks;worker=f;worker_context=context;return pdPASS;}
void vTaskDelete(void*){++deleted;}
struct S31Camera{
 s31::RemotePreviewLease remote_preview_lease_;std::mutex remote_frame_mutex_;
 bool remote_frame_running_=false;std::string remote_frame_id_,remote_frame_jpeg_,remote_frame_error_;
 int64_t remote_frame_at_=0;int captured=0;
 std::expected<std::string,std::string> RemotePreviewFrame(const std::string&){++captured;return "fresh-jpeg";}
 std::expected<std::string,std::string> PollRemotePreviewFrame(const std::string&);
};
''' + method + r'''
int main(){
 const std::string id="12345678-1234-1234-1234-123456789abc";
 S31Camera c;assert(c.PollRemotePreviewFrame(id)->empty()&&c.remote_frame_running_&&c.captured==0);
 assert(c.PollRemotePreviewFrame(id)->empty()&&tasks==1);
 worker(worker_context);assert(!c.remote_frame_running_&&c.captured==1&&deleted==1);
 assert(*c.PollRemotePreviewFrame(id)=="fresh-jpeg"&&c.remote_frame_jpeg_.empty());
 assert(c.PollRemotePreviewFrame(id)->empty()&&tasks==2);
 c.remote_preview_lease_.Cancel(now);{std::lock_guard lock(c.remote_frame_mutex_);c.remote_frame_id_.clear();}
 worker(worker_context);assert(c.remote_frame_jpeg_.empty()&&!c.PollRemotePreviewFrame(id));
 S31Camera failed;allocate=false;assert(!failed.PollRemotePreviewFrame(id)&&!failed.remote_frame_running_);
 assert(!failed.PollRemotePreviewFrame("invalid"));
}
''')


if __name__ == "__main__":
    unittest.main()
