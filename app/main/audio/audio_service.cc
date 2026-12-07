#include "audio_service.h"
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
#include "s31_playback_flow.h"
#include "s31_wake_evidence.h"
#include "s31_greeting_handoff.h"
#endif
#include <esp_log.h>
#include <algorithm>
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
#include "s31_local_barge.h"
#include "s31_capture_queue.h"
#include "s31_greeting_timing.h"
#include "s31_cold_greeting_dma.h"
#include "s31_playback_face.h"
#include "s31_tx_drain.h"
#include "s31_wake_prompt_audio.h"
#include "s31_question_cues.h"
#include "s31_question_cue_decoder.h"
#include "s31_wake_prefix.h"
#include "s31_near_voice.h"
#include "settings.h"
#include <esp_random.h>
#include <deque>

S31GreetingTiming s31_greeting_timing;

namespace {
// The S31 has six 15 ms TX descriptors. Keep the face through the hardware
// tail, and bound the hold if the TX clock stops. Only the output task writes.
constexpr uint32_t kFaceTimeMask = (1u << 30) - 1;
constexpr uint32_t kFaceTailLimitMs = 135;
std::atomic<uint32_t> face_write{0};
std::atomic<uint32_t> face_tx_completed{0};

void MarkVoiceWrite(S31PlaybackFace::Source source) {
    const auto now = uint32_t(esp_timer_get_time() / 1000) & kFaceTimeMask;
    face_tx_completed.store(S31TxDrain::Completed(), std::memory_order_relaxed);
    face_write.store((uint32_t(source) << 30) | now, std::memory_order_release);
}

S31CaptureQueue pending_pcm;
S31CaptureQueue encoded_mic;
S31WakePrefix wake_prefix;
struct SpeechEnd { uint32_t sample = 0; int64_t time_us = 0; };
// Indexed by the microphone sample clock for this connection. Unanswered turns
// expire without ever substituting another turn's timestamp.
SpeechEnd speech_ends[64]{};
unsigned next_speech_end = 0;
// S31 runs its TX channel at 16 kHz, with one 240-sample DMA descriptor.
constexpr size_t kGreetingDmaSamples = 240;
constexpr int64_t kLegacyQuestionCueDelayUs = 1000000;
constexpr int64_t kQuestionCueMaxAgeUs = 6000000;
constexpr int64_t kQuestionCueMinimumRoomUs = 620000;
constexpr int64_t kQuestionCueHandoffSlackUs = 25000;
constexpr unsigned kQuestionCueDmaSamples = 2 * kGreetingDmaSamples;
constexpr unsigned kPhraseCount = 5;
constexpr unsigned kAllPhrases = (1u << kPhraseCount) - 1u;
static_assert(sizeof(WakePromptAudio::kClips) / sizeof(WakePromptAudio::kClips[0]) == kPhraseCount);
static_assert(sizeof(S31QuestionCues::kClips) / sizeof(S31QuestionCues::kClips[0]) == kPhraseCount);

int NextPhrase(unsigned& remaining, int previous, unsigned eligible = kAllPhrases) {
    unsigned choices = remaining & eligible;
    if (!choices) {
        remaining = kAllPhrases;
        choices = eligible;
        if (__builtin_popcount(choices) > 1 && previous >= 0 && previous < int(kPhraseCount))
            choices &= ~(1u << previous);
    }
    unsigned pick = esp_random() % __builtin_popcount(choices);
    for (unsigned i = 0; i < kPhraseCount; ++i) {
        if ((choices & (1u << i)) && pick-- == 0) {
            remaining &= ~(1u << i);
            return i;
        }
    }
    return 0;
}

// One hardware codec owns this state. All fields are protected by audio_queue_mutex_.
struct WakeGreeting {
    int last = -1;
    unsigned remaining = 0;
    unsigned selected_remaining = 0;
    bool first_write_pending = false;
    bool save_pending = false;
    bool opening_played = false;
    int active = -1;
    size_t offset = 0;
    int64_t detected_us = 0;
    int64_t latest_detection_us = 0;
    int64_t admitted_local_detection_us = 0;
    uint32_t latest_detection_sample = 0;
    uint32_t capture_open = 0;
    uint32_t capture_played_through = 0;
    bool playback_end_known = false;
    int64_t first_write_us = 0;
    int64_t previous_write_us = 0;
    int64_t max_write_gap_us = 0;
    bool armed = false;
    bool signed_cold = false;
    uint32_t interrupt_ticket = 0;
    void Cancel() {
        s31_greeting_timing.End();
        interrupt_ticket = 0;
        active = -1;
        armed = false;
    }
};
WakeGreeting greeting;

struct ColdGreetingEnd {
    uint32_t ticket = 0;
    uint32_t sample = 0;
    int clip = -1;
    int64_t detection_us = 0;
    bool write_in_flight = false;
    bool ready = false;
};
ColdGreetingEnd cold_greeting_end;

struct InterruptGreeting {
    uint32_t ticket = 0;
    int64_t detection_us = 0;
    std::string sentence;
    bool stop_acknowledged = false;
};
InterruptGreeting interrupt_greeting;
bool greeting_handoff_answer = false;

// Protected by the same queue mutex as the existing cold-wake prompt.
struct ListeningWakeGreeting {
    uint32_t ticket = 0;
    bool tail_capture = false;
    bool ready = false;
    bool played = false;
    int64_t first_audio_ms = -1;
    uint32_t playback_end_sample = 0;
};
ListeningWakeGreeting listening_wake;

// A listening acknowledgment has its own receipt and never owns a TTS sentence.
struct QuestionCue {
    std::string sentence;
    S31QuestionCueDecoder decoder;
    uint32_t token = 0;
    uint32_t sample = 0;
    uint32_t revision = 0;
    size_t offset = 0;
    int clip = -1;
    int first_clip = -1;
    int elapsed_ms = -1;
    int tail_ms = -1;
    int end_ms = -1;
    int answer_ready_ms = -1;
    uint32_t dma_samples = 0;
    uint32_t dma_at = 0;
    int64_t origin_us = 0;
    int64_t play_at_us = 0;
    int64_t expected_audio_us = 0;
    int64_t near_since = 0;
    bool active = false;
    bool receipt_pending = false;
    bool end_pending = false;
    bool in_flight = false;
    bool playing = false;
    bool dma_reported = false;
    const char* end_reason = nullptr;

    void UpdateDma(uint32_t completed) {
        const auto descriptors = std::min<uint32_t>(completed - dma_at, S31TxDrain::kDescriptorCount);
        dma_samples -= std::min(dma_samples, descriptors * uint32_t(kGreetingDmaSamples));
        dma_at = completed;
    }

    void Cancel(const char* reason = "CANCELLED") {
        if (!active) return;
        active = playing = false;
        near_since = 0;
        end_reason = reason;
        end_ms = (esp_timer_get_time() - origin_us) / 1000;
        end_pending = true;
    }
};
QuestionCue question_cue;
uint32_t next_question_cue = 0;
unsigned question_choices = 0;
int last_question_clip = -1;

int64_t QuestionCueLengthUs(unsigned clip) {
    return S31QuestionCues::kClips[clip].size * int64_t(1000000) / S31QuestionCues::kRate;
}

unsigned PhrasesNear(int64_t available, bool must_fit = false, unsigned eligible = kAllPhrases) {
    int64_t costs[kPhraseCount];
    int64_t best = INT64_MAX;
    for (unsigned i = 0; i < kPhraseCount; ++i) {
        const auto lead = available - QuestionCueLengthUs(i);
        if (!(eligible & (1u << i)) || (must_fit && lead < 0)) {
            costs[i] = -1;
            continue;
        }
        costs[i] = lead >= 0 ? lead : -2 * lead;
        best = std::min(best, costs[i]);
    }
    if (best == INT64_MAX) return 0;
    unsigned suitable = 0;
    for (unsigned i = 0; i < kPhraseCount; ++i)
        if (costs[i] >= 0 && costs[i] <= best + 120000) suitable |= 1u << i;
    return suitable;
}

// This state shares the audio queue mutex. Parking a writer leaves its
// unwritten PCM, decoder and capture sequence intact.
constexpr int64_t kOwnerPauseTimeoutUs = 8000000;
constexpr int64_t kSameWakeDetectionUs = 260000;
constexpr int64_t kFixedCueNearSpeechUs = 80000;
constexpr int64_t kRemoteNearSpeechUs = 144000;
struct OwnerPlaybackPause {
    bool enabled = false;
    bool wake_flow = false;
    bool remote_open = false;
    bool named_cut = false;
    bool stream_wake = false;
    bool repeat_wake = false;
    int64_t last_named_us = 0;
    uint32_t last_named_sample = 0;
    std::string cut_sentence;
    uint32_t cut_generation = 0;
    uint32_t cut_ticket = 0;
    uint32_t peer_match_sample = 0;
    int64_t peer_match_us = 0;
    uint32_t cut_after = 0;
    bool cut_fenced = false;
    int64_t cut_detection_us = 0;
    AudioService::OwnerPauseEvent cut_receipt;

    // Begin the hardware drain fence only once the last old writer has retired.
    bool ObserveCutDrain(bool writer_retired, uint32_t sample) {
        if (!cut_detection_us || !writer_retired) return false;
        const auto completed = S31TxDrain::Completed();
        if (!cut_fenced) {
            cut_after = completed;
            cut_fenced = true;
        } else if (S31TxDrain::Complete(cut_after, completed)) {
            const auto elapsed = (esp_timer_get_time() - cut_detection_us) / 1000;
            ESP_LOGW("AudioService", "S31_WAKE_CUT_DRAIN ticket=%lu elapsed_ms=%lld",
                     static_cast<unsigned long>(cut_ticket), elapsed);
            cut_detection_us = 0;
            cut_receipt.sample = sample;
            cut_receipt.phase = "named_drained";
            cut_receipt.elapsed_ms = elapsed;
            if (events.size() >= 8) events.pop_front();
            events.push_back(std::move(cut_receipt));
            cut_receipt = {};
            return true;
        }
        return false;
    }
    bool armed = true;
    uint32_t next = 0;
    uint32_t generation = 0;
    int64_t started = 0;
    int64_t quiet_since = 0;
    int64_t cue_near_since = 0;
    uint32_t cue_near_sample = 0;
    int64_t last_wake_probe = 0;
    uint32_t wake_probe_generation = 0;
    bool fence_set = false;
    bool drained = false;
    uint32_t after = 0;
    AudioService::OwnerPauseEvent current;
    std::deque<AudioService::OwnerPauseEvent> events;

    void Report(const char* phase, uint32_t sample) {
        auto event = current;
        event.phase = phase;
        event.sample = sample;
        event.elapsed_ms = std::max<int64_t>(0, esp_timer_get_time() - started) / 1000;
        if (events.size() >= 8) events.pop_front();
        events.push_back(std::move(event));
    }

    void Begin(bool local, uint32_t prompt, const std::string& sentence,
               uint32_t audio_generation, uint32_t sample, int64_t now, bool wake) {
        if (++next == 0) ++next;
        current = {next, sample, local ? prompt : 0, local ? "" : sentence, nullptr, wake};
        generation = audio_generation;
        started = now;
        fence_set = drained = false;
        Report("begin", sample);
    }

    void Clear() {
        current = {};
        started = quiet_since = cue_near_since = 0;
        cue_near_sample = 0;
        armed = false;
    }

    bool ObserveQuiet(bool near, int64_t now) {
        if (armed) return true;
        if (near) quiet_since = 0;
        else if (!quiet_since) quiet_since = now;
        else if (now - quiet_since >= 180000) armed = true;
        return armed;
    }

    bool Service(uint32_t sample, int64_t now) {
        if (now - started >= kOwnerPauseTimeoutUs) {
            Report("expired", sample);
            Clear();
            return true;
        }
        if (!fence_set) {
            after = S31TxDrain::Completed();
            fence_set = true;
        }
        if (!drained && S31TxDrain::Complete(after, S31TxDrain::Completed())) {
            drained = true;
            Report("quiet", sample);
            return true;
        }
        return false;
    }
};
OwnerPlaybackPause owner_pause;

int16_t DecodeGreetingSample(uint8_t encoded) {
    const unsigned code = static_cast<uint8_t>(~encoded);
    const int magnitude = ((0x84 + ((code & 15) << 3)) << ((code >> 4) & 7)) - 0x84;
    return static_cast<int16_t>((code & 0x80) ? -magnitude : magnitude);
}
constexpr size_t kBacklogFrames = 640;  // 12.8 s at the negotiated 20 ms.
}
#endif

#ifdef XIAOZHI_LOCAL_FORMAL_REPLY_PROTOTYPE
#include "curated_math_reply_pcm.h"
#endif
#include <cstring>

#define RATE_CVT_CFG(_src_rate, _dest_rate, _channel)                                        \
    (esp_ae_rate_cvt_cfg_t) {                                                                \
        .src_rate = (uint32_t)(_src_rate), .dest_rate = (uint32_t)(_dest_rate),              \
        .channel = (uint8_t)(_channel), .bits_per_sample = ESP_AUDIO_BIT16, .complexity = 2, \
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,                                        \
    }

#define OPUS_DEC_CFG(_sample_rate, _frame_duration_ms)                                     \
    (esp_opus_dec_cfg_t) {                                                                 \
        .sample_rate = (uint32_t)(_sample_rate), .channel = ESP_AUDIO_MONO,                \
        .frame_duration =                                                                  \
            (esp_opus_dec_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(_frame_duration_ms), \
        .self_delimited = false,                                                           \
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
#include "engines/afe_audio_engine.h"
#else
#include "engines/lite_audio_engine.h"
#endif

#define TAG "AudioService"

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
S31PlaybackFace::Source S31PlaybackFace::Current() {
    auto write = face_write.load(std::memory_order_acquire);
    if (!write)
        return Source::Silent;
    const auto sent_at_write = face_tx_completed.load(std::memory_order_relaxed);
    const auto now = uint32_t(esp_timer_get_time() / 1000) & kFaceTimeMask;
    if (((now - (write & kFaceTimeMask)) & kFaceTimeMask) < kFaceTailLimitMs &&
        !S31TxDrain::Complete(sent_at_write, S31TxDrain::Completed()))
        return static_cast<Source>(write >> 30);
    // Never clear a write published while the LCD was evaluating the old tail.
    if (!face_write.compare_exchange_strong(write, 0, std::memory_order_acq_rel))
        return static_cast<Source>(write >> 30);
    return Source::Silent;
}
#endif

AudioService::AudioService() { event_group_ = xEventGroupCreate(); }

AudioService::~AudioService() {
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
    if (short_encoder_ != nullptr) {
        esp_opus_enc_close(short_encoder_);
    }
    if (opus_encoder_ != nullptr) {
        esp_opus_enc_close(opus_encoder_);
    }
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
    }
    if (input_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(input_resampler_);
    }
    if (output_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(output_resampler_);
    }
}

void AudioService::Initialize(AudioCodec* codec) {
    codec_ = codec;
    codec_->Start();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    greeting.last = Settings("s31-greeting").GetInt("last", -1);
#endif

#ifdef XIAOZHI_LOCAL_FORMAL_REPLY_PROTOTYPE
    // Build-only, curated catalog. This is not an intent recognizer or an
    // authorization bypass; no network endpoint can install arbitrary PCM.
    const bool primed = PrimeLocalReply(CuratedMathReply::kId, CuratedMathReply::kCatalogSha256,
                                        CuratedMathReply::kSampleRate, CuratedMathReply::kPcm,
                                        CuratedMathReply::kSamples);
    ESP_LOGI(TAG, "LOCAL_REPLY_PROTOTYPE primed=%d samples=%u rate=%d acoustic_verified=0", primed,
             static_cast<unsigned>(CuratedMathReply::kSamples), CuratedMathReply::kSampleRate);
#endif

    esp_opus_dec_cfg_t opus_dec_cfg =
        OPUS_DEC_CFG(codec->output_sample_rate(), OPUS_FRAME_DURATION_MS);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Audio decoder init: %d", ret);
    } else {
        decoder_sample_rate_ = codec->output_sample_rate();
        decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        decoder_frame_size_ = decoder_sample_rate_ / 1000 * OPUS_FRAME_DURATION_MS;
    }
    esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
    ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &opus_encoder_);
    if (opus_encoder_ == nullptr) {
        ESP_LOGE(TAG, "Audio encoder init: %d", ret);
    } else {
        encoder_sample_rate_ = 16000;
        encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        esp_opus_enc_get_frame_size(opus_encoder_, &encoder_frame_size_, &encoder_outbuf_size_);
        encoder_frame_size_ = encoder_frame_size_ / sizeof(int16_t);
    }

#if CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    // Keep the legacy encoder available for older peers and the local audio test.
    opus_enc_cfg.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_20_MS;
    if (esp_opus_enc_open(&opus_enc_cfg, sizeof(opus_enc_cfg), &short_encoder_) == ESP_AUDIO_ERR_OK) {
        int input_bytes = 0;
        esp_opus_enc_get_frame_size(short_encoder_, &input_bytes, &short_output_bytes_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (input_bytes == 640 && short_output_bytes_ > 0) {
            if (!encoded_mic.Allocate(kBacklogFrames, short_output_bytes_) ||
                !pending_pcm.Allocate(kBacklogFrames, input_bytes))
                ESP_LOGW(TAG, "Short capture backlog unavailable");
            else {
                static auto* storage = static_cast<S31WakePrefix::Frame*>(heap_caps_calloc(
                    S31WakePrefix::kFrames, sizeof(S31WakePrefix::Frame), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                wake_prefix.Attach(storage);
                if (!storage) ESP_LOGW(TAG, "S31_WAKE_PREFIX_UNAVAILABLE");
            }
        }
#endif
        if (input_bytes != 320 * sizeof(int16_t) || short_output_bytes_ <= 0) {
            esp_opus_enc_close(short_encoder_);
            short_encoder_ = nullptr;
        }
    }
#endif
    if (codec->input_sample_rate() != 16000) {
        esp_ae_rate_cvt_cfg_t input_resampler_cfg = RATE_CVT_CFG(
            codec->input_sample_rate(), ESP_AUDIO_SAMPLE_RATE_16K, codec->input_channels());
        auto resampler_ret = esp_ae_rate_cvt_open(&input_resampler_cfg, &input_resampler_);
        if (input_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Input resampler init: %d", resampler_ret);
        }
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
    audio_engine_ = std::make_unique<AfeAudioEngine>();
#else
    audio_engine_ = std::make_unique<LiteAudioEngine>();
#endif
    audio_engine_->OnOutput([this](std::vector<int16_t>&& data) {
        {
            std::lock_guard<std::mutex> lock(audio_queue_mutex_);
            if (!remote_sentence_.empty() && device_aec_enabled_)
                duck_.Observe(voice_detected_, codec_->RecentNearSpeech(), data.data(), data.size(),
                              esp_timer_get_time());
        }
        PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data));
    });
    audio_engine_->OnVadStateChange([this](bool speaking) {
        voice_detected_ = speaking;
        if (callbacks_.on_vad_change) {
            callbacks_.on_vad_change(speaking);
        }
    });
    audio_engine_->OnWakeWordDetected([this](const std::string& wake_word) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        {
            std::lock_guard<std::mutex> lock(audio_queue_mutex_);
            greeting.latest_detection_us = esp_timer_get_time();
            greeting.latest_detection_sample = capture_sample_end_;
            S31WakeEvidence::Get().Decision("LOCAL_MATCH", capture_sample_end_,
                                              uint32_t(greeting.latest_detection_us / 1000));
        }
#endif
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
        if (callbacks_.on_wake_word_detected) {
            callbacks_.on_wake_word_detected(wake_word);
        }
    });

    esp_timer_create_args_t audio_power_timer_args = {
        .callback =
            [](void* arg) {
                AudioService* audio_service = (AudioService*)arg;
                audio_service->CheckAndUpdateAudioPowerState();
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "audio_power_timer",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&audio_power_timer_args, &audio_power_timer_);
}

void AudioService::Start() {
    service_stopped_.store(false);
    xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                           AS_EVENT_AUDIO_PROCESSOR_RUNNING |
                                           AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

    esp_timer_start_periodic(audio_power_timer_, 1000000);

#if CONFIG_USE_AUDIO_PROCESSOR
    /* Start the audio input task */
    xTaskCreatePinnedToCore(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 3, this, 8, &audio_input_task_handle_, 0);

    /* Start the audio output task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048 * 2, this, 4, &audio_output_task_handle_);
#else
    /* Start the audio input task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 2, this, 8, &audio_input_task_handle_);

    /* Start the audio output task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048, this, 4, &audio_output_task_handle_);
#endif

    /* Start the opus codec task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->OpusCodecTask();
            vTaskDelete(NULL);
        },
        "opus_codec", 2048 * 12, this, 2, &opus_codec_task_handle_);
}

void AudioService::Stop() {
    esp_timer_stop(audio_power_timer_);
    service_stopped_.store(true);
    CancelColdWake();
    xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                         AS_EVENT_AUDIO_PROCESSOR_RUNNING);

    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        question_cue = {};
#endif
        remote_session_.clear();
        remote_sentence_.clear();
        remote_end_us_ = 0;
        remote_written_ = false;
        duck_.Reset();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        owner_pause.remote_open = false;
        S31LocalBarge::Get().End();
#endif
        audio_encode_queue_.clear();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        pending_pcm.Clear();
        encoded_mic.Clear();
#endif
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples) {
    if (!codec_->input_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableInput(true);
    }

    if (codec_->input_sample_rate() != sample_rate) {
        data.resize(samples * codec_->input_sample_rate() / sample_rate * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
        if (input_resampler_ != nullptr) {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            uint32_t in_sample_num = data.size() / codec_->input_channels();
            uint32_t output_samples = 0;
            esp_ae_rate_cvt_get_max_out_sample_num(input_resampler_, in_sample_num,
                                                   &output_samples);
            auto resampled = std::vector<int16_t>(output_samples * codec_->input_channels());
            uint32_t actual_output = output_samples;
            esp_ae_rate_cvt_process(input_resampler_, (esp_ae_sample_t)data.data(), in_sample_num,
                                    (esp_ae_sample_t)resampled.data(), &actual_output);
            resampled.resize(actual_output * codec_->input_channels());
            data = std::move(resampled);
        }
    } else {
        data.resize(samples * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
    }

    /* Update the last input time */
    last_input_time_ = std::chrono::steady_clock::now();
    debug_statistics_.input_count++;

#if CONFIG_USE_AUDIO_DEBUGGER
    // 音频调试：发送原始音频数据
    if (audio_debugger_ == nullptr) {
        audio_debugger_ = std::make_unique<AudioDebugger>();
    }
    audio_debugger_->Feed(data);
#endif

    return true;
}

void AudioService::AudioInputTask() {
    constexpr EventBits_t kAudioInputActiveBits = AS_EVENT_AUDIO_TESTING_RUNNING |
                                                  AS_EVENT_WAKE_WORD_RUNNING |
                                                  AS_EVENT_AUDIO_PROCESSOR_RUNNING;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            event_group_, kAudioInputActiveBits | AS_EVENT_AUDIO_INPUT_STOP_REQUEST, pdFALSE,
            pdFALSE, portMAX_DELAY);

        if (service_stopped_.load()) {
            // ADC continuous mode keeps its hardware mutex from start until stop,
            // so the input task that started it must also stop it before exiting.
            if (codec_->input_enabled()) {
                codec_->EnableInput(false);
            }
            break;
        }

        if (bits & AS_EVENT_AUDIO_INPUT_STOP_REQUEST) {
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

            // Recheck the active state in this task. Audio capture may have been
            // enabled after the timer posted the stop request.
            bits = xEventGroupGetBits(event_group_);
            if ((bits & kAudioInputActiveBits) == 0) {
                if (codec_->input_enabled()) {
                    codec_->EnableInput(false);
                }
                // Do not process the stale active bits returned by waitBits().
                continue;
            }
        }

        if (audio_input_need_warmup_.exchange(false)) {
            vTaskDelay(pdMS_TO_TICKS(120));
            continue;
        }

        /* Used for audio testing in NetworkConfiguring mode by clicking the BOOT button */
        if (bits & AS_EVENT_AUDIO_TESTING_RUNNING) {
            bool testing_queue_full = false;
            {
                std::lock_guard<std::mutex> lock(audio_queue_mutex_);
                testing_queue_full = audio_testing_queue_.full();
            }
            if (testing_queue_full) {
                ESP_LOGW(TAG, "Audio test queue full");
                EnableAudioTesting(false);
                continue;
            }
            std::vector<int16_t> data;
            int samples = OPUS_FRAME_DURATION_MS * 16000 / 1000;
            if (ReadAudioData(data, 16000, samples)) {
                // If input channels is 2, we need to fetch the left channel data
                if (codec_->input_channels() == 2) {
                    auto mono_data = std::vector<int16_t>(data.size() / 2);
                    for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
                        mono_data[i] = data[j];
                    }
                    data = std::move(mono_data);
                }
                PushTaskToEncodeQueue(kAudioTaskTypeEncodeToTestingQueue, std::move(data));
                continue;
            }
        }

        /* Feed the selected audio engine */
        if (bits & (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
            int samples = 160;  // 10ms
            std::vector<int16_t> data;
            if (ReadAudioData(data, 16000, samples)) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                S31WakeEvidence::Get().Mic(data.data(), data.size(), codec_->input_channels(),
                                          uint32_t(esp_timer_get_time() / 1000));
#endif
                audio_engine_->Feed(std::move(data));
                continue;
            }
        }

        // Read timeout/error should not terminate the input task.
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGW(TAG, "Audio input task stopped");
}

void AudioService::AudioOutputTask() {
    uint32_t first_write_generation = UINT32_MAX;
    std::vector<int16_t> output_slice;
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (greeting.active >= 0 || question_cue.active) return true;
#endif
            return !audio_playback_queue_.empty() || service_stopped_.load();
        });
        if (service_stopped_.load()) {
            break;
        }

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (greeting.active >= 0 && !audio_playback_queue_.empty()) {
            if (greeting_handoff_answer && audio_playback_queue_.front().remote_tts) {
                // The first decoded answer takes ownership at a write boundary.
                // Preserve the real render boundary for ASR after a shorter prompt.
                if (listening_wake.ticket && !listening_wake.ready) {
                    listening_wake.played = greeting.first_write_us != 0;
                    listening_wake.first_audio_ms = listening_wake.played
                        ? (greeting.first_write_us - greeting.detected_us) / 1000 : -1;
                    listening_wake.playback_end_sample = capture_sample_end_;
                    listening_wake.ready = true;
                    if (callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
                }
                ESP_LOGW(TAG, "S31_GREETING_HANDOFF clip=%d played=%d sample=%lu",
                         greeting.active, int(greeting.first_write_us != 0),
                         static_cast<unsigned long>(capture_sample_end_));
                greeting.Cancel();
                if (owner_pause.current.ticket && owner_pause.current.sentence.empty())
                    owner_pause.Clear();
            } else if (!greeting_handoff_answer && !greeting.interrupt_ticket && !listening_wake.ticket &&
                       !(owner_pause.current.ticket && owner_pause.current.sentence.empty())) {
                greeting.Cancel();
            }
        }
        if (greeting.active >= 0) {
            if (owner_pause.current.ticket && owner_pause.current.sentence.empty()) {
                const bool signal = owner_pause.Service(capture_sample_end_, esp_timer_get_time());
                const bool parked = owner_pause.current.ticket != 0;
                lock.unlock();
                if (signal && callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
                if (parked) vTaskDelay(1);
                continue;
            }
            const int index = greeting.active;
            const auto& clip = WakePromptAudio::kClips[index];
            const int64_t detected = greeting.detected_us;
            const uint32_t listening_ticket = listening_wake.ticket;
            const auto interrupt_ticket = greeting.interrupt_ticket;
            const auto speech = s31_greeting_timing.NearOnset();
            if (!greeting.signed_cold && !owner_pause.enabled && !listening_ticket && greeting.first_write_us && speech) {
                const size_t written_samples = greeting.offset;
                const int64_t wrote_at = greeting.first_write_us;
                const int64_t decision = esp_timer_get_time();
                const auto first_dma = s31_greeting_timing.FirstDma();
                const auto dma_gap = s31_greeting_timing.MaxDmaGap();
                const auto write_gap = greeting.max_write_gap_us;
                greeting.Cancel();
                output_in_flight_ = true;
                lock.unlock();
                // S31's output disable mutes the DAC and keeps the paired ADC
                // and TX clocks running. Keep the DAC muted while queued
                // greeting descriptors finish, before a different reply can play.
                codec_->EnableOutput(false);
                const auto muted_at = esp_timer_get_time();
                const auto mark = S31TxDrain::Completed();
                const auto drain_deadline = muted_at + 135000;
                while (!S31TxDrain::Complete(mark, S31TxDrain::Completed()) &&
                       esp_timer_get_time() < drain_deadline)
                    vTaskDelay(1);
                const bool hardware_drained = S31TxDrain::Complete(mark, S31TxDrain::Completed());
                ESP_LOGW(TAG, "S31_GREETING_BARGE clip=%d samples=%u detect_us=%lld write_us=%lld dma_us=%lu "
                         "speech_us=%lu decision_us=%lld mute_us=%lld drained=%d write_gap_us=%lld dma_gap_us=%lu",
                         index, unsigned(written_samples), detected, wrote_at,
                         static_cast<unsigned long>(first_dma), static_cast<unsigned long>(speech),
                         decision, muted_at, int(hardware_drained), write_gap, static_cast<unsigned long>(dma_gap));
                lock.lock();
                output_in_flight_ = false;
                const bool drained = MarkPlaybackDrainedLocked();
                audio_queue_cv_.notify_all();
                lock.unlock();
                if (drained && callbacks_.on_playback_drained) callbacks_.on_playback_drained();
                continue;
            }
            // Prime two aligned blocks before the first status update. Then
            // check the mic again on each ordinary 15 ms descriptor.
            const auto block_samples = greeting.offset == 0 ? 2 * kGreetingDmaSamples : kGreetingDmaSamples;
            const size_t count = std::min(block_samples, clip.size - greeting.offset);
            if (!owner_pause.wake_flow && listening_ticket && greeting.offset + count == clip.size) {
                listening_wake.tail_capture = wake_prefix.Begin(listening_ticket, esp_timer_get_time());
            }
            output_slice.resize(block_samples);
            for (size_t i = 0; i < count; ++i)
                output_slice[i] = DecodeGreetingSample(clip.data[greeting.offset + i]);
            std::fill(output_slice.begin() + count, output_slice.end(), 0);
            const bool first_write = !greeting.first_write_us;
            const auto selected_remaining = greeting.selected_remaining;
            greeting.first_write_pending = first_write;
            const auto cold_ticket = greeting.signed_cold && cold_greeting_end.detection_us == detected
                ? cold_greeting_end.ticket : 0;
            if (cold_ticket) {
                cold_greeting_end.write_in_flight = true;
                S31ColdGreetingDma::WatchWrite(cold_ticket);
            }
            output_in_flight_ = true;
            lock.unlock();
            if (!codec_->output_enabled()) {
                esp_timer_stop(audio_power_timer_);
                esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
                codec_->EnableOutput(true);
            }
            const bool wrote = codec_->OutputDataVerified(output_slice);
            const int64_t now = esp_timer_get_time();
            const bool audible = wrote && std::any_of(output_slice.begin(), output_slice.end(),
                [](int16_t v) { return v >= 16 || v <= -16; });
            last_output_time_ = std::chrono::steady_clock::now();
            lock.lock();
            if (cold_ticket && cold_greeting_end.ticket == cold_ticket)
                cold_greeting_end.write_in_flight = false;
            if (first_write && audible) {
                // Commit what reached the codec even if a newer wake was
                // received while this write was in flight.
                greeting.remaining = selected_remaining;
                greeting.opening_played = true;
                greeting.save_pending = greeting.save_pending || greeting.last != index;
                greeting.last = index;
                ESP_LOGW(TAG, "S31_GREETING_WRITE clip=%d remaining=%u elapsed_ms=%lld listening=%lu interrupt=%lu",
                         index, unsigned(__builtin_popcount(greeting.remaining)), (now - detected) / 1000,
                         static_cast<unsigned long>(listening_ticket), static_cast<unsigned long>(interrupt_ticket));
            }
            greeting.first_write_pending = false;
            if (greeting.armed && greeting.signed_cold && greeting.active < 0)
                PlayPendingWakeGreetingLocked();
            bool ended = false;
            int64_t max_gap = 0, finished_first_write = 0;
            if (greeting.active == index && greeting.detected_us == detected) {
                if (wrote && (audible || greeting.first_write_us))
                    MarkVoiceWrite(S31PlaybackFace::Source::Greeting);
                if (audible && !greeting.first_write_us) {
                    greeting.first_write_us = now;
                    if (greeting.interrupt_ticket)
                        ESP_LOGW(TAG, "S31_INTERRUPT_GREETING_WRITE ticket=%lu clip=%d elapsed_ms=%lld",
                                 static_cast<unsigned long>(greeting.interrupt_ticket), index, (now - detected) / 1000);
                }
                if (wrote) {
                    if (greeting.previous_write_us)
                        greeting.max_write_gap_us = std::max(greeting.max_write_gap_us, now - greeting.previous_write_us);
                    greeting.previous_write_us = now;
                    max_gap = greeting.max_write_gap_us;
                    greeting.offset += count;
                }
                finished_first_write = greeting.first_write_us;
                ended = wrote && greeting.offset == clip.size;
                if (ended || !wrote) {
                    greeting.Cancel();
                    if (owner_pause.enabled) {
                        owner_pause.armed = false;
                        owner_pause.quiet_since = 0;
                        owner_pause.cue_near_since = 0;
                    }
                }
            }
            bool listening_resumed = false;
            if (listening_ticket && listening_wake.ticket == listening_ticket && (ended || !wrote)) {
                // Retire the actual I2S descriptors before lifting the cue's
                // echo guard. The mic stays on and preserves near-end onset.
                auto mark = S31TxDrain::Completed();
                const int64_t deadline = esp_timer_get_time() + 135000;
                lock.unlock();
                while (ended && !S31TxDrain::Complete(mark, S31TxDrain::Completed()) &&
                       esp_timer_get_time() < deadline)
                    vTaskDelay(1);
                const bool retired = ended && S31TxDrain::Complete(mark, S31TxDrain::Completed());
                lock.lock();
                if (listening_wake.ticket == listening_ticket) {
                    if (wake_prefix.Owns(listening_ticket)) {
                        uint32_t dropped = 0;
                        wake_prefix.Finish(listening_ticket, esp_timer_get_time(), [&](const S31WakePrefix::Frame& frame) {
                            std::vector<int16_t> pcm(frame.samples, frame.samples + S31WakePrefix::kSamples);
                            QueueEncodeLocked(kAudioTaskTypeEncodeToSendQueue, std::move(pcm), frame.at, dropped);
                        });
                    }
                    listening_wake.first_audio_ms = finished_first_write > 0
                        ? (finished_first_write - detected) / 1000 : -1;
                    listening_wake.played = retired && finished_first_write > 0;
                    if (listening_wake.played) {
                        listening_wake.playback_end_sample = capture_sample_end_;
                        greeting.capture_played_through = capture_sample_end_;
                        greeting.playback_end_known = true;
                    }
                    listening_wake.ready = true;
                    listening_resumed = true;
                }
            }
            output_in_flight_ = false;
            if (greeting.active < 0 && greeting.armed)
                PlayPendingWakeGreetingLocked();
            const bool drained = MarkPlaybackDrainedLocked();
            audio_queue_cv_.notify_all();
            lock.unlock();
            if (ended) {
                ESP_LOGW(TAG, "S31_GREETING_END clip=%d samples=%u detect_us=%lld first_write_us=%lld dma_us=%lu "
                         "write_gap_us=%lld dma_gap_us=%lu",
                         index, unsigned(clip.size), detected, finished_first_write,
                         static_cast<unsigned long>(s31_greeting_timing.FirstDma()), max_gap,
                         static_cast<unsigned long>(s31_greeting_timing.MaxDmaGap()));
            }
            if (!wrote) ESP_LOGW(TAG, "S31_GREETING_WRITE_FAILED clip=%d", index);
            if ((drained || listening_resumed) && callbacks_.on_playback_drained)
                callbacks_.on_playback_drained();
            continue;
        }
        bool cue_ended = false;
        if (question_cue.active) {
            if (!audio_playback_queue_.empty()) {
                // Yield before a new cue write. The only remaining cue PCM
                // is whatever the codec already accepted in the previous slice.
                question_cue.Cancel(question_cue.playing ? "YIELD" : "ANSWER_READY");
            } else if (WriteQuestionCueSliceLocked(lock, output_slice)) {
                continue;
            }
            cue_ended = question_cue.end_pending;
        }
        if (audio_playback_queue_.empty()) {
            lock.unlock();
            if (cue_ended && callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
            continue;
        }
#endif
        auto task = std::move(audio_playback_queue_.front());
        audio_playback_queue_.pop_front();
        const uint32_t generation = playback_generation_;
        output_in_flight_ = true;
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (!codec_->output_enabled()) {
            esp_timer_stop(audio_power_timer_);
            esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
            codec_->EnableOutput(true);
        }

        lock.lock();
        if (generation != playback_generation_ || service_stopped_.load()) {
            output_in_flight_ = false;
            const bool notify_drained = MarkPlaybackDrainedLocked();
            audio_queue_cv_.notify_all();
            lock.unlock();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (cue_ended && callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
#endif
            if (notify_drained && callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            continue;
        }
        lock.unlock();

        // Do not append a whole old Opus frame after a cancellation. Recheck
        // ownership between 10ms PCM writes, without touching shared I2S clocks.
        // A driver write already in flight keeps output_in_flight_ true; this
        // is not a promise that hardware DMA or the speaker is already silent.
        const size_t slice_samples = std::max(1, codec_->output_sample_rate() / 100);
        for (size_t offset = 0; offset < task.pcm.size();) {
            lock.lock();
            bool owns_output = generation == playback_generation_ && !service_stopped_.load();
            lock.unlock();
            if (!owns_output)
                break;
            const size_t count = std::min(slice_samples, task.pcm.size() - offset);
            output_slice.assign(task.pcm.begin() + offset, task.pcm.begin() + offset + count);
            if (offset == 0 && task.local_reply_token != 0) {
                lock.lock();
                if (generation == playback_generation_ &&
                    local_reply_timing_.token == task.local_reply_token)
                    local_reply_timing_.first_write_started_us = esp_timer_get_time();
                lock.unlock();
            }
            const int64_t first_write_us = (offset == 0 && generation != first_write_generation)
                                               ? esp_timer_get_time() : 0;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            S31LocalBarge::Output barge_output = S31LocalBarge::Output::Legacy;
            uint16_t packed = 0;
            uint32_t parked_probe = 0;
#endif
            if (task.remote_tts) {
                lock.lock();
                bool current = generation == playback_generation_ && !service_stopped_;
                if (current && !remote_sentence_.empty()) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                    if (owner_pause.cut_generation == generation && owner_pause.cut_sentence == remote_sentence_) {
                        lock.unlock();
                        break;
                    }
                    if (owner_pause.current.ticket && owner_pause.generation == generation &&
                        owner_pause.current.sentence == remote_sentence_) {
                        const bool signal = owner_pause.Service(capture_sample_end_, esp_timer_get_time());
                        const bool parked = owner_pause.current.ticket != 0;
                        lock.unlock();
                        if (signal && callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
                        if (parked) vTaskDelay(1);
                        continue;
                    }
                    barge_output = S31LocalBarge::Get().Scale(output_slice.data(), output_slice.size(),
                                                             esp_timer_get_time() / 1000, &parked_probe);
                    current = barge_output != S31LocalBarge::Output::Stop;
                    if (barge_output == S31LocalBarge::Output::Park)
                        packed = audio_decode_queue_.size() + audio_playback_queue_.size() + 1;
                    if (barge_output == S31LocalBarge::Output::Legacy && !owner_pause.enabled)
#endif
                    duck_.Scale(output_slice.data(), output_slice.size(), esp_timer_get_time());
                }
                lock.unlock();
                if (!current)
                    break;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                if (barge_output == S31LocalBarge::Output::Park) {
                    if (S31LocalBarge::Get().ServicePause(esp_timer_get_time() / 1000,
                            generation, packed, parked_probe) &&
                            callbacks_.on_send_queue_available)
                        callbacks_.on_send_queue_available();
                    // The Opus decoder, PCM and offset remain intact. RX and
                    // the hardware TX clock continue while unwritten PCM waits.
                    vTaskDelay(1);
                    continue;
                }
#endif
            }
            offset += count;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            auto& flow = S31PlaybackFlow::Get();
            uint32_t dma_before = 0;
            if (task.remote_tts && task.capture_sequence) {
                flow.Writing(generation, task.capture_sequence, count);
                dma_before = S31TxDrain::Completed();
            }
            if (task.remote_tts) {
                lock.lock();
                if (generation == playback_generation_ && !remote_written_ &&
                    question_cue.elapsed_ms >= 0 && question_cue.sentence == remote_sentence_)
                    S31ColdGreetingDma::WatchAnswerWrite(question_cue.token);
                lock.unlock();
            }
#endif
            const bool written = codec_->OutputDataVerified(output_slice);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (task.remote_tts)
                flow.Written(generation, task.capture_sequence, count, written, dma_before,
                             uint32_t(esp_timer_get_time() / 1000));
            if (written && task.remote_tts) {
                lock.lock();
                if (generation == playback_generation_)
                    S31LocalBarge::Get().Rendered(barge_output, esp_timer_get_time() / 1000, count);
                lock.unlock();
            }
#endif
            if (written && task.remote_tts && callbacks_.on_first_remote_write) {
                const int64_t completed_us = esp_timer_get_time();
                lock.lock();
                const bool current = generation == playback_generation_ && !remote_sentence_.empty();
                const bool audible = current && (remote_written_ ||
                    std::any_of(output_slice.begin(), output_slice.end(),
                                [](int16_t v) { return v >= 16 || v <= -16; }));
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                if (audible && !(owner_pause.cut_generation == generation &&
                                 owner_pause.cut_sentence == remote_sentence_))
                    MarkVoiceWrite(S31PlaybackFace::Source::Answer);
#endif
                if (audible && !remote_written_) {
                    remote_written_ = true;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                    if (owner_pause.cut_generation != generation || owner_pause.cut_sentence != remote_sentence_)
                        greeting.opening_played = false;
                    S31WakeEvidence::Get().Begin(remote_sentence_, generation);
                    const bool cue_matches = question_cue.origin_us && question_cue.sentence == remote_sentence_;
                    const auto cue_sample = question_cue.sample;
                    const int cue_tail = question_cue.tail_ms;
                    const int answer_ready = question_cue.answer_ready_ms;
                    question_cue.UpdateDma(S31TxDrain::Completed());
                    const int cue_dma = question_cue.dma_samples / 16;
                    const int answer_write = cue_matches ? (completed_us - question_cue.origin_us) / 1000 : -1;
#endif
                    auto session = remote_session_, sentence = remote_sentence_;
                    const int64_t elapsed_ms = remote_end_us_ > 0 && completed_us >= remote_end_us_
                        ? (completed_us - remote_end_us_) / 1000 : -1;
                    lock.unlock();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                    flow.Audible(generation);
#endif
                    callbacks_.on_first_remote_write(std::move(session), std::move(sentence), generation, elapsed_ms);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                    if (cue_matches)
                        ESP_LOGI(TAG, "S31_CUE_HANDOFF sample=%lu ready_ms=%d first_ms=%d tail_ms=%d cue_dma_ms=%d",
                                 static_cast<unsigned long>(cue_sample), answer_ready, answer_write, cue_tail, cue_dma);
#endif
                } else {
                    lock.unlock();
                }
            }
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (task.remote_tts && task.capture_sequence && callbacks_.on_send_queue_available &&
                    flow.Due(uint32_t(esp_timer_get_time() / 1000)))
                callbacks_.on_send_queue_available();
#endif
            if (first_write_us != 0) {
                first_write_generation = generation;
                ESP_LOGI(TAG, "PLAYBACK_FIRST_WRITE generation=%lu at_us=%lld",
                         static_cast<unsigned long>(generation), static_cast<long long>(first_write_us));
            }
        }

        /* Update the last output time */
        last_output_time_ = std::chrono::steady_clock::now();
        debug_statistics_.playback_count++;

        bool notify_drained = false;
        lock.lock();
        const bool current_output = generation == playback_generation_ && !service_stopped_.load();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (owner_pause.ObserveCutDrain(true, capture_sample_end_) &&
            callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
#endif
#if CONFIG_USE_SERVER_AEC
        /* Record the timestamp for server AEC */
        if (current_output && task.timestamp > 0) {
            if (timestamp_queue_.full()) {
                timestamp_queue_.pop_front();
            }
            timestamp_queue_.push_back(task.timestamp);
        }
#endif
        output_in_flight_ = false;
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
        lock.unlock();

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (cue_ended && callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
#endif
        if (current_output && task.playback_id != 0 && callbacks_.on_playback_progress) {
            callbacks_.on_playback_progress(task.playback_id, task.media_position_ms);
        }
        if (notify_drained && callbacks_.on_playback_drained) {
            callbacks_.on_playback_drained();
        }
    }

    ESP_LOGW(TAG, "Audio output task stopped");
}

void AudioService::OpusCodecTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() {
            return service_stopped_.load() || !audio_encode_queue_.empty() ||
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                   !pending_pcm.Empty() ||
#endif
                   (!audio_decode_queue_.empty() &&
                    audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE);
        });
        if (service_stopped_.load()) {
            break;
        }

        /* Decode the audio from decode queue */
        if (!audio_decode_queue_.empty() &&
            audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE) {
            auto packet = std::move(audio_decode_queue_.front());
            audio_decode_queue_.pop_front();
            decode_in_flight_ = true;
            const uint32_t generation = playback_generation_;
            const bool reset_decoder = decoder_reset_pending_;
            decoder_reset_pending_ = false;
            audio_queue_cv_.notify_all();
            lock.unlock();

            AudioTask task;
            task.type = kAudioTaskTypeDecodeToPlaybackQueue;
            task.timestamp = packet->timestamp;
            task.remote_tts = packet->remote_tts;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            task.capture_sequence = packet->capture_sequence;
#endif
            task.playback_id = packet->playback_id;
            task.media_position_ms = packet->media_position_ms;

            SetDecodeSampleRate(packet->sample_rate, packet->frame_duration);
            bool decoded = false;
            if (opus_decoder_ != nullptr) {
                task.pcm.resize(decoder_frame_size_);
                esp_audio_dec_in_raw_t raw = {
                    .buffer = (uint8_t*)(packet->payload.data()),
                    .len = (uint32_t)(packet->payload.size()),
                    .consumed = 0,
                    .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                };
                esp_audio_dec_out_frame_t out_frame = {
                    .buffer = (uint8_t*)(task.pcm.data()),
                    .len = (uint32_t)(task.pcm.size() * sizeof(int16_t)),
                    .decoded_size = 0,
                };
                esp_audio_dec_info_t dec_info = {};
                std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
                if (reset_decoder)
                    esp_opus_dec_reset(opus_decoder_);
                auto ret = esp_opus_dec_decode(opus_decoder_, &raw, &out_frame, &dec_info);
                decoder_lock.unlock();
                if (ret == ESP_AUDIO_ERR_OK) {
                    task.pcm.resize(out_frame.decoded_size / sizeof(int16_t));
                    if (decoder_sample_rate_ != codec_->output_sample_rate() &&
                        output_resampler_ != nullptr) {
                        uint32_t target_size = 0;
                        esp_ae_rate_cvt_get_max_out_sample_num(output_resampler_, task.pcm.size(),
                                                               &target_size);
                        std::vector<int16_t> resampled(target_size);
                        uint32_t actual_output = target_size;
                        esp_ae_rate_cvt_process(output_resampler_, (esp_ae_sample_t)task.pcm.data(),
                                                task.pcm.size(), (esp_ae_sample_t)resampled.data(),
                                                &actual_output);
                        resampled.resize(actual_output);
                        task.pcm = std::move(resampled);
                    }
                    decoded = true;
                } else {
                    ESP_LOGE(TAG, "Resized decode: %d", ret);
                }
            } else {
                ESP_LOGE(TAG, "Decoder unavailable");
            }

            lock.lock();
            const bool current_decode =
                generation == playback_generation_ && !service_stopped_.load();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (current_decode && task.remote_tts)
                S31PlaybackFlow::Get().Decoded(generation, task.capture_sequence, packet->frame_duration,
                                                decoded ? task.pcm.size() : 0);
#endif
            if (decoded && current_decode) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                if (task.remote_tts && question_cue.origin_us &&
                    remote_sentence_ == question_cue.sentence && question_cue.answer_ready_ms < 0) {
                    question_cue.answer_ready_ms = (esp_timer_get_time() - question_cue.origin_us) / 1000;
                }
#endif
                audio_playback_queue_.push_back(std::move(task));
            }
            decode_in_flight_ = false;
            debug_statistics_.decode_count++;
            const bool notify_drained = MarkPlaybackDrainedLocked();
            audio_queue_cv_.notify_all();
            lock.unlock();
            if (!decoded && current_decode && task.playback_id != 0 && callbacks_.on_decode_error) {
                callbacks_.on_decode_error(task.playback_id);
            }
            if (notify_drained && callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            lock.lock();
        }
        /* Encode the audio to send queue */
        if (!audio_encode_queue_.empty()
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            || !pending_pcm.Empty()
#endif
        ) {
            AudioTask task;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (!pending_pcm.Empty()) {
                auto frame = pending_pcm.Pop(task.pcm);
                task.type = kAudioTaskTypeEncodeToSendQueue;
                task.capture_sequence = frame.sequence;
                task.capture_sample_end = frame.end;
                task.capture_format_epoch = frame.epoch;
                task.timestamp = frame.timestamp;
            } else
#endif
            {
                task = std::move(audio_encode_queue_.front());
                audio_encode_queue_.pop_front();
            }
            audio_queue_cv_.notify_all();
            lock.unlock();

            auto packet = std::make_unique<AudioStreamPacket>();
            const bool short_frame = task.type == kAudioTaskTypeEncodeToSendQueue &&
                                     task.pcm.size() == 320 && short_encoder_ != nullptr;
            void* encoder = short_frame ? short_encoder_ : opus_encoder_;
            const int input_samples = short_frame ? 320 : encoder_frame_size_;
            const int output_bytes = short_frame ? short_output_bytes_ : encoder_outbuf_size_;
            packet->frame_duration = short_frame ? 20 : OPUS_FRAME_DURATION_MS;
            packet->capture_sample_end = task.capture_sample_end;
            packet->sample_rate = 16000;
            packet->timestamp = task.timestamp;
            packet->capture_sequence = task.capture_sequence;

            bool capture_encoded = false;
            if (encoder != nullptr && task.pcm.size() == static_cast<size_t>(input_samples)) {
                packet->payload.resize(output_bytes);
                esp_audio_enc_in_frame_t in = {
                    .buffer = (uint8_t*)(task.pcm.data()),
                    .len = (uint32_t)(input_samples * sizeof(int16_t)),
                };
                esp_audio_enc_out_frame_t out = {
                    .buffer = packet->payload.data(),
                    .len = (uint32_t)output_bytes,
                    .encoded_bytes = 0,
                };
                auto ret = esp_opus_enc_process(encoder, &in, &out);
                if (ret == ESP_AUDIO_ERR_OK) {
                    packet->payload.resize(out.encoded_bytes);

                    if (task.type == kAudioTaskTypeEncodeToSendQueue) {
                        capture_encoded = true;
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            if (task.capture_format_epoch != capture_format_epoch_)
                                continue;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                            if (short_frame && encoded_mic.Ready()) {
                                S31CaptureQueue::Frame frame{packet->capture_sequence,
                                    packet->capture_sample_end, packet->timestamp, 0,
                                    static_cast<uint16_t>(packet->payload.size())};
                                if (!encoded_mic.Push(frame, packet->payload.data()))
                                    ++capture_gap_generation_;
                            } else
#endif
                            {
                                if (audio_send_queue_.size() >= (short_capture_ ? 3 : 1) * MAX_SEND_PACKETS_IN_QUEUE) {
                                    audio_send_queue_.pop_front();
                                    ++capture_gap_generation_;
                                }
                                audio_send_queue_.push_back(std::move(packet));
                            }
                        }
                        if (callbacks_.on_send_queue_available) {
                            callbacks_.on_send_queue_available();
                        }
                    } else if (task.type == kAudioTaskTypeEncodeToTestingQueue) {
                        bool testing_queue_full = false;
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            testing_queue_full = !audio_testing_queue_.push_back(std::move(packet));
                        }
                        if (testing_queue_full && callbacks_.on_audio_testing_queue_full) {
                            callbacks_.on_audio_testing_queue_full();
                        }
                    }
                    debug_statistics_.encode_count++;
                } else {
                    ESP_LOGE(TAG, "Encode: %d", ret);
                }
            } else {
                ESP_LOGE(TAG, "Encoder/frame %u/%u",
                         task.pcm.size(), encoder_frame_size_);
            }
            lock.lock();
            if (task.type == kAudioTaskTypeEncodeToSendQueue && !capture_encoded &&
                task.capture_format_epoch == capture_format_epoch_) {
                ++capture_gap_generation_;
            }
        }
    }

    ESP_LOGW(TAG, "Opus codec task stopped");
}

void AudioService::SetDecodeSampleRate(int sample_rate, int frame_duration) {
    if (decoder_sample_rate_ == sample_rate && decoder_duration_ms_ == frame_duration) {
        return;
    }
    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
        opus_decoder_ = nullptr;
    }
    decoder_lock.unlock();
    esp_opus_dec_cfg_t opus_dec_cfg = OPUS_DEC_CFG(sample_rate, frame_duration);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Audio decoder init: %d", ret);
        return;
    }
    decoder_sample_rate_ = sample_rate;
    decoder_duration_ms_ = frame_duration;
    decoder_frame_size_ = decoder_sample_rate_ / 1000 * frame_duration;

    auto codec = Board::GetInstance().GetAudioCodec();
    if (decoder_sample_rate_ != codec->output_sample_rate()) {
        ESP_LOGI(TAG, "Resampling audio from %d to %d", decoder_sample_rate_,
                 codec->output_sample_rate());
        if (output_resampler_ != nullptr) {
            esp_ae_rate_cvt_close(output_resampler_);
            output_resampler_ = nullptr;
        }
        esp_ae_rate_cvt_cfg_t output_resampler_cfg =
            RATE_CVT_CFG(decoder_sample_rate_, codec->output_sample_rate(), ESP_AUDIO_MONO);
        auto resampler_ret = esp_ae_rate_cvt_open(&output_resampler_cfg, &output_resampler_);
        if (output_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Output resampler init: %d", resampler_ret);
        }
    }
}

int64_t AudioService::CaptureTimeUs(uint32_t sample) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return RecentCaptureTimeLocked(sample);
}

int64_t AudioService::RecentCaptureTimeLocked(uint32_t sample) const {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    const unsigned count = std::min<uint32_t>(capture_anchor_count_, 128);
    for (unsigned i = 1; i < count; ++i) {
        const auto& newer = capture_anchors_[(capture_anchor_count_ - i) % 128];
        const auto& older = capture_anchors_[(capture_anchor_count_ - i - 1) % 128];
        const auto distance = newer.sample - older.sample;
        const auto offset = sample - older.sample;
        const auto elapsed = newer.time_us - older.time_us;
        // Interpolate only between adjacent, continuously paced capture anchors.
        if (distance == 2560 && offset <= distance && elapsed >= 120000 && elapsed <= 200000)
            return older.time_us + elapsed * offset / distance;
    }
#endif
    return 0;
}

void AudioService::RememberSpeechEnd(uint32_t sample) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    const auto time_us = RecentCaptureTimeLocked(sample);
    if (!time_us) return;
    for (const auto& end : speech_ends)
        if (end.sample == sample && end.time_us == time_us) return;
    speech_ends[next_speech_end++ % 64] = {sample, time_us};
#endif
}

int64_t AudioService::TakeSpeechEnd(uint32_t sample) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    const auto now = esp_timer_get_time();
    for (auto& end : speech_ends) {
        if (end.time_us && end.sample == sample) {
            const auto value = end.time_us;
            end = {};
            if (now >= value && now - value <= 180000000) return value;
        }
    }
#endif
    return RecentCaptureTimeLocked(sample);
}

void AudioService::ConfigureCaptureFrames(bool short_frames) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    short_capture_ = short_frames && SupportsShortFrames();
    ++capture_format_epoch_;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    capture_anchor_count_ = 0;
    for (auto& end : speech_ends) end = {};
    next_speech_end = 0;
#endif
    legacy_capture_.clear();
    audio_send_queue_.clear();
    audio_encode_queue_.clear();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    pending_pcm.Clear();
    encoded_mic.Clear();
#endif
    audio_queue_cv_.notify_all();
}

void AudioService::PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm) {
    uint32_t dropped_total = 0;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        const int64_t now = esp_timer_get_time();
        if (type == kAudioTaskTypeEncodeToSendQueue) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (listening_wake.ticket && !listening_wake.ready &&
                (!owner_pause.enabled || listening_wake.tail_capture)) {
                if (listening_wake.tail_capture) {
                    const bool near_speech = codec_->RecentNearSpeech();
                    if (!near_speech)
                        std::fill(pcm.begin(), pcm.end(), 0);
                    wake_prefix.Store(pcm.data(), pcm.size(), now, near_speech);
                }
                return;
            }
            const bool processed_voice = voice_detected_.load();
            const bool voice = greeting.active >= 0
                ? codec_->RecentNearSpeech() || (owner_pause.wake_flow && processed_voice)
                : processed_voice;
            if ((owner_pause.wake_flow || !(owner_pause.enabled && greeting.active >= 0)) &&
                wake_prefix.Store(pcm.data(), pcm.size(), now, voice)) return;
#endif
            if (cold_wake_.Store(std::move(pcm), now))
                return;
            if (wake_fallback_quiet_samples_ != 0) {
                if (voice_detected_) wake_fallback_quiet_samples_ = 1;
                else wake_fallback_quiet_samples_ += pcm.size();
                if (wake_fallback_quiet_samples_ >= 4000) wake_fallback_quiet_samples_ = 0;
                return;
            }
            if (wake_handoff_ && audio_encode_queue_.size() < MAX_ENCODE_TASKS_IN_QUEUE)
                wake_handoff_ = false;
        }
        QueueEncodeLocked(type, std::move(pcm), now, dropped_total);
    }

    /* Log outside the lock (UART writes are slow and would starve the codec task),
     * at most once per second. */
    if (dropped_total > 0) {
        int64_t now = esp_timer_get_time();
        if (now - last_encode_drop_log_time_ >= 1000000) {
            last_encode_drop_log_time_ = now;
            ESP_LOGW(TAG, "Encode backlog dropped: %lu",
                     (unsigned long)dropped_total);
        }
    }
}

void AudioService::QueueEncodeLocked(AudioTaskType type, std::vector<int16_t>&& pcm,
                                     int64_t captured_at, uint32_t& dropped_total) {
    AudioTask task;
    task.type = type;
    task.pcm = std::move(pcm);
    /* If the task is to send queue, we need to set the timestamp */
    if (type == kAudioTaskTypeEncodeToSendQueue) {
        capture_sample_end_ += task.pcm.size();
        if (SupportsShortFrames() && !short_capture_) {
            legacy_capture_.insert(legacy_capture_.end(), task.pcm.begin(), task.pcm.end());
            if (legacy_capture_.size() < 960) {
                return;
            }
            task.pcm.swap(legacy_capture_);
            legacy_capture_.clear();
        }
        task.capture_sample_end = capture_sample_end_;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (short_capture_ && cold_greeting_end.ticket && cold_greeting_end.clip >= 0 &&
            !cold_greeting_end.ready && !cold_greeting_end.write_in_flight &&
            (greeting.active < 0 || greeting.detected_us != cold_greeting_end.detection_us)) {
            const auto played_at = S31ColdGreetingDma::CompletedUs(cold_greeting_end.ticket);
            if (played_at > 0 && captured_at >= played_at) {
                // The prefix and live microphone use the same timestamped
                // frame path. Clamp to its start if earlier PCM was discarded.
                const auto samples_since = (captured_at - played_at) * 16000 / 1000000;
                cold_greeting_end.sample = task.capture_sample_end -
                    uint32_t(std::min<int64_t>(task.pcm.size(), samples_since));
                cold_greeting_end.ready = true;
                if (greeting.signed_cold && greeting.detected_us == cold_greeting_end.detection_us) {
                    greeting.capture_played_through = cold_greeting_end.sample;
                    greeting.playback_end_known = true;
                }
                if (callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
            }
        }
        if (question_cue.active) {
            const bool user_voice = captured_at > question_cue.origin_us + 220000 &&
                voice_detected_.load() && codec_->RecentNearSpeech();
            if (!user_voice) question_cue.near_since = 0;
            else if (!question_cue.near_since) question_cue.near_since = captured_at;
            else if (captured_at - question_cue.near_since >= kFixedCueNearSpeechUs) {
                question_cue.Cancel();
                audio_queue_cv_.notify_all();
            }
        }
        if (owner_pause.ObserveCutDrain(!output_in_flight_, capture_sample_end_) &&
            callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
        StartInterruptGreetingLocked();
        if (short_capture_ && remote_written_) {
            S31PlaybackFlow::Get().Residual(task.pcm.data(), task.pcm.size(), uint32_t(captured_at / 1000));
            S31WakeEvidence::Get().Afe(task.pcm.data(), task.pcm.size(), capture_sample_end_,
                                       uint32_t(captured_at / 1000), IsWakeWordRunning());
        }
        if (owner_pause.enabled && short_capture_) {
            const bool retired = owner_pause.current.ticket && !output_in_flight_ &&
                owner_pause.Service(capture_sample_end_, esp_timer_get_time());
            if (retired && callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
            const bool local = !greeting.interrupt_ticket && greeting.active >= 0 && greeting.first_write_us > 0;
            const bool remote = owner_pause.remote_open && remote_written_ &&
                !(owner_pause.cut_generation == playback_generation_ && owner_pause.cut_sentence == remote_sentence_);
            // The weaker vote still requires paired DMA-reference evidence from
            // two independent, pitched windows, plus the AFE voice decision.
            const bool near = codec_->RecentNearSpeech() || (remote &&
                S31NearVoice::Get().Recent(esp_timer_get_time() / 1000));
            // Require both the echo-screened microphone and the AFE voice decision.
            // The captured prefix preserves the beginning of a real interruption.
            const bool confirmed_near = (local || remote) && near && voice_detected_.load();
            if (!confirmed_near) owner_pause.cue_near_since = 0;
            else if (!owner_pause.cue_near_since) {
                owner_pause.cue_near_since = captured_at;
                owner_pause.cue_near_sample = capture_sample_end_ - task.pcm.size();
            }
            const bool sustained = confirmed_near && captured_at - owner_pause.cue_near_since >=
                (local ? kFixedCueNearSpeechUs : kRemoteNearSpeechUs);
            if (!owner_pause.current.ticket && owner_pause.ObserveQuiet(near, captured_at) &&
                near && (local || remote) && (!owner_pause.wake_flow || sustained)) {
                const uint32_t onset = remote && sustained ? owner_pause.cue_near_sample : capture_sample_end_;
                owner_pause.Begin(local, listening_wake.ticket, remote_sentence_,
                                  playback_generation_, onset, captured_at, false);
                if (callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
            }
        }
        if (short_capture_ && remote_written_ && !remote_sentence_.empty()) {
            auto& barge = S31LocalBarge::Get();
            // A queued RX block can predate the pause command. Use the local
            // current timer to advance the hardware fence and keep it
            // independent of whether acoustic interruption is enabled.
            const bool drained = !output_in_flight_ && barge.ServicePause(
                esp_timer_get_time() / 1000, playback_generation_,
                audio_decode_queue_.size() + audio_playback_queue_.size());
            const bool event = owner_pause.remote_open && device_aec_enabled_ && barge.Observe(
                captured_at / 1000, capture_sample_end_, task.pcm.data(), task.pcm.size());
            if ((drained || event) && callbacks_.on_send_queue_available)
                callbacks_.on_send_queue_available();
        }
#endif
        task.capture_format_epoch = capture_format_epoch_;
        if (++capture_sequence_ == 0) {
            ++capture_sequence_;
        }
        task.capture_sequence = capture_sequence_;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (short_capture_ && (capture_sequence_ & 7) == 0) {
            capture_anchors_[capture_anchor_count_++ % 128] = {capture_sample_end_, captured_at};
        }
#endif
    }
    if (type == kAudioTaskTypeEncodeToSendQueue && !timestamp_queue_.empty()) {
        task.timestamp = timestamp_queue_.front();
        timestamp_queue_.pop_front();
    }

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (short_capture_ && pending_pcm.Ready() && type == kAudioTaskTypeEncodeToSendQueue &&
        task.pcm.size() == 320) {
        S31CaptureQueue::Frame frame{task.capture_sequence, task.capture_sample_end,
            task.timestamp, task.capture_format_epoch, 640};
        if (!pending_pcm.Push(frame, task.pcm.data())) {
            ++capture_gap_generation_;
            dropped_total = ++debug_statistics_.encode_drop_count;
        }
        audio_queue_cv_.notify_all();
        return;
    }
#endif
    /* Microphone audio is realtime, so drop the oldest frame instead of blocking.
     * Blocking here would stall the audio engine task (AFE fetch) and deadlock the
     * whole input pipeline when the send queue stops being drained (e.g. network
     * congestion or a failed UDP send). */
    const size_t normal_cap = (short_capture_ ? 3 : 1) * MAX_ENCODE_TASKS_IN_QUEUE;
    const size_t limit = normal_cap + (wake_handoff_ ? kWakeExtraFrames : 0);
    if (audio_encode_queue_.size() >= limit) {
        if (audio_encode_queue_.front().type == kAudioTaskTypeEncodeToSendQueue) {
            ++capture_gap_generation_;
        }
        audio_encode_queue_.pop_front();
        dropped_total = ++debug_statistics_.encode_drop_count;
    }
    audio_encode_queue_.push_back(std::move(task));
    audio_queue_cv_.notify_all();
}

uint32_t AudioService::BeginColdWake() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    ++capture_format_epoch_;
    audio_encode_queue_.clear();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    greeting.opening_played = false;
    // A fresh audio connection starts its continuity counter at zero.
    // Losses after this point still advance the counter before transmission.
    capture_gap_generation_ = 0;
    pending_pcm.Clear();
    encoded_mic.Clear();
#endif
    audio_send_queue_.clear();
    legacy_capture_.clear();
    wake_handoff_ = false;
    wake_fallback_quiet_samples_ = 0;
    const auto now = esp_timer_get_time();
    const auto token = cold_wake_.Begin(now);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    cold_greeting_end = {};
    if (greeting.armed && greeting.signed_cold) {
        cold_greeting_end.ticket = token;
        cold_greeting_end.detection_us = greeting.detected_us;
    }
    S31ColdGreetingDma::Begin(cold_greeting_end.ticket);
    wake_prefix.Clear();
    if (greeting.armed) wake_prefix.Begin(token, now);
#endif
    return token;
}

uint32_t AudioService::PendingColdWake() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return cold_wake_.Token();
}

void AudioService::FinishColdWake(uint32_t token) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (!cold_wake_.Owns(token)) return;
    wake_handoff_ = true;
    uint32_t dropped = 0;
    bool intact;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (wake_prefix.Owns(token)) {
        const auto count = wake_prefix.Count();
        const bool sealed = wake_prefix.Sealed();
        // Older peers use the legacy queue. Never flush a partial prefix to it.
        if (!short_capture_ && count > kWakeExtraFrames) {
            wake_prefix.Clear();
            intact = false;
        } else {
            std::vector<int16_t> frame;
            intact = wake_prefix.Finish(token, esp_timer_get_time(), [&](const S31WakePrefix::Frame& item) {
                frame.assign(item.samples, item.samples + S31WakePrefix::kSamples);
                QueueEncodeLocked(kAudioTaskTypeEncodeToSendQueue, std::move(frame), item.at, dropped);
            });
        }
        cold_wake_.Clear();
        // A conversation that finished locally already includes its quiet tail.
        // Reopen the live stream only after a quiet boundary on the current mic.
        if (sealed) wake_fallback_quiet_samples_ = 1;
        ESP_LOGW(TAG, "S31_WAKE_HANDOFF ticket=%lu frames=%u intact=%d drops=%u sealed=%d",
                 static_cast<unsigned long>(token), unsigned(count), int(intact), unsigned(dropped), int(sealed));
    } else
#endif
    intact = cold_wake_.Finish(token, esp_timer_get_time(),
        [&](std::vector<int16_t>&& pcm, int64_t at) {
            QueueEncodeLocked(kAudioTaskTypeEncodeToSendQueue, std::move(pcm), at, dropped);
        });
    if (!intact) {
        wake_handoff_ = false;
        wake_fallback_quiet_samples_ = 1;
    }
}

void AudioService::CancelColdWake() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    cold_greeting_end = {};
    S31ColdGreetingDma::Begin(0);
    wake_prefix.Clear();
#endif
    if (cold_wake_.Token() || wake_handoff_) {
        ++capture_format_epoch_;
        audio_encode_queue_.clear();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        pending_pcm.Clear();
        encoded_mic.Clear();
#endif
        audio_send_queue_.clear();
        legacy_capture_.clear();
        audio_queue_cv_.notify_all();
    }
    cold_wake_.Clear();
    wake_handoff_ = false;
    wake_fallback_quiet_samples_ = 0;
}

bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait,
                                           uint32_t expected_generation) {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    if (expected_generation != UINT32_MAX && expected_generation != playback_generation_)
        return false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (packet->remote_tts && S31LocalBarge::Get().Stopped()) {
        S31PlaybackFlow::Get().Drop(playback_generation_, packet->capture_sequence, packet->frame_duration);
        return true;
    }
#endif
    const uint32_t generation = playback_generation_;
    if (audio_decode_queue_.size() >= static_cast<size_t>(packet->frame_duration == 20 ? 3 : 1) * MAX_DECODE_PACKETS_IN_QUEUE) {
        if (wait) {
            audio_queue_cv_.wait(lock, [this, generation, &packet]() {
                return service_stopped_.load() || generation != playback_generation_ ||
                       audio_decode_queue_.size() < static_cast<size_t>(packet->frame_duration == 20 ? 3 : 1) * MAX_DECODE_PACKETS_IN_QUEUE;
            });
        } else {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (packet->remote_tts && S31LocalBarge::Get().AbandonIfPaused(esp_timer_get_time() / 1000) &&
                    callbacks_.on_send_queue_available)
                callbacks_.on_send_queue_available();
#endif
            return false;
        }
    }
    if (service_stopped_.load() || generation != playback_generation_) {
        return false;
    }
    playback_drained_notified_ = false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (packet->remote_tts)
        S31PlaybackFlow::Get().Accepted(generation, packet->capture_sequence, packet->frame_duration);
#endif
    audio_decode_queue_.push_back(std::move(packet));
    audio_queue_cv_.notify_all();
    return true;
}

std::unique_ptr<AudioStreamPacket> AudioService::PopPacketFromSendQueue() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (!encoded_mic.Empty()) {
        auto packet = std::make_unique<AudioStreamPacket>();
        auto frame = encoded_mic.Pop(packet->payload);
        packet->sample_rate = 16000;
        packet->frame_duration = 20;
        packet->capture_sequence = frame.sequence;
        packet->capture_sample_end = frame.end;
        packet->timestamp = frame.timestamp;
        packet->capture_gap_generation = capture_gap_generation_;
        return packet;
    }
#endif
    if (audio_send_queue_.empty()) {
        return nullptr;
    }
    auto packet = std::move(audio_send_queue_.front());
    audio_send_queue_.pop_front();
    packet->capture_gap_generation = capture_gap_generation_;
    audio_queue_cv_.notify_all();
    return packet;
}

void AudioService::EncodeWakeWord() {
    if (audio_engine_) {
        audio_engine_->EncodeWakeWordData();
    }
}

const std::string& AudioService::GetLastWakeWord() const {
    static const std::string empty;
    return audio_engine_ ? audio_engine_->GetLastDetectedWakeWord() : empty;
}

std::vector<std::string> AudioService::GetWakeWords() const {
    return audio_engine_initialized_ ? audio_engine_->GetWakeWords() : std::vector<std::string>{};
}

bool AudioService::ApplyWakeIdentity(const std::string& name, const std::string& pinyin,
                                     const std::function<bool()>& commit) {
#if CONFIG_IDF_TARGET_ESP32S31
    return audio_engine_initialized_ &&
           static_cast<AfeAudioEngine*>(audio_engine_.get())->ApplyWakeIdentity(name, pinyin, commit);
#else
    return false;
#endif
}

std::unique_ptr<AudioStreamPacket> AudioService::PopWakeWordPacket() {
    auto packet = std::make_unique<AudioStreamPacket>();
    if (audio_engine_ && audio_engine_->GetWakeWordOpus(packet->payload)) {
        return packet;
    }
    return nullptr;
}

void AudioService::EnableWakeWordDetection(bool enable) {
    ESP_LOGD(TAG, "%s wake word detection", enable ? "Enabling" : "Disabling");
    if (enable) {
        if (!InitializeAudioEngine()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
#if !(CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31)
        auto* lite_engine = static_cast<LiteAudioEngine*>(audio_engine_.get());
        if (!lite_engine->RestoreWakeWordResources()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
#endif
        if (!audio_engine_->HasWakeWord()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                && !IsAudioProcessorRunning()
#endif
            ) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_engine_->EnableWakeWordDetection(true);
        xEventGroupSetBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableWakeWordDetection(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    }
}

void AudioService::ReleaseWakeWordResources() {
#if !(CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31)
    if (!audio_engine_initialized_) {
        return;
    }
    if (xEventGroupGetBits(event_group_) &
        (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
        ESP_LOGW(TAG, "Cannot release active WakeNet");
        return;
    }
    static_cast<LiteAudioEngine*>(audio_engine_.get())->ReleaseWakeWordResources();
#endif
}

void AudioService::EnableVoiceProcessing(bool enable, bool preserve_playback) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (!enable) {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        greeting.Cancel();
        audio_queue_cv_.notify_all();
    }
#endif
    if (!enable) CancelColdWake();
    ESP_LOGD(TAG, "%s voice processing", enable ? "Enabling" : "Disabling");

    if (enable) {
        if (!InitializeAudioEngine()) {
            return;
        }
        if (!preserve_playback)
            ResetDecoder();
        // Wake capture is normally already running. Do not pause it again at
        // every turn and lose the first syllable of a short acknowledgement.
        audio_input_need_warmup_ = !codec_->input_enabled();
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_engine_->EnableVoiceProcessing(true);
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableVoiceProcessing(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        legacy_capture_.clear();
    }
}

void AudioService::EnableAudioTesting(bool enable) {
    ESP_LOGI(TAG, "%s audio testing", enable ? "Enabling" : "Disabling");
    if (enable) {
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
        /* Copy audio_testing_queue_ to audio_decode_queue_ */
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        audio_decode_queue_.clear();
        audio_decode_queue_.swap(audio_testing_queue_);
        if (!audio_decode_queue_.empty()) {
            playback_drained_notified_ = false;
        }
        audio_queue_cv_.notify_all();
    }
}

bool AudioService::EnableUplinkNoiseSuppression(bool enable) {
    return audio_engine_initialized_ && audio_engine_->EnableUplinkNoiseSuppression(enable);
}

void AudioService::EnableDeviceAec(bool enable) {
    ESP_LOGI(TAG, "%s device AEC", enable ? "Enabling" : "Disabling");
    device_aec_enabled_ = enable;

    if (audio_engine_initialized_) {
        audio_engine_->EnableDeviceAec(enable);
    } else {
        ESP_LOGI(TAG, "Deferring AEC change until the audio engine is initialized");
    }
}

void AudioService::SetCallbacks(AudioServiceCallbacks& callbacks) { callbacks_ = callbacks; }

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
void AudioService::ArmWakeGreeting() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    greeting_handoff_answer = false;
    if (greeting.active >= 0)
        greeting.Cancel();
    greeting.detected_us = greeting.latest_detection_us;
    greeting.signed_cold = true;
    greeting.armed = greeting.detected_us > 0 && codec_->output_sample_rate() == WakePromptAudio::kRate;
}

void AudioService::PlayPendingWakeGreeting() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    PlayPendingWakeGreetingLocked();
}

bool AudioService::TakeColdGreetingEnd(uint32_t& ticket, uint32_t& playback_end_sample, int& clip) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (!cold_greeting_end.ready) return false;
    ticket = cold_greeting_end.ticket;
    playback_end_sample = cold_greeting_end.sample;
    clip = cold_greeting_end.clip;
    cold_greeting_end = {};
    S31ColdGreetingDma::Begin(0);
    return true;
}

bool AudioService::PlayPendingWakeGreetingLocked() {
    if (!greeting.armed || greeting.first_write_pending ||
        (!greeting.signed_cold && !IsAudioProcessorRunning()) || service_stopped_.load()) return false;
    greeting.armed = false;
    question_cue.Cancel();
    greeting.selected_remaining = greeting.remaining;
    greeting.active = NextPhrase(greeting.selected_remaining, greeting.last);
    greeting.capture_open = greeting.signed_cold ? capture_sample_end_ : greeting.latest_detection_sample;
    greeting.playback_end_known = false;
    if (greeting.signed_cold && cold_greeting_end.ticket &&
        greeting.detected_us == cold_greeting_end.detection_us)
        cold_greeting_end.clip = greeting.active;
    greeting.offset = 0;
    greeting.first_write_us = 0;
    greeting.previous_write_us = greeting.max_write_gap_us = 0;
    s31_greeting_timing.Start();
    playback_drained_notified_ = false;
    audio_queue_cv_.notify_all();
    return true;
}

bool AudioService::AcceptLocalWake() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (greeting.latest_detection_us <= greeting.admitted_local_detection_us)
        return false;
    greeting.admitted_local_detection_us = greeting.latest_detection_us;
    return true;
}

bool AudioService::IsOpeningWakeRepeat() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return IsOpeningWakeRepeatLocked(greeting.latest_detection_us, true);
}

bool AudioService::IsOpeningWakeRepeatLocked(int64_t detected, bool local_detection) const {
    if (interrupt_greeting.ticket &&
        detected - interrupt_greeting.detection_us < kSameWakeDetectionUs) return true;
    if (greeting.active < 0 && !greeting.first_write_pending) return false;
    if (detected - greeting.detected_us < kSameWakeDetectionUs) return true;
    // An active greeting needs independent microphone evidence before a
    // board match can replace it. The peer already checks the audio it matched.
    return local_detection && !codec_->RecentNearSpeech() &&
           !S31NearVoice::Get().Recent(detected / 1000);
}

bool AudioService::BeginListeningWakeGreeting(uint32_t ticket, uint32_t& capture_before) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    const uint32_t after_greeting = greeting.latest_detection_sample - greeting.capture_played_through;
    const bool new_detection = greeting.playback_end_known && after_greeting && after_greeting < 0x80000000u;
    if (!ticket || listening_wake.ticket || greeting.active >= 0 || greeting.first_write_pending || cold_wake_.Token() ||
        (owner_pause.wake_flow && greeting.opening_played && !new_detection) ||
        !short_capture_ || codec_->output_sample_rate() != WakePromptAudio::kRate ||
        greeting.latest_detection_us <= 0)
        return false;
    greeting.detected_us = greeting.latest_detection_us;
    greeting.signed_cold = false;
    greeting.armed = true;
    if (!PlayPendingWakeGreetingLocked()) {
        greeting.armed = false;
        return false;
    }
    greeting_handoff_answer = false;
    capture_before = owner_pause.wake_flow ? greeting.latest_detection_sample : capture_sample_end_;
    if (owner_pause.wake_flow) {
        owner_pause.armed = true;
        owner_pause.cue_near_since = 0;
    }
    listening_wake = {};
    listening_wake.ticket = ticket;
    return true;
}

bool AudioService::TakeListeningWakeGreeting(uint32_t ticket, bool& played, int64_t& first_audio_ms) {
    uint32_t unused = 0;
    return TakeListeningWakeGreeting(ticket, played, first_audio_ms, unused);
}

bool AudioService::TakeListeningWakeGreeting(uint32_t ticket, bool& played, int64_t& first_audio_ms,
                                             uint32_t& playback_end_sample) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (!ticket || listening_wake.ticket != ticket || !listening_wake.ready)
        return false;
    played = listening_wake.played;
    first_audio_ms = listening_wake.first_audio_ms;
    playback_end_sample = listening_wake.playback_end_sample;
    listening_wake = {};
    return true;
}

void AudioService::CancelListeningWakeGreeting(uint32_t ticket) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (ticket && listening_wake.ticket == ticket) {
        greeting.Cancel();
        if (wake_prefix.Owns(ticket)) wake_prefix.Clear();
        listening_wake = {};
        audio_queue_cv_.notify_all();
    }
}

bool AudioService::PlayQuestionCue(uint32_t speech_end, const std::string& sentence,
                                   uint32_t expected_audio_ms, uint32_t revision, uint32_t fit_ms) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    const bool revise = sentence == question_cue.sentence;
    if (sentence.empty() || service_stopped_.load() ||
        !short_capture_ || !IsAudioProcessorRunning() || codec_->output_sample_rate() != S31QuestionCues::kRate ||
        greeting.active >= 0 || !audio_playback_queue_.empty() ||
        (remote_sentence_ == sentence && remote_written_))
        return false;
    if (revise && (!question_cue.active || question_cue.playing || question_cue.in_flight ||
                  question_cue.sample != speech_end || !question_cue.revision || revision <= question_cue.revision))
        return false;
    int64_t origin = revise ? question_cue.origin_us : 0;
    if (!revise) {
        for (const auto& end : speech_ends)
            if (end.sample == speech_end && end.time_us > origin)
                origin = end.time_us;
        if (origin <= question_cue.origin_us)
            return false;
    }
    const auto now = esp_timer_get_time();
    if (!origin || origin > now || now - origin > kQuestionCueMaxAgeUs)
        return false;
    const int64_t expected = expected_audio_ms ? origin + int64_t(expected_audio_ms) * 1000 : 0;
    if (!revision && expected && expected - now < kQuestionCueMinimumRoomUs)
        return false;
    if (!revise) {
        if (++next_question_cue == 0) ++next_question_cue;
        question_cue = {};
        question_cue.token = next_question_cue;
        question_cue.sentence = sentence;
        question_cue.sample = speech_end;
        question_cue.origin_us = origin;
        question_cue.dma_at = S31TxDrain::Completed();
        S31ColdGreetingDma::BeginCue(question_cue.token);
    }
    question_cue.active = true;
    question_cue.revision = revision;
    question_cue.expected_audio_us = expected;
    const bool immediate = !expected && S31GreetingHandoff::question_cue_immediate.load();
    question_cue.play_at_us = immediate ? now : origin + kLegacyQuestionCueDelayUs;
    if (immediate && fit_ms && question_cue.clip < 0) {
        const auto available = question_choices ? question_choices : kAllPhrases;
        question_cue.clip = NextPhrase(question_choices, last_question_clip,
                                      PhrasesNear(int64_t(fit_ms) * 1000, false, available));
    }
    if (revision) {
        const auto available = expected - now - kQuestionCueHandoffSlackUs;
        const auto fitting = PhrasesNear(available, true);
        if (!fitting) {
            question_cue.Cancel("SHORT_WINDOW");
        } else {
            if (question_cue.clip < 0 || !(fitting & (1u << question_cue.clip))) {
                auto choices = question_choices;
                question_cue.clip = NextPhrase(choices, last_question_clip, fitting);
            }
            question_cue.play_at_us = expected - kQuestionCueHandoffSlackUs -
                                      QuestionCueLengthUs(question_cue.clip);
        }
    } else if (expected) {
        const int clip = NextPhrase(question_choices, last_question_clip, PhrasesNear(expected - now));
        question_cue.clip = clip;
        question_cue.play_at_us = std::max(now, expected - QuestionCueLengthUs(clip));
    }
    audio_queue_cv_.notify_all();
    return true;
}

void AudioService::CancelQuestionCue(const std::string& sentence) {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        if (!question_cue.active || (!sentence.empty() && sentence != question_cue.sentence))
            return;
        question_cue.Cancel();
        notify = question_cue.revision || question_cue.tail_ms >= 0;
        audio_queue_cv_.notify_all();
    }
    if (notify && callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
}

bool AudioService::WriteQuestionCueSliceLocked(std::unique_lock<std::mutex>& lock,
                                                std::vector<int16_t>& pcm) {
    const auto now = esp_timer_get_time();
    if (!question_cue.playing) {
        if (now - question_cue.origin_us > kQuestionCueMaxAgeUs) {
            question_cue.Cancel("EXPIRED");
            return false;
        }
        const auto room = question_cue.revision ? QuestionCueLengthUs(question_cue.clip)
                                               : kQuestionCueMinimumRoomUs;
        if (question_cue.expected_audio_us && question_cue.expected_audio_us - now < room) {
            question_cue.Cancel("SHORT_WINDOW");
            return false;
        }
        const auto remaining = question_cue.play_at_us - now;
        if (remaining > 0) {
            audio_queue_cv_.wait_for(lock, std::chrono::microseconds(remaining));
            return true;
        }
        if (question_cue.clip < 0)
            question_cue.clip = NextPhrase(question_choices, last_question_clip);
        if (question_cue.revision) {
            if (!(question_choices & (1u << question_cue.clip))) question_choices = kAllPhrases;
            question_choices &= ~(1u << question_cue.clip);
        }
        last_question_clip = question_cue.clip;
        question_cue.playing = true;
        playback_drained_notified_ = false;
    }

    const auto& clip = S31QuestionCues::kClips[question_cue.clip];
    const auto dma_before = S31TxDrain::Completed();
    question_cue.UpdateDma(dma_before);
    if (question_cue.dma_samples >= kQuestionCueDmaSamples) {
        // Only a short local slice can be ahead of the real answer. The
        // decoder can wake this wait immediately with the first body PCM.
        audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(2));
        return true;
    }
    const auto token = question_cue.token;
    const size_t count = std::min(kGreetingDmaSamples, clip.size - question_cue.offset);
    pcm.resize(kGreetingDmaSamples);
    for (size_t i = 0; i < count; ++i)
        pcm[i] = question_cue.decoder.Next(clip.data, question_cue.offset + i);
    std::fill(pcm.begin() + count, pcm.end(), 0);
    question_cue.in_flight = true;
    output_in_flight_ = true;
    lock.unlock();
    if (!codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableOutput(true);
    }
    S31ColdGreetingDma::WatchCueWrite(token);
    const bool wrote = codec_->OutputDataVerified(pcm);
    const auto written = esp_timer_get_time();
    last_output_time_ = std::chrono::steady_clock::now();
    const bool audible = wrote && std::any_of(pcm.begin(), pcm.end(),
        [](int16_t value) { return value >= 16 || value <= -16; });
    lock.lock();
    bool receipt = false;
    bool tail_receipt = false;
    int elapsed = -1, selected = -1;
    uint32_t sample = 0;
    if (question_cue.token == token) {
        question_cue.in_flight = false;
        if (wrote) question_cue.dma_samples += kGreetingDmaSamples;
        question_cue.UpdateDma(S31TxDrain::Completed());
        if (wrote && question_cue.active && (audible || question_cue.elapsed_ms >= 0))
            MarkVoiceWrite(S31PlaybackFace::Source::Cue);
        if (audible)
            question_cue.tail_ms = (written - question_cue.origin_us) / 1000;
        if (audible && question_cue.elapsed_ms < 0) {
            question_cue.elapsed_ms = (written - question_cue.origin_us) / 1000;
            question_cue.first_clip = question_cue.clip;
            receipt = question_cue.receipt_pending = true;
            elapsed = question_cue.elapsed_ms;
            selected = question_cue.clip;
            sample = question_cue.sample;
        }
        question_cue.offset += count;
        if (!wrote) {
            question_cue.Cancel("FAILED");
        } else if (question_cue.active && question_cue.offset == clip.size) {
            question_cue.Cancel("COMPLETE");
        }
        tail_receipt = question_cue.end_pending && (question_cue.revision || question_cue.tail_ms >= 0);
    }
    output_in_flight_ = false;
    const bool drained = MarkPlaybackDrainedLocked();
    audio_queue_cv_.notify_all();
    lock.unlock();
    if (receipt) {
        ESP_LOGW(TAG, "S31_QUESTION_CUE_WRITE sample=%lu clip=%d elapsed_ms=%d",
                 static_cast<unsigned long>(sample), selected, elapsed);
    }
    if ((receipt || tail_receipt) && callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
    if (drained && callbacks_.on_playback_drained) callbacks_.on_playback_drained();
    return true;
}

bool AudioService::TakeQuestionCueDma(uint32_t& sample, int& clip, int& cue_first_ms,
                                      int& cue_end_ms, int& answer_first_ms, int& gap_ms) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (!question_cue.token || question_cue.active || question_cue.in_flight ||
        question_cue.dma_reported || question_cue.elapsed_ms < 0)
        return false;
    const auto times = S31ColdGreetingDma::CueTimes(question_cue.token);
    if (!times.first || !times.last || !times.answer)
        return false;
    question_cue.dma_reported = true;
    sample = question_cue.sample;
    clip = question_cue.first_clip;
    cue_first_ms = int((times.first - question_cue.origin_us) / 1000);
    cue_end_ms = int((times.last - question_cue.origin_us) / 1000);
    answer_first_ms = int((times.answer - question_cue.origin_us) / 1000);
    gap_ms = int((times.answer - times.last) / 1000);
    return true;
}

bool AudioService::TakeQuestionCueWrite(bool ended, uint32_t& speech_end, std::string& sentence,
                                         int& clip, int& elapsed_ms, const char*& reason,
                                         uint32_t& revision, int& answer_ready_ms) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (ended) {
        if (!question_cue.end_pending || question_cue.in_flight)
            return false;
        question_cue.end_pending = false;
        if (question_cue.tail_ms < 0 && !question_cue.revision) return false;
    } else {
        if (!question_cue.receipt_pending) return false;
        question_cue.receipt_pending = false;
    }
    speech_end = question_cue.sample;
    sentence = question_cue.sentence;
    const bool skipped = ended && question_cue.tail_ms < 0;
    clip = skipped ? -1 : question_cue.first_clip;
    elapsed_ms = ended ? (skipped ? question_cue.end_ms : question_cue.tail_ms) : question_cue.elapsed_ms;
    reason = ended ? question_cue.end_reason : nullptr;
    revision = question_cue.revision;
    answer_ready_ms = ended ? question_cue.answer_ready_ms : -1;
    return true;
}

void AudioService::EnableOwnerPause(bool enabled, bool wake_flow) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    owner_pause.Clear();
    owner_pause.events.clear();
    if (greeting.interrupt_ticket) greeting.Cancel();
    interrupt_greeting = {};
    owner_pause.repeat_wake = false;
    owner_pause.last_named_us = 0;
    owner_pause.stream_wake = false;
    owner_pause.named_cut = false;
    owner_pause.cut_sentence.clear();
    owner_pause.cut_detection_us = 0;
    owner_pause.cut_fenced = false;
    owner_pause.cut_ticket = 0;
    owner_pause.peer_match_us = 0;
    owner_pause.cut_receipt = {};
    owner_pause.enabled = enabled;
    owner_pause.wake_flow = enabled && wake_flow;
    owner_pause.armed = true;
    owner_pause.last_wake_probe = 0;
    if (!enabled) question_cue = {};
    audio_queue_cv_.notify_all();
}

void AudioService::NamedWakeStopAcknowledged(const std::string& sentence) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (interrupt_greeting.ticket && interrupt_greeting.sentence == sentence) {
        interrupt_greeting.stop_acknowledged = true;
        StartInterruptGreetingLocked();
    }
}

void AudioService::StartInterruptGreetingLocked() {
    if (!interrupt_greeting.ticket) return;
    const auto age = esp_timer_get_time() - interrupt_greeting.detection_us;
    if ((!S31GreetingHandoff::peer.load() && age > 2000000) ||
        !owner_pause.named_cut || service_stopped_.load()) {
        interrupt_greeting = {};
        return;
    }
    // New peers use the board's DMA fence. The independent server STOP
    // receipt can travel concurrently with the replacement greeting.
    if (owner_pause.cut_detection_us || greeting.active >= 0 || greeting.first_write_pending ||
        !IsAudioProcessorRunning() ||
        (!S31GreetingHandoff::peer.load() && !interrupt_greeting.stop_acknowledged && age < 550000)) return;
    greeting.armed = true;
    greeting.signed_cold = false;
    greeting.detected_us = interrupt_greeting.detection_us;
    greeting.interrupt_ticket = interrupt_greeting.ticket;
    if (PlayPendingWakeGreetingLocked()) interrupt_greeting = {};
    else greeting.Cancel();
}

void AudioService::EnableNamedWakeCut(bool enabled) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    owner_pause.named_cut = enabled && owner_pause.wake_flow;
}

void AudioService::EnableStreamWake(bool enabled) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    owner_pause.stream_wake = owner_pause.named_cut && enabled;
}

void AudioService::EnableRepeatWake(bool enabled) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    owner_pause.repeat_wake = owner_pause.stream_wake && enabled;
}

bool AudioService::HandleStreamWake(const std::string& session, const std::string& sentence,
                                    uint32_t sample, uint32_t parent, uint32_t matched_sample) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    const uint32_t age = capture_sample_end_ - matched_sample;
    const auto now = esp_timer_get_time();
    const auto reject = [&](const char* reason) {
        S31WakeEvidence::Get().Decision(reason, sample, uint32_t(now / 1000));
        return false;
    };
    if (!owner_pause.stream_wake || !short_capture_) return reject("PEER_INACTIVE");
    if (age > 24000 || matched_sample - sample > 10240) return reject("PEER_EXPIRED");
    const uint32_t from_local = matched_sample - greeting.latest_detection_sample;
    const bool follows_local = greeting.latest_detection_us && now - greeting.latest_detection_us < 1800000 &&
        (from_local < 6400 || from_local > UINT32_MAX - 6400);
    if (follows_local) return reject("PEER_DUPLICATE");
    if (!parent && sentence.empty()) {
        if (greeting.playback_end_known) {
            const uint32_t from_prompt_end = sample - greeting.capture_played_through;
            if (!from_prompt_end || from_prompt_end >= 0x80000000u)
                return reject("PEER_GREETING_SPAN");
        } else if (greeting.opening_played) {
            return reject("PEER_GREETING_UNCONFIRMED");
        }
        if (greeting.active >= 0 || greeting.first_write_pending ||
            interrupt_greeting.ticket || listening_wake.ticket ||
            cold_wake_.Token() || owner_pause.remote_open || !IsPlaybackDrainedLocked())
            return reject("PEER_SCOPE");
        greeting.latest_detection_us = now;
        greeting.latest_detection_sample = sample;
        owner_pause.peer_match_us = now;
        owner_pause.peer_match_sample = matched_sample;
        return true;
    }
    if (parent) {
        // The app already checked the signed profile and live WebSocket session.
        if (!owner_pause.repeat_wake || !sentence.empty() || greeting.active < 0 ||
            greeting.interrupt_ticket != parent) return reject("PEER_SCOPE");
    } else if (session != remote_session_ || sentence.empty() || sentence != remote_sentence_ ||
               !remote_written_ || greeting.active >= 0 ||
               (!owner_pause.remote_open && IsPlaybackDrainedLocked())) return reject("PEER_SCOPE");
    if (!parent && owner_pause.cut_generation == playback_generation_ && owner_pause.cut_sentence == sentence)
        return reject("PEER_DUPLICATE");
    if (owner_pause.last_named_us && now-owner_pause.last_named_us < 2400000) {
        const uint32_t distance = sample-owner_pause.last_named_sample;
        if (distance >= 0x80000000u || distance < 3200) return reject("PEER_DUPLICATE");
    }
    ESP_LOGW(TAG, "S31_PEER_WAKE age_samples=%lu parent=%lu",
             static_cast<unsigned long>(age), static_cast<unsigned long>(parent));
    const bool accepted = HandleOwnerWakeLocked(!parent, now, sample);
    if (accepted) {
        owner_pause.peer_match_us = now;
        owner_pause.peer_match_sample = matched_sample;
    }
    S31WakeEvidence::Get().Decision(accepted ? "PEER_ACCEPTED" : "PEER_NO_PLAYBACK",
                                    sample, uint32_t(now / 1000));
    return accepted;
}

bool AudioService::SuppressPeerWakeDuplicate() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (!owner_pause.peer_match_us || esp_timer_get_time() - owner_pause.peer_match_us >= 1800000)
        return false;
    const uint32_t distance = greeting.latest_detection_sample - owner_pause.peer_match_sample;
    return distance < 6400 || distance > UINT32_MAX - 6400;
}

bool AudioService::HandleOwnerWakeDuringPlayback(bool speaking) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    const bool accepted = HandleOwnerWakeLocked(speaking, greeting.latest_detection_us, greeting.latest_detection_sample);
    S31WakeEvidence::Get().Decision(accepted ? "LOCAL_ACCEPTED" : "LOCAL_NO_PLAYBACK",
                                    greeting.latest_detection_sample, uint32_t(greeting.latest_detection_us / 1000));
    return accepted;
}

bool AudioService::HandleOwnerWakeLocked(bool speaking, int64_t detected, uint32_t detected_sample) {
    const bool local = greeting.active >= 0;
    const bool cue = question_cue.playing;
    const bool buffered_remote = !remote_sentence_.empty() && !IsPlaybackDrainedLocked() &&
                                 !local && !cue;
    if (owner_pause.named_cut && (local || cue || owner_pause.remote_open || buffered_remote)) {
        if (local && IsOpeningWakeRepeatLocked(detected, detected == greeting.latest_detection_us))
            return true;
        const bool remote = !local && (owner_pause.remote_open || buffered_remote) && !remote_sentence_.empty();
        if (remote && owner_pause.cut_generation == playback_generation_ &&
            owner_pause.cut_sentence == remote_sentence_) return true;
        if (!local && !cue && !speaking && !remote_written_) return false;
        if (++owner_pause.next == 0) ++owner_pause.next;
        S31GreetingHandoff::binding_wake.store(S31GreetingHandoff::peer.load());
        greeting_handoff_answer = false;
        OwnerPauseEvent event{owner_pause.next, detected_sample,
                              local ? listening_wake.ticket : 0,
                              remote ? remote_sentence_ : "", "named_cut", true};
        event.parent_ticket = local && owner_pause.repeat_wake ? greeting.interrupt_ticket : 0;
        event.question_cue = !remote && cue;
        event.cue_sample = cue ? question_cue.sample : 0;
        if (owner_pause.events.size() >= 8) owner_pause.events.pop_front();
        owner_pause.events.push_back(event);
        // The normal TTS stop may have arrived while its decoded tail is still audible.
        if (remote) {
            owner_pause.cut_sentence = remote_sentence_;
            owner_pause.cut_generation = playback_generation_;
        }
        if (cue) question_cue.Cancel();
        if (local) {
            if (listening_wake.ticket && !listening_wake.ready) {
                listening_wake.played = greeting.first_write_us != 0;
                listening_wake.first_audio_ms = listening_wake.played
                    ? (greeting.first_write_us - greeting.detected_us) / 1000 : -1;
                listening_wake.playback_end_sample = detected_sample;
                listening_wake.ready = true;
            }
            greeting.Cancel();
        }
        if (event.parent_ticket && !S31GreetingHandoff::peer.load()) {
            // Keep the older peer's stop-only repeat contract.
            interrupt_greeting = {};
            ESP_LOGW(TAG, "S31_REPEAT_WAKE_READY ticket=%lu parent=%lu",
                     static_cast<unsigned long>(event.ticket), static_cast<unsigned long>(event.parent_ticket));
        } else {
            interrupt_greeting = {event.ticket, detected, event.sentence, !remote || !owner_pause.remote_open};
        }
        owner_pause.last_named_sample = detected_sample;
        owner_pause.last_named_us = esp_timer_get_time();
        owner_pause.cut_ticket = event.ticket;
        owner_pause.cut_receipt = event;
        owner_pause.cut_detection_us = detected;
        owner_pause.cut_fenced = false;
        owner_pause.Clear();
        audio_queue_cv_.notify_all();
        ESP_LOGW(TAG, "S31_WAKE_CUT ticket=%lu remote=%d cue=%d decision_ms=%lld",
                 static_cast<unsigned long>(event.ticket), int(remote), int(cue),
                 (esp_timer_get_time() - detected) / 1000);
        if (callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
        if (local && callbacks_.on_playback_drained) callbacks_.on_playback_drained();
        return true;
    }
    if (!owner_pause.enabled || (!local && !owner_pause.remote_open)) return false;
    if (owner_pause.wake_flow) {
        // A remote sentence can be assigned before the speaker writes a frame.
        // Keep its pause scoped to that sentence only while the UI is speaking.
        if (!local && !speaking && !remote_written_) return false;
        const auto now = esp_timer_get_time();
        if (local && (greeting.first_write_us == 0 ||
                      now - greeting.detected_us < kSameWakeDetectionUs)) {
            return true;
        }
        if (owner_pause.current.ticket) {
            if (!owner_pause.current.wake) {
                owner_pause.current.wake = true;
                owner_pause.Report("wake", capture_sample_end_);
                if (callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
            }
            return true;
        }
        if (owner_pause.last_wake_probe && owner_pause.wake_probe_generation == playback_generation_ &&
            now - owner_pause.last_wake_probe < kSameWakeDetectionUs) {
            return true;
        }
        // A native candidate may park output even if the echo classifier
        // missed the voice. Only the post-drain owner check can commit it.
        owner_pause.last_wake_probe = now;
        owner_pause.wake_probe_generation = playback_generation_;
        owner_pause.Begin(local, listening_wake.ticket, remote_sentence_,
                          playback_generation_, capture_sample_end_, now, true);
        if (callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
        return true;
    }
    // Require an independent, near-end microphone signal. The rendered
    // phrase itself must not re-arm the signed wake word during playback.
    if (codec_->RecentNearSpeech()) {
        if (!owner_pause.current.ticket && owner_pause.armed) {
            owner_pause.Begin(local, listening_wake.ticket, remote_sentence_,
                              playback_generation_, capture_sample_end_, esp_timer_get_time(), true);
        } else if (owner_pause.current.ticket && !owner_pause.current.wake) {
            owner_pause.current.wake = true;
            owner_pause.Report("wake", capture_sample_end_);
        }
        if (callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
    }
    return true;
}

bool AudioService::OwnerWakeReady() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return !owner_pause.enabled || owner_pause.armed;
}

bool AudioService::PopOwnerPauseEvent(OwnerPauseEvent& event) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (owner_pause.events.empty()) return false;
    event = std::move(owner_pause.events.front());
    owner_pause.events.pop_front();
    return true;
}

bool AudioService::ResolveOwnerPause(uint32_t ticket, bool matched) {
    bool local_finished = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        if (!ticket || owner_pause.current.ticket != ticket ||
            (matched && !owner_pause.current.sentence.empty())) return false;
        owner_pause.Report(matched ? "accepted" : "resumed", capture_sample_end_);
        if (matched) {
            const auto written = greeting.first_write_us;
            const auto detected = greeting.detected_us;
            greeting.Cancel();
            if (listening_wake.ticket && !listening_wake.ready) {
                wake_prefix.Clear();
                listening_wake.first_audio_ms = written ? (written - detected) / 1000 : -1;
                listening_wake.ready = true;
            }
            local_finished = true;
        }
        owner_pause.Clear();
        audio_queue_cv_.notify_all();
    }
    if (local_finished && callbacks_.on_playback_drained) callbacks_.on_playback_drained();
    if (callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
    return true;
}

void AudioService::SaveWakeGreetingAtIdle() {
    int index;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        if (!greeting.save_pending) return;
        index = greeting.last;
        greeting.save_pending = false;
    }
    Settings("s31-greeting", true).SetInt("last", index);
}

bool AudioService::CanRetryProfileWake(uint32_t token) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return wake_prefix.Owns(token) && wake_prefix.Current(esp_timer_get_time());
}

bool AudioService::WakeGreetingInProgress() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return greeting.active >= 0 || greeting.armed;
}
#endif

void AudioService::PlaySound(const std::string_view& ogg) {
#ifndef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (!codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableOutput(true);
    }
#endif

    const auto* buf = reinterpret_cast<const uint8_t*>(ogg.data());
    size_t size = ogg.size();

    auto demuxer = std::make_unique<OggDemuxer>();
    demuxer->OnPacket(
        [this](const uint8_t* data, int sample_rate, int frame_duration_ms, size_t size) {
            auto packet = std::make_unique<AudioStreamPacket>();
            packet->sample_rate = sample_rate;
            packet->frame_duration = frame_duration_ms;
            packet->payload.resize(size);
            std::memcpy(packet->payload.data(), data, size);
            PushPacketToDecodeQueue(std::move(packet), true);
        });
    demuxer->Reset();
    demuxer->Process(buf, size);
}

bool AudioService::IsIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_encode_queue_.empty() &&
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
           pending_pcm.Empty() &&
#endif
           IsPlaybackDrainedLocked() && audio_testing_queue_.empty();
}

bool AudioService::IsPlaybackIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return IsPlaybackDrainedLocked();
}

void AudioService::BeginRemoteSpeech(const std::string& session, const std::string& sentence) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    owner_pause.remote_open = !sentence.empty();
    greeting_handoff_answer = S31GreetingHandoff::admitted_start.exchange(false);
    if (interrupt_greeting.ticket && interrupt_greeting.sentence != sentence)
        interrupt_greeting = {};
    if (!greeting_handoff_answer) greeting.Cancel();
    if (owner_pause.wake_flow && !owner_pause.current.ticket) {
        owner_pause.armed = true;
        owner_pause.quiet_since = 0;
    }
#endif
    remote_session_ = session;
    remote_sentence_ = sentence;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    S31LocalBarge::Get().Begin(session, sentence, playback_generation_);
#endif
}

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
void AudioService::FinishRemoteSpeech(const std::string& sentence) {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        if (!owner_pause.remote_open || remote_sentence_ != sentence) return;
        // A normal TTS stop ends the turn's interruption target. Queued PCM
        // still drains, and the first-write receipt retains its sentence.
        owner_pause.remote_open = false;
        if (owner_pause.current.ticket && owner_pause.current.sentence == sentence) {
            owner_pause.Report("closed", capture_sample_end_);
            owner_pause.Clear();
            audio_queue_cv_.notify_all();
            notify = true;
        }
    }
    if (notify && callbacks_.on_send_queue_available) callbacks_.on_send_queue_available();
}
#endif

void AudioService::SetRemoteSpeechEnd(const std::string& sentence, int64_t capture_us) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (sentence == remote_sentence_ && !remote_written_ && capture_us > 0 && remote_end_us_ == 0)
        remote_end_us_ = capture_us;
}

void AudioService::ResetDecoder() {
    ResetDecoder({});
}

void AudioService::ResetDecoder(const std::string& incoming_sentence) {
    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (incoming_sentence.empty() || question_cue.sentence != incoming_sentence)
            question_cue.Cancel();
#endif
        remote_session_.clear();
        remote_sentence_.clear();
        remote_end_us_ = 0;
        remote_written_ = false;
        duck_.Reset();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        owner_pause.remote_open = false;
        greeting_handoff_answer = false;
        S31WakeEvidence::Get().End();
        if (owner_pause.current.ticket && !owner_pause.current.sentence.empty()) {
            owner_pause.Report("closed", capture_sample_end_);
            owner_pause.Clear();
        }
        S31LocalBarge::Get().End();
#endif
        // The codec worker owns decoder state. Never wait for an in-flight
        // decode while holding the transport/main task and the queue mutex.
        decoder_reset_pending_ = true;
        timestamp_queue_.clear();
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

AudioPlaybackStatus AudioService::GetPlaybackStatus() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return {playback_generation_, audio_decode_queue_.empty() && audio_playback_queue_.empty(),
            decode_in_flight_, output_in_flight_, IsPlaybackDrainedLocked()};
}

bool AudioService::PrimeLocalReply(const std::string& id, const std::string& approval_sha256,
                                   int sample_rate, const int16_t* pcm, size_t samples) {
    if (id.empty() || id.size() > 40 ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_.-") != std::string::npos ||
        approval_sha256.size() != 64 ||
        approval_sha256.find_first_not_of("0123456789abcdef") != std::string::npos ||
        codec_ == nullptr || sample_rate < 8000 || sample_rate > 48000 ||
        sample_rate != codec_->output_sample_rate() || pcm == nullptr || samples == 0 ||
        samples > 32000)
        return false;
    std::lock_guard<std::mutex> lock(local_reply_mutex_);
    local_reply_pcm_.assign(pcm, pcm + samples);
    local_reply_id_ = id;
    local_reply_approval_ = approval_sha256;
    local_reply_sample_rate_ = sample_rate;
    return true;
}

bool AudioService::PlayPrimedLocalReply(const std::string& id, const std::string& approval_sha256,
                                        uint32_t token) {
    if (token == 0)
        return false;
    AudioTask task;
    {
        std::lock_guard<std::mutex> lock(local_reply_mutex_);
        if (codec_ == nullptr || id != local_reply_id_ ||
            approval_sha256 != local_reply_approval_ || local_reply_pcm_.empty() ||
            local_reply_sample_rate_ != codec_->output_sample_rate())
            return false;
        task.pcm = local_reply_pcm_;
    }
    task.type = kAudioTaskTypeDecodeToPlaybackQueue;
    task.local_reply_token = token;
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (service_stopped_.load() || !IsPlaybackDrainedLocked())
        return false;
    local_reply_timing_ = {token, playback_generation_, esp_timer_get_time(), 0};
    playback_drained_notified_ = false;
    audio_playback_queue_.push_back(std::move(task));
    audio_queue_cv_.notify_all();
    return true;
}

LocalReplyTiming AudioService::GetLocalReplyTiming() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return local_reply_timing_;
}

bool AudioService::IsPlaybackDrainedLocked() const {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (greeting.active >= 0 || question_cue.playing) return false;
#endif
    return audio_decode_queue_.empty() && audio_playback_queue_.empty() && !decode_in_flight_ &&
           !output_in_flight_;
}

bool AudioService::MarkPlaybackDrainedLocked() {
    if (!IsPlaybackDrainedLocked() || playback_drained_notified_) {
        return false;
    }
    playback_drained_notified_ = true;
    return true;
}

void AudioService::CheckAndUpdateAudioPowerState() {
    auto now = std::chrono::steady_clock::now();
    auto input_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time_).count();
    auto output_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_output_time_).count();
    if (input_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->input_enabled()) {
        // ADC continuous start/stop must run in the same task. Wake the audio
        // input task instead of closing the codec from the esp_timer task.
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);
    }
    if (output_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->output_enabled()) {
        // Serialize the idle decision with dequeue/start so a new playback
        // cannot be muted between EnableOutput(true) and its first write.
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        // Keep TX clock when duplex RX is active; otherwise RX may stall on some boards.
        if (IsPlaybackDrainedLocked() && (!(codec_->duplex() && codec_->input_enabled()) ||
                                          codec_->keeps_output_clock_when_disabled())) {
            codec_->EnableOutput(false);
        }
    }
    if (!codec_->input_enabled() && !codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
    }
}

void AudioService::SetModelsList(srmodel_list_t* models_list) {
    if (audio_engine_initialized_ && models_list_ != models_list) {
        ESP_LOGW(TAG, "Active speech model unchanged");
        return;
    }
    models_list_ = models_list;
}

bool AudioService::IsAfeWakeWord() {
    return audio_engine_initialized_ && audio_engine_->IsAfeWakeWord();
}

bool AudioService::InitializeAudioEngine() {
    if (!audio_engine_) {
        return false;
    }
    if (audio_engine_initialized_) {
        return true;
    }
    if (!audio_engine_->Initialize(codec_, SupportsShortFrames() ? 20 : OPUS_FRAME_DURATION_MS, models_list_)) {
        ESP_LOGE(TAG, "Audio engine init failed");
        return false;
    }
    audio_engine_initialized_ = true;
    audio_engine_->EnableDeviceAec(device_aec_enabled_);
    return true;
}
