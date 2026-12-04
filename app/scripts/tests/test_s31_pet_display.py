"""Run actual S31 receipt, display-completion and name methods on a host."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT=Path(__file__).resolve().parents[2]
DISPLAY=ROOT/'main/boards/espressif/esp-vocat-s31/s31_learning_display.cc'


class S31PetDisplayTests(unittest.TestCase):
    def run_cpp(self,source):
        compiler=shlex.split(os.environ.get('CXX','c++'))
        if not shutil.which(compiler[0]):self.skipTest('host C++17 compiler required')
        with tempfile.TemporaryDirectory() as temp:
            code=Path(temp)/'probe.cc';exe=Path(temp)/'probe.exe'
            code.write_text(source,encoding='utf8')
            built=subprocess.run(compiler+['-std=c++17','-I',str(ROOT),str(code),'-o',str(exe)],capture_output=True,text=True,timeout=120)
            self.assertEqual(built.returncode,0,built.stdout+built.stderr)
            ran=subprocess.run([str(exe)],capture_output=True,text=True,timeout=15)
            self.assertEqual(ran.returncode,0,ran.stdout+ran.stderr)

    def method(self,signature):
        return definition(DISPLAY.read_text('utf8'),signature).replace('S31LearningDisplay::','')

    def test_elapsed_time_without_presented_animation_never_completes(self):
        self.run_cpp(r'''
#include "main/boards/espressif/esp-sparkbot/pet_progress.h"
#include "main/boards/espressif/esp-sparkbot/pet_assets.h"
#include <cassert>
using std::uint32_t;
constexpr int kDeviceStateListening=1,kDeviceStateSpeaking=2,kDeviceStateIdle=3;
struct Application{int state=1;static Application& GetInstance(){static Application a;return a;}int GetDeviceState(){return state;}};
uint32_t now=0;bool presented=false;int food_y=0;
uint32_t lv_tick_get(){return now;}uint32_t lv_tick_elaps(uint32_t then){return now-then;}
uint32_t s31_display_learning_revision(){return 8;}bool s31_display_has_presented(uint32_t){return presented;}
constexpr int LV_OBJ_FLAG_HIDDEN=1;void lv_obj_add_flag(void*,int){}void lv_obj_set_y(void*,int y){food_y=y;}
struct Probe{
 sparkbot::PetProgress pet_;void* pet_root_=this;void* pet_food_=this;
 unsigned pet_frame_count_=0;uint32_t pet_first_revision_=7;bool pet_display_confirmed_=false;
 int commits=0;bool cleared=false;
 void CancelPetLocked(){pet_.Cancel();pet_root_=nullptr;}
 bool PersistPetReceipt(){++commits;return true;}void ClearPetLocked(){cleared=true;pet_root_=nullptr;}
''' + self.method('void S31LearningDisplay::TickPetLocked()') + r'''
};
int main(){
 Probe p;assert(p.pet_.Start(std::string(32,'a'),0));
 now=380;p.TickPetLocked();assert(food_y<202&&food_y>148);assert(p.pet_.status=="STARTED");
 now=3000;p.pet_frame_count_=3;p.TickPetLocked();assert(p.pet_.status=="STARTED"&&!p.cleared&&!p.pet_display_confirmed_);
 presented=true;p.pet_frame_count_=1;p.TickPetLocked();assert(p.pet_.status=="STARTED");
 p.pet_frame_count_=2;p.TickPetLocked();assert(p.pet_.status=="COMPLETED"&&p.pet_display_confirmed_&&p.cleared&&p.commits==1);
 Probe failed;assert(failed.pet_.Start(std::string(32,'b'),0));presented=false;now=8000;failed.TickPetLocked();assert(failed.pet_.status=="INTERRUPTED"&&!failed.pet_display_confirmed_);
 Probe stopped;assert(stopped.pet_.Start(std::string(32,'c'),now));Application::GetInstance().state=kDeviceStateIdle;stopped.TickPetLocked();assert(stopped.pet_.status=="INTERRUPTED");
}
''')

    def test_atomic_receipt_and_legacy_migration_do_not_mix_ids_after_power_loss(self):
        self.run_cpp(r'''
#include "main/boards/espressif/esp-sparkbot/pet_progress.h"
#include <cassert>
#include <map>
#include <vector>
using esp_err_t=int;using nvs_handle_t=int;constexpr int ESP_OK=0,NVS_READWRITE=1;
std::map<std::string,std::string> storage;std::vector<std::string> keys;bool commit_ok=true;
int nvs_open(const char*,int,int* handle){*handle=1;return 0;}
int nvs_set_str(int,const char* key,const char* value){keys.push_back(key);storage[key]=value;return 0;}
int nvs_commit(int){return commit_ok?0:-1;}void nvs_close(int){}
struct Settings{explicit Settings(const char*){}std::string GetString(const char* key){return storage[key];}};
struct Probe{sparkbot::PetProgress pet_;bool pet_loaded_=false;std::string pet_persisted_;
''' + self.method('void S31LearningDisplay::LoadPetReceipt()') + '\n' + self.method('bool S31LearningDisplay::PersistPetReceipt()') + r'''
};
int main(){
 const std::string old_id(32,'a'),new_id(32,'b');storage["id"]=old_id;storage["status"]="COMPLETED";
 Probe p;p.LoadPetReceipt();assert(p.pet_.Query(old_id)=="COMPLETED");assert(p.PersistPetReceipt());assert(storage["receipt"]==old_id+":COMPLETED");
 assert(storage["id"]==old_id&&storage["status"]=="COMPLETED");
 assert(p.pet_.Start(new_id,0));commit_ok=false;assert(!p.PersistPetReceipt());
 assert(p.pet_persisted_==old_id+":COMPLETED");assert(storage["receipt"]==new_id+":STARTED");
 Probe reboot;reboot.LoadPetReceipt();assert(reboot.pet_.Query(new_id)=="UNKNOWN");assert(reboot.pet_.Query(old_id)=="UNKNOWN");assert(!reboot.pet_.Start(new_id,100));
 commit_ok=true;assert(p.PersistPetReceipt());const auto count=keys.size();assert(p.PersistPetReceipt()&&keys.size()==count);
 assert(p.pet_.Tick(3000,2720));assert(p.PersistPetReceipt());Probe completed;completed.LoadPetReceipt();assert(completed.pet_.Query(new_id)=="COMPLETED");
 for(const auto& key:keys)assert(key=="receipt");
}
''')

    def test_name_validation_and_updates_do_not_write_private_name_to_nvs(self):
        self.run_cpp(r'''
#include <algorithm>
#include <string>
#include <cassert>
struct DisplayLockGuard{explicit DisplayLockGuard(void*){}explicit operator bool(){return true;}};
struct Probe{std::string pet_name_="元仔";
''' + self.method('bool S31LearningDisplay::SetPetName(const std::string& name)') + r'''
};
int main(){Probe p;assert(p.SetPetName("星仔")&&p.pet_name_=="星仔");assert(!p.SetPetName(" "));assert(!p.SetPetName("bad\nname"));assert(!p.SetPetName(std::string(49,'a')));assert(p.pet_name_=="星仔");}
''')

    def test_covered_lesson_is_not_ready_until_restored_frame_reaches_lcd(self):
        self.run_cpp(r'''
#include <string>
#include <memory>
#include <cstring>
#include <cstdlib>
#include <cassert>
#include <cstdint>
using std::uint32_t;
bool ready=false,covered=false;uint32_t queued=10,presented=10;
struct cJSON{};cJSON* cJSON_Parse(const char*){return new cJSON;}
void cJSON_AddNumberToObject(cJSON*,const char*,double){}
void cJSON_AddBoolToObject(cJSON*,const char* key,bool v){if(std::string(key)=="lcdReady")ready=v;if(std::string(key)=="coveredByPet")covered=v;}
char* cJSON_PrintUnformatted(cJSON*){return ::strdup("{}");}void cJSON_free(void* p){free(p);}void cJSON_Delete(cJSON* p){delete p;}
struct DisplayLockGuard{explicit DisplayLockGuard(void*){}explicit operator bool(){return true;}};
void lv_obj_delete(void*){}void lv_obj_remove_flag(void*,int){}constexpr int LV_OBJ_FLAG_HIDDEN=1;
void lv_refr_now(void*){++queued;}void s31_display_clear_learning(){}void s31_display_set_emotion(const char*){}
uint32_t s31_display_learning_revision(){return queued;}uint32_t s31_display_presented_revision(){return presented;}
bool s31_display_has_presented(uint32_t revision){return revision&&presented>=revision;}unsigned s31_display_flush_count(){return 1;}
struct Probe{
 struct {bool active(){return true;}std::string Status(){return "{}";}}learning_;
 std::unique_ptr<int> pet_gif_;void* pet_root_=this;void* pet_face_=this;void* pet_food_=this;
 void* display_=this;void* status_label_=this;std::string last_emotion_="neutral";
 uint32_t first_card_revision_=10;static constexpr int kContentInset=54,kContentSize=252;
''' + self.method('void S31LearningDisplay::ClearPetLocked()') + '\n' + self.method('std::string S31LearningDisplay::LearningCardStatus()') + r'''
};
int main(){Probe p;p.LearningCardStatus();assert(covered&&!ready);p.ClearPetLocked();assert(!p.pet_root_&&p.first_card_revision_==11);p.LearningCardStatus();assert(!covered&&!ready);presented=11;p.LearningCardStatus();assert(ready&&!covered);}
''')
