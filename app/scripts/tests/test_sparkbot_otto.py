"""Decode every imported face with the firmware decoder and exercise board UI decisions."""

import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/espressif/esp-sparkbot"
ASSETS = BOARD / "assets/otto"


class SparkBotOttoTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest("requires a host C++17 compiler")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        folder = Path(cls.tmp.name)
        (folder / "lvgl.h").write_text(r'''
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>
#define LV_GIF_CACHE_DECODE_DATA 0
#define LV_USE_DRAW_SW_ASM 0
#define LV_DRAW_SW_ASM_HELIUM 1
#define LV_FS_MODE_RD 1
#define LV_FS_RES_OK 0
#define LV_FS_SEEK_SET SEEK_SET
#define LV_FS_SEEK_CUR SEEK_CUR
#define lv_malloc malloc
#define lv_realloc realloc
#define lv_free free
typedef struct { FILE* stream; } lv_fs_file_t;
typedef int lv_fs_res_t;
static inline int lv_fs_open(lv_fs_file_t* f,const char* path,int mode) {
    (void)mode; f->stream=fopen(path,"rb"); return f->stream ? 0 : -1;
}
static inline int lv_fs_read(lv_fs_file_t* f,void* dst,size_t size,uint32_t* count) {
    size_t n=fread(dst,1,size,f->stream); if(count) *count=(uint32_t)n; return 0;
}
static inline int lv_fs_seek(lv_fs_file_t* f,size_t pos,int mode) { return fseek(f->stream,(long)pos,mode); }
static inline int lv_fs_tell(lv_fs_file_t* f,uint32_t* pos) { *pos=(uint32_t)ftell(f->stream); return 0; }
static inline int lv_fs_close(lv_fs_file_t* f) { return fclose(f->stream); }
''', encoding="utf-8")
        (folder / "esp_log.h").write_text("#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGE(...) ((void)0)\n", encoding="utf-8")
        decoder = ROOT / "main/display/lvgl_display/gif"
        cls.compile(compiler + ["-x", "c", "-std=c99", "-O2", "-I", str(folder), "-c",
                                str(decoder / "gifdec.c"), "-o", str(folder / "decoder.o")])
        decode_driver = folder / "decode.cc"
        decode_driver.write_text(r'''
#include "gifdec.h"
#include <cassert>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
std::vector<char> load(const char* path) {
    std::ifstream file(path,std::ios::binary); assert(file);
    return {std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>()};
}
int main(int argc,char** argv) {
    assert(argc==5); auto light=load(argv[1]),dark=load(argv[2]);
    auto* a=gd_open_gif_data(light.data()); auto* b=gd_open_gif_data(dark.data());
    assert(a && b && a->width==240 && a->height==240 && b->width==240 && b->height==240);
    int frames=0,duration=0;
    while(true) {
        int x=gd_get_frame(a),y=gd_get_frame(b); assert(x==y && x>=0);
        if(x==0) break;
        if(frames==0) { a->loop_count=1; b->loop_count=1; }
        assert(a->gce.delay==b->gce.delay); duration+=a->gce.delay*10;
        gd_render_frame(a,a->canvas); gd_render_frame(b,b->canvas);
        for(int pixel=0;pixel<240*240;++pixel) {
            auto* p=a->canvas+pixel*4; auto* q=b->canvas+pixel*4;
            assert(p[3]==q[3]);
            if(p[3]) for(int color=0;color<3;++color) assert(p[color]+q[color]==255);
        }
        assert(++frames<200);
    }
    assert(frames==std::stoi(argv[3]) && duration==std::stoi(argv[4]));
    gd_rewind(a);
    for(int i=0;i<frames*2;++i) assert(gd_get_frame(a)==1); // Normal faces keep looping.
    gd_close_gif(a); gd_close_gif(b);
}
''', encoding="utf-8")
        cls.decoder = folder / ("decode.exe" if os.name == "nt" else "decode")
        cls.compile(compiler + ["-std=c++17", "-O2", "-I", str(folder), "-I", str(decoder),
                                str(decode_driver), str(folder / "decoder.o"), "-o", str(cls.decoder)])
        source = (BOARD / "grokbot_display.cc").read_text(encoding="utf-8")
        namespace = source[source.index("namespace {"):source.index("}  // namespace") + len("}  // namespace")]
        actual = "\n".join(definition(source, item) for item in (
            "bool GrokbotDisplay::ShowCurrentLocked()", "void GrokbotDisplay::TickLocked()",
            "void GrokbotDisplay::SetPreviewImage(", "void GrokbotDisplay::PreviewNextAction()",
            "bool GrokbotDisplay::PlayAnimation(", "bool GrokbotDisplay::ResumeAutomaticAnimation()",
            "void GrokbotDisplay::SetStatus(", "bool GrokbotDisplay::SetEmotion("))
        ui_driver = folder / "ui.cc"
        ui_driver.write_text(r'''
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include "main/device_state.h"
#include "main/boards/espressif/esp-sparkbot/otto_animations.h"
#include "main/boards/espressif/esp-sparkbot/pet_progress.h"
namespace sparkbot::pet_assets { constexpr uint32_t duration_ms=2720; }
constexpr int LV_OBJ_FLAG_HIDDEN=1;
void lv_obj_add_flag(void*,int) {}
void lv_obj_set_pos(void*,int,int) {}
uint32_t clock_ms=0;
uint32_t lv_tick_get() { return clock_ms; }
uint32_t lv_tick_elaps(uint32_t then) { return clock_ms-then; }
struct DisplayLockGuard { DisplayLockGuard(void*) {} explicit operator bool() const { return true; } };
struct LvglImage {};
struct Gif {
    bool playing=true; int loops=0;
    bool IsPlaying() const { return playing; }
    void SetLoopCount(int count) { loops=count; }
};
struct Application {
    DeviceState state=kDeviceStateIdle;
    static Application& GetInstance() { static Application app; return app; }
    DeviceState GetDeviceState() { return state; }
};
struct LvglDisplay { void SetStatus(const char*) {} };
struct LcdDisplay : LvglDisplay {
    std::unique_ptr<Gif> gif_controller_=std::make_unique<Gif>();
    std::string system_emotion;
    bool SetEmotion(const char* name) { system_emotion=name; return true; }
    void SetPreviewImage(std::unique_ptr<LvglImage> image) { gif_controller_->playing=!image; }
};
''' + namespace + r'''
struct GrokbotDisplay : LcdDisplay {
    struct LearningStub { bool visible=false, timed_out=false; bool active() const {return visible;} bool expired() const { return visible && timed_out; } void Clear(){visible=false;} } learning_;
    void* pet_root_=nullptr; void* pet_food_=nullptr; sparkbot::PetProgress pet_;
    void ClearPetLocked(){pet_root_=nullptr;}
    bool ShowCurrentLocked(); void TickLocked();
    void SetPreviewImage(std::unique_ptr<LvglImage>);
    void PreviewNextAction();
    bool PlayAnimation(const std::string&); bool ResumeAutomaticAnimation();
    void SetStatus(const char*); bool SetEmotion(const char*);
    bool preview_active_=false,boot_active_=false,manual_action_=false,waiting_for_reply_=false;
    bool active_single_playback_=false;
    std::string active_asset_,last_emotion_="neutral",commanded_asset_;
    DeviceState last_state_=kDeviceStateUnknown;
    bool active_exact_variant_=false,assets_available_=true;
    const void* active_data_=nullptr;
    uint32_t boot_started_=0,manual_started_=0;
    size_t next_action_=0;
    void* brightness_overlay_=nullptr;
    std::atomic<uint8_t> requested_brightness_{75},applied_brightness_{75};
    int shown=0,boot_finished=0;
    void ApplyDisplayBrightnessLocked() {}
    bool ShowAssetLocked(const char* name,bool once=false,bool exact=false) {
        if(!assets_available_) return false;
        ++shown; active_asset_=name; active_single_playback_=once;
        active_exact_variant_=exact;
        gif_controller_=std::make_unique<Gif>(); gif_controller_->SetLoopCount(once ? 1 : 0); return true;
    }
    void FinishBootLocked() { if(boot_active_) { boot_active_=false; ++boot_finished; ShowCurrentLocked(); } }
};
''' + actual + r'''
int main() {
    for(const auto& item:sparkbot::kOttoAnimations)
        assert(std::string(EmotionAsset(item.id,kDeviceStateIdle,false))==item.id);
    assert(std::string(StateAsset(kDeviceStateListening,false))=="surprised");
    assert(std::string(StateAsset(kDeviceStateListening,true))=="thinking");
    assert(std::string(StateAsset(kDeviceStateSpeaking,false))=="happy");
    assert(EmotionAsset("cloud_download",kDeviceStateIdle,false)==nullptr);
    GrokbotDisplay display;
    for(int i=0;i<21;++i) {
        display.PreviewNextAction(); assert(display.active_asset_==sparkbot::kOttoAnimations[i].id);
        assert(display.manual_action_ && display.active_single_playback_);
        clock_ms+=3000; display.TickLocked(); assert(display.manual_action_); // No 3s truncation.
        display.gif_controller_->playing=false; display.TickLocked();
        assert(!display.manual_action_ && display.active_asset_=="neutral");
    }
    display.PreviewNextAction(); display.SetPreviewImage(std::make_unique<LvglImage>());
    auto shown=display.shown; clock_ms+=15000; display.TickLocked();
    assert(display.manual_action_ && display.shown==shown);
    display.ShowCurrentLocked(); assert(display.shown==shown); // Do not restart behind a photo.
    display.SetPreviewImage(nullptr); assert(display.manual_action_ && display.gif_controller_->loops==1);
    display.gif_controller_->playing=false; display.TickLocked(); assert(!display.manual_action_);
    display.boot_active_=true; display.boot_started_=clock_ms; display.gif_controller_->playing=true;
    clock_ms+=3000; display.TickLocked(); assert(display.boot_active_);
    display.gif_controller_->playing=false; display.TickLocked(); assert(display.boot_finished==1);
    for(const auto& item:sparkbot::kOttoAnimations) {
        for(bool dark:{false,true}) {
            const std::string id=(dark ? "dark_" : "")+std::string(item.id);
            const std::string command=(dark ? "深色" : "浅色")+std::string(item.name);
            assert(sparkbot::ResolveOttoAnimation(id)==id);
            assert(sparkbot::ResolveOttoAnimation(command)==id);
            assert(display.PlayAnimation(command));
            assert(display.commanded_asset_==id && display.active_asset_==id);
            assert(display.active_single_playback_ && display.active_exact_variant_);
            auto before=display.shown;
            assert(display.PlayAnimation(id) && display.shown==before+1);
            Application::GetInstance().state=kDeviceStateSpeaking;
            display.SetStatus("Speaking"); display.SetEmotion("neutral");
            assert(display.manual_action_ && display.active_asset_==id); // Tool reply must not replace it.
            clock_ms+=3000; display.TickLocked(); assert(display.manual_action_);
            display.gif_controller_->playing=false; display.TickLocked();
            assert(!display.manual_action_ && display.commanded_asset_.empty());
            assert(display.active_asset_=="happy" && !display.active_single_playback_);
        }
    }
    auto before=display.shown;
    for(const char* invalid:{"", "../happy", "dark_dark_happy", "happy.gif", "missing"})
        assert(!display.PlayAnimation(invalid));
    assert(display.shown==before);
    display.SetPreviewImage(std::make_unique<LvglImage>());
    assert(!display.PlayAnimation("happy")); display.SetPreviewImage(nullptr);
    assert(display.PlayAnimation("dark_sleepy"));
    display.SetPreviewImage(std::make_unique<LvglImage>());
    clock_ms+=15000; display.TickLocked(); assert(display.commanded_asset_=="dark_sleepy");
    display.SetPreviewImage(nullptr); assert(display.gif_controller_->loops==1);
    assert(display.ResumeAutomaticAnimation() && display.commanded_asset_.empty());
    assert(!display.manual_action_ && display.active_asset_=="happy");
    assert(display.PlayAnimation("dark_happy")); display.SetEmotion("cloud_off");
    assert(display.commanded_asset_.empty() && display.system_emotion=="cloud_off");
    for(auto state:{kDeviceStateWifiConfiguring,kDeviceStateFatalError,kDeviceStateUpgrading}) {
        Application::GetInstance().state=kDeviceStateIdle;
        assert(display.PlayAnimation("happy"));
        Application::GetInstance().state=state;
        display.learning_.visible=true;
        display.SetStatus("System"); assert(display.commanded_asset_.empty() && !display.learning_.visible);
        assert(!display.PlayAnimation("happy"));
    }
    Application::GetInstance().state=kDeviceStateUpgrading;
    display.SetPreviewImage(std::make_unique<LvglImage>());
    display.ShowCurrentLocked();
    assert(!display.preview_active_ && display.system_emotion=="cloud_download");
    Application::GetInstance().state=kDeviceStateSpeaking;
    display.learning_.visible=true;
    shown=display.shown; display.ShowCurrentLocked();
    assert(display.learning_.visible && display.shown==shown);
    assert(display.PlayAnimation("happy") && !display.learning_.visible);
    display.learning_.visible=true;
    display.SetPreviewImage(std::make_unique<LvglImage>());
    assert(!display.learning_.visible);
    display.SetPreviewImage(nullptr);
    display.learning_.visible=true;
    Application::GetInstance().state=kDeviceStateIdle;
    display.ShowCurrentLocked(); assert(!display.learning_.visible);
    Application::GetInstance().state=kDeviceStateSpeaking;
    display.learning_.visible=true;display.learning_.timed_out=true;
    display.TickLocked();assert(!display.learning_.visible);
}
''', encoding="utf-8")
        cls.ui = folder / ("ui.exe" if os.name == "nt" else "ui")
        cls.compile(compiler + ["-std=c++17", "-I", str(ROOT), str(ui_driver), "-o", str(cls.ui)])

    @staticmethod
    def compile(command):
        run = subprocess.run(command, capture_output=True, text=True, timeout=180)
        if run.returncode:
            raise AssertionError(run.stdout + run.stderr)

    def test_every_animation_decodes_and_light_theme_is_pixelwise_inverted(self):
        manifest = json.loads((ASSETS / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(len(manifest["assets"]), 42)
        for name, metadata in manifest["assets"].items():
            payload = (ASSETS / name).read_bytes()
            self.assertEqual(hashlib.sha256(payload).hexdigest(), metadata["sha256"])
            if name.startswith("dark_"):
                self.assertEqual(hashlib.sha256(payload).hexdigest(), metadata["source_sha256"])
                continue
            with self.subTest(animation=name):
                run = subprocess.run([str(self.decoder), str(ASSETS / name), str(ASSETS / ("dark_" + name)),
                                      str(metadata["frames"]), str(metadata["duration_ms"])],
                                     capture_output=True, text=True, timeout=15)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_state_mapping_full_cycle_preview_and_camera_pause(self):
        run = subprocess.run([str(self.ui)], capture_output=True, text=True, timeout=10)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
