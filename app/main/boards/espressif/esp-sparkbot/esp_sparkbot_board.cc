#include "application.h"
#include "button.h"
#include "codecs/es8311_audio_codec.h"
#include "config.h"
#include "duplex_reference.h"
#include "grokbot_display.h"
#include "mcp_server.h"
#include "otto_animations.h"
#include "offline_starter.h"
#include "playback_reference.h"
#include "settings.h"
#include "signal_level.h"
#include "wifi_board.h"

#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <driver/uart.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <mbedtls/base64.h>
#include <freertos/semphr.h>
#include <atomic>
#include <cstring>

#include "esp_video.h"

#define TAG "esp_sparkbot"

// Preserve the original shared PA/backlight enable line. Dimming must never
// gate the speaker power or reconfigure a camera LEDC timer/channel.
class SparkBotDisplayBacklight : public Backlight {
public:
    explicit SparkBotDisplayBacklight(GrokbotDisplay* display) : display_(display) {
        ESP_ERROR_CHECK(gpio_set_direction(DISPLAY_BACKLIGHT_PIN, GPIO_MODE_OUTPUT));
        ESP_ERROR_CHECK(
            gpio_set_level(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT ? 0 : 1));
    }

protected:
    void SetBrightnessImpl(uint8_t brightness) override {
        display_->RequestDisplayBrightness(brightness);
    }

private:
    GrokbotDisplay* display_;
};

class SparkBotEs8311AudioCodec : public Es8311AudioCodec {
private:
    SparkBotPlaybackReference<AUDIO_CODEC_DMA_DESC_NUM * AUDIO_CODEC_DMA_FRAME_NUM> reference_;
    SparkBotDuplexReference<AUDIO_CODEC_DMA_FRAME_NUM, AUDIO_CODEC_DMA_DESC_NUM + 2>
        duplex_reference_;
    SemaphoreHandle_t capture_ready_ = nullptr;
    std::vector<int16_t> microphone_;
    bool dma_reference_ = false;
    std::atomic<bool> synchronized_capture_{false};
    AudioSignalLevel microphone_level_;
    int64_t level_log_time_ = 0;

    static bool PlaybackSent(i2s_chan_handle_t, i2s_event_data_t* event, void* context);
    static bool MicrophoneReceived(i2s_chan_handle_t, i2s_event_data_t* event, void* context);

public:
    SparkBotEs8311AudioCodec(void* i2c_master_handle, i2c_port_t i2c_port, int input_sample_rate,
                             int output_sample_rate, gpio_num_t mclk, gpio_num_t bclk,
                             gpio_num_t ws, gpio_num_t dout, gpio_num_t din, gpio_num_t pa_pin,
                             uint8_t es8311_addr, bool use_mclk = true)
        : Es8311AudioCodec(i2c_master_handle, i2c_port, input_sample_rate, output_sample_rate, mclk,
                           bclk, ws, dout, din, pa_pin, es8311_addr, use_mclk) {
#if CONFIG_USE_DEVICE_AEC
        // ES8311 capture stays physically mono. Only the AFE sees MR data;
        // never change the shared PA/backlight pin or the codec I2S layout.
        input_reference_ = true;
        microphone_.reserve(160);
        i2s_event_callbacks_t callbacks = {};
        callbacks.on_sent = PlaybackSent;
        // The base codec starts TX in its constructor. IDF requires it stopped
        // while callbacks are registered; no audio task exists at this point.
        esp_err_t reference_status = i2s_channel_disable(tx_handle_);
        if (reference_status == ESP_OK) {
            reference_status = i2s_channel_register_event_callback(tx_handle_, &callbacks, this);
            ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
        }
        dma_reference_ = reference_status == ESP_OK;
        ESP_LOGI(TAG, "Playback reference: %s",
                 dma_reference_ ? "DMA synchronous" : "software fallback");
        if (!dma_reference_)
            ESP_LOGW(TAG, "Playback reference setup: %s", esp_err_to_name(reference_status));
        if (dma_reference_) {
            capture_ready_ = xSemaphoreCreateBinary();
            if (capture_ready_ != nullptr) {
                callbacks = {};
                callbacks.on_recv = MicrophoneReceived;
                esp_err_t capture_status = i2s_channel_disable(rx_handle_);
                if (capture_status == ESP_OK) {
                    capture_status =
                        i2s_channel_register_event_callback(rx_handle_, &callbacks, this);
                    synchronized_capture_ = capture_status == ESP_OK;
                    ESP_ERROR_CHECK(i2s_channel_enable(rx_handle_));
                }
                if (!synchronized_capture_)
                    ESP_LOGW(TAG, "Synchronized capture unavailable: %s",
                             esp_err_to_name(capture_status));
            }
        }
        ESP_LOGI(TAG, "AEC capture pairing: %s",
                 synchronized_capture_ ? "shared DMA clock" : "FIFO fallback");
#endif
    }

    int input_channels() const override { return input_reference_ ? 2 : 1; }
    // This board still leaks playback into VAD, even with a DMA reference.
    // Keep continuous capture/AEC, but let recognized speech confirm a new
    // command before canceling playback; raw VAD must not cut off the reply.
    bool supports_vad_interrupt() const override { return false; }
    float wake_word_max_gain() const override { return 4.0f; }
    bool use_wake_word_frontend() const override { return true; }
    int wake_word_compression_gain_db() const override { return 24; }
    bool use_fixed_wake_word_gain() const override { return true; }
    bool use_wake_word_noise_suppression() const override { return false; }

    bool InputData(std::vector<int16_t>& data) override {
        if (!input_reference_) {
            return Es8311AudioCodec::InputData(data);
        }
        microphone_.resize(data.size() / 2);
        if (synchronized_capture_) {
            // The ADC/DAC callbacks retain a short, bounded history. Wait only
            // in the capture task for the matching TX block (at most 30 ms).
            const TickType_t started = xTaskGetTickCount();
            while (!duplex_reference_.Read(data.data(), microphone_.size())) {
                const TickType_t elapsed = xTaskGetTickCount() - started;
                if (elapsed >= pdMS_TO_TICKS(30)) {
                    if (!duplex_reference_.Read(data.data(), microphone_.size(), true))
                        return false;
                    break;
                }
                xSemaphoreTake(capture_ready_, pdMS_TO_TICKS(30) - elapsed);
            }
            for (size_t i = 0; i < microphone_.size(); ++i)
                microphone_[i] = data[2 * i];
        } else {
            if (!Es8311AudioCodec::InputData(microphone_))
                return false;
            reference_.Interleave(microphone_.data(), data.data(), microphone_.size());
        }
        microphone_level_.Add(microphone_.data(), microphone_.size());
        const int64_t now = esp_timer_get_time();
        if (now - level_log_time_ >= 10000000) {
            ESP_LOGI(TAG, "Microphone capture: samples=%llu mean_abs=%lu peak=%lu clipped=%lu",
                     static_cast<unsigned long long>(microphone_level_.samples()),
                     static_cast<unsigned long>(microphone_level_.mean_abs()),
                     static_cast<unsigned long>(microphone_level_.peak()),
                     static_cast<unsigned long>(microphone_level_.clipped()));
            microphone_level_.Reset();
            if (synchronized_capture_) {
                const auto stats = duplex_reference_.TakeStatistics();
                ESP_LOGI(TAG,
                         "AEC reference pairing: samples=%lu missing=%lu dropped=%lu invalid=%lu",
                         static_cast<unsigned long>(stats.read_samples),
                         static_cast<unsigned long>(stats.missing_reference_samples),
                         static_cast<unsigned long>(stats.microphone_dropped),
                         static_cast<unsigned long>(stats.invalid_blocks));
            }
            level_log_time_ = now;
        }
        return true;
    }

    void EnableInput(bool enable) override {
        if (enable == input_enabled_)
            return;
        if (!enable && synchronized_capture_)
            duplex_reference_.EnableCapture(false);
        Es8311AudioCodec::EnableInput(enable);
        if (enable && synchronized_capture_)
            duplex_reference_.EnableCapture(true);
    }

    void OutputData(std::vector<int16_t>& data) override {
        if (input_reference_ && !dma_reference_ && output_enabled_) {
            reference_.Push(data.data(), data.size());
        }
        Es8311AudioCodec::OutputData(data);
    }

    void EnableOutput(bool enable) override {
        if (enable == output_enabled_) {
            return;
        }
        if (enable) {
            Es8311AudioCodec::EnableOutput(enable);
        } else {
            // Nothing todo because the display io and PA io conflict
        }
    }
};

// Strong out-of-line definitions keep Xtensa IRAM literals with their ISR,
// rather than in a weak class-inline COMDAT section after the caller.
bool IRAM_ATTR SparkBotEs8311AudioCodec::PlaybackSent(i2s_chan_handle_t, i2s_event_data_t* event,
                                                      void* context) {
    auto* codec = static_cast<SparkBotEs8311AudioCodec*>(context);
    if (event->dma_buf != nullptr && event->size > 0) {
        const auto* samples = static_cast<const int16_t*>(event->dma_buf);
        const size_t count = event->size / sizeof(int16_t);
        if (codec->synchronized_capture_) {
            codec->duplex_reference_.PushPlaybackFromISR(samples, count, esp_timer_get_time());
            BaseType_t woken = pdFALSE;
            xSemaphoreGiveFromISR(codec->capture_ready_, &woken);
            return woken == pdTRUE;
        }
        codec->reference_.PushFromISR(samples, count);
    }
    return false;
}

bool IRAM_ATTR SparkBotEs8311AudioCodec::MicrophoneReceived(i2s_chan_handle_t,
                                                            i2s_event_data_t* event,
                                                            void* context) {
    auto* codec = static_cast<SparkBotEs8311AudioCodec*>(context);
    if (!codec->synchronized_capture_ || event->dma_buf == nullptr || event->size == 0)
        return false;
    codec->duplex_reference_.PushMicrophoneFromISR(static_cast<const int16_t*>(event->dma_buf),
                                                   event->size / sizeof(int16_t),
                                                   esp_timer_get_time());
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(codec->capture_ready_, &woken);
    return woken == pdTRUE;
}

class EspSparkBot : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Button boot_button_;
    GrokbotDisplay* display_;
    EspVideo* camera_;
    sparkbot::OfflineStarter offline_;
    bool OfflineVisible() {
        if (!offline_.active())
            return false;
        auto raw = display_->LearningCardStatus();
        auto* status = cJSON_Parse(raw.c_str());
        auto* id = status ? cJSON_GetObjectItem(status, "cardId") : nullptr;
        const bool visible =
            cJSON_IsString(id) && std::string_view(id->valuestring).starts_with("offline-");
        cJSON_Delete(status);
        if (!visible)
            offline_.Stop();
        return visible;
    }
    void ShowOffline(bool next_item = false, bool next_page = false) {
        auto payload = offline_.Open(next_item, next_page);
        if (payload.empty()) {
            display_->ShowNotification("需联网更新离线学习许可");
            return;
        }
        display_->ShowLearningCard(payload);
    }
    light_mode_t light_mode_ = LIGHT_MODE_ALWAYS_ON;

    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags =
                {
                    .enable_internal_pullup = 1,
                },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI_GPIO;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_CLK_GPIO;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            Application::GetInstance().Schedule([this] {
                auto& app = Application::GetInstance();
                if (OfflineVisible() && (app.GetDeviceState() == kDeviceStateIdle ||
                                         app.GetDeviceState() == kDeviceStateWifiConfiguring)) {
                    ShowOffline(false, true);
                    return;
                }
                offline_.Stop();
                if (app.GetDeviceState() == kDeviceStateStarting) {
                    EnterWifiConfigMode();
                    return;
                }
                app.ToggleChatState();
            });
        });
        boot_button_.OnDoubleClick([this]() {
            Application::GetInstance().Schedule([this]() {
                if (OfflineVisible())
                    ShowOffline(true);
                else
                    display_->PreviewNextAction();
            });
        });
        boot_button_.OnLongPress([this] {
            Application::GetInstance().Schedule([this] {
                const auto state = Application::GetInstance().GetDeviceState();
                if (state != kDeviceStateIdle && state != kDeviceStateWifiConfiguring)
                    return;
                if (OfflineVisible()) {
                    offline_.Stop();
                    display_->ClearLearningCard();
                } else
                    ShowOffline();
            });
        });
    }

    void InitializeDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_GPIO;
        io_config.dc_gpio_num = DISPLAY_DC_GPIO;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片
        ESP_LOGD(TAG, "Install LCD driver");

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_disp_on_off(panel, true);
        display_ = new GrokbotDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                      DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                      DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeCamera() {
        // DVP pin configuration
        static esp_cam_ctlr_dvp_pin_config_t dvp_pin_config = {
            .data_width = CAM_CTLR_DATA_WIDTH_8,
            .data_io =
                {
                    [0] = SPARKBOT_CAMERA_D0,
                    [1] = SPARKBOT_CAMERA_D1,
                    [2] = SPARKBOT_CAMERA_D2,
                    [3] = SPARKBOT_CAMERA_D3,
                    [4] = SPARKBOT_CAMERA_D4,
                    [5] = SPARKBOT_CAMERA_D5,
                    [6] = SPARKBOT_CAMERA_D6,
                    [7] = SPARKBOT_CAMERA_D7,
                },
            .vsync_io = SPARKBOT_CAMERA_VSYNC,
            .de_io = SPARKBOT_CAMERA_HSYNC,
            .pclk_io = SPARKBOT_CAMERA_PCLK,
            .xclk_io = SPARKBOT_CAMERA_XCLK,
        };

        // 复用 I2C 总线
        esp_video_init_sccb_config_t sccb_config = {
            .init_sccb = false,      // 不初始化新的 SCCB，使用现有的 I2C 总线
            .i2c_handle = i2c_bus_,  // 使用现有的 I2C 总线句柄
            .freq = 100000,          // 100kHz
        };

        // DVP configuration
        esp_video_init_dvp_config_t dvp_config = {
            .sccb_config = sccb_config,
            .reset_pin = SPARKBOT_CAMERA_RESET,
            .pwdn_pin = SPARKBOT_CAMERA_PWDN,
            .dvp_pin = dvp_pin_config,
            .xclk_freq = SPARKBOT_CAMERA_XCLK_FREQ,
        };

        // Main video configuration
        esp_video_init_config_t video_config = {
            .dvp = &dvp_config,
        };

        camera_ = new EspVideo(video_config);

        Settings settings("sparkbot", false);
        // 考虑到部分复刻使用了不可动摄像头的设计，默认启用翻转
        bool camera_flipped = static_cast<bool>(settings.GetInt("camera-flipped", 1));
        camera_->SetHMirror(camera_flipped);
        camera_->SetVFlip(camera_flipped);
    }

    /*
        ESP-SparkBot 的底座
        https://gitee.com/esp-friends/esp_sparkbot/tree/master/example/tank/c2_tracked_chassis
    */
    void InitializeEchoUart() {
        uart_config_t uart_config = {
            .baud_rate = ECHO_UART_BAUD_RATE,
            .data_bits = UART_DATA_8_BITS,
            .parity = UART_PARITY_DISABLE,
            .stop_bits = UART_STOP_BITS_1,
            .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
            .source_clk = UART_SCLK_DEFAULT,
        };
        int intr_alloc_flags = 0;

        ESP_ERROR_CHECK(
            uart_driver_install(ECHO_UART_PORT_NUM, BUF_SIZE * 2, 0, 0, NULL, intr_alloc_flags));
        ESP_ERROR_CHECK(uart_param_config(ECHO_UART_PORT_NUM, &uart_config));
        ESP_ERROR_CHECK(uart_set_pin(ECHO_UART_PORT_NUM, UART_ECHO_TXD, UART_ECHO_RXD,
                                     UART_ECHO_RTS, UART_ECHO_CTS));

        SendUartMessage("w2");
    }

    bool SendUartMessage(const char* command_str) {
        const size_t len = strlen(command_str);
        if (uart_write_bytes(ECHO_UART_PORT_NUM, command_str, len) != static_cast<int>(len)) {
            ESP_LOGW(TAG, "Failed to send chassis command");
            return false;
        }
        ESP_LOGI(TAG, "Sent command: %s", command_str);
        return true;
    }

    void InitializeTools() {
        auto& mcp_server = McpServer::GetInstance();
        mcp_server.AddUserOnlyTool(
            "self.camera.preview_frame", "仅供局域网管理页面获取一帧摄像头画面。", PropertyList(),
            [this](const PropertyList&) -> ToolResult {
                if (!camera_)
                    return std::unexpected("Camera is unavailable");
                display_->ShowNotification("摄像头预览中", 1500);
                auto jpeg = camera_->PreviewFrame();
                if (!jpeg)
                    return std::unexpected(jpeg.error());
                std::string encoded(4 * ((jpeg->size() + 2) / 3) + 1, '\0');
                size_t size = 0;
                if (mbedtls_base64_encode(
                        reinterpret_cast<unsigned char*>(encoded.data()), encoded.size(), &size,
                        reinterpret_cast<const unsigned char*>(jpeg->data()), jpeg->size()) != 0)
                    return std::unexpected("Camera preview encoding failed");
                encoded.resize(size);
                auto* result = cJSON_CreateObject();
                if (!result || !cJSON_AddStringToObject(result, "jpeg", encoded.c_str())) {
                    cJSON_Delete(result);
                    return std::unexpected("Camera preview allocation failed");
                }
                return result;
            });
        mcp_server.AddUserOnlyTool(
            "self.network.reconnect", "Reconnect the existing Wi-Fi without changing its settings.",
            PropertyList(), [](const PropertyList&) -> ToolResult {
                wifi_ap_record_t access_point{};
                if (esp_wifi_sta_get_ap_info(&access_point) != ESP_OK) {
                    return std::unexpected("Wi-Fi station is not connected");
                }
                Application::GetInstance().Schedule([] {
                    const auto result = esp_wifi_disconnect();
                    if (result != ESP_OK) {
                        ESP_LOGW(TAG, "Wi-Fi reconnect request failed: %s", esp_err_to_name(result));
                    }
                });
                return true;
            });
        mcp_server.AddUserOnlyTool(
            "self.education.show_card", "显示由已授权学习服务准备的学习卡片。",
            PropertyList({Property("card", kPropertyTypeString).SetMaxLength(16384)}),
            [this](const PropertyList& properties) -> ToolResult {
                if (!display_->ShowLearningCard(properties["card"].value<std::string>()))
                    return false;
                return display_->LearningCardStatus();
            });
        mcp_server.AddUserOnlyTool(
            "self.education.get_card_status", "读取当前学习页面类型与实际发音播放进度。",
            PropertyList(),
            [this](const PropertyList&) -> ToolResult { return display_->LearningCardStatus(); });
        mcp_server.AddUserOnlyTool(
            "self.education.clear_card", "退出学习页面并恢复原有表情。", PropertyList(),
            [this](const PropertyList&) -> ToolResult { return display_->ClearLearningCard(); });
        mcp_server.AddTool(
            "self.screen.list_animations",
            "列出全部42个Otto表情版本及对应中文指令，包含浅色和深色。", PropertyList(),
            [](const PropertyList&) -> ToolResult {
                CJsonUniquePtr catalogue(cJSON_CreateObject());
                auto* animations =
                    catalogue ? cJSON_AddArrayToObject(catalogue.get(), "animations") : nullptr;
                if (animations == nullptr) {
                    return std::unexpected("Animation catalogue allocation failed");
                }
                for (const auto& animation : sparkbot::kOttoAnimations) {
                    for (const bool dark : {false, true}) {
                        CJsonUniquePtr entry(cJSON_CreateObject());
                        const std::string id = (dark ? "dark_" : "") + std::string(animation.id);
                        const std::string command =
                            (dark ? "深色" : "浅色") + std::string(animation.name);
                        if (!entry || !cJSON_AddStringToObject(entry.get(), "id", id.c_str()) ||
                            !cJSON_AddStringToObject(entry.get(), "command", command.c_str()) ||
                            !cJSON_AddItemToArray(animations, entry.get())) {
                            return std::unexpected("Animation catalogue allocation failed");
                        }
                        entry.release();
                    }
                }
                cJSON_AddStringToObject(catalogue.get(), "resume_command", "恢复自动表情");
                return catalogue.release();
            });
        mcp_server.AddTool(
            "self.screen.play_animation",
            "播放Otto表情一整轮后恢复自动状态。animation接受中文指令（如浅色开心、深色眨眼）或资源I"
            "D。"
            "中文名/ID：待机/neutral、开心/happy、大笑/laughing、搞怪/funny、难过/sad、生气/angry、"
            "哭泣/crying、爱心/loving、害羞/embarrassed、惊讶/surprised、震惊/shocked、思考/"
            "thinking、"
            "眨眼/winking、耍酷/cool、放松/relaxed、美味/delicious、亲亲/kissy、自信/confident、"
            "困倦/sleepy、傻笑/silly、困惑/confused。ID默认浅色，加dark_前缀为深色。"
            "普通对话不必调用此工具；用户要求做表情时调用。",
            PropertyList({Property("animation", kPropertyTypeString).SetMaxLength(64)}),
            [this](const PropertyList& properties) -> ToolResult {
                // The MCP dispatcher schedules tool callbacks onto the application task.
                if (!display_->PlayAnimation(properties["animation"].value<std::string>())) {
                    return std::unexpected(
                        "Unknown animation, screen busy or animation unavailable");
                }
                return true;
            });
        mcp_server.AddTool("self.screen.reset_animation",
                           "恢复自动表情，停止手动表情并随待机、聆听、思考和对话切换。",
                           PropertyList(), [this](const PropertyList&) -> ToolResult {
                               return display_->ResumeAutomaticAnimation();
                           });
        mcp_server.AddTool(
            "self.screen.set_display_brightness",
            "调节屏幕显示亮度（0-100）。使用显示层调暗，保持扬声器供电；不降低背光耗电。",
            PropertyList({Property("brightness", kPropertyTypeInteger, 0, 100)}),
            [this](const PropertyList& properties) -> ToolResult {
                if (!display_->SupportsDisplayBrightness()) {
                    return std::unexpected("Display brightness control is not ready");
                }
                GetBacklight()->SetBrightness(properties["brightness"].value<int>(), true);
                return true;
            });
        mcp_server.AddTool(
            "self.pet.feed", "显示服务端已记账的虚拟投喂，一次约三秒，不改变课程进度。",
            PropertyList({Property("feed_id", kPropertyTypeString).SetMaxLength(32),
                          Property("food", kPropertyTypeString).SetMaxLength(24)}),
            [this](const PropertyList& properties) -> ToolResult {
                const auto state = display_->FeedPet(properties["feed_id"].value<std::string>(),
                                                     properties["food"].value<std::string>());
                auto* result = cJSON_CreateObject();
                cJSON_AddStringToObject(result, "status", state.c_str());
                return result;
            });
        for (const bool cancel : {false, true}) {
            mcp_server.AddTool(
                cancel ? "self.pet.cancel" : "self.pet.status",
                cancel ? "停止当前虚拟投喂并返回真实状态。" : "查询投喂回执，不重新播放。",
                PropertyList({Property("feed_id", kPropertyTypeString).SetMaxLength(32)}),
                [this, cancel](const PropertyList& properties) -> ToolResult {
                    const auto state =
                        display_->PetStatus(properties["feed_id"].value<std::string>(), cancel);
                    auto* result = cJSON_CreateObject();
                    cJSON_AddStringToObject(result, "status", state.c_str());
                    return result;
                });
        }
        // 定义设备的属性
        mcp_server.AddTool("self.chassis.get_light_mode", "获取灯光效果编号", PropertyList(),
                           [this](const PropertyList& properties) -> ReturnValue {
                               if (light_mode_ < 3 || light_mode_ > LIGHT_MODE_SLEEP) {
                                   return 1;
                               } else {
                                   return light_mode_ - 2;
                               }
                           });

        mcp_server.AddTool("self.chassis.go_forward", "前进", PropertyList(),
                           [this](const PropertyList& properties) -> ReturnValue {
                               // On this assembled chassis, negative Y moves toward the front.
                               return SendUartMessage("x0.0 y-0.8");
                           });

        mcp_server.AddTool("self.chassis.go_back", "后退", PropertyList(),
                           [this](const PropertyList& properties) -> ReturnValue {
                               return SendUartMessage("x0.0 y1.0");
                           });

        mcp_server.AddTool("self.chassis.turn_left", "向左转", PropertyList(),
                           [this](const PropertyList& properties) -> ReturnValue {
                               return SendUartMessage("x-1.0 y0.0");
                           });

        mcp_server.AddTool("self.chassis.turn_right", "向右转", PropertyList(),
                           [this](const PropertyList& properties) -> ReturnValue {
                               return SendUartMessage("x1.0 y0.0");
                           });

        mcp_server.AddTool("self.chassis.dance", "跳舞", PropertyList(),
                           [this](const PropertyList& properties) -> ReturnValue {
                               SendUartMessage("d1");
                               light_mode_ = LIGHT_MODE_MAX;
                               return true;
                           });

        mcp_server.AddTool("self.chassis.switch_light_mode", "打开灯光效果",
                           PropertyList({Property("light_mode", kPropertyTypeInteger, 1, 6)}),
                           [this](const PropertyList& properties) -> ToolResult {
                               const int requested = properties["light_mode"].value<int>();
                               if (requested < 1 || requested > 6) {
                                   return std::unexpected("Invalid light mode");
                               }
                               const auto mode = static_cast<light_mode_t>(requested + 2);
                               const char command_str[] = {'w', static_cast<char>('0' + mode),
                                                           '\0'};
                               if (!SendUartMessage(command_str)) {
                                   return std::unexpected("Chassis command could not be sent");
                               }
                               light_mode_ = mode;
                               return true;
                           });

        mcp_server.AddTool("self.camera.set_camera_flipped", "翻转摄像头图像方向", PropertyList(),
                           [this](const PropertyList& properties) -> ReturnValue {
                               Settings settings("sparkbot", true);
                               // 考虑到部分复刻使用了不可动摄像头的设计，默认启用翻转
                               bool flipped =
                                   !static_cast<bool>(settings.GetInt("camera-flipped", 1));

                               camera_->SetHMirror(flipped);
                               camera_->SetVFlip(flipped);

                               settings.SetInt("camera-flipped", flipped ? 1 : 0);

                               return true;
                           });
    }

public:
    EspSparkBot() : boot_button_(BOOT_BUTTON_GPIO) {
        InitializeI2c();
        InitializeSpi();
        InitializeDisplay();
        InitializeButtons();
        InitializeCamera();
        InitializeEchoUart();
        InitializeTools();
        GetBacklight()->RestoreBrightness();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static SparkBotEs8311AudioCodec audio_codec(
            i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override { return display_; }

    virtual Backlight* GetBacklight() override {
        static SparkBotDisplayBacklight backlight(display_);
        return &backlight;
    }

    std::string GetDeviceStatusJson() override {
        auto status = WifiBoard::GetDeviceStatusJson();
        auto root = cJSON_Parse(status.c_str());
        if (root == nullptr) {
            return status;
        }
        auto screen = cJSON_GetObjectItem(root, "screen");
        if (cJSON_IsObject(screen)) {
            // Report what LVGL actually applied, not only the requested target.
            cJSON_SetNumberValue(cJSON_GetObjectItem(screen, "brightness"),
                                 display_->display_brightness());
            if (display_->SupportsDisplayBrightness()) {
                cJSON_AddStringToObject(screen, "brightness_mode", "display-v1");
            }
        }
        auto json = cJSON_PrintUnformatted(root);
        if (json != nullptr) {
            status = json;
            cJSON_free(json);
        }
        cJSON_Delete(root);
        return status;
    }

    virtual Camera* GetCamera() override { return camera_; }
    void ConfigureOfflineLearning(int grade, int until) override {
        const bool active = offline_.active();
        offline_.Configure(grade, until);
        if (active && !offline_.active())
            display_->ClearLearningCard();
    }
};

DECLARE_BOARD(EspSparkBot);
