#include "sdkconfig.h"
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
#include "s31_tx_drain.h"
#include "s31_local_barge.h"
#include "boards/espressif/esp-vocat-s31/s31_learning_display.h"
#include "protocols/device_auth.h"
#include "s31_trial_transport.h"
#include "s31_wake_identity.h"

[[noreturn]] void S31EnterVoiceStandbyOff();
#endif
#include "application.h"
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
#include "audio/s31_playback_flow.h"
#include "audio/s31_wake_evidence.h"
#include "audio/s31_wake_input.h"
#include "audio/s31_greeting_handoff.h"
#endif
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
#include "s31_companion_plan.h"
#endif
#include <cmath>
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "camera.h"
#include "cjson_utils.h"
#include "display.h"
#include "mcp_server.h"
#include "mqtt_protocol.h"
#include "settings.h"
#include "system_info.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>

#define TAG "Application"

namespace {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
S31WakeIdentity active_wake_identity;
std::string rejected_wake_revision;
bool restored_wake_identity = false;
// Owned by the application loop. The socket callback only signals readiness.
struct PendingProfileWake {
    uint32_t token = 0;
    bool sent = false;
    bool retried = false;
    std::string name;
    std::string revision;
};
PendingProfileWake pending_profile_wake;
uint32_t profile_wake_reply_ticket = 0;
std::string profile_wake_reply_session;

struct PendingListeningWake {
    uint32_t ticket = 0;
    uint32_t capture_before = 0;
    bool sent = false;
    std::string session;
};
PendingListeningWake pending_listening_wake;
uint32_t listening_wake_sequence = 0;
std::atomic<bool> listening_wake_active{false};
std::string deferred_listening_wake_session;

struct ListenIdleReceipt {
    std::string session;
    std::string kind;
    uint32_t ticket = 0;
};
ListenIdleReceipt listen_idle_receipt;

constexpr int64_t kVoiceStandbyTimeoutUs = 300 * 1000000LL;
struct VoiceStandby {
    int64_t stop_received_us = 0;
    uint64_t fence = 0;
    int64_t off_at_us = 0;
    bool retain_channel = false;
    bool resuming = false;
};
VoiceStandby voice_standby;

void ConfirmListenIdle(Protocol* protocol, bool wake_ready) {
    auto& receipt = listen_idle_receipt;
    if (!receipt.ticket) return;
    if (!protocol || !protocol->IsAudioChannelOpened() || protocol->session_id() != receipt.session ||
        !protocol->MatchesListeningWindow(receipt.kind, receipt.ticket)) {
        receipt = {};
        return;
    }
    if (wake_ready && S31WakeInput::Get().Ready() &&
        protocol->SendListeningWindowAck(receipt.kind, receipt.ticket, "idle")) {
        S31WakeInput::Get().Log("listen_idle_ready");
        ESP_LOGI(TAG, "S31_LISTEN_WINDOW ticket=%lu result=idle wake_ready=1",
                 static_cast<unsigned long>(receipt.ticket));
        receipt = {};
    }
}

struct RepeatNotice {
    std::string session;
    std::string kind;
    uint32_t ticket = 0;
    bool queued = false;
};
RepeatNotice repeat_notice;
constexpr char kRepeatAudio[] =
#include "audio/s31_repeat_notice.inc"
;

std::string ProfileField(const cJSON* root, const char* field) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(root, field);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
}

bool ApplyS31WakeIdentity(AudioService& audio, const S31WakeIdentity& profile, bool persist) {
    if (!profile.Valid())
        return false;
    auto& screen = *static_cast<S31LearningDisplay*>(Board::GetInstance().GetDisplay());
    if (!audio.ApplyWakeIdentity(profile.name, profile.pinyin, [&] {
            if (!screen.SetWakeIdentityName(profile.name))
                return false;
            if (!persist || profile.Save())
                return true;
            screen.SetWakeIdentityName(active_wake_identity.name);
            return false;
        }))
        return false;
    active_wake_identity = profile;
    rejected_wake_revision.clear();
    ESP_LOGW(TAG, "S31_WAKE_PROFILE_LOADED revision=%s stored=%d",
             profile.revision.c_str(), persist ? 1 : 0);
    return true;
}
#endif

bool AudioControlId(const cJSON* root, const char* key, std::string& value, bool required = false) {
    const auto* item = cJSON_GetObjectItem(root, key);
    value.clear();
    if (item == nullptr)
        return !required;
    if (!cJSON_IsString(item) || item->valuestring == nullptr ||
        strnlen(item->valuestring, 33) != 32)
        return false;
    value.assign(item->valuestring, 32);
    return AudioStopFence::ValidId(value);
}

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
bool AudioSessionId(const cJSON* root, const std::string& current, std::string& value) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    if (current.empty() || !cJSON_IsString(item) || item->valuestring == nullptr ||
        current != item->valuestring)
        return false;
    value = current;
    return true;
}
#endif

#if CONFIG_ENABLE_AUTOMATIC_UPDATES
constexpr bool kAutomaticUpdatesEnabled = true;
#else
constexpr bool kAutomaticUpdatesEnabled = false;
#endif
}  // namespace

Application::Application() : notify_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {.callback =
                                                    [](void* arg) {
                                                        Application* app = (Application*)arg;
                                                        xEventGroupSetBits(app->event_group_,
                                                                           MAIN_EVENT_CLOCK_TICK);
                                                    },
                                                .arg = this,
                                                .dispatch_method = ESP_TIMER_TASK,
                                                .name = "clock_timer",
                                                .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);
}

Application::~Application() {
    notify_player_.Stop();
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) { return state_machine_.TransitionTo(state); }

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
#ifndef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());
#endif

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
    ESP_LOGI(TAG, "After board/audio init");
    SystemInfo::PrintHeapStats();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        if ((playback_id & 0x80000000u) != 0) {
            {
                std::lock_guard<std::mutex> lock(learning_audio_mutex_);
                learning_audio_progress_id_ = playback_id;
                learning_audio_progress_ms_ = media_position_ms;
            }
            // Coalesce progress; never enqueue one application task per PCM frame.
            xEventGroupSetBits(event_group_, MAIN_EVENT_LEARNING_AUDIO_PROGRESS);
            return;
        }
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    callbacks.on_decode_error = [this](uint32_t playback_id) {
        MarkReadingAudioFailed(playback_id);
    };
    callbacks.on_first_remote_write = [this](std::string session, std::string sentence,
                                               uint32_t generation, int64_t elapsed_ms) {
        Schedule([this, session = std::move(session), sentence = std::move(sentence), generation, elapsed_ms]() {
            if (protocol_ && protocol_->session_id() == session) {
                protocol_->SendFirstAudioWritten(sentence, generation, elapsed_ms);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                if (profile_wake_reply_ticket && profile_wake_reply_session == session && elapsed_ms >= 0) {
                    ESP_LOGW(TAG, "S31_WAKE_REPLY_FIRST ticket=%lu sentence=%s elapsed_ms=%lld",
                             static_cast<unsigned long>(profile_wake_reply_ticket), sentence.c_str(), elapsed_ms);
                    profile_wake_reply_ticket = 0;
                    profile_wake_reply_session.clear();
                }
#endif
            }
        });
    };
    audio_service_.SetCallbacks(callbacks);

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();
    // Registration is complete here, so this is the only place the whole inventory exists.
    // It is logged because a server that accepts a bounded number of tools drops the rest
    // quietly: the only sign on this device was an alert at boot and a sad face, which is
    // easy to see and hard to connect to a tool list.
    mcp_server.LogToolInventory();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        // Wi-Fi events run on sys_evt's small stack. Keep UI rendering and
        // application state on the main task; own data beyond the callback.
        Schedule([this, event, data]() {
            auto display = Board::GetInstance().GetDisplay();

            switch (event) {
                case NetworkEvent::Scanning:
                    network_available_ = false;
                    display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                    xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                    break;
                case NetworkEvent::Connecting: {
                    if (data.empty()) {
                        // Cellular network - registering without carrier info yet
                        display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                    } else {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                        if (GetDeviceState() == kDeviceStateStarting) {
                            display->SetChatMessage("wifi-connecting", data.c_str());
                            break;
                        }
#endif
                        // WiFi or cellular with carrier info
                        std::string msg = Lang::Strings::CONNECT_TO;
                        msg += data;
                        msg += "...";
                        display->ShowNotification(msg.c_str(), 30000);
                    }
                    break;
                }
                case NetworkEvent::Connected: {
                    network_available_ = true;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                    display->SetChatMessage("wifi-connecting", "");
                    display->SetChatMessage("wifi-reconnect", "");
#endif
                    std::string msg = Lang::Strings::CONNECTED_TO;
                    msg += data;
                    display->ShowNotification(msg.c_str(), 30000);
                    xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                    break;
                }
                case NetworkEvent::Disconnected:
                    network_available_ = false;
                    xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                    break;
                case NetworkEvent::WifiConfigModeEnter:
                    // WiFi config mode enter is handled by WifiBoard internally
                    break;
                case NetworkEvent::WifiConfigModeExit:
                    // WiFi config mode exit is handled by WifiBoard internally
                    break;
                // Cellular modem specific events
                case NetworkEvent::ModemDetecting:
                    display->SetStatus(Lang::Strings::DETECTING_MODULE);
                    break;
                case NetworkEvent::ModemErrorNoSim:
                    Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                          Lang::Sounds::OGG_ERR_PIN);
                    break;
                case NetworkEvent::ModemErrorRegDenied:
                    Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                          Lang::Sounds::OGG_ERR_REG);
                    break;
                case NetworkEvent::ModemErrorInitFailed:
                    Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                          Lang::Sounds::OGG_EXCLAMATION);
                    break;
                case NetworkEvent::ModemErrorTimeout:
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                    break;
            }
        });
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    std::unique_ptr<AudioStreamPacket> pending_capture;
    std::string pending_session;
    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_STARTUP_HINT_TIMEOUT |
        MAIN_EVENT_LEARNING_AUDIO_PROGRESS | MAIN_EVENT_AUDIO_STOP_CHECK;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
            }
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if ((bits & MAIN_EVENT_NETWORK_CONNECTED) && network_available_) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
            CheckAudioStopAck();
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
            }
            // Deferred listening start (auto mode): the playback queue has
            // drained, so it is now safe to enable voice processing.
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (GetDeviceState() == kDeviceStateListening && !audio_service_.WakeGreetingInProgress())
                ConfigureWakeWordForListening();
#endif
            CheckAudioStopAck();
        }

        if (bits & MAIN_EVENT_AUDIO_STOP_CHECK)
            CheckAudioStopAck();

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        bool handled_wake = false;
        bool hold_prompt_packets = false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        // Retire a completed prompt before an independently detected wake can
        // encounter its ticket. The send queue still runs after local wake.
        AdvanceListeningWakeGreeting();
        const auto wake_state = GetDeviceState();
        if ((bits & MAIN_EVENT_WAKE_WORD_DETECTED) &&
            (wake_state == kDeviceStateListening || wake_state == kDeviceStateSpeaking)) {
            HandleWakeWordDetectedEvent();
            handled_wake = true;
        }
        AdvanceProfileWake();
        AdvanceListeningWakeGreeting();
        if (!deferred_listening_wake_session.empty()) {
            if (!protocol_ || protocol_->session_id() != deferred_listening_wake_session) {
                deferred_listening_wake_session.clear();
            } else if (!pending_listening_wake.ticket && GetDeviceState() == kDeviceStateListening &&
                       !audio_service_.WakeGreetingInProgress()) {
                deferred_listening_wake_session.clear();
                BeginListeningWakeGreeting();
            }
        }
        if (protocol_ && !protocol_->SendOwnerPauseEvents())
            protocol_->CloseAudioChannel(false);
        if (protocol_ && (bits & (MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_CLOCK_TICK)) &&
            protocol_->IsAudioChannelOpened()) {
            auto& flow = S31PlaybackFlow::Get();
            const auto now = uint32_t(esp_timer_get_time() / 1000);
            if (flow.Due(now)) {
                auto* report = flow.Take(protocol_->session_id(), now, audio_service_.IsPlaybackIdle());
                if (report) {
                    S31WakeEvidence::Get().Append(report);
                    cJSON_AddNumberToObject(report, "board_send_ms", uint32_t(esp_timer_get_time() / 1000));
                    char* text = cJSON_PrintUnformatted(report);
                    cJSON_Delete(report);
                    if (text) {
                        protocol_->SendPlaybackFlowStatus(text);
                        cJSON_free(text);
                    }
                }
            }
        }
        hold_prompt_packets = listening_wake_active.load() &&
                              (!protocol_ || !protocol_->SupportsOwnerPause());
#endif
        if (pending_capture && (!protocol_ || !protocol_->IsAudioChannelOpened() ||
                                protocol_->session_id() != pending_session))
            pending_capture.reset();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (protocol_ && protocol_->UsesShortFrames() && protocol_->IsAudioChannelOpened()) {
            uint32_t ticket, sample;
            int clip;
            if (audio_service_.TakeColdGreetingEnd(ticket, sample, clip)) {
                const bool sent = protocol_->SendColdGreetingEnd(ticket, sample, clip);
                ESP_LOGI(TAG, "S31_COLD_GREETING_END ticket=%lu sample=%lu clip=%d sent=%d",
                         static_cast<unsigned long>(ticket), static_cast<unsigned long>(sample), clip, int(sent));
            }
        }
#endif
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        uint32_t cue_sample;
        int cue_clip, cue_first, cue_end, answer_first, cue_gap;
        if (audio_service_.TakeQuestionCueDma(cue_sample, cue_clip, cue_first, cue_end, answer_first, cue_gap)) {
            ESP_LOGW(TAG, "S31_CUE_DMA_HANDOFF sample=%lu clip=%d cue_first_ms=%d cue_end_ms=%d answer_first_ms=%d gap_ms=%d",
                     static_cast<unsigned long>(cue_sample), cue_clip, cue_first, cue_end, answer_first, cue_gap);
        }
#endif
        // Send the prompt's end boundary before releasing any queued capture.
        if (!hold_prompt_packets && protocol_ && protocol_->UsesShortFrames() && protocol_->IsAudioChannelOpened()) {
            if ((bits & MAIN_EVENT_SEND_AUDIO) || (pending_capture && (bits & MAIN_EVENT_CLOCK_TICK))) {
                bool connected = protocol_->SendLocalBargeNotice(true, 0);
                // Give STOP, gap acknowledgments and UI events a turn between small bursts.
                for (unsigned n = 0; connected && n < 4; ++n) {
                    if (!pending_capture)
                        pending_capture = audio_service_.PopPacketFromSendQueue();
                    if (!pending_capture) break;
                    connected = protocol_->TrySendCapture(pending_capture);
                    if (pending_capture) {
                        if (connected) pending_session = protocol_->session_id();
                        break;
                    }
                    if (n == 3)
                        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
                }
                if (!connected) {
                    pending_capture.reset();
                    protocol_->CloseAudioChannel(false);
                }
            }
        } else if (!hold_prompt_packets && (bits & MAIN_EVENT_SEND_AUDIO)) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudioWithContinuity(std::move(packet))) {
                    // Drop the remaining packets. Leaving them in the queue would
                    // stall the Opus codec task (it waits for queue space), which in
                    // turn deadlocks the whole audio input pipeline, as no new
                    // MAIN_EVENT_SEND_AUDIO event would ever be triggered again.
                    while (audio_service_.PopPacketFromSendQueue())
                        ;
                    break;
                }
            }
        }

        if ((bits & MAIN_EVENT_WAKE_WORD_DETECTED) && !handled_wake) {
            HandleWakeWordDetectedEvent();
        }

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (voice_standby.stop_received_us) {
            const auto now = esp_timer_get_time();
            if (!audio_stop_fence_.Current(voice_standby.fence) ||
                now - voice_standby.stop_received_us > 5000000) {
                voice_standby = {};
                ESP_LOGW(TAG, "S31_VOICE_STANDBY_CANCEL reason=stale_playback");
            } else if (audio_service_.IsPlaybackIdle() && S31TxDrain::StopReady(voice_standby.stop_received_us)) {
                const bool retain_channel = voice_standby.retain_channel;
                voice_standby = {};
                if (SetDeviceState(kDeviceStateIdle)) {
                    voice_standby.off_at_us = now + kVoiceStandbyTimeoutUs;
                    ESP_LOGW(TAG, "S31_VOICE_STANDBY_ARM timer_ms=300000 at_us=%lld keep=%d", now, int(retain_channel));
                    if (!retain_channel && protocol_ && protocol_->IsAudioChannelOpened())
                        protocol_->CloseAudioChannel(false);
                }
            }
        }
        constexpr auto wake_or_interaction = MAIN_EVENT_WAKE_WORD_DETECTED | MAIN_EVENT_START_LISTENING |
                                             MAIN_EVENT_TOGGLE_CHAT;
        if (voice_standby.off_at_us && esp_timer_get_time() >= voice_standby.off_at_us &&
            GetDeviceState() == kDeviceStateIdle && audio_service_.IsPlaybackIdle() &&
            !(xEventGroupGetBits(event_group_) & wake_or_interaction)) {
            ESP_LOGW(TAG, "S31_VOICE_STANDBY_EXPIRED at_us=%lld", esp_timer_get_time());
            audio_service_.Stop();
            S31EnterVoiceStandbyOff();
        }
#endif

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateSpeaking &&
                listening_mode_ == kListeningModeRealtime && aec_mode_ == kAecOnDeviceSide &&
                Board::GetInstance().GetAudioCodec()->supports_vad_interrupt() &&
                audio_service_.IsVoiceDetected()) {
                // AEC-cleaned near-end speech wins over the old reply. Keep
                // capture running so the beginning of the new command survives.
                AbortSpeaking(kAbortReasonNone);
                SetDeviceState(kDeviceStateListening);
            }
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_LEARNING_AUDIO_PROGRESS) {
            uint32_t id, position_ms, finish_ms = 0;
            bool failed = false;
            {
                std::lock_guard<std::mutex> lock(learning_audio_mutex_);
                id = learning_audio_progress_id_;
                position_ms = learning_audio_progress_ms_;
                if (reading_finish_id_ != 0 && id == reading_finish_id_ &&
                    position_ms >= reading_finish_ms_) {
                    finish_ms = reading_finish_ms_;
                    failed = reading_audio_failed_;
                    reading_finish_id_ = 0;
                }
            }
            auto* display = Board::GetInstance().GetDisplay();
            display->UpdateLearningAudioProgress(id, position_ms);
            if (finish_ms != 0) {
                if (failed) {
                    display->StopLearningAudio();
                } else {
                    display->FinishLearningAudio(id, finish_ms);
                }
            }
        }
        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            if (!standby_reminder_id_.empty()) {
                ++standby_reminder_ticks_;
                if ((standby_reminder_done_ && audio_service_.IsPlaybackIdle()) ||
                    standby_reminder_ticks_ > 45)
                    EndStandbyReminder(standby_reminder_done_ && standby_reminder_started_ &&
                                           standby_reminder_ticks_ <= 45,
                                       true);
            }
            if (clock_ticks_ % 30 == 0 && network_available_ &&
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                !voice_standby.off_at_us &&
#endif
                GetDeviceState() == kDeviceStateIdle)
                PollStandbyReminder();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            const auto state = GetDeviceState();
            const bool live_wake = (state == kDeviceStateListening || state == kDeviceStateSpeaking) &&
                protocol_ && protocol_->SupportsOwnerPause() && listening_mode_ == kListeningModeRealtime;
            if (state == kDeviceStateIdle || live_wake) {
                auto& input = S31WakeInput::Get();
                if (input.NeedsRearm() && !(bits & MAIN_EVENT_WAKE_WORD_DETECTED) &&
                    active_wake_identity.Valid()) {
                    input.Log(state == kDeviceStateIdle ? "idle_rearm" : "live_rearm");
                    audio_service_.EnableWakeWordDetection(false);
                    audio_service_.EnableWakeWordDetection(true);
                }
            }
            if (state == kDeviceStateIdle) {
                ConfirmListenIdle(protocol_.get(), audio_service_.IsWakeWordRunning());
                if (clock_ticks_ % 30 == 0) S31WakeInput::Get().Log("standby");
            }
            if (network_available_ && (state == kDeviceStateIdle || state == kDeviceStateActivating)) {
                if (auto setup = S31TrialTransport::TakeSetup()) {
                    if (state == kDeviceStateActivating)
                        SetDeviceState(kDeviceStateIdle);
                    setup();
                }
            }
#endif
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
                // SystemInfo::PrintTaskList();
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
            }
        }
        if (bits & MAIN_EVENT_STARTUP_HINT_TIMEOUT) {
            HideStartupWakeWordHint();
        }
        ShowStartupWakeWordHint();
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring ||
        (state == kDeviceStateActivating && activation_task_handle_ == nullptr)) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }
        announced_activation_code_.clear();

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                const auto finished = xTaskGetCurrentTaskHandle();
                app->Schedule([app, finished]() {
                    if (app->activation_task_handle_ == finished)
                        app->activation_task_handle_ = nullptr;
                    if (app->GetDeviceState() == kDeviceStateActivating &&
                        app->network_available_ && !app->protocol_)
                        xEventGroupSetBits(app->event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                });
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (state == kDeviceStateConnecting && voice_standby.resuming) {
        if (protocol_) protocol_->CloseAudioChannel(false);
        Board::GetInstance().GetDisplay()->UpdateStatusBar(true);
        return;  // The local cue owns this wake until the last write.
    }
#endif
    if (state == kDeviceStateNotifying) {
        StopNotification();
    }
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        if (protocol_) {
            protocol_->CloseAudioChannel(false);
        }
        SetDeviceState(kDeviceStateIdle);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    // Complete new pairing and owner-approved recovery with a real control connection.
    // This initializes MCP/diagnostics without sending a greeting or user text.
    bool new_s31_address = false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    new_s31_address = ota_ && S31TrialTransport::HostOf(ota_->GetCheckedUrl()).has_value();
#endif
    if (ota_ && (ota_->HasEnrollmentUpdate() || !announced_activation_code_.empty() || new_s31_address))
        Schedule([this]() { OpenStandbyControl(); });

    has_server_time_ = ota_->HasServerTime();

    // Protocol start may have already raised MAIN_EVENT_ERROR. Do not replace
    // that alert with the "ready" UI/sound — the main loop can process both
    // events back-to-back because the activation task is lower priority.
    const bool has_error = !last_error_message_.empty();
    if (!startup_completed_) {
        startup_completed_ = true;
        pending_startup_wake_word_hint_ = !has_error;
    }
    if (!has_error) {
        auto display = Board::GetInstance().GetDisplay();
        std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
        display->ShowNotification(message.c_str());
        display->SetChatMessage("system", "");
    }

    // Confirm the image after local startup has reached a usable transport.
    if (!has_error && protocol_) {
        ota_->MarkCurrentVersionValid();
    }
    // Standby reminders and offline grants use this authenticated endpoint
    // after activation. Poll jobs share ownership while their request runs.
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    if (!has_error) {
        Schedule([this]() {
            // Play the success sound to indicate the device is ready
            audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
        });
    }
}

void Application::ActivationTask() {
    const auto generation = activation_generation_.load();
    // Create OTA object for activation process
    auto ota = std::make_shared<Ota>();
    ota_ = ota;

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    while (GetDeviceState() == kDeviceStateActivating && generation == activation_generation_) {
        if (network_available_ && CheckNewVersion(ota)) {
            if (GetDeviceState() != kDeviceStateActivating || generation != activation_generation_)
                return;
            InitializeProtocol();
            xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
            return;
        }
        // Keep an unbound device visibly waiting. This runs only in the
        // activation worker, never in the application/audio task.
        for (int i = 0; i < 10 && GetDeviceState() == kDeviceStateActivating; ++i)
            vTaskDelay(pdMS_TO_TICKS(300));
    }
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty() && !kAutomaticUpdatesEnabled) {
        ESP_LOGD(TAG, "Automatic asset update deferred by build configuration");
    }
    if (!download_url.empty() && kAutomaticUpdatesEnabled) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    // "robot_2" is declared only by a board shipping its own pack: esp-vocat maps it to
    // neutral.eaf, and the rgb-matrix display special-cases the string. None of the shared
    // esp_emote_assets packs (320_240, 360_360, 1024_600) declares it, so on every board that
    // uses one this call fails, logs two errors and leaves whatever face was already up.
    // Fall back to an emotion all three packs do declare.
    if (!display->SetEmotion("robot_2")) {
        display->SetEmotion("neutral");
    }
}

bool Application::CheckNewVersion(const std::shared_ptr<Ota>& ota) {
    auto check = ota->CheckVersion();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (Settings("device_auth").GetString("key").size() == 64)
        S31TrialTransport::Observe(check.has_value(), esp_timer_get_time() / 1000);
#endif
    if (!check) {
        ESP_LOGW(TAG, "Project connection unavailable: %s", check.error().ToString().c_str());
        const bool has_saved_protocol = !Settings("websocket").GetString("url").empty() ||
                                        !Settings("mqtt").GetString("endpoint").empty();
        const bool rejected =
            check.error().code == NetworkErrc::HttpFailed && check.error().native == 403;
        if (has_saved_protocol && !Settings("device_auth").GetString("key").empty() && !rejected)
            return true;
        Schedule([this]() {
            if (GetDeviceState() == kDeviceStateActivating)
                Alert("连接服务端失败",
                      "请检查家庭网络和项目服务端地址。\n设备会继续重试。\n长按 BOOT 可重新配网。",
                      "sad");
        });
        return false;
    }
    if (ota->HasNewVersion() && kAutomaticUpdatesEnabled) {
        UpgradeFirmware(ota->GetFirmwareUrl(), ota->GetFirmwareVersion());
    }
    if (!ota->HasActivationCode() && !ota->HasActivationChallenge()) {
        return ota->HasWebsocketConfig() || ota->HasMqttConfig();
    }

    if (ota->HasActivationCode()) {
        const auto code = ota->GetActivationCode(), message = ota->GetActivationMessage();
        Schedule([this, code, message]() {
            if (GetDeviceState() != kDeviceStateActivating)
                return;
            if (announced_activation_code_ != code) {
                announced_activation_code_ = code;
                announced_activation_message_ = message;
                ShowActivationCode(code, message + "\n短按 BOOT 重播");
            }
        });
    }
    // Poll only an explicit enrollment response. An unavailable endpoint
    // cannot keep an already configured device in the activation state.
    for (int attempt = 0;
         attempt < 5 && GetDeviceState() == kDeviceStateActivating && network_available_;
         ++attempt) {
        const auto result = ota->Activate();
        if (result == ESP_OK) {
            const auto checked = ota->CheckVersion();
            return checked && !ota->HasActivationCode() &&
                   (ota->HasWebsocketConfig() || ota->HasMqttConfig());
        }
        if (result != ESP_ERR_TIMEOUT) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
    return false;
}

void Application::RepeatActivationCode() {
    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateActivating && !announced_activation_code_.empty())
            ShowActivationCode(announced_activation_code_,
                               announced_activation_message_ + "\n短按 BOOT 重播");
    });
}

void Application::MarkReadingAudioFailed(uint32_t playback_id) {
    std::lock_guard<std::mutex> lock(learning_audio_mutex_);
    if (reading_first_id_ != 0 &&
        playback_id - reading_first_id_ <= reading_last_id_ - reading_first_id_) {
        reading_audio_failed_ = true;
    }
}

void Application::InitializeProtocol() {
    const uint64_t protocol_generation = ++protocol_generation_;
    Schedule([this, protocol_generation] {
        if (protocol_generation_ != protocol_generation)
            return;
        standby_control_opening_ = standby_control_connection_ = false;
        if (!standby_reminder_id_.empty()) {
            standby_ack_id_ = std::move(standby_reminder_id_);
            standby_reminder_id_.clear();
            standby_ack_state_ = "INTERRUPTED";
        }
    });
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    Settings network_settings("wifi", true);
    const auto previous = network_settings.GetString("voice_proto");
    const bool saved_ws = !Settings("websocket").GetString("url").empty();
    const bool saved_mqtt = !Settings("mqtt").GetString("endpoint").empty();
    if (ota_->HasMqttConfig()) {
        if (previous != "mqtt") {
            network_settings.SetString("voice_proto", "mqtt");
        }
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        if (previous != "ws") {
            network_settings.SetString("voice_proto", "ws");
        }
        protocol_ = std::make_unique<WebsocketProtocol>(ota_->GetCheckedUrl());
    } else if (saved_ws && (previous != "mqtt" || !saved_mqtt)) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this, protocol_generation]() {
        if (protocol_generation_ == protocol_generation)
            DismissAlert();
    });

    protocol_->OnNetworkError([this, protocol_generation](const std::string& message) {
        if (protocol_generation_ != protocol_generation)
            return;
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol_->OnIncomingAudio([this,
                                protocol_generation](std::unique_ptr<AudioStreamPacket> packet) {
        if (protocol_generation_ != protocol_generation)
            return;
        // START and binary packets share the transport's receive order. UI
        // transitions are deferred and cannot decide whether the first
        // prebuffer packets belong to this already-started playback.
        const uint32_t playback_generation = audio_service_.GetPlaybackStatus().generation;
        if (receiving_tts_ && !aborted_) {
            {
                std::lock_guard<std::mutex> lock(learning_audio_mutex_);
                if (incoming_learning_audio_id_ != 0) {
                    const uint32_t duration =
                        packet->frame_duration >= 5 && packet->frame_duration <= 120
                            ? packet->frame_duration
                            : OPUS_FRAME_DURATION_MS;
                    incoming_learning_audio_ms_ += duration;
                    packet->playback_id = incoming_learning_audio_id_;
                    packet->media_position_ms = incoming_learning_audio_ms_;
                }
            }
            packet->remote_tts = true;
            const uint32_t playback_id = packet->playback_id;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            const unsigned duration = packet->frame_duration;
            auto& flow = S31PlaybackFlow::Get();
            if (!flow.Receive(playback_generation, duration, uint32_t(esp_timer_get_time() / 1000),
                              packet->capture_sequence))
                return;
            const uint32_t frame = packet->capture_sequence;
#endif
            if (!audio_service_.PushPacketToDecodeQueue(std::move(packet), false, playback_generation)) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                flow.Drop(playback_generation, frame, duration);
#endif
                if (playback_id != 0) MarkReadingAudioFailed(playback_id);
            }
        }
    });

    protocol_->OnAudioChannelOpened([this, codec, &board, protocol_generation]() {
        if (protocol_generation_ != protocol_generation)
            return;
        audio_service_.ConfigureCaptureFrames(protocol_->UsesShortFrames());
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });

    protocol_->OnAudioChannelClosed([this, protocol_generation]() {
        Schedule([this, protocol_generation]() {
            if (protocol_generation_ != protocol_generation)
                return;
            // A queued close from an older connection can run after the
            // synchronous opening of its replacement has already completed.
            if (protocol_ && protocol_->IsAudioChannelOpened()) {
                return;
            }
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (pending_profile_wake.token || voice_standby.resuming) return;
            if (voice_standby.stop_received_us && audio_stop_fence_.Current(voice_standby.fence))
                return;  // Finish the already admitted local playback before entering standby.
#endif
            receiving_tts_ = false;
            aborted_ = true;
            audio_stop_fence_.Reset();
            audio_service_.CancelColdWake();
            audio_service_.ResetDecoder();
            EndStandbyReminder(false, false);
            {
                std::lock_guard<std::mutex> lock(learning_audio_mutex_);
                incoming_learning_audio_id_ = 0;
                incoming_learning_audio_ms_ = 0;
                reading_first_id_ = reading_last_id_ = reading_finish_id_ = 0;
            }
            auto& board = Board::GetInstance();
            if (auto* camera = board.GetCamera())
                camera->StopPreview();
            board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            auto display = board.GetDisplay();
            display->SetChatMessage("system", "");
            display->StopLearningAudio();
            SetDeviceState(kDeviceStateIdle);
        });
    });

    protocol_->OnIncomingJson([this, display, protocol_generation](const cJSON* root) {
        if (protocol_generation_ != protocol_generation)
            return;
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON message has no type");
            return;
        }
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (strcmp(type->valuestring, "companion_step") == 0) {
            const auto session=s31_plan::Field(root,"session_id"), event=s31_plan::Field(root,"event");
            const auto id=s31_plan::Field(root,"planId");
            const int version=s31_plan::Integer(root,"version",1,INT32_MAX,0);
            const int index=s31_plan::Integer(root,"index",-1,3,-2);
            Schedule([this,protocol_generation,session,event,id,version,index] {
                if (!protocol_ || protocol_generation!=protocol_generation_ || protocol_->session_id()!=session ||
                        !s31_plan::HexId(event)) return;
                const auto line=s31_plan::ReadLine(id,version,index,event);
                s31_plan::Json reply(cJSON_CreateObject(),cJSON_Delete);
                cJSON_AddStringToObject(reply.get(),"jsonrpc","2.0");
                cJSON_AddStringToObject(reply.get(),"method","notifications/companion/step");
                auto* args=cJSON_AddObjectToObject(reply.get(),"params");
                cJSON_AddStringToObject(args,"event",event.c_str());
                cJSON_AddStringToObject(args,"line",line.c_str());
                std::unique_ptr<char,decltype(&cJSON_free)> message(cJSON_PrintUnformatted(reply.get()),cJSON_free);
                if (message) protocol_->SendMcpMessage(message.get());
                ESP_LOGI(TAG,"S31_COMPANION_STEP version=%d index=%d accepted=%d",version,index,!line.empty());
            });
            return;
        }
#endif
        if (strcmp(type->valuestring, "audio_gap") == 0) {
            auto gap = cJSON_GetObjectItem(root, "gap_id");
            auto session = cJSON_GetObjectItem(root, "session_id");
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsNumber(gap) || !std::isfinite(gap->valuedouble) || gap->valuedouble < 1 ||
                gap->valuedouble > UINT32_MAX ||
                gap->valuedouble != static_cast<uint32_t>(gap->valuedouble) ||
                !cJSON_IsString(session) || !cJSON_IsString(state) ||
                strcmp(state->valuestring, "accepted") != 0) {
                return;
            }
            Schedule([this, id = static_cast<uint32_t>(gap->valuedouble),
                      session = std::string(session->valuestring)]() {
                if (protocol_ && protocol_->session_id() == session) {
                    protocol_->AcceptAudioGap(id);
                    xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
                }
            });
        } else if (strcmp(type->valuestring, "standby_reminder") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            auto id = cJSON_GetObjectItem(root, "id");
            if (cJSON_IsString(state) && strcmp(state->valuestring, "rejected") == 0 &&
                cJSON_IsString(id)) {
                Schedule([this, reminder = std::string(id->valuestring)] {
                    if (standby_reminder_id_ == reminder)
                        EndStandbyReminder(false, true);
                });
            }
        } else if (strcmp(type->valuestring, "notify") == 0) {
            auto audio_url = cJSON_GetObjectItem(root, "audio_url");
            if (!cJSON_IsString(audio_url) || audio_url->valuestring[0] == '\0') {
                ESP_LOGW(TAG, "Notify message requires audio_url");
                return;
            }

            std::vector<NotifySubtitle> subtitles;
            auto subtitles_json = cJSON_GetObjectItem(root, "subtitles");
            if (subtitles_json != nullptr && !cJSON_IsArray(subtitles_json)) {
                ESP_LOGW(TAG, "Notify subtitles must be an array");
                return;
            }
            if (cJSON_IsArray(subtitles_json)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach (item, subtitles_json) {
                    auto start_ms = cJSON_GetObjectItem(item, "start_ms");
                    auto text = cJSON_GetObjectItem(item, "text");
                    if (!cJSON_IsNumber(start_ms) || start_ms->valuedouble < 0 ||
                        start_ms->valuedouble > std::numeric_limits<uint32_t>::max() ||
                        !cJSON_IsString(text)) {
                        ESP_LOGW(TAG, "Ignoring invalid notify subtitle");
                        continue;
                    }
                    subtitles.push_back({.start_ms = static_cast<uint32_t>(start_ms->valuedouble),
                                         .text = text->valuestring});
                }
            }

            Schedule([this, url = std::string(audio_url->valuestring),
                      subtitles = std::move(subtitles)]() mutable {
                StartNotification(std::move(url), std::move(subtitles));
            });
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        } else if (strcmp(type->valuestring, "s31_stream_wake") == 0) {
            const char* session = cJSON_GetStringValue(cJSON_GetObjectItem(root, "session_id"));
            const char* sentence = cJSON_GetStringValue(cJSON_GetObjectItem(root, "sentence_id"));
            const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(root, "name"));
            const char* revision = cJSON_GetStringValue(cJSON_GetObjectItem(root, "wake_revision"));
            const double sample = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "capture_sample"));
            const auto* matched_field = cJSON_GetObjectItem(root, "matched_sample");
            const double matched = matched_field ? cJSON_GetNumberValue(matched_field) : sample;
            const auto* parent_field = cJSON_GetObjectItem(root, "parent_ticket");
            const double parent = parent_field ? cJSON_GetNumberValue(parent_field) : 0;
            if (!std::isfinite(parent) || parent < 0 || parent > UINT32_MAX || parent != uint32_t(parent)) return;
            if (!session || !sentence || !name || !revision || strnlen(session, 129) > 128 ||
                (parent ? *sentence != 0 : *sentence ? strnlen(sentence, 33) != 32 : !matched_field) ||
                strnlen(revision, 33) != 32 || strnlen(name, 25) > 24 ||
                !std::isfinite(matched) || matched < 0 || matched > UINT32_MAX || matched != uint32_t(matched) ||
                !std::isfinite(sample) || sample < 0 || sample > UINT32_MAX || sample != uint32_t(sample)) return;
            Schedule([this, protocol_generation, session = std::string(session), sentence = std::string(sentence),
                      name = std::string(name), revision = std::string(revision), sample = uint32_t(sample),
                      matched = uint32_t(matched), parent = uint32_t(parent)]() {
                if (protocol_generation_ != protocol_generation || !protocol_ || !protocol_->SupportsWakeFlow() ||
                    protocol_->session_id() != session || !active_wake_identity.Valid() ||
                    name != active_wake_identity.name || revision != active_wake_identity.revision) return;
                const bool listening = sentence.empty() && !parent;
                if (listening && (GetDeviceState() != kDeviceStateListening || pending_listening_wake.ticket ||
                                  audio_service_.WakeGreetingInProgress())) return;
                if (audio_service_.HandleStreamWake(session, sentence, sample, parent, matched)) {
                    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
                    if (listening) {
                        S31WakeInput::Get().Log("peer_listening_wake");
                        BeginListeningWakeGreeting();
                    }
                }
            });
        } else if (strcmp(type->valuestring, "s31_speech_end") == 0) {
            const auto* scope = cJSON_GetStringValue(cJSON_GetObjectItem(root, "session_id"));
            const auto sample = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "speech_end"));
            if (scope && protocol_->session_id() == scope && protocol_->UsesShortFrames() &&
                sample >= 0 && sample <= UINT32_MAX && uint32_t(sample) == sample)
                audio_service_.RememberSpeechEnd(uint32_t(sample));
        } else if (strcmp(type->valuestring, "s31_question_cue") == 0) {
            const auto* scope = cJSON_GetStringValue(cJSON_GetObjectItem(root, "session_id"));
            const auto origin = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "speech_end"));
            const auto* target_item = cJSON_GetObjectItemCaseSensitive(root, "expected_audio_ms");
            const auto target = cJSON_GetNumberValue(target_item);
            const auto* revision_item = cJSON_GetObjectItemCaseSensitive(root, "cue_revision");
            const auto revision = cJSON_GetNumberValue(revision_item);
            const auto fit_item = cJSON_GetObjectItemCaseSensitive(root, "fit_audio_ms");
            const auto fit = cJSON_GetNumberValue(fit_item);
            std::string sentence;
            if (scope && protocol_->session_id() == scope && protocol_->UsesShortFrames() &&
                AudioControlId(root, "sentence_id", sentence, true) &&
                (!target_item || (target >= 1700 && target <= 7600 && uint32_t(target) == target)) &&
                (!revision_item || (target_item && revision >= 1 && revision <= 65535 && uint32_t(revision) == revision)) &&
                (!fit_item || (fit >= 0 && fit <= 6000 && uint32_t(fit) == fit)) &&
                origin >= 0 && origin <= UINT32_MAX && uint32_t(origin) == origin &&
                GetDeviceState() == kDeviceStateListening && !receiving_tts_ &&
                audio_service_.PlayQuestionCue(static_cast<uint32_t>(origin), sentence, target_item ? uint32_t(target) : 0,
                                               revision_item ? uint32_t(revision) : 0, fit_item ? uint32_t(fit) : 0)) {
                Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
                xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
            }
        } else if (strcmp(type->valuestring, "s31_question_cue_cancel") == 0) {
            const auto* scope = cJSON_GetStringValue(cJSON_GetObjectItem(root, "session_id"));
            std::string sentence;
            if (scope && protocol_->session_id() == scope && AudioControlId(root, "sentence_id", sentence, true))
                audio_service_.CancelQuestionCue(sentence);
        } else if (strcmp(type->valuestring, "s31_owner_pause") == 0) {
            const auto* scope = cJSON_GetStringValue(cJSON_GetObjectItem(root, "session_id"));
            const auto* action = cJSON_GetStringValue(cJSON_GetObjectItem(root, "action"));
            const double value = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "ticket"));
            if (protocol_->SupportsOwnerPause() && scope && protocol_->session_id() == scope &&
                action && value >= 1 && value <= UINT32_MAX && uint32_t(value) == value &&
                (strcmp(action, "resume") == 0 || strcmp(action, "accept") == 0))
                audio_service_.ResolveOwnerPause(uint32_t(value), strcmp(action, "accept") == 0);
#endif
        } else if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsString(state)) {
                return;
            }
            std::string sentence_id;
            if (!AudioControlId(root, "sentence_id", sentence_id))
                return;
            if (strcmp(state->valuestring, "start") == 0) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                const bool handoff_peer = S31GreetingHandoff::peer.load() && protocol_->SupportsWakeFlow();
                const auto* wake_ticket = cJSON_GetObjectItemCaseSensitive(root, "wake_ticket");
                const auto wake_kind = ProfileField(root, "wake_kind");
                const bool scoped = handoff_peer && wake_ticket && !wake_kind.empty();
                if (handoff_peer && S31GreetingHandoff::binding_wake.load())
                    return;
                if (scoped && (!cJSON_IsNumber(wake_ticket) || wake_ticket->valuedouble < 1 ||
                    wake_ticket->valuedouble > UINT32_MAX ||
                    uint32_t(wake_ticket->valuedouble) != wake_ticket->valuedouble ||
                    !protocol_->MatchesListeningWindow(wake_kind, uint32_t(wake_ticket->valuedouble))))
                    return;
                if (listening_wake_active.load() && !scoped)
                    return;
#endif
                uint64_t control_generation = 0;
                if (!audio_stop_fence_.Begin(sentence_id, control_generation))
                    return;
                receiving_tts_ = false;
                aborted_ = false;
                // Reset before the receive callback can admit any new audio.
                // Resetting later in the UI state event discards prebuffered
                // packets that have already arrived on the wire.
                audio_service_.ResetDecoder(sentence_id);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                S31GreetingHandoff::admitted_start.store(scoped);
#endif
                audio_service_.BeginRemoteSpeech(protocol_->session_id(), sentence_id);
                const auto playback_generation = audio_service_.GetPlaybackStatus().generation;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                auto& flow = S31PlaybackFlow::Get();
                if (cJSON_IsTrue(cJSON_GetObjectItem(root, "s31_playback_flow")) &&
                        !sentence_id.empty() && protocol_->SupportsWakeFlow()) {
                    flow.Begin(protocol_->session_id(), sentence_id, playback_generation,
                               cJSON_IsTrue(cJSON_GetObjectItem(root, "s31_playback_flow_v2")));
                }
#endif
                ESP_LOGI(TAG, "PLAYBACK_START sentence=%s generation=%lu at_us=%lld", sentence_id.c_str(),
                         static_cast<unsigned long>(playback_generation),
                         static_cast<long long>(esp_timer_get_time()));
                receiving_tts_ = true;
                {
                    std::lock_guard<std::mutex> lock(learning_audio_mutex_);
                    reading_first_id_ = reading_last_id_ = reading_finish_id_ = 0;
                    reading_audio_failed_ = false;
                }
                Schedule([this, control_generation]() {
                    if (aborted_ || !audio_stop_fence_.Current(control_generation))
                        return;
                    if (!standby_reminder_id_.empty())
                        standby_reminder_started_ = true;
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                auto reason = cJSON_GetObjectItem(root, "reason");
                const bool interrupted =
                    cJSON_IsString(reason) && strcmp(reason->valuestring, "interrupted") == 0;
                const auto* stop_id_item = cJSON_GetObjectItem(root, "stop_id");
                if (interrupted && stop_id_item != nullptr) {
                    std::string stop_id;
                    if (!AudioControlId(root, "stop_id", stop_id, true) || sentence_id.empty())
                        return;
                    const auto* session = cJSON_GetObjectItem(root, "session_id");
                    const auto* resume = cJSON_GetObjectItem(root, "resume_listening");
                    const bool valid_request = cJSON_IsString(session) && session->valuestring &&
                                               strnlen(session->valuestring, 129) <= 128 &&
                                               (resume == nullptr || cJSON_IsBool(resume));
                    const auto stopped =
                        valid_request
                            ? audio_stop_fence_.Request(protocol_->session_id(),
                                                        session->valuestring, sentence_id, stop_id)
                            : AudioStopFence::Stop{};
                    if (!stopped.accepted) {
                        Schedule([this, protocol_generation, stop_id, sentence_id]() {
                            if (protocol_generation_ != protocol_generation || !protocol_)
                                return;
                            const auto status = audio_service_.GetPlaybackStatus();
                            protocol_->SendAudioStopAck(
                                "unconfirmed", stop_id, sentence_id, status.generation, false,
                                status.decode_in_flight, status.output_in_flight, status.audio_idle,
                                false, "STALE_OR_INVALID_TARGET");
                        });
                        return;
                    }
                    receiving_tts_ = false;
                    aborted_ = true;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                    S31PlaybackFlow::Get().End(sentence_id);
#endif
                    if (!stopped.duplicate)
                        audio_service_.ResetDecoder();
                    const bool resume_listening = resume == nullptr || cJSON_IsTrue(resume);
                    const int64_t received_us = esp_timer_get_time();
                    Schedule([this, display, protocol_generation, stopped, stop_id, sentence_id,
                              resume_listening, received_us]() {
                        if (protocol_generation_ != protocol_generation || !protocol_)
                            return;
                        if (pending_audio_stop_.active &&
                            pending_audio_stop_.stop_id == stop_id &&
                            pending_audio_stop_.sentence_id == sentence_id)
                            return;  // The original command owns its bounded timer.
                        if (pending_audio_stop_.active)
                            SendAudioStopAck("unconfirmed", "SUPERSEDED");
                        pending_audio_stop_ = {true,        resume_listening,   stop_id,
                                               sentence_id, stopped.generation, protocol_generation,
                                               received_us};
                        SendAudioStopAck("stop_received", "RECEIVED");
                        if (!audio_stop_fence_.Current(stopped.generation)) {
                            SendAudioStopAck("unconfirmed", "SUPERSEDED");
                            pending_audio_stop_.active = false;
                            return;
                        }
                        SendAudioStopAck("queues_cleared", "SOFTWARE_QUEUES_CLEARED");
                        display->StopLearningAudio();
                        if (GetDeviceState() == kDeviceStateSpeaking ||
                            GetDeviceState() == kDeviceStateListening ||
                            GetDeviceState() == kDeviceStateConnecting ||
                            GetDeviceState() == kDeviceStateIdle) {
                            SetDeviceState(resume_listening ? kDeviceStateListening
                                                            : kDeviceStateIdle);
                        }
                        if (audio_stop_ack_timer_ == nullptr) {
                            esp_timer_create_args_t timer = {};
                            timer.callback = [](void* arg) {
                                auto* app = static_cast<Application*>(arg);
                                xEventGroupSetBits(app->event_group_, MAIN_EVENT_AUDIO_STOP_CHECK);
                            };
                            timer.arg = this;
                            timer.name = "audio_stop_ack";
                            if (esp_timer_create(&timer, &audio_stop_ack_timer_) != ESP_OK) {
                                SendAudioStopAck("unconfirmed", "TIMER_UNAVAILABLE");
                                pending_audio_stop_.active = false;
                                return;
                            }
                        }
                        esp_timer_stop(audio_stop_ack_timer_);
                        if (esp_timer_start_periodic(audio_stop_ack_timer_, 16000) != ESP_OK) {
                            SendAudioStopAck("unconfirmed", "TIMER_UNAVAILABLE");
                            pending_audio_stop_.active = false;
                            return;
                        }
                        CheckAudioStopAck();
                    });
                    return;
                }
                // Legacy STOP remains supported. An identified old turn can
                // never stop a replacement even without the ACK extension.
                if (!audio_stop_fence_.Matches(sentence_id))
                    return;
                receiving_tts_ = false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                S31PlaybackFlow::Get().End(sentence_id);
                if (!interrupted) audio_service_.FinishRemoteSpeech(sentence_id);
#endif
                uint32_t playback_id, position_ms;
                {
                    std::lock_guard<std::mutex> lock(learning_audio_mutex_);
                    playback_id = incoming_learning_audio_id_;
                    position_ms = incoming_learning_audio_ms_;
                    incoming_learning_audio_id_ = 0;
                    incoming_learning_audio_ms_ = 0;
                }
                if (interrupted)
                    audio_stop_fence_.Cancel();
                const uint64_t control_generation = audio_stop_fence_.generation();
                if (interrupted) {
                    aborted_ = true;
                    audio_service_.ResetDecoder();
                    Schedule([this, display, control_generation]() {
                        if (!audio_stop_fence_.Current(control_generation))
                            return;
                        display->StopLearningAudio();
                    });
                } else if (playback_id && position_ms) {
                    {
                        std::lock_guard<std::mutex> lock(learning_audio_mutex_);
                        if (reading_last_id_ == playback_id) {
                            reading_finish_id_ = playback_id;
                            reading_finish_ms_ = position_ms;
                        }
                    }
                    xEventGroupSetBits(event_group_, MAIN_EVENT_LEARNING_AUDIO_PROGRESS);
                }
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                const auto* standby_session = cJSON_GetStringValue(cJSON_GetObjectItem(root, "session_id"));
                if (!interrupted && !sentence_id.empty() && standby_session &&
                    protocol_->session_id() == standby_session &&
                    cJSON_IsTrue(cJSON_GetObjectItem(root, "s31_voice_standby"))) {
                    const bool retain_channel = cJSON_IsTrue(cJSON_GetObjectItem(root, "s31_voice_standby_keep"));
                    Schedule([this, control_generation, protocol_generation, retain_channel]() {
                        if (protocol_generation_ != protocol_generation || aborted_ ||
                            !audio_stop_fence_.Current(control_generation) ||
                            GetDeviceState() != kDeviceStateSpeaking ||
                            voice_standby.stop_received_us || voice_standby.off_at_us)
                            return;
                        voice_standby.stop_received_us = esp_timer_get_time();
                        voice_standby.fence = control_generation;
                        voice_standby.retain_channel = retain_channel;
                        ESP_LOGW(TAG, "S31_VOICE_STANDBY_WAIT_PLAYBACK");
                    });
                    return;
                }
#endif
                Schedule([this, control_generation]() {
                    if (!audio_stop_fence_.Current(control_generation))
                        return;
                    if (!standby_reminder_id_.empty()) {
                        standby_reminder_done_ = true;
                        return;
                    }
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                if (!audio_stop_fence_.Matches(sentence_id))
                    return;
                const auto* end = cJSON_GetObjectItemCaseSensitive(root, "speech_end_sample");
                if (protocol_->UsesShortFrames() && cJSON_IsNumber(end) && end->valuedouble >= 0 &&
                    end->valuedouble <= 4294967295.0 && end->valuedouble == static_cast<uint32_t>(end->valuedouble)) {
                    const auto capture_us = audio_service_.TakeSpeechEnd(static_cast<uint32_t>(end->valuedouble));
                    audio_service_.SetRemoteSpeechEnd(sentence_id, capture_us);
                    if (capture_us > 0)
                        ESP_LOGI(TAG, "FORMAL_VAD_END generation=%lu capture_us=%lld",
                                 static_cast<unsigned long>(audio_service_.GetPlaybackStatus().generation),
                                 static_cast<long long>(capture_us));
                }
                LearningAudioCue cue;
                const bool learning =
                    LearningAudioCue::ParseReading(
                        cJSON_GetObjectItemCaseSensitive(root, "readingPage"), cue) ||
                    LearningAudioCue::Parse(cJSON_GetObjectItemCaseSensitive(root, "education"),
                                            cue);
                uint32_t playback_id = 0;
                bool previous_learning;
                {
                    std::lock_guard<std::mutex> lock(learning_audio_mutex_);
                    previous_learning = incoming_learning_audio_id_ != 0;
                    if (learning) {
                        learning_audio_counter_ = (learning_audio_counter_ + 1) & 0x7fffffffu;
                        if (learning_audio_counter_ == 0)
                            ++learning_audio_counter_;
                        playback_id = learning_audio_counter_ | 0x80000000u;
                    }
                    incoming_learning_audio_id_ = playback_id;
                    incoming_learning_audio_ms_ = 0;
                    if (learning && cue.reading_page >= 0) {
                        if (reading_first_id_ == 0) {
                            reading_first_id_ = playback_id;
                        }
                        reading_last_id_ = playback_id;
                    }
                }
                if (learning) {
                    Schedule([display, playback_id, cue = std::move(cue)]() {
                        display->SetLearningAudioCue(playback_id, cue);
                    });
                } else if (previous_learning) {
                    Schedule([display]() { display->StopLearningAudio(); });
                }
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::vector<TextGlyph> glyphs;
                    uint8_t bpp = 0;
                    if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                        glyphs.clear();
                    }
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([display, message = std::string(text->valuestring),
                              glyphs = std::move(glyphs), bpp]() {
                        display->AddTextGlyphs(glyphs, bpp);
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
            }
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        } else if (strcmp(type->valuestring, "s31_listen_window") == 0) {
            std::string session;
            const auto* ticket = cJSON_GetObjectItemCaseSensitive(root, "ticket");
            const auto kind = ProfileField(root, "wake_kind");
            const auto state = ProfileField(root, "state");
            if (!AudioSessionId(root, protocol_->session_id(), session) ||
                (kind != "idle" && kind != "listening" && kind != "interrupt") ||
                (state != "idle" && state != "repeat" && state != "repeat_audio") ||
                !cJSON_IsNumber(ticket) || ticket->valuedouble < 1 || ticket->valuedouble > 4294967295.0 ||
                ticket->valuedouble != static_cast<uint32_t>(ticket->valuedouble))
                return;
            Schedule([this, display, protocol_generation, session = std::move(session), kind, state,
                      wake = static_cast<uint32_t>(ticket->valuedouble)] {
                if (protocol_generation_ != protocol_generation || !protocol_ ||
                    !protocol_->IsAudioChannelOpened() || protocol_->session_id() != session)
                    return;
                const auto ack = [this, &kind, wake](const char* result) {
                    protocol_->SendListeningWindowAck(kind, wake, result);
                    ESP_LOGI(TAG, "S31_LISTEN_WINDOW ticket=%lu result=%s", static_cast<unsigned long>(wake), result);
                };
                if (!protocol_->MatchesListeningWindow(kind, wake)) {
                    ack("stale");
                    return;
                }
                const auto current = GetDeviceState();
                if (state == "idle") {
                    if (receiving_tts_ || current == kDeviceStateSpeaking)
                        return;
                    if (current == kDeviceStateListening) {
                        listen_idle_receipt = {session, kind, wake};
                        SetDeviceState(kDeviceStateIdle);
                    } else if (current == kDeviceStateIdle) {
                        listen_idle_receipt = {session, kind, wake};
                        if (!(xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
                            if (audio_service_.IsWakeWordRunning())
                                ConfirmListenIdle(protocol_.get(), true);
                            else
                                xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
                        }
                    }
                    return;
                }
                if (current != kDeviceStateListening || receiving_tts_)
                    return;
                const bool same_notice = repeat_notice.ticket == wake && repeat_notice.kind == kind &&
                                         repeat_notice.session == session;
                if (state == "repeat" && !same_notice) {
                    repeat_notice = {session, kind, wake, false};
                    if (static_cast<S31LearningDisplay*>(display)->VoiceRetryNotice())
                        ack("repeat_shown");
                } else if (state == "repeat_audio" && same_notice && !repeat_notice.queued &&
                           !audio_service_.IsVoiceDetected() && audio_service_.IsPlaybackIdle()) {
                    repeat_notice.queued = true;
                    audio_service_.PlaySound(std::string_view(kRepeatAudio, sizeof(kRepeatAudio) - 1));
                    ack("repeat_queued");
                }
            });
        } else if (strcmp(type->valuestring, "dialogue_ui") == 0) {
            std::string session;
            const auto* turn = cJSON_GetObjectItem(root, "turn");
            const auto* active = cJSON_GetObjectItem(root, "recognizing");
            if (!AudioSessionId(root, protocol_->session_id(), session) ||
                !cJSON_IsNumber(turn) || turn->valueint < 1 || turn->valueint != turn->valuedouble ||
                !cJSON_IsBool(active))
                return;
            Schedule([this, display, protocol_generation, session = std::move(session),
                      turn_id = static_cast<uint32_t>(turn->valueint), recognizing = cJSON_IsTrue(active)]() {
                if (protocol_generation_ == protocol_generation && protocol_ &&
                    protocol_->IsAudioChannelOpened() && protocol_->session_id() == session)
                    static_cast<S31LearningDisplay*>(display)->VoiceRecognition(turn_id, recognizing);
            });
#endif
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                std::vector<TextGlyph> glyphs;
                uint8_t bpp = 0;
                if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                    glyphs.clear();
                }
                ESP_LOGI(TAG, ">> %s", text->valuestring);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                std::string sentence, session;
                const bool reply = cJSON_GetObjectItem(root, "reply_sentence_id") != nullptr;
                if ((reply || cJSON_GetObjectItem(root, "caption_sentence_id")) &&
                    (!AudioControlId(root, reply ? "reply_sentence_id" : "caption_sentence_id", sentence, true) ||
                     !AudioSessionId(root, protocol_->session_id(), session)))
                    return;
                Schedule([this, display, protocol_generation, session = std::move(session),
                          sentence = std::move(sentence), reply, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp]() {
                    if (!sentence.empty() &&
                        (protocol_generation_ != protocol_generation || !protocol_ ||
                         !protocol_->IsAudioChannelOpened() || protocol_->session_id() != session))
                        return;
                    display->AddTextGlyphs(glyphs, bpp);
                    auto* screen = static_cast<S31LearningDisplay*>(display);
                    if (reply)
                        screen->VoiceReplyNotice(message.c_str(), sentence);
                    else if (!sentence.empty())
                        screen->VoiceCaption(message.c_str(), sentence.c_str());
                    else
                        display->SetChatMessage("user", message.c_str());
                });
#else
                Schedule([display, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp]() {
                    display->AddTextGlyphs(glyphs, bpp);
                    display->SetChatMessage("user", message.c_str());
                });
#endif
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGD(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() { Reboot(); });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring,
                      Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            CJsonStringUniquePtr root_json(cJSON_PrintUnformatted(root));
            ESP_LOGI(TAG, "Received custom message: %s", root_json ? root_json.get() : "");
            if (cJSON_IsObject(payload)) {
                CJsonStringUniquePtr payload_json(cJSON_PrintUnformatted(payload));
                if (payload_json) {
                    Schedule([this, display, payload_str = std::string(payload_json.get())]() {
                        display->SetChatMessage("system", payload_str.c_str());
                    });
                }
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });

    protocol_->Start();
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING); }

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }
    if (!network_available_) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error)
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    if (!standby_reminder_id_.empty() && GetDeviceState() != kDeviceStateConnecting) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        EndStandbyReminder(false, false);
    }
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() { ContinueOpenAudioChannel(kListeningModeManualStop); });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    bool profile_wake = false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    const bool configured_wake = active_wake_identity.Valid() && wake_word == active_wake_identity.name;
    if (configured_wake && (!audio_service_.AcceptLocalWake() || audio_service_.SuppressPeerWakeDuplicate())) {
        S31WakeInput::Get().Log("duplicate");
        audio_service_.EnableWakeWordDetection(true);
        return;
    }
    if (configured_wake) {
        if (voice_standby.stop_received_us || voice_standby.off_at_us) {
            const bool resuming = voice_standby.off_at_us && state == kDeviceStateIdle &&
                protocol_ && network_available_;
            voice_standby = {};
            voice_standby.resuming = resuming;
            ESP_LOGW(TAG, "S31_VOICE_STANDBY_CANCEL reason=wake");
        }
        S31WakeInput::Get().Dispatched();
        S31WakeInput::Get().Log("matched");
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    }
    if (configured_wake && (!protocol_ || !network_available_ ||
        state == kDeviceStateActivating || state == kDeviceStateWifiConfiguring)) {
        if (!audio_service_.IsOpeningWakeRepeat()) {
            if (state == kDeviceStateNotifying) {
                StopNotification();
            } else if (state == kDeviceStateSpeaking) {
                receiving_tts_ = false;
                aborted_ = true;
                audio_stop_fence_.Cancel();
                audio_service_.ResetDecoder();
                SetDeviceState(kDeviceStateIdle);
            }
            audio_service_.ArmWakeGreeting();
            audio_service_.PlayPendingWakeGreeting();
        }
        audio_service_.EnableWakeWordDetection(true);
        return;
    }
#endif
    if (!protocol_) return;
    if (!standby_reminder_id_.empty() && state != kDeviceStateConnecting) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        EndStandbyReminder(false, false);
        state = GetDeviceState();
    }
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (configured_wake && state == kDeviceStateConnecting) {
        if (audio_service_.IsOpeningWakeRepeat()) {
            audio_service_.EnableWakeWordDetection(true);
            return;
        }
        protocol_->CancelProfileWakeRequest();
        S31GreetingHandoff::binding_wake.store(true);
        audio_service_.ArmWakeGreeting();
        const uint32_t token = audio_service_.BeginColdWake();
        pending_profile_wake = {token, false, false, wake_word, active_wake_identity.revision};
        audio_service_.EnableVoiceProcessing(true, true);
        audio_service_.PlayPendingWakeGreeting();
        audio_service_.EnableWakeWordDetection(true);
        AdvanceProfileWake();
        return;
    }
    if (configured_wake && (state == kDeviceStateListening || state == kDeviceStateSpeaking) &&
        !protocol_->IsAudioChannelOpened()) {
        audio_service_.ResetDecoder();
        SetDeviceState(kDeviceStateIdle);
        BeginWakeWordInvoke(wake_word, true);
        return;
    }
    if (configured_wake && !protocol_->SupportsOwnerPause())
        audio_service_.CancelQuestionCue();
    if (configured_wake && (state == kDeviceStateIdle || state == kDeviceStateNotifying)) {
        profile_wake = true;
        ESP_LOGW(TAG, "S31_WAKE_PROFILE_DETECTED revision=%s", active_wake_identity.revision.c_str());
    }
    if (protocol_->SupportsOwnerPause() && active_wake_identity.Valid() &&
        (state == kDeviceStateSpeaking || state == kDeviceStateListening)) {
        const bool configured = wake_word == active_wake_identity.name;
        const bool speaking = state == kDeviceStateSpeaking;
        const bool handled = configured && audio_service_.HandleOwnerWakeDuringPlayback(speaking);
        if (configured) audio_service_.CancelQuestionCue();
        if (protocol_->SupportsWakeFlow() && configured) {
            ESP_LOGW(TAG, "S31_FLOW_WAKE state=%d playback=%d", int(state), int(handled));
        }
        if (configured && !handled && speaking && protocol_->SupportsWakeFlow() &&
            listening_mode_ == kListeningModeRealtime && protocol_->IsAudioChannelOpened()) {
            // A TTS start/stop can race its UI transition. Establish the
            // local prompt and fence that turn even with no active PCM.
            BeginListeningWakeGreeting();
            return;
        }
        if (!configured || handled) {
            audio_service_.EnableWakeWordDetection(true);
            return;
        }
    }
    if (state == kDeviceStateListening && protocol_->SupportsListeningWakePrompt() &&
        listening_mode_ == kListeningModeRealtime && active_wake_identity.Valid()) {
        if (configured_wake && (protocol_->SupportsWakeFlow() || audio_service_.OwnerWakeReady())) {
            BeginListeningWakeGreeting();
            return;
        }
        if (!configured_wake) {
            ConfigureWakeWordForListening();
            return;
        }
    }
    if (configured_wake && (state == kDeviceStateSpeaking || state == kDeviceStateListening)) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        SetDeviceState(kDeviceStateIdle);
        BeginWakeWordInvoke(wake_word, true);
        return;
    }
#endif
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (state == kDeviceStateIdle) {
        BeginWakeWordInvoke(wake_word, profile_wake);
    } else if (state == kDeviceStateNotifying) {
        StopNotification();
        BeginWakeWordInvoke(wake_word, profile_wake);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue())
            ;

        if (state == kDeviceStateListening) {
            protocol_->SendStartListening(GetDefaultListeningMode());
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            // Re-enable wake word detection as it was stopped by the detection itself
            audio_service_.EnableWakeWordDetection(true);
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word, bool profile_wake) {
    // Must run in the main task with the device in idle state
    if (!network_available_) {
        auto display = Board::GetInstance().GetDisplay();
        display->ShowNotification(Lang::Strings::SERVER_NOT_CONNECTED, 3000);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (profile_wake) {
            audio_service_.ArmWakeGreeting();
            audio_service_.PlayPendingWakeGreeting();
        } else
#endif
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
        audio_service_.EnableWakeWordDetection(true);
        return;
    }
    // The signed local profile activates listening with a text event. Its
    // pre-detection Opus cache is discarded by the server, and encoding it
    // here competes with the greeting and the real post-detection input.
    if (!profile_wake) audio_service_.EncodeWakeWord();

    // Always pass through the connecting state, even if the audio channel is
    // already opened. ContinueWakeWordInvoke() rejects any other state, so
    // skipping this transition would silently drop the wake word invocation.
    if (!SetDeviceState(kDeviceStateConnecting)) {
        // Wake word detection was stopped by the detection itself; restore it
        // so the device does not become unresponsive to wake words.
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (profile_wake) {
        S31GreetingHandoff::binding_wake.store(true);
        audio_service_.ArmWakeGreeting();
    }
#endif
    if (profile_wake || !protocol_->IsAudioChannelOpened()) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        // Capture post-wake speech locally while the synchronous socket open runs.
        // No encoder or transport queue sees these samples before listen.start.
        const uint32_t token = audio_service_.BeginColdWake();
        audio_service_.EnableVoiceProcessing(true, true);
        if (profile_wake) {
            audio_service_.PlayPendingWakeGreeting();
            audio_service_.EnableWakeWordDetection(true);
        }
        Schedule([this, wake_word, token, profile_wake]() {
            if (audio_service_.PendingColdWake() == token)
                ContinueWakeWordInvoke(wake_word, profile_wake);
        });
        return;
#endif
        // Schedule to let the state change be processed first (UI update),
        // then continue with OpenAudioChannel which may block for ~1 second
        Schedule([this, wake_word, profile_wake]() { ContinueWakeWordInvoke(wake_word, profile_wake); });
        return;
    }
    // Channel already opened, continue directly
    ContinueWakeWordInvoke(wake_word, profile_wake);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word, bool profile_wake) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }
    if (!network_available_
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        && !(profile_wake && voice_standby.resuming)
#endif
    ) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (profile_wake) {
        const auto token = audio_service_.PendingColdWake();
        if (token && audio_service_.CanRetryProfileWake(token)) {
            pending_profile_wake = {token, false, false, wake_word, active_wake_identity.revision};
            AdvanceProfileWake();
        } else {
            audio_service_.CancelColdWake();
            SetDeviceState(kDeviceStateIdle);
        }
        return;
    }
#else
    (void)profile_wake;
#endif
    if (!protocol_->IsAudioChannelOpened() && !protocol_->OpenAudioChannel()) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket())
        protocol_->SendAudio(std::move(packet));
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
void Application::AdvanceProfileWake() {
    using Admission = Protocol::WakeAdmission;
    auto& wake = pending_profile_wake;
    if (!wake.token) return;
    const auto token = wake.token;
    const auto cancel = [&](const char* reason) {
        wake = {};
        voice_standby.resuming = false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        S31GreetingHandoff::binding_wake.store(false);
#endif
        if (protocol_) protocol_->CancelProfileWakeRequest();
        audio_service_.CancelColdWake();
        ESP_LOGW(TAG, "S31_WAKE_NOT_ADMITTED ticket=%lu cause=%s", static_cast<unsigned long>(token), reason);
        if (GetDeviceState() == kDeviceStateConnecting) {
            if (protocol_) protocol_->CloseAudioChannel(false);
            SetDeviceState(kDeviceStateIdle);
        }
    };
    const auto current = [&] {
        return protocol_ && network_available_ && GetDeviceState() == kDeviceStateConnecting &&
            active_wake_identity.revision == wake.revision && audio_service_.CanRetryProfileWake(token);
    };
    if (voice_standby.resuming && !network_available_ && audio_service_.WakeGreetingInProgress())
        return;
    if (!current()) {
        cancel("no_current_capture");
        return;
    }
    const auto send = [&] {
        bool transport_lost = false;
        const bool reuse_channel = protocol_->IsAudioChannelOpened();
        if (!reuse_channel) {
            if (voice_standby.resuming && audio_service_.WakeGreetingInProgress())
                return Admission::Pending;
            if (!protocol_->OpenPendingWakeChannel(transport_lost))
                return transport_lost ? Admission::Disconnected : Admission::Failed;
        }
        if (!current()) return Admission::Failed;
        if (voice_standby.resuming)
            ESP_LOGW(TAG, "S31_VOICE_STANDBY_RESUME reused=%d", int(reuse_channel));
        wake.sent = true;
        return protocol_->SendProfileWakeRequest(wake.name, wake.revision, token);
    };
    auto admission = wake.sent ? protocol_->PollProfileWakeRequest(token) : send();
    if (admission == Admission::Disconnected && !wake.retried && current()) {
        wake.retried = true;
        wake.sent = false;
        // This branch cannot run after listen.start or after publishing mic frames.
        protocol_->CloseAudioChannel(false);
        ESP_LOGW(TAG, "S31_WAKE_RECONNECT_BEFORE_AUDIO ticket=%lu", static_cast<unsigned long>(token));
        admission = send();
    }
    if (admission == Admission::Pending) return;
    if (admission != Admission::Ready || !current()) {
        cancel("transport_or_receipt");
        return;
    }
    protocol_->CancelProfileWakeRequest();
    wake = {};
    voice_standby.resuming = false;
    profile_wake_reply_ticket = token;
    profile_wake_reply_session = protocol_->session_id();
    ESP_LOGW(TAG, "S31_WAKE_READY ticket=%lu", static_cast<unsigned long>(token));
    SetListeningMode(GetDefaultListeningMode());
}
#endif

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    // START admission happens on the receive task before its deferred UI event.
    // Do not let an older STOP's Idle/Listening event erase the new prebuffer.
    if ((new_state == kDeviceStateIdle || new_state == kDeviceStateListening) && receiving_tts_ &&
        !aborted_) {
        SetDeviceState(kDeviceStateSpeaking);
        return;
    }
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    S31WakeInput::Get().SetStandby(new_state == kDeviceStateIdle);
    if (voice_standby.off_at_us && new_state != kDeviceStateIdle) {
        voice_standby = {};
        ESP_LOGW(TAG, "S31_VOICE_STANDBY_CANCEL reason=state_change");
    }
    if (new_state == kDeviceStateIdle) {
        voice_standby.resuming = false;
        S31GreetingHandoff::binding_wake.store(false);
    }
#endif
    clock_ticks_ = 0;
    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            // Keep a just-raised network error visible. SetDeviceState(idle)
            // queues STATE_CHANGED after Alert(), and the idle handler would
            // otherwise wipe the status, emotion, and chat message.
            if (last_error_message_.empty()) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion(
                    "neutral");  // Then set emotion (wechat mode checks child count)
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            audio_service_.SaveWakeGreetingAtIdle();
            if (new_state == kDeviceStateIdle && !restored_wake_identity &&
                audio_service_.IsWakeWordRunning()) {
                restored_wake_identity = true;
                const auto saved_profile = S31WakeIdentity::Load();
                if (saved_profile.Valid() && !ApplyS31WakeIdentity(audio_service_, saved_profile, false)) {
                    static_cast<S31LearningDisplay*>(display)->SetWakeIdentityName("");
                }
            }
            if (new_state == kDeviceStateIdle)
                ConfirmListenIdle(protocol_.get(), audio_service_.IsWakeWordRunning());
#endif
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
            if (!standby_reminder_id_.empty()) {
                audio_service_.EnableVoiceProcessing(false);
                audio_service_.EnableWakeWordDetection(true);
                break;
            }

            // Make sure the audio processor is running
            if (play_popup_on_listening_ || audio_service_.PendingColdWake() || !audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing. This prevents audio truncation when STOP arrives
                // late due to network jitter. Instead of blocking the main loop here,
                // defer the start until MAIN_EVENT_PLAYBACK_DRAINED arrives.
                bool wait_for_output = listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                if (audio_service_.WakeGreetingInProgress()) wait_for_output = false;
#endif
                if (wait_for_output) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                audio_service_.PlayPendingWakeGreeting();
                if (protocol_ && protocol_->IsAudioChannelOpened())
                    static_cast<S31LearningDisplay*>(display)->VoiceReady();
#endif
            }
            break;
        case kDeviceStateSpeaking:
            display->SetStatus(Lang::Strings::SPEAKING);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (protocol_ && protocol_->SupportsOwnerPause() && active_wake_identity.Valid() &&
                    listening_mode_ == kListeningModeRealtime && standby_reminder_id_.empty()) {
                if (!audio_service_.IsWakeWordRunning()) audio_service_.EnableWakeWordDetection(true);
                break;
            }
#endif

            if (listening_mode_ != kListeningModeRealtime || !standby_reminder_id_.empty()) {
                audio_service_.EnableVoiceProcessing(false);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                audio_service_.EnableWakeWordDetection(active_wake_identity.Valid() || audio_service_.IsAfeWakeWord());
#else
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#endif
            }
            // The ordered TTS start resets the decoder before accepting audio.
            break;
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            audio_service_.EnableWakeWordDetection(active_wake_identity.Valid() || audio_service_.IsAfeWakeWord());
#else
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#endif
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            audio_service_.EnableWakeWordDetection(active_wake_identity.Valid());
#else
            audio_service_.EnableWakeWordDetection(false);
#endif
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::ShowStartupWakeWordHint() {
    // A coalesced activation/state event can queue another idle UI cleanup.
    // Wait for it before adding the hint, or ClearChatMessages() would erase it.
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        ESP_LOGI(TAG, "Startup wake word hint skipped (state=%d, wake word running=%d, error=%d)",
                 static_cast<int>(state), wake_word_running, !last_error_message_.empty());
        return;
    }

    const auto wake_words = audio_service_.GetWakeWords();
    std::string words;
    for (auto it = wake_words.begin(); it != wake_words.end(); ++it) {
        if (it->empty() || std::find(wake_words.begin(), it, *it) != it) {
            continue;
        }
        if (!words.empty()) {
            words += " / ";
        }
        words += *it;
    }
    if (words.empty()) {
        ESP_LOGW(TAG, "Startup wake word hint skipped: no available wake words");
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        ESP_LOGE(TAG, "Startup wake word hint skipped: invalid message template");
        return;
    }
    message.replace(placeholder, 2, words);
    if (startup_wake_word_hint_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_STARTUP_HINT_TIMEOUT);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "startup_hint",
            .skip_unhandled_events = false,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &startup_wake_word_hint_timer_));
    }
    ESP_LOGI(TAG, "Startup wake word hint: %s", message.c_str());
    if (esp_timer_is_active(startup_wake_word_hint_timer_))
        esp_timer_stop(startup_wake_word_hint_timer_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    auto* display = static_cast<S31LearningDisplay*>(Board::GetInstance().GetDisplay());
    if (!display->ShowStartupWakeHint(message))
        return;
#else
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", message.c_str());
#endif
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (!active_wake_identity.revision.empty() && words == active_wake_identity.name) {
        ESP_LOGW(TAG, "S31_WAKE_HINT_SHOWN revision=%s", active_wake_identity.revision.c_str());
    }
#endif
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    // A conversation or alert may have replaced the hint while its timer was running.
    Board::GetInstance().GetDisplay()->RemoveChatMessage("assistant",
                                                         startup_wake_word_hint_message_.c_str());
    startup_wake_word_hint_message_.clear();
}

void Application::StartListeningAudio() {
    // Runs in the main loop, either directly from HandleStateChangedEvent or
    // deferred via MAIN_EVENT_PLAYBACK_DRAINED once the playback queue drains.
    if (GetDeviceState() != kDeviceStateListening || (receiving_tts_ && !aborted_)) {
        return;
    }

    // Send the start listening command
    const uint32_t prefix = audio_service_.PendingColdWake();
    const bool started = protocol_->SendStartListening(listening_mode_);
    if (prefix) {
        if (!started || !protocol_->IsAudioChannelOpened()) {
            audio_service_.EnableVoiceProcessing(false);
            protocol_->CloseAudioChannel(false);
            SetDeviceState(kDeviceStateIdle);
            return;
        }
        audio_service_.FinishColdWake(prefix);
    }
    // Ordered START/explicit interruption owns playback cancellation. A late
    // listening transition must never reset an already admitted replacement.
    audio_service_.EnableVoiceProcessing(true, true);

    ConfigureWakeWordForListening();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (started) audio_service_.PlayPendingWakeGreeting();
    if (started && protocol_->IsAudioChannelOpened() && audio_service_.IsAudioProcessorRunning())
        static_cast<S31LearningDisplay*>(Board::GetInstance().GetDisplay())->VoiceReady();
#endif

    // A requested UI cue is separate from any cached formal reply prototype.
    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (protocol_ && protocol_->SupportsOwnerPause() && active_wake_identity.Valid() &&
        listening_mode_ == kListeningModeRealtime && standby_reminder_id_.empty()) {
        if (!audio_service_.IsWakeWordRunning()) audio_service_.EnableWakeWordDetection(true);
        return;
    }
    if (listening_wake_active.load())
        return;
    if (protocol_ && protocol_->SupportsListeningWakePrompt() && active_wake_identity.Valid() &&
        listening_mode_ == kListeningModeRealtime && standby_reminder_id_.empty()) {
        if (audio_service_.WakeGreetingInProgress()) {
            if (audio_service_.IsWakeWordRunning())
                audio_service_.EnableWakeWordDetection(false);
        } else if (!audio_service_.IsWakeWordRunning()) {
            audio_service_.EnableWakeWordDetection(true);
        }
        return;
    }
    if (active_wake_identity.Valid()) {
        if (!audio_service_.IsWakeWordRunning()) audio_service_.EnableWakeWordDetection(true);
        return;
    }
#endif
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    // Enable wake word detection in listening mode (configured via Kconfig)
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    // Disable wake word detection in listening mode
    audio_service_.EnableWakeWordDetection(false);
#endif
}

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
void Application::BeginListeningWakeGreeting() {
    if (!protocol_ || !protocol_->IsAudioChannelOpened() || pending_listening_wake.ticket) {
        if (protocol_ && protocol_->SupportsWakeFlow()) {
            if (protocol_->IsAudioChannelOpened() && S31GreetingHandoff::peer.load())
                deferred_listening_wake_session = protocol_->session_id();
            ESP_LOGW(TAG, "S31_FLOW_WAKE_COALESCED pending=%d", int(pending_listening_wake.ticket != 0));
            ConfigureWakeWordForListening();
        }
        return;
    }
    if (++listening_wake_sequence == 0)
        ++listening_wake_sequence;
    const auto ticket = listening_wake_sequence;
    uint32_t capture_before = 0;
    listening_wake_active.store(true);
    const auto binding_before = S31GreetingHandoff::binding_wake.exchange(S31GreetingHandoff::peer.load());
    if (!audio_service_.BeginListeningWakeGreeting(ticket, capture_before)) {
        S31GreetingHandoff::binding_wake.store(binding_before);
        listening_wake_active.store(false);
        // The existing cold greeting may still be playing. Its drain will
        // restore the detector without allowing two prompts to overlap.
        if (S31GreetingHandoff::peer.load())
            deferred_listening_wake_session = protocol_->session_id();
        if (!audio_service_.WakeGreetingInProgress())
            ConfigureWakeWordForListening();
        return;
    }
    receiving_tts_ = false;
    aborted_ = true;
    if (GetDeviceState() == kDeviceStateSpeaking)
        SetDeviceState(kDeviceStateListening);
    audio_stop_fence_.Cancel();
    audio_service_.ResetDecoder();
    pending_listening_wake = {ticket, capture_before, false, protocol_->session_id()};
    deferred_listening_wake_session.clear();
    // Playback is already queued on the board before this ordered notice.
    pending_listening_wake.sent = protocol_->SendListeningWakePrompt(ticket, capture_before, false);
    if (protocol_->SupportsOwnerPause()) ConfigureWakeWordForListening();
    ESP_LOGW(TAG, "S31_LISTENING_WAKE_LOCAL ticket=%lu", static_cast<unsigned long>(ticket));
}

void Application::AdvanceListeningWakeGreeting() {
    auto& pending = pending_listening_wake;
    if (!pending.ticket)
        return;
    const bool same_session = protocol_ && protocol_->IsAudioChannelOpened() &&
                              protocol_->session_id() == pending.session;
    bool played = false;
    int64_t first_audio_ms = -1;
    uint32_t playback_end_sample = 0;
    const auto state = GetDeviceState();
    const bool owns_prompt = state == kDeviceStateListening ||
                              (S31GreetingHandoff::peer.load() && state == kDeviceStateSpeaking);
    if (!same_session || !owns_prompt) {
        audio_service_.CancelListeningWakeGreeting(pending.ticket);
    } else if (!audio_service_.TakeListeningWakeGreeting(
                   pending.ticket, played, first_audio_ms, playback_end_sample)) {
        return;
    }
    const bool notified = same_session && pending.sent &&
        protocol_->SendListeningWakePrompt(pending.ticket, pending.capture_before, true, played,
                                           first_audio_ms, played ? &playback_end_sample : nullptr);
    pending = {};
    listening_wake_active.store(false);
    if (same_session && !notified) {
        protocol_->CloseAudioChannel(false);
        return;
    }
    if (same_session && GetDeviceState() == kDeviceStateListening) {
        ConfigureWakeWordForListening();
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    }
}
#endif

void Application::PollStandbyReminder() {
    if (!ota_ || !protocol_ || companion_polling_.exchange(true))
        return;
    auto* body = cJSON_CreateObject();
    cJSON_AddBoolToObject(body, "offlineCapable", Board::GetInstance().SupportsOfflineLearning());
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    s31_plan::AddReceipt(body);
    cJSON_AddNumberToObject(body, "wakeProfileVersion", 1);
    if (!active_wake_identity.revision.empty())
        cJSON_AddStringToObject(body, "wakeProfileApplied", active_wake_identity.revision.c_str());
    if (!rejected_wake_revision.empty())
        cJSON_AddStringToObject(body, "wakeProfileRejected", rejected_wake_revision.c_str());
#endif
    if (!standby_ack_id_.empty()) {
        cJSON_AddStringToObject(body, "ackId", standby_ack_id_.c_str());
        cJSON_AddStringToObject(body, "ackState", standby_ack_state_.c_str());
    }
    char* encoded = cJSON_PrintUnformatted(body);
    std::string payload = encoded ? encoded : "{}";
    cJSON_free(encoded);
    cJSON_Delete(body);
    struct PollJob {
        Application* owner;
        std::shared_ptr<Ota> ota;
        std::string body;
        uint64_t generation;
    };
    auto* job = new PollJob{this, ota_, std::move(payload), protocol_generation_.load()};
    if (xTaskCreate(
            [](void* raw) {
                std::unique_ptr<PollJob> job(static_cast<PollJob*>(raw));
                auto* self = job->owner;
                const auto generation = job->generation;
                std::string challenge;
                auto response = job->ota->PollCompanion(job->body, &challenge);
                std::string program, plan_challenge;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                {
                    s31_plan::Json manifest(cJSON_Parse(response.c_str()),cJSON_Delete);
                    if (cJSON_IsTrue(cJSON_GetObjectItem(manifest.get(),"syncPlan")))
                        program=job->ota->PollCompanion(R"({"planProtocol":1,"planFetch":true})",&plan_challenge);
                }
#endif
                self->Schedule([self, generation, response = std::move(response), challenge = std::move(challenge),
                                program=std::move(program), plan_challenge=std::move(plan_challenge)] {
                    self->companion_polling_ = false;
                    if (generation != self->protocol_generation_ ||
                        self->GetDeviceState() != kDeviceStateIdle || !self->network_available_)
                        return;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                    if (Settings("device_auth").GetString("key").size() == 64)
                        S31TrialTransport::Observe(!response.empty(), esp_timer_get_time() / 1000);
#endif
                    if (response.empty())
                        return;
                    auto* root = cJSON_Parse(response.c_str());
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                    if (!program.empty() && s31_plan::Install(program,plan_challenge)) {
                        ESP_LOGI(TAG,"S31_COMPANION_RECEIVED version=%d steps=%u",s31_plan::installed.version,static_cast<unsigned>(s31_plan::installed.steps.size()));
                        self->PollStandbyReminder();
                    }
                    const auto* identity = cJSON_GetObjectItemCaseSensitive(root, "wakeProfile");
                    if (cJSON_IsObject(identity) && self->audio_service_.IsWakeWordRunning() &&
                        !(xEventGroupGetBits(self->event_group_) & MAIN_EVENT_WAKE_WORD_DETECTED)) {
                        const S31WakeIdentity profile{ProfileField(identity, "revision"), ProfileField(identity, "name"),
                                                       ProfileField(identity, "pinyin")};
                        if (profile.Valid() && profile.revision != active_wake_identity.revision &&
                            DeviceAuth::VerifyWakeProfile(challenge, profile.Encode(), ProfileField(identity, "proof"))) {
                            if (ApplyS31WakeIdentity(self->audio_service_, profile, true)) {
                                self->HideStartupWakeWordHint();
                                self->pending_startup_wake_word_hint_ = true;
                                Board::GetInstance().GetDisplay()->UpdateStatusBar(true);
                            } else {
                                rejected_wake_revision = profile.revision;
                                ESP_LOGW(TAG, "S31_WAKE_PROFILE_REJECTED");
                            }
                        }
                    }
#endif
                    auto* grade = root ? cJSON_GetObjectItem(root, "offlineGrade") : nullptr;
                    auto* until = root ? cJSON_GetObjectItem(root, "offlineUntil") : nullptr;
                    if (cJSON_IsNumber(grade) && cJSON_IsNumber(until) && grade->valuedouble >= 0 &&
                        grade->valuedouble <= 12 && until->valuedouble >= 0 &&
                        until->valuedouble <= INT32_MAX)
                        Board::GetInstance().ConfigureOfflineLearning(grade->valueint,
                                                                      until->valueint);
                    auto* reminder = root ? cJSON_GetObjectItem(root, "reminder") : nullptr;
                    auto* id = reminder ? cJSON_GetObjectItem(reminder, "id") : nullptr;
                    if (cJSON_IsString(id))
                        self->BeginStandbyReminder(id->valuestring);
                    else {
                        auto* control = root ? cJSON_GetObjectItem(root, "controlWake") : nullptr;
                        if (cJSON_IsTrue(control))
                            self->OpenStandbyControl();
                        else if (self->standby_control_connection_) {
                            self->standby_control_connection_ = false;
                            if (self->protocol_->IsAudioChannelOpened())
                                self->protocol_->CloseAudioChannel();
                        }
                    }
                    cJSON_Delete(root);
                });
                job.reset();
                vTaskDelete(nullptr);
            },
            "companion_poll", 6144, job, 1, nullptr) != pdPASS) {
        delete job;
        companion_polling_ = false;
    }
}

bool Application::OpenStandbyAudioInBackground(const std::string& reminder_id) {
    struct OpenJob {
        Application* owner;
        std::shared_ptr<Protocol> protocol;
        uint64_t generation;
        std::string reminder;
    };
    auto* job = new OpenJob{this, protocol_, protocol_generation_.load(), reminder_id};
    if (xTaskCreate(
            [](void* raw) {
                std::unique_ptr<OpenJob> job(static_cast<OpenJob*>(raw));
                auto* self = job->owner;
                const auto protocol = job->protocol;
                const auto generation = job->generation;
                const auto reminder = job->reminder;
                const bool opened =
                    generation == self->protocol_generation_ &&
                    (protocol->IsAudioChannelOpened() || protocol->OpenAudioChannel());
                self->Schedule([self, protocol, generation, reminder, opened] {
                    if (self->protocol_generation_ != generation || self->protocol_ != protocol)
                        return;
                    if (reminder.empty()) {
                        self->standby_control_opening_ = false;
                        if (self->GetDeviceState() != kDeviceStateConnecting)
                            return;
                        self->standby_control_connection_ = opened;
                        self->SetDeviceState(kDeviceStateIdle);
                    } else {
                        if (self->standby_reminder_id_ != reminder)
                            return;
                        if (!opened || self->GetDeviceState() != kDeviceStateConnecting) {
                            self->EndStandbyReminder(false, true);
                            return;
                        }
                        self->SetDeviceState(kDeviceStateListening);
                        if (!protocol->SendStandbyReminder(reminder))
                            self->EndStandbyReminder(false, true);
                    }
                });
                job.reset();
                vTaskDelete(nullptr);
            },
            "standby_open", 6144, job, 1, nullptr) != pdPASS) {
        delete job;
        return false;
    }
    return true;
}

void Application::OpenStandbyControl() {
    if (!protocol_ || standby_control_opening_ || GetDeviceState() != kDeviceStateIdle)
        return;
    if (protocol_->IsAudioChannelOpened()) {
        standby_control_connection_ = true;
        return;
    }
    standby_control_opening_ = true;
    SetDeviceState(kDeviceStateConnecting);
    if (!OpenStandbyAudioInBackground({})) {
        standby_control_opening_ = false;
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginStandbyReminder(const std::string& id) {
    if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string::npos ||
        GetDeviceState() != kDeviceStateIdle || !standby_reminder_id_.empty())
        return;
    standby_reminder_id_ = id;
    standby_control_connection_ = false;
    standby_reminder_done_ = standby_reminder_started_ = false;
    standby_reminder_ticks_ = 0;
    SetDeviceState(kDeviceStateConnecting);
    if (!OpenStandbyAudioInBackground(id))
        EndStandbyReminder(false, true);
}

void Application::EndStandbyReminder(bool played, bool close_channel) {
    if (standby_reminder_id_.empty())
        return;
    standby_ack_id_ = std::move(standby_reminder_id_);
    standby_reminder_id_.clear();
    standby_ack_state_ = played ? "PLAYED" : "INTERRUPTED";
    if (!played)
        audio_service_.ResetDecoder();
    standby_reminder_done_ = standby_reminder_started_ = false;
    if (close_channel && protocol_ && protocol_->IsAudioChannelOpened())
        protocol_->CloseAudioChannel();
    SetDeviceState(kDeviceStateIdle);
}

void Application::StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles) {
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy()) {
        ESP_LOGW(TAG, "Ignoring notify message while device is busy");
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    audio_service_.ReleaseWakeWordResources();
    while (audio_service_.PopPacketFromSendQueue()) {
        // Discard microphone audio left over from a previous conversation.
    }

    if (!SetDeviceState(kDeviceStateNotifying)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return;
    }

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);

    bool started = notify_player_.Start(
        std::move(audio_url), std::move(subtitles), playback_id,
        [this](uint32_t id, const std::string& text) {
            Schedule([this, id, text]() {
                if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str());
                }
            });
        },
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
        });

    if (!started) {
        ESP_LOGE(TAG, "Failed to start notification playback");
        StopNotification();
    }
}

void Application::StopNotification() {
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    ESP_LOGI(TAG, "Notification playback %lu %s", static_cast<unsigned long>(playback_id),
             success ? "completed" : "failed");
    StopNotification();
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::SendAudioStopAck(const char* state, const char* reason) {
    if (!pending_audio_stop_.active || !protocol_ ||
        pending_audio_stop_.protocol_generation != protocol_generation_)
        return;
    const auto status = audio_service_.GetPlaybackStatus();
    const bool listening = GetDeviceState() == kDeviceStateListening &&
                           audio_service_.IsAudioProcessorRunning() && !pending_listening_start_ &&
                           !(xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED);
    protocol_->SendAudioStopAck(state, pending_audio_stop_.stop_id, pending_audio_stop_.sentence_id,
                                status.generation, status.queues_cleared, status.decode_in_flight,
                                status.output_in_flight, status.audio_idle, listening, reason);
}

void Application::CheckAudioStopAck() {
    if (!pending_audio_stop_.active)
        return;
    if (!protocol_ || pending_audio_stop_.protocol_generation != protocol_generation_) {
        pending_audio_stop_.active = false;
        return;
    }
    const auto status = audio_service_.GetPlaybackStatus();
    const bool listening = GetDeviceState() == kDeviceStateListening &&
                           audio_service_.IsAudioProcessorRunning() && !pending_listening_start_ &&
                           !(xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED);
    bool tx_drained = true;
    bool hardware_confirmation = false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    hardware_confirmation = S31LocalBarge::Get().Reversible();
    if (hardware_confirmation)
        tx_drained = status.audio_idle && S31TxDrain::StopReady(pending_audio_stop_.received_us);
#endif
    if (!audio_stop_fence_.Current(pending_audio_stop_.control_generation)) {
        SendAudioStopAck("unconfirmed", "SUPERSEDED");
    } else if (status.audio_idle && tx_drained && (!pending_audio_stop_.resume_listening || listening)) {
        SendAudioStopAck(
            pending_audio_stop_.resume_listening ? "listening_restored" : "queues_cleared",
            hardware_confirmation ? "TX_DRAINED_STOP_CONFIRMED" : "SOFTWARE_STOP_CONFIRMED");
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (pending_audio_stop_.resume_listening)
            audio_service_.NamedWakeStopAcknowledged(pending_audio_stop_.sentence_id);
#endif
    } else if (esp_timer_get_time() - pending_audio_stop_.received_us >= 500000) {
        SendAudioStopAck("unconfirmed",
                         !tx_drained ? "TX_NOT_DRAINED" : status.audio_idle ? "LISTENING_NOT_RESTORED" : "AUDIO_IN_FLIGHT");
    } else {
        return;
    }
    pending_audio_stop_.active = false;
    if (audio_stop_ack_timer_ != nullptr)
        esp_timer_stop(audio_stop_ack_timer_);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    receiving_tts_ = false;
    aborted_ = true;
    audio_stop_fence_.Cancel();
    audio_service_.ResetDecoder();
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    const bool capture_during_playback =
        Board::GetInstance().GetAudioCodec()->supports_asr_interrupt();
    return aec_mode_ != kAecOff || capture_during_playback ? kListeningModeRealtime
                                                           : kListeningModeAutoStop;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    ++protocol_generation_;
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    // Reject factory-only boards before closing audio or changing device state.
    if (esp_ota_get_next_update_partition(nullptr) == nullptr) {
        ESP_LOGW(TAG, "Firmware upgrade unavailable: no OTA update partition");
        return false;
    }
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGD(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGD(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();                              // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);  // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGD(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        // May be called from outside the main task (e.g. board button
        // callbacks), so schedule the invocation instead of running it here
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateNotifying) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() { AbortSpeaking(kAbortReasonNone); });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::ResetProtocol(bool configure_wifi) {
    ++activation_generation_;
    Schedule([this, configure_wifi]() {
        receiving_tts_ = false;
        aborted_ = true;
        audio_stop_fence_.Reset();
        audio_service_.ResetDecoder();
        pending_audio_stop_.active = false;
        announced_activation_code_.clear();
        announced_activation_message_.clear();
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
        if (configure_wifi)
            SetDeviceState(kDeviceStateWifiConfiguring);
    });
}
