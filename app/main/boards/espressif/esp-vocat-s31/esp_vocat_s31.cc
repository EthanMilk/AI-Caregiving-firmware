#include "s31_trial_name_recovery.h"
#include <esp_app_desc.h>
#include <mbedtls/base64.h>
#include "acoustic_probe_buffer.h"
#include "application.h"
#include "backlight.h"
#include "button.h"
#include "codecs/es8389_audio_codec.h"
#include "config.h"
#include "display/display.h"
#include "duplex_reference.h"
#include "near_speech.h"
#include "mcp_server.h"
#include "playback_capture_gain.h"
#include "s31_camera.h"
#include "s31_display.h"
#include "s31_learning_display.h"
#include "s31_tx_drain.h"
#include "audio/s31_greeting_timing.h"
#include "audio/s31_cold_greeting_dma.h"
#include "settings.h"
#include "wifi_board.h"

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_heap_caps.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_private/esp_gpio_reserve.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

// The S31 image is linked with the same pinned IDF driver. Only the board
// codec reads the driver's current TX write slot and position.
// The unused LP channel declaration in this C header uses _Atomic T.
#include <stdatomic.h>
#pragma push_macro("_Atomic")
#undef _Atomic
#define _Atomic
#include "i2s_private.h"
#pragma pop_macro("_Atomic")
#undef MAX
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#ifdef S31_WAKE_ACCEPTANCE_DIAGNOSTICS
#include "s31_wake_identity.h"
#endif

namespace S31ColdGreetingDma {
namespace {
portMUX_TYPE tail_lock = portMUX_INITIALIZER_UNLOCKED;
enum class WriteKind { Greeting, Cue, Answer };
struct WriteWatch {
    uint32_t ticket = 0;
    WriteKind kind = WriteKind::Greeting;
};

struct DmaMark {
    const void* slot = nullptr;
    size_t samples_to_end = 0;
    int64_t time_us = 0;

    void Mark(const void* buffer, size_t samples) {
        slot = buffer;
        samples_to_end = samples;
        time_us = 0;
    }

    __attribute__((always_inline)) inline void Sent(const void* buffer, int64_t now) {
        if (buffer == slot) {
            time_us = now - int64_t(samples_to_end) * 125 / 2;
            slot = nullptr;
        }
    }

    bool Marked() const { return slot || time_us; }
};

WriteWatch next_write;  // The audio output task alone consumes requests.
uint32_t active_ticket = 0;
uint32_t cue_token = 0;
DmaMark greeting_end, cue_first, cue_last, answer_first;
}

void Begin(uint32_t ticket) {
    portENTER_CRITICAL(&tail_lock);
    active_ticket = ticket;
    greeting_end = {};
    portEXIT_CRITICAL(&tail_lock);
}

void BeginCue(uint32_t token) {
    portENTER_CRITICAL(&tail_lock);
    cue_token = token;
    cue_first = cue_last = answer_first = {};
    portEXIT_CRITICAL(&tail_lock);
}

void WatchWrite(uint32_t ticket) {
    next_write = {ticket, WriteKind::Greeting};
}

void WatchCueWrite(uint32_t token) {
    next_write = {token, WriteKind::Cue};
}

void WatchAnswerWrite(uint32_t token) {
    next_write = {token, WriteKind::Answer};
}

WriteWatch TakeWrite() {
    const auto write = next_write;
    next_write = {};
    return write;
}

void RecordWrite(WriteWatch write, i2s_chan_handle_t channel,
                 const std::vector<int16_t>& data) {
    const auto& dma = channel->dma;
    constexpr size_t stereo_sample_bytes = 2 * sizeof(int16_t);
    if (!dma.curr_ptr || !dma.rw_pos || dma.rw_pos > dma.buf_size ||
        dma.buf_size != 240 * stereo_sample_bytes || dma.rw_pos % stereo_sample_bytes)
        return;
    const auto* slot = dma.curr_ptr;
    const auto tail = (dma.buf_size - dma.rw_pos) / stereo_sample_bytes;
    size_t first = 0, end = data.size();
    if (write.kind != WriteKind::Greeting) {
        const auto audible = [](int16_t value) { return value >= 16 || value <= -16; };
        first = std::find_if(data.begin(), data.end(), audible) - data.begin();
        if (first == data.size()) return;
        end = std::find_if(data.rbegin(), data.rend(), audible).base() - data.begin();
    }
    portENTER_CRITICAL(&tail_lock);
    if (write.kind == WriteKind::Greeting && write.ticket == active_ticket) {
        greeting_end.Mark(slot, tail);
    } else if (write.ticket == cue_token) {
        if (write.kind == WriteKind::Cue) {
            if (!cue_first.Marked()) cue_first.Mark(slot, tail + data.size() - first);
            cue_last.Mark(slot, tail + data.size() - end);
        } else if (write.kind == WriteKind::Answer && !answer_first.Marked()) {
            answer_first.Mark(slot, tail + data.size() - first);
        }
    }
    portEXIT_CRITICAL(&tail_lock);
}

void IRAM_ATTR Sent(const void* buffer, int64_t now) {
    portENTER_CRITICAL_ISR(&tail_lock);
    greeting_end.Sent(buffer, now);
    cue_first.Sent(buffer, now);
    cue_last.Sent(buffer, now);
    answer_first.Sent(buffer, now);
    portEXIT_CRITICAL_ISR(&tail_lock);
}

int64_t CompletedUs(uint32_t ticket) {
    portENTER_CRITICAL(&tail_lock);
    const auto value = ticket == active_ticket ? greeting_end.time_us : 0;
    portEXIT_CRITICAL(&tail_lock);
    return value;
}

CuePlayback CueTimes(uint32_t token) {
    portENTER_CRITICAL(&tail_lock);
    const auto value = token == cue_token
        ? CuePlayback{cue_first.time_us, cue_last.time_us, answer_first.time_us} : CuePlayback{};
    portEXIT_CRITICAL(&tail_lock);
    return value;
}
}

namespace {
constexpr const char* kTag = "EspVocatS31";

void WriteUsbJpeg(const char* marker, const std::string& jpeg) {
    printf("\n%s_JPEG_BEGIN %u\n", marker, unsigned(jpeg.size()));
    for (size_t offset = 0; offset < jpeg.size(); offset += 128) {
        constexpr char digits[] = "0123456789abcdef";
        char line[257] = {};
        const size_t count = std::min<size_t>(128, jpeg.size() - offset);
        for (size_t i = 0; i < count; ++i) {
            const auto byte = static_cast<unsigned char>(jpeg[offset + i]);
            line[i * 2] = digits[byte >> 4];
            line[i * 2 + 1] = digits[byte & 15];
        }
        printf("%s_HEX %s\n", marker, line);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    printf("%s_JPEG_END\n", marker);
}

class S31AudioCodec : public Es8389AudioCodec {
#if CONFIG_USE_DEVICE_AEC
    S31DuplexReference<240, 8> duplex_reference_;
    S31NearSpeech near_speech_;
    std::atomic<uint32_t> near_ms_{0};
    SemaphoreHandle_t capture_ready_ = nullptr;
    std::atomic<bool> dma_reference_ready_{false};
    static bool PlaybackSent(i2s_chan_handle_t, i2s_event_data_t*, void*);
    static bool MicrophoneReceived(i2s_chan_handle_t, i2s_event_data_t*, void*);
#endif
    std::atomic<bool> single_ended_input_{true};
    std::atomic<int> single_ended_microphone_{1};
    std::atomic<int> digital_input_gain_{12};
    std::atomic<bool> diagnostic_running_{false};
    std::atomic<bool> diagnostic_armed_{false};
    std::mutex diagnostic_mutex_;
    S31AcousticProbeBuffer diagnostic_buffer_;
    int64_t last_input_log_ = 0;
    uint32_t input_samples_ = 0;
    uint32_t input_nonzero_ = 0;
    uint64_t input_absolute_ = 0;
    int32_t input_peak_ = 0;
    uint32_t input_clipped_ = 0;
    std::atomic<uint32_t> range_watch_ms_{0};
    int64_t last_output_log_ = 0;
    std::mutex capture_gain_mutex_;
    int applied_capture_gain_ = -1000;

    void RefreshCaptureGainLocked() {
        const int configured = digital_input_gain_.load();
        const int desired = input_reference_ ? 0 : configured;
        if (input_enabled_ && applied_capture_gain_ != desired) {
            SetInputDigitalGain(desired);
            applied_capture_gain_ = desired;
        }
        S31PlaybackCaptureGain::Get().Configure(input_gain(), configured, input_reference_);
    }

    void RefreshCaptureGain() {
        std::lock_guard<std::mutex> lock(capture_gain_mutex_);
        RefreshCaptureGainLocked();
    }

public:
    using Es8389AudioCodec::Es8389AudioCodec;

    void SetInputGain(float gain) override {
        std::lock_guard<std::mutex> lock(capture_gain_mutex_);
        Es8389AudioCodec::SetInputGain(gain);
        RefreshCaptureGainLocked();
    }

    bool StartAcousticProbe() {
        if (diagnostic_running_.exchange(true))
            return false;
        const auto created = xTaskCreate(
            [](void* context) {
                static_cast<S31AudioCodec*>(context)->CaptureAcousticProbe();
                vTaskDelete(nullptr);
            },
            "s31_pcm_probe", 4096, this, 1, nullptr);
        if (created != pdPASS)
            diagnostic_running_.store(false);
        return created == pdPASS;
    }

    void CaptureAcousticProbe() {
        constexpr size_t count = 16000 * 6;
        auto* pcm =
            static_cast<int16_t*>(heap_caps_malloc(count * sizeof(int16_t), MALLOC_CAP_SPIRAM));
        if (pcm == nullptr) {
            ESP_LOGW(kTag, "USB probe alloc failed");
            diagnostic_running_.store(false);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(diagnostic_mutex_);
            diagnostic_buffer_.Arm(pcm, count);
            diagnostic_armed_.store(true);
        }
        ESP_LOGI(kTag, "S31_PCM_ARMED samples=96000 rate=16000 pre_afe=1");
        const int64_t started = esp_timer_get_time();
        while (diagnostic_armed_.load() && esp_timer_get_time() - started < 8000000)
            vTaskDelay(pdMS_TO_TICKS(20));
        bool complete = false;
        {
            std::lock_guard<std::mutex> lock(diagnostic_mutex_);
            diagnostic_armed_.store(false);
            complete = diagnostic_buffer_.complete();
            diagnostic_buffer_.Detach();
        }
        if (complete) {
            // Export only after recording. Off by default, no network arming,
            // no NVS persistence, and no change to the wake/ASR input itself.
            const auto* bytes = reinterpret_cast<const uint8_t*>(pcm);
            constexpr size_t length = count * sizeof(int16_t);
            uint32_t hash = 2166136261u;
            for (size_t i = 0; i < length; ++i)
                hash = (hash ^ bytes[i]) * 16777619u;
            printf("\nS31_PCM_BEGIN %u %08lx\n", unsigned(length),
                   static_cast<unsigned long>(hash));
            constexpr char digits[] = "0123456789abcdef";
            for (size_t offset = 0; offset < length; offset += 256) {
                const size_t size = std::min<size_t>(256, length - offset);
                char line[513] = {};
                for (size_t i = 0; i < size; ++i) {
                    line[i * 2] = digits[bytes[offset + i] >> 4];
                    line[i * 2 + 1] = digits[bytes[offset + i] & 15];
                }
                printf("S31_PCM_HEX %u %s\n", unsigned(offset), line);
                // A bounded, optional export must leave time for the Windows
                // USB reader to drain its queue even during a disk-heavy build.
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            printf("S31_PCM_END\n");
        } else {
            ESP_LOGW(kTag, "USB probe incomplete");
        }
        heap_caps_free(pcm);
        diagnostic_running_.store(false);
    }

    void WatchInputLevel() {
        range_watch_ms_.store(static_cast<uint32_t>(esp_timer_get_time() / 1000) + 20000);
    }

    bool align_wake_word_window() const override { return true; }
    bool use_wake_word_frontend() const override { return true; }
    bool use_fixed_wake_word_gain() const override { return true; }
    int wake_word_compression_gain_db() const override { return 15; }
    int wake_word_window_ms() const override { return 6000; }
    float wake_word_max_gain() const override { return 4.0f; }
    bool supports_asr_interrupt() const override { return true; }
    bool SupportsPlaybackReceipt() const override { return true; }
    bool RecentNearSpeech() const override {
#if CONFIG_USE_DEVICE_AEC
        const uint32_t last = near_ms_.load();
        return last != 0 && static_cast<uint32_t>(esp_timer_get_time() / 1000) - last < 85;
#else
        return false;
#endif
    }
    bool supports_vad_interrupt() const override { return false; }
    int input_channels() const override { return input_reference_ ? 2 : 1; }

    void EnableOutput(bool enable) override {
        Es8389AudioCodec::EnableOutput(enable);
        s31_greeting_timing.Muted(!output_enabled());
    }

    void Start() override {
        output_volume_ = 85;
        Es8389AudioCodec::Start();
#if CONFIG_USE_DEVICE_AEC
        // Register before capture tasks exist. Keep physical ADC1, DAC stereo,
        // pins and codec clock configuration unchanged; only the AFE sees MR.
        capture_ready_ = xSemaphoreCreateBinary();
        if (capture_ready_ != nullptr) {
            i2s_event_callbacks_t callbacks = {};
            callbacks.on_sent = PlaybackSent;
            esp_err_t tx = i2s_channel_disable(tx_handle_);
            if (tx == ESP_OK) {
                tx = i2s_channel_register_event_callback(tx_handle_, &callbacks, this);
                ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
            }
            callbacks = {};
            callbacks.on_recv = MicrophoneReceived;
            esp_err_t rx = i2s_channel_disable(rx_handle_);
            if (rx == ESP_OK) {
                rx = i2s_channel_register_event_callback(rx_handle_, &callbacks, this);
                ESP_ERROR_CHECK(i2s_channel_enable(rx_handle_));
            }
            dma_reference_ready_ = tx == ESP_OK && rx == ESP_OK;
            input_reference_ = dma_reference_ready_.load();
        }
        if (input_reference_) {
            // Keep the ES8389 and the AEC echo path at a fixed gain. The
            // speaking level is independent of the microphone headroom.
            SetInputGain(S31PlaybackCaptureGain::kLinearPgaDb);
            ESP_LOGW(kTag, "S31_LINEAR_CAPTURE pga_db=%.1f adc_db=0", input_gain());
        }
        ESP_LOGI(kTag, "Software AEC reference: %s; physical ADC1/DAC slots unchanged",
                 input_reference_ ? "paired DMA" : "unavailable (raw capture)");
#endif
    }

    void EnableInput(bool enable) override {
        const bool was_enabled = input_enabled_;
#if CONFIG_USE_DEVICE_AEC
        if (!enable && dma_reference_ready_)
            duplex_reference_.EnableCapture(false);
#endif
        Es8389AudioCodec::EnableInput(enable);
        if (enable) {
            SetInputSingleEnded(single_ended_input_.load());
            if (single_ended_input_.load())
                SelectInputMicrophone(single_ended_microphone_.load());
        }
        std::lock_guard<std::mutex> lock(capture_gain_mutex_);
        applied_capture_gain_ = -1000;
        if (!enable)
            S31PlaybackCaptureGain::Get().ResetPlayback();
        RefreshCaptureGainLocked();
#if CONFIG_USE_DEVICE_AEC
        if (enable && !was_enabled && dma_reference_ready_)
            duplex_reference_.EnableCapture(true);
#else
        (void)was_enabled;
#endif
    }

    void SetMicrophoneMode(bool single_ended) {
        single_ended_input_.store(single_ended);
        if (single_ended)
            digital_input_gain_.store(std::min(digital_input_gain_.load(), 12));
        if (input_enabled()) {
            SetInputSingleEnded(single_ended);
            if (single_ended)
                SelectInputMicrophone(single_ended_microphone_.load());
        }
        RefreshCaptureGain();
    }

    void SelectMicrophone(int microphone) {
        if (microphone != 1 && microphone != 2)
            return;
        single_ended_microphone_.store(microphone);
        SetMicrophoneMode(true);
    }

    void SetMicrophoneGain(int gain_db) {
        digital_input_gain_.store(std::clamp(gain_db, 0, single_ended_input_.load() ? 12 : 32));
        RefreshCaptureGain();
    }

    bool InputData(std::vector<int16_t>& data) override {
#if CONFIG_USE_DEVICE_AEC
        if (input_reference_) {
            const size_t count = data.size() / 2;
            const TickType_t started = xTaskGetTickCount();
            bool paired = false;
            uint32_t capture_end = 0;
            while (!duplex_reference_.Read(data.data(), count, false, &paired, &capture_end)) {
                const TickType_t elapsed = xTaskGetTickCount() - started;
                if (elapsed >= pdMS_TO_TICKS(30)) {
                    if (!duplex_reference_.Read(data.data(), count, true, &paired, &capture_end))
                        return false;
                    break;
                }
                xSemaphoreTake(capture_ready_, pdMS_TO_TICKS(30) - elapsed);
            }
            const auto now = esp_timer_get_time();
            const uint32_t now_ms = now / 1000;
            const float scale = S31PlaybackCaptureGain::Get().GainAt(now_ms)
                                / float(S31PlaybackCaptureGain::kUnity);
            near_speech_.Feed(data.data(), count, paired, now_ms, capture_end, scale);
            const bool near = near_speech_.Recent(now_ms);
            near_ms_.store(near ? now_ms : 0);
            if (near) {
                const auto ago = uint32_t(now * 2 / 125) - near_speech_.WindowEnd();
                if (ago < 16000 / 5) {
                    const auto end = uint32_t(now - int64_t(ago) * 125 / 2);
                    const auto start = end - S31LocalBarge::kRawWindowSamples * 125 / 2;
                    s31_greeting_timing.NearWindow(start, end);
                }
            }
        } else
#endif
        {
            if (!Es8389AudioCodec::InputData(data))
                return false;
        }
        const size_t channels = input_channels();
        if (diagnostic_armed_.load()) {
            std::lock_guard<std::mutex> lock(diagnostic_mutex_);
            diagnostic_buffer_.Push(data.data(), data.size(), channels);
            if (diagnostic_buffer_.size() == 16000 * 6)
                diagnostic_armed_.store(false);
        }
        for (size_t i = 0; i < data.size(); i += channels) {
            const int16_t sample = data[i];
            int32_t magnitude = sample < 0 ? -static_cast<int32_t>(sample) : sample;
            input_peak_ = std::max(input_peak_, magnitude);
            input_clipped_ += magnitude >= 32760;
            input_absolute_ += magnitude;
            input_nonzero_ += sample != 0;
        }
        input_samples_ += data.size() / channels;
        int64_t now = esp_timer_get_time();
        if (now - last_input_log_ >= 1000000) {
            ESP_LOGI(kTag,
                     "PCM RX samples=%" PRIu32 " peak=%" PRId32 " mean_abs=%" PRIu64
                     " nonzero=%" PRIu32,
                     input_samples_, input_peak_, input_absolute_ / input_samples_, input_nonzero_);
            const uint32_t until = range_watch_ms_.load();
            if (until && static_cast<int32_t>(until - static_cast<uint32_t>(now / 1000)) > 0)
                ESP_LOGW(kTag, "S31_RANGE_LEVEL peak=%ld mean_abs=%lu samples=%lu clipped=%lu",
                         long(input_peak_), static_cast<unsigned long>(input_absolute_ / input_samples_),
                         static_cast<unsigned long>(input_samples_),
                         static_cast<unsigned long>(input_clipped_));
            last_input_log_ = now;
            input_samples_ = input_nonzero_ = 0;
            input_absolute_ = 0;
            input_peak_ = 0;
        input_clipped_ = 0;
#if CONFIG_USE_DEVICE_AEC
            if (input_reference_) {
                const auto stats = duplex_reference_.TakeStatistics();
                ESP_LOGI(kTag, "AEC pairing: samples=%lu missing=%lu dropped=%lu invalid=%lu",
                         static_cast<unsigned long>(stats.read_samples),
                         static_cast<unsigned long>(stats.missing_reference_samples),
                         static_cast<unsigned long>(stats.microphone_dropped),
                         static_cast<unsigned long>(stats.invalid_blocks));
            }
#endif
        }
        return true;
    }

    void OutputData(std::vector<int16_t>& data) override { OutputDataVerified(data); }

    bool OutputDataVerified(std::vector<int16_t>& data) override {
        const auto dma_mark = S31ColdGreetingDma::TakeWrite();
        const bool playing = !data.empty() && output_enabled_;
        int64_t now = esp_timer_get_time();
        if (playing && output_volume_ > 0)
            S31PlaybackCaptureGain::Get().PlaybackAt(uint32_t(now / 1000));
        if (now - last_output_log_ >= 1000000) {
            int32_t peak = 0;
            for (int16_t sample : data) {
                peak = std::max(peak, sample < 0 ? -static_cast<int32_t>(sample) : sample);
            }
            ESP_LOGI(kTag, "PCM TX samples=%u peak=%" PRId32, static_cast<unsigned>(data.size()),
                     peak);
            last_output_log_ = now;
        }
        const int written = Write(data.data(), data.size());
        const bool audible = playing && written == static_cast<int>(data.size()) && output_volume_ > 0;
        if (audible && dma_mark.ticket)
            S31ColdGreetingDma::RecordWrite(dma_mark, tx_handle_, data);
        if (audible)
            S31PlaybackCaptureGain::Get().PlaybackAt(uint32_t(esp_timer_get_time() / 1000));
        return audible;
    }
};

#if CONFIG_USE_DEVICE_AEC
bool IRAM_ATTR S31AudioCodec::PlaybackSent(i2s_chan_handle_t, i2s_event_data_t* event,
                                           void* context) {
    // This board callback replaces the base codec callback when AEC is in use.
    S31TxDrain::DescriptorSent();
    auto* codec = static_cast<S31AudioCodec*>(context);
    if (!codec->dma_reference_ready_ || event->dma_buf == nullptr || event->size == 0)
        return false;
    // The established S31 output format is two identical 16-bit channels.
    const auto sent_at = esp_timer_get_time();
    S31ColdGreetingDma::Sent(event->dma_buf, sent_at);
    const auto* stereo = static_cast<const int16_t*>(event->dma_buf);
    const size_t count = event->size / 4;
    s31_greeting_timing.Sent(stereo, count, static_cast<uint32_t>(sent_at));
    // The DAC is silent while stopped greeting descriptors are retired.
    static DRAM_ATTR const int16_t silence[240] = {};
    if (s31_greeting_timing.IsMuted() && count <= 240)
        codec->duplex_reference_.PushPlaybackFromISR(silence, count, sent_at, 1);
    else
        codec->duplex_reference_.PushPlaybackFromISR(stereo, count, sent_at, 2);
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(codec->capture_ready_, &woken);
    return woken == pdTRUE;
}

bool IRAM_ATTR S31AudioCodec::MicrophoneReceived(i2s_chan_handle_t, i2s_event_data_t* event,
                                                 void* context) {
    auto* codec = static_cast<S31AudioCodec*>(context);
    if (!codec->dma_reference_ready_ || event->dma_buf == nullptr || event->size == 0)
        return false;
    // esp_codec_dev opens ADC1 as mono. The initial stereo channel exists only
    // before capture opens; it must never change the microphone sample rate.
    const size_t raw_count = event->size / sizeof(int16_t);
    const size_t stride = raw_count == 480 ? 2 : 1;
    codec->duplex_reference_.PushMicrophoneFromISR(static_cast<const int16_t*>(event->dma_buf),
                                                   raw_count / stride, esp_timer_get_time(),
                                                   stride);
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(codec->capture_ready_, &woken);
    return woken == pdTRUE;
}
#endif

using DeviceExpressionDisplay = S31LearningDisplay;
}  // namespace

class EspVocatS31 : public WifiBoard {
    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    Button boot_button_{BOOT_BUTTON_GPIO};
    bool boot_config_press_ = false;
    DeviceExpressionDisplay* display_ = nullptr;
    PwmBacklight* backlight_ = nullptr;
    S31Camera* camera_ = nullptr;
    esp_timer_handle_t health_timer_ = nullptr;
    esp_timer_handle_t screen_timer_ = nullptr;
    std::atomic<uint32_t> screen_activity_ms_{0};
    std::atomic<bool> screen_tick_pending_{false};
    std::atomic<bool> screen_sleeping_{false};
    std::atomic<bool> tone_running_{false};

    void InitializeAudioPower() {
        // A reset after software shutdown may retain the held rail levels.
        gpio_hold_dis(static_cast<gpio_num_t>(S31_LCD_POWER));
        gpio_hold_dis(static_cast<gpio_num_t>(S31_CODEC_POWER));
        gpio_hold_dis(CAMERA_POWER_GPIO);
        // Camera power is OFF at boot; only the checked one-shot capture owns it.
        ESP_ERROR_CHECK(gpio_set_level(CAMERA_POWER_GPIO, CAMERA_POWER_OFF_LEVEL));
        const gpio_config_t camera = {
            .pin_bit_mask = 1ULL << CAMERA_POWER_GPIO,
            // Read back the actual gate pad in camera preflight/status checks.
            .mode = GPIO_MODE_INPUT_OUTPUT,
        };
        ESP_ERROR_CHECK(gpio_config(&camera));
        // A software reset can retain the LEDC pad connection. Disable its
        // output before any camera initialization, including after a panic.
        ESP_ERROR_CHECK(gpio_output_disable(CAMERA_XCLK_GPIO));
        ESP_ERROR_CHECK(gpio_pullup_dis(CAMERA_XCLK_GPIO));
        ESP_ERROR_CHECK(gpio_pulldown_dis(CAMERA_XCLK_GPIO));
        ESP_ERROR_CHECK(gpio_input_enable(CAMERA_XCLK_GPIO));
        const gpio_config_t outputs = {
            // The codec wrapper owns GPIO2; its external pulldown keeps the PA
            // off until the wrapper claims the pin.
            .pin_bit_mask = 1ULL << S31_CODEC_POWER,
            .mode = GPIO_MODE_OUTPUT,
        };
        ESP_ERROR_CHECK(gpio_config(&outputs));
        ESP_ERROR_CHECK(gpio_set_level(static_cast<gpio_num_t>(S31_CODEC_PA), 0));
        ESP_ERROR_CHECK(
            gpio_set_level(static_cast<gpio_num_t>(S31_CODEC_POWER), S31_CODEC_POWER_ON));
        vTaskDelay(pdMS_TO_TICKS(30));
    }

    void InitializeI2c() {
        const i2c_master_bus_config_t config = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags = {.enable_internal_pullup = true},
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&config, &i2c_bus_));
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            ESP_LOGI(kTag, "BOOT click");
            Application::GetInstance().Schedule([this]() {
                if (tone_running_.load()) {
                    return;
                }
                TouchScreen();
                auto& app = Application::GetInstance();
                if (app.GetDeviceState() == kDeviceStateStarting) {
                    EnterWifiConfigMode();
                } else if (app.GetDeviceState() == kDeviceStateActivating) {
                    app.RepeatActivationCode();
                } else {
                    app.ToggleChatState();
                }
            });
        });
        boot_button_.OnDoubleClick([this]() {
            Application::GetInstance().Schedule([this]() {
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle && !tone_running_.load()) {
                    TouchScreen();
                    display_->ToggleIdleClock();
                }
            });
        });
        boot_button_.OnLongPress([this]() {
            boot_config_press_ = true;
            ESP_LOGW(kTag, "Provisioning BOOT held");
        });
        boot_button_.OnPressUp([this]() {
            if (!boot_config_press_)
                return;
            boot_config_press_ = false;
            // Use the same application path as USB, after the physical key is up.
            Application::GetInstance().Schedule([this]() {
                ESP_LOGW(kTag, "Provisioning BOOT released; entering setup");
                EnterWifiConfigMode();
            });
        });
    }

    static uint32_t NowMs() {
        return static_cast<uint32_t>(esp_timer_get_time() / 1000);
    }

    void TouchScreen() {
        screen_activity_ms_.store(NowMs());
        if (screen_sleeping_.load()) QueueScreenTick();
    }

    void QueueScreenTick() {
        if (screen_tick_pending_.exchange(true)) return;
        Application::GetInstance().Schedule([this]() {
            screen_tick_pending_.store(false);
            auto& app = Application::GetInstance();
            const auto state = app.GetDeviceState();
            auto& audio = app.GetAudioService();
            const bool active = (state != kDeviceStateIdle && state != kDeviceStateListening) ||
                !audio.IsPlaybackIdle() || (state == kDeviceStateListening && audio.IsVoiceDetected()) ||
                display_->HasActiveContent();
            if (active) screen_activity_ms_.store(NowMs());
            const uint32_t elapsed = NowMs() - screen_activity_ms_.load();
            const bool off = !active && elapsed >= DISPLAY_IDLE_TIMEOUT_SECONDS * 1000u;
            if (off != screen_sleeping_.exchange(off)) {
                display_->SetPowerSaveMode(off);
                ESP_LOGW(kTag, "S31_LCD_IDLE asleep=%d elapsed_ms=%lu state=%d",
                         int(off), static_cast<unsigned long>(elapsed), int(state));
            }
        });
    }

    void InitializePowerSaveTimer() {
        screen_activity_ms_.store(NowMs());
        if (!Settings("wifi", false).GetBool("sleep_mode", true)) return;
        const esp_timer_create_args_t config = {
            .callback = [](void* arg) { static_cast<EspVocatS31*>(arg)->QueueScreenTick(); },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "s31_lcd_idle",
        };
        ESP_ERROR_CHECK(esp_timer_create(&config, &screen_timer_));
        ESP_ERROR_CHECK(esp_timer_start_periodic(screen_timer_, 1000000));
    }

    void HandleDiagnosticCommand(const std::string& command) {
        Application::GetInstance().Schedule([this, command]() {
            auto& app = Application::GetInstance();
            auto* codec = static_cast<S31AudioCodec*>(GetAudioCodec());
            if (command == "clock") {
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle && !tone_running_.load()) {
                    TouchScreen();
                    display_->ToggleIdleClock();
                }
                return;
            }
            if (command == "range-status") {
                ESP_LOGW(kTag, "S31_RANGE_STATUS timeout_s=%d elapsed_ms=%lu asleep=%d state=%d",
                         DISPLAY_IDLE_TIMEOUT_SECONDS, static_cast<unsigned long>(NowMs() - screen_activity_ms_.load()),
                         int(screen_sleeping_.load()), int(app.GetDeviceState()));
                codec->WatchInputLevel();
            } else if (command == "diag") {
                codec->LogDiagnostics();
                ESP_LOGW(kTag, "S31_SOFT=%016llx",
                         static_cast<unsigned long long>(S31LocalBarge::Get().SoftDiagnostics()));
                ESP_LOGW(kTag, "BOOT GPIO61=%d fw=%s state=%d boot_reason=%d",
                         gpio_get_level(BOOT_BUTTON_GPIO), esp_app_get_description()->version,
                         static_cast<int>(app.GetDeviceState()), static_cast<int>(esp_reset_reason()));
            } else if (command == "screen-snapshot") {
                if (xTaskCreate(
                        [](void* context) {
                            auto* self = static_cast<EspVocatS31*>(context);
                            std::string jpeg;
                            if (self->display_->SnapshotToJpeg(jpeg, 85))
                                WriteUsbJpeg("S31_SCREEN", jpeg);
                            else
                                ESP_LOGW(kTag, "Screen snapshot unavailable");
                            vTaskDelete(nullptr);
                        },
                        "s31_screen", 12288, this, 1, nullptr) != pdPASS)
                    ESP_LOGE(kTag, "Test task alloc failed");
#ifdef S31_WAKE_ACCEPTANCE_DIAGNOSTICS
            } else if (command == "wake-profile-status") {
                const auto stored = S31WakeIdentity::Load();
                const char* current = stored.Valid() ? stored.revision.c_str() :
                    (S31WakeIdentity::TrialProfileMissing() ? "absent" : "unreadable");
                ESP_LOGW(kTag, "S31_WAKE_KEY revision=%s", current);
            } else if (command.starts_with("wake-clear-") && app.GetDeviceState() == kDeviceStateIdle) {
                ESP_LOGW(kTag, "S31_WAKE_KEY_CLEARED result=%d",
                         S31WakeIdentity::EraseTrialProfile(command.substr(11)) ? 1 : 0);
#endif
            } else if (command == "setup-name-status") {
                nvs_handle_t storage{};
                auto opened = nvs_open(S31FirstSetup::kNamespace, NVS_READONLY, &storage);
                auto name = opened;
                auto marker = opened;
                if (opened == ESP_OK) {
                    size_t length = 0;
                    name = nvs_get_str(storage, S31FirstSetup::kNameKey, nullptr, &length);
                    marker = S31TrialName::Marker(storage);
                    nvs_close(storage);
                }
                ESP_LOGW(kTag, "S31_SETUP_NAME_STATUS name=%d marker=%d", name, marker);
            } else if (command == S31TrialIdentity::kUndoCommand && app.GetDeviceState() == kDeviceStateIdle) {
                nvs_handle_t storage{};
                auto result = nvs_open(S31FirstSetup::kNamespace, NVS_READONLY, &storage);
                if (result == ESP_OK) {
                    result = S31TrialName::Marker(storage);
                    nvs_close(storage);
                }
                if (result == ESP_OK) {
                    result = nvs_open(S31FirstSetup::kNamespace, NVS_READWRITE, &storage);
                    if (result == ESP_OK) {
                        result = S31TrialName::Restore(storage);
                        nvs_close(storage);
                    }
                }
                ESP_LOGW(kTag, "S31_SETUP_NAME_RESTORE result=%d", result);
            } else if (command == "wifi-config") {
                EnterWifiConfigMode();
            } else if (command == "activation-repeat") {
                app.RepeatActivationCode();
            } else if (command == "camera-status" || command == "camera-check" ||
                       command == "camera-preflight") {
                if (command == "camera-preflight") {
                    ESP_LOGI(kTag,
                             "Read-only camera preflight; no SCCB probe, power or XCLK start");
                    gpio_dump_io_configuration(stdout, (1ULL << CAMERA_POWER_GPIO) |
                                                           (1ULL << CAMERA_XCLK_GPIO) |
                                                           (1ULL << AUDIO_CODEC_I2C_SDA_PIN) |
                                                           (1ULL << AUDIO_CODEC_I2C_SCL_PIN));
                }
                ESP_LOGI(kTag, "%s",
                         (command == "camera-check" ? camera_->CheckIdleBus() : camera_->Status())
                             .c_str());
                ESP_LOGI(kTag, "Camera display: %s", display_->PreviewStatus().c_str());
            } else if (command == "camera-stop") {
                camera_->StopLivePreview();
                ESP_LOGI(kTag,
                         "USB camera stop requested; capture worker will release clock and power");
            } else if (command == "camera-display-reject-test") {
                // Exercise preview validation using only a truncated RAM image.
                auto* pixels = static_cast<uint8_t*>(heap_caps_calloc(1, 2, MALLOC_CAP_8BIT));
                if (!pixels) {
                    ESP_LOGE(kTag, "Test task alloc failed");
                    return;
                }
                auto shown = display_->ShowCameraPreview(std::make_unique<LvglAllocatedImage>(
                    pixels, 2, 640, 480, 1280, LV_COLOR_FORMAT_RGB565));
                ESP_LOGI(kTag, "Synthetic display rejection: %s; %s",
                         shown ? "UNEXPECTED_ACCEPT" : "rejected",
                         shown ? "invalid test image accepted" : shown.error().c_str());
            } else if (command == "camera-display-test") {
                xTaskCreate(
                    [](void* context) {
                        auto* self = static_cast<EspVocatS31*>(context);
                        auto* pixels = static_cast<uint16_t*>(
                            heap_caps_malloc(640 * 480 * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                        if (!pixels) {
                            ESP_LOGE(kTag, "Test task alloc failed");
                            vTaskDelete(nullptr);
                            return;
                        }
                        constexpr uint16_t bars[8] = {0xffff, 0xffe0, 0x07ff, 0x07e0,
                                                      0xf81f, 0xf800, 0x001f, 0x0000};
                        for (int y = 0; y < 480; ++y)
                            for (int x = 0; x < 640; ++x)
                                pixels[y * 640 + x] = x % 40 == 0 || y % 40 == 0 ? 0 : bars[x / 80];
                        ESP_LOGI(kTag,
                                 "Synthetic display test; NOT a sensor photo; camera remains OFF");
                        auto shown =
                            self->display_->ShowCameraPreview(std::make_unique<LvglAllocatedImage>(
                                pixels, 640 * 480 * 2, 640, 480, 640 * 2, LV_COLOR_FORMAT_RGB565));
                        if (!shown) {
                            ESP_LOGE(kTag, "Display test: %s",
                                     shown.error().c_str());
                            vTaskDelete(nullptr);
                            return;
                        }
                        vTaskDelay(pdMS_TO_TICKS(300));
                        ESP_LOGI(kTag, "Display test status: %s",
                                 self->display_->PreviewStatus().c_str());
                        std::string jpeg;
                        if (self->display_->SnapshotToJpeg(jpeg, 80))
                            WriteUsbJpeg("S31_DISPLAY_TEST", jpeg);
                        vTaskDelete(nullptr);
                    },
                    "s31_display_test", 12288, this, 1, nullptr);
            } else if (command == "camera-reference-id") {
                const BaseType_t created = xTaskCreate(
                    [](void* context) {
                        auto* self = static_cast<EspVocatS31*>(context);
                        ESP_LOGI(kTag, "Reference clocked identity: %s",
                                 self->camera_->ProbeIdentity(true).c_str());
                        vTaskDelete(nullptr);
                    },
                    "s31_ref_id", 6144, this, 1, nullptr);
                if (created != pdPASS)
                    ESP_LOGE(kTag, "Camera task alloc failed; OFF");
            } else if (command == "camera-reference-preview") {
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
                // The parallel receiver builds its full-frame DMA list on this stack.
                constexpr size_t stack_size = 40960;
#else
                constexpr size_t stack_size = 12288;
#endif
                const BaseType_t created = xTaskCreate(
                    [](void* context) {
                        auto* self = static_cast<EspVocatS31*>(context);
                        auto frame = self->camera_->ReferencePreviewFrame();
                        ESP_LOGI(kTag, "Reference camera preview: %s",
                                 frame ? "sensor frame captured" : frame.error().c_str());
                        ESP_LOGI(kTag, "%s", self->camera_->Status().c_str());
                        std::string panel;
                        bool panel_ready = false;
                        if (frame) {
                            vTaskDelay(pdMS_TO_TICKS(300));
                            panel_ready = self->display_->SnapshotToJpeg(panel, 70);
                        }
                        ESP_LOGI(kTag, "Camera display: %s",
                                 self->display_->PreviewStatus().c_str());
                        if (frame) {
                            WriteUsbJpeg("S31_CAMERA", *frame);
                            if (panel_ready)
                                WriteUsbJpeg("S31_CAMERA_PANEL", panel);
                        }
                        vTaskDelete(nullptr);
                    },
                    "s31_ref_frame", stack_size, this, 1, nullptr);
                if (created != pdPASS)
                    ESP_LOGE(kTag, "Camera task alloc failed; OFF");
            } else if (command == "camera-id") {
                xTaskCreate(
                    [](void* context) {
                        auto* self = static_cast<EspVocatS31*>(context);
                        ESP_LOGI(kTag, "Bounded identity probe: %s",
                                 self->camera_->ProbeIdentity().c_str());
                        vTaskDelete(nullptr);
                    },
                    "s31_camera_id", 6144, this, 1, nullptr);
            } else if (command == "camera-preview") {
                // Capture/encoding must not run on the application/audio event loop.
                xTaskCreate(
                    [](void* context) {
                        auto* self = static_cast<EspVocatS31*>(context);
                        auto frame = self->camera_->PreviewFrame();
                        ESP_LOGI(kTag, "Camera preview: %s",
                                 frame ? "captured" : frame.error().c_str());
                        ESP_LOGI(kTag, "%s", self->camera_->Status().c_str());
                        vTaskDelete(nullptr);
                    },
                    "s31_camera", 12288, this, 1, nullptr);
            } else if (command == "chat") {
                // The same state-machine action as the board's short BOOT press.
                app.ToggleChatState();
            } else if (command == "capture-pcm") {
                if (!codec->StartAcousticProbe())
                    ESP_LOGW(kTag, "USB probe busy/unavailable");
            } else if (command == "diag-ns-on" || command == "diag-ns-off") {
                const bool enabled = command == "diag-ns-on";
                const bool accepted = app.GetAudioService().EnableUplinkNoiseSuppression(enabled);
                ESP_LOGI(kTag, "S31_UPLINK_NS requested=%d accepted=%d", enabled, accepted);
            } else if (command == "mic-single" || command == "mic-diff") {
                codec->SetMicrophoneMode(command == "mic-single");
                ESP_LOGI(kTag, "Microphone mode selected: %s", command.c_str());
            } else if (command == "mic-primary" || command == "mic-secondary") {
                codec->SelectMicrophone(command == "mic-primary" ? 1 : 2);
                ESP_LOGI(kTag, "Local microphone selected: %s", command.c_str());
            } else if (command.rfind("volume-", 0) == 0) {
                const char* start = command.c_str() + 7;
                char* end = nullptr;
                long volume = std::strtol(start, &end, 10);
                if (end != start && *end == '\0' && volume >= 0 && volume <= 100) {
                    codec->SetOutputVolume(static_cast<int>(volume));
                    if (volume == 0)
                        display_->SetEmotion("muted");
                    codec->LogDiagnostics();
                } else {
                    ESP_LOGW(kTag, "Volume range 0..100");
                }
            } else if (command == "gain-0" || command == "gain-6" || command == "gain-12" ||
                       command == "gain-32") {
                codec->SetMicrophoneGain(command == "gain-32"   ? 32
                                         : command == "gain-12" ? 12
                                         : command == "gain-6"  ? 6
                                                                : 0);
            } else if (command == "pga-18" || command == "pga-24" || command == "pga-36") {
                codec->SetInputGain(command == "pga-18"   ? 18.5f
                                    : command == "pga-24" ? 24.5f
                                                          : 36.5f);
            } else if (command == "record" && !tone_running_.load()) {
                if (app.GetDeviceState() == kDeviceStateWifiConfiguring ||
                    app.GetDeviceState() == kDeviceStateAudioTesting) {
                    app.ToggleChatState();
                } else {
                    ESP_LOGW(kTag, "Record requires WiFi setup");
                }
            } else if (command == "tone") {
                if (app.GetDeviceState() != kDeviceStateWifiConfiguring ||
                    !app.GetAudioService().IsIdle() || tone_running_.exchange(true)) {
                    ESP_LOGW(kTag, "Tone requires idle WiFi setup");
                    return;
                }
                BaseType_t created = xTaskCreate(
                    [](void* arg) {
                        auto* self = static_cast<EspVocatS31*>(arg);
                        auto* audio = static_cast<S31AudioCodec*>(self->GetAudioCodec());
                        std::vector<int16_t> pcm(AUDIO_OUTPUT_SAMPLE_RATE / 2);
                        for (size_t i = 0; i < pcm.size(); ++i) {
                            pcm[i] =
                                static_cast<int16_t>(6000 * std::sin(2.0 * 3.141592653589793 * 660 *
                                                                     i / AUDIO_OUTPUT_SAMPLE_RATE));
                        }
                        audio->EnableOutput(true);
                        audio->LogDiagnostics();
                        ESP_LOGI(kTag, "Starting 660Hz PCM tone for 0.5s");
                        audio->OutputData(pcm);
                        // Drain the final DMA buffers before muting the DAC.
                        vTaskDelay(pdMS_TO_TICKS(100));
                        audio->EnableOutput(false);
                        self->tone_running_.store(false);
                        ESP_LOGI(kTag, "PCM tone complete");
                        vTaskDelete(nullptr);
                    },
                    "s31_tone", 4096, this, 3, nullptr);
                if (created != pdPASS) {
                    tone_running_.store(false);
                    ESP_LOGE(kTag, "Test task alloc failed");
                }
            } else {
                ESP_LOGI(kTag,
                         "Local USB: diag, chat, tone, record, mic-single/mic-diff, "
                         "mic-primary/mic-secondary, gain-0/6/12/32 (32: differential only), "
                         "pga-18/24/36, "
                         "volume-0..100");
            }
        });
    }

    void InitializeDiagnosticConsole() {
        BaseType_t created = xTaskCreate(
            [](void* arg) {
                auto* self = static_cast<EspVocatS31*>(arg);
                char command[32];
                size_t used = 0;
                while (true) {
                    int ch = std::getchar();
                    if (ch == EOF) {
                        std::clearerr(stdin);
                        vTaskDelay(pdMS_TO_TICKS(20));
                    } else if (ch == '\r' || ch == '\n') {
                        if (used) {
                            command[used] = '\0';
                            self->HandleDiagnosticCommand(command);
                            used = 0;
                        }
                    } else if (ch >= 32 && ch <= 126 && used < sizeof(command) - 1) {
                        command[used++] = static_cast<char>(ch);
                    } else {
                        used = 0;
                    }
                }
            },
            "s31_console", 3072, this, 1, nullptr);
        ESP_ERROR_CHECK(created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
        ESP_LOGI(kTag, "Local USB diagnostic console: diag, tone, record");
    }

    void InitializeHealthLog() {
        const esp_timer_create_args_t config = {
            .callback =
                [](void*) {
                    ESP_LOGI(
                        kTag,
                        "Health uptime_s=%" PRId64 " heap=%u min_heap=%u flushes=%" PRIu32
                        " capture=%d output=%d",
                        esp_timer_get_time() / 1000000,
                        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                        static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)),
                        s31_display_flush_count(),
                        Board::GetInstance().GetAudioCodec()->input_enabled(),
                        Board::GetInstance().GetAudioCodec()->output_enabled());
                },
            .dispatch_method = ESP_TIMER_TASK,
            .name = "s31_health",
        };
        ESP_ERROR_CHECK(esp_timer_create(&config, &health_timer_));
        ESP_ERROR_CHECK(esp_timer_start_periodic(health_timer_, 30000000));
    }

public:
    EspVocatS31() {
        ESP_LOGI(kTag, "Voice assistant; board=esp-vocat-s31; reset_reason=%d", esp_reset_reason());
        InitializeAudioPower();
        InitializeI2c();
        display_ = new DeviceExpressionDisplay();
        camera_ = new S31Camera(i2c_bus_, display_);
        // Explicitly hand the temporary LCD-init GPIO to the PWM driver.
        esp_gpio_revoke(1ULL << S31_LCD_BACKLIGHT);
        backlight_ = new PwmBacklight(static_cast<gpio_num_t>(S31_LCD_BACKLIGHT), false);
        backlight_->RestoreBrightness();
        auto& tools = McpServer::GetInstance();
#if CONFIG_S31_CAMERA_ELECTRICAL_VERIFIED
        // The manager's lease endpoint uses this user-only tool. A reference
        // bench profile alone must never authorize a remote camera capture.
        tools.AddUserOnlyTool(
            "self.camera.preview_frame", "仅供已授权的管理页面获取一帧摄像头画面。",
            PropertyList({Property("request_id", kPropertyTypeString).SetMaxLength(36)}),
            [this](const PropertyList& properties) -> ToolResult {
                const auto request_id = properties["request_id"].value<std::string>();
                auto jpeg = camera_->PollRemotePreviewFrame(request_id);
                if (!jpeg) {
                    if (!camera_->RemotePreviewStopped(request_id))
                        return std::unexpected(jpeg.error());
                    CJsonUniquePtr stopped(cJSON_CreateObject());
                    if (!stopped || !cJSON_AddBoolToObject(stopped.get(), "stopped", true) ||
                        !cJSON_AddStringToObject(stopped.get(), "request_id", request_id.c_str()))
                        return std::unexpected("Camera preview allocation failed");
                    return stopped.release();
                }
                if (jpeg->empty()) {
                    CJsonUniquePtr waiting(cJSON_CreateObject());
                    if (!waiting || !cJSON_AddBoolToObject(waiting.get(), "waiting", true) ||
                        !cJSON_AddStringToObject(waiting.get(), "request_id", request_id.c_str()))
                        return std::unexpected("Camera preview allocation failed");
                    return waiting.release();
                }
                if (jpeg->size() > 96 * 1024)
                    return std::unexpected("Camera preview exceeded frame limit");
                std::string encoded(4 * ((jpeg->size() + 2) / 3) + 1, '\0');
                size_t size = 0;
                if (mbedtls_base64_encode(
                        reinterpret_cast<unsigned char*>(encoded.data()), encoded.size(), &size,
                        reinterpret_cast<const unsigned char*>(jpeg->data()), jpeg->size()) != 0)
                    return std::unexpected("Camera preview encoding failed");
                encoded.resize(size);
                CJsonUniquePtr result(cJSON_CreateObject());
                if (!result || !cJSON_AddStringToObject(result.get(), "jpeg", encoded.c_str()) ||
                    !cJSON_AddStringToObject(result.get(), "request_id", request_id.c_str()))
                    return std::unexpected("Camera preview allocation failed");
                return result.release();
            });
#endif
#if CONFIG_S31_CAMERA_ELECTRICAL_VERIFIED && !CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
        tools.AddTool("self.camera.stop_live_preview", "关闭当前摄像头预览并锁止现有远程租约。",
                      PropertyList(), [this](const PropertyList&) -> ToolResult {
                          return camera_->StopLivePreview();
                      });
        tools.AddTool(
            "self.camera.get_preview_status", "读取摄像头预览和本地关停状态。", PropertyList(),
            [this](const PropertyList&) -> ToolResult { return camera_->LocalPreviewStatus(); });
#endif
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
        tools.AddTool(
            "self.camera.start_live_preview", "开启本地摄像头预览。连续模式须每15秒内续期，断线自动停止。",
            PropertyList({Property("seconds", kPropertyTypeInteger, 0, 0, 15)}),
            [this](const PropertyList& properties) -> ToolResult {
                auto request = camera_->RequestLivePreview(properties["seconds"].value<int>());
                if (!request)
                    return std::unexpected(request.error());
                return std::string("{\"requestId\":") + std::to_string(*request) + "}";
            });
        tools.AddTool("self.camera.renew_live_preview", "为当前摄像头任务续期，最长15秒。",
                      PropertyList({Property("request_id", kPropertyTypeInteger, 1, 0x7fffffff),
                                    Property("seconds", kPropertyTypeInteger, 15, 5, 15)}),
                      [this](const PropertyList& properties) -> ToolResult {
                          return camera_->RenewLivePreviewLease(
                              properties["request_id"].value<int>(),
                              properties["seconds"].value<int>());
                      });
        tools.AddTool(
            "self.camera.stop_live_preview", "关闭摄像头连续预览并恢复原屏幕。", PropertyList(),
            [this](const PropertyList&) -> ToolResult { return camera_->StopLivePreview(); });
        tools.AddTool("self.camera.open_preview",
                      "打开摄像头拍一张照片，在圆屏显示本地预览。返回任务编号。", PropertyList(),
                      [this](const PropertyList&) -> ToolResult {
                          auto request = camera_->RequestLocalPreview();
                          if (!request)
                              return std::unexpected(request.error());
                          return std::string("{\"requestId\":") + std::to_string(*request) + "}";
                      });
        tools.AddTool("self.camera.get_preview_status", "读取本地摄像头预览任务与屏幕完成状态。",
                      PropertyList(), [this](const PropertyList&) -> ToolResult {
                          return camera_->LocalPreviewStatus();
                      });
#endif
        tools.AddUserOnlyTool("self.camera.get_status", "读取摄像头供电、兼容性锁和预览状态。",
                              PropertyList(), [this](const PropertyList&) -> ToolResult {
                                  auto* j = cJSON_Parse(camera_->Status().c_str());
                                  if (!j)
                                      return std::unexpected("Cannot allocate camera status");
                                  cJSON_AddItemToObject(
                                      j, "displayPreview",
                                      cJSON_Parse(display_->PreviewStatus().c_str()));
                                  char* raw = cJSON_PrintUnformatted(j);
                                  std::string result = raw ? raw : "{}";
                                  cJSON_free(raw);
                                  cJSON_Delete(j);
                                  return result;
                              });
        tools.AddUserOnlyTool(
            "self.camera.check_idle_bus", "需先核验电气兼容性；在摄像头断电状态下检查0x68地址。",
            PropertyList(),
            [this](const PropertyList&) -> ToolResult { return camera_->CheckIdleBus(); });
        tools.AddUserOnlyTool(
            "self.camera.probe_identity",
            "需先核验电气兼容性；本地上电、启动20MHz时钟后读ID，结束时先停钟再关电。",
            PropertyList(),
            [this](const PropertyList&) -> ToolResult { return camera_->ProbeIdentity(); });
        tools.AddUserOnlyTool("self.camera.capture_preview",
                              "拍摄一张照片并在圆屏预览，需通过硬件兼容性检查。", PropertyList(),
                              [this](const PropertyList&) -> ToolResult {
                                  auto frame = camera_->PreviewFrame();
                                  if (!frame)
                                      return std::unexpected(frame.error());
                                  return display_->PreviewStatus();
                              });
        tools.AddUserOnlyTool(
            "self.education.show_card", "显示已授权的学习卡片。",
            PropertyList({Property("card", kPropertyTypeString).SetMaxLength(16384)}),
            [this](const PropertyList& p) -> ToolResult {
                if (!display_->ShowLearningCard(p["card"].value<std::string>()))
                    return false;
                return display_->LearningCardStatus();
            });
        tools.AddUserOnlyTool(
            "self.education.get_card_status", "读取学习页面和LCD完成状态。", PropertyList(),
            [this](const PropertyList&) -> ToolResult { return display_->LearningCardStatus(); });
        tools.AddUserOnlyTool(
            "self.education.clear_card", "退出学习页面并恢复表情。", PropertyList(),
            [this](const PropertyList&) -> ToolResult { return display_->ClearLearningCard(); });
        tools.AddUserOnlyTool(
            "self.pet.set_name", "同步当前已授权档案的宠物显示名字，不播报确认语。",
            PropertyList({Property("name", kPropertyTypeString).SetMaxLength(48)}),
            [this](const PropertyList& p) -> ToolResult {
                const auto& name = p["name"].value<std::string>();
                if (!display_->SetPetName(name))
                    return std::unexpected("Invalid pet display name");
                CJsonUniquePtr result(cJSON_CreateObject());
                if (!result || !cJSON_AddStringToObject(result.get(), "petName", name.c_str()))
                    return std::unexpected("Cannot allocate pet name receipt");
                return result.release();
            });
        tools.AddUserOnlyTool(
            "self.pet.feed", "显示已由服务端记账的虚拟投喂，完成后返回显示回执。",
            PropertyList({Property("feed_id", kPropertyTypeString).SetMaxLength(32),
                          Property("food", kPropertyTypeString).SetMaxLength(24)}),
            [this](const PropertyList& p) -> ToolResult {
                return display_->FeedPet(p["feed_id"].value<std::string>(),
                                         p["food"].value<std::string>());
            });
        for (const bool cancel : {false, true}) {
            tools.AddUserOnlyTool(
                cancel ? "self.pet.cancel" : "self.pet.status",
                cancel ? "停止当前投喂并返回真实状态。" : "查询投喂回执，不重复播放。",
                PropertyList({Property("feed_id", kPropertyTypeString).SetMaxLength(32)}),
                [this, cancel](const PropertyList& p) -> ToolResult {
                    return display_->PetStatus(p["feed_id"].value<std::string>(), cancel);
                });
        }
        InitializePowerSaveTimer();
        InitializeButtons();
        InitializeHealthLog();
        InitializeDiagnosticConsole();
    }

    AudioCodec* GetAudioCodec() override {
        static S31AudioCodec codec(
            i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8389_ADDR, false, 1, 2);
        static const bool calibrated = []() {
            codec.SetInputGain(S31PlaybackCaptureGain::kOriginalPgaDb);
            if (Settings("audio").GetInt("output_volume", -1) < 0)
                codec.SetOutputVolume(35);
            return true;
        }();
        (void)calibrated;
        return &codec;
    }

    Display* GetDisplay() override { return display_; }
    Camera* GetCamera() override {
#if CONFIG_S31_CAMERA_ELECTRICAL_VERIFIED || CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
        return camera_;
#else
        return nullptr;
#endif
    }
    Backlight* GetBacklight() override { return backlight_; }

    void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level == PowerSaveLevel::PERFORMANCE && screen_timer_) {
            TouchScreen();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }
};

[[noreturn]] void S31EnterVoiceStandbyOff() {
    auto& board = Board::GetInstance();
    if (auto* camera = board.GetCamera())
        camera->StopPreview();
    board.GetDisplay()->SetPowerSaveMode(true);
    // Let an input read already in flight leave the wrapper before disabling
    // its rails. Application has already stopped the audio service.
    vTaskDelay(pdMS_TO_TICKS(40));
    auto* codec = board.GetAudioCodec();
    codec->EnableOutput(false);
    codec->EnableInput(false);
    esp_wifi_stop();

    const auto lcd = static_cast<gpio_num_t>(S31_LCD_POWER);
    const auto audio = static_cast<gpio_num_t>(S31_CODEC_POWER);
    gpio_set_level(lcd, !S31_LCD_POWER_ON);
    gpio_set_level(audio, !S31_CODEC_POWER_ON);
    gpio_set_level(CAMERA_POWER_GPIO, CAMERA_POWER_OFF_LEVEL);
    const auto lcd_hold = gpio_hold_en(lcd);
    const auto audio_hold = gpio_hold_en(audio);
    const auto camera_hold = gpio_hold_en(CAMERA_POWER_GPIO);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    ESP_LOGW(kTag, "S31_VOICE_STANDBY_DEEP_SLEEP hold_lcd=%d hold_audio=%d hold_camera=%d",
             int(lcd_hold), int(audio_hold), int(camera_hold));
    esp_deep_sleep_start();
}

DECLARE_BOARD(EspVocatS31);
