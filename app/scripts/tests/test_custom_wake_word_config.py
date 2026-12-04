"""Run the actual configuration/initialization methods against model failure cases."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class CustomWakeWordConfigTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest("requires a host C++17 compiler and cJSON")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        folder = Path(cls.tmp.name)
        source = (ROOT / "main/audio/wake_words/custom_wake_word.cc").read_text(encoding="utf-8")
        actual = "\n".join(definition(source, item) for item in (
            "bool CustomWakeWord::ParseWakenetModelConfig()",
            "bool CustomWakeWord::Initialize(",
            "std::vector<std::string> CustomWakeWord::GetWakeWords() const",
        ))
        platform = r'''
#include <cjson/cJSON.h>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>
#include "main/audio/wake_words/wake_preroll.h"
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define CONFIG_SEND_WAKE_WORD_DATA 0
#define CONFIG_CUSTOM_WAKE_WORD "yuan zai"
#define CONFIG_CUSTOM_WAKE_WORD_DISPLAY "元仔"
#define CONFIG_CUSTOM_WAKE_WORD_THRESHOLD 20
#define ESP_MN_PREFIX "mn"
#define ESP_MN_MAX_PHRASE_NUM 400
#define ESP_MN_MAX_PHRASE_LEN 63
#define ESP_MN_MIN_PHRASE_LEN 2
#define ESP_OK 0
std::string scenario;
struct Assets {
    std::string json;
    static Assets& GetInstance() { static Assets assets; return assets; }
    bool GetAssetData(const char*, void*& ptr, size_t& size) {
        if (scenario == "missing_index") return false;
        ptr=json.data(); size=json.size(); return true;
    }
};
struct AudioCodec {
    int wake_word_window_ms() { return scenario=="long_window" ? 6000 : scenario=="invalid_window" ? 999 : 0; }
    bool use_wake_word_frontend() { return false; }
    bool align_wake_word_window() { return false; }
    float wake_word_max_gain() { return 1; }
    int wake_word_compression_gain_db() { return 9; }
    bool use_fixed_wake_word_gain() { return false; }
    bool use_wake_word_noise_suppression() { return true; }
};
struct srmodel_list_t { int num=1; } models;
struct Model {} model;
int destroyed=0;
struct MultiNet {
    Model* create(const char*, int window) {
        assert(window==(scenario=="long_window" ? 6000 : scenario=="resource_window" ? 4500 : 3000));
        return scenario=="create" ? nullptr : &model;
    }
    void destroy(Model*) { ++destroyed; }
    int get_samp_chunksize(Model*) { return scenario=="chunk" ? 0 : 512; }
    void set_det_threshold(Model*, float value) { assert(value>0 && value<1); }
    void print_active_speech_commands(Model*) {}
} detector;
struct Frontend { bool Initialize(int, bool = false, bool = true) { return false; } };
srmodel_list_t* esp_srmodel_init(const char*) { return &models; }
char* esp_srmodel_filter(srmodel_list_t*, const char*, const char*) {
    return scenario=="no_model" ? nullptr : const_cast<char*>("mn7_cn");
}
MultiNet* esp_mn_handle_from_name(const char*) { return scenario=="interface" ? nullptr : &detector; }
int esp_mn_commands_clear() { return scenario=="clear" ? -1 : ESP_OK; }
int esp_mn_commands_add(int id, const char* text) {
    assert(id==1 && std::string(text)=="yuan zai");
    return scenario=="add" ? -1 : ESP_OK;
}
void* esp_mn_commands_update() { return scenario=="update" ? &model : nullptr; }
class CustomWakeWord {
public:
    struct Command { std::string command, text, action; };
    bool ParseWakenetModelConfig();
    bool Initialize(AudioCodec*, srmodel_list_t*);
    std::vector<std::string> GetWakeWords() const;
    AudioCodec* codec_=nullptr;
    srmodel_list_t* models_=nullptr;
    bool owns_models_=false;
    MultiNet* multinet_=nullptr;
    Model* multinet_model_data_=nullptr;
    char* mn_name_=nullptr;
    std::string language_="cn";
    int duration_=3000;
    float threshold_=0.2f;
    std::deque<Command> commands_;
    std::vector<int16_t> input_buffer_, gain_buffer_;
    WakePreroll detector_preroll_;
    bool align_speech_window_=false;
    Frontend frontend_;
    uint32_t max_input_gain_q8_=256;
};
'''
        driver = r'''
int main(int argc,char** argv) {
    assert(argc==2); scenario=argv[1];
    auto* root=cJSON_Parse(R"({"multinet_model":{"language":"cn","duration":3000,"threshold":0.2,
        "commands":[{"command":"yuan zai","text":"元仔","action":"wake"}]}})");
    auto* config=cJSON_GetObjectItem(root,"multinet_model");
    auto* commands=cJSON_GetObjectItem(config,"commands");
    auto* command=cJSON_GetArrayItem(commands,0);
    if(scenario=="threshold") cJSON_ReplaceItemInObject(config,"threshold",cJSON_CreateNumber(0));
    if(scenario=="duration") cJSON_ReplaceItemInObject(config,"duration",cJSON_CreateNumber(1e30));
    if(scenario=="resource_window") cJSON_ReplaceItemInObject(config,"duration",cJSON_CreateNumber(4500));
    if(scenario=="language") cJSON_ReplaceItemInObject(config,"language",cJSON_CreateString("unknown"));
    if(scenario=="command_length") cJSON_ReplaceItemInObject(command,"command",cJSON_CreateString(std::string(64,'a').c_str()));
    if(scenario=="empty_text") cJSON_ReplaceItemInObject(command,"text",cJSON_CreateString(""));
    if(scenario=="no_wake") cJSON_ReplaceItemInObject(command,"action",cJSON_CreateString("other"));
    if(scenario=="empty_commands") cJSON_DeleteItemFromArray(commands,0);
    if(scenario=="many_commands") for(int i=0;i<400;++i) cJSON_AddItemToArray(commands,cJSON_Duplicate(command,true));
    char* json=cJSON_PrintUnformatted(root); Assets::GetInstance().json=json; cJSON_free(json); cJSON_Delete(root);
    if(scenario=="invalid_json") Assets::GetInstance().json="{";
    AudioCodec codec; CustomWakeWord wake;
    bool ok=wake.Initialize(scenario=="codec" ? nullptr : &codec, scenario=="legacy" ? nullptr : &models);
    if(scenario=="valid" || scenario=="legacy" || scenario=="long_window" || scenario=="resource_window") {
        assert(ok); auto words=wake.GetWakeWords(); assert(words.size()==1 && words[0]=="元仔");
    } else {
        assert(!ok); assert(wake.GetWakeWords().empty());
        if(scenario=="chunk" || scenario=="clear" || scenario=="add" || scenario=="update") {
            assert(destroyed==1 && wake.multinet_model_data_==nullptr);
        }
    }
}
'''
        file = folder / "wake-config.cc"
        file.write_text(platform + actual + driver, encoding="utf-8")
        cls.binary = folder / ("wake-config.exe" if os.name == "nt" else "wake-config")
        run = subprocess.run(compiler + ["-std=c++17", "-I", str(ROOT), str(file), "-lcjson", "-o", str(cls.binary)],
                             capture_output=True, text=True, timeout=120)
        if run.returncode:
            raise AssertionError(run.stdout + run.stderr)

    def test_valid_two_syllable_and_legacy_configuration(self):
        self.check_cases(["valid", "legacy"])

    def test_board_window_override_and_default_resource_window(self):
        self.check_cases(["long_window", "resource_window", "invalid_window"])

    def test_invalid_resource_configuration_fails_without_exposing_wake_words(self):
        self.check_cases(["missing_index", "invalid_json", "threshold", "duration", "language",
                          "command_length", "empty_text", "no_wake", "empty_commands", "many_commands"])

    def test_model_and_registration_failures_release_allocations(self):
        self.check_cases(["codec", "no_model", "interface", "create", "chunk", "clear", "add", "update"])

    def check_cases(self, cases):
        for case in cases:
            with self.subTest(case=case):
                run = subprocess.run([str(self.binary), case], capture_output=True, text=True, timeout=10)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
