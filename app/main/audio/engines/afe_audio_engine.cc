#include "afe_audio_engine.h"

#include <cassert>
#include <array>
#include <cstring>
#include <string_view>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_vadn_models.h>

#include "audio_service.h"
#include "wake_words/custom_wake_word.h"
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
#include "boards/espressif/esp-vocat-s31/playback_capture_gain.h"
#include "audio/s31_wake_input.h"
#include "audio/s31_wake_evidence.h"
#endif

#define TAG "AfeAudioEngine"

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
namespace {
// Standby has no speaker reference to cancel. Keep the wake front end and
// MultiNet on the existing worker, independent of the duplex AFE fetch.
constexpr EventBits_t kStandbyPcmReady = 1 << 3;
class StandbyPcm {
public:
    void Push(const std::vector<int16_t>& pcm, size_t channels) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < pcm.size(); i += channels) {
            if (count_ == samples_.size()) {
                begin_ = (begin_ + 1) % samples_.size();
                --count_;
            }
            samples_[(begin_ + count_) % samples_.size()] = pcm[i];
            ++count_;
        }
    }
    void Take(std::vector<int16_t>& pcm) {
        std::lock_guard<std::mutex> lock(mutex_);
        pcm.resize(count_);
        for (size_t i = 0; i < count_; ++i)
            pcm[i] = samples_[(begin_ + i) % samples_.size()];
        begin_ = count_ = 0;
    }
    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        begin_ = count_ = 0;
    }
private:
    std::mutex mutex_;
    std::array<int16_t, 2560> samples_{};
    size_t begin_ = 0, count_ = 0;
};
StandbyPcm standby_pcm;
std::mutex afe_state_mutex;
}
#endif

#if CONFIG_USE_AUDIO_PROCESSOR
static constexpr bool kUseAfeForVoiceProcessing = true;
#else
static constexpr bool kUseAfeForVoiceProcessing = false;
#endif

AfeAudioEngine::AfeAudioEngine() { event_group_ = xEventGroupCreate(); }

AfeAudioEngine::~AfeAudioEngine() {
    custom_wake_word_.reset();
    if (afe_data_ != nullptr) {
        afe_iface_->destroy(afe_data_);
    }
    if (processing_task_stack_ != nullptr) {
        heap_caps_free(processing_task_stack_);
    }
    if (processing_task_buffer_ != nullptr) {
        heap_caps_free(processing_task_buffer_);
    }
    if (wake_word_encode_task_stack_ != nullptr) {
        heap_caps_free(wake_word_encode_task_stack_);
    }
    if (wake_word_encode_task_buffer_ != nullptr) {
        heap_caps_free(wake_word_encode_task_buffer_);
    }
    if (owns_models_ && models_ != nullptr) {
        esp_srmodel_deinit(models_);
    }
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
}

bool AfeAudioEngine::Initialize(AudioCodec* codec, int frame_duration_ms,
                                srmodel_list_t* models_list) {
    if (afe_data_ != nullptr || (codec_ != nullptr && !kUseAfeForVoiceProcessing &&
                                 wake_detector_ == WakeDetector::kNone)) {
        return true;
    }
    if (codec == nullptr) {
        ESP_LOGE(TAG, "Codec is null");
        return false;
    }

    codec_ = codec;
    frame_samples_ = frame_duration_ms * 16000 / 1000;
    output_buffer_.reserve(frame_samples_);

    if (models_list == nullptr) {
        models_ = esp_srmodel_init("model");
        owns_models_ = models_ != nullptr;
    } else {
        models_ = models_list;
    }

    char* wakenet_model_name = nullptr;
    char* multinet_model_name = nullptr;
    if (models_ != nullptr && models_->num > 0) {
        wakenet_model_name = esp_srmodel_filter(models_, ESP_WN_PREFIX, nullptr);
        multinet_model_name = esp_srmodel_filter(models_, ESP_MN_PREFIX, nullptr);
        for (int i = 0; i < models_->num; ++i) {
            ESP_LOGI(TAG, "Model %d: %s", i, models_->model_name[i]);
        }
    }

    if (multinet_model_name != nullptr) {
        wake_detector_ = WakeDetector::kMultiNet;
        custom_wake_word_ = std::make_unique<CustomWakeWord>();
        custom_wake_word_->OnWakeWordDetected([this](const std::string& wake_word) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            S31WakeInput::Get().Match();
#endif
            last_detected_wake_word_ = wake_word;
            xEventGroupClearBits(event_group_, kWakeWordEnabled);
            UpdateActiveState();
            if (wake_word_detected_callback_) {
                wake_word_detected_callback_(wake_word);
            }
        });
        if (!custom_wake_word_->Initialize(codec_, models_)) {
            ESP_LOGE(TAG, "Failed to initialize MultiNet wake-word detector");
            custom_wake_word_.reset();
            wake_detector_ = WakeDetector::kNone;
            return false;
        }
    } else if (wakenet_model_name != nullptr) {
        wake_detector_ = WakeDetector::kWakeNet;
#if CONFIG_SEND_WAKE_WORD_DATA
        if (!wake_word_audio_cache_.Initialize(16000 * 2)) {
            ESP_LOGW(TAG, "Wake-word audio upload disabled: PSRAM cache allocation failed");
        }
#endif
    }

    const bool needs_afe = kUseAfeForVoiceProcessing || wake_detector_ != WakeDetector::kNone;
    if (!needs_afe) {
        ESP_LOGI(TAG, "Initialized as raw engine because AFE features are disabled");
        return true;
    }

    int ref_num = codec_->input_reference() ? 1 : 0;
    std::string input_format;
    for (int i = 0; i < codec_->input_channels() - ref_num; ++i) {
        input_format.push_back('M');
    }
    for (int i = 0; i < ref_num; ++i) {
        input_format.push_back('R');
    }

    char* vad_model_name =
        models_ == nullptr ? nullptr : esp_srmodel_filter(models_, ESP_VADN_PREFIX, nullptr);
    afe_config_t* afe_config =
        afe_config_init(input_format.c_str(), models_, AFE_TYPE_FD, AFE_MODE_LOW_COST);
    if (afe_config == nullptr) {
        ESP_LOGE(TAG, "Failed to create AFE configuration");
        return false;
    }

    afe_config->aec_init = codec_->input_reference();
    afe_config->aec_mode = AEC_MODE_FD_LOW_COST;
    afe_config->aec_nlp_level = AEC_NLP_LEVEL_VERYAGGR;
    if (codec_->input_reference() && !codec_->supports_vad_interrupt()) {
        // ASR-confirmed full duplex needs to retain near-end consonants while
        // the speaker is active. Keep linear AEC, but avoid aggressive NLP
        // suppression turning a short "ting" into a different syllable.
        afe_config->aec_nlp_level = AEC_NLP_LEVEL_NORMAL;
    }
    afe_config->ns_init = false;
    // ASR-confirmed duplex boards continuously upload AEC audio and use the
    // server endpoint detector. A second local VAD only adds attack/hangover
    // delay and may suppress the initial consonant of short interruptions.
    afe_config->vad_init = kUseAfeForVoiceProcessing && codec_->supports_vad_interrupt();
    afe_config->vad_mode = VAD_MODE_0;
    if (codec_->input_reference()) {
        afe_config->vad_mode = VAD_MODE_2;
        afe_config->vad_min_speech_ms = 160;
    }
    afe_config->vad_min_noise_ms = 100;
    if (vad_model_name != nullptr) {
        afe_config->vad_model_name = vad_model_name;
    }
    afe_config->wakenet_init = wake_detector_ == WakeDetector::kWakeNet;
    afe_config->wakenet_model_name = nullptr;
    afe_config->wakenet_model_name_2 = nullptr;
    if (wake_detector_ == WakeDetector::kWakeNet && models_ != nullptr) {
        std::vector<char*> wakenet_models;
        for (int i = 0; i < models_->num; ++i) {
            char* name = models_->model_name[i];
            if (name != nullptr && strncmp(name, ESP_WN_PREFIX, strlen(ESP_WN_PREFIX)) == 0) {
                wakenet_models.push_back(name);
            }
        }
        if (!wakenet_models.empty()) {
            afe_config->wakenet_model_name = wakenet_models[0];
        }
        if (wakenet_models.size() > 1) {
            afe_config->wakenet_model_name_2 = wakenet_models[1];
        }
        // Only the two models selected above are active in the AFE.
        wake_words_.clear();
        for (auto name : {afe_config->wakenet_model_name, afe_config->wakenet_model_name_2}) {
            if (name == nullptr) {
                continue;
            }
            auto words = esp_srmodel_get_wake_words(models_, name);
            if (words == nullptr) {
                continue;
            }
            std::string_view remaining(words);
            while (!remaining.empty()) {
                const auto end = remaining.find(';');
                const auto word = remaining.substr(0, end);
                if (!word.empty()) {
                    wake_words_.emplace_back(word);
                }
                if (end == std::string_view::npos) {
                    break;
                }
                remaining.remove_prefix(end + 1);
            }
        }
    }
    afe_config->agc_init = false;
    afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    ESP_LOGI(TAG, "Before AFE create: free=%u min=%u largest=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    afe_iface_ = esp_afe_handle_from_config(afe_config);
    if (afe_iface_ != nullptr) {
        afe_data_ = afe_iface_->create_from_config(afe_config);
    }
    afe_config_free(afe_config);

    if (afe_iface_ == nullptr || afe_data_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create FD AFE instance");
        afe_iface_ = nullptr;
        afe_data_ = nullptr;
        return false;
    }

    if (wake_detector_ == WakeDetector::kWakeNet) {
        afe_iface_->disable_wakenet(afe_data_);
    }
    if (codec_->input_reference()) {
        afe_iface_->disable_aec(afe_data_);
    }
    afe_iface_->print_pipeline(afe_data_);

#ifdef CONFIG_S31_UPLINK_NOISE_SUPPRESSION
    // Optional standalone API, not the unsupported FD AFE NS control slots.
    const bool ns_ready = uplink_ns_.Initialize();
    uplink_ns_buffer_.reserve(afe_iface_->get_fetch_chunksize(afe_data_));
    ESP_LOGI(TAG, "Standalone uplink NS initialized=%d, mild, no AGC, wake unchanged", ns_ready);
#endif

    if (processing_task_stack_ == nullptr) {
        processing_task_stack_ = static_cast<StackType_t*>(
            heap_caps_malloc(kProcessingTaskStackSize, MALLOC_CAP_SPIRAM));
    }
    if (processing_task_buffer_ == nullptr) {
        processing_task_buffer_ =
            static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    }
    if (processing_task_stack_ == nullptr || processing_task_buffer_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate AFE processing task memory");
        afe_iface_->destroy(afe_data_);
        afe_data_ = nullptr;
        afe_iface_ = nullptr;
        return false;
    }

    processing_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto* engine = static_cast<AfeAudioEngine*>(arg);
            engine->ProcessingTask();
            vTaskDelete(nullptr);
        },
        "audio_afe", kProcessingTaskStackSize, this, 3, processing_task_stack_,
        processing_task_buffer_);
    if (processing_task_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create AFE processing task, internal free=%u largest=%u",
                 heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        afe_iface_->destroy(afe_data_);
        afe_data_ = nullptr;
        afe_iface_ = nullptr;
        return false;
    }

    const char* detector = wake_detector_ == WakeDetector::kWakeNet
                               ? "WakeNet"
                               : (wake_detector_ == WakeDetector::kMultiNet ? "MultiNet" : "none");
    ESP_LOGI(TAG, "Initialized FD AFE, detector: %s, NS: off, feed: %d, fetch: %d", detector,
             afe_iface_->get_feed_chunksize(afe_data_), afe_iface_->get_fetch_chunksize(afe_data_));
    ESP_LOGI(TAG, "After AFE create: free=%u min=%u largest=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return true;
}

void AfeAudioEngine::Feed(std::vector<int16_t>&& data) {
    EventBits_t bits = xEventGroupGetBits(event_group_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    S31WakeInput::Get().Mic();
    if (wake_detector_ == WakeDetector::kMultiNet && S31WakeInput::Get().Standby() &&
        (bits & kWakeWordEnabled) && !(bits & kVoiceProcessingEnabled) && !codec_->output_enabled()) {
        standby_pcm.Push(data, codec_->input_channels());
        xEventGroupSetBits(event_group_, kStandbyPcmReady);
        return;
    }
#endif
    if ((bits & kVoiceProcessingEnabled) && !kUseAfeForVoiceProcessing) {
        OutputRawAudio(data);
    }
    if (afe_data_ == nullptr || (bits & kAfeActive) == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    if ((xEventGroupGetBits(event_group_) & kAfeActive) == 0) {
        return;
    }
    input_buffer_.insert(input_buffer_.end(), data.begin(), data.end());
    size_t chunk_size = afe_iface_->get_feed_chunksize(afe_data_) * codec_->input_channels();
    while (input_buffer_.size() >= chunk_size) {
        afe_iface_->feed(afe_data_, input_buffer_.data());
        input_buffer_.erase(input_buffer_.begin(), input_buffer_.begin() + chunk_size);
    }
}

void AfeAudioEngine::EnableWakeWordDetection(bool enable) {
    if (!HasWakeWord()) {
        return;
    }
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    // The listening and speaking transitions may both arm the same engine.
    // Calling MultiNet Start twice discards its partial command and preroll.
    if (enable && (xEventGroupGetBits(event_group_) & kWakeWordEnabled)) {
        return;
    }
#endif

    // WakeNet enable/disable on the AFE instance is applied by ProcessingTask
    // (see ApplyAfeControls), driven by the kWakeWordEnabled bit.
    if (enable) {
        if (wake_detector_ == WakeDetector::kMultiNet) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            standby_pcm.Clear();
            S31WakeInput::Get().Arm();
#endif
            custom_wake_word_->Start();
        }
        xEventGroupSetBits(event_group_, kWakeWordEnabled);
    } else {
        xEventGroupClearBits(event_group_, kWakeWordEnabled);
        if (wake_detector_ == WakeDetector::kMultiNet) {
            custom_wake_word_->Stop();
        }
    }
    UpdateActiveState();
}

void AfeAudioEngine::EnableVoiceProcessing(bool enable) {
    if (enable) {
        xEventGroupSetBits(event_group_, kVoiceProcessingEnabled);
    } else {
        xEventGroupClearBits(event_group_, kVoiceProcessingEnabled);
        is_speaking_ = false;
    }
    UpdateActiveState();
}

bool AfeAudioEngine::EnableUplinkNoiseSuppression(bool enable) {
#ifdef CONFIG_S31_UPLINK_NOISE_SUPPRESSION
    if (!uplink_ns_.ready())
        return false;
    uplink_ns_requested_.store(enable);
    afe_control_dirty_ = true;
    return true;
#else
    return false;
#endif
}

void AfeAudioEngine::EnableDeviceAec(bool enable) {
    device_aec_enabled_.store(enable);
    if (enable && (codec_ == nullptr || !codec_->input_reference())) {
        ESP_LOGW(TAG, "Device AEC requires a playback reference channel");
    }
    UpdateAecState();
}

bool AfeAudioEngine::HasWakeWord() const { return wake_detector_ != WakeDetector::kNone; }

std::vector<std::string> AfeAudioEngine::GetWakeWords() const {
    return custom_wake_word_ ? custom_wake_word_->GetWakeWords() : wake_words_;
}

bool AfeAudioEngine::ApplyWakeIdentity(const std::string& name, const std::string& pinyin,
                                      const std::function<bool()>& commit) {
    return custom_wake_word_ && custom_wake_word_->ApplyWakeIdentity(name, pinyin, commit);
}

bool AfeAudioEngine::IsWakeWordDetectionEnabled() const {
    return event_group_ != nullptr && (xEventGroupGetBits(event_group_) & kWakeWordEnabled) != 0;
}

bool AfeAudioEngine::IsVoiceProcessingEnabled() const {
    return event_group_ != nullptr &&
           (xEventGroupGetBits(event_group_) & kVoiceProcessingEnabled) != 0;
}

size_t AfeAudioEngine::GetFeedSize() const {
    return afe_data_ == nullptr ? frame_samples_ : afe_iface_->get_feed_chunksize(afe_data_);
}

void AfeAudioEngine::OnWakeWordDetected(
    std::function<void(const std::string& wake_word)> callback) {
    wake_word_detected_callback_ = std::move(callback);
}

void AfeAudioEngine::OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) {
    output_callback_ = std::move(callback);
}

void AfeAudioEngine::OnVadStateChange(std::function<void(bool speaking)> callback) {
    vad_state_change_callback_ = std::move(callback);
}

void AfeAudioEngine::UpdateActiveState() {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    // The main and detector tasks both change the source flags. Serialize
    // deriving kAfeActive so a stale snapshot cannot park the newer activation.
    std::lock_guard<std::mutex> state_lock(afe_state_mutex);
#endif
    EventBits_t bits = xEventGroupGetBits(event_group_);
    const bool afe_active =
        afe_data_ != nullptr && ((bits & kWakeWordEnabled) ||
                                 (kUseAfeForVoiceProcessing && (bits & kVoiceProcessingEnabled)));
    if (afe_active) {
        xEventGroupSetBits(event_group_, kAfeActive);
    } else {
        xEventGroupClearBits(event_group_, kAfeActive);
        control_generation_.fetch_add(1);
        std::lock_guard<std::mutex> lock(input_buffer_mutex_);
        input_buffer_.clear();
        if (afe_data_ != nullptr) {
            // Don't call reset_buffer() here: this runs in the main task while
            // ProcessingTask may be inside fetch_with_delay() on the same AFE
            // instance, and a concurrent reset corrupts the ring buffer state.
            // Defer the reset to ProcessingTask, which owns the fetch side.
            reset_pending_ = true;
        }
    }
    if ((bits & kVoiceProcessingEnabled) == 0) {
        // output_buffer_ is owned by the task that produces output frames,
        // so let that task clear it instead of racing with it here.
        output_reset_pending_ = true;
    }
    afe_control_dirty_ = true;
}

void AfeAudioEngine::UpdateAecState() {
    if (afe_data_ == nullptr || codec_ == nullptr || !codec_->input_reference()) {
        return;
    }
    afe_control_dirty_ = true;
}

void AfeAudioEngine::ApplyAfeControls() {
    EventBits_t bits = xEventGroupGetBits(event_group_);
#ifdef CONFIG_S31_UPLINK_NOISE_SUPPRESSION
    const bool ns_enabled =
        uplink_ns_.ready() && uplink_ns_requested_.load() && (bits & kVoiceProcessingEnabled);
    if (ns_enabled != uplink_ns_applied_) {
        // Only the fetch owner resets/uses the standalone processor.
        uplink_ns_.ResetFrames();
        uplink_ns_applied_ = ns_enabled;
        output_reset_pending_ = true;
        ESP_LOGI(TAG, "Standalone uplink NS %s (voice=%d, wake unchanged)",
                 ns_enabled ? "enabled" : "disabled", !!(bits & kVoiceProcessingEnabled));
    }
#endif
    if (wake_detector_ == WakeDetector::kWakeNet) {
        if (bits & kWakeWordEnabled) {
            afe_iface_->enable_wakenet(afe_data_);
        } else {
            afe_iface_->disable_wakenet(afe_data_);
        }
    }
    if (codec_->input_reference()) {
        // Idle MultiNet listens before a voice channel exists. Its phoneme
        // detector must not lose quiet speech to the echo suppressor. Keep AEC
        // for duplex conversation, including playback and interruption capture.
        const bool idle_multinet =
            wake_detector_ == WakeDetector::kMultiNet && !(bits & kVoiceProcessingEnabled)
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            && !codec_->output_enabled()
#endif
            ;
        const bool enable_aec =
            !idle_multinet && ((bits & kWakeWordEnabled) ||
                               (device_aec_enabled_.load() && (bits & kVoiceProcessingEnabled)));
        if (enable_aec) {
            afe_iface_->enable_aec(afe_data_);
        } else {
            afe_iface_->disable_aec(afe_data_);
        }
        ESP_LOGI(TAG, "AEC %s (wake=%d voice=%d)", enable_aec ? "enabled" : "disabled",
                 !!(bits & kWakeWordEnabled), !!(bits & kVoiceProcessingEnabled));
    }
}

void AfeAudioEngine::ApplyPendingReset() {
    if (!reset_pending_.exchange(false)) {
        return;
    }
    // Discard audio recorded before (re)activation. Holding input_buffer_mutex_
    // serializes the reset against Feed(); fetch/reset both run in this task.
    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    input_buffer_.clear();
    afe_iface_->reset_buffer(afe_data_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    S31WakeEvidence::Get().DetectorReset();
#endif
}

void AfeAudioEngine::ProcessingTask() {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    std::vector<int16_t> normalized_capture;
    normalized_capture.reserve(afe_iface_->get_fetch_chunksize(afe_data_));
    std::vector<int16_t> idle_pcm;
    idle_pcm.reserve(2560);
    const auto use_standby_input = [this] {
        const auto bits = xEventGroupGetBits(event_group_);
        return wake_detector_ == WakeDetector::kMultiNet && S31WakeInput::Get().Standby() &&
               (bits & kWakeWordEnabled) && !(bits & kVoiceProcessingEnabled) && !codec_->output_enabled();
    };
    bool standby_input = false;
#endif
    while (true) {
        xEventGroupWaitBits(event_group_, kAfeActive, pdFALSE, pdTRUE, portMAX_DELAY);
        ApplyPendingReset();
        if ((xEventGroupGetBits(event_group_) & kAfeActive) == 0) {
            continue;
        }
        if (afe_control_dirty_.exchange(false)) {
            // WakeNet/AEC toggles are not safe against a concurrent fetch,
            // so they are applied here, in the task that owns the fetch side.
            ApplyAfeControls();
        }
        const uint32_t generation = control_generation_.load();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (use_standby_input()) {
            standby_input = true;
            xEventGroupWaitBits(event_group_, kStandbyPcmReady, pdTRUE, pdFALSE, pdMS_TO_TICKS(24));
            standby_pcm.Take(idle_pcm);
            if (!idle_pcm.empty() && use_standby_input() && generation == control_generation_.load()) {
                const auto consumed = custom_wake_word_->FeedMono(idle_pcm.data(), idle_pcm.size(), true);
                if (consumed) S31WakeInput::Get().Fed(true, consumed);
            }
            continue;
        }
        if (standby_input) {
            standby_input = false;
            standby_pcm.Clear();
            // Reset stale duplex reference on its owning task before resuming.
            reset_pending_ = true;
            ApplyPendingReset();
            ApplyAfeControls();
        }
        auto* result = afe_iface_->fetch_with_delay(afe_data_, pdMS_TO_TICKS(48));
#else
        auto* result = afe_iface_->fetch_with_delay(afe_data_, portMAX_DELAY);
#endif
        if (generation != control_generation_.load() ||
            (xEventGroupGetBits(event_group_) & kAfeActive) == 0) {
            // A disable/re-enable may make an old blocked fetch return after the
            // AFE is active again. Reset immediately and never process that frame.
            ApplyPendingReset();
            continue;
        }
        if (result == nullptr || result->ret_value == ESP_FAIL) {
            if (result != nullptr
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                && !S31WakeInput::Get().Standby()
#endif
            ) {
                ESP_LOGW(TAG, "AFE fetch failed: %d", result->ret_value);
            }
            continue;
        }

        EventBits_t bits = xEventGroupGetBits(event_group_);
        const int64_t now = esp_timer_get_time();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        S31WakeInput::Get().Afe();
        afe_fetch_result_t normalized_result;
        const auto& gain = S31PlaybackCaptureGain::Get();
        const int correction = gain.GainAt(uint32_t(now / 1000));
        if (correction != S31PlaybackCaptureGain::kUnity && result->data && result->data_size > 0) {
            normalized_capture.resize(result->data_size / sizeof(int16_t));
            S31PlaybackCaptureGain::Apply(result->data, normalized_capture.data(),
                                           normalized_capture.size(), correction);
            normalized_result = *result;
            normalized_result.data = normalized_capture.data();
            result = &normalized_result;
        }
#endif
        output_level_.Add(result->data, result->data_size / sizeof(int16_t));
        if (now - level_log_time_ >= 10000000) {
            ESP_LOGI(TAG,
                     "AFE output: samples=%llu mean_abs=%lu peak=%lu clipped=%lu wake=%d voice=%d",
                     static_cast<unsigned long long>(output_level_.samples()),
                     static_cast<unsigned long>(output_level_.mean_abs()),
                     static_cast<unsigned long>(output_level_.peak()),
                     static_cast<unsigned long>(output_level_.clipped()),
                     !!(bits & kWakeWordEnabled), !!(bits & kVoiceProcessingEnabled));
            output_level_.Reset();
            level_log_time_ = now;
        }
        if (bits & kWakeWordEnabled) {
            HandleWakeWordResult(result);
        }
        if (kUseAfeForVoiceProcessing && (bits & kVoiceProcessingEnabled)) {
            HandleVoiceResult(result);
        }
    }
}

void AfeAudioEngine::HandleWakeWordResult(const afe_fetch_result_t* result) {
    if (wake_detector_ == WakeDetector::kMultiNet) {
        const auto samples = result->data_size / sizeof(int16_t);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (result->data && result->data_size > 0) {
            S31WakeEvidence::Get().DetectorFeed(result->data, samples,
                                               uint32_t(esp_timer_get_time() / 1000));
        }
        const auto consumed = custom_wake_word_->FeedMono(result->data, samples, false);
        if (consumed) S31WakeInput::Get().Fed(false, consumed);
#else
        custom_wake_word_->FeedMono(result->data, samples);
#endif
        return;
    }

#if CONFIG_SEND_WAKE_WORD_DATA
    wake_word_audio_cache_.Store(result->data, result->data_size / sizeof(int16_t));
#endif
    if (result->wakeup_state != WAKENET_DETECTED) {
        return;
    }

    int model_index = result->wakenet_model_index - 1;
    if (model_index < 0 || model_index >= static_cast<int>(wake_words_.size())) {
        ESP_LOGE(TAG, "Invalid WakeNet model index: %d", result->wakenet_model_index);
        return;
    }

    last_detected_wake_word_ = wake_words_[model_index];
    xEventGroupClearBits(event_group_, kWakeWordEnabled);
    // UpdateActiveState marks the AFE controls dirty; the next loop iteration
    // of ProcessingTask disables WakeNet via ApplyAfeControls.
    UpdateActiveState();
    if (wake_word_detected_callback_) {
        wake_word_detected_callback_(last_detected_wake_word_);
    }
}

void AfeAudioEngine::HandleVoiceResult(const afe_fetch_result_t* result) {
    if (output_reset_pending_.exchange(false)) {
        output_buffer_.clear();
#ifdef CONFIG_S31_UPLINK_NOISE_SUPPRESSION
        uplink_ns_.ResetFrames();
#endif
    }
    if (vad_state_change_callback_) {
        if (result->vad_state == VAD_SPEECH && !is_speaking_) {
            is_speaking_ = true;
            vad_state_change_callback_(true);
        } else if (result->vad_state == VAD_SILENCE && is_speaking_) {
            is_speaking_ = false;
            vad_state_change_callback_(false);
        }
    }
    if (!output_callback_) {
        return;
    }

    size_t samples = result->data_size / sizeof(int16_t);
    const int16_t* voice = result->data;
#ifdef CONFIG_S31_UPLINK_NOISE_SUPPRESSION
    if (uplink_ns_applied_) {
        uplink_ns_buffer_.resize(samples);
        const int64_t started = esp_timer_get_time();
        uplink_ns_.Process(voice, uplink_ns_buffer_.data(), samples);
        const int64_t now = esp_timer_get_time();
        uplink_ns_max_us_ = std::max(uplink_ns_max_us_, now - started);
        voice = uplink_ns_buffer_.data();
        uplink_ns_level_.Add(voice, samples);
        if (now - uplink_ns_log_time_ >= 10000000) {
            ESP_LOGI(
                TAG,
                "Uplink NS output: mean_abs=%u peak=%u clipped=%lu max_us=%lld stack_min_bytes=%u",
                uplink_ns_level_.mean_abs(), uplink_ns_level_.peak(),
                static_cast<unsigned long>(uplink_ns_level_.clipped()),
                static_cast<long long>(uplink_ns_max_us_),
                static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
            uplink_ns_level_.Reset();
            uplink_ns_log_time_ = now;
        }
    }
#endif
    output_buffer_.insert(output_buffer_.end(), voice, voice + samples);
    while (output_buffer_.size() >= static_cast<size_t>(frame_samples_)) {
        if (output_buffer_.size() == static_cast<size_t>(frame_samples_)) {
            output_callback_(std::move(output_buffer_));
            output_buffer_.clear();
            output_buffer_.reserve(frame_samples_);
        } else {
            output_callback_(std::vector<int16_t>(output_buffer_.begin(),
                                                  output_buffer_.begin() + frame_samples_));
            output_buffer_.erase(output_buffer_.begin(), output_buffer_.begin() + frame_samples_);
        }
    }
}

void AfeAudioEngine::OutputRawAudio(const std::vector<int16_t>& data) {
    if (!output_callback_ || codec_ == nullptr) {
        return;
    }
    if (output_reset_pending_.exchange(false)) {
        output_buffer_.clear();
    }
    const size_t channels = codec_->input_channels();
    if (channels <= 1) {
        output_buffer_.insert(output_buffer_.end(), data.begin(), data.end());
    } else {
        for (size_t i = 0; i < data.size(); i += channels) {
            output_buffer_.push_back(data[i]);
        }
    }
    while (output_buffer_.size() >= static_cast<size_t>(frame_samples_)) {
        output_callback_(
            std::vector<int16_t>(output_buffer_.begin(), output_buffer_.begin() + frame_samples_));
        output_buffer_.erase(output_buffer_.begin(), output_buffer_.begin() + frame_samples_);
    }
}

void AfeAudioEngine::EncodeWakeWordData() {
    if (wake_detector_ == WakeDetector::kMultiNet) {
        custom_wake_word_->EncodeWakeWordData();
        return;
    }
    if (wake_detector_ != WakeDetector::kWakeNet) {
        return;
    }

    const size_t stack_size = 4096 * 6;
    wake_word_opus_.clear();
    if (wake_word_encode_task_stack_ == nullptr) {
        wake_word_encode_task_stack_ =
            static_cast<StackType_t*>(heap_caps_malloc(stack_size, MALLOC_CAP_SPIRAM));
        assert(wake_word_encode_task_stack_ != nullptr);
    }
    if (wake_word_encode_task_buffer_ == nullptr) {
        wake_word_encode_task_buffer_ =
            static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
        assert(wake_word_encode_task_buffer_ != nullptr);
    }

    wake_word_encode_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto* engine = static_cast<AfeAudioEngine*>(arg);
            auto start_time = esp_timer_get_time();
            esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
            void* encoder_handle = nullptr;
            auto ret =
                esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &encoder_handle);
            if (encoder_handle == nullptr) {
                ESP_LOGE(TAG, "Failed to create wake-word encoder: %d", ret);
                engine->wake_word_audio_cache_.Clear();
                {
                    std::lock_guard<std::mutex> lock(engine->wake_word_mutex_);
                    engine->wake_word_opus_.emplace_back();
                    engine->wake_word_cv_.notify_all();
                }
                vTaskDelete(nullptr);
                return;
            }

            int frame_size = 0;
            int outbuf_size = 0;
            esp_opus_enc_get_frame_size(encoder_handle, &frame_size, &outbuf_size);
            frame_size /= sizeof(int16_t);
            int packets = 0;
            std::vector<int16_t> input(frame_size);
            esp_audio_enc_in_frame_t in = {};
            esp_audio_enc_out_frame_t out = {};

            const size_t cached_samples = engine->wake_word_audio_cache_.Size();
            for (size_t offset = 0; offset + static_cast<size_t>(frame_size) <= cached_samples;
                 offset += frame_size) {
                if (engine->wake_word_audio_cache_.Read(offset, input.data(), frame_size) !=
                    static_cast<size_t>(frame_size)) {
                    break;
                }
                std::vector<uint8_t> opus_buf(outbuf_size);
                in.buffer = reinterpret_cast<uint8_t*>(input.data());
                in.len = frame_size * sizeof(int16_t);
                out.buffer = opus_buf.data();
                out.len = outbuf_size;
                out.encoded_bytes = 0;
                ret = esp_opus_enc_process(encoder_handle, &in, &out);
                if (ret == ESP_AUDIO_ERR_OK) {
                    std::lock_guard<std::mutex> lock(engine->wake_word_mutex_);
                    engine->wake_word_opus_.emplace_back(opus_buf.data(),
                                                         opus_buf.data() + out.encoded_bytes);
                    engine->wake_word_cv_.notify_all();
                    ++packets;
                } else {
                    ESP_LOGE(TAG, "Failed to encode wake-word audio: %d", ret);
                }
            }

            engine->wake_word_audio_cache_.Clear();
            esp_opus_enc_close(encoder_handle);
            ESP_LOGI(TAG, "Encoded wake word into %d packets in %ld ms", packets,
                     static_cast<long>((esp_timer_get_time() - start_time) / 1000));
            {
                std::lock_guard<std::mutex> lock(engine->wake_word_mutex_);
                engine->wake_word_opus_.emplace_back();
                engine->wake_word_cv_.notify_all();
            }
            vTaskDelete(nullptr);
        },
        "encode_wake_word", stack_size, this, 2, wake_word_encode_task_stack_,
        wake_word_encode_task_buffer_);
}

bool AfeAudioEngine::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    if (wake_detector_ == WakeDetector::kMultiNet) {
        return custom_wake_word_->GetWakeWordOpus(opus);
    }
    if (wake_detector_ != WakeDetector::kWakeNet) {
        return false;
    }
    std::unique_lock<std::mutex> lock(wake_word_mutex_);
    wake_word_cv_.wait(lock, [this]() { return !wake_word_opus_.empty(); });
    opus.swap(wake_word_opus_.front());
    wake_word_opus_.pop_front();
    return !opus.empty();
}
