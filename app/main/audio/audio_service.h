#ifndef AUDIO_SERVICE_H
#define AUDIO_SERVICE_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <model_path.h>
#include "esp_ae_rate_cvt.h"
#include "esp_audio_enc.h"
#include "esp_audio_types.h"
#include "esp_opus_dec.h"
#include "esp_opus_enc.h"

#include "audio_codec.h"
#include "audio_debugger.h"
#include "audio_engine.h"
#include "fixed_queue.h"
#include "speech_ducking.h"
#include "cold_wake_prefix.h"
#include "ogg_demuxer.h"
#include "protocol.h"

/*
 * There are two types of audio data flow:
 * 1. (MIC) -> [Audio Engine] -> {Encode Queue} -> [Opus Encoder] -> {Send Queue} -> (Server)
 * 2. (Server) -> {Decode Queue} -> [Opus Decoder] -> {Playback Queue} -> (Speaker)
 *
 * We use dedicated tasks for input, output, and Opus encoding/decoding.
 *
 * Decode Queue and Send Queue are the main queues, because Opus packets are quite smaller than PCM
 * packets.
 *
 */

#define OPUS_FRAME_DURATION_MS 60
#define MAX_ENCODE_TASKS_IN_QUEUE 2
#define MAX_PLAYBACK_TASKS_IN_QUEUE 2
#define MAX_DECODE_PACKETS_IN_QUEUE (1200 / OPUS_FRAME_DURATION_MS)
#define MAX_SEND_PACKETS_IN_QUEUE (2400 / OPUS_FRAME_DURATION_MS)
#define AUDIO_TESTING_MAX_DURATION_MS 10000
#define MAX_TIMESTAMPS_IN_QUEUE 3

#define AUDIO_POWER_TIMEOUT_MS 15000
#define AUDIO_POWER_CHECK_INTERVAL_MS 1000

#define AS_EVENT_AUDIO_TESTING_RUNNING (1 << 0)
#define AS_EVENT_WAKE_WORD_RUNNING (1 << 1)
#define AS_EVENT_AUDIO_PROCESSOR_RUNNING (1 << 2)
#define AS_EVENT_AUDIO_INPUT_STOP_REQUEST (1 << 4)

#define AS_OPUS_GET_FRAME_DRU_ENUM(duration_ms)                  \
    ((duration_ms) == 5     ? ESP_OPUS_ENC_FRAME_DURATION_5_MS   \
     : (duration_ms) == 10  ? ESP_OPUS_ENC_FRAME_DURATION_10_MS  \
     : (duration_ms) == 20  ? ESP_OPUS_ENC_FRAME_DURATION_20_MS  \
     : (duration_ms) == 40  ? ESP_OPUS_ENC_FRAME_DURATION_40_MS  \
     : (duration_ms) == 60  ? ESP_OPUS_ENC_FRAME_DURATION_60_MS  \
     : (duration_ms) == 80  ? ESP_OPUS_ENC_FRAME_DURATION_80_MS  \
     : (duration_ms) == 100 ? ESP_OPUS_ENC_FRAME_DURATION_100_MS \
     : (duration_ms) == 120 ? ESP_OPUS_ENC_FRAME_DURATION_120_MS \
                            : -1)

#define AS_OPUS_ENC_CONFIG()                                                                   \
    {                                                                                          \
        .sample_rate = ESP_AUDIO_SAMPLE_RATE_16K,                                              \
        .channel = ESP_AUDIO_MONO,                                                             \
        .bits_per_sample = ESP_AUDIO_BIT16,                                                    \
        .bitrate = ESP_OPUS_BITRATE_AUTO,                                                      \
        .frame_duration =                                                                      \
            (esp_opus_enc_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(OPUS_FRAME_DURATION_MS), \
        .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,                                    \
        .complexity = 0,                                                                       \
        .enable_fec = false,                                                                   \
        .enable_dtx = true,                                                                    \
        .enable_vbr = true,                                                                    \
    }

struct AudioServiceCallbacks {
    std::function<void(void)> on_send_queue_available;
    std::function<void(const std::string&)> on_wake_word_detected;
    std::function<void(bool)> on_vad_change;
    std::function<void(void)> on_audio_testing_queue_full;
    // Fired when the decode/playback queues and their in-flight work are drained.
    std::function<void(void)> on_playback_drained;
    std::function<void(uint32_t playback_id, uint32_t media_position_ms)> on_playback_progress;
    std::function<void(uint32_t playback_id)> on_decode_error;
    std::function<void(std::string, std::string, uint32_t, int64_t)> on_first_remote_write;
};

enum AudioTaskType {
    kAudioTaskTypeEncodeToSendQueue,
    kAudioTaskTypeEncodeToTestingQueue,
    kAudioTaskTypeDecodeToPlaybackQueue,
};

struct AudioTask {
    AudioTaskType type;
    std::vector<int16_t> pcm;
    uint32_t timestamp = 0;
    uint32_t capture_sequence = 0;
    uint32_t capture_sample_end = 0;
    bool remote_tts = false;
    uint32_t capture_format_epoch = 0;
    uint32_t playback_id = 0;
    uint32_t media_position_ms = 0;
    uint32_t local_reply_token = 0;
};

struct DebugStatistics {
    uint32_t input_count = 0;
    uint32_t decode_count = 0;
    uint32_t encode_count = 0;
    uint32_t playback_count = 0;
    uint32_t encode_drop_count = 0;
};

struct AudioPlaybackStatus {
    uint32_t generation = 0;
    bool queues_cleared = false;
    bool decode_in_flight = false;
    bool output_in_flight = false;
    bool audio_idle = false;
};

struct LocalReplyTiming {
    uint32_t token = 0, playback_generation = 0;
    int64_t queued_us = 0, first_write_started_us = 0;
};

class AudioService {
public:
    AudioService();
    ~AudioService();

    void Initialize(AudioCodec* codec);
    void Start();
    void Stop();
    bool SupportsShortFrames() const { return short_encoder_ != nullptr; }
    void ConfigureCaptureFrames(bool short_frames);
    int64_t CaptureTimeUs(uint32_t end_sample);
    void RememberSpeechEnd(uint32_t sample);
    int64_t TakeSpeechEnd(uint32_t sample);
    void EncodeWakeWord();
    std::unique_ptr<AudioStreamPacket> PopWakeWordPacket();
    const std::string& GetLastWakeWord() const;
    std::vector<std::string> GetWakeWords() const;
    bool ApplyWakeIdentity(const std::string& name, const std::string& pinyin,
                           const std::function<bool()>& commit);
    bool IsVoiceDetected() const { return voice_detected_; }
    bool IsIdle();
    bool IsPlaybackIdle();
    AudioPlaybackStatus GetPlaybackStatus();
    // Prototype: trusted boot code must verify the content manifest/approval.
    // No network tool can prime the cache; no filler or runtime TTS is used.
    bool PrimeLocalReply(const std::string& id, const std::string& approval_sha256, int sample_rate,
                         const int16_t* pcm, size_t samples);
    bool PlayPrimedLocalReply(const std::string& id, const std::string& approval_sha256,
                              uint32_t token);
    LocalReplyTiming GetLocalReplyTiming();
    bool IsWakeWordRunning() const {
        return xEventGroupGetBits(event_group_) & AS_EVENT_WAKE_WORD_RUNNING;
    }
    bool IsAudioProcessorRunning() const {
        return xEventGroupGetBits(event_group_) & AS_EVENT_AUDIO_PROCESSOR_RUNNING;
    }
    bool IsAfeWakeWord();

    void EnableWakeWordDetection(bool enable);
    void ReleaseWakeWordResources();
    void EnableVoiceProcessing(bool enable, bool preserve_playback = false);
    void EnableAudioTesting(bool enable);
    void EnableDeviceAec(bool enable);
    bool EnableUplinkNoiseSuppression(bool enable);

    void SetCallbacks(AudioServiceCallbacks& callbacks);

    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait = false,
                                 uint32_t expected_generation = UINT32_MAX);
    std::unique_ptr<AudioStreamPacket> PopPacketFromSendQueue();
    void PlaySound(const std::string_view& sound);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    void ArmWakeGreeting();
    void PlayPendingWakeGreeting();
    bool TakeColdGreetingEnd(uint32_t& ticket, uint32_t& playback_end_sample, int& clip);
    void SaveWakeGreetingAtIdle();
    bool CanRetryProfileWake(uint32_t token);
    bool WakeGreetingInProgress();
    bool AcceptLocalWake();
    bool IsOpeningWakeRepeat();
    bool BeginListeningWakeGreeting(uint32_t ticket, uint32_t& capture_before);
    bool TakeListeningWakeGreeting(uint32_t ticket, bool& played, int64_t& first_audio_ms);
    bool TakeListeningWakeGreeting(uint32_t ticket, bool& played, int64_t& first_audio_ms,
                                   uint32_t& playback_end_sample);
    void CancelListeningWakeGreeting(uint32_t ticket);
    bool PlayQuestionCue(uint32_t speech_end, const std::string& sentence,
                         uint32_t expected_audio_ms, uint32_t revision, uint32_t fit_ms = 0);
    void CancelQuestionCue(const std::string& sentence = {});
    bool TakeQuestionCueDma(uint32_t& sample, int& clip, int& cue_first_ms,
                           int& cue_end_ms, int& answer_first_ms, int& gap_ms);
    bool TakeQuestionCueWrite(bool ended, uint32_t& speech_end, std::string& sentence, int& clip,
                              int& elapsed_ms, const char*& reason, uint32_t& revision, int& answer_ready_ms);
    struct OwnerPauseEvent {
        uint32_t ticket = 0;
        uint32_t sample = 0;
        uint32_t prompt = 0;
        std::string sentence;
        const char* phase = nullptr;
        bool wake = false;
        uint32_t elapsed_ms = 0;
        bool question_cue = false;
        uint32_t cue_sample = 0;
        uint32_t parent_ticket = 0;
    };
    void EnableNamedWakeCut(bool enabled);
    void EnableStreamWake(bool enabled);
    void EnableRepeatWake(bool enabled);
    bool HandleStreamWake(const std::string& session, const std::string& sentence, uint32_t sample,
                          uint32_t parent, uint32_t matched_sample);
    bool SuppressPeerWakeDuplicate();
    void NamedWakeStopAcknowledged(const std::string& sentence);
    void EnableOwnerPause(bool enabled, bool wake_flow = false);
    bool HandleOwnerWakeDuringPlayback(bool speaking);
    bool OwnerWakeReady();
    bool PopOwnerPauseEvent(OwnerPauseEvent& event);
    bool ResolveOwnerPause(uint32_t ticket, bool matched);
#endif
    bool ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples);
    uint32_t BeginColdWake();
    uint32_t PendingColdWake();
    void FinishColdWake(uint32_t token);
    void CancelColdWake();
    void ResetDecoder();
    void ResetDecoder(const std::string& incoming_sentence);
    void BeginRemoteSpeech(const std::string& session, const std::string& sentence);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    void FinishRemoteSpeech(const std::string& sentence);
#endif
    void SetRemoteSpeechEnd(const std::string& sentence, int64_t capture_us);
    void SetModelsList(srmodel_list_t* models_list);

private:
    int64_t RecentCaptureTimeLocked(uint32_t sample) const;
    AudioCodec* codec_ = nullptr;
    AudioServiceCallbacks callbacks_;
    std::unique_ptr<AudioEngine> audio_engine_;
    std::unique_ptr<AudioDebugger> audio_debugger_;
    void* opus_encoder_ = nullptr;
    void* short_encoder_ = nullptr;
    int short_output_bytes_ = 0;
    bool short_capture_ = false;
    uint32_t capture_format_epoch_ = 0;
    uint32_t capture_sample_end_ = 0;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    struct CaptureAnchor { uint32_t sample; int64_t time_us; };
    CaptureAnchor capture_anchors_[128]{};
    uint32_t capture_anchor_count_ = 0;
#endif
    std::vector<int16_t> legacy_capture_;
    void* opus_decoder_ = nullptr;
    std::mutex decoder_mutex_;
    std::mutex input_resampler_mutex_;
    esp_ae_rate_cvt_handle_t input_resampler_ = nullptr;
    esp_ae_rate_cvt_handle_t output_resampler_ = nullptr;

    // Encoder/Decoder state
    int encoder_sample_rate_ = 16000;
    int encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int encoder_frame_size_ = 0;
    int encoder_outbuf_size_ = 0;
    int decoder_sample_rate_ = 0;
    int decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int decoder_frame_size_ = 0;
    DebugStatistics debug_statistics_;
    int64_t last_encode_drop_log_time_ = 0;
    srmodel_list_t* models_list_ = nullptr;

    EventGroupHandle_t event_group_;

    // Audio encode / decode
    TaskHandle_t audio_input_task_handle_ = nullptr;
    TaskHandle_t audio_output_task_handle_ = nullptr;
    TaskHandle_t opus_codec_task_handle_ = nullptr;
    std::mutex audio_queue_mutex_;
    std::condition_variable audio_queue_cv_;
    // Testing records up to AUDIO_TESTING_MAX_DURATION_MS, then swaps into the
    // decode queue. Both queues must share this capacity so swap() is valid.
    static constexpr size_t kAudioTestingPacketCapacity =
        AUDIO_TESTING_MAX_DURATION_MS / OPUS_FRAME_DURATION_MS;
    FixedQueue<std::unique_ptr<AudioStreamPacket>, kAudioTestingPacketCapacity> audio_decode_queue_;
    FixedQueue<std::unique_ptr<AudioStreamPacket>, MAX_SEND_PACKETS_IN_QUEUE * 3> audio_send_queue_;
    FixedQueue<std::unique_ptr<AudioStreamPacket>, kAudioTestingPacketCapacity>
        audio_testing_queue_;
    #if CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    static constexpr size_t kWakeExtraFrames = 50;
#else
    static constexpr size_t kWakeExtraFrames = 0;
#endif
    FixedQueue<AudioTask, MAX_ENCODE_TASKS_IN_QUEUE * 3 + kWakeExtraFrames> audio_encode_queue_;
    FixedQueue<AudioTask, MAX_PLAYBACK_TASKS_IN_QUEUE> audio_playback_queue_;
    bool decode_in_flight_ = false;
    bool output_in_flight_ = false;
    bool decoder_reset_pending_ = false;
    std::mutex local_reply_mutex_;
    std::string local_reply_id_, local_reply_approval_;
    std::vector<int16_t> local_reply_pcm_;
    int local_reply_sample_rate_ = 0;
    LocalReplyTiming local_reply_timing_;
    bool playback_drained_notified_ = true;
    uint32_t playback_generation_ = 0;
    uint32_t capture_sequence_ = 0;
    uint32_t capture_gap_generation_ = 0;
    // For server AEC
    FixedQueue<uint32_t, MAX_TIMESTAMPS_IN_QUEUE> timestamp_queue_;

    bool audio_engine_initialized_ = false;
    std::atomic<bool> voice_detected_{false};
    SpeechDucking duck_;
    ColdWakePrefix cold_wake_;
    size_t wake_fallback_quiet_samples_ = 0;
    bool wake_handoff_ = false;
    void QueueEncodeLocked(AudioTaskType type, std::vector<int16_t>&& pcm, int64_t captured_at,
                           uint32_t& dropped_total);
    std::string remote_session_, remote_sentence_;
    int64_t remote_end_us_ = 0;
    bool remote_written_ = false;
#if CONFIG_USE_DEVICE_AEC
    std::atomic<bool> device_aec_enabled_{true};
#else
    std::atomic<bool> device_aec_enabled_{false};
#endif
    std::atomic<bool> service_stopped_{true};
    std::atomic<bool> audio_input_need_warmup_{false};

    esp_timer_handle_t audio_power_timer_ = nullptr;
    std::chrono::steady_clock::time_point last_input_time_;
    std::chrono::steady_clock::time_point last_output_time_;

    void AudioInputTask();
    void AudioOutputTask();
    void OpusCodecTask();
    void PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm);
    bool InitializeAudioEngine();
    void SetDecodeSampleRate(int sample_rate, int frame_duration);
    void CheckAndUpdateAudioPowerState();
    bool IsPlaybackDrainedLocked() const;
    bool MarkPlaybackDrainedLocked();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    bool PlayPendingWakeGreetingLocked();
    bool IsOpeningWakeRepeatLocked(int64_t detected, bool local_detection) const;
    bool WriteQuestionCueSliceLocked(std::unique_lock<std::mutex>& lock, std::vector<int16_t>& pcm);
    void StartInterruptGreetingLocked();
    bool HandleOwnerWakeLocked(bool speaking, int64_t detected, uint32_t detected_sample);
#endif
};

#endif
