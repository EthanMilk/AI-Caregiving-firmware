#include "s31_trial_transport.h"
#include "esp_timer.h"
#include "websocket_protocol.h"
#include "application.h"
#include "board.h"
#include "device_auth.h"
#include "ota_url.h"
#include "settings.h"
#include "system_info.h"
#include "websocket_audio.h"
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
#include "s31_local_barge.h"
#include "audio/s31_playback_flow.h"
#include "audio/s31_greeting_handoff.h"
#endif

#include <esp_log.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <cmath>
#include <cstring>
#include <mutex>
#include "assets/lang_config.h"

#define TAG "WS"

namespace {
// One S31 has one active device protocol. Replacing it invalidates the old gate.
std::atomic<Protocol*> wake_peer{nullptr};
EventGroupHandle_t wake_events = nullptr;  // installed and used on the main task
std::atomic<bool> wake_receipts{false};
std::atomic<bool> listening_wake_prompt{false};
std::atomic<bool> owner_pause_peer{false};
std::atomic<bool> wake_flow_peer{false};
std::atomic<uint32_t> wake_ticket{0};
Protocol* opening_wake = nullptr;  // read/written only by the synchronous main-task open
bool upgraded_link_lost = false;
constexpr EventBits_t kWakeReady = BIT3;
std::mutex incoming_clock_mutex;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
std::atomic<bool> listen_window_peer{false};
std::mutex listen_window_mutex;
struct ListenWindowKey {
    const Protocol* peer = nullptr;
    std::string session;
    const char* kind = "";
    uint32_t ticket = 0;
};
ListenWindowKey listen_window_key;

void RememberListeningWindow(const Protocol* peer, const std::string& session,
                             const char* kind, uint32_t ticket) {
    if (!listen_window_peer.load())
        return;
    std::lock_guard<std::mutex> lock(listen_window_mutex);
    listen_window_key = {peer, session, kind, ticket};
    S31GreetingHandoff::binding_wake.store(false);
}
#endif
}

bool Protocol::OpenPendingWakeChannel(bool& transport_lost) {
    opening_wake = this;
    upgraded_link_lost = false;
    const bool opened = OpenAudioChannel();
    transport_lost = upgraded_link_lost;
    opening_wake = nullptr;
    return opened;
}

Protocol::WakeAdmission Protocol::SendProfileWakeRequest(
    const std::string& name, const std::string& revision, uint32_t token) {
    if (!IsAudioChannelOpened()) return WakeAdmission::Disconnected;
    if (!token || wake_peer.load() != this || !wake_receipts.load()) return WakeAdmission::Failed;
    xEventGroupClearBits(wake_events, kWakeReady);
    wake_ticket.store(token);
    if (SendLocalProfileWake(name, revision, token)) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        RememberListeningWindow(this, session_id_, "idle", token);
#endif
        return PollProfileWakeRequest(token);
    }
    CancelProfileWakeRequest();
    return IsAudioChannelOpened() ? WakeAdmission::Failed : WakeAdmission::Disconnected;
}

Protocol::WakeAdmission Protocol::PollProfileWakeRequest(uint32_t token) {
    if (!IsAudioChannelOpened()) return WakeAdmission::Disconnected;
    if (!token || wake_peer.load() != this || wake_ticket.load() != token) return WakeAdmission::Failed;
    return (xEventGroupGetBits(wake_events) & kWakeReady) ? WakeAdmission::Ready : WakeAdmission::Pending;
}

void Protocol::CancelProfileWakeRequest() {
    if (wake_peer.load() == this) {
        wake_ticket.store(0);
        xEventGroupClearBits(wake_events, kWakeReady);
    }
}

bool Protocol::SupportsListeningWakePrompt() const {
    return wake_peer.load() == this && listening_wake_prompt.load();
}

bool Protocol::SupportsOwnerPause() const {
    return wake_peer.load() == this && owner_pause_peer.load();
}

bool Protocol::SupportsWakeFlow() const {
    return SupportsOwnerPause() && wake_flow_peer.load();
}

bool Protocol::SendOwnerPauseEvents() {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (IsAudioChannelOpened()) {
        for (bool ended : {false, true}) {
            uint32_t speech_end, revision;
            std::string sentence;
            int clip, elapsed, answer_ready_ms;
            const char* reason = nullptr;
            if (!Application::GetInstance().GetAudioService().TakeQuestionCueWrite(
                    ended, speech_end, sentence, clip, elapsed, reason, revision, answer_ready_ms))
                continue;
            auto* root = cJSON_CreateObject();
            if (!root) return false;
            cJSON_AddStringToObject(root, "type", "listen");
            cJSON_AddStringToObject(root, "state", ended ? "s31_question_cue_end" : "s31_question_cue_written");
            cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
            cJSON_AddStringToObject(root, "sentence_id", sentence.c_str());
            cJSON_AddNumberToObject(root, "speech_end", speech_end);
            cJSON_AddNumberToObject(root, "clip", clip);
            cJSON_AddNumberToObject(root, "elapsed_ms", elapsed);
            if (revision) cJSON_AddNumberToObject(root, "cue_revision", revision);
            if (answer_ready_ms >= 0) cJSON_AddNumberToObject(root, "answer_ready_ms", answer_ready_ms);
            if (reason) cJSON_AddStringToObject(root, "reason", reason);
            auto* body = cJSON_PrintUnformatted(root);
            const bool sent = body && SendText(body);
            cJSON_free(body);
            cJSON_Delete(root);
            if (!sent) return false;
        }
        if (!SupportsOwnerPause()) return true;
        AudioService::OwnerPauseEvent event;
        while (Application::GetInstance().GetAudioService().PopOwnerPauseEvent(event)) {
            auto* root = cJSON_CreateObject();
            if (!root) return false;
            cJSON_AddStringToObject(root, "type", "listen");
            cJSON_AddStringToObject(root, "state", "s31_owner_pause");
            cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
            cJSON_AddStringToObject(root, "sentence_id", event.sentence.c_str());
            cJSON_AddStringToObject(root, "phase", event.phase);
            cJSON_AddNumberToObject(root, "ticket", event.ticket);
            cJSON_AddNumberToObject(root, "prompt_ticket", event.prompt);
            cJSON_AddNumberToObject(root, "capture_sample", event.sample);
            cJSON_AddNumberToObject(root, "elapsed_ms", event.elapsed_ms);
            cJSON_AddBoolToObject(root, "wake", event.wake);
            if (event.wake && (strcmp(event.phase, "named_cut") == 0 ||
                               strcmp(event.phase, "named_drained") == 0))
                cJSON_AddNumberToObject(root, "board_ms", uint32_t(esp_timer_get_time() / 1000));
            if (event.question_cue) cJSON_AddNumberToObject(root, "cue_sample", event.cue_sample);
            if (event.parent_ticket) cJSON_AddNumberToObject(root, "parent_ticket", event.parent_ticket);
            auto* body = cJSON_PrintUnformatted(root);
            const bool sent = body && SendText(body);
            cJSON_free(body);
            cJSON_Delete(root);
            if (!sent) return false;
            if (event.wake && strcmp(event.phase, "named_cut") == 0)
                RememberListeningWindow(this, session_id_, "interrupt", event.ticket);
        }
    }
#endif
    return true;
}

bool Protocol::SendListeningWakePrompt(uint32_t ticket, uint32_t capture_before, bool finished,
                                       bool played, int64_t first_audio_ms) {
    return SendListeningWakePrompt(ticket, capture_before, finished, played, first_audio_ms, nullptr);
}

bool Protocol::SendListeningWakePrompt(uint32_t ticket, uint32_t capture_before, bool finished,
                                       bool played, int64_t first_audio_ms,
                                       const uint32_t* playback_end_sample) {
    if (!ticket || !SupportsListeningWakePrompt() || !IsAudioChannelOpened())
        return false;
    cJSON* event = cJSON_CreateObject();
    if (!event) return false;
    cJSON_AddStringToObject(event, "type", "listen");
    cJSON_AddStringToObject(event, "state", "s31_local_prompt");
    cJSON_AddStringToObject(event, "session_id", session_id_.c_str());
    cJSON_AddStringToObject(event, "phase", finished ? "end" : "begin");
    cJSON_AddNumberToObject(event, "ticket", ticket);
    cJSON_AddNumberToObject(event, "capture_before", capture_before);
    if (finished) {
        cJSON_AddBoolToObject(event, "played", played);
        if (first_audio_ms >= 0)
            cJSON_AddNumberToObject(event, "first_audio_ms", first_audio_ms);
        if (played && playback_end_sample)
            cJSON_AddNumberToObject(event, "playback_end_sample", *playback_end_sample);
    }
    char* data = cJSON_PrintUnformatted(event);
    cJSON_Delete(event);
    const bool sent = data && SendText(data);
    cJSON_free(data);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (sent && !finished)
        RememberListeningWindow(this, session_id_, "listening", ticket);
#endif
    return sent;
}

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
bool Protocol::MatchesListeningWindow(const std::string& kind, uint32_t ticket) const {
    std::lock_guard<std::mutex> lock(listen_window_mutex);
    return listen_window_peer.load() && ticket && listen_window_key.peer == this &&
           listen_window_key.session == session_id_ && listen_window_key.kind == kind &&
           listen_window_key.ticket == ticket;
}

bool Protocol::SendColdGreetingEnd(uint32_t ticket, uint32_t playback_end_sample, int clip) {
    if (!MatchesListeningWindow("idle", ticket)) return false;
    auto* event = cJSON_CreateObject();
    if (!event) return false;
    cJSON_AddStringToObject(event, "type", "listen");
    cJSON_AddStringToObject(event, "state", "s31_cold_greeting_end");
    cJSON_AddStringToObject(event, "session_id", session_id_.c_str());
    cJSON_AddNumberToObject(event, "ticket", ticket);
    cJSON_AddNumberToObject(event, "playback_end_sample", playback_end_sample);
    cJSON_AddNumberToObject(event, "clip", clip);
    char* data = cJSON_PrintUnformatted(event);
    cJSON_Delete(event);
    const bool sent = data && SendText(data);
    cJSON_free(data);
    return sent;
}

bool Protocol::SendListeningWindowAck(const std::string& kind, uint32_t ticket, const char* result) {
    auto* event = cJSON_CreateObject();
    if (!event) return false;
    cJSON_AddStringToObject(event, "type", "listen");
    cJSON_AddStringToObject(event, "state", "s31_listen_window_ack");
    cJSON_AddStringToObject(event, "session_id", session_id_.c_str());
    cJSON_AddStringToObject(event, "wake_kind", kind.c_str());
    cJSON_AddNumberToObject(event, "ticket", ticket);
    cJSON_AddStringToObject(event, "result", result);
    if (strcmp(result, "idle") == 0) cJSON_AddBoolToObject(event, "wake_ready", true);
    char* data = cJSON_PrintUnformatted(event);
    cJSON_Delete(event);
    const bool sent = data && SendText(data);
    cJSON_free(data);
    return sent;
}
#endif

WebsocketProtocol::WebsocketProtocol(std::string auth_ota_url)
    : auth_ota_url_(std::move(auth_ota_url)) {
    event_group_handle_ = xEventGroupCreate();
    wake_events = event_group_handle_;
    wake_peer.store(this);
    wake_receipts.store(false);
    listening_wake_prompt.store(false);
    owner_pause_peer.store(false);
    wake_flow_peer.store(false);
    S31GreetingHandoff::question_cue_immediate.store(false);
}

WebsocketProtocol::~WebsocketProtocol() {
    Protocol* expected_peer = this;
    if (wake_peer.compare_exchange_strong(expected_peer, nullptr)) {
        wake_ticket.store(0);
        wake_receipts.store(false);
        listening_wake_prompt.store(false);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (owner_pause_peer.exchange(false))
            Application::GetInstance().GetAudioService().EnableOwnerPause(false);
#endif
        wake_events = nullptr;
    }
    ++connection_generation_;
    channel_state_ = ChannelState::kClosed;
    // The transport joins its receive task before callback-owned resources die.
    websocket_.reset();
    vEventGroupDelete(event_group_handle_);
}

bool WebsocketProtocol::Start() {
    // Only connect to server when audio channel is needed
    return true;
}

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
static void AddProbeTrace(cJSON* root, const S31LocalBarge::ProbeTrace& trace) {
    if (!trace.source)
        return;
    auto* values = cJSON_AddArrayToObject(root, "probe_trace");
    if (!values)
        return;
    const uint32_t header[] = {trace.opened, trace.fence, trace.drained, trace.first,
                               trace.cutoff, trace.source, trace.omitted};
    for (auto value : header)
        cJSON_AddItemToArray(values, cJSON_CreateNumber(value));
    for (uint8_t i = 0; i < trace.used; ++i)
        cJSON_AddItemToArray(values, cJSON_CreateNumber(trace.windows[i]));
}
#endif

bool Protocol::SendLocalBargeNotice(bool urgent, uint32_t sent_end) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (urgent) {
        S31LocalBarge::PlaybackEvent event;
        std::string sentence;
        uint32_t generation = 0;
        while (S31LocalBarge::Get().ReadEvent(session_id_, sentence, generation, event)) {
            auto* root = cJSON_CreateObject();
            if (!root)
                return false;
            cJSON_AddStringToObject(root, "type", "tts_ack");
            cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
            cJSON_AddStringToObject(root, "sentence_id", sentence.c_str());
            cJSON_AddStringToObject(root, "state", event.state);
            cJSON_AddStringToObject(root, "reason", event.reason);
            cJSON_AddNumberToObject(root, "playback_generation", generation);
            cJSON_AddNumberToObject(root, "command_id", event.id);
            cJSON_AddNumberToObject(root, "board_monotonic_ms", event.at_ms);
            cJSON_AddNumberToObject(root, "pcm_cursor", event.pcm_cursor);
            cJSON_AddNumberToObject(root, "dma_from", event.dma_from);
            cJSON_AddNumberToObject(root, "dma_done", event.dma_done);
            cJSON_AddNumberToObject(root, "stale_packets", event.stale_packets);
            cJSON_AddNumberToObject(root, "stale_commands", event.stale_commands);
            cJSON_AddNumberToObject(root, "queued", event.queued);
            if (event.evidence) {
                cJSON_AddNumberToObject(root, "probe_trigger_sample", event.trigger_sample);
                cJSON_AddNumberToObject(root, "probe_sample_end", event.decision_sample);
                cJSON_AddNumberToObject(root, "probe_evidence", event.evidence);
            }
            AddProbeTrace(root, event.trace);
            char* text = cJSON_PrintUnformatted(root);
            const bool ok = text && SendText(text);
            cJSON_free(text);
            cJSON_Delete(root);
            if (!ok)
                return false;
            S31LocalBarge::Get().EventSent(session_id_, sentence, generation, event);
        }
    }
    S31LocalBarge::Notice notice;
    if (S31LocalBarge::Get().PendingNotice(session_id_, urgent, sent_end, notice)) {
        cJSON* root = cJSON_CreateObject();
        if (root == nullptr)
            return false;
        cJSON_AddStringToObject(root, "type", "tts_ack");
        cJSON_AddStringToObject(root, "state", "near_speech");
        cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
        cJSON_AddStringToObject(root, "sentence_id", notice.sentence.c_str());
        cJSON_AddNumberToObject(root, "capture_sample_end", notice.sample_end);
        cJSON_AddNumberToObject(root, "speech_sample_start", notice.speech_start);
        cJSON_AddNumberToObject(root, "playback_generation", notice.generation);
        cJSON_AddNumberToObject(root, "command_id", notice.probe);
        cJSON_AddNumberToObject(root, "probe_evidence", notice.evidence);
        AddProbeTrace(root, notice.trace);
        char* json = cJSON_PrintUnformatted(root);
        const bool ok = json && SendText(json);
        cJSON_free(json);
        cJSON_Delete(root);
        if (!ok)
            return false;
        S31LocalBarge::Get().NoticeSent(session_id_, notice);
    }
#endif
    return true;
}

bool WebsocketProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (UsesShortFrames()) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (packet->capture_sequence && !SendLocalBargeNotice(false, packet->capture_sample_end))
            return false;
#endif
        // WS v1 negotiated envelope. The server joins sample positions to its
        // authoritative turn generation. Sequence zero is reserved for wake pre-roll.
        std::string framed(12, '\0');
        framed[0] = 'X';
        framed[1] = 'C';
        framed[2] = static_cast<char>(packet->frame_duration);
        const uint32_t seq = htonl(packet->capture_sequence);
        const uint32_t end = htonl(packet->capture_sample_end);
        memcpy(framed.data() + 4, &seq, sizeof(seq));
        memcpy(framed.data() + 8, &end, sizeof(end));
        framed.append(reinterpret_cast<const char*>(packet->payload.data()), packet->payload.size());
        return websocket_->Send(framed.data(), framed.size(), true);
    }
    if (version_ == 2) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol2) + packet->payload.size());
        auto bp2 = (BinaryProtocol2*)serialized.data();
        bp2->version = htons(version_);
        bp2->type = 0;
        bp2->reserved = 0;
        bp2->timestamp = htonl(packet->timestamp);
        bp2->payload_size = htonl(packet->payload.size());
        memcpy(bp2->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else if (version_ == 3) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol3) + packet->payload.size());
        auto bp3 = (BinaryProtocol3*)serialized.data();
        bp3->type = 0;
        bp3->reserved = 0;
        bp3->payload_size = htons(packet->payload.size());
        memcpy(bp3->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else {
        return websocket_->Send(packet->payload.data(), packet->payload.size(), true);
    }
}

static constexpr const char* kVoiceConnectError =
    "语音服务未连接\n长按 BOOT 配网";

bool WebsocketProtocol::SendText(const std::string& text) {
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (!websocket_->Send(text)) {
        ESP_LOGE(TAG, "WS send failed");
        if (!(wake_peer.load() == this && wake_ticket.load())) SetError(kVoiceConnectError);
        return false;
    }

    return true;
}

bool WebsocketProtocol::IsAudioChannelOpened() const {
    std::lock_guard<std::mutex> guard(incoming_clock_mutex);
    return channel_state_ == ChannelState::kOpen && websocket_ != nullptr &&
           websocket_->IsConnected() && !error_occurred_ && !IsTimeout();
}

void WebsocketProtocol::CloseAudioChannel(bool send_goodbye) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (owner_pause_peer.exchange(false))
        Application::GetInstance().GetAudioService().EnableOwnerPause(false);
    S31LocalBarge::Get().Negotiate(false);
#endif
    (void)send_goodbye;  // Websocket doesn't need to send goodbye message
    const bool was_open = channel_state_.exchange(ChannelState::kClosed) == ChannelState::kOpen;
    ++connection_generation_;
    websocket_.reset();
    xEventGroupClearBits(event_group_handle_, WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT |
                                                  WEBSOCKET_PROTOCOL_DISCONNECTED_EVENT);
    if (was_open && on_audio_channel_closed_) {
        on_audio_channel_closed_();
    }
}

bool WebsocketProtocol::OpenAudioChannel() {
    wake_receipts.store(false);
    listening_wake_prompt.store(false);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (owner_pause_peer.exchange(false))
        Application::GetInstance().GetAudioService().EnableOwnerPause(false);
#endif
    wake_ticket.store(0);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    S31LocalBarge::Get().Negotiate(false);
#endif
    const auto generation = ++connection_generation_;
    channel_state_ = ChannelState::kConnecting;
    websocket_.reset();
    xEventGroupClearBits(event_group_handle_, WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT |
                                                  WEBSOCKET_PROTOCOL_DISCONNECTED_EVENT);
    session_id_.clear();
    server_sample_rate_ = 24000;
    server_frame_duration_ = 60;
    short_frames_.store(false);
    const auto fail = [this]() {
        CloseAudioChannel(false);
        return false;
    };
    auto voice = S31TrialTransport::Read();
    const auto& url = voice.voice;
    const auto voice_host = S31TrialTransport::HostOf(voice.ota);
    auto token = std::move(voice.token);
    version_ = voice.version;

    error_occurred_ = false;
    if (version_ < 1 || version_ > 3) {
        SetError(Lang::Strings::SERVER_ERROR);
        return fail();
    }

    std::string challenge, proof;
    if (token.empty() || url.empty() || auth_ota_url_ != voice.ota ||
        !DeviceAuth::Prepare("ws", token, challenge, proof, voice.ota) ||
        challenge.empty() || proof.empty()) {
        ESP_LOGE(TAG, "WS challenge unavailable");
        SetError(kVoiceConnectError);
        return fail();
    }

    auto network = Board::GetInstance().GetNetwork();
    websocket_ = network->CreateWebSocket(1);
    if (websocket_ == nullptr) {
        ESP_LOGE(TAG, "WS allocation failed");
        return fail();
    }

    if (voice_host) {
        // The WebSocket client defaults Host to the address without the explicit port.
        const auto authority = *voice_host + ":8001";
        websocket_->SetHeader("Host", authority.c_str());
    }
    if (!token.empty()) {
        // If token not has a space, add "Bearer " prefix
        if (token.find(" ") == std::string::npos) {
            token = "Bearer " + token;
        }
        websocket_->SetHeader("Authorization", token.c_str());
    }
    websocket_->SetHeader("Protocol-Version", std::to_string(version_).c_str());
    websocket_->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    websocket_->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
    if (!proof.empty()) {
        websocket_->SetHeader("Device-Challenge", challenge.c_str());
        websocket_->SetHeader("Device-Proof", proof.c_str());
    }

    websocket_->OnData([this, generation](const char* data, size_t len, bool binary) {
        if (generation != connection_generation_.load() ||
            channel_state_ == ChannelState::kClosed) {
            return;
        }
        {
            std::lock_guard<std::mutex> guard(incoming_clock_mutex);
            last_incoming_time_ = std::chrono::steady_clock::now();
        }
        if (binary) {
            WebsocketAudioView frame;
            if (!WebsocketAudioView::Parse(version_, data, len, frame)) {
                ESP_LOGW(TAG, "Invalid binary audio frame: version=%d bytes=%zu", version_, len);
                return;
            }
            int duration = server_frame_duration_;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            uint32_t wire_sequence = 0;
#endif
            if (UsesShortFrames()) {
                size_t prefix = 3;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                if (frame.size > 3 && frame.payload[0] == 'X' && frame.payload[1] == 'Q') {
                    prefix += 16 + sizeof(uint32_t);
                    if (frame.size <= prefix ||
                            !S31PlaybackFlow::Get().AcceptWire(session_id_, frame.payload + 3))
                        return;
                    std::memcpy(&wire_sequence, frame.payload + 19, sizeof(wire_sequence));
                    wire_sequence = ntohl(wire_sequence);
                    if (!wire_sequence) return;
                } else if (S31LocalBarge::Get().Reversible()) {
                    prefix += 16;
                    if (frame.size <= prefix || frame.payload[0] != 'X' || frame.payload[1] != 'G' ||
                            !S31LocalBarge::Get().AcceptWireSentence(session_id_, frame.payload + 3))
                        return;
                } else
#endif
                if (frame.size <= prefix || frame.payload[0] != 'X' || frame.payload[1] != 'F') {
                    return;
                }
                duration = frame.payload[2];
                if (duration != 5 && duration != 10 && duration != 20 && duration != 40 &&
                    duration != 60 && duration != 80 && duration != 100 && duration != 120) {
                    return;
                }
                frame.payload += prefix;
                frame.size -= prefix;
            }
            if (on_incoming_audio_) {
                auto packet = std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                    .sample_rate = server_sample_rate_,
                    .frame_duration = duration,
                    .timestamp = frame.timestamp,
                    .payload = std::vector<uint8_t>(frame.payload, frame.payload + frame.size)});
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                packet->capture_sequence = wire_sequence;
#endif
                on_incoming_audio_(std::move(packet));
            }
        } else {
            // Parse JSON data
            auto root = cJSON_ParseWithLength(data, len);
            auto type = cJSON_GetObjectItem(root, "type");
            if (cJSON_IsString(type)) {
                if (strcmp(type->valuestring, "hello") == 0) {
                    ParseServerHello(root);
                } else if (strcmp(type->valuestring, "s31_wake_ready") == 0) {
                    const char* session = cJSON_GetStringValue(cJSON_GetObjectItem(root, "session_id"));
                    const double ticket = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "wake_ticket"));
                    const auto pending = wake_ticket.load();
                    if (session && session_id_ == session && pending && ticket == pending &&
                        wake_peer.load() == this && wake_receipts.load()) {
                        xEventGroupSetBits(event_group_handle_, kWakeReady);
                        // Wake the application loop without waiting on its clock tick.
                        Application::GetInstance().Schedule([] {});
                    }
                } else {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                    if (strcmp(type->valuestring, "tts") == 0) {
                        const char* command = cJSON_GetStringValue(cJSON_GetObjectItem(root, "state"));
                        if (command && (!strcmp(command, "pause") || !strcmp(command, "resume") ||
                                        !strcmp(command, "status"))) {
                            const char* scope = cJSON_GetStringValue(cJSON_GetObjectItem(root, "session_id"));
                            const char* sentence = cJSON_GetStringValue(cJSON_GetObjectItem(root, "sentence_id"));
                            const double gen = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "playback_generation"));
                            const double id = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "command_id"));
                            if (scope && session_id_ == scope && gen >= 0 && gen <= UINT32_MAX &&
                                id >= 1 && id <= UINT32_MAX && uint32_t(gen) == gen && uint32_t(id) == id)
                                S31LocalBarge::Get().ControlEvent(session_id_, sentence, gen, id, command,
                                                                  esp_timer_get_time() / 1000);
                            cJSON_Delete(root);
                            return;
                        }
                    }
#endif
                    if (on_incoming_json_ != nullptr) {
                        on_incoming_json_(root);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                        if (cJSON_IsTrue(cJSON_GetObjectItem(root, "local_barge_in")) &&
                            strcmp(type->valuestring, "tts") == 0) {
                            const char* state = cJSON_GetStringValue(cJSON_GetObjectItem(root, "state"));
                            const char* session = cJSON_GetStringValue(cJSON_GetObjectItem(root, "session_id"));
                            const char* sentence = cJSON_GetStringValue(cJSON_GetObjectItem(root, "sentence_id"));
                            if (state && strcmp(state, "start") == 0 && session && sentence)
                                S31LocalBarge::Get().Arm(session, sentence);
                        }
#endif
                    }
                }
            } else {
                ESP_LOGE(TAG, "Missing message type, bytes=%zu", len);
            }
            cJSON_Delete(root);
        }
    });

    // Callbacks run on the transport's receive task, which on 4G modems is the
    // AT event task and cannot send, so the Pong is sent from the main task.
    std::weak_ptr<WebSocket> weak_websocket = websocket_;
    websocket_->OnPing([weak_websocket](const char* data, size_t len) {
        Application::GetInstance().Schedule([weak_websocket, payload = std::string(data, len)]() {
            if (auto websocket = weak_websocket.lock()) {
                websocket->SendPong(payload.data(), payload.size());
            }
        });
    });

    websocket_->OnDisconnected([this, generation]() {
        if (generation != connection_generation_.load()) {
            return;
        }
        const bool was_open = channel_state_.exchange(ChannelState::kClosed) == ChannelState::kOpen;
        xEventGroupSetBits(event_group_handle_, WEBSOCKET_PROTOCOL_DISCONNECTED_EVENT);
        ESP_LOGW(TAG, "S31_WS_DISCONNECTED gen=%u opened=%d pending_wake=%d", unsigned(generation),
                 int(was_open), int(wake_ticket.load() != 0));
        ESP_LOGI(TAG, "Websocket disconnected");
        if (was_open && on_audio_channel_closed_ != nullptr) {
            on_audio_channel_closed_();
        }
    });

    ESP_LOGI(TAG, "Connecting to websocket server: %s with version: %d", url.c_str(), version_);
    if (auto connected = websocket_->Connect(url.c_str()); !connected) {
        ESP_LOGE(TAG, "WS connect failed");
        SetError(kVoiceConnectError);
        return fail();
    }

    // Send hello message to describe the client
    auto message = GetHelloMessage();
    if (!SendText(message)) {
        return fail();
    }

    // Wait for server hello
    EventBits_t bits = xEventGroupWaitBits(
        event_group_handle_,
        WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT | WEBSOCKET_PROTOCOL_DISCONNECTED_EVENT, pdTRUE,
        pdFALSE, pdMS_TO_TICKS(10000));
    if (!(bits & WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT) ||
        (bits & WEBSOCKET_PROTOCOL_DISCONNECTED_EVENT) || !websocket_->IsConnected() ||
        generation != connection_generation_.load()) {
        ESP_LOGE(TAG, "Failed to receive server hello");
        // Only a verified upgrade that actually disconnected is eligible.
        // Authentication, incompatible hello and ordinary timeouts remain terminal.
        if (opening_wake == this && (bits & WEBSOCKET_PROTOCOL_DISCONNECTED_EVENT))
            upgraded_link_lost = true;
        else
            SetError(kVoiceConnectError);
        return fail();
    }

    auto expected = ChannelState::kConnecting;
    if (!channel_state_.compare_exchange_strong(expected, ChannelState::kOpen)) {
        if (opening_wake == this && expected == ChannelState::kClosed) upgraded_link_lost = true;
        return fail();
    }

    if (voice_host)
        ESP_LOGW(TAG, "S31_NETWORK_VOICE_READY");

    if (on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }

    return true;
}

std::string WebsocketProtocol::GetHelloMessage() {
    // keys: message type, version, audio_params (format, sample_rate, channels)
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", version_);
    cJSON* features = cJSON_CreateObject();
    AddAudioCapabilities(features);
    if (version_ == 1 && Application::GetInstance().GetAudioService().SupportsShortFrames()) {
        cJSON_AddBoolToObject(features, "opus20_v1", true);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        cJSON_AddBoolToObject(features, "local_barge_in", true);
        cJSON_AddBoolToObject(features, "urgent_barge_in", true);
        cJSON_AddBoolToObject(features, "playback_pause_v1", true);
        cJSON_AddBoolToObject(features, "probe_binding_v1", true);
        cJSON_AddBoolToObject(features, "playback_control_v1", true);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        cJSON_AddBoolToObject(features, "s31_companion_plan_v1", true);
        cJSON_AddBoolToObject(features, "s31_dialogue_ui_v1", true);
        cJSON_AddBoolToObject(features, "s31_reply_notice_v1", true);
        cJSON_AddBoolToObject(features, "s31_wake_ready_v1", true);
        cJSON_AddBoolToObject(features, "s31_listening_wake_prompt_v1", true);
        cJSON_AddBoolToObject(features, "s31_listen_window_v1", true);
        cJSON_AddBoolToObject(features, "s31_voice_standby_v1", true);
        cJSON_AddBoolToObject(features, "s31_voice_standby_keep_v1", true);
        cJSON_AddBoolToObject(features, "s31_cold_greeting_end_v1", true);
        cJSON_AddBoolToObject(features, "s31_owner_pause_v1", true);
        cJSON_AddBoolToObject(features, "s31_wake_flow_v1", true);
        cJSON_AddBoolToObject(features, "s31_question_cue_v1", true);
        cJSON_AddBoolToObject(features, "s31_question_cue_v2", true);
        cJSON_AddBoolToObject(features, "s31_question_cue_v3", true);
        cJSON_AddBoolToObject(features, "s31_question_cue_v4", true);
        cJSON_AddBoolToObject(features, "s31_question_cue_v5", true);
        cJSON_AddBoolToObject(features, "s31_single_question_cue_v1", true);
        cJSON_AddBoolToObject(features, "s31_speech_end_v1", true);
        cJSON_AddBoolToObject(features, "s31_named_wake_cut_v1", true);
        cJSON_AddBoolToObject(features, "s31_playback_flow_v2", true);
        cJSON_AddBoolToObject(features, "s31_stream_wake_v1", true);
        cJSON_AddBoolToObject(features, "s31_wake_route_v1", true);
        cJSON_AddBoolToObject(features, "s31_repeat_wake_v1", true);
        cJSON_AddBoolToObject(features, "s31_greeting_handoff_v1", true);
#endif
#endif
    }
#if CONFIG_USE_SERVER_AEC
    cJSON_AddBoolToObject(features, "aec", true);
#endif
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddItemToObject(root, "features", features);
    AddTextFontCapabilities(root);
    cJSON_AddStringToObject(root, "transport", "websocket");
    cJSON* audio_params = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_params, "format", "opus");
    cJSON_AddNumberToObject(audio_params, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio_params, "channels", 1);
    cJSON_AddNumberToObject(audio_params, "frame_duration", OPUS_FRAME_DURATION_MS);
    cJSON_AddItemToObject(root, "audio_params", audio_params);
    auto json_str = cJSON_PrintUnformatted(root);
    std::string message(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return message;
}

void WebsocketProtocol::ParseServerHello(const cJSON* root) {
    if (channel_state_ != ChannelState::kConnecting) {
        return;
    }
    auto transport = cJSON_GetObjectItem(root, "transport");
    if (!cJSON_IsString(transport)) {
        ESP_LOGE(TAG, "Missing or non-string transport in server hello");
        return;
    }
    if (strcmp(transport->valuestring, "websocket") != 0) {
        ESP_LOGE(TAG, "Unsupported transport: %s", transport->valuestring);
        return;
    }

    auto session_id = cJSON_GetObjectItem(root, "session_id");
    if (session_id != nullptr &&
        (!cJSON_IsString(session_id) || strlen(session_id->valuestring) == 0 ||
         strlen(session_id->valuestring) > 128)) {
        return;
    }

    auto audio_params = cJSON_GetObjectItem(root, "audio_params");
    int rate = 24000, duration = 60;
    if (audio_params != nullptr) {
        if (!cJSON_IsObject(audio_params)) {
            return;
        }
        auto format = cJSON_GetObjectItem(audio_params, "format");
        if (format != nullptr &&
            (!cJSON_IsString(format) || strcmp(format->valuestring, "opus") != 0)) {
            return;
        }
        auto sample_rate = cJSON_GetObjectItem(audio_params, "sample_rate");
        if (sample_rate != nullptr) {
            if (!cJSON_IsNumber(sample_rate) || !std::isfinite(sample_rate->valuedouble) ||
                sample_rate->valuedouble != sample_rate->valueint) {
                return;
            }
            rate = sample_rate->valueint;
            if (rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 && rate != 48000) {
                return;
            }
        }
        auto frame_duration = cJSON_GetObjectItem(audio_params, "frame_duration");
        if (frame_duration != nullptr) {
            if (!cJSON_IsNumber(frame_duration) || !std::isfinite(frame_duration->valuedouble) ||
                frame_duration->valuedouble != frame_duration->valueint) {
                return;
            }
            duration = frame_duration->valueint;
            if (duration < 5 || duration > 120 || duration % 5 != 0) {
                return;
            }
        }
    }

    session_id_ = session_id != nullptr ? session_id->valuestring : "";
    server_sample_rate_ = rate;
    const auto features = cJSON_GetObjectItem(root, "features");
    wake_receipts.store(!session_id_.empty() && cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_wake_ready_v1")));
    listening_wake_prompt.store(!session_id_.empty() &&
        cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_listening_wake_prompt_v1")));
    short_frames_.store(version_ == 1 && duration == 20 &&
                        Application::GetInstance().GetAudioService().SupportsShortFrames() &&
                        cJSON_IsTrue(cJSON_GetObjectItem(features, "opus20_v1")));
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    const bool owner_pause = short_frames_.load() &&
        cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_owner_pause_v1"));
    const bool wake_flow = owner_pause && listening_wake_prompt.load() &&
        cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_wake_flow_v1"));
    owner_pause_peer.store(owner_pause);
    wake_flow_peer.store(wake_flow);
    listen_window_peer.store(wake_flow && !session_id_.empty() &&
        cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_listen_window_v1")));
    S31GreetingHandoff::peer.store(listen_window_peer.load() &&
        cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_greeting_handoff_v1")));
    S31GreetingHandoff::question_cue_immediate.store(wake_flow &&
        cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_question_cue_v5")));
    {
        std::lock_guard<std::mutex> lock(listen_window_mutex);
        listen_window_key = {};
    }
    Application::GetInstance().GetAudioService().EnableOwnerPause(owner_pause, wake_flow);
    Application::GetInstance().GetAudioService().EnableNamedWakeCut(wake_flow &&
        cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_named_wake_cut_v1")));
    Application::GetInstance().GetAudioService().EnableStreamWake(wake_flow &&
        cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_stream_wake_v1")));
    Application::GetInstance().GetAudioService().EnableRepeatWake(wake_flow &&
        cJSON_IsTrue(cJSON_GetObjectItem(features, "s31_repeat_wake_v1")));
    S31LocalBarge::Get().Negotiate(short_frames_.load() &&
                                    cJSON_IsTrue(cJSON_GetObjectItem(features, "local_barge_in")),
                                    cJSON_IsTrue(cJSON_GetObjectItem(features, "urgent_barge_in")),
                                    cJSON_IsTrue(cJSON_GetObjectItem(features, "playback_pause_v1")),
                                    cJSON_IsTrue(cJSON_GetObjectItem(features, "playback_control_v1")));
#endif
    server_frame_duration_ = duration;
    ConfigureAudioContinuity(root);

    xEventGroupSetBits(event_group_handle_, WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT);
}
