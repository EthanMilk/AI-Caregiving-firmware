#pragma once

#include <expected>
#include "display/lcd_display.h"
// Reuse the existing validated, pin-independent learning widgets.
#include <string>
#include "../esp-sparkbot/learning_view.h"
#include "../esp-sparkbot/pet_progress.h"

class S31LearningDisplay : public LcdDisplay {
public:
    S31LearningDisplay();
    void SetupUI() override;
    bool SetEmotion(const char* emotion) override;
    void SetStatus(const char* status) override;
    void SetChatMessage(const char* role, const char* content) override;
    bool ShowStartupWakeHint(const std::string& content);
    void RemoveChatMessage(const char*, const char*) override {}
    void ClearChatMessages() override;
    void ShowNotification(const char* text, int duration_ms = 3000) override;
    void UpdateStatusBar(bool update_all = false) override;
    void SetPowerSaveMode(bool on) override;
    void SetTheme(Theme* theme) override;
    void SetPreviewImage(std::unique_ptr<LvglImage> image) override;
    std::expected<void, std::string> ShowCameraPreview(std::unique_ptr<LvglImage> image,
                                                       unsigned live_frame = 0);
    std::string PreviewStatus();
    bool HasActiveContent();
    bool ShowLearningCard(const std::string& payload);
    bool ClearLearningCard();
    std::string LearningCardStatus();
    bool SetPetName(const std::string& name);
    bool SetWakeIdentityName(const std::string& name);
    std::string FeedPet(const std::string& id, const std::string& food);
    std::string PetStatus(const std::string& id, bool cancel = false);
    void SetLearningAudioCue(uint32_t id, const LearningAudioCue& cue) override;
    void UpdateLearningAudioProgress(uint32_t id, uint32_t position_ms) override;
    void FinishLearningAudio(uint32_t id, uint32_t position_ms) override;
    void StopLearningAudio() override;
    bool SnapshotToJpeg(std::string& jpeg_data, int quality = 80) override;
    void VoiceReady();
    bool VoiceRetryNotice();
    void VoiceRecognition(uint32_t turn, bool active);
    void VoiceCaption(const char* text, const char* sentence);
    void VoiceReplyNotice(const char* text, const std::string& sentence);
    void ToggleIdleClock();

protected:
    bool Lock(int timeout_ms = 0) override;
    void Unlock() override;

private:
    static constexpr int kUiSize = 360;
    static constexpr int kContentSize = 252;
    static constexpr int kContentInset = (kUiSize - kContentSize) / 2;
    uint16_t* frame_ = nullptr;
    uint16_t* strip_ = nullptr;
    sparkbot::LearningView learning_{kContentSize, true};
    lv_obj_t* content_ = nullptr;
    lv_timer_t* expiry_timer_ = nullptr;
    bool education_active_ = false;
    lv_obj_t* system_root_ = nullptr;
    lv_obj_t* system_title_ = nullptr;
    std::string system_status_;
    uint32_t system_revision_ = 0;
    lv_obj_t* idle_clock_root_ = nullptr;
    lv_obj_t* idle_clock_time_ = nullptr;
    lv_obj_t* idle_clock_date_ = nullptr;
    lv_obj_t* idle_clock_name_ = nullptr;
    std::string idle_clock_value_;
    uint32_t idle_clock_revision_ = 0;
    lv_obj_t* camera_preview_ = nullptr;
    lv_obj_t* camera_image_ = nullptr;
    lv_obj_t* camera_title_ = nullptr;
    unsigned live_frame_ = 0;
    std::unique_ptr<LvglImage> camera_preview_image_;
    uint32_t preview_shown_at_ = 0;
    uint32_t preview_revision_ = 0;
    int preview_width_ = 0, preview_height_ = 0;
    bool screen_sleeping_ = false;
    uint32_t first_card_revision_ = 0;
    std::string pet_name_ = "元仔";
    sparkbot::PetProgress pet_;
    bool pet_loaded_ = false;
    std::string pet_persisted_;
    lv_obj_t* pet_root_ = nullptr;
    lv_obj_t* pet_face_ = nullptr;
    lv_obj_t* pet_food_ = nullptr;
    lv_image_dsc_t pet_food_image_{};
    std::unique_ptr<LvglGif> pet_gif_;
    uint32_t pet_first_revision_ = 0;
    unsigned pet_frame_count_ = 0;
    bool pet_display_confirmed_ = false;
    enum VoicePhase { VoiceOff, VoiceConnecting, VoiceListening, VoiceWaiting, VoiceRetry };
    VoicePhase voice_phase_ = VoiceOff;
    lv_obj_t* voice_root_ = nullptr;
    lv_obj_t* voice_caption_ = nullptr;
    uint32_t voice_start_ = 0, voice_turn_ = 0;
    std::string voice_sentence_;
    uint32_t expression_requested_at_ = 0;
    uint32_t clock_updated_at_ = 0;
    uint8_t shown_expression_ = 0;
    uint8_t pending_expression_ = 0;
    uint8_t last_audio_source_ = 0;
    bool foreground_frame_ = false;
    bool clock_requested_ = false;
    bool HasForegroundPage() const;
    void SetVoicePhaseLocked(VoicePhase phase, const char* caption = "");
    void UpdateVoiceLocked();
    void UpdateIdleClockLocked();
    void RequestExpressionLocked(uint8_t expression);
    static void Flush(lv_display_t* display, const lv_area_t* area, uint8_t* pixels);
    void ClearLocked();
    bool RenderChatMessage(const char* role, const char* content, bool startup_wake_hint);
    enum class SystemPage { General, WifiHotspotSetup, WifiConnecting, WifiReconnecting };
    void ShowSystemLocked(const char* content, SystemPage page);
    void ClearSystemLocked();
    void ClearIdleClockLocked();
    void ClearPreviewLocked();
    void WakeForContent();
    void LoadPetReceipt();
    bool PersistPetReceipt();
    void ClearPetLocked();
    void CancelPetLocked();
    void TickPetLocked();
    std::string PetReceiptLocked(const std::string& id, const std::string& status);
};
