#include "grokbot_display.h"

#include <nvs.h>
#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "lvgl_theme.h"
#include "otto_animations.h"
#include "pet_assets.h"
#include "settings.h"

#include <array>
#include <cstring>
#include <string_view>

namespace {
constexpr const char* kTag = "GrokbotDisplay";
constexpr uint32_t kSinglePlaybackTimeoutMs = 10000;

const char* StateAsset(DeviceState state, bool waiting) {
    switch (state) {
        case kDeviceStateListening:
            return waiting ? "thinking" : "surprised";
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            return "happy";
        case kDeviceStateConnecting:
            return "thinking";
        case kDeviceStateWifiConfiguring:
            return "confused";
        case kDeviceStateAudioTesting:
            return "funny";
        case kDeviceStateFatalError:
            return "shocked";
        default:
            return waiting ? "thinking" : "neutral";
    }
}

const char* EmotionAsset(std::string_view emotion, DeviceState state, bool waiting) {
    if (emotion == "neutral" || emotion == "robot_2" || emotion.empty()) {
        return StateAsset(state, waiting);
    }
    for (const auto& action : sparkbot::kOttoAnimations) {
        if (emotion == action.id) {
            return action.id;
        }
    }
    // Keep system glyphs (including cloud_download) on the normal display path.
    return nullptr;
}

}  // namespace

GrokbotDisplay::~GrokbotDisplay() {
    brightness_ready_.store(false);
    DisplayLockGuard lock(this);
    ClearPetLocked();
    learning_.Clear();
    if (animation_timer_ != nullptr) {
        lv_timer_delete(animation_timer_);
    }
    if (brightness_overlay_ != nullptr) {
        lv_obj_delete(brightness_overlay_);
    }
}

void GrokbotDisplay::SetupUI() {
    if (IsSetupUICalled()) {
        return;
    }
    SpiLcdDisplay::SetupUI();
    DisplayLockGuard lock(this);
    if (!lock) {
        return;
    }
    animation_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            static_cast<GrokbotDisplay*>(lv_timer_get_user_data(timer))->TickLocked();
        },
        100, this);
    if (animation_timer_ == nullptr) {
        ESP_LOGE(kTag, "Could not allocate the animation timer");
        ShowCurrentLocked();
        return;
    }

    // GPIO 46 also enables the speaker PA on this board. Keep that rail on
    // and dim rendered pixels instead of changing the shared pin's PWM duty.
    brightness_overlay_ = lv_obj_create(lv_display_get_layer_sys(display_));
    lv_obj_remove_style_all(brightness_overlay_);
    lv_obj_set_size(brightness_overlay_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(brightness_overlay_, lv_color_black(), 0);
    lv_obj_remove_flag(brightness_overlay_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(brightness_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    ApplyDisplayBrightnessLocked();
    brightness_ready_.store(true);

    // Map local visual resources before network activation. Do not apply speech models here.
    boot_active_ = ShowAssetLocked("winking", true);
    if (boot_active_) {
        boot_started_ = lv_tick_get();
        for (auto* bar : {top_bar_, status_bar_, bottom_bar_}) {
            if (bar != nullptr) {
                lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
            }
        }
        lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, 0);
        ESP_LOGI(kTag, "Local boot animation started (Otto winking, one cycle)");
    } else {
        ESP_LOGW(kTag, "Boot asset unavailable; using the standard display fallback");
        ShowCurrentLocked();
    }
}

bool GrokbotDisplay::ShowAssetLocked(const char* asset, bool single_playback, bool exact_variant) {
    if (emoji_image_ == nullptr || asset == nullptr) {
        return false;
    }
    const bool dark = current_theme_ != nullptr && current_theme_->name() == "dark";
    const std::string filename =
        (dark && !exact_variant ? "dark_" : "") + std::string(asset) + ".gif";
    auto& assets = Assets::GetInstance();
    void* data = nullptr;
    size_t size = 0;
    // Consult the current mapping, not a cached EmojiCollection that an asset update can replace.
    if (!assets.partition_valid() || !assets.GetAssetData(filename, data, size) || size < 13) {
        return false;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    const int width = bytes[6] | (bytes[7] << 8);
    const int height = bytes[8] | (bytes[9] << 8);
    if ((std::memcmp(bytes, "GIF89a", 6) != 0 && std::memcmp(bytes, "GIF87a", 6) != 0) ||
        width == 0 || height == 0 || width > 240 || height > 240 || !(bytes[10] & 0x80)) {
        ESP_LOGW(kTag, "Invalid or oversized GIF: %s", filename.c_str());
        return false;
    }
    if (active_asset_ == filename && active_data_ == data &&
        active_single_playback_ == single_playback && gif_controller_ != nullptr &&
        gif_controller_->IsPlaying()) {
        return true;
    }
    if (gif_controller_ != nullptr) {
        gif_controller_->Stop();
        gif_controller_.reset();
    }
    LvglRawImage image(data, size);
    gif_controller_ = std::make_unique<LvglGif>(image.image_dsc());
    if (!gif_controller_->IsLoaded()) {
        gif_controller_.reset();
        lv_image_set_src(emoji_image_, nullptr);
        active_asset_.clear();
        active_data_ = nullptr;
        return false;
    }
    gif_controller_->SetFrameCallback(
        [this]() { lv_image_set_src(emoji_image_, gif_controller_->image_dsc()); });
    lv_image_set_src(emoji_image_, gif_controller_->image_dsc());
    lv_obj_remove_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
    if (emoji_label_ != nullptr) {
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }
    gif_controller_->Start();
    // Start consumes the Netscape extension; then override its loop setting.
    gif_controller_->SetLoopCount(single_playback ? 1 : 0);
    active_asset_ = filename;
    active_data_ = data;
    active_single_playback_ = single_playback;
    ESP_LOGI(kTag, "Animation: %s", filename.c_str());
    return true;
}

bool GrokbotDisplay::ShowCurrentLocked() {
    const auto state = Application::GetInstance().GetDeviceState();
    if (state == kDeviceStateWifiConfiguring || state == kDeviceStateFatalError ||
        state == kDeviceStateUpgrading) {
        learning_.Clear();
        pet_.Cancel();
        ClearPetLocked();
        if (preview_active_) {
            preview_active_ = false;
            LcdDisplay::SetPreviewImage(nullptr);
        }
    }
    if (pet_root_ != nullptr)
        return true;
    if (learning_.active() && Application::GetInstance().GetDeviceState() != kDeviceStateIdle &&
        Application::GetInstance().GetDeviceState() != kDeviceStateUpgrading) {
        return true;
    }
    if (learning_.active()) {
        learning_.Clear();
    }
    if (Application::GetInstance().GetDeviceState() == kDeviceStateUpgrading) {
        if (preview_active_) {
            preview_active_ = false;
            LcdDisplay::SetPreviewImage(nullptr);
        }
        manual_action_ = false;
        commanded_asset_.clear();
        active_asset_.clear();
        active_data_ = nullptr;
        return LcdDisplay::SetEmotion("cloud_download");
    }
    if (preview_active_) {
        return true;
    }
    if (boot_active_) {
        return ShowAssetLocked("winking", true);
    }
    if (manual_action_ && !commanded_asset_.empty()) {
        return ShowAssetLocked(commanded_asset_.c_str(), true, true);
    }
    const char* asset = EmotionAsset(last_emotion_, Application::GetInstance().GetDeviceState(),
                                     waiting_for_reply_);
    if (asset != nullptr && ShowAssetLocked(asset, manual_action_)) {
        return true;
    }
    active_asset_.clear();
    active_data_ = nullptr;
    // Missing visual resources fall back to the standard text/glyph path.
    return LcdDisplay::SetEmotion(asset == nullptr ? last_emotion_.c_str() : "neutral");
}

void GrokbotDisplay::FinishBootLocked() {
    if (!boot_active_) {
        return;
    }
    boot_active_ = false;
    for (auto* bar : {top_bar_, status_bar_}) {
        if (bar != nullptr) {
            lv_obj_remove_flag(bar, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (bottom_bar_ != nullptr && chat_message_label_ != nullptr && !hide_subtitle_ &&
        lv_label_get_text(chat_message_label_)[0] != '\0') {
        lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, 0);
    ShowCurrentLocked();
    ESP_LOGI(kTag, "Boot animation finished; restored live device state");
}

void GrokbotDisplay::RequestDisplayBrightness(uint8_t brightness) {
    requested_brightness_.store(brightness > 100 ? 100 : brightness);
}

void GrokbotDisplay::ApplyDisplayBrightnessLocked() {
    const auto brightness = requested_brightness_.load();
    const auto opacity = static_cast<lv_opa_t>((100 - brightness) * LV_OPA_COVER / 100);
    lv_obj_set_style_bg_opa(brightness_overlay_, opacity, 0);
    applied_brightness_.store(brightness);
}

void GrokbotDisplay::TickLocked() {
    if (learning_.expired() && pet_root_ == nullptr) {
        learning_.Clear();
        ShowCurrentLocked();
    }
    if (brightness_overlay_ != nullptr &&
        requested_brightness_.load() != applied_brightness_.load()) {
        ApplyDisplayBrightnessLocked();
    }
    if (pet_root_ != nullptr) {
        const auto state = Application::GetInstance().GetDeviceState();
        if (state == kDeviceStateIdle || state == kDeviceStateUpgrading ||
            state == kDeviceStateWifiConfiguring || state == kDeviceStateFatalError) {
            pet_.Cancel();
            ClearPetLocked();
            ShowCurrentLocked();
        } else if (pet_.Tick(lv_tick_get(), sparkbot::pet_assets::duration_ms + 120)) {
            ClearPetLocked();
            ShowCurrentLocked();
        } else {
            const uint32_t elapsed = lv_tick_elaps(pet_.began);
            if (elapsed >= 760) {
                lv_obj_add_flag(pet_food_, LV_OBJ_FLAG_HIDDEN);
            } else {
                const int y = 220 - static_cast<int>(elapsed * 54 / 760);
                lv_obj_set_pos(pet_food_, 96, y - 24);
            }
        }
        return;
    }
    if (preview_active_) {
        return;  // A photo pauses the GIF; that is not an animation completion.
    }
    if (boot_active_) {
        if ((gif_controller_ != nullptr && !gif_controller_->IsPlaying()) ||
            lv_tick_elaps(boot_started_) >= kSinglePlaybackTimeoutMs) {
            FinishBootLocked();
        }
        return;
    }
    if (manual_action_ && ((gif_controller_ != nullptr && !gif_controller_->IsPlaying()) ||
                           lv_tick_elaps(manual_started_) >= kSinglePlaybackTimeoutMs)) {
        manual_action_ = false;
        commanded_asset_.clear();
        last_emotion_ = "neutral";
        ShowCurrentLocked();
    }
}

void GrokbotDisplay::SetStatus(const char* status) {
    DisplayLockGuard lock(this);
    if (!lock) {
        return;
    }
    LvglDisplay::SetStatus(status == nullptr ? "" : status);
    const auto state = Application::GetInstance().GetDeviceState();
    waiting_for_reply_ = false;
    if (state == kDeviceStateWifiConfiguring || state == kDeviceStateUpgrading ||
        state == kDeviceStateFatalError) {
        commanded_asset_.clear();
    }
    if (commanded_asset_.empty()) {
        manual_action_ = false;
    }
    if (state != last_state_) {
        if (commanded_asset_.empty()) {
            last_emotion_ = "neutral";
        }
        last_state_ = state;
    }
    if (boot_active_ && (state == kDeviceStateWifiConfiguring || state == kDeviceStateUpgrading ||
                         state == kDeviceStateFatalError || state == kDeviceStateListening ||
                         state == kDeviceStateSpeaking || state == kDeviceStateNotifying)) {
        FinishBootLocked();
    }
    // Leave upgrade glyphs visible while Assets::Download unmaps the old resource pack.
    if (!boot_active_) {
        ShowCurrentLocked();
    }
}

bool GrokbotDisplay::SetEmotion(const char* emotion) {
    if (emotion == nullptr) {
        return false;
    }
    DisplayLockGuard lock(this);
    if (!lock) {
        return false;
    }
    const bool system_glyph = EmotionAsset(emotion, kDeviceStateIdle, false) == nullptr;
    if (!commanded_asset_.empty() && !system_glyph) {
        return true;  // A spoken animation command gets its full cycle before normal emotions
                      // resume.
    }
    commanded_asset_.clear();
    last_emotion_ = emotion;
    manual_action_ = false;
    if (system_glyph) {
        learning_.Clear();
        pet_.Cancel();
        ClearPetLocked();
        FinishBootLocked();
        if (preview_active_) {
            preview_active_ = false;
            LcdDisplay::SetPreviewImage(nullptr);
        }
    }
    return ShowCurrentLocked();
}

void GrokbotDisplay::SetChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    if (!lock) {
        return;
    }
    LcdDisplay::SetChatMessage(role == nullptr ? "system" : role,
                               content == nullptr ? "" : content);
    if (boot_active_ && bottom_bar_ != nullptr) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
    if (role == nullptr || content == nullptr || content[0] == '\0') {
        return;
    }
    const auto state = Application::GetInstance().GetDeviceState();
    if (std::strcmp(role, "user") == 0 &&
        (state == kDeviceStateListening || state == kDeviceStateIdle)) {
        waiting_for_reply_ = true;
        if (commanded_asset_.empty()) {
            manual_action_ = false;
            last_emotion_ = "neutral";
        }
        FinishBootLocked();
#if CONFIG_LANGUAGE_ZH_CN || CONFIG_LANGUAGE_ZH_TW
        LvglDisplay::SetStatus("思考中...");
#else
        LvglDisplay::SetStatus("Thinking...");
#endif
        ShowCurrentLocked();
    } else if (std::strcmp(role, "assistant") == 0) {
        waiting_for_reply_ = false;
        ShowCurrentLocked();
    }
}

void GrokbotDisplay::SetTheme(Theme* theme) {
    if (theme == nullptr) {
        return;
    }
    DisplayLockGuard lock(this);
    if (!lock) {
        return;
    }
    LcdDisplay::SetTheme(theme);
    active_asset_.clear();
    ShowCurrentLocked();
}

void GrokbotDisplay::ShowNotification(const char* notification, int duration_ms) {
    DisplayLockGuard lock(this);
    if (!lock) {
        return;
    }
    if (Application::GetInstance().GetDeviceState() == kDeviceStateWifiConfiguring) {
        FinishBootLocked();
    }
    LvglDisplay::ShowNotification(notification == nullptr ? "" : notification, duration_ms);
}

void GrokbotDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    DisplayLockGuard lock(this);
    if (!lock) {
        return;
    }
    if (image != nullptr) {
        pet_.Cancel();
        ClearPetLocked();
        learning_.Clear();
        FinishBootLocked();
    }
    preview_active_ = image != nullptr;
    LcdDisplay::SetPreviewImage(std::move(image));
    if (!preview_active_) {
        manual_started_ = lv_tick_get();
        if (gif_controller_ != nullptr) {
            gif_controller_->SetLoopCount(manual_action_ ? 1 : 0);
        }
        ShowCurrentLocked();
    }
}

bool GrokbotDisplay::ShowLearningCard(const std::string& payload) {
    DisplayLockGuard lock(this);
    if (!lock || preview_active_ ||
        Application::GetInstance().GetDeviceState() == kDeviceStateUpgrading) {
        return false;
    }
    FinishBootLocked();
    pet_.Cancel();
    ClearPetLocked();
    if (!learning_.Show(payload, lv_screen_active())) {
        return false;
    }
    if (gif_controller_ != nullptr) {
        gif_controller_->Stop();
    }
    if (brightness_overlay_ != nullptr) {
        lv_obj_move_foreground(brightness_overlay_);
    }
    return true;
}

bool GrokbotDisplay::ClearLearningCard() {
    DisplayLockGuard lock(this);
    if (!lock) {
        return false;
    }
    learning_.Clear();
    return ShowCurrentLocked();
}

std::string GrokbotDisplay::LearningCardStatus() {
    DisplayLockGuard lock(this);
    return lock ? learning_.Status() : "{}";
}

void GrokbotDisplay::SetLearningAudioCue(uint32_t id, const LearningAudioCue& cue) {
    DisplayLockGuard lock(this);
    if (lock)
        learning_.SetAudioCue(id, cue);
}
void GrokbotDisplay::UpdateLearningAudioProgress(uint32_t id, uint32_t position_ms) {
    DisplayLockGuard lock(this);
    if (lock)
        learning_.AudioProgress(id, position_ms);
}
void GrokbotDisplay::FinishLearningAudio(uint32_t id, uint32_t position_ms) {
    DisplayLockGuard lock(this);
    if (lock)
        learning_.FinishAudio(id, position_ms);
}
void GrokbotDisplay::StopLearningAudio() {
    DisplayLockGuard lock(this);
    if (lock)
        learning_.StopAudio();
}

void GrokbotDisplay::PreviewNextAction() {
    DisplayLockGuard lock(this);
    if (!lock || preview_active_ ||
        Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        return;
    }
    FinishBootLocked();
    waiting_for_reply_ = false;
    commanded_asset_.clear();
    const char* action =
        sparkbot::kOttoAnimations[next_action_++ % sparkbot::kOttoAnimations.size()].id;
    active_asset_.clear();
    if (ShowAssetLocked(action, true)) {
        last_emotion_ = action;
        manual_action_ = true;
        manual_started_ = lv_tick_get();
    }
}

bool GrokbotDisplay::PlayAnimation(const std::string& command) {
    const std::string asset = sparkbot::ResolveOttoAnimation(command);
    if (asset.empty()) {
        return false;
    }
    DisplayLockGuard lock(this);
    const auto state = Application::GetInstance().GetDeviceState();
    if (!lock || preview_active_ || state == kDeviceStateUpgrading ||
        state == kDeviceStateWifiConfiguring || state == kDeviceStateFatalError) {
        return false;
    }
    learning_.Clear();
    pet_.Cancel();
    ClearPetLocked();
    FinishBootLocked();
    active_asset_.clear();  // Repeating the same command must replay it from the beginning.
    if (!ShowAssetLocked(asset.c_str(), true, true)) {
        commanded_asset_.clear();
        manual_action_ = false;
        ShowCurrentLocked();
        return false;
    }
    commanded_asset_ = asset;
    manual_action_ = true;
    manual_started_ = lv_tick_get();
    return true;
}

bool GrokbotDisplay::ResumeAutomaticAnimation() {
    DisplayLockGuard lock(this);
    if (!lock) {
        return false;
    }
    learning_.Clear();
    pet_.Cancel();
    ClearPetLocked();
    commanded_asset_.clear();
    manual_action_ = false;
    last_emotion_ = "neutral";
    FinishBootLocked();
    return ShowCurrentLocked();
}

void GrokbotDisplay::LoadPetReceipt() {
    if (pet_loaded_)
        return;
    Settings saved("pet-feed");
    pet_.Restore(saved.GetString("id"), saved.GetString("status"));
    pet_persisted_ = pet_.id + ":" + pet_.status;
    pet_loaded_ = true;
}

bool GrokbotDisplay::PersistPetReceipt() {
    const std::string receipt = pet_.id + ":" + pet_.status;
    if (receipt == pet_persisted_)
        return true;
    nvs_handle_t handle = 0;
    if (nvs_open("pet-feed", NVS_READWRITE, &handle) != ESP_OK)
        return false;
    esp_err_t result = nvs_set_str(handle, "id", pet_.id.c_str());
    if (result == ESP_OK)
        result = nvs_set_str(handle, "status", pet_.status.c_str());
    if (result == ESP_OK)
        result = nvs_commit(handle);
    nvs_close(handle);
    if (result == ESP_OK)
        pet_persisted_ = receipt;
    return result == ESP_OK;
}

void GrokbotDisplay::ClearPetLocked() {
    pet_gif_.reset();
    if (pet_root_ != nullptr)
        lv_obj_delete(pet_root_);
    pet_root_ = pet_face_ = pet_food_ = nullptr;
}

std::string GrokbotDisplay::PetStatus(const std::string& id, bool cancel) {
    if (!sparkbot::PetProgress::ValidId(id))
        return "UNKNOWN";
    DisplayLockGuard lock(this);
    if (!lock)
        return "UNKNOWN";
    LoadPetReceipt();
    if (id != pet_.id)
        return "UNKNOWN";
    if (cancel) {
        pet_.Cancel();
        ClearPetLocked();
        ShowCurrentLocked();
    }
    if (!PersistPetReceipt())
        return "UNKNOWN";
    return pet_.Query(id);
}

std::string GrokbotDisplay::FeedPet(const std::string& id, const std::string& food) {
    if (!sparkbot::PetProgress::ValidId(id))
        return "NOT_STARTED";
    const uint8_t* icon = nullptr;
    for (const auto& item : sparkbot::pet_assets::foods)
        if (food == item.id)
            icon = item.data;
    if (icon == nullptr)
        return "NOT_STARTED";
    DisplayLockGuard lock(this);
    if (!lock)
        return "NOT_STARTED";
    LoadPetReceipt();
    if (id == pet_.id)
        return pet_.Query(id);
    const auto state = Application::GetInstance().GetDeviceState();
    if (pet_root_ != nullptr || preview_active_ ||
        (state != kDeviceStateListening && state != kDeviceStateSpeaking))
        return "NOT_STARTED";
    const bool dark = current_theme_ != nullptr && current_theme_->name() == "dark";
    auto* data = dark ? sparkbot::pet_assets::dark_gif : sparkbot::pet_assets::light_gif;
    const size_t size =
        dark ? sizeof(sparkbot::pet_assets::dark_gif) : sizeof(sparkbot::pet_assets::light_gif);
    LvglRawImage raw(const_cast<uint8_t*>(data), size);
    auto gif = std::make_unique<LvglGif>(raw.image_dsc());
    if (!gif->IsLoaded())
        return "NOT_STARTED";
    // Commit before showing the first frame. After a power loss this becomes
    // UNKNOWN and requires reconciliation, instead of replaying the same food.
    if (!pet_.Start(id, lv_tick_get()) || !PersistPetReceipt()) {
        pet_.status = "NOT_STARTED";
        return "NOT_STARTED";
    }
    FinishBootLocked();
    if (gif_controller_ != nullptr)
        gif_controller_->Pause();
    pet_root_ = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(pet_root_);
    lv_obj_set_size(pet_root_, 240, 240);
    lv_obj_set_style_bg_color(pet_root_, dark ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_bg_opa(pet_root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(pet_root_, LV_OBJ_FLAG_SCROLLABLE);
    pet_face_ = lv_image_create(pet_root_);
    pet_food_ = lv_image_create(pet_root_);
    pet_food_image_ = {};
    pet_food_image_.header.magic = LV_IMAGE_HEADER_MAGIC;
    pet_food_image_.header.cf = LV_COLOR_FORMAT_ARGB8888;
    pet_food_image_.header.w = pet_food_image_.header.h = 48;
    pet_food_image_.header.stride = 48 * 4;
    pet_food_image_.data = icon;
    pet_food_image_.data_size = 48 * 48 * 4;
    lv_image_set_src(pet_food_, &pet_food_image_);
    lv_obj_set_pos(pet_food_, 96, 196);
    pet_gif_ = std::move(gif);
    pet_gif_->SetFrameCallback([this]() {
        if (pet_face_ != nullptr)
            lv_image_set_src(pet_face_, pet_gif_->image_dsc());
    });
    lv_image_set_src(pet_face_, pet_gif_->image_dsc());
    pet_gif_->Start();
    pet_gif_->SetLoopCount(1);
    return pet_.status;
}
