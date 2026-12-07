#include "s31_learning_display.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_timer.h>
#include <nvs.h>
#include <src/misc/cache/instance/lv_image_cache.h>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <iterator>
#include <string_view>
#include "../esp-sparkbot/pet_assets.h"
#include "application.h"
#include "audio/s31_playback_face.h"
#include "backlight.h"
#include "board.h"
#include "jpg/image_to_jpeg.h"
#include "jpg/jpeg_to_image.h"
#include "lvgl_font.h"
#include "s31_display.h"
#include "s31_first_setup.h"
#include "s31_preview_pixels.h"
#include "s31_wake_identity.h"
#include "settings.h"
#include <wifi_manager.h>

namespace {
std::string wake_identity_name;
constexpr const char* kTag = "S31Learning";
std::string first_setup_name;

constexpr uint8_t kListening = 6;
constexpr uint8_t kSpeaking = 18;
constexpr uint8_t kStandby = 19;
constexpr uint32_t kExpressionMs = 1800;
constexpr uint32_t kExpressionWaitMs = 30000;

struct Expression {
    std::string_view asset;
    std::string_view action;
    std::string_view label;
};

// Numbered in the same order as the board's built-in expression pack.
constexpr Expression kExpressions[] = {
    {"angry_20s", "angry", "生气"}, {"asleep_215s", "sleepy", "睡着"},
    {"badminton_12", "badminton", "打羽毛球"}, {"confident_08", "confident", "自信"},
    {"cry_10s_10s", "crying", "哭泣"}, {"investigate_", "", "观察"},
    {"laugh_05s_10", "laughing", "大笑"}, {"leisure_05s_", "relaxed", "悠闲"},
    {"mock_05s", "mocking", "调侃"}, {"mute_05s", "muted", "静音"},
    {"panic_05s_15", "panic", "慌张"}, {"ponder_05s", "", "思考"},
    {"question_05s", "confused", "疑惑"}, {"sad_05s15s", "sad", "伤心"},
    {"shocked_05s_", "surprised", "惊讶"}, {"shy_20s_40s", "embarrassed", "害羞"},
    {"sigh_20s_20s", "sigh", "叹气"}, {"smile_05s", "", "默认微笑"},
    {"smile_static", "", "圆眼眨眼"}, {"snigger_10s", "funny", "偷笑"},
    {"yawn_20s", "yawn", "打哈欠"}, {"yummy_20_s", "delicious", "好吃"},
};
static_assert(std::size(kExpressions) == 22);

uint8_t ExpressionForAction(std::string_view action) {
    if (action.empty() || action == "neutral" || action == "thinking")
        return 0;
    if (action == "shocked")
        return 15;
    for (size_t i = 0; i < std::size(kExpressions); ++i) {
        const auto& expression = kExpressions[i];
        if (!expression.action.empty() && (action == expression.action || action == expression.asset))
            return i + 1;
    }
    return 0;
}

uint8_t ExpressionForRequest(std::string_view text) {
    for (auto end : {"。", "！", "？", ".", "!", "?"}) {
        if (text.ends_with(end)) {
            text.remove_suffix(std::strlen(end));
            break;
        }
    }
    if (text == "晚安" || text == "休息吧")
        return 2;
    if (text == "我困了")
        return 21;

    for (auto start : {"给我演示", "给我展示", "演示一下", "展示一下", "演示", "展示"}) {
        if (!text.starts_with(start))
            continue;
        text.remove_prefix(std::strlen(start));
        constexpr std::string_view suffix = "的表情";
        if (text.ends_with(suffix))
            text.remove_suffix(suffix.size());
        else if (text.ends_with("表情"))
            text.remove_suffix(std::strlen("表情"));
        for (size_t i = 0; i < std::size(kExpressions); ++i) {
            if (text == kExpressions[i].label)
                return i + 1;
        }
        break;
    }
    return 0;
}

bool PlayExpression(uint8_t number, bool repeat) {
    const auto asset = kExpressions[number - 1].asset;
    for (size_t i = 0; i < s31_display_expression_count(); ++i) {
        if (const char* name = s31_display_expression_name(i); name && asset == name)
            return s31_display_play_mode(i, repeat) == ESP_OK;
    }
    return false;
}
}

S31LearningDisplay::S31LearningDisplay() : LcdDisplay(nullptr, nullptr, 360, 360) {
    // The board's PWM owner starts at zero duty and restores brightness gradually.
    ESP_ERROR_CHECK(s31_display_init_with_backlight(false));
    lv_init();
    lvgl_port_cfg_t port = ESP_LVGL_PORT_INIT_CONFIG();
    port.task_priority = 1;
    ESP_ERROR_CHECK(lvgl_port_init(&port));
    SetupUI();
}

bool S31LearningDisplay::Lock(int timeout_ms) { return lvgl_port_lock(timeout_ms); }
void S31LearningDisplay::Unlock() { lvgl_port_unlock(); }

void S31LearningDisplay::SetupUI() {
    DisplayLockGuard lock(this);
    first_setup_name = Settings(S31FirstSetup::kNamespace).GetString(S31FirstSetup::kNameKey);
    frame_ = static_cast<uint16_t*>(
        heap_caps_calloc(kUiSize * kUiSize, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    strip_ = static_cast<uint16_t*>(
        heap_caps_malloc(kUiSize * 20 * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    ESP_ERROR_CHECK(frame_ && strip_ ? ESP_OK : ESP_ERR_NO_MEM);
    display_ = lv_display_create(kUiSize, kUiSize);
    ESP_ERROR_CHECK(display_ ? ESP_OK : ESP_ERR_NO_MEM);
    lv_display_set_color_format(display_, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display_, strip_, nullptr, kUiSize * 20 * 2,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_user_data(display_, this);
    lv_display_set_flush_cb(display_, Flush);
    lv_display_set_default(display_);
    auto* screen = lv_display_get_screen_active(display_);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0xF8FAFF), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    SetTheme(current_theme_);
    content_ = lv_obj_create(screen);
    lv_obj_remove_style_all(content_);
    lv_obj_set_size(content_, kContentSize, kContentSize);
    lv_obj_set_pos(content_, kContentInset, kContentInset);
    lv_obj_remove_flag(content_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(content_, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    status_label_ = lv_label_create(content_);
    lv_obj_set_size(status_label_, kContentSize - 16, 28);
    lv_obj_set_pos(status_label_, 8, 0);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_DOT);
    wake_identity_name = S31WakeIdentity::Load().name;
    lv_label_set_text(status_label_, !wake_identity_name.empty() ? wake_identity_name.c_str() :
        (S31FirstSetup::ValidName(first_setup_name) ? first_setup_name.c_str() : pet_name_.c_str()));
    lv_timer_create([](lv_timer_t* timer) {
        static_cast<S31LearningDisplay*>(lv_timer_get_user_data(timer))->UpdateVoiceLocked();
    }, 25, this);
    expiry_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<S31LearningDisplay*>(lv_timer_get_user_data(timer));
            if (self->pet_root_) {
                self->TickPetLocked();
            } else if (self->camera_preview_) {
                if (lv_tick_elaps(self->preview_shown_at_) >= 8000)
                    self->ClearPreviewLocked();
            } else if (self->learning_.expired())
                self->ClearLocked();
        },
        100, this);
    setup_ui_called_ = true;
}

void S31LearningDisplay::Flush(lv_display_t* display, const lv_area_t* area, uint8_t* pixels) {
    auto* self = static_cast<S31LearningDisplay*>(lv_display_get_user_data(display));
    const int width = area->x2 - area->x1 + 1;
    if (area->x1 >= 0 && area->y1 >= 0 && area->x2 < kUiSize && area->y2 < kUiSize) {
        for (int y = area->y1; y <= area->y2; ++y) {
            std::memcpy(self->frame_ + y * kUiSize + area->x1, pixels + (y - area->y1) * width * 2,
                        width * 2);
        }
        if (!self->screen_sleeping_ && lv_display_flush_is_last(display) &&
            (self->HasForegroundPage() ||
             (self->voice_root_ && !lv_obj_has_flag(self->voice_root_, LV_OBJ_FLAG_HIDDEN)))) {
            esp_err_t result = s31_display_submit_learning(self->frame_, kUiSize, kUiSize);
            if (result != ESP_OK)
                ESP_LOGE(kTag, "Learning LCD frame rejected: %s", esp_err_to_name(result));
            else {
                self->foreground_frame_ = true;
                if (self->pet_root_)
                    ++self->pet_frame_count_;
            }
        }
    }
    lv_display_flush_ready(display);
}

void S31LearningDisplay::SetTheme(Theme* theme) {
    if (!theme || !display_)
        return;
    DisplayLockGuard lock(this);
    current_theme_ = theme;
    auto font = theme->GetTextFont();
    if (font)
        lv_obj_set_style_text_font(lv_display_get_screen_active(display_), font->font(), 0);
    lv_obj_set_style_text_color(lv_display_get_screen_active(display_), lv_color_black(), 0);
}

bool S31LearningDisplay::SetEmotion(const char* emotion) {
    if (!emotion)
        return false;
    DisplayLockGuard lock(this);
    if (!lock)
        return false;
    RequestExpressionLocked(ExpressionForAction(emotion));
    return true;
}

void S31LearningDisplay::RequestExpressionLocked(uint8_t expression) {
    if (!expression || expression == kListening || expression == kSpeaking ||
        expression == kStandby || expression == pending_expression_)
        return;
    pending_expression_ = expression;
    expression_requested_at_ = lv_tick_get();
}

bool S31LearningDisplay::HasForegroundPage() const {
    return camera_preview_ || learning_.active() || pet_root_ || system_root_ || idle_clock_root_;
}

void S31LearningDisplay::SetVoicePhaseLocked(VoicePhase phase, const char* caption) {
    if ((phase == VoiceConnecting || (phase == VoiceListening && voice_phase_ == VoiceOff)) &&
        !education_active_ && learning_.active()) {
        learning_.Clear();
        first_card_revision_ = 0;
    }
    if (phase != voice_phase_)
        voice_start_ = lv_tick_get();
    voice_phase_ = phase;
    if (phase == VoiceOff) {
        voice_turn_ = 0;
        voice_sentence_.clear();
    }
    if (!caption || !*caption) {
        if (voice_root_) {
            lv_label_set_text(voice_caption_, "");
            lv_obj_add_flag(voice_root_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (!voice_root_) {
        voice_root_ = lv_obj_create(lv_display_get_screen_active(display_));
        lv_obj_remove_style_all(voice_root_);
        lv_obj_set_size(voice_root_, kUiSize, kUiSize);
        lv_obj_set_style_bg_color(voice_root_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(voice_root_, LV_OPA_COVER, 0);
        lv_obj_remove_flag(voice_root_, LV_OBJ_FLAG_SCROLLABLE);
        voice_caption_ = lv_label_create(voice_root_);
        lv_obj_set_width(voice_caption_, 240);
        lv_obj_set_style_text_color(voice_caption_, lv_color_white(), 0);
        lv_obj_set_style_text_align(voice_caption_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(voice_caption_);
    }
    lv_label_set_text(voice_caption_, caption);
}

void S31LearningDisplay::UpdateVoiceLocked() {
    if (screen_sleeping_)
        return;
    const auto device = Application::GetInstance().GetDeviceState();
    const auto audio = S31PlaybackFace::Current();
    const bool speaking = audio != S31PlaybackFace::Source::Silent;
    const auto audio_source = uint8_t(audio);
    if (last_audio_source_ != audio_source) {
        constexpr const char* sources[] = {"silent", "greeting", "cue", "answer"};
        ESP_LOGW(kTag, "S31_FACE_AUDIO %s", sources[audio_source]);
        last_audio_source_ = audio_source;
    }

    if (clock_requested_ && (device != kDeviceStateIdle || speaking))
        ClearIdleClockLocked();
    if (clock_requested_ && !learning_.active() && !camera_preview_ && !pet_root_ && !system_root_) {
        if (!idle_clock_root_ || lv_tick_elaps(clock_updated_at_) >= 1000) {
            clock_updated_at_ = lv_tick_get();
            UpdateIdleClockLocked();
        }
    }

    if (voice_phase_ == VoiceWaiting && !speaking && lv_tick_elaps(voice_start_) >= 45000) {
        voice_sentence_.clear();
        SetVoicePhaseLocked(VoiceListening, "暂未收到回答");
    } else if (voice_phase_ == VoiceRetry && (speaking || lv_tick_elaps(voice_start_) >= 3200)) {
        SetVoicePhaseLocked(VoiceListening);
    }
    const bool foreground = HasForegroundPage();
    const bool notice = !speaking && !foreground && voice_root_ && *lv_label_get_text(voice_caption_);
    if (voice_root_ && notice == lv_obj_has_flag(voice_root_, LV_OBJ_FLAG_HIDDEN)) {
        if (notice)
            lv_obj_remove_flag(voice_root_, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(voice_root_, LV_OBJ_FLAG_HIDDEN);
    }
    if (foreground || notice)
        return;

    if (pending_expression_) {
        const bool shown = shown_expression_ == pending_expression_;
        const auto lifetime = shown ? kExpressionMs : kExpressionWaitMs;
        if (lv_tick_elaps(expression_requested_at_) >= lifetime || (shown && speaking))
            pending_expression_ = 0;
    }

    const bool in_conversation = device == kDeviceStateListening || device == kDeviceStateSpeaking ||
                                 device == kDeviceStateConnecting;
    const bool special = !speaking && pending_expression_ &&
                         voice_phase_ != VoiceWaiting && device != kDeviceStateSpeaking;
    const uint8_t expression = speaking ? kSpeaking : special ? pending_expression_ :
                               in_conversation ? kListening : kStandby;
    if (expression != shown_expression_) {
        if (!PlayExpression(expression, !special))
            return;
        shown_expression_ = expression;
        if (special)
            expression_requested_at_ = lv_tick_get();
        ESP_LOGW(kTag, "S31_FACE_SHOW id=%02u", unsigned(expression));
    }
    if (foreground_frame_ && s31_display_clear_learning() == ESP_OK)
        foreground_frame_ = false;
}

void S31LearningDisplay::VoiceReady() {
    DisplayLockGuard lock(this);
    if (!lock || voice_phase_ == VoiceListening)
        return;
    voice_sentence_.clear();
    SetVoicePhaseLocked(VoiceListening);
}

bool S31LearningDisplay::VoiceRetryNotice() {
    DisplayLockGuard lock(this);
    if (!lock || screen_sleeping_ || HasForegroundPage() ||
        Application::GetInstance().GetDeviceState() != kDeviceStateListening)
        return false;
    voice_sentence_.clear();
    SetVoicePhaseLocked(VoiceRetry, "刚才没听清，\n请再说一遍。");
    return true;
}

void S31LearningDisplay::VoiceRecognition(uint32_t turn, bool active) {
    DisplayLockGuard lock(this);
    if (!lock || !voice_sentence_.empty())
        return;
    if (active && turn > voice_turn_ &&
        (voice_phase_ == VoiceListening || voice_phase_ == VoiceWaiting || voice_phase_ == VoiceRetry)) {
        voice_turn_ = turn;
        SetVoicePhaseLocked(VoiceWaiting);
    } else if (!active && turn == voice_turn_ && voice_phase_ == VoiceWaiting) {
        SetVoicePhaseLocked(VoiceListening);
    }
}

void S31LearningDisplay::VoiceCaption(const char* text, const char* sentence) {
    DisplayLockGuard lock(this);
    if (!lock || voice_phase_ == VoiceOff || HasForegroundPage() || !*sentence)
        return;
    if (voice_sentence_ != sentence)
        pending_expression_ = 0;
    voice_sentence_ = sentence;
    if (text)
        RequestExpressionLocked(ExpressionForRequest(text));
    if (voice_phase_ != VoiceWaiting)
        SetVoicePhaseLocked(VoiceWaiting);
}

void S31LearningDisplay::VoiceReplyNotice(const char* text, const std::string& sentence) {
    DisplayLockGuard lock(this);
    if (!lock || voice_phase_ != VoiceWaiting || HasForegroundPage() ||
        voice_sentence_.empty() || sentence != voice_sentence_ || !*text)
        return;
    voice_sentence_.clear();
    const std::string_view notice(text);
    if (notice.find("没听清") != std::string_view::npos ||
        notice.find("再说一遍") != std::string_view::npos) {
        RequestExpressionLocked(13);
        SetVoicePhaseLocked(VoiceListening);
    } else {
        SetVoicePhaseLocked(VoiceListening, text);
    }
}

void S31LearningDisplay::ToggleIdleClock() {
    DisplayLockGuard lock(this);
    if (!lock || Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
        learning_.active() || camera_preview_ || pet_root_ || system_root_)
        return;
    if (clock_requested_)
        ClearIdleClockLocked();
    else
        clock_requested_ = true;
}

void S31LearningDisplay::ClearIdleClockLocked() {
    clock_requested_ = false;
    if (!idle_clock_root_)
        return;
    lv_obj_delete(idle_clock_root_);
    idle_clock_root_ = idle_clock_time_ = idle_clock_date_ = idle_clock_name_ = nullptr;
    idle_clock_value_.clear();
    idle_clock_revision_ = 0;
    ESP_LOGW(kTag, "S31_IDLE_CLOCK visible=0");
}

void S31LearningDisplay::UpdateStatusBar(bool) {
    DisplayLockGuard lock(this);
    if (lock && system_root_ && lv_obj_has_flag(system_root_, LV_OBJ_FLAG_USER_1) &&
        WifiManager::GetInstance().IsConnected())
        ClearSystemLocked();
}

void S31LearningDisplay::UpdateIdleClockLocked() {
    const auto now = std::time(nullptr);
    std::tm local{};
    const bool synchronized = localtime_r(&now, &local) && local.tm_year >= 124;
    char clock[16] = "--:--", date[24] = "";
    if (synchronized) {
        std::strftime(clock, sizeof(clock), "%H:%M", &local);
        std::strftime(date, sizeof(date), "%Y-%m-%d", &local);
    }
    if (!idle_clock_root_) {
        // The portal can have saved the first name during this same boot.
        first_setup_name = Settings(S31FirstSetup::kNamespace).GetString(S31FirstSetup::kNameKey);
    }
    const std::string name = synchronized
        ? (!wake_identity_name.empty() ? wake_identity_name :
            (S31FirstSetup::ValidName(first_setup_name) ? first_setup_name : pet_name_))
        : "时间待同步";
    const auto value = std::string(clock) + date + name;
    if (idle_clock_root_ && idle_clock_value_ == value)
        return;
    if (!idle_clock_root_) {
        idle_clock_root_ = lv_obj_create(content_);
        lv_obj_remove_style_all(idle_clock_root_);
        lv_obj_set_size(idle_clock_root_, kContentSize, kContentSize);
        lv_obj_set_style_bg_color(idle_clock_root_, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(idle_clock_root_, LV_OPA_COVER, 0);
        lv_obj_remove_flag(idle_clock_root_, LV_OBJ_FLAG_SCROLLABLE);
        auto label = [this](int y) {
            auto* object = lv_label_create(idle_clock_root_);
            lv_obj_set_width(object, kContentSize);
            lv_obj_set_pos(object, 0, y);
            lv_obj_set_style_text_align(object, LV_TEXT_ALIGN_CENTER, 0);
            return object;
        };
        idle_clock_time_ = label(50);
        idle_clock_date_ = label(105);
        idle_clock_name_ = label(160);
        lv_label_set_long_mode(idle_clock_name_, LV_LABEL_LONG_DOT);
        ESP_LOGW(kTag, "S31_IDLE_CLOCK visible=1");
    }
    lv_label_set_text(idle_clock_time_, clock);
    lv_label_set_text(idle_clock_date_, date);
    lv_label_set_text(idle_clock_name_, name.c_str());
    idle_clock_value_ = value;
    lv_refr_now(display_);
    idle_clock_revision_ = s31_display_learning_revision();
}
void S31LearningDisplay::SetStatus(const char* status) {
    ESP_LOGI(kTag, "State: %s", status ? status : "");
    DisplayLockGuard lock(this);
    if (!lock)
        return;
    system_status_ = status ? status : "";
    const auto device_state = Application::GetInstance().GetDeviceState();
    if (device_state == kDeviceStateConnecting && voice_phase_ != VoiceConnecting) {
        ClearIdleClockLocked();
        voice_sentence_.clear();
        SetVoicePhaseLocked(VoiceConnecting, "连接中");
    } else if ((device_state == kDeviceStateIdle || device_state == kDeviceStateWifiConfiguring)
               && voice_phase_ != VoiceOff) {
        SetVoicePhaseLocked(VoiceOff);
    }
    if (status_label_)
        lv_label_set_text(status_label_, status ? status : "");
    if (system_title_ && !lv_obj_has_flag(system_root_, LV_OBJ_FLAG_USER_2)) {
        lv_label_set_text(system_title_, system_status_.c_str());
    }
}
void S31LearningDisplay::ShowNotification(const char* text, int duration_ms) {
    (void)duration_ms;
    SetStatus(text);
}
void S31LearningDisplay::SetChatMessage(const char* role, const char* content) {
    RenderChatMessage(role, content, false);
}

bool S31LearningDisplay::ShowStartupWakeHint(const std::string& content) {
    return RenderChatMessage("assistant", content.c_str(), true);
}

bool S31LearningDisplay::RenderChatMessage(const char* role, const char* content,
                                          bool startup_wake_hint) {
    if (!role || !content)
        return false;
    DisplayLockGuard lock(this);
    if (!lock)
        return false;
    const bool wifi_setup = std::strcmp(role, "wifi-setup") == 0;
    const bool wifi_connecting = std::strcmp(role, "wifi-connecting") == 0;
    const bool wifi_reconnect = std::strcmp(role, "wifi-reconnect") == 0;
    if (wifi_setup || wifi_connecting || wifi_reconnect || std::strcmp(role, "system") == 0) {
        if (*content) {
            auto page = SystemPage::General;
            if (wifi_connecting)
                page = SystemPage::WifiConnecting;
            else if (wifi_reconnect)
                page = SystemPage::WifiReconnecting;
            else if (wifi_setup)
                page = SystemPage::WifiHotspotSetup;
            ShowSystemLocked(content, page);
        } else if (system_root_ &&
                   (!wifi_connecting || lv_obj_has_flag(system_root_, LV_OBJ_FLAG_USER_3)) &&
                   (!wifi_reconnect || lv_obj_has_flag(system_root_, LV_OBJ_FLAG_USER_1)) &&
                   (!wifi_setup || lv_obj_has_flag(system_root_, LV_OBJ_FLAG_USER_4))) {
            ClearSystemLocked();
        }
        return false;
    }
    if (!*content)
        return false;
    if (!voice_sentence_.empty() && !education_active_ && std::strcmp(role, "assistant") == 0)
        return false;
    ClearIdleClockLocked();
    ClearSystemLocked();
    if (camera_preview_)
        return false;
    if (pet_root_ && std::strcmp(role, "user") == 0)
        CancelPetLocked();
    if (!education_active_ && std::strcmp(role, "user") == 0) {
        ClearLocked();
        return false;
    }
    if (education_active_ || std::strcmp(role, "assistant") != 0 || std::strlen(content) > 1200)
        return false;
    auto* card = cJSON_CreateObject();
    if (!card)
        return false;
    const auto id = "chat-" + std::to_string(esp_timer_get_time());
    cJSON_AddStringToObject(card, "id", id.c_str());
    const auto& title = startup_wake_hint && !wake_identity_name.empty() ? wake_identity_name : pet_name_;
    cJSON_AddStringToObject(card, "title", title.c_str());
    cJSON_AddStringToObject(card, "strokeData", "");
    auto* pages = cJSON_AddArrayToObject(card, "pages");
    const size_t length = std::strlen(content);
    size_t count = 0;
    for (size_t begin = 0; pages && begin < length; ++count) {
        size_t end = std::min(begin + 180, length);
        while (end < length && (static_cast<unsigned char>(content[end]) & 0xc0) == 0x80)
            --end;
        std::string page(content + begin, end - begin);
        cJSON_AddItemToArray(pages, cJSON_CreateString(page.c_str()));
        begin = end;
    }
    cJSON_AddNumberToObject(card, "autoCloseMs", std::max<size_t>(15000, count * 6500 + 1500));
    char* raw = cJSON_PrintUnformatted(card);
    const bool shown = raw && learning_.Show(raw, content_);
    if (shown) {
        lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        WakeForContent();
        lv_refr_now(display_);
        first_card_revision_ = s31_display_learning_revision();
    }
    cJSON_free(raw);
    cJSON_Delete(card);
    return shown;
}

void S31LearningDisplay::ClearSystemLocked() {
    if (!system_root_)
        return;
    lv_obj_delete(system_root_);
    system_root_ = system_title_ = nullptr;
    system_revision_ = 0;
    lv_obj_remove_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
}

void S31LearningDisplay::ShowSystemLocked(const char* content, SystemPage page) {
    ClearLocked();
    if (page != SystemPage::General) {
        auto* screen = lv_display_get_screen_active(display_);
        system_root_ = lv_obj_create(screen);
        lv_obj_remove_style_all(system_root_);
        lv_obj_set_size(system_root_, kUiSize, kUiSize);
        lv_obj_set_pos(system_root_, 0, 0);
        lv_obj_set_style_bg_color(system_root_, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(system_root_, LV_OPA_COVER, 0);
        lv_obj_remove_flag(system_root_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(system_root_, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
        lv_obj_add_flag(system_root_, LV_OBJ_FLAG_USER_2);
        lv_obj_move_to_index(system_root_, -1);
        lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        auto row = [this](const char* value, int y, const lv_font_t* font) {
            auto* label = lv_label_create(system_root_);
            lv_obj_set_size(label, kContentSize - 16, lv_font_get_line_height(font) + 1);
            lv_obj_set_pos(label, kContentInset + 8, y);
            lv_obj_set_style_text_font(label, font, 0);
            lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
            lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_CLIP);
            lv_label_set_text(label, value);
            return label;
        };
        auto* font = lv_obj_get_style_text_font(screen, LV_PART_MAIN);
        const bool reconnecting = page == SystemPage::WifiReconnecting;
        if (page == SystemPage::WifiConnecting || reconnecting) {
            lv_obj_add_flag(system_root_, reconnecting ? LV_OBJ_FLAG_USER_1 : LV_OBJ_FLAG_USER_3);
            system_title_ = row(reconnecting ? "正在重连 Wi-Fi" : "正在连接 Wi-Fi", 68, font);
            auto* ssid = row(content, 120, font);
            lv_label_set_long_mode(ssid, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_height(ssid, 4 * lv_font_get_line_height(font));
        } else {
            lv_obj_add_flag(system_root_, LV_OBJ_FLAG_USER_4);
            system_title_ = row("手机连接热点", 56, font);
            const auto* separator = std::strchr(content, '\n');
            const std::string ssid = separator ? std::string(content, separator) : content;
            const char* pin = separator ? separator + 1 : "";
            row(ssid.c_str(), 108, LV_FONT_DEFAULT);
            row("http://192.168.4.1", 149, LV_FONT_DEFAULT);
            row(*pin ? "本地验证码" : "验证码已通过", 190, font);
            if (*pin) {
                row(pin, 246, font);
            }
        }
        WakeForContent();
        lv_obj_invalidate(screen);
        lv_refr_now(display_);
        system_revision_ = s31_display_learning_revision();
        return;
    }
    const auto state = Application::GetInstance().GetDeviceState();
    const bool provisioning = state == kDeviceStateWifiConfiguring;
    system_root_ = lv_obj_create(content_);
    if (provisioning)
        lv_obj_remove_style_all(system_root_);
    lv_obj_set_size(system_root_, kContentSize, kContentSize);
    lv_obj_set_pos(system_root_, 0, 0);
    lv_obj_set_style_pad_all(system_root_, 8, 0);
    lv_obj_set_style_border_width(system_root_, 0, 0);
    lv_obj_set_style_bg_color(system_root_, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(system_root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(system_root_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(system_root_, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    if (provisioning)
        lv_obj_add_flag(system_root_, LV_OBJ_FLAG_USER_2);
    lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    system_title_ = lv_label_create(system_root_);
    lv_obj_set_width(system_title_, kContentSize - 16);
    lv_label_set_long_mode(system_title_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(system_title_, provisioning ? "Wi-Fi 配网" :
                     (system_status_.empty() ? "设备连接" : system_status_.c_str()));
    lv_obj_set_style_text_align(system_title_, LV_TEXT_ALIGN_CENTER, 0);
    if (provisioning) {
        lv_obj_set_pos(system_title_, 0, 2);
        lv_obj_set_height(system_title_, 38);
        lv_label_set_long_mode(system_title_, LV_LABEL_LONG_DOT);
    }
    // Keep the code above long console URLs on the round screen's safe square.
    // The normal 30px Chinese font wraps a full activation paragraph beyond it.
    std::string code, console;
    const std::string_view message(content);
    if (!provisioning && state == kDeviceStateActivating) {
        for (size_t begin = 0; begin < message.size();) {
            const auto end = message.find('\n', begin);
            const auto line = message.substr(begin, end == std::string::npos ? end : end - begin);
            if (line.size() == 6 && line.find_first_not_of("0123456789") == std::string::npos)
                code = line;
            if (line.starts_with("http://") || line.starts_with("https://"))
                console = line.substr(line.find("://") + 3);
            if (end == std::string::npos)
                break;
            begin = end + 1;
        }
    }
    if (!code.empty()) {
        auto label = [this](const char* value, int y, bool compact = false) {
            auto* object = lv_label_create(system_root_);
            lv_obj_set_width(object, kContentSize - 20);
            lv_obj_set_pos(object, 0, y);
            lv_obj_set_style_text_align(object, LV_TEXT_ALIGN_CENTER, 0);
            if (compact) {
                lv_obj_set_style_text_font(object, LV_FONT_DEFAULT, 0);
                lv_label_set_long_mode(object, LV_LABEL_LONG_SCROLL_CIRCULAR);
            }
            lv_label_set_text(object, value);
        };
        label(code.c_str(), 42);
        label(message.find("原智能体") == std::string::npos ? "设备管理输入" : "原智能体绑定", 86);
        label(console.c_str(), 137, true);
        label("BOOT 重播", 171);
        WakeForContent();
        lv_refr_now(display_);
        system_revision_ = s31_display_learning_revision();
        ESP_LOGI(kTag, "Enrollment page queued: revision=%lu",
                 static_cast<unsigned long>(system_revision_));
        return;
    }
    auto* text = lv_label_create(system_root_);
    lv_obj_set_width(text, kContentSize - 20);
    lv_obj_set_pos(text, 0, provisioning ? 54 : 38);
    lv_label_set_long_mode(text, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, 0);
    if (provisioning)
        lv_obj_set_height(text, kContentSize - 16 - 54);
    lv_label_set_text(text, content);
    WakeForContent();
    lv_refr_now(display_);
    system_revision_ = s31_display_learning_revision();
    ESP_LOGI(kTag, "System page queued: revision=%lu",
             static_cast<unsigned long>(system_revision_));
}
void S31LearningDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    if (!lock || education_active_)
        return;
    const auto state = Application::GetInstance().GetDeviceState();
    if (system_root_ &&
        (state == kDeviceStateWifiConfiguring || state == kDeviceStateActivating ||
         lv_obj_has_flag(system_root_, LV_OBJ_FLAG_USER_1))) {
        return;
    }
    ClearLocked();
}

void S31LearningDisplay::SetPowerSaveMode(bool on) {
    DisplayLockGuard lock(this);
    if (on)
        CancelPetLocked();
    if (on) {
        ClearIdleClockLocked();
        pending_expression_ = 0;
    }
    ESP_ERROR_CHECK(s31_display_set_power_save(on));
    screen_sleeping_ = on;
    if (auto* light = Board::GetInstance().GetBacklight()) {
        if (on)
            light->SetBrightness(0);
        else
            light->RestoreBrightness();
    }
}
bool S31LearningDisplay::ShowLearningCard(const std::string& payload) {
    DisplayLockGuard lock(this);
    if (!lock || Application::GetInstance().GetDeviceState() == kDeviceStateUpgrading)
        return false;
    ClearIdleClockLocked();
    CancelPetLocked();
    ClearPreviewLocked();
    ClearSystemLocked();
    if (!learning_.Show(payload, content_))
        return false;
    lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    education_active_ = true;
    WakeForContent();
    lv_refr_now(display_);
    first_card_revision_ = s31_display_learning_revision();
    ESP_LOGI(kTag, "Learning frame queued: revision=%lu",
             static_cast<unsigned long>(s31_display_learning_revision()));
    return true;
}
void S31LearningDisplay::ClearLocked() {
    ClearIdleClockLocked();
    ClearSystemLocked();
    CancelPetLocked();
    ClearPreviewLocked();
    learning_.Clear();
    lv_obj_remove_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    education_active_ = false;
    first_card_revision_ = 0;
}
bool S31LearningDisplay::ClearLearningCard() {
    DisplayLockGuard lock(this);
    if (!lock)
        return false;
    ClearLocked();
    return true;
}
std::string S31LearningDisplay::LearningCardStatus() {
    DisplayLockGuard lock(this);
    if (!lock)
        return "{}";
    auto* status = cJSON_Parse(learning_.Status().c_str());
    if (!status)
        return "{}";
    const auto revision = s31_display_learning_revision();
    cJSON_AddNumberToObject(status, "renderRevision", revision);
    cJSON_AddNumberToObject(status, "presentedRevision", s31_display_presented_revision());
    cJSON_AddNumberToObject(status, "cardRevision", first_card_revision_);
    cJSON_AddNumberToObject(status, "contentX", kContentInset);
    cJSON_AddNumberToObject(status, "contentY", kContentInset);
    cJSON_AddNumberToObject(status, "contentWidth", kContentSize);
    cJSON_AddNumberToObject(status, "contentHeight", kContentSize);
    cJSON_AddBoolToObject(status, "coveredByPet", pet_root_ != nullptr);
    cJSON_AddBoolToObject(
        status, "lcdReady",
        !pet_root_ && learning_.active() && s31_display_has_presented(first_card_revision_));
    cJSON_AddNumberToObject(status, "lcdFlushCount", s31_display_flush_count());
    char* raw = cJSON_PrintUnformatted(status);
    std::string result = raw ? raw : "{}";
    cJSON_free(raw);
    cJSON_Delete(status);
    return result;
}
void S31LearningDisplay::SetLearningAudioCue(uint32_t id, const LearningAudioCue& cue) {
    DisplayLockGuard lock(this);
    if (lock)
        learning_.SetAudioCue(id, cue);
}
void S31LearningDisplay::UpdateLearningAudioProgress(uint32_t id, uint32_t ms) {
    DisplayLockGuard lock(this);
    if (lock)
        learning_.AudioProgress(id, ms);
}
void S31LearningDisplay::FinishLearningAudio(uint32_t id, uint32_t ms) {
    DisplayLockGuard lock(this);
    if (lock)
        learning_.FinishAudio(id, ms);
}
void S31LearningDisplay::StopLearningAudio() {
    DisplayLockGuard lock(this);
    if (lock)
        learning_.StopAudio();
}
bool S31LearningDisplay::SnapshotToJpeg(std::string& data, int quality) {
    constexpr size_t bytes = 360 * 360 * 2;
    auto* pixels =
        static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pixels)
        return false;
    {
        DisplayLockGuard lock(this);
        const uint32_t revision = system_root_       ? system_revision_
                                  : pet_root_        ? pet_first_revision_
                                  : camera_preview_  ? preview_revision_
                                  : idle_clock_root_ ? idle_clock_revision_
                                                     : first_card_revision_;
        if (!lock ||
            ((learning_.active() || camera_preview_ || pet_root_ || system_root_ ||
              idle_clock_root_) &&
             !s31_display_has_presented(revision)) ||
            s31_display_copy_snapshot(pixels, bytes) != ESP_OK) {
            heap_caps_free(pixels);
            return false;
        }
    }
    data.clear();
    const bool ok = image_to_jpeg_cb(
        pixels, bytes, 360, 360, V4L2_PIX_FMT_RGB565, std::clamp(quality, 20, 90),
        [](void* context, size_t, const void* part, size_t len) -> size_t {
            auto* output = static_cast<std::string*>(context);
            if (!part || output->size() + len > 262144)
                return 0;
            output->append(static_cast<const char*>(part), len);
            return len;
        },
        &data);
    heap_caps_free(pixels);
    return ok;
}

void S31LearningDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    auto result = ShowCameraPreview(std::move(image));
    if (!result)
        ESP_LOGW(kTag, "Preview rejected: %s", result.error().c_str());
}

std::expected<void, std::string> S31LearningDisplay::ShowCameraPreview(
    std::unique_ptr<LvglImage> image, unsigned live_frame) {
    if (!image) {
        DisplayLockGuard lock(this);
        if (!lock)
            return std::unexpected("Display lock unavailable");
        ClearPreviewLocked();
        return {};
    }
    auto* source = image->image_dsc();
    if (!source || !source->data || !source->header.w || !source->header.h ||
        source->header.w > 1280 || source->header.h > 720) {
        return std::unexpected("Invalid or oversized preview image");
    }
    // Decode outside the LVGL lock; the LCD/audio continue during JPEG work.
    if (source->header.cf != LV_COLOR_FORMAT_RGB565 && source->data_size >= 2 &&
        source->data[0] == 0xff && source->data[1] == 0xd8) {
        uint8_t* decoded = nullptr;
        size_t bytes = 0, width = 0, height = 0, stride = 0;
        if (source->data_size > 256 * 1024 ||
            jpeg_to_image(source->data, source->data_size, &decoded, &bytes, &width, &height,
                          &stride) != ESP_OK)
            return std::unexpected("Preview JPEG decoding failed or exceeded size limit");
        image = std::make_unique<LvglAllocatedImage>(decoded, bytes, width, height, stride,
                                                     LV_COLOR_FORMAT_RGB565);
        source = image->image_dsc();
    }
    const size_t stride = source->header.stride ? source->header.stride : source->header.w * 2;
    if (!source || !source->data || !source->header.w || !source->header.h ||
        source->header.cf != LV_COLOR_FORMAT_RGB565 || source->header.w > 1280 ||
        source->header.h > 720 || stride < source->header.w * 2 ||
        source->data_size < stride * source->header.h)
        return std::unexpected("Preview RGB565 format, dimensions or stride is invalid");
    const auto [width, height] = s31::PreviewSize(source->header.w, source->header.h);
    auto* resized = static_cast<uint16_t*>(
        heap_caps_malloc(width * height * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!resized)
        return std::unexpected("Cannot allocate panel-sized camera image");
    if (!s31::ResizePreview(source->data, source->data_size, source->header.w, source->header.h,
                            stride, resized, width, height)) {
        heap_caps_free(resized);
        return std::unexpected("Cannot resize camera image to panel pixels");
    }
    image = std::make_unique<LvglAllocatedImage>(resized, width * height * 2, width, height,
                                                 width * 2, LV_COLOR_FORMAT_RGB565);
    source = image->image_dsc();
    DisplayLockGuard lock(this);
    if (!lock)
        return std::unexpected("Display lock unavailable");
    if (!content_)
        return std::unexpected("Display content is not initialized");
    ClearIdleClockLocked();
    auto previous_image = std::move(camera_preview_image_);
    camera_preview_image_ = std::move(image);
    if (!camera_preview_) {
        camera_preview_ = lv_obj_create(lv_display_get_screen_active(display_));
        lv_obj_remove_style_all(camera_preview_);
        lv_obj_set_size(camera_preview_, kUiSize, kUiSize);
        lv_obj_set_pos(camera_preview_, 0, 0);
        lv_obj_remove_flag(camera_preview_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(camera_preview_, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(camera_preview_, LV_OPA_COVER, 0);
        camera_title_ = lv_label_create(camera_preview_);
        lv_obj_set_style_text_color(camera_title_, lv_color_black(), 0);
        lv_obj_align(camera_title_, LV_ALIGN_TOP_MID, 0, 30);
        auto* viewport = lv_obj_create(camera_preview_);
        lv_obj_remove_style_all(viewport);
        lv_obj_set_size(viewport, s31::kPreviewWidth, s31::kPreviewHeight);
        lv_obj_set_pos(viewport, (kUiSize - s31::kPreviewWidth) / 2,
                       (kUiSize - s31::kPreviewHeight) / 2);
        lv_obj_remove_flag(viewport, LV_OBJ_FLAG_SCROLLABLE);
        camera_image_ = lv_image_create(viewport);
        lv_image_set_antialias(camera_image_, false);
    }
    live_frame_ = live_frame;
    if (live_frame)
        lv_label_set_text_fmt(camera_title_, "摄像头 %03u", live_frame % 1000);
    else
        lv_label_set_text(camera_title_, "摄像头预览");
    lv_obj_align(camera_title_, LV_ALIGN_TOP_MID, 0, 30);
    lv_image_set_src(camera_image_, camera_preview_image_->image_dsc());
    lv_obj_center(camera_image_);
    if (previous_image)
        lv_image_cache_drop(previous_image->image_dsc());
    previous_image.reset();
    preview_width_ = source->header.w;
    preview_height_ = source->header.h;
    lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    preview_shown_at_ = lv_tick_get();
    WakeForContent();
    lv_refr_now(display_);
    preview_revision_ = s31_display_learning_revision();
    ESP_LOGI(kTag, "Camera preview centered: %dx%d; revision=%lu", preview_width_, preview_height_,
             static_cast<unsigned long>(preview_revision_));
    return {};
}

void S31LearningDisplay::ClearPreviewLocked() {
    if (!camera_preview_)
        return;
    lv_obj_delete(camera_preview_);
    camera_preview_ = nullptr;
    camera_image_ = nullptr;
    camera_title_ = nullptr;
    live_frame_ = 0;
    lv_image_cache_drop(camera_preview_image_->image_dsc());
    camera_preview_image_.reset();
    preview_revision_ = 0;
    if (learning_.active()) {
        lv_refr_now(display_);
    } else {
        lv_obj_remove_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

std::string S31LearningDisplay::PreviewStatus() {
    DisplayLockGuard lock(this);
    if (!lock)
        return "{}";
    auto* j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "active", camera_preview_ != nullptr);
    cJSON_AddBoolToObject(j, "powerSave", screen_sleeping_);
    if (auto* light = Board::GetInstance().GetBacklight())
        cJSON_AddNumberToObject(j, "brightness", light->brightness());
    cJSON_AddBoolToObject(j, "lcdReady",
                          camera_preview_ && s31_display_has_presented(preview_revision_));
    cJSON_AddNumberToObject(j, "width", preview_width_);
    cJSON_AddNumberToObject(j, "height", preview_height_);
    cJSON_AddNumberToObject(j, "liveFrame", live_frame_);
    cJSON_AddNumberToObject(j, "revision", preview_revision_);
    cJSON_AddNumberToObject(j, "presentedRevision", s31_display_presented_revision());
    char* raw = cJSON_PrintUnformatted(j);
    std::string result = raw ? raw : "{}";
    cJSON_free(raw);
    cJSON_Delete(j);
    return result;
}

void S31LearningDisplay::WakeForContent() {
    // Also reset the board's idle timer; merely turning the panel on leaves
    // stale/queued sleep callbacks able to blank a newly displayed page.
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    SetPowerSaveMode(false);
}

bool S31LearningDisplay::HasActiveContent() {
    DisplayLockGuard lock(this);
    return !lock || camera_preview_ || learning_.active() || pet_root_ || system_root_;
}

bool S31LearningDisplay::SetPetName(const std::string& name) {
    if (name.empty() || name.size() > 48 || name.find_first_not_of(' ') == std::string::npos ||
        std::any_of(name.begin(), name.end(),
                    [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
        return false;
    DisplayLockGuard lock(this);
    if (!lock)
        return false;
    // The parent service owns this preference; do not retain a child's name in NVS.
    pet_name_ = name;
    return true;
}

bool S31LearningDisplay::SetWakeIdentityName(const std::string& name) {
    DisplayLockGuard lock(this);
    if (!lock)
        return false;
    wake_identity_name = name;
    if (status_label_ && !name.empty())
        lv_label_set_text(status_label_, name.c_str());
    return true;
}

void S31LearningDisplay::LoadPetReceipt() {
    if (pet_loaded_)
        return;
    Settings saved("pet-feed");
    const auto receipt = saved.GetString("receipt");
    if (receipt.size() > 33 && receipt[32] == ':') {
        pet_.Restore(receipt.substr(0, 32), receipt.substr(33));
    } else {
        // Migrate the existing two-key receipt on first successful write.
        // Leave those legacy keys untouched for older builds.
        pet_.Restore(saved.GetString("id"), saved.GetString("status"));
    }
    pet_persisted_ = receipt;
    pet_loaded_ = true;
}

bool S31LearningDisplay::PersistPetReceipt() {
    const std::string receipt = pet_.id + ":" + pet_.status;
    if (receipt == pet_persisted_)
        return true;
    nvs_handle_t handle = 0;
    if (nvs_open("pet-feed", NVS_READWRITE, &handle) != ESP_OK)
        return false;
    // One atomic NVS item prevents a new ID inheriting the previous ID's
    // COMPLETED state if power is lost between two separate key writes.
    esp_err_t result = nvs_set_str(handle, "receipt", receipt.c_str());
    if (result == ESP_OK)
        result = nvs_commit(handle);
    nvs_close(handle);
    if (result == ESP_OK)
        pet_persisted_ = receipt;
    return result == ESP_OK;
}

void S31LearningDisplay::ClearPetLocked() {
    pet_gif_.reset();
    if (pet_root_)
        lv_obj_delete(pet_root_);
    pet_root_ = pet_face_ = pet_food_ = nullptr;
    if (learning_.active()) {
        lv_refr_now(display_);
        first_card_revision_ = s31_display_learning_revision();
    } else {
        lv_obj_remove_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void S31LearningDisplay::CancelPetLocked() {
    if (!pet_root_)
        return;
    pet_.Cancel();
    PersistPetReceipt();
    ClearPetLocked();
}

std::string S31LearningDisplay::PetReceiptLocked(const std::string& id, const std::string& status) {
    auto* result = cJSON_CreateObject();
    if (!result)
        return "{\"status\":\"UNKNOWN\"}";
    const bool same = id == pet_.id;
    cJSON_AddStringToObject(result, "status", status.c_str());
    cJSON_AddStringToObject(result, "feedId", id.c_str());
    cJSON_AddStringToObject(result, "petName", pet_name_.c_str());
    cJSON_AddBoolToObject(result, "visible", same && pet_root_);
    cJSON_AddBoolToObject(result, "displayConfirmed", same && pet_display_confirmed_);
    cJSON_AddNumberToObject(result, "renderedFrames", same ? pet_frame_count_ : 0);
    cJSON_AddNumberToObject(result, "firstRevision", same ? pet_first_revision_ : 0);
    cJSON_AddNumberToObject(result, "presentedRevision", s31_display_presented_revision());
    char* raw = cJSON_PrintUnformatted(result);
    std::string value = raw ? raw : "{\"status\":\"UNKNOWN\"}";
    cJSON_free(raw);
    cJSON_Delete(result);
    return value;
}

std::string S31LearningDisplay::PetStatus(const std::string& id, bool cancel) {
    DisplayLockGuard lock(this);
    if (!lock)
        return "{\"status\":\"UNKNOWN\"}";
    LoadPetReceipt();
    if (!sparkbot::PetProgress::ValidId(id) || id != pet_.id)
        return PetReceiptLocked(id, "UNKNOWN");
    if (cancel)
        CancelPetLocked();
    return PetReceiptLocked(id, PersistPetReceipt() ? pet_.Query(id) : "UNKNOWN");
}

std::string S31LearningDisplay::FeedPet(const std::string& id, const std::string& food) {
    DisplayLockGuard lock(this);
    if (!lock)
        return "{\"status\":\"NOT_STARTED\"}";
    LoadPetReceipt();
    if (!sparkbot::PetProgress::ValidId(id))
        return PetReceiptLocked(id, "NOT_STARTED");
    if (id == pet_.id)
        return PetReceiptLocked(id, PersistPetReceipt() ? pet_.Query(id) : "UNKNOWN");
    const auto state = Application::GetInstance().GetDeviceState();
    if (pet_root_ || camera_preview_ ||
        (state != kDeviceStateListening && state != kDeviceStateSpeaking))
        return PetReceiptLocked(id, "NOT_STARTED");
    const uint8_t* icon = nullptr;
    for (const auto& item : sparkbot::pet_assets::foods)
        if (food == item.id)
            icon = item.data->Pixels();
    if (!icon)
        return PetReceiptLocked(id, "NOT_STARTED");
    LvglRawImage raw(const_cast<uint8_t*>(sparkbot::pet_assets::light_gif),
                     sizeof(sparkbot::pet_assets::light_gif));
    auto gif = std::make_unique<LvglGif>(raw.image_dsc());
    if (!gif->IsLoaded())
        return PetReceiptLocked(id, "NOT_STARTED");
    if (!pet_.Start(id, lv_tick_get()) || !PersistPetReceipt()) {
        pet_.status = "NOT_STARTED";
        return PetReceiptLocked(id, "NOT_STARTED");
    }
    // Persist STARTED before the first visible frame. A reboot becomes UNKNOWN,
    // so reconnect/status queries never replay the same food reservation.
    pet_first_revision_ = 0;
    pet_frame_count_ = 0;
    pet_display_confirmed_ = false;
    pet_root_ = lv_obj_create(content_);
    lv_obj_remove_style_all(pet_root_);
    lv_obj_set_size(pet_root_, kContentSize, kContentSize);
    lv_obj_set_style_bg_color(pet_root_, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(pet_root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(pet_root_, LV_OBJ_FLAG_SCROLLABLE);
    pet_face_ = lv_image_create(pet_root_);
    lv_obj_set_pos(pet_face_, 6, 6);
    pet_food_ = lv_image_create(pet_root_);
    pet_food_image_ = {};
    pet_food_image_.header.magic = LV_IMAGE_HEADER_MAGIC;
    pet_food_image_.header.cf = LV_COLOR_FORMAT_ARGB8888;
    pet_food_image_.header.w = pet_food_image_.header.h = 48;
    pet_food_image_.header.stride = 48 * 4;
    pet_food_image_.data = icon;
    pet_food_image_.data_size = 48 * 48 * 4;
    lv_image_set_src(pet_food_, &pet_food_image_);
    lv_obj_set_pos(pet_food_, 102, 202);
    pet_gif_ = std::move(gif);
    pet_gif_->SetFrameCallback([this]() {
        if (pet_face_)
            lv_image_set_src(pet_face_, pet_gif_->image_dsc());
    });
    lv_image_set_src(pet_face_, pet_gif_->image_dsc());
    lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    pet_gif_->Start();
    pet_gif_->SetLoopCount(1);
    WakeForContent();
    const uint32_t before = s31_display_learning_revision();
    lv_refr_now(display_);
    pet_first_revision_ = s31_display_learning_revision();
    if (pet_first_revision_ == before) {
        pet_.status = "NOT_STARTED";
        PersistPetReceipt();
        ClearPetLocked();
    }
    return PetReceiptLocked(id, pet_.status);
}

void S31LearningDisplay::TickPetLocked() {
    const auto state = Application::GetInstance().GetDeviceState();
    if (state != kDeviceStateListening && state != kDeviceStateSpeaking) {
        CancelPetLocked();
        return;
    }
    const uint32_t elapsed = lv_tick_elaps(pet_.began);
    if (elapsed >= sparkbot::pet_assets::duration_ms + 120) {
        // A timer alone is not evidence of display completion.
        if (pet_frame_count_ >= 2 && s31_display_has_presented(pet_first_revision_) &&
            s31_display_has_presented(s31_display_learning_revision())) {
            pet_display_confirmed_ = true;
            RequestExpressionLocked(22);
            pet_.Tick(lv_tick_get(), sparkbot::pet_assets::duration_ms + 120);
            PersistPetReceipt();
            ClearPetLocked();
        } else if (elapsed >= sparkbot::pet_assets::duration_ms + 4000) {
            CancelPetLocked();
        }
    } else if (elapsed >= 760) {
        lv_obj_add_flag(pet_food_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_set_y(pet_food_, 202 - static_cast<int>(elapsed * 54 / 760));
    }
}
