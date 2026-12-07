#include "custom_wake_word.h"
#include "assets.h"
#include "audio_service.h"
#include "system_info.h"
#include "wake_word_input_gain.h"

#include <esp_log.h>
#include <esp_mn_iface.h>
#include <esp_mn_models.h>
#include <esp_mn_speech_commands.h>
#include <cJSON.h>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>

#define TAG "CustomWakeWord"

CustomWakeWord::CustomWakeWord() : wake_word_opus_() {}

CustomWakeWord::~CustomWakeWord() {
    if (multinet_model_data_ != nullptr && multinet_ != nullptr) {
        multinet_->destroy(multinet_model_data_);
        multinet_model_data_ = nullptr;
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
}

bool CustomWakeWord::ParseWakenetModelConfig() {
    // Read index.json
    auto& assets = Assets::GetInstance();
    void* ptr = nullptr;
    size_t size = 0;
    if (!assets.GetAssetData("index.json", ptr, size)) {
        ESP_LOGE(TAG, "Failed to read index.json");
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithLength(static_cast<char*>(ptr), size), cJSON_Delete);
    if (root == nullptr) {
        ESP_LOGE(TAG, "Failed to parse index.json");
        return false;
    }
    cJSON* multinet_model = cJSON_GetObjectItem(root.get(), "multinet_model");
    if (!cJSON_IsObject(multinet_model)) {
        ESP_LOGE(TAG, "Missing MultiNet command configuration");
        return false;
    }
    {
        cJSON* language = cJSON_GetObjectItem(multinet_model, "language");
        cJSON* duration = cJSON_GetObjectItem(multinet_model, "duration");
        cJSON* threshold = cJSON_GetObjectItem(multinet_model, "threshold");
        cJSON* commands = cJSON_GetObjectItem(multinet_model, "commands");
        if (!cJSON_IsString(language) ||
            (strcmp(language->valuestring, "cn") != 0 &&
             strcmp(language->valuestring, "en") != 0) ||
            !cJSON_IsNumber(duration) || duration->valuedouble != duration->valueint ||
            duration->valueint < 1000 || duration->valueint > 10000 || !cJSON_IsNumber(threshold) ||
            !std::isfinite(threshold->valuedouble) || threshold->valuedouble <= 0 ||
            threshold->valuedouble >= 1 || !cJSON_IsArray(commands) ||
            cJSON_GetArraySize(commands) < 1 ||
            cJSON_GetArraySize(commands) > ESP_MN_MAX_PHRASE_NUM) {
            ESP_LOGE(TAG, "Invalid MultiNet language, duration, threshold or command count");
            return false;
        }
        std::deque<Command> parsed_commands;
        bool has_wake_command = false;
        for (int i = 0; i < cJSON_GetArraySize(commands); ++i) {
            cJSON* command = cJSON_GetArrayItem(commands, i);
            cJSON* name = cJSON_GetObjectItem(command, "command");
            cJSON* text = cJSON_GetObjectItem(command, "text");
            cJSON* action = cJSON_GetObjectItem(command, "action");
            if (!cJSON_IsString(name) || !cJSON_IsString(text) || !cJSON_IsString(action) ||
                strlen(name->valuestring) < ESP_MN_MIN_PHRASE_LEN ||
                strlen(name->valuestring) > ESP_MN_MAX_PHRASE_LEN ||
                strlen(text->valuestring) == 0 || strlen(text->valuestring) > 256 ||
                strlen(action->valuestring) == 0 || strlen(action->valuestring) > 32) {
                ESP_LOGE(TAG, "Invalid MultiNet command at index %d", i);
                return false;
            }
            has_wake_command |= strcmp(action->valuestring, "wake") == 0;
            parsed_commands.push_back({name->valuestring, text->valuestring, action->valuestring});
        }
        if (!has_wake_command) {
            ESP_LOGE(TAG, "MultiNet configuration has no wake command");
            return false;
        }
        language_ = language->valuestring;
        duration_ = duration->valueint;
        threshold_ = threshold->valuedouble;
        commands_ = std::move(parsed_commands);
        for (const auto& command : commands_) {
            ESP_LOGI(TAG, "Command: %s, Text: %s, Action: %s", command.command.c_str(),
                     command.text.c_str(), command.action.c_str());
        }
    }
    return true;
}

bool CustomWakeWord::Initialize(AudioCodec* codec, srmodel_list_t* models_list) {
    if (codec == nullptr || models_ != nullptr || multinet_model_data_ != nullptr) {
        ESP_LOGE(TAG, "Invalid codec or already initialized wake detector");
        return false;
    }
    codec_ = codec;
    commands_.clear();

    if (models_list == nullptr) {
        language_ = "cn";
        models_ = esp_srmodel_init("model");
        owns_models_ = models_ != nullptr;
#ifdef CONFIG_CUSTOM_WAKE_WORD
        threshold_ = CONFIG_CUSTOM_WAKE_WORD_THRESHOLD / 100.0f;
        commands_.push_back({CONFIG_CUSTOM_WAKE_WORD, CONFIG_CUSTOM_WAKE_WORD_DISPLAY, "wake"});
#endif
    } else {
        if (!ParseWakenetModelConfig()) {
            return false;
        }
        models_ = models_list;
    }

    if (models_ == nullptr || models_->num <= 0 || commands_.empty()) {
        ESP_LOGE(TAG, "Failed to initialize wakenet model");
        return false;
    }

    // 初始化 multinet (命令词识别)
    mn_name_ = esp_srmodel_filter(models_, ESP_MN_PREFIX, language_.c_str());
    if (mn_name_ == nullptr) {
        ESP_LOGW(TAG, "Language '%s' multinet not found, falling back to any multinet model",
                 language_.c_str());
        mn_name_ = esp_srmodel_filter(models_, ESP_MN_PREFIX, NULL);
    }
    if (mn_name_ == nullptr) {
        ESP_LOGE(TAG, "Failed to initialize multinet, mn_name is nullptr");
        ESP_LOGI(TAG,
                 "Please refer to https://pcn7cs20v8cr.feishu.cn/wiki/CpQjwQsCJiQSWSkYEvrcxcbVnwh "
                 "to add custom wake word");
        return false;
    }

    multinet_ = esp_mn_handle_from_name(mn_name_);
    if (multinet_ == nullptr) {
        ESP_LOGE(TAG, "MultiNet interface is unavailable");
        return false;
    }
    const int requested_window = codec_->wake_word_window_ms();
    if (requested_window != 0) {
        if (requested_window < 1000 || requested_window > 10000) {
            ESP_LOGE(TAG, "Invalid board wake window: %dms", requested_window);
            return false;
        }
        duration_ = requested_window;
    }
    ESP_LOGI(TAG, "MultiNet command window: %dms, threshold=%.2f", duration_, threshold_);
    multinet_model_data_ = multinet_->create(mn_name_, duration_);
    if (multinet_model_data_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate MultiNet model");
        return false;
    }
    const auto fail_model = [this]() {
        multinet_->destroy(multinet_model_data_);
        multinet_model_data_ = nullptr;
        return false;
    };
    const int chunk_size = multinet_->get_samp_chunksize(multinet_model_data_);
    if (chunk_size <= 0 || chunk_size > 16000) {
        ESP_LOGE(TAG, "Invalid MultiNet chunk size: %d", chunk_size);
        return fail_model();
    }
    multinet_->set_det_threshold(multinet_model_data_, threshold_);
    input_buffer_.reserve(multinet_->get_samp_chunksize(multinet_model_data_));
    align_speech_window_ = codec_->align_wake_word_window();
    if (align_speech_window_) {
        align_speech_window_ = detector_preroll_.Initialize(chunk_size);
        ESP_LOGI(TAG, "Wake window: align after 900ms quiet; retain up to 320ms of onset");
    }
    const bool enhanced = codec_->use_wake_word_frontend() &&
                          frontend_.Initialize(codec_->wake_word_compression_gain_db(),
                                               codec_->use_fixed_wake_word_gain(),
                                               codec_->use_wake_word_noise_suppression());
    if (codec_->use_wake_word_frontend() && !enhanced) {
        ESP_LOGW(TAG, "Wake frontend unavailable; keeping bounded detector gain");
    }
    // The standalone AGC owns its envelope; do not stack per-chunk gain.
    const float requested_gain = enhanced ? 1.0f : codec_->wake_word_max_gain();
    max_input_gain_q8_ =
        requested_gain > 1.0f
            ? static_cast<uint32_t>((requested_gain > 4.0f ? 4.0f : requested_gain) * 256)
            : 256;
    if (max_input_gain_q8_ > 256 || enhanced) {
        gain_buffer_.resize(multinet_->get_samp_chunksize(multinet_model_data_));
    }
    if (enhanced) {
        ESP_LOGI(TAG,
                 "Detector-only frontend: NS=%s + AGC mode=%s gain=%ddB target=-9dBFS limiter=1, "
                 "delay=10ms, threshold=%.2f",
                 codec_->use_wake_word_noise_suppression() ? "mild" : "bypass",
                 codec_->use_fixed_wake_word_gain() ? "fixed" : "adaptive",
                 codec_->wake_word_compression_gain_db(), threshold_);
    } else if (max_input_gain_q8_ > 256) {
        ESP_LOGI(TAG, "Detector-only input gain: max=%.2fx, peak target=8000, threshold=%.2f",
                 max_input_gain_q8_ / 256.0f, threshold_);
    }
    if (esp_mn_commands_clear() != ESP_OK) {
        ESP_LOGE(TAG, "Failed to clear MultiNet commands");
        return fail_model();
    }
    for (int i = 0; i < commands_.size(); i++) {
        if (esp_mn_commands_add(i + 1, commands_[i].command.c_str()) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register MultiNet command %d", i + 1);
            return fail_model();
        }
    }
    if (esp_mn_commands_update() != nullptr) {
        ESP_LOGE(TAG, "MultiNet could not parse the requested commands");
        return fail_model();
    }

    multinet_->print_active_speech_commands(multinet_model_data_);
#if CONFIG_SEND_WAKE_WORD_DATA
    if (!wake_word_audio_cache_.Initialize(16000 * 2)) {
        ESP_LOGW(TAG, "Wake-word audio upload disabled: PSRAM cache allocation failed");
    }
#endif
    return true;
}

void CustomWakeWord::OnWakeWordDetected(
    std::function<void(const std::string& wake_word)> callback) {
    wake_word_detected_callback_ = callback;
}

std::vector<std::string> CustomWakeWord::GetWakeWords() const {
    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    std::vector<std::string> words;
    if (multinet_model_data_ == nullptr) {
        return words;
    }
    for (const auto& command : commands_) {
        if (command.action == "wake" && !command.text.empty()) {
            words.push_back(command.text);
        }
    }
    return words;
}

bool CustomWakeWord::ApplyWakeIdentity(const std::string& name, const std::string& pinyin,
                                       const std::function<bool()>& commit) {
    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    if (multinet_model_data_ == nullptr || commands_.size() != 1 || commands_.front().action != "wake")
        return false;
    auto& command = commands_.front();
    const bool changed = command.command != pinyin;
    if (changed && esp_mn_commands_modify(command.command.c_str(), pinyin.c_str()) != ESP_OK)
        return false;
    if ((!changed || esp_mn_commands_update() == nullptr) && commit()) {
        command.command = pinyin;
        command.text = name;
        control_generation_.fetch_add(1);
#if CONFIG_SEND_WAKE_WORD_DATA
        wake_word_audio_cache_.Clear();
#endif
        return true;
    }
    if (changed && (esp_mn_commands_modify(pinyin.c_str(), command.command.c_str()) != ESP_OK ||
                    esp_mn_commands_update() != nullptr)) {
        // Fail closed until the original configuration can load after a normal boot.
        running_ = false;
        commands_.clear();
        ESP_LOGE(TAG, "S31 wake command restore failed");
    }
    control_generation_.fetch_add(1);
    return false;
}

void CustomWakeWord::Start() {
    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    control_generation_.fetch_add(1);
    running_ = !commands_.empty();
}

void CustomWakeWord::Stop() {
    running_ = false;
    control_generation_.fetch_add(1);
}

void CustomWakeWord::Feed(const std::vector<int16_t>& data) {
    FeedSamples(data.data(), data.size(), false);
}

void CustomWakeWord::FeedMono(const int16_t* data, size_t samples) {
    FeedSamples(data, samples, true);
}

size_t CustomWakeWord::FeedMono(const int16_t* data, size_t samples, bool standby) {
    return FeedSamples(data, samples, true, standby);
}

size_t CustomWakeWord::FeedSamples(const int16_t* data, size_t samples, bool mono, bool standby) {
    if (multinet_model_data_ == nullptr || data == nullptr || samples == 0) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    // Check running state inside lock to avoid TOCTOU race with Stop()
    if (!running_) {
        return 0;
    }

    const auto generation = control_generation_.load();
    if (input_generation_ != generation) {
        input_buffer_.clear();
        frontend_.ResetFrames();
        detector_level_.Reset();
        detector_max_time_us_ = 0;
        speech_window_.Reset();
        detector_preroll_.Reset();
        window_restarts_ = 0;
        detector_timeouts_ = 0;
        detector_max_inference_us_ = 0;
        multinet_->clean(multinet_model_data_);
        input_generation_ = generation;
        ESP_LOGI(TAG, "Wake detector resumed (generation=%lu)",
                 static_cast<unsigned long>(generation));
    }

    // If input channels is 2, we need to fetch the left channel data
    if (!mono && codec_->input_channels() > 1) {
        for (size_t i = 0; i < samples; i += codec_->input_channels()) {
            input_buffer_.push_back(data[i]);
        }
    } else {
        input_buffer_.insert(input_buffer_.end(), data, data + samples);
    }

    const int chunksize = multinet_->get_samp_chunksize(multinet_model_data_);
    if (chunksize <= 0) return 0;
    size_t consumed = 0;
    const auto current_generation = [&] {
        return running_ && control_generation_.load() == generation;
    };
    const auto reopen_with_preroll = [&] {
        multinet_->clean(multinet_model_data_);
        return detector_preroll_.Replay([&](const int16_t* frame) {
            if (!current_generation()) return false;
            // A retained frame may seed the model, but only the new frame
            // can emit a wake.
            if (multinet_->detect(multinet_model_data_, const_cast<int16_t*>(frame)) !=
                    ESP_MN_STATE_DETECTING) {
                multinet_->clean(multinet_model_data_);
            }
            return true;
        });
    };
    while (input_buffer_.size() >= chunksize) {
#if CONFIG_SEND_WAKE_WORD_DATA
        wake_word_audio_cache_.Store(input_buffer_.data(), chunksize);
#endif

        int16_t* detector_input = input_buffer_.data();
        const int64_t frontend_start = esp_timer_get_time();
        if (frontend_.ready()) {
            frontend_.Process(detector_input, gain_buffer_.data(), chunksize);
            detector_input = gain_buffer_.data();
            if (frontend_.failed() && !frontend_failure_logged_) {
                frontend_failure_logged_ = true;
                ESP_LOGW(TAG, "Wake frontend processing failed; using delayed raw detector input");
            }
        } else if (max_input_gain_q8_ > 256) {
            // Keep the uploaded wake cache and all conversational audio raw.
            WakeWordInputGain::Apply(detector_input, gain_buffer_.data(), chunksize,
                                     max_input_gain_q8_);
            detector_input = gain_buffer_.data();
        }
        detector_level_.Add(detector_input, chunksize);
        const int64_t frontend_elapsed = esp_timer_get_time() - frontend_start;
        if (frontend_elapsed > detector_max_time_us_)
            detector_max_time_us_ = frontend_elapsed;
        const int64_t inference_start = esp_timer_get_time();
        // Use raw energy for the onset boundary. Digital gain must not turn
        // stationary room noise into a permanently active speech window.
        if (align_speech_window_ && speech_window_.Observe(input_buffer_.data(), chunksize)) {
            // Silence alone can leave a continuously running command window
            // almost expired when the next keyword starts. Re-align before the
            // new speech; retain the quiet beginning of a distant syllable.
            ++window_restarts_;
            if (!reopen_with_preroll()) {
                input_buffer_.clear();
                return consumed;
            }
        }
        if (!current_generation()) {
            input_buffer_.clear();
            return consumed;
        }
        esp_mn_state_t mn_state = multinet_->detect(multinet_model_data_, detector_input);
        if (mn_state == ESP_MN_STATE_TIMEOUT) {
            ++detector_timeouts_;
            if (standby && detector_preroll_.samples() != 0) {
                // A keyword can straddle the timer even if room noise prevents
                // the quiet/onset detector from starting a fresh window.
                if (!reopen_with_preroll() || !current_generation()) {
                    input_buffer_.clear();
                    return consumed;
                }
                mn_state = multinet_->detect(multinet_model_data_, detector_input);
                if (mn_state == ESP_MN_STATE_DETECTED)
                    ESP_LOGW(TAG, "S31_WAKE_MODEL_RECOVERED path=standby samples=%u",
                             unsigned(detector_preroll_.samples()));
            }
        }
        const int64_t inference_elapsed = esp_timer_get_time() - inference_start;
        if (inference_elapsed > detector_max_inference_us_)
            detector_max_inference_us_ = inference_elapsed;
        if (align_speech_window_) {
            detector_preroll_.Push(detector_input);
        }

        // A stop/restart can occur while detect() is running. An old result
        // must not wake the newly activated session, even if running_ is true.
        if (!current_generation()) {
            input_buffer_.clear();
            return consumed;
        }
        consumed += chunksize;

        if (detector_level_.samples() >= 480000) {
            ESP_LOGW(TAG,
                     "S31_WAKE_MODEL standby=%d samples=%llu mean_abs=%lu peak=%lu clipped=%lu "
                     "frontend_max_us=%lld enhanced=%d failed=%d onset_resets=%lu timeouts=%lu "
                     "inference_max_us=%lld",
                     int(standby),
                     static_cast<unsigned long long>(detector_level_.samples()),
                     static_cast<unsigned long>(detector_level_.mean_abs()),
                     static_cast<unsigned long>(detector_level_.peak()),
                     static_cast<unsigned long>(detector_level_.clipped()),
                     static_cast<long long>(detector_max_time_us_), frontend_.ready(),
                     frontend_.failed(), static_cast<unsigned long>(window_restarts_),
                     static_cast<unsigned long>(detector_timeouts_),
                     static_cast<long long>(detector_max_inference_us_));
            detector_level_.Reset();
            detector_max_time_us_ = 0;
            detector_max_inference_us_ = 0;
            window_restarts_ = 0;
            detector_timeouts_ = 0;
        }

        if (mn_state == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t* mn_result = multinet_->get_results(multinet_model_data_);
            const bool valid_results =
                mn_result != nullptr && mn_result->num > 0 &&
                mn_result->num <= static_cast<int>(std::size(mn_result->command_id));
            if (!valid_results) {
                ESP_LOGW(TAG, "Invalid MultiNet recognition result");
            }
            for (int i = 0; valid_results && i < mn_result->num && running_ &&
                            control_generation_.load() == generation;
                 i++) {
                const int command_id = mn_result->command_id[i];
                if (command_id < 1 || command_id > static_cast<int>(commands_.size())) {
                    ESP_LOGW(TAG, "MultiNet returned an unknown command ID: %d", command_id);
                    continue;
                }
                auto& command = commands_[command_id - 1];
                if (command.action == "wake") {
                    ESP_LOGW(TAG, "S31_WAKE_MODEL_MATCH standby=%d command=%d score=%.3f",
                             int(standby), command_id, mn_result->prob[i]);
                    last_detected_wake_word_ = command.text;
                    running_ = false;
                    input_buffer_.clear();

                    if (wake_word_detected_callback_) {
                        wake_word_detected_callback_(last_detected_wake_word_);
                    }
                    // The callback may rearm detection. Never reuse the old
                    // result list or consume the buffer it just cleared.
                    break;
                }
            }
            multinet_->clean(multinet_model_data_);
        } else if (mn_state == ESP_MN_STATE_TIMEOUT) {
            ESP_LOGD(TAG, "Command word detection timeout, cleaning state");
            multinet_->clean(multinet_model_data_);
        }

        if (!running_ || control_generation_.load() != generation) {
            input_buffer_.clear();
            return consumed;
        }
        input_buffer_.erase(input_buffer_.begin(), input_buffer_.begin() + chunksize);
    }
    return consumed;
}

size_t CustomWakeWord::GetFeedSize() {
    if (multinet_model_data_ == nullptr) {
        return 0;
    }
    return multinet_->get_samp_chunksize(multinet_model_data_);
}

void CustomWakeWord::EncodeWakeWordData() {
    const size_t stack_size = 4096 * 7;
    wake_word_opus_.clear();
    if (wake_word_encode_task_stack_ == nullptr) {
        wake_word_encode_task_stack_ =
            (StackType_t*)heap_caps_malloc(stack_size, MALLOC_CAP_SPIRAM);
        assert(wake_word_encode_task_stack_ != nullptr);
    }
    if (wake_word_encode_task_buffer_ == nullptr) {
        wake_word_encode_task_buffer_ =
            (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
        assert(wake_word_encode_task_buffer_ != nullptr);
    }

    wake_word_encode_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto this_ = (CustomWakeWord*)arg;
            {
                auto start_time = esp_timer_get_time();
                // Create encoder
                esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
                void* encoder_handle = nullptr;
                auto ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t),
                                             &encoder_handle);
                if (encoder_handle == nullptr) {
                    ESP_LOGE(TAG, "Failed to create audio encoder, error code: %d", ret);
                    this_->wake_word_audio_cache_.Clear();
                    std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                    this_->wake_word_opus_.push_back(std::vector<uint8_t>());
                    this_->wake_word_cv_.notify_all();
                    vTaskDelete(nullptr);
                    return;
                }
                // Get frame size
                int frame_size = 0;
                int outbuf_size = 0;
                esp_opus_enc_get_frame_size(encoder_handle, &frame_size, &outbuf_size);
                frame_size = frame_size / sizeof(int16_t);
                // Encode all PCM data
                int packets = 0;
                std::vector<int16_t> in_buffer(frame_size);
                esp_audio_enc_in_frame_t in = {};
                esp_audio_enc_out_frame_t out = {};
                const size_t cached_samples = this_->wake_word_audio_cache_.Size();
                for (size_t offset = 0; offset + static_cast<size_t>(frame_size) <= cached_samples;
                     offset += frame_size) {
                    if (this_->wake_word_audio_cache_.Read(offset, in_buffer.data(), frame_size) !=
                        static_cast<size_t>(frame_size)) {
                        break;
                    }
                    std::vector<uint8_t> opus_buf(outbuf_size);
                    in.buffer = reinterpret_cast<uint8_t*>(in_buffer.data());
                    in.len = frame_size * sizeof(int16_t);
                    out.buffer = opus_buf.data();
                    out.len = outbuf_size;
                    out.encoded_bytes = 0;
                    ret = esp_opus_enc_process(encoder_handle, &in, &out);
                    if (ret == ESP_AUDIO_ERR_OK) {
                        std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                        this_->wake_word_opus_.emplace_back(opus_buf.data(),
                                                            opus_buf.data() + out.encoded_bytes);
                        this_->wake_word_cv_.notify_all();
                        packets++;
                    } else {
                        ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
                    }
                }
                this_->wake_word_audio_cache_.Clear();
                // Close encoder
                esp_opus_enc_close(encoder_handle);
                auto end_time = esp_timer_get_time();
                ESP_LOGI(TAG, "Encode wake word opus %d packets in %ld ms", packets,
                         (long)((end_time - start_time) / 1000));

                std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                this_->wake_word_opus_.push_back(std::vector<uint8_t>());
                this_->wake_word_cv_.notify_all();
            }
            vTaskDelete(NULL);
        },
        "encode_wake_word", stack_size, this, 2, wake_word_encode_task_stack_,
        wake_word_encode_task_buffer_);
}

bool CustomWakeWord::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    std::unique_lock<std::mutex> lock(wake_word_mutex_);
    wake_word_cv_.wait(lock, [this]() { return !wake_word_opus_.empty(); });
    opus.swap(wake_word_opus_.front());
    wake_word_opus_.pop_front();
    return !opus.empty();
}
