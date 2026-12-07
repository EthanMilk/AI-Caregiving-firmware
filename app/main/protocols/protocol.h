#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <cJSON.h>
#include <chrono>
#include <atomic>
#include <functional>
#include <string>
#include <vector>
#include "audio_capture_continuity.h"

struct AudioStreamPacket {
    int sample_rate = 0;
    int frame_duration = 0;
    uint32_t timestamp = 0;
    bool remote_tts = false;
    uint32_t playback_id = 0;
    uint32_t media_position_ms = 0;
    uint32_t capture_sequence = 0;
    uint32_t capture_sample_end = 0;
    uint32_t capture_gap_generation = 0;
    std::vector<uint8_t> payload;
};

struct BinaryProtocol2 {
    uint16_t version;
    uint16_t type;          // Message type (0: OPUS, 1: JSON)
    uint32_t reserved;      // Reserved for future use
    uint32_t timestamp;     // Timestamp in milliseconds (used for server-side AEC)
    uint32_t payload_size;  // Payload size in bytes
    uint8_t payload[];      // Payload data
} __attribute__((packed));

struct BinaryProtocol3 {
    uint8_t type;
    uint8_t reserved;
    uint16_t payload_size;
    uint8_t payload[];
} __attribute__((packed));

enum AbortReason { kAbortReasonNone, kAbortReasonWakeWordDetected };

enum ListeningMode {
    kListeningModeAutoStop,
    kListeningModeManualStop,
    kListeningModeRealtime  // 需要 AEC 支持
};

class Protocol {
public:
    virtual ~Protocol() = default;

    inline int server_sample_rate() const { return server_sample_rate_; }
    virtual bool UsesShortFrames() const { return false; }
    inline int server_frame_duration() const { return server_frame_duration_; }
    inline const std::string& session_id() const { return session_id_; }

    void OnIncomingAudio(std::function<void(std::unique_ptr<AudioStreamPacket> packet)> callback);
    void OnIncomingJson(std::function<void(const cJSON* root)> callback);
    void OnAudioChannelOpened(std::function<void()> callback);
    void OnAudioChannelClosed(std::function<void()> callback);
    void OnNetworkError(std::function<void(const std::string& message)> callback);
    void OnConnected(std::function<void()> callback);
    void OnDisconnected(std::function<void()> callback);

    virtual bool Start() = 0;
    virtual bool OpenAudioChannel() = 0;
    virtual void CloseAudioChannel(bool send_goodbye = true) = 0;
    virtual bool IsAudioChannelOpened() const = 0;
    virtual bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) = 0;
    bool SendAudioWithContinuity(std::unique_ptr<AudioStreamPacket> packet);
    bool TrySendCapture(std::unique_ptr<AudioStreamPacket>& packet);
    bool SendLocalBargeNotice(bool urgent, uint32_t sent_end);
    void AcceptAudioGap(uint32_t gap_id);
    bool SendPlaybackFlowStatus(const char* json) { return SendText(json); }
    bool SendFirstAudioWritten(const std::string& sentence, uint32_t generation, int64_t elapsed_ms);
    virtual void SendWakeWordDetected(const std::string& wake_word);
    enum class WakeAdmission { Pending, Ready, Disconnected, Failed };
    bool OpenPendingWakeChannel(bool& transport_lost);
    WakeAdmission SendProfileWakeRequest(const std::string& name, const std::string& revision, uint32_t token);
    WakeAdmission PollProfileWakeRequest(uint32_t token);
    void CancelProfileWakeRequest();
    bool SupportsListeningWakePrompt() const;
    bool SupportsOwnerPause() const;
    bool SupportsWakeFlow() const;
    bool SendOwnerPauseEvents();
    bool MatchesListeningWindow(const std::string& kind, uint32_t ticket) const;
    bool SendListeningWindowAck(const std::string& kind, uint32_t ticket, const char* result);
    bool SendColdGreetingEnd(uint32_t ticket, uint32_t playback_end_sample, int clip);
    bool SendListeningWakePrompt(uint32_t ticket, uint32_t capture_before, bool finished,
                                 bool played = false, int64_t first_audio_ms = -1);
    bool SendListeningWakePrompt(uint32_t ticket, uint32_t capture_before, bool finished,
                                 bool played, int64_t first_audio_ms,
                                 const uint32_t* playback_end_sample);
    bool SendLocalProfileWake(const std::string& name, const std::string& revision, uint32_t token = 0) {
        cJSON* event = cJSON_CreateObject();
        if (!event) return false;
        cJSON_AddStringToObject(event, "session_id", session_id_.c_str());
        cJSON_AddStringToObject(event, "type", "listen");
        cJSON_AddStringToObject(event, "state", "detect");
        cJSON_AddStringToObject(event, "source", "s31_local_wake");
        cJSON_AddStringToObject(event, "text", name.c_str());
        cJSON_AddStringToObject(event, "wake_revision", revision.c_str());
        if (token) cJSON_AddNumberToObject(event, "wake_ticket", token);
        char* json = cJSON_PrintUnformatted(event);
        cJSON_Delete(event);
        if (!json) return false;
        const bool sent = SendText(json);
        cJSON_free(json);
        return sent;
    }
    virtual bool SendStartListening(ListeningMode mode);
    virtual void SendStopListening();
    virtual void SendAbortSpeaking(AbortReason reason);
    virtual void SendMcpMessage(const std::string& message);
    bool SendStandbyReminder(const std::string& id);
    bool SendAudioStopAck(const std::string& state, const std::string& stop_id,
                          const std::string& sentence_id, uint32_t playback_generation,
                          bool queues_cleared, bool decode_in_flight, bool output_in_flight,
                          bool audio_idle, bool listening_restored, const char* reason);

protected:
    static void AddAudioCapabilities(cJSON* features);
    void ConfigureAudioContinuity(const cJSON* hello);
    std::atomic<bool> playback_started_ack_{false};
    AudioCaptureContinuity capture_continuity_;
    std::chrono::steady_clock::time_point capture_gap_started_;
    std::function<void(const cJSON* root)> on_incoming_json_;
    std::function<void(std::unique_ptr<AudioStreamPacket> packet)> on_incoming_audio_;
    std::function<void()> on_audio_channel_opened_;
    std::function<void()> on_audio_channel_closed_;
    std::function<void(const std::string& message)> on_network_error_;
    std::function<void()> on_connected_;
    std::function<void()> on_disconnected_;

    int server_sample_rate_ = 24000;
    int server_frame_duration_ = 60;
    bool error_occurred_ = false;
    std::string session_id_;
    std::chrono::time_point<std::chrono::steady_clock> last_incoming_time_;

    virtual bool SendText(const std::string& text) = 0;
    virtual void SetError(const std::string& message);
    void SetError(const std::string& message, const std::string& detail);
    virtual bool IsTimeout() const;
    static void AddTextFontCapabilities(cJSON* root);
};

#endif  // PROTOCOL_H
