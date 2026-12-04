"""Regression checks for native layout and completed animation frame receipts."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class S31LearningDisplayTests(unittest.TestCase):
    def test_status_before_first_card_and_after_clear_never_reads_missing_widgets(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not shutil.which(compiler[0]): self.skipTest('requires host C++17 compiler')
        actual = (ROOT/'main/boards/espressif/esp-sparkbot/learning_view.h').read_text(encoding='utf8')
        method = definition(actual, 'std::string Status() const')
        source = r'''
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <string>
struct cJSON {};
bool accepted=false;int widget_reads=0;
cJSON* cJSON_CreateObject(){return new cJSON;}
void cJSON_AddBoolToObject(cJSON*,const char* key,bool value){if(std::string(key)=="accepted")accepted=value;}
void cJSON_AddStringToObject(cJSON*,const char*,const char*){}
void cJSON_AddNumberToObject(cJSON*,const char*,double){}
char* cJSON_PrintUnformatted(cJSON*){return ::strdup("{}");}
void cJSON_free(void* p){std::free(p);}void cJSON_Delete(cJSON* p){delete p;}
struct Widget{int value;};
int lv_obj_get_height(Widget* p){assert(p);++widget_reads;return p->value;}
int lv_obj_get_y(Widget* p){assert(p);++widget_reads;return p->value;}
struct Probe {
 enum class Phase{Text,Other};Phase phase_=Phase::Text;
 Widget *root_=nullptr,*title_=nullptr,*text_viewport_=nullptr;
 bool reading_=false,centered=true;
 std::string id_,visual_kind_,audio_state_;
 struct{std::string word,kind;unsigned duration_ms=0;}audio_cue_;
 unsigned audio_position_=0,page_=0,text_window_page_=0;
 struct{int count()const{return 1;}}text_window_;
 bool active()const{return root_!=nullptr;}bool Centered()const{return centered;}
''' + method + r'''
};
int main(){
 Probe view;
 assert(view.Status()=="{}"&&!accepted&&widget_reads==0);
 Widget root{0},title{30},viewport{43};
 view.root_=&root;view.title_=&title;view.text_viewport_=&viewport;
 assert(view.Status()=="{}"&&accepted&&widget_reads==2);
 // Clear removes the root; cached child pointers must not be dereferenced.
 view.root_=nullptr;view.title_=nullptr;view.text_viewport_=nullptr;
 assert(view.Status()=="{}"&&!accepted&&widget_reads==2);
 view.centered=false;
 assert(view.Status()=="{}"&&!accepted&&widget_reads==2);
}
'''
        with tempfile.TemporaryDirectory() as temporary:
            code=Path(temporary)/'status.cc';binary=Path(temporary)/'status'
            code.write_text(source,encoding='utf8')
            result=subprocess.run(compiler+['-std=c++17',str(code),'-o',str(binary)],capture_output=True,text=True,timeout=120)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            result=subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)

    def test_camera_preview_fits_circle_and_averages_padded_rgb565_pixels_once(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not shutil.which(compiler[0]): self.skipTest('requires host C++17 compiler')
        source = r'''
#include "main/boards/espressif/esp-vocat-s31/s31_preview_pixels.h"
#include <cassert>
#include <vector>
int main(){
  assert(s31::PreviewSize(640,480)==std::make_pair(size_t{280},size_t{210}));
  assert(s31::PreviewSize(160,120)==std::make_pair(size_t{160},size_t{120}));
  assert(s31::PreviewSize(1280,720)==std::make_pair(size_t{280},size_t{157}));
  assert(s31::kPreviewWidth*s31::kPreviewWidth+s31::kPreviewHeight*s31::kPreviewHeight<360*360);
  assert(s31::PreviewSize(0,480).first==0&&s31::PreviewSize(1281,720).first==0);
  constexpr size_t width=560,height=420,stride=width*2+16;
  std::vector<uint8_t> input(stride*height,0x55);
  for(size_t y=0;y<height;++y)for(size_t x=0;x<width;++x){
    uint16_t color=x<width/2?0xf800:0x001f;
    input[y*stride+x*2]=uint8_t(color);input[y*stride+x*2+1]=uint8_t(color>>8);
  }
  auto original=input;std::vector<uint16_t> output(280*210);
  assert(s31::ResizePreview(input.data(),input.size(),width,height,stride,output.data(),280,210));
  for(size_t y=0;y<210;++y)for(size_t x=0;x<280;++x)
    assert(output[y*280+x]==(x<140?0xf800:0x001f));
  assert(input==original);
  assert(!s31::ResizePreview(input.data(),input.size()-1,width,height,stride,output.data(),280,210));
  assert(!s31::ResizePreview(input.data(),input.size(),width,height,width*2-1,output.data(),280,210));
  assert(!s31::ResizePreview(input.data(),input.size(),width,height,stride,output.data(),281,210));
  const uint8_t checker[]={0,0,255,255,255,255,0,0};uint16_t averaged=0;
  assert(s31::ResizePreview(checker,8,2,2,4,&averaged,1,1)&&averaged==0x8410);
  assert(!s31::ResizePreview(checker,8,2,2,4,&averaged,0,1));
}
'''
        with tempfile.TemporaryDirectory() as temporary:
            folder=Path(temporary);code=folder/'pixels.cc';binary=folder/'pixels'
            code.write_text(source,encoding='utf8')
            result=subprocess.run(compiler+['-std=c++17','-I',str(ROOT),str(code),'-o',str(binary)],
                                  capture_output=True,text=True,timeout=120)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            result=subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)

    def test_large_text_windows_cover_all_lines_and_follow_audio(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not shutil.which(compiler[0]): self.skipTest('requires host C++17 compiler')
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            source = folder/'windows.cc'
            source.write_text(r'''
#include "main/boards/espressif/esp-sparkbot/learning_text_window.h"
#include <cassert>
#include <cstdint>
int main() {
    sparkbot::LearningTextWindow windows;
    windows.Configure(43 * 11, 43, 188);
    assert(windows.height() == 172 && windows.count() == 3);
    for (unsigned line = 0; line < 11; ++line) {
        const unsigned page = line / 4;
        const int local = int(line * 43) - windows.Offset(page);
        assert(local >= 0 && local + 43 <= windows.height());
    }
    assert(windows.Offset(99) == 344);
    assert(windows.ForAudio(0, 12000) == 0);
    assert(windows.ForAudio(3999, 12000) == 0);
    assert(windows.ForAudio(4000, 12000) == 1);
    assert(windows.ForAudio(8000, 12000) == 2);
    assert(windows.ForAudio(12000, 12000) == 2);
    assert(windows.ForAudio(UINT32_MAX, UINT32_MAX) == 2);
    assert(windows.ForAudio(500, 0) == 0);
    assert(windows.ForAudio(6500, 0) == 1);
    assert(windows.ForAudio(13000, 0) == 2);
    assert(windows.ForAudio(UINT32_MAX, 0) == 2);
    windows.Configure(172, 43, 188);
    assert(windows.count() == 1);
    windows.Configure(173, 43, 188);
    assert(windows.count() == 2);
    windows.Configure(0, 0, 0);
    assert(windows.height() == 1 && windows.count() == 1);
}
''', encoding='utf8')
            binary = folder/'windows.exe'
            result = subprocess.run(compiler + ['-std=c++17', '-I', str(ROOT), str(source),
                                    '-o', str(binary)], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_native_layout_black_text_and_last_completed_animation_frame(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not shutil.which(compiler[0]): self.skipTest('requires host C++17 compiler')
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            (folder/'lvgl.h').write_text(r'''
#pragma once
#include <cstdint>
using lv_style_selector_t=int;using lv_color_t=uint32_t;
struct lv_font_t{};inline lv_font_t default_font;
#define LV_FONT_DEFAULT (&default_font)
struct lv_obj_t{int x=0,y=0,w=0,h=0,line=0,scale=256;uint32_t fg=1,bg=1;};
inline uint32_t lv_color_hex(uint32_t c){return c;}inline uint32_t lv_color_black(){return 0;}
inline bool lv_color_eq(uint32_t a,uint32_t b){return a==b;}
inline void lv_obj_set_size(lv_obj_t*o,int w,int h){o->w=w;o->h=h;}
inline void lv_obj_set_pos(lv_obj_t*o,int x,int y){o->x=x;o->y=y;}
inline void lv_obj_set_width(lv_obj_t*o,int w){o->w=w;}
inline void lv_obj_set_height(lv_obj_t*o,int h){o->h=h;}
inline void lv_obj_set_style_pad_all(lv_obj_t*,int,int){}
inline void lv_obj_set_style_radius(lv_obj_t*,int,int){}
inline void lv_obj_set_style_line_width(lv_obj_t*o,int n,int){o->line=n;}
inline void lv_obj_set_style_text_color(lv_obj_t*o,uint32_t c,int){o->fg=c;}
inline void lv_obj_set_style_line_color(lv_obj_t*o,uint32_t c,int){o->fg=c;}
inline void lv_obj_set_style_bg_color(lv_obj_t*o,uint32_t c,int){o->bg=c;}
inline void lv_obj_set_style_text_font(lv_obj_t*,const lv_font_t*,int){}
inline void lv_image_set_src(lv_obj_t*,const void*){}
inline void lv_image_set_scale(lv_obj_t*o,int n){o->scale=n;}
inline void lv_image_set_antialias(lv_obj_t*,bool){}
''')
            actual=(ROOT.parent/'shared/s31_display.c').read_text(encoding='utf8')
            functions='\n'.join(definition(actual, signature) for signature in (
                'uint32_t s31_display_presented_revision(', 'bool s31_display_has_presented(',
                'esp_err_t s31_display_copy_snapshot('))
            source=r'''
#include "main/boards/espressif/esp-sparkbot/learning_layout.h"
#include <cassert>
#include <cstring>
struct Probe: sparkbot::LearningLayout{
  using LearningLayout::LearningLayout;using LearningLayout::lv_obj_set_pos;
  using LearningLayout::lv_obj_set_size;using LearningLayout::lv_obj_set_style_text_color;
  using LearningLayout::lv_obj_set_style_bg_color;using LearningLayout::lv_obj_set_style_line_width;
};
using esp_err_t=int;constexpr int ESP_OK=0,ESP_ERR_INVALID_ARG=1,ESP_ERR_INVALID_STATE=2;
constexpr int S31_LCD_WIDTH=2,S31_LCD_HEIGHT=2;
#define ESP_RETURN_ON_FALSE(c,e,...) do{if(!(c))return e;}while(0)
#define ESP_RETURN_ON_ERROR(c,...) do{int e=(c);if(e)return e;}while(0)
uint32_t presented_revision=0;bool capture_ready=true;
void*graphics=reinterpret_cast<void*>(1);int locks=0;
uint8_t mirror[8]={1,2,3,4,5,6,7,8};uint8_t*capture_pixels=mirror;
int gfx_emote_lock(void*){assert(!locks);++locks;return 0;}
int gfx_emote_unlock(void*){assert(locks);--locks;return 0;}
'''+functions+r'''
int main(){
  Probe original(240),native(360),compact(240,true),large(252,true);lv_obj_t old{},screen{},safe{},bigger{};
  original.lv_obj_set_pos(&old,-9,24);original.lv_obj_set_size(&old,240,216);
  assert(old.x==-9&&old.y==24&&old.w==240&&old.h==216);
  original.lv_obj_set_style_text_color(&old,0x23395d,0);assert(old.fg==0x23395d);
  native.lv_obj_set_pos(&screen,8,24);native.lv_obj_set_size(&screen,240,216);
  assert(screen.x==12&&screen.y==36&&screen.w==360&&screen.h==324);
  native.lv_obj_set_style_text_color(&screen,0xff0000,0);assert(screen.fg==0);
  native.lv_obj_set_style_bg_color(&screen,0x386bff,0);assert(screen.bg==0xcbd5e1);
  native.lv_obj_set_style_line_width(&screen,4,0);assert(screen.line==6);
  compact.lv_obj_set_size(&safe,240,216);assert(safe.w==240&&safe.h==216);
  compact.lv_obj_set_style_text_color(&safe,0xff0000,0);assert(safe.fg==0);
  large.lv_obj_set_size(&bigger,240,216);assert(bigger.w==252&&bigger.h==227);
  large.lv_obj_set_style_text_color(&bigger,0xff0000,0);assert(bigger.fg==0);
  assert(!s31_display_has_presented(0)&&!s31_display_has_presented(5));
  presented_revision=5;assert(s31_display_has_presented(5));
  for(presented_revision=6;presented_revision<200;++presented_revision)assert(s31_display_has_presented(5));
  assert(!s31_display_has_presented(201));
  uint8_t copy[8]={};assert(s31_display_copy_snapshot(copy,8)==ESP_OK);
  const uint8_t little_endian[8]={2,1,4,3,6,5,8,7};
  assert(!locks&&std::memcmp(copy,little_endian,8)==0);
  capture_ready=false;assert(s31_display_copy_snapshot(copy,8)==ESP_ERR_INVALID_STATE&&!locks);
  assert(s31_display_copy_snapshot(copy,7)==ESP_ERR_INVALID_ARG);
}
'''
            code=folder/'native.cc';code.write_text(source,encoding='utf8')
            binary=folder/'native'
            result=subprocess.run(compiler+['-std=c++17','-I',str(folder),'-I',str(ROOT),str(code),'-o',str(binary)],capture_output=True,text=True,timeout=120)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            result=subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)

    def test_rgb565_known_colors_reach_panel_in_wire_order_and_snapshot_roundtrips(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not shutil.which(compiler[0]): self.skipTest('requires host C++17 compiler')
        actual = (ROOT.parent/'shared/s31_display.c').read_text(encoding='utf8')
        functions = '\n'.join(definition(actual, signature) for signature in (
            'esp_err_t s31_display_submit_learning(', 'static bool flush_done(',
            'static void flush_pixels(', 'esp_err_t s31_display_copy_snapshot('))
        source = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
using esp_err_t=int;using gfx_obj_t=void;using gfx_disp_t=void;
using esp_lcd_panel_io_handle_t=void*;struct esp_lcd_panel_io_event_data_t{};
constexpr int ESP_OK=0,ESP_ERR_INVALID_ARG=1,ESP_ERR_INVALID_STATE=2,ESP_ERR_NO_MEM=3;
constexpr int S31_LCD_WIDTH=4,S31_LCD_HEIGHT=1,MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2;
constexpr int C_ARRAY_HEADER_MAGIC=1,GFX_COLOR_FORMAT_RGB565=1,GFX_IMG_SRC_TYPE_IMAGE_DSC=1;
#define ESP_RETURN_ON_FALSE(c,e,...) do{if(!(c))return e;}while(0)
#define ESP_RETURN_ON_ERROR(c,...) do{int e=(c);if(e)return e;}while(0)
#define ESP_LOGE(...)
struct CAllocation {
  void* memory;
  operator uint16_t*() const{return static_cast<uint16_t*>(memory);}
  operator uint8_t*() const{return static_cast<uint8_t*>(memory);}
};
CAllocation heap_caps_malloc(size_t n,int){return {std::malloc(n)};}
CAllocation heap_caps_calloc(size_t n,size_t s,int){return {std::calloc(n,s)};}
struct gfx_image_dsc_t{struct{int magic,cf,w,h,stride;}header;size_t data_size;const uint8_t*data;};
struct gfx_img_src_t{int type;const void*data;};
void*graphics=reinterpret_cast<void*>(1),*display=graphics,*panel=graphics,*animation=graphics;
gfx_obj_t*learning_image=nullptr;gfx_image_dsc_t learning_descriptor{};
uint16_t*learning_pixels=nullptr;uint8_t*capture_pixels=nullptr;
bool learning_active=false,power_save=false,pending_last_strip=false,capture_ready=false;
uint32_t learning_revision=0,presented_revision=0,pending_revision=0,flushes=0;
int locks=0,transfers=0,completions=0;
const uint8_t expected_wire[]={0xf8,0x00,0x07,0xe0,0x00,0x1f,0x12,0x34};
int gfx_emote_lock(void*){assert(!locks);++locks;return 0;}
int gfx_emote_unlock(void*){assert(locks);--locks;return 0;}
int gfx_anim_stop(void*){return 0;}int gfx_anim_start(void*){return 0;}
void*gfx_img_create(void*){return graphics;}void gfx_obj_set_visible(void*,bool){}
void gfx_obj_set_pos(void*,int,int){}void gfx_obj_set_size(void*,int,int){}
int gfx_img_set_src_desc(void*,const gfx_img_src_t*s){
  auto*d=static_cast<const gfx_image_dsc_t*>(s->data);
  assert(d->header.stride==8&&d->data_size==8);
  assert(std::memcmp(d->data,expected_wire,8)==0);return 0;
}
uint32_t s31_display_learning_revision(){return learning_revision;}
void gfx_disp_flush_ready(void*,bool){++completions;}
int esp_lcd_panel_draw_bitmap(void*,int x1,int y1,int x2,int y2,const void*p){
  assert(x1==0&&y1==0&&x2==4&&y2==1);
  assert(std::memcmp(p,expected_wire,8)==0);++transfers;return 0;
}
'''+functions+r'''
int main(){
  const uint16_t cpu_pixels[]={0xf800,0x07e0,0x001f,0x1234};
  const uint16_t saved[]={0xf800,0x07e0,0x001f,0x1234};
  assert(s31_display_submit_learning(cpu_pixels,4,1)==ESP_OK);
  assert(std::memcmp(cpu_pixels,saved,8)==0&&learning_active&&learning_revision==1);
  // GFX's opaque RGB565 image renderer copies source bytes directly to its strip.
  flush_pixels(display,0,0,4,1,learning_pixels);
  assert(transfers==1&&!capture_ready&&presented_revision==0);
  uint8_t snapshot[8]{};
  assert(s31_display_copy_snapshot(snapshot,8)==ESP_ERR_INVALID_STATE);
  flush_done(nullptr,nullptr,display);
  assert(completions==1&&capture_ready&&presented_revision==1);
  assert(s31_display_copy_snapshot(snapshot,8)==ESP_OK);
  assert(std::memcmp(snapshot,cpu_pixels,8)==0);
  std::free(learning_pixels);std::free(capture_pixels);
}
'''
        with tempfile.TemporaryDirectory() as temporary:
            folder=Path(temporary);code=folder/'wire.cc';binary=folder/'wire'
            code.write_text(source,encoding='utf8')
            result=subprocess.run(compiler+['-std=c++17',str(code),'-o',str(binary)],
                                  capture_output=True,text=True,timeout=120)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            result=subprocess.run([str(binary)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
