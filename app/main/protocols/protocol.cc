#include "protocol.h"
#include "audio_stop_fence.h"

bool Protocol::SendAudioStopAck(const std::string& state, const std::string& stop_id,
                                const std::string& sentence_id, uint32_t playback_generation,
                                bool queues_cleared, bool decode_in_flight, bool output_in_flight,
                                bool audio_idle, bool listening_restored, const char* reason) {
    if (!AudioStopFence::ValidId(stop_id) || !AudioStopFence::ValidId(sentence_id) ||
        (state != "stop_received" && state != "queues_cleared" && state != "listening_restored" &&
         state != "unconfirmed"))
        return false;
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "tts_ack");
    cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
    cJSON_AddStringToObject(root, "state", state.c_str());
    cJSON_AddStringToObject(root, "stop_id", stop_id.c_str());
    cJSON_AddStringToObject(root, "sentence_id", sentence_id.c_str());
    cJSON_AddNumberToObject(root, "playback_generation", playback_generation);
    cJSON_AddBoolToObject(root, "queues_cleared", queues_cleared);
    cJSON_AddBoolToObject(root, "decode_in_flight", decode_in_flight);
    cJSON_AddBoolToObject(root, "output_in_flight", output_in_flight);
    cJSON_AddBoolToObject(root, "audio_idle", audio_idle);
    cJSON_AddBoolToObject(root, "listening_restored", listening_restored);
    cJSON_AddBoolToObject(root, "acoustic_silence_confirmed", false);
    cJSON_AddStringToObject(root, "reason", reason);
    char* raw = cJSON_PrintUnformatted(root);
    bool sent = raw != nullptr && SendText(raw);
    cJSON_free(raw);
    cJSON_Delete(root);
    return sent;
}

bool Protocol::SendStandbyReminder(const std::string& id) {
    if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string::npos)
        return false;
    return SendText("{\"type\":\"standby_reminder\",\"id\":\"" + id + "\"}");
}
#include "assets.h"
#include "audio_codec.h"
#include "board.h"

#include <esp_log.h>

#define TAG "Protocol"

void Protocol::AddAudioCapabilities(cJSON* features) {
    cJSON_AddBoolToObject(features, "audio_continuity", true);
    cJSON_AddBoolToObject(features, "audio_stop_ack", true);
    cJSON_AddBoolToObject(features, "audio_sentence_id", true);
    auto* codec = Board::GetInstance().GetAudioCodec();
    bool needs_asr_confirmation = codec->supports_asr_interrupt();
#if CONFIG_USE_DEVICE_AEC
    needs_asr_confirmation |= !codec->supports_vad_interrupt();
#endif
    if (needs_asr_confirmation)
        cJSON_AddStringToObject(features, "voice_interrupt", "asr");
}

void Protocol::ConfigureAudioContinuity(const cJSON* hello) {
    auto features = cJSON_GetObjectItem(hello, "features");
    capture_continuity_.Reset(cJSON_IsTrue(cJSON_GetObjectItem(features, "audio_continuity")));
}

bool Protocol::SendAudioWithContinuity(std::unique_ptr<AudioStreamPacket> packet) {
    auto decision =
        capture_continuity_.Inspect(packet->capture_sequence, packet->capture_gap_generation);
    if (decision == AudioCaptureContinuity::Decision::kSend) {
        return SendAudio(std::move(packet));
    }
    if (decision == AudioCaptureContinuity::Decision::kNotifyGap) {
        capture_gap_started_ = std::chrono::steady_clock::now();
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "type", "audio_gap");
        cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
        cJSON_AddNumberToObject(root, "gap_id", capture_continuity_.gap_id());
        cJSON_AddNumberToObject(root, "sequence", packet->capture_sequence);
        char* text = cJSON_PrintUnformatted(root);
        bool sent = text != nullptr && SendText(text);
        cJSON_free(text);
        cJSON_Delete(root);
        return sent;
    }
    if (std::chrono::steady_clock::now() - capture_gap_started_ > std::chrono::seconds(3)) {
        SetError("Audio capture synchronization timed out");
        return false;
    }
    return true;  // Discard incomplete audio while awaiting the reset acknowledgement.
}

void Protocol::AcceptAudioGap(uint32_t gap_id) { capture_continuity_.Acknowledge(gap_id); }

void Protocol::AddTextFontCapabilities(cJSON* root) {
    auto capability = Assets::GetInstance().text_font_capability();
    cJSON* features = cJSON_GetObjectItem(root, "features");
    if (cJSON_IsObject(features)) {
        cJSON_AddBoolToObject(features, "glyph_push", capability.glyph_push);
    }

    if (!capability.glyph_push) {
        return;
    }
    cJSON* font = cJSON_CreateObject();
    cJSON_AddStringToObject(font, "bundle", capability.bundle.c_str());
    cJSON_AddStringToObject(font, "charset", capability.charset.c_str());
    cJSON_AddNumberToObject(font, "size", capability.size);
    cJSON_AddNumberToObject(font, "bpp", capability.bpp);
    cJSON_AddItemToObject(root, "text_font", font);
}

void Protocol::OnIncomingJson(std::function<void(const cJSON* root)> callback) {
    on_incoming_json_ = callback;
}

void Protocol::OnIncomingAudio(
    std::function<void(std::unique_ptr<AudioStreamPacket> packet)> callback) {
    on_incoming_audio_ = callback;
}

void Protocol::OnAudioChannelOpened(std::function<void()> callback) {
    on_audio_channel_opened_ = callback;
}

void Protocol::OnAudioChannelClosed(std::function<void()> callback) {
    on_audio_channel_closed_ = callback;
}

void Protocol::OnNetworkError(std::function<void(const std::string& message)> callback) {
    on_network_error_ = callback;
}

void Protocol::OnConnected(std::function<void()> callback) { on_connected_ = callback; }

void Protocol::OnDisconnected(std::function<void()> callback) { on_disconnected_ = callback; }

void Protocol::SetError(const std::string& message) {
    error_occurred_ = true;
    if (on_network_error_ != nullptr) {
        on_network_error_(message);
    }
}

void Protocol::SetError(const std::string& message, const std::string& detail) {
    if (detail.empty()) {
        SetError(message);
        return;
    }
    SetError(message + "\n" + detail);
}

void Protocol::SendAbortSpeaking(AbortReason reason) {
    std::string message = "{\"session_id\":\"" + session_id_ + "\",\"type\":\"abort\"";
    if (reason == kAbortReasonWakeWordDetected) {
        message += ",\"reason\":\"wake_word_detected\"";
    }
    message += "}";
    SendText(message);
}

void Protocol::SendWakeWordDetected(const std::string& wake_word) {
    std::string json = "{\"session_id\":\"" + session_id_ +
                       "\",\"type\":\"listen\",\"state\":\"detect\",\"text\":\"" + wake_word +
                       "\"}";
    SendText(json);
}

void Protocol::SendStartListening(ListeningMode mode) {
    std::string message = "{\"session_id\":\"" + session_id_ + "\"";
    message += ",\"type\":\"listen\",\"state\":\"start\"";
    if (mode == kListeningModeRealtime) {
        message += ",\"mode\":\"realtime\"";
    } else if (mode == kListeningModeAutoStop) {
        message += ",\"mode\":\"auto\"";
    } else {
        message += ",\"mode\":\"manual\"";
    }
    message += "}";
    SendText(message);
}

void Protocol::SendStopListening() {
    std::string message =
        "{\"session_id\":\"" + session_id_ + "\",\"type\":\"listen\",\"state\":\"stop\"}";
    SendText(message);
}

void Protocol::SendMcpMessage(const std::string& payload) {
    std::string message =
        "{\"session_id\":\"" + session_id_ + "\",\"type\":\"mcp\",\"payload\":" + payload + "}";
    SendText(message);
}

bool Protocol::IsTimeout() const {
    const int kTimeoutSeconds = 120;
    auto now = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::seconds>(now - last_incoming_time_);
    bool timeout = duration.count() > kTimeoutSeconds;
    if (timeout) {
        ESP_LOGE(TAG, "Channel timeout %ld seconds", (long)duration.count());
    }
    return timeout;
}
