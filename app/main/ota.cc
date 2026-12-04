#include "s31_trial_transport.h"
#include "ota.h"
#include "assets/lang_config.h"
#include "protocols/device_auth.h"
#include "protocols/device_enrollment.h"
#include "protocols/ota_url.h"
#include "settings.h"
#include "system_info.h"
#include "s31_first_setup.h"

#include <esp_app_format.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/inet.h>
#include <lwip/netdb.h>
#ifdef SOC_HMAC_SUPPORTED
#include <esp_hmac.h>
#endif

#include <algorithm>
#include <charconv>
#include <cstring>
#include <expected>
#include <memory>
#include <system_error>
#include <vector>

#define TAG "Ota"

Ota::Ota() {
#ifdef ESP_EFUSE_BLOCK_USR_DATA
    // USER_DATA may contain board metadata instead of a textual serial number.
    uint8_t serial_number[32] = {0};
    if (esp_efuse_read_field_blob(ESP_EFUSE_USER_DATA, serial_number, 32 * 8) == ESP_OK) {
        const auto data_end = serial_number + sizeof(serial_number);
        const auto text_end = std::find(serial_number, data_end, uint8_t{0});
        const bool printable = std::all_of(
            serial_number, text_end, [](uint8_t byte) { return byte >= 0x20 && byte <= 0x7E; });
        const bool non_blank =
            std::any_of(serial_number, text_end, [](uint8_t byte) { return byte != ' '; });
        const bool zero_padding =
            std::all_of(text_end, data_end, [](uint8_t byte) { return byte == 0; });
        if (printable && non_blank && zero_padding) {
            serial_number_.assign(reinterpret_cast<const char*>(serial_number),
                                  text_end - serial_number);
            has_serial_number_ = true;
        } else if (std::any_of(serial_number, data_end, [](uint8_t byte) { return byte != 0; })) {
            ESP_LOGW(TAG, "Ignoring non-textual or blank eFuse serial number; using activation v1");
        }
    }
#endif
}

Ota::~Ota() {}

std::string Ota::GetCheckVersionUrl() {
    const auto saved = Settings("wifi").GetString("ota_url");
    return S31TrialTransport::HostOf(saved) ? saved : S31TrialTransport::kOtaUrl;
}

bool Ota::ProbeSetupTarget(const std::string& url) {
    if (!S31TrialTransport::HostOf(url))
        return false;
    const auto report = Board::GetInstance().GetSystemInfoJson();
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (auto check = CheckVersionAt(url, report, false); check)
            return true;
        else if (check.error().code == NetworkErrc::HttpFailed && check.error().native == 403)
            return false;
        if (attempt < 2)
            vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

bool S31TrialTransport::ProbeSetupTarget(const std::string& url) {
    return Ota().ProbeSetupTarget(url);
}

std::string Ota::PollCompanion(const std::string& body, std::string* response_challenge) {
    if (response_challenge)
        response_challenge->clear();
    auto url = GetCheckedUrl().empty() ? GetCheckVersionUrl() : GetCheckedUrl();
    while (!url.empty() && url.back() == '/')
        url.pop_back();
    // Include the pending name in the signed request after normal Wi-Fi
    // connects. The local provisioning grant and voice never travel here.
    std::string request = body;
    const auto name = Settings(S31FirstSetup::kNamespace).GetString(S31FirstSetup::kNameKey);
    if (S31FirstSetup::ValidName(name)) {
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> poll(cJSON_Parse(body.c_str()), cJSON_Delete);
        if (cJSON_IsObject(poll.get()) && cJSON_AddStringToObject(poll.get(), "firstSetupName", name.c_str())) {
            std::unique_ptr<char, decltype(&cJSON_free)> text(cJSON_PrintUnformatted(poll.get()), cJSON_free);
            if (text) {
                request = text.get();
            }
        }
    }
    std::string challenge, proof;
    if (!DeviceAuth::Prepare("companion", request, challenge, proof, url) || proof.empty())
        return {};
    auto http = SetupHttp();
    http->SetHeader("Device-Challenge", challenge);
    http->SetHeader("Device-Proof", proof);
    http->SetContent(std::move(request));
    if (!http->Open("POST", url + "/companion"))
        return {};
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        http->Close();
        return {};
    }
    const size_t limit=body==R"({"planProtocol":1,"planFetch":true})" ? 12288 : 2048;
    std::string result;
    char buffer[512];
    while (result.size() <= limit) {
        auto n = http->Read(buffer, sizeof(buffer));
        if (!n) {
            result.clear();
            break;
        }
        if (*n <= 0)
            break;
        result.append(buffer, *n);
    }
    http->Close();
    if (response_challenge && !result.empty() && result.size() <= limit)
        *response_challenge = std::move(challenge);
    return result.size() <= limit ? result : std::string{};
}

std::unique_ptr<Http> Ota::SetupHttp() {
    auto& board = Board::GetInstance();
    auto network = board.GetNetwork();
    auto http = network->CreateHttp(0);
    http->SetTimeout(3000);
    auto user_agent = SystemInfo::GetUserAgent();
    http->SetHeader("Activation-Version", has_serial_number_ ? "2" : "1");
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", board.GetUuid());
    if (has_serial_number_) {
        http->SetHeader("Serial-Number", serial_number_.c_str());
        ESP_LOGI(TAG, "Setup HTTP, User-Agent: %s, Serial-Number: %s", user_agent.c_str(),
                 serial_number_.c_str());
    }
    http->SetHeader("User-Agent", user_agent);
    http->SetHeader("Accept-Language", Lang::CODE);
    http->SetHeader("Content-Type", "application/json");

    return http;
}

/*
 * Specification: https://ccnphfhqs21z.feishu.cn/wiki/FjW6wZmisimNBBkov6OcmfvknVd
 */
NetworkResult<> Ota::CheckVersion() {
    auto& board = Board::GetInstance();
    auto app_desc = esp_app_get_description();

    // Check if there is a new firmware version available
    current_version_ = app_desc->version;
    ESP_LOGI(TAG, "Current version: %s", current_version_.c_str());

    const auto url = GetCheckVersionUrl();
    auto data = board.GetSystemInfoJson();
    credential_updated_ = false;
    S31TrialTransport::Clear();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    // An enrolled S31 may boot on another saved Wi-Fi while still holding
    // the console address from its previous subnet.
    auto* iface = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t station{};
    if (!S31TrialTransport::HostOf(url) || !iface ||
        esp_netif_get_ip_info(iface, &station) != ESP_OK || !station.ip.addr || !station.netmask.addr)
        return CheckVersionAt(url, data);

    auto on_station_lan = [&](const std::string& candidate) {
        const auto host = S31TrialTransport::HostOf(candidate);
        in_addr address{};
        return host && inet_pton(AF_INET, host->c_str(), &address) == 1 &&
               address.s_addr != station.ip.addr &&
               ((address.s_addr ^ station.ip.addr) & station.netmask.addr) == 0;
    };
    const bool local_saved = on_station_lan(url);
    NetworkResult<> previous = std::unexpected(NetworkError::InvalidArgument());
    if (local_saved) {
        previous = CheckVersionAt(url, data);
        if (previous || (previous.error().code == NetworkErrc::HttpFailed &&
                         (previous.error().native == 401 || previous.error().native == 403)))
            return previous;
    }

    std::vector<std::string> tried{url};
    auto adopt = [&](const std::string& candidate) {
        if (!on_station_lan(candidate) || std::find(tried.begin(), tried.end(), candidate) != tried.end())
            return false;
        tried.push_back(candidate);
        if (!CheckVersionAt(candidate, data) || checked_url_ != candidate || !has_websocket_config_)
            return false;
        // Only the enrolled, certificate-checked, signed response may replace
        // a console address. Keep the other verified address for the return trip.
        Settings wifi("wifi", true);
        wifi.SetString("ota_prev", url);
        wifi.SetString("ota_url", candidate);
        ESP_LOGI(TAG, "S31_NETWORK_ROAM_VERIFIED");
        return true;
    };
    if (adopt(Settings("wifi").GetString("ota_prev")))
        return {};
    // Older profiles did not store a second verified endpoint. Use the same
    // secure console port and original host as the device's setup portal.
    constexpr std::string_view original(S31TrialTransport::kOtaUrl);
    const auto separator = original.find(':', 7);
    if (separator != std::string_view::npos &&
        adopt("https://" + std::string(original.substr(7, separator - 7)) + ":8001/xiaozhi/ota/"))
        return {};

    addrinfo hints{}, *resolved = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    const int lookup = getaddrinfo("xz-73b8.local", nullptr, &hints, &resolved);
    bool adopted = false;
    if (lookup == 0) {
        for (auto* item = resolved; item && !adopted && tried.size() < 5; item = item->ai_next) {
            if (item->ai_family != AF_INET || item->ai_addrlen < sizeof(sockaddr_in) || !item->ai_addr)
                continue;
            char address[INET_ADDRSTRLEN]{};
            const auto* peer = reinterpret_cast<const sockaddr_in*>(item->ai_addr);
            if (inet_ntop(AF_INET, &peer->sin_addr, address, sizeof(address)))
                adopted = adopt(std::string("https://") + address + ":8001/xiaozhi/ota/");
        }
    }
    if (resolved)
        freeaddrinfo(resolved);
    if (adopted)
        return {};
    // A deliberately routed, enrolled address can still work across subnets.
    if (local_saved)
        return previous;
#endif
    return CheckVersionAt(url, data);
}

NetworkResult<> Ota::CheckVersionAt(const std::string& url, const std::string& report, bool apply) {
    if (S31TrialTransport::VoiceUrlFor(url).empty()) {
        ESP_LOGE(TAG, "Check version URL is not properly set");
        return std::unexpected(NetworkError::InvalidArgument());
    }

    std::string challenge, proof;
    if (!DeviceAuth::Prepare("ota", report, challenge, proof, url) || challenge.empty() || proof.empty()) {
        return std::unexpected(NetworkError::ProtocolError());
    }
    auto http = SetupHttp();
    if (!proof.empty()) {
        http->SetHeader("Device-Challenge", challenge);
        http->SetHeader("Device-Proof", proof);
    }
    const auto method = report.empty() ? "GET" : "POST";
    http->SetContent(std::string(report));

    if (auto opened = http->Open(method, url); !opened) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", opened.error().ToString().c_str());
        return opened;
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        return std::unexpected(status_code.error());
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to check version, status code: %d", *status_code);
        return std::unexpected(NetworkError::HttpFailed(*status_code));
    }

    const auto data = http->ReadAll();
    http->Close();

    // Response: { "firmware": { "version": "1.0.0", "url": "http://" } }
    // Parse the JSON response and check if the version is newer
    // If it is, set has_new_version_ to true and store the new version and URL

    cJSON* root = cJSON_Parse(data.c_str());
    if (root == NULL) {
        ESP_LOGE(TAG, "Failed to parse JSON response");
        return std::unexpected(NetworkError::ProtocolError());
    }

    has_activation_code_ = has_activation_challenge_ = has_mqtt_config_ = has_websocket_config_ = false;
    const auto* ws = cJSON_GetObjectItemCaseSensitive(root, "websocket");
    const auto* voice_url = cJSON_GetObjectItemCaseSensitive(ws, "url");
    const auto* token = cJSON_GetObjectItemCaseSensitive(ws, "token");
    const auto* voice_version = cJSON_GetObjectItemCaseSensitive(ws, "version");
    if (cJSON_HasObjectItem(root, "activation") || cJSON_HasObjectItem(root, "enrollment") ||
        !cJSON_IsString(voice_url) || !cJSON_IsString(token) ||
        !S31TrialTransport::Store(url, voice_url->valuestring, token->valuestring,
            cJSON_IsNumber(voice_version) ? voice_version->valueint : 1, apply)) {
        cJSON_Delete(root);
        return std::unexpected(NetworkError::ProtocolError());
    }
    if (!apply) {
        cJSON_Delete(root);
        return {};
    }
    has_websocket_config_ = true;

    has_server_time_ = false;
    cJSON* server_time = cJSON_GetObjectItem(root, "server_time");
    if (cJSON_IsObject(server_time)) {
        cJSON* timestamp = cJSON_GetObjectItem(server_time, "timestamp");
        cJSON* timezone_offset = cJSON_GetObjectItem(server_time, "timezone_offset");

        if (cJSON_IsNumber(timestamp)) {
            // 设置系统时间
            struct timeval tv;
            double ts = timestamp->valuedouble;

            // 如果有时区偏移，计算本地时间
            if (cJSON_IsNumber(timezone_offset)) {
                ts += (timezone_offset->valueint * 60 * 1000);  // 转换分钟为毫秒
            }

            tv.tv_sec = (time_t)(ts / 1000);                          // 转换毫秒为秒
            tv.tv_usec = (suseconds_t)((long long)ts % 1000) * 1000;  // 剩余的毫秒转换为微秒
            settimeofday(&tv, NULL);
            has_server_time_ = true;
        }
    } else {
        ESP_LOGW(TAG, "No server_time section found!");
    }

    has_new_version_ = false;

    cJSON_Delete(root);
    checked_url_ = url;
    return {};
}

void Ota::MarkCurrentVersionValid() {
    auto partition = esp_ota_get_running_partition();
    if (strcmp(partition->label, "factory") == 0) {
        ESP_LOGI(TAG, "Running from factory partition, skipping");
        return;
    }

    ESP_LOGI(TAG, "Running partition: %s", partition->label);
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(partition, &state) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get state of partition");
        return;
    }

    if (state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "Marking firmware as valid");
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

bool Ota::Upgrade(const std::string& firmware_url,
                  std::function<void(int progress, size_t speed)> callback) {
    ESP_LOGI(TAG, "Upgrading firmware from %s", firmware_url.c_str());
    esp_ota_handle_t update_handle = 0;
    auto update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ESP_LOGE(TAG, "Failed to get update partition");
        return false;
    }

    ESP_LOGI(TAG, "Writing to partition %s at offset 0x%lx", update_partition->label,
             update_partition->address);
    bool image_header_checked = false;
    std::string image_header;

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    if (auto opened = http->Open("GET", firmware_url); !opened) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", opened.error().ToString().c_str());
        return false;
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        return false;
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to get firmware, status code: %d", *status_code);
        return false;
    }

    size_t content_length = http->GetBodyLength();
    if (content_length == 0) {
        ESP_LOGE(TAG, "Failed to get content length");
        return false;
    }

    constexpr size_t PAGE_SIZE = 4096;
    char* buffer = (char*)heap_caps_malloc(PAGE_SIZE, MALLOC_CAP_INTERNAL);
    if (buffer == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate buffer");
        return false;
    }

    size_t buffer_offset = 0;  // Current data size in buffer
    size_t total_read = 0, recent_read = 0;
    auto last_calc_time = esp_timer_get_time();
    while (true) {
        auto ret = http->Read(buffer + buffer_offset, PAGE_SIZE - buffer_offset);
        if (!ret) {
            ESP_LOGE(TAG, "Failed to read HTTP data: %s", ret.error().ToString().c_str());
            if (image_header_checked) {
                esp_ota_abort(update_handle);
            }
            heap_caps_free(buffer);
            return false;
        }
        int n = *ret;

        // Calculate speed and progress every second
        recent_read += n;
        total_read += n;
        buffer_offset += n;
        if (esp_timer_get_time() - last_calc_time >= 1000000 || n == 0) {
            size_t progress = total_read * 100 / content_length;
            ESP_LOGI(TAG, "Progress: %u%% (%u/%u), Speed: %uB/s", progress, total_read,
                     content_length, recent_read);
            if (callback) {
                callback(progress, recent_read);
            }
            last_calc_time = esp_timer_get_time();
            recent_read = 0;
        }

        if (!image_header_checked) {
            image_header.append(buffer, buffer_offset);
            if (image_header.size() >= sizeof(esp_image_header_t) +
                                           sizeof(esp_image_segment_header_t) +
                                           sizeof(esp_app_desc_t)) {
                esp_app_desc_t new_app_info;
                memcpy(&new_app_info,
                       image_header.data() + sizeof(esp_image_header_t) +
                           sizeof(esp_image_segment_header_t),
                       sizeof(esp_app_desc_t));

                if (esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &update_handle) !=
                    ESP_OK) {
                    ESP_LOGE(TAG, "Failed to begin OTA");
                    heap_caps_free(buffer);
                    return false;
                }

                image_header_checked = true;
                std::string().swap(image_header);
            }
        }

        // Write to flash when buffer is full (4KB) or it's the last chunk
        bool is_last_chunk = (n == 0);
        if (total_read > content_length ||
            (is_last_chunk && (!image_header_checked || total_read != content_length))) {
            ESP_LOGE(TAG, "Incomplete or invalid firmware download");
            if (image_header_checked) {
                esp_ota_abort(update_handle);
            }
            heap_caps_free(buffer);
            return false;
        }
        if (buffer_offset == PAGE_SIZE || (is_last_chunk && buffer_offset > 0)) {
            auto err = esp_ota_write(update_handle, buffer, buffer_offset);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to write OTA data: %s", esp_err_to_name(err));
                esp_ota_abort(update_handle);
                heap_caps_free(buffer);
                return false;
            }

            buffer_offset = 0;
        }

        if (is_last_chunk) {
            break;
        }
    }
    http->Close();
    heap_caps_free(buffer);

    esp_err_t err = esp_ota_end(update_handle);
    if (err != ESP_OK) {
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            ESP_LOGE(TAG, "Image validation failed, image is corrupted");
        } else {
            ESP_LOGE(TAG, "Failed to end OTA: %s", esp_err_to_name(err));
        }
        return false;
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set boot partition: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "Firmware upgrade successful");
    return true;
}

bool Ota::StartUpgrade(std::function<void(int progress, size_t speed)> callback) {
    return Upgrade(firmware_url_, callback);
}

// Versions are compared as dot-separated decimal numbers. Parsing must never throw: exceptions are
// disabled in this project, so a malformed string from the server would otherwise terminate the
// firmware instead of being reported as an error.
std::expected<std::vector<int>, std::string> Ota::ParseVersion(const std::string& version) {
    std::vector<int> version_numbers;
    size_t start = 0;

    while (true) {
        size_t end = version.find('.', start);
        std::string segment =
            version.substr(start, end == std::string::npos ? std::string::npos : end - start);

        int value = 0;
        auto [ptr, ec] = std::from_chars(segment.data(), segment.data() + segment.size(), value);
        if (segment.empty() || ec != std::errc() || ptr != segment.data() + segment.size()) {
            return std::unexpected("invalid version segment \"" + segment + "\"");
        }
        version_numbers.push_back(value);

        if (end == std::string::npos) {
            return version_numbers;
        }
        start = end + 1;
    }
}

bool Ota::IsNewVersionAvailable(const std::string& currentVersion, const std::string& newVersion) {
    auto current = ParseVersion(currentVersion);
    if (!current) {
        ESP_LOGW(TAG, "Cannot parse current version \"%s\": %s", currentVersion.c_str(),
                 current.error().c_str());
        return false;
    }

    auto newer = ParseVersion(newVersion);
    if (!newer) {
        // Never report an update we cannot compare, otherwise a malformed version string would
        // trigger a firmware downgrade or an endless upgrade loop.
        ESP_LOGW(TAG, "Ignoring firmware version \"%s\": %s", newVersion.c_str(),
                 newer.error().c_str());
        return false;
    }

    for (size_t i = 0; i < std::min(current->size(), newer->size()); ++i) {
        if ((*newer)[i] > (*current)[i]) {
            return true;
        } else if ((*newer)[i] < (*current)[i]) {
            return false;
        }
    }

    return newer->size() > current->size();
}

std::string Ota::GetActivationPayload() {
    if (!has_serial_number_) {
        return "{}";
    }

    std::string hmac_hex;
#ifdef SOC_HMAC_SUPPORTED
    uint8_t hmac_result[32];  // SHA-256 输出为32字节

    // 使用Key0计算HMAC
    esp_err_t ret = esp_hmac_calculate(HMAC_KEY0, (uint8_t*)activation_challenge_.data(),
                                       activation_challenge_.size(), hmac_result);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "HMAC calculation failed: %s", esp_err_to_name(ret));
        return "{}";
    }

    for (size_t i = 0; i < sizeof(hmac_result); i++) {
        char buffer[3];
        sprintf(buffer, "%02x", hmac_result[i]);
        hmac_hex += buffer;
    }
#endif

    cJSON* payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "algorithm", "hmac-sha256");
    cJSON_AddStringToObject(payload, "serial_number", serial_number_.c_str());
    cJSON_AddStringToObject(payload, "challenge", activation_challenge_.c_str());
    cJSON_AddStringToObject(payload, "hmac", hmac_hex.c_str());
    auto json_str = cJSON_PrintUnformatted(payload);
    std::string json(json_str);
    cJSON_free(json_str);
    cJSON_Delete(payload);

    ESP_LOGI(TAG, "Activation payload: %s", json.c_str());
    return json;
}

esp_err_t Ota::Activate() {
    if (!has_activation_challenge_ && !has_activation_code_) {
        ESP_LOGW(TAG, "No activation challenge found");
        return ESP_FAIL;
    }

    std::string url = checked_url_.empty() ? GetCheckVersionUrl() : checked_url_;
    if (url.empty()) {
        return ESP_ERR_INVALID_ARG;
    }
    if (url.back() != '/') {
        url += "/activate";
    } else {
        url += "activate";
    }

    auto http = SetupHttp();
    const auto public_key = DeviceEnrollment::PublicKey();
    if (!public_key.empty())
        http->SetHeader("Enrollment-Key", public_key);

    std::string data = has_activation_challenge_ ? GetActivationPayload() : "{}";
    http->SetContent(std::move(data));

    if (auto opened = http->Open("POST", url); !opened) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", opened.error().ToString().c_str());
        return ESP_FAIL;
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        return ESP_FAIL;
    }
    if (*status_code == 202) {
        return ESP_ERR_TIMEOUT;
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to activate, code: %d, body: %s", *status_code,
                 http->ReadAll().c_str());
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Activation successful");
    return ESP_OK;
}
