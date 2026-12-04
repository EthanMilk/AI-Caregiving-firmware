#pragma once

#include "device_state.h"
#include "display/lcd_display.h"
#include "learning_view.h"
#include "pet_progress.h"

#include <atomic>
#include <string>

// ESP-SparkBot's Otto face, retaining its shared-power display brightness control.
class GrokbotDisplay : public SpiLcdDisplay {
public:
    using SpiLcdDisplay::SpiLcdDisplay;
    ~GrokbotDisplay() override;

    void SetupUI() override;
    void SetStatus(const char* status) override;
    bool SetEmotion(const char* emotion) override;
    void SetChatMessage(const char* role, const char* content) override;
    void SetTheme(Theme* theme) override;
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    void SetPreviewImage(std::unique_ptr<LvglImage> image) override;

    void PreviewNextAction();
    bool PlayAnimation(const std::string& command);
    bool ResumeAutomaticAnimation();
    bool ShowLearningCard(const std::string& payload);
    bool ClearLearningCard();
    std::string LearningCardStatus();
    void SetLearningAudioCue(uint32_t id, const LearningAudioCue& cue) override;
    void UpdateLearningAudioProgress(uint32_t id, uint32_t position_ms) override;
    void FinishLearningAudio(uint32_t id, uint32_t position_ms) override;
    void StopLearningAudio() override;
    std::string FeedPet(const std::string& id, const std::string& food);
    std::string PetStatus(const std::string& id, bool cancel = false);

    // Timer callbacks only publish a value; LVGL applies it on its own task.
    void RequestDisplayBrightness(uint8_t brightness);
    bool SupportsDisplayBrightness() const { return brightness_ready_.load(); }
    uint8_t display_brightness() const { return applied_brightness_.load(); }

private:
    const char* IdleClockFormat() const override { return "%Y-%m-%d %H:%M"; }
    lv_timer_t* animation_timer_ = nullptr;
    lv_obj_t* brightness_overlay_ = nullptr;
    std::atomic<uint8_t> requested_brightness_{75};
    std::atomic<uint8_t> applied_brightness_{100};
    std::atomic<bool> brightness_ready_{false};
    std::string active_asset_;
    std::string last_emotion_ = "neutral";
    std::string commanded_asset_;
    const void* active_data_ = nullptr;
    DeviceState last_state_ = kDeviceStateUnknown;
    bool boot_active_ = false;
    bool waiting_for_reply_ = false;
    bool manual_action_ = false;
    bool preview_active_ = false;
    bool active_single_playback_ = false;
    uint32_t boot_started_ = 0;
    uint32_t manual_started_ = 0;
    size_t next_action_ = 0;
    sparkbot::LearningView learning_;
    sparkbot::PetProgress pet_;
    bool pet_loaded_ = false;
    std::string pet_persisted_;
    lv_obj_t* pet_root_ = nullptr;
    lv_obj_t* pet_face_ = nullptr;
    lv_obj_t* pet_food_ = nullptr;
    lv_image_dsc_t pet_food_image_{};
    std::unique_ptr<LvglGif> pet_gif_;
    void ClearPetLocked();
    void LoadPetReceipt();
    bool PersistPetReceipt();

    // All helpers run with the recursive LVGL display lock held.
    bool ShowAssetLocked(const char* asset, bool single_playback = false,
                         bool exact_variant = false);
    bool ShowCurrentLocked();
    void FinishBootLocked();
    void ApplyDisplayBrightnessLocked();
    void TickLocked();
};
