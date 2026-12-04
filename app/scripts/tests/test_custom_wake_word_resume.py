"""Exercise real MultiNet control methods with a deterministic host detector."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from wake_frontend_stubs import write_frontend_stubs


ROOT = Path(__file__).resolve().parents[2]


def definition(source, signature):
    start = source.index(signature)
    brace = source.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class CustomWakeWordResumeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest("requires a host C++17 compiler")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        path = Path(cls.tmp.name)
        write_frontend_stubs(path)
        source = (ROOT / "main/audio/wake_words/custom_wake_word.cc").read_text(encoding="utf-8")
        actual = "\n".join(definition(source, signature) for signature in (
            "void CustomWakeWord::Start()", "void CustomWakeWord::Stop()",
            "void CustomWakeWord::FeedMono(", "void CustomWakeWord::FeedSamples("))
        platform = r'''
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "main/audio/wake_words/wake_word_input_gain.h"
#include "main/audio/wake_words/wake_word_frontend.h"
#include "main/audio/signal_level.h"
#include "main/audio/wake_words/wake_speech_window.h"
#include "main/audio/wake_words/wake_preroll.h"
#define CONFIG_SEND_WAKE_WORD_DATA 0
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGD(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
int64_t esp_timer_get_time() { return 0; }
enum esp_mn_state_t { ESP_MN_STATE_DETECTING, ESP_MN_STATE_DETECTED, ESP_MN_STATE_TIMEOUT };
struct esp_mn_results_t {
    int num = 1;
    int command_id[1] = {1};
    const char* string = "test";
    float prob[1] = {0.9f};
};
struct Model {
    bool stale = true;
    int cleans = 0;
    std::vector<int16_t> input;
    std::vector<int> inputs;
    int detects = 0;
    bool acoustic_check = false;
    bool block = false, entered = false, release = false;
    std::mutex mutex;
    std::condition_variable cv;
    esp_mn_results_t results;
};
struct MultiNet {
    int get_samp_chunksize(Model*) { return 4; }
    void clean(Model* model) { model->stale = false; ++model->cleans; }
    esp_mn_state_t detect(Model* model, const int16_t* input) {
        ++model->detects;
        model->input.assign(input, input + 4);
        model->inputs.push_back(input[0]);
        std::unique_lock<std::mutex> lock(model->mutex);
        if (model->block) {
            model->entered = true;
            model->cv.notify_all();
            model->cv.wait(lock, [&] { return model->release; });
        }
        return model->stale || (model->acoustic_check && input[0] <= 500)
                   ? ESP_MN_STATE_DETECTING : ESP_MN_STATE_DETECTED;
    }
    esp_mn_results_t* get_results(Model* model) { return &model->results; }
};
struct Codec { int channels = 1; int input_channels() const { return channels; } };
class CustomWakeWord {
public:
    void Start();
    void Stop();
    void FeedMono(const int16_t*, size_t);
    void FeedSamples(const int16_t*, size_t, bool);
    struct Command { std::string command, text, action; };
    Model model;
    MultiNet detector;
    Codec codec;
    Model* multinet_model_data_ = &model;
    MultiNet* multinet_ = &detector;
    Codec* codec_ = &codec;
    std::atomic<bool> running_{false};
    std::atomic<uint32_t> control_generation_{0};
    uint32_t input_generation_ = 0;
    std::vector<int16_t> input_buffer_;
    std::vector<int16_t> gain_buffer_{0, 0, 0, 0};
    uint32_t max_input_gain_q8_ = 256;
    WakeWordFrontend frontend_;
    AudioSignalLevel detector_level_;
    int64_t detector_max_time_us_ = 0;
    bool frontend_failure_logged_ = false;
    bool align_speech_window_ = false;
    WakeSpeechWindow speech_window_;
    WakePreroll detector_preroll_;
    uint32_t window_restarts_ = 0, detector_timeouts_ = 0;
    int64_t detector_max_inference_us_ = 0;
    std::mutex input_buffer_mutex_;
    std::deque<Command> commands_{{"test", "test wake", "wake"}};
    std::string last_detected_wake_word_;
    std::function<void(const std::string&)> wake_word_detected_callback_;
};
'''
        driver = r'''
int main(int argc, char** argv) {
    assert(argc == 2);
    CustomWakeWord wake;
    assert(wake.detector_preroll_.Initialize(4));
    int callbacks = 0;
    wake.wake_word_detected_callback_ = [&](const std::string& word) {
        assert(word == "test wake");
        ++callbacks;
    };
    const int16_t fresh[] = {101, 102, 103, 104};
    const std::string scenario = argv[1];
    if (scenario == "fresh") {
        wake.input_buffer_ = {-1, -2};
        wake.Start();
        // Model work belongs to the input owner, not the control/main task.
        assert(wake.model.cleans == 0);
        wake.FeedMono(fresh, 4);
        assert(callbacks == 1);
        assert(wake.model.input == std::vector<int16_t>(fresh, fresh + 4));
        wake.FeedMono(fresh, 4);
        assert(callbacks == 1);  // One wake per activation.
    } else if (scenario == "invalid_results") {
        for (int id : {-1, 0, 2}) {
            wake.model.results.command_id[0] = id;
            wake.Start(); wake.FeedMono(fresh, 4);
            assert(callbacks == 0);
        }
        wake.model.results.num=2; wake.Start(); wake.FeedMono(fresh, 4);
        assert(callbacks==0);
        wake.model.results.num=1; wake.model.results.command_id[0]=1;
        wake.Start(); wake.FeedMono(fresh, 4); assert(callbacks==1);
    } else if (scenario == "rearm") {
        wake.Start();
        wake.FeedMono(fresh, 2);  // A partial previous utterance.
        wake.Stop();
        wake.model.stale = true;
        wake.Start();
        wake.FeedMono(fresh, 4);
        assert(callbacks == 1);
        assert(wake.model.input == std::vector<int16_t>(fresh, fresh + 4));
    } else if (scenario == "callback_rearm") {
        wake.wake_word_detected_callback_ = [&](const std::string&) {
            ++callbacks;
            if (callbacks == 1) { wake.Stop(); wake.Start(); }
        };
        wake.Start(); wake.FeedMono(fresh, 4);
        assert(callbacks == 1 && wake.input_buffer_.empty());
        wake.FeedMono(fresh, 4);
        assert(callbacks == 2);
    } else if (scenario == "inflight") {
        wake.Start();
        wake.model.block = true;
        std::thread input([&] { wake.FeedMono(fresh, 4); });
        {
            std::unique_lock<std::mutex> lock(wake.model.mutex);
            wake.model.cv.wait(lock, [&] { return wake.model.entered; });
        }
        // These must not wait for a detector already in flight.
        wake.Stop();
        wake.Start();
        {
            std::lock_guard<std::mutex> lock(wake.model.mutex);
            wake.model.release = true;
        }
        wake.model.cv.notify_all();
        input.join();
        assert(callbacks == 0);  // Reject the old generation's detection.
        wake.FeedMono(fresh, 4);
        assert(callbacks == 1);
    } else if (scenario == "gain") {
        wake.max_input_gain_q8_ = 512;
        wake.Start();
        wake.FeedMono(fresh, 4);
        assert(callbacks == 1);
        assert(wake.model.input == std::vector<int16_t>({202, 204, 206, 208}));
        assert(fresh[0] == 101 && fresh[3] == 104);
    } else if (scenario == "stereo") {
        wake.max_input_gain_q8_ = 512;
        wake.codec.channels = 2;
        const std::vector<int16_t> capture{101, 30000, 102, 30000, 103, 30000, 104, 30000};
        const auto original = capture;
        wake.Start();
        wake.FeedSamples(capture.data(), capture.size(), false);
        assert(callbacks == 1);
        assert(wake.model.input == std::vector<int16_t>({202, 204, 206, 208}));
        assert(capture == original);
    } else if (scenario == "speech_window") {
        wake.align_speech_window_ = true;
        wake.Start();
        // First frame cleans old model state. Its rising speech must remain
        // intact, and no pre-roll exists across this activation boundary.
        const int16_t speech[] = {800, -700, 900, -600};
        wake.FeedMono(speech, 4);
        assert(callbacks == 1 && wake.window_restarts_ == 1);
        assert(wake.model.cleans == 3); // Activation, onset, detected result.
        assert(wake.model.input == std::vector<int16_t>(speech, speech + 4));
        wake.Stop(); wake.Start();
        wake.FeedMono(speech, 4);
        assert(callbacks == 2); // No prior activation frame may be replayed.
        assert(wake.model.cleans == 6);
    } else if (scenario == "weak_prefix") {
        wake.align_speech_window_ = true;
        wake.model.acoustic_check = true;
        const int16_t quiet[] = {0,0,0,0}, speech[] = {800,-700,900,-600};
        wake.Start(); wake.FeedMono(quiet,4);
        for(int n=70;n<74;++n){const int16_t weak[]={(int16_t)n,(int16_t)n,(int16_t)n,(int16_t)n};wake.FeedMono(weak,4);}
        const size_t before=wake.model.inputs.size();wake.FeedMono(speech,4);
        assert(callbacks==1);
        assert(std::vector<int>(wake.model.inputs.begin()+before,wake.model.inputs.end())==std::vector<int>({0,70,71,72,73,800}));
        const size_t after=wake.model.inputs.size();wake.Stop();wake.Start();wake.FeedMono(speech,4);
        assert(callbacks==2 && wake.model.inputs.size()==after+1);
    } else if (scenario == "preroll" || scenario == "preroll_inflight") {
        wake.align_speech_window_ = true;
        wake.model.acoustic_check = true;
        const int16_t quiet[] = {0, 0, 0, 0};
        const int16_t speech[] = {800, -700, 900, -600};
        wake.Start(); wake.FeedMono(quiet, 4);
        assert(callbacks == 0 && wake.model.detects == 1);
        if (scenario == "preroll") {
            wake.FeedMono(speech, 4);
            assert(callbacks == 1 && wake.model.detects == 3);
            assert(wake.model.cleans == 3);
            assert(wake.model.input == std::vector<int16_t>(speech, speech + 4));
        } else {
            wake.model.block = true;
            std::thread input([&] { wake.FeedMono(speech, 4); });
            {
                std::unique_lock<std::mutex> lock(wake.model.mutex);
                wake.model.cv.wait(lock, [&] { return wake.model.entered; });
            }
            wake.Stop(); wake.Start();
            {
                std::lock_guard<std::mutex> lock(wake.model.mutex);
                wake.model.release = true;
            }
            wake.model.cv.notify_all(); input.join();
            assert(callbacks == 0); // Old pre-roll cannot wake a rearmed device.
            wake.FeedMono(speech, 4);
            assert(callbacks == 1);
        }
    } else { return 2; }
}
'''
        input_file = path / "custom-wake-resume.cc"
        input_file.write_text(platform + actual + driver, encoding="utf-8")
        cls.binary = path / ("custom-wake-resume.exe" if os.name == "nt" else "custom-wake-resume")
        result = subprocess.run(compiler + ["-std=c++17", "-pthread", "-I", str(path), "-I", str(ROOT), str(input_file), "-o", str(cls.binary)],
                                capture_output=True, text=True, timeout=300)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_scenario(self, scenario):
        result = subprocess.run([str(self.binary), scenario], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_first_feed_discards_stale_input_and_resets_model(self):
        self.run_scenario("fresh")

    def test_invalid_command_ids_and_result_counts_do_not_wake_or_index_out_of_bounds(self):
        self.run_scenario("invalid_results")

    def test_standby_resume_starts_a_fresh_recognition_window(self):
        self.run_scenario("rearm")

    def test_callback_reactivation_cannot_consume_cleared_input_or_reuse_old_results(self):
        self.run_scenario("callback_rearm")

    def test_stop_resume_during_inference_rejects_old_result_without_blocking(self):
        self.run_scenario("inflight")

    def test_gain_uses_a_separate_detector_buffer(self):
        self.run_scenario("gain")

    def test_only_microphone_channel_reaches_detector_and_capture_is_unchanged(self):
        self.run_scenario("stereo")

    def test_speech_window_alignment_keeps_onset_and_discards_previous_activation(self):
        self.run_scenario("speech_window")

    def test_speech_window_replays_prior_audio_before_current_speech(self):
        self.run_scenario("preroll")

    def test_quiet_syllable_prefix_survives_onset_alignment_and_not_reactivation(self):
        self.run_scenario("weak_prefix")

    def test_reactivation_during_preroll_rejects_the_old_generation(self):
        self.run_scenario("preroll_inflight")
