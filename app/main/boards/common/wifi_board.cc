#include "wifi_board.h"

#include "application.h"
#include "assets/lang_config.h"
#include "display.h"
#include "settings.h"
#include "system_info.h"

#include <esp_log.h>
#include <esp_mac.h>
#include <esp_network.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <utility>

#include <material_symbols.h>
#include <ssid_manager.h>
#include <wifi_manager.h>
#include <wifi_station.h>
#ifdef CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
#include "blufi.h"
#endif

static const char* TAG = "WifiBoard";

// Connection timeout in seconds
static constexpr int CONNECT_TIMEOUT_SEC = 60;

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
static void ScheduleWifiReconnectPage(WifiBoard& board, std::string content = {}) {
    Application::GetInstance().Schedule([&board, content = std::move(content)]() {
        auto& wifi = WifiManager::GetInstance();
        const auto state = Application::GetInstance().GetDeviceState();
        if (board.IsInWifiConfigMode() || wifi.IsConnected() || state == kDeviceStateStarting ||
            state == kDeviceStateActivating || state == kDeviceStateWifiConfiguring ||
            state == kDeviceStateUpgrading || state == kDeviceStateFatalError) {
            return;
        }
        const auto message = content.empty() ? wifi.GetSsid() : content;
        board.GetDisplay()->SetChatMessage("wifi-reconnect", message.empty() ? "请稍候" : message.c_str());
    });
}
#endif

WifiBoard::WifiBoard() {
    // Create connection timeout timer
    esp_timer_create_args_t timer_args = {.callback = OnWifiConnectTimeout,
                                          .arg = this,
                                          .dispatch_method = ESP_TIMER_TASK,
                                          .name = "wifi_connect_timer",
                                          .skip_unhandled_events = true};
    esp_timer_create(&timer_args, &connect_timer_);
}

WifiBoard::~WifiBoard() {
    if (connect_timer_) {
        esp_timer_stop(connect_timer_);
        esp_timer_delete(connect_timer_);
    }
}

std::string WifiBoard::GetBoardType() { return "wifi"; }

void WifiBoard::StartNetwork() {
    auto& wifi_manager = WifiManager::GetInstance();

    // Initialize WiFi manager
    WifiManagerConfig config;
    config.ssid_prefix = "Xiaozhi";
    config.language = Lang::CODE;
    config.show_ota_config = true;
    config.show_sleep_config = true;

    // Set a DHCP hostname so the router shows a friendly name instead of "espressif".
    // Uses the same "<prefix>-<last 2 MAC bytes>" scheme as the config AP SSID.
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        char hostname[32];
        snprintf(hostname, sizeof(hostname), "%s-%02X%02X", config.ssid_prefix.c_str(), mac[4],
                 mac[5]);
        config.station_hostname = hostname;
    }
    wifi_manager.Initialize(config);

    // Set unified event callback - forward to NetworkEvent with SSID data
    wifi_manager.SetEventCallback([this](WifiEvent event, const std::string& data) {
        switch (event) {
            case WifiEvent::Scanning:
                OnNetworkEvent(NetworkEvent::Scanning);
                break;
            case WifiEvent::Connecting:
                OnNetworkEvent(NetworkEvent::Connecting, data);
                break;
            case WifiEvent::Connected:
                OnNetworkEvent(NetworkEvent::Connected, data);
                break;
            case WifiEvent::Disconnected:
                OnNetworkEvent(NetworkEvent::Disconnected, data);
                break;
            case WifiEvent::ConfigModeEnter:
                OnNetworkEvent(NetworkEvent::WifiConfigModeEnter);
                break;
            case WifiEvent::ConfigModeExit:
                OnNetworkEvent(NetworkEvent::WifiConfigModeExit);
                break;
        }
    });

    // Try to connect or enter config mode
    TryWifiConnect();
}

void WifiBoard::TryWifiConnect() {
    auto& ssid_manager = SsidManager::GetInstance();
    bool have_ssid = !ssid_manager.GetSsidList().empty();

    if (have_ssid) {
        // Start connection attempt with timeout
        ESP_LOGI(TAG, "Starting WiFi connection attempt");
        esp_timer_start_once(connect_timer_, CONNECT_TIMEOUT_SEC * 1000000ULL);
        WifiManager::GetInstance().StartStation();
    } else {
        // No SSID configured, enter config mode
        // Wait for the board version to be shown
        vTaskDelay(pdMS_TO_TICKS(1500));
        StartWifiConfigMode();
    }
}

void WifiBoard::OnNetworkEvent(NetworkEvent event, const std::string& data) {
    switch (event) {
        case NetworkEvent::Connected:
            ever_connected_ = true;
            // Stop timeout timer
            esp_timer_stop(connect_timer_);
#if defined(CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING) && !defined(CONFIG_BOARD_TYPE_ESP_VOCAT_S31)
            Blufi::GetInstance().deinit();
#endif
            in_config_mode_ = false;
            ESP_LOGI(TAG, "Connected to WiFi: %s", data.c_str());
            break;
        case NetworkEvent::Scanning:
            ESP_LOGI(TAG, "WiFi scanning");
            break;
        case NetworkEvent::Connecting:
            ESP_LOGI(TAG, "WiFi connecting to %s", data.c_str());
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (ever_connected_ && !in_config_mode_ && !config_task_pending_) {
                ScheduleWifiReconnectPage(*this, data);
            }
#endif
            break;
        case NetworkEvent::Disconnected:
            ESP_LOGW(TAG, "WiFi disconnected");
            if (ever_connected_ && !in_config_mode_ && !config_task_pending_) {
                esp_timer_stop(connect_timer_);
                esp_timer_start_once(connect_timer_, 120 * 1000000ULL);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                // Station disconnects carry a reason. StopStation during setup does not.
                if (!data.empty()) {
                    ScheduleWifiReconnectPage(*this);
                }
#endif
            }
            break;
        case NetworkEvent::WifiConfigModeEnter:
            ESP_LOGI(TAG, "WiFi config mode entered");
            in_config_mode_ = true;
            break;
        case NetworkEvent::WifiConfigModeExit:
            ESP_LOGI(TAG, "WiFi config mode exited");
            in_config_mode_ = false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            Application::GetInstance().Schedule([this]() {
                GetDisplay()->SetChatMessage("wifi-setup", "");
            });
#endif
            // Try to connect with the new credentials
            TryWifiConnect();
            break;
        default:
            break;
    }

    // Notify external callback if set
    if (network_event_callback_) {
        network_event_callback_(event, data);
    }
}

void WifiBoard::SetNetworkEventCallback(NetworkEventCallback callback) {
    network_event_callback_ = std::move(callback);
}

void WifiBoard::OnWifiConnectTimeout(void* arg) {
    auto* board = static_cast<WifiBoard*>(arg);
    auto& wifi = WifiManager::GetInstance();
    if (wifi.IsConnected() || board->config_task_pending_)
        return;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    auto& app = Application::GetInstance();
    const auto state = app.GetDeviceState();
    if (board->IsInWifiConfigMode() || state == kDeviceStateUpgrading ||
        state == kDeviceStateFatalError || board->config_task_pending_.exchange(true))
        return;

    // IDF also reports a timer as active while this callback runs. The expiry
    // is zero here unless a later disconnect has already armed a new one-shot.
    uint64_t next_expiry = 0;
    if (wifi.IsConnected() ||
        esp_timer_get_expiry_time(board->connect_timer_, &next_expiry) != ESP_OK || next_expiry != 0) {
        board->config_task_pending_ = false;
        return;
    }
    if (board->ever_connected_) {
        ESP_LOGW(TAG, "WiFi reconnect timeout, entering hotspot config mode");
        app.ResetProtocol(true);
    } else {
        ESP_LOGW(TAG, "WiFi connection timeout, entering config mode");
    }
    wifi.StopStation();
    board->StartWifiConfigMode();
    board->config_task_pending_ = false;
#else
    if (board->ever_connected_) {
        Application::GetInstance().Schedule([board]() {
            board->GetDisplay()->SetChatMessage(
                "system",
                "Wi-Fi 暂时无法重连，设备将继续重试。\n更换路由器或密码后，长按 BOOT 重新配网。");
        });
        return;
    }
    ESP_LOGW(TAG, "WiFi connection timeout, entering config mode");
    wifi.StopStation();
    board->StartWifiConfigMode();
#endif
}

void WifiBoard::StartWifiConfigMode() {
    in_config_mode_ = true;
    // Transition to wifi configuring state
    Application::GetInstance().Schedule(
        []() { Application::GetInstance().SetDeviceState(kDeviceStateWifiConfiguring); });
    auto& wifi_manager = WifiManager::GetInstance();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    wifi_manager.OnLocalPinChanged([this](std::string ssid, std::string pin) {
        ssid += '\n';
        ssid += pin;
        Application::GetInstance().Schedule([this, page = std::move(ssid)]() {
            if (Application::GetInstance().GetDeviceState() == kDeviceStateWifiConfiguring) {
                GetDisplay()->SetChatMessage("wifi-setup", page.c_str());
            }
        });
    });
    wifi_manager.StartConfigAp();
#else
#if defined(CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING) && \
    !defined(CONFIG_USE_HOTSPOT_WIFI_PROVISIONING)
    auto& blufi = Blufi::GetInstance();
    if (blufi.init() == ESP_OK) {
        Application::GetInstance().Schedule([this]() {
            GetDisplay()->ShowNotification("BLE Wi-Fi · BluFi");
        });
        return;
    }
    ESP_LOGW(TAG, "BLE provisioning initialization failed; opening the setup hotspot");
    blufi.deinit();
#endif

    wifi_manager.StartConfigAp();

    // Show config prompt after a short delay
    Application::GetInstance().Schedule([&wifi_manager]() {
        std::string hint = Lang::Strings::CONNECT_TO_HOTSPOT;
        hint += wifi_manager.GetApSsid();
        hint += Lang::Strings::ACCESS_VIA_BROWSER;
        hint += wifi_manager.GetApWebUrl();
        Application::GetInstance().Alert(Lang::Strings::WIFI_CONFIG_MODE, hint.c_str(), "gear",
                                         Lang::Sounds::OGG_WIFICONFIG);
    });
#endif
}

void WifiBoard::EnterWifiConfigMode() {
    ESP_LOGI(TAG, "EnterWifiConfigMode called");
#ifndef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    GetDisplay()->ShowNotification(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);
#endif

    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();

    if (state == kDeviceStateUpgrading || state == kDeviceStateFatalError ||
        state == kDeviceStateWifiConfiguring || config_task_pending_.exchange(true))
        return;

    if (state == kDeviceStateSpeaking || state == kDeviceStateNotifying ||
        state == kDeviceStateListening || state == kDeviceStateIdle ||
        state == kDeviceStateConnecting || state == kDeviceStateActivating) {
        // Reset protocol (close audio channel, reset protocol)
        Application::GetInstance().ResetProtocol(true);

        if (xTaskCreate(
                [](void* arg) {
                    auto* board = static_cast<WifiBoard*>(arg);

                    // Wait for 1 second to allow speaking to finish gracefully
                    vTaskDelay(pdMS_TO_TICKS(1000));

                    // Stop any ongoing connection attempt
                    esp_timer_stop(board->connect_timer_);
                    WifiManager::GetInstance().StopStation();

                    // Enter config mode
                    board->StartWifiConfigMode();
                    board->config_task_pending_ = false;

                    vTaskDelete(NULL);
                },
                "wifi_cfg_delay", 4096, this, 2, NULL) != pdPASS) {
            config_task_pending_ = false;
            GetDisplay()->ShowNotification("暂时无法进入配网，请重试");
        }
        return;
    }

    if (state != kDeviceStateStarting) {
        config_task_pending_ = false;
        ESP_LOGE(TAG,
                 "EnterWifiConfigMode called but device state is not starting or speaking, device "
                 "state: %d",
                 state);
        return;
    }

    // Stop any ongoing connection attempt
    esp_timer_stop(connect_timer_);
    WifiManager::GetInstance().StopStation();

    StartWifiConfigMode();
    config_task_pending_ = false;
}

bool WifiBoard::IsInWifiConfigMode() const {
    return in_config_mode_ || WifiManager::GetInstance().IsConfigMode();
}

NetworkInterface* WifiBoard::GetNetwork() {
    static EspNetwork network;
    return &network;
}

const char* WifiBoard::GetNetworkStateIcon() {
    auto& wifi = WifiManager::GetInstance();

    if (wifi.IsConfigMode()) {
        return MATERIAL_SYMBOLS_WIFI;
    }
    if (!wifi.IsConnected()) {
        return MATERIAL_SYMBOLS_WIFI_OFF;
    }

    int rssi = wifi.GetRssi();
    if (rssi >= -65) {
        return MATERIAL_SYMBOLS_WIFI;
    } else if (rssi >= -75) {
        return MATERIAL_SYMBOLS_WIFI_2_BAR;
    }
    return MATERIAL_SYMBOLS_WIFI_1_BAR;
}

std::string WifiBoard::GetBoardJson() {
    auto& wifi = WifiManager::GetInstance();
    std::string json = R"({"type":")" + std::string(BOARD_TYPE) + R"(",)";
    json += R"("name":")" + std::string(BOARD_NAME) + R"(",)";
    json += R"("manufacturer":")" + std::string(BOARD_MANUFACTURER) + R"(",)";

    if (!wifi.IsConfigMode()) {
        json += R"("ssid":")" + wifi.GetSsid() + R"(",)";
        json += R"("rssi":)" + std::to_string(wifi.GetRssi()) + R"(,)";
        json += R"("channel":)" + std::to_string(wifi.GetChannel()) + R"(,)";
        json += R"("ip":")" + wifi.GetIpAddress() + R"(",)";
    }

    json += R"("mac":")" + SystemInfo::GetMacAddress() + R"("})";
    return json;
}

void WifiBoard::SetPowerSaveLevel(PowerSaveLevel level) {
    WifiPowerSaveLevel wifi_level;
    switch (level) {
        case PowerSaveLevel::LOW_POWER:
            wifi_level = WifiPowerSaveLevel::LOW_POWER;
            break;
        case PowerSaveLevel::BALANCED:
            wifi_level = WifiPowerSaveLevel::BALANCED;
            break;
        case PowerSaveLevel::PERFORMANCE:
        default:
            wifi_level = WifiPowerSaveLevel::PERFORMANCE;
            break;
    }
    WifiManager::GetInstance().SetPowerSaveLevel(wifi_level);
}

std::string WifiBoard::GetDeviceStatusJson() {
    auto& board = Board::GetInstance();
    auto root = cJSON_CreateObject();

    // Audio speaker
    auto audio_speaker = cJSON_CreateObject();
    if (auto codec = board.GetAudioCodec()) {
        cJSON_AddNumberToObject(audio_speaker, "volume", codec->output_volume());
    }
    cJSON_AddItemToObject(root, "audio_speaker", audio_speaker);

    // Screen
    auto screen = cJSON_CreateObject();
    if (auto backlight = board.GetBacklight()) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }
    if (auto display = board.GetDisplay(); display && display->height() > 64) {
        if (auto theme = display->GetTheme()) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
    cJSON_AddItemToObject(root, "screen", screen);

    // Battery
    int level = 0;
    bool charging = false, discharging = false;
    if (board.GetBatteryLevel(level, charging, discharging)) {
        auto battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(root, "battery", battery);
    }

    // Network
    auto& wifi = WifiManager::GetInstance();
    auto network = cJSON_CreateObject();
    cJSON_AddStringToObject(network, "type", "wifi");
    cJSON_AddStringToObject(network, "ssid", wifi.GetSsid().c_str());
    int rssi = wifi.GetRssi();
    const char* signal = rssi >= -60 ? "strong" : (rssi >= -70 ? "medium" : "weak");
    cJSON_AddStringToObject(network, "signal", signal);
    cJSON_AddItemToObject(root, "network", network);

    // Chip temperature
    float temp = 0.0f;
    if (board.GetTemperature(temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", temp);
        cJSON_AddItemToObject(root, "chip", chip);
    }

    auto str = cJSON_PrintUnformatted(root);
    std::string result(str);
    cJSON_free(str);
    cJSON_Delete(root);
    return result;
}
