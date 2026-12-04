"""Exercise ES8389 clock selection and real PCM methods with failed device I/O."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class Es8389AudioCodecTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            raise unittest.SkipTest("requires a host C++17 compiler")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        folder = Path(cls.tmp.name)
        wrapper = (ROOT / "main/audio/codecs/es8389_audio_codec.cc").read_text(encoding="utf-8")
        base = (ROOT / "main/audio/audio_codec.cc").read_text(encoding="utf-8")
        driver_dir = ROOT / "managed_components/espressif__esp_codec_dev/device/es8389"
        if not (driver_dir / "es8389.c").exists():
            raise unittest.SkipTest("requires the resolved esp_codec_dev component")
        driver = (driver_dir / "es8389.c").read_text(encoding="utf-8")
        table_start = driver.index("struct _coeff_div {")
        table_end = driver.index("};", driver.index("coeff_div[]")) + 2
        config_start = wrapper.index("es8389_codec_cfg_t es8389_cfg = {};")
        config_end = wrapper.index("codec_if_ = es8389_codec_new", config_start)
        reference_start = wrapper.index("input_reference_ =")
        reference_end = wrapper.index(";", reference_start) + 1
        platform = r'''
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "es8389_reg.h"
constexpr int ESP_CODEC_DEV_OK=0, ESP_CODEC_DEV_NOT_SUPPORT=-1, ESP_CODEC_DEV_WRITE_FAIL=-2;
#define ESP_LOGE(...) ((void)0)
struct Gain { double pa_voltage=0, codec_dac_voltage=0; };
struct es8389_codec_cfg_t {
    void *ctrl_if=nullptr, *gpio_if=nullptr;
    int codec_mode=0, pa_pin=0;
    bool use_mclk=false, no_dac_ref=false;
    Gain hw_gain;
};
constexpr int ESP_CODEC_DEV_WORK_MODE_BOTH=3;
constexpr int GPIO_NUM_NC=-1;
struct FakeCheckedIo { void* control(){return nullptr;} };
struct audio_codec_es8389_t { bool no_dac_ref=false; };
uint8_t registers[256] = {};
int es8389_write_reg(audio_codec_es8389_t*, int reg, int val) {
    registers[reg]=val; return 0;
}
int es8389_update_bits(audio_codec_es8389_t*, int reg, int mask, int val) {
    registers[reg]=(registers[reg]&~mask)|(val&mask); return 0;
}
int io_result=0, reads=0, writes=0;
std::vector<int16_t> written;
int esp_codec_dev_read(void*, void* data, int bytes) {
    ++reads;
    std::fill_n(static_cast<int16_t*>(data), bytes/2, int16_t(1234));
    return io_result;
}
int esp_codec_dev_write(void*, void* data, int bytes) {
    ++writes;
    auto* pcm=static_cast<int16_t*>(data);
    written.assign(pcm, pcm+bytes/2);
    return io_result;
}
class AudioCodec {
public:
    bool InputData(std::vector<int16_t>&);
    virtual int Read(int16_t*,int)=0;
};
class Es8389AudioCodec : public AudioCodec {
public:
    bool input_enabled_=false, output_enabled_=false;
    int output_channels_=2;
    void *input_dev_=nullptr, *output_dev_=nullptr;
    int Read(int16_t*,int) override;
    int Write(const int16_t*,int);
};
'''
        config = r'''
es8389_codec_cfg_t wrapper_config(bool use_mclk) {
    void *ctrl_if_=nullptr, *gpio_if_=nullptr;
    FakeCheckedIo checked;auto* checked_io_=&checked;
    int pa_pin=2;
    bool input_reference_=true;
'''
        config += wrapper[reference_start:reference_end] + "\n"
        config += wrapper[config_start:config_end] + "return es8389_cfg;\n}\n"
        actual = "\n".join((
            definition(base, "bool AudioCodec::InputData("),
            definition(wrapper, "int Es8389AudioCodec::Read("),
            definition(wrapper, "int Es8389AudioCodec::Write("),
            driver[table_start:table_end],
            definition(driver, "static int get_coeff("),
            definition(driver, "static int es8389_config_sample("),
        ))
        scenarios = r'''
int main(int argc, char** argv) {
    assert(argc==2);
    std::string scenario=argv[1];
    Es8389AudioCodec codec;
    std::vector<int16_t> pcm={-32768,-42,0,23,32767};
    if (scenario=="disabled") {
        assert(!codec.InputData(pcm) && codec.Write(pcm.data(),pcm.size())==0);
        assert(reads==0 && writes==0);
    } else if (scenario=="read_failure") {
        codec.input_enabled_=true; io_result=-5;
        assert(!codec.InputData(pcm) && reads==1);
    } else if (scenario=="read_success") {
        codec.input_enabled_=true;
        assert(codec.InputData(pcm) && reads==1);
        assert(pcm==std::vector<int16_t>(5,1234));
    } else if (scenario=="write_failure") {
        codec.output_enabled_=true; io_result=-6;
        for (int channels : {1,2}) {
            codec.output_channels_=channels;
            assert(codec.Write(pcm.data(),pcm.size())==0);
        }
        assert(writes==2);
    } else if (scenario=="write_success") {
        codec.output_enabled_=true;
        assert(codec.Write(pcm.data(),pcm.size())==5);
        assert((written==std::vector<int16_t>{-32768,-32768,-42,-42,0,0,23,23,32767,32767}));
        codec.output_channels_=1;
        assert(codec.Write(pcm.data(),pcm.size())==5 && written==pcm);
    } else if (scenario=="empty") {
        codec.input_enabled_=codec.output_enabled_=true;
        for (int count : {0,-1}) {
            assert(codec.Read(nullptr,count)==0 && codec.Write(nullptr,count)==0);
        }
        assert(reads==0 && writes==0);
    } else if (scenario=="clock") {
        auto cfg=wrapper_config(false);
        assert(!cfg.use_mclk && cfg.no_dac_ref);
        assert(cfg.pa_pin==GPIO_NUM_NC);
        assert(wrapper_config(true).no_dac_ref);
        audio_codec_es8389_t hw{cfg.no_dac_ref};
        assert(es8389_config_sample(&hw,16000,16)==0);
        // The physical 16-bit, two-slot bus has 32 BCLKs per 16 kHz frame.
        int expected=get_coeff(512000,32);
        assert(expected>=0);
        assert(registers[0x04]==coeff_div[expected].Reg0x04);
        assert(registers[0x05]==coeff_div[expected].Reg0x05);
        assert(registers[0x06]==coeff_div[expected].Reg0x06);
        assert(registers[0x07]==coeff_div[expected].Reg0x07);
    } else { return 2; }
}
'''
        source = folder / "codec.cc"
        source.write_text(platform + config + actual + scenarios, encoding="utf-8")
        cls.binary = folder / ("codec.exe" if os.name == "nt" else "codec")
        result = subprocess.run(compiler + ["-std=c++17", "-I", str(driver_dir), str(source),
                                           "-o", str(cls.binary)],
                                capture_output=True, text=True, timeout=180)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def check(self, scenario):
        result = subprocess.run([str(self.binary), scenario], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_disabled_io_does_not_report_samples(self): self.check("disabled")
    def test_failed_capture_is_rejected_by_input_data(self): self.check("read_failure")
    def test_successful_capture_reaches_input_data(self): self.check("read_success")
    def test_failed_mono_and_stereo_writes_report_no_samples(self): self.check("write_failure")
    def test_playback_preserves_mono_and_stereo_sample_order(self): self.check("write_success")
    def test_empty_and_negative_lengths_do_not_touch_the_device(self): self.check("empty")
    def test_driver_clock_coefficients_match_512khz_bus(self): self.check("clock")
