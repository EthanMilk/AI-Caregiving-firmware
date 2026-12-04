#include "wifi_configuration_ap.h"
#include <esp_err.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <lwip/ip_addr.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <utility>
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <lwip/inet.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include "s31_trial_name_recovery.h"
#include "s31_trial_transport.h"
#endif
#if !CONFIG_IDF_TARGET_ESP32P4
#include <esp_smartconfig.h>
#endif
#include "sdkconfig.h"
#include "ssid_manager.h"

#define TAG "WifiConfigurationAp"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
namespace {
constexpr unsigned kDiscoveryBatch = 4;
constexpr unsigned kMaxAuthenticatedEndpoints = 3;
constexpr int kDiscoveryWaitMs = 160;
constexpr int64_t kDiscoveryBudgetUs = 14000000;
constexpr uint16_t kConsolePort = 8001;

std::string TryDirectConsole(const esp_netif_ip_info_t& station,
                             const std::vector<std::string>& already_tried) {
    const uint32_t station_ip = ntohl(station.ip.addr);
    const uint32_t host_mask = ~ntohl(station.netmask.addr);
    const uint32_t network = station_ip & ~host_mask;
    const unsigned first_octet = station_ip >> 24;
    const unsigned second_octet = (station_ip >> 16) & 255;
    const bool private_lan = first_octet == 10 ||
        (first_octet == 172 && second_octet >= 16 && second_octet <= 31) ||
        (first_octet == 192 && second_octet == 168);
    // Only a directly attached private /24 or smaller can use the fallback.
    if (!private_lan || host_mask < 3 || host_mask > 255 || (host_mask & (host_mask + 1)))
        return {};

    ESP_LOGW(TAG, "S31_NETWORK_DIRECT_LOOKUP");
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = station.ip.addr;
    const int64_t end = esp_timer_get_time() + kDiscoveryBudgetUs;
    unsigned checked = 0;
    for (uint32_t first = 1; first < host_mask && esp_timer_get_time() < end;
         first += kDiscoveryBatch) {
        std::array<pollfd, kDiscoveryBatch> pending{};
        std::array<uint32_t, kDiscoveryBatch> addresses{};
        std::array<uint32_t, kDiscoveryBatch> reached{};
        unsigned count = 0, ready = 0;
        for (uint32_t offset = first; offset < std::min(host_mask, first + kDiscoveryBatch); ++offset) {
            const uint32_t address = (network | offset);
            if (address == station_ip)
                continue;
            const int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd < 0)
                break;
            if (lwip_fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
                lwip_bind(fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
                lwip_close(fd);
                continue;
            }
            sockaddr_in target{};
            target.sin_family = AF_INET;
            target.sin_port = htons(kConsolePort);
            target.sin_addr.s_addr = htonl(address);
            const int result = lwip_connect(fd, reinterpret_cast<const sockaddr*>(&target), sizeof(target));
            if (result != 0 && errno != EINPROGRESS && errno != EWOULDBLOCK) {
                lwip_close(fd);
                continue;
            }
            pending[count] = {fd, POLLOUT, 0};
            addresses[count++] = address;
        }
        const int64_t batch_end = std::min(end, esp_timer_get_time() + kDiscoveryWaitMs * 1000);
        unsigned open = count;
        while (open) {
            const int64_t remaining = batch_end - esp_timer_get_time();
            if (remaining <= 0 || lwip_poll(pending.data(), count, (remaining + 999) / 1000) <= 0)
                break;
            for (unsigned i = 0; i < count; ++i) {
                auto& probe = pending[i];
                if (probe.fd < 0 || !probe.revents)
                    continue;
                int failure = 0;
                socklen_t size = sizeof(failure);
                if ((probe.revents & POLLOUT) &&
                    lwip_getsockopt(probe.fd, SOL_SOCKET, SO_ERROR, &failure, &size) == 0 && failure == 0)
                    reached[ready++] = addresses[i];
                lwip_close(probe.fd);
                probe.fd = -1;
                --open;
            }
        }
        for (unsigned i = 0; i < count; ++i)
            if (pending[i].fd >= 0)
                lwip_close(pending[i].fd);

        // A TCP reply carries no authority. Only the existing pinned TLS and
        // device-signed OTA exchange may adopt an address.
        for (unsigned i = 0; i < ready && esp_timer_get_time() < end; ++i) {
            in_addr address{};
            address.s_addr = htonl(reached[i]);
            char text[INET_ADDRSTRLEN]{};
            if (!inet_ntop(AF_INET, &address, text, sizeof(text)))
                continue;
            std::string url = std::string("https://") + text + ":8001/xiaozhi/ota/";
            if (std::find(already_tried.begin(), already_tried.end(), url) != already_tried.end())
                continue;
            if (++checked > kMaxAuthenticatedEndpoints)
                return {};
            if (S31TrialTransport::ProbeSetupTarget(url))
                return url;
        }
    }
    return {};
}
}

static constexpr char index_html_start[] =
#include "s31_local_portal_html.inc"
    ;
static constexpr char done_html_start[] = R"html(<!doctype html><html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Wi-Fi 已保存</title>
<body><main><h1>Wi-Fi 已保存</h1><p>S31 正在切换网络。连接成功后，已绑定的设备会继续使用原智能体。</p>
<p>请让手机接回平时使用的 Wi-Fi。</p></main></body></html>)html";
#else
extern const char index_html_start[] asm("_binary_wifi_configuration_html_start");
extern const char done_html_start[] asm("_binary_wifi_configuration_done_html_start");
#endif

WifiConfigurationAp::WifiConfigurationAp() {
    event_group_ = xEventGroupCreate();
    language_ = "zh-CN";
    sleep_mode_ = false;
    instance_any_id_ = nullptr;
    instance_got_ip_ = nullptr;
    max_tx_power_ = 0;
    remember_bssid_ = false;
}

std::vector<wifi_ap_record_t> WifiConfigurationAp::GetAccessPoints() {
    std::lock_guard<std::mutex> lock(mutex_);
    return ap_records_;
}

WifiConfigurationAp::~WifiConfigurationAp() {
    Stop();
    if (event_group_) {
        vEventGroupDelete(event_group_);
        event_group_ = nullptr;
    }
}

void WifiConfigurationAp::SetLanguage(const std::string&& language) { language_ = language; }

void WifiConfigurationAp::SetLanguage(const std::string& language) { language_ = language; }

void WifiConfigurationAp::SetSsidPrefix(const std::string&& ssid_prefix) {
    ssid_prefix_ = ssid_prefix;
}

void WifiConfigurationAp::SetSsidPrefix(const std::string& ssid_prefix) {
    ssid_prefix_ = ssid_prefix;
}

void WifiConfigurationAp::Start() {
    exit_requested_ = false;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    scan_started_ = false;
    ap_records_.clear();
#endif
    // Create the timer before the scan handler can receive any scan result.
    // skip_unhandled_events = false so the timer can wake the CPU from light
    // sleep on its own; otherwise the AP-mode scan list would stop refreshing
    // whenever the user paused interacting with the config web UI. See
    // esp_timer_get_next_alarm_for_wake_up in components/esp_timer/src/esp_timer.c.
    esp_timer_create_args_t timer_args = {.callback =
                                              [](void* arg) {
                                                  auto* self =
                                                      static_cast<WifiConfigurationAp*>(arg);
                                                  if (!self->is_connecting_) {
                                                      esp_wifi_scan_start(nullptr, false);
                                                  }
                                              },
                                          .arg = this,
                                          .dispatch_method = ESP_TIMER_TASK,
                                          .name = "wifi_scan_timer",
                                          .skip_unhandled_events = false};
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &scan_timer_));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &WifiConfigurationAp::WifiEventHandler,
                                                        this, &instance_any_id_));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &WifiConfigurationAp::IpEventHandler, this,
                                                        &instance_got_ip_));

    StartAccessPoint();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    std::string pin;
    {
        std::lock_guard<std::mutex> lock(local_pin_mutex_);
        local_pin_.Start(esp_timer_get_time(), esp_random);
        pin = local_pin_.Pin();
    }
    ShowLocalPin(std::move(pin));
#endif
    StartWebServer();
#ifndef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    esp_wifi_scan_start(nullptr, false);
#endif
}

std::string WifiConfigurationAp::GetSsid() {
#if CONFIG_IDF_TARGET_ESP32S31
    return "Yyin";
#else
    // Get MAC and use it to generate a unique SSID
    uint8_t mac[6];
#if CONFIG_IDF_TARGET_ESP32P4
    esp_wifi_get_mac(WIFI_IF_AP, mac);
#else
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
#endif
    char ssid[32];
    snprintf(ssid, sizeof(ssid), "%s-%02X%02X", ssid_prefix_.c_str(), mac[4], mac[5]);
    return std::string(ssid);
#endif
}

std::string WifiConfigurationAp::GetWebServerUrl() {
    // http://192.168.4.1
    return "http://192.168.4.1";
}

void WifiConfigurationAp::StartAccessPoint() {
    // Note: esp_netif_init() and esp_wifi_init() should be called once before calling this method
    // WiFi driver is initialized by WifiManager::Initialize() and kept alive

    // Create the default WiFi AP interface
    ap_netif_ = esp_netif_create_default_wifi_ap();
    station_netif_ = esp_netif_create_default_wifi_sta();

    // Set the router IP address to 192.168.4.1
    esp_netif_ip_info_t ip_info;
    IP4_ADDR(&ip_info.ip, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(ap_netif_);
    esp_netif_set_ip_info(ap_netif_, &ip_info);
    esp_netif_dhcps_start(ap_netif_);

    // Start the DNS server
    dns_server_ = std::make_unique<DnsServer>();
    dns_server_->Start(ip_info.gw);

    // Get the SSID
    std::string ssid = GetSsid();

    // Set the WiFi configuration
    wifi_config_t wifi_config = {};
    strcpy((char*)wifi_config.ap.ssid, ssid.c_str());
    wifi_config.ap.ssid_len = ssid.length();
    wifi_config.ap.max_connection = 4;
    wifi_config.ap.authmode = WIFI_AUTH_OPEN;

    // Start the WiFi Access Point
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());

#ifdef CONFIG_SOC_WIFI_SUPPORT_5G
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
#else
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_2G_ONLY));
#endif

    ESP_LOGI(TAG, "Access Point started with SSID %s", ssid.c_str());

    // Project OTA is also the ordinary form's default for a new device.
#ifdef CONFIG_OTA_URL
    ota_url_ = CONFIG_OTA_URL;
#endif
    // 加载高级配置
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("wifi", NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        // 读取OTA URL
        char ota_url[256] = {0};
        size_t ota_url_size = sizeof(ota_url);
        err = nvs_get_str(nvs, "ota_url", ota_url, &ota_url_size);
        if (err == ESP_OK) {
            ota_url_ = ota_url;
        }

        // 读取WiFi功率
        err = nvs_get_i8(nvs, "max_tx_power", &max_tx_power_);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "WiFi max tx power from NVS: %d", max_tx_power_);
            ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(max_tx_power_));
        } else {
            esp_wifi_get_max_tx_power(&max_tx_power_);
        }

        // 读取BSSID记忆设置
        uint8_t remember_bssid = 0;
        err = nvs_get_u8(nvs, "remember_bssid", &remember_bssid);
        if (err == ESP_OK) {
            remember_bssid_ = remember_bssid != 0;
        } else {
            remember_bssid_ = false;  // 默认值
        }

        // 读取睡眠模式设置
        uint8_t sleep_mode = 0;
        err = nvs_get_u8(nvs, "sleep_mode", &sleep_mode);
        if (err == ESP_OK) {
            sleep_mode_ = sleep_mode != 0;
        } else {
            sleep_mode_ = true;  // 默认值
        }

        nvs_close(nvs);
    }
}

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
namespace {
constexpr char kWifiTokenHeader[] = "X-S31-Wifi-Token";
constexpr uint32_t kPortalAddress = 0xc0a80401;

uint32_t IPv4Address(const sockaddr_storage& address) {
    if (address.ss_family == AF_INET) {
        return ntohl(reinterpret_cast<const sockaddr_in&>(address).sin_addr.s_addr);
    }
#if LWIP_IPV6
    if (address.ss_family == AF_INET6) {
        const auto& ipv6 = reinterpret_cast<const sockaddr_in6&>(address).sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&ipv6)) {
            uint32_t value;
            std::memcpy(&value, ipv6.s6_addr + 12, sizeof(value));
            return ntohl(value);
        }
    }
#endif
    return 0;
}

uint32_t PortalClient(httpd_req_t* request) {
    char host[24]{};
    if (httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) != ESP_OK ||
        (std::strcmp(host, "192.168.4.1") != 0 && std::strcmp(host, "192.168.4.1:80") != 0)) {
        return 0;
    }
    const int socket = httpd_req_to_sockfd(request);
    sockaddr_storage local{}, remote{};
    socklen_t local_size = sizeof(local), remote_size = sizeof(remote);
    if (socket < 0 || getsockname(socket, reinterpret_cast<sockaddr*>(&local), &local_size) != 0 ||
        getpeername(socket, reinterpret_cast<sockaddr*>(&remote), &remote_size) != 0 ||
        IPv4Address(local) != kPortalAddress) {
        return 0;
    }
    const auto address = IPv4Address(remote);
    return address > kPortalAddress && address < (kPortalAddress | 0xff) ? address : 0;
}

esp_err_t SendVerificationResponse(httpd_req_t* request, const char* status, const char* body) {
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_status(request, status);
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "Connection", "close");
    return httpd_resp_sendstr(request, body);
}

esp_err_t FirstSetupStatus(httpd_req_t* request) {
    if (S31TrialTransport::IsRecoverySetup())
        return SendVerificationResponse(request, "200 OK", R"({"state":"network_recovery"})");
    nvs_handle_t storage{};
    auto result = nvs_open(S31FirstSetup::kNamespace, NVS_READONLY, &storage);
    if (result == ESP_OK) {
        size_t length = 0;
        result = nvs_get_str(storage, S31FirstSetup::kNameKey, nullptr, &length);
        nvs_close(storage);
    }
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return SendVerificationResponse(request, "200 OK", R"({"state":"available"})");
    }
    if (result == ESP_OK) {
        return SendVerificationResponse(request, "200 OK", R"({"state":"started"})");
    }
    return SendVerificationResponse(request, "503 Service Unavailable", R"({"error":"setup_unavailable"})");
}

esp_err_t StartFirstSetup(httpd_req_t* request) {
    if (S31TrialTransport::IsRecoverySetup())
        return SendVerificationResponse(request, "409 Conflict", R"({"error":"network_recovery"})");
    char name[S31FirstSetup::kMaxNameBytes + 1]{};
    const auto length = request->content_len;
    if (length == 0 || length >= sizeof(name)) {
        SendVerificationResponse(request, "400 Bad Request", R"({"error":"invalid_name"})");
        return ESP_FAIL;
    }
    for (size_t received = 0; received < length;) {
        const int count = httpd_req_recv(request, name + received, length - received);
        if (count <= 0) {
            return ESP_FAIL;
        }
        received += count;
    }
    if (!S31FirstSetup::ValidName({name, length})) {
        return SendVerificationResponse(request, "400 Bad Request", R"({"error":"invalid_name"})");
    }

    nvs_handle_t storage{};
    auto result = nvs_open(S31FirstSetup::kNamespace, NVS_READWRITE, &storage);
    if (result != ESP_OK) {
        return SendVerificationResponse(request, "503 Service Unavailable", R"({"error":"setup_unavailable"})");
    }
    char saved_name[sizeof(name)]{};
    size_t saved_length = sizeof(saved_name);
    result = nvs_get_str(storage, S31FirstSetup::kNameKey, saved_name, &saved_length);
    if (result == ESP_OK && std::strcmp(saved_name, name) != 0) {
        nvs_close(storage);
        return SendVerificationResponse(request, "409 Conflict", R"({"error":"already_started"})");
    }
    // The HTTP server serializes these handlers. Save just the explicit setup
    // request in one NVS item, leaving Wi-Fi and identity settings alone.
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        result = S31TrialName::MarkNewName(storage);
        if (result == ESP_OK) {
            result = nvs_set_str(storage, S31FirstSetup::kNameKey, name);
        }
        if (result == ESP_OK) {
            result = nvs_commit(storage);
        }
    }
    nvs_close(storage);
    if (result != ESP_OK) {
        return SendVerificationResponse(request, "503 Service Unavailable", R"({"error":"setup_unavailable"})");
    }
    return SendVerificationResponse(request, "200 OK", R"({"state":"started"})");
}
}  // namespace

void WifiConfigurationAp::OnLocalPinChanged(std::function<void(std::string, std::string)> callback) {
    on_local_pin_changed_ = std::move(callback);
}

void WifiConfigurationAp::ShowLocalPin(std::string pin) {
    if (on_local_pin_changed_) {
        on_local_pin_changed_(GetSsid(), std::move(pin));
    }
}

esp_err_t WifiConfigurationAp::VerifyLocalPin(httpd_req_t* request) {
    const auto client = PortalClient(request);
    if (client == 0 || exit_requested_) {
        SendVerificationResponse(request, "403 Forbidden", R"({"error":"portal_unavailable"})");
        return ESP_FAIL;
    }
    char code[LocalProvisioningPin::kPinLength];
    if (request->content_len != sizeof(code)) {
        SendVerificationResponse(request, "400 Bad Request", R"({"error":"invalid_pin_format"})");
        return ESP_FAIL;
    }
    for (size_t received = 0; received < sizeof(code);) {
        const int count = httpd_req_recv(request, code + received, sizeof(code) - received);
        if (count <= 0) {
            return ESP_FAIL;
        }
        received += count;
    }

    using Result = LocalProvisioningPin::Result;
    Result result;
    bool display_changed;
    std::string new_pin;
    char response[64];
    {
        std::lock_guard<std::mutex> lock(local_pin_mutex_);
        const auto revision = local_pin_.Revision();
        result = local_pin_.Verify(std::string_view(code, sizeof(code)), client, esp_timer_get_time(), esp_random);
        display_changed = local_pin_.Revision() != revision;
        if (display_changed) {
            new_pin = local_pin_.Pin();
        }
        if (result == Result::Accepted) {
            const auto token = local_pin_.Token();
            std::snprintf(response, sizeof(response), R"({"token":"%.*s"})", static_cast<int>(token.size()), token.data());
        }
    }
    if (display_changed) {
        ShowLocalPin(std::move(new_pin));
    }
    switch (result) {
        case Result::Accepted:
            return SendVerificationResponse(request, "200 OK", response);
        case Result::Renewed:
            return SendVerificationResponse(request, "409 Conflict", R"({"error":"pin_renewed"})");
        case Result::Locked:
            return SendVerificationResponse(request, "429 Too Many Requests", R"({"error":"pin_locked"})");
        case Result::AlreadyVerified:
            return SendVerificationResponse(request, "409 Conflict", R"({"error":"pin_used"})");
        default:
            return SendVerificationResponse(request, "403 Forbidden", R"({"error":"incorrect_pin"})");
    }
}
#endif

bool WifiConfigurationAp::AuthorizeProvisioning(httpd_req_t* request) {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    const auto client = PortalClient(request);
    if (client != 0 && !exit_requested_) {
        char token[LocalProvisioningPin::kTokenLength + 1]{};
        const bool supplied = httpd_req_get_hdr_value_str(request, kWifiTokenHeader, token, sizeof(token)) == ESP_OK;
        std::string new_pin;
        {
            std::lock_guard<std::mutex> lock(local_pin_mutex_);
            const auto now = esp_timer_get_time();
            const auto revision = local_pin_.Revision();
            local_pin_.Refresh(now, esp_random);
            if (local_pin_.Revision() != revision) {
                new_pin = local_pin_.Pin();
            }
            if (supplied && local_pin_.HasAccess(token, client, now)) {
                return true;
            }
        }
        if (!new_pin.empty()) {
            ShowLocalPin(std::move(new_pin));
        }
    }
    SendVerificationResponse(request, "403 Forbidden", R"({"error":"pin_required"})");
    return false;
#else
    (void)request;
    return true;
#endif
}

void WifiConfigurationAp::StartWebServer() {
    // Start the web server
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    config.stack_size = 12288;
#endif
    config.max_uri_handlers = 24;
    config.uri_match_fn = httpd_uri_match_wildcard;
    // 5G Network takes longer to connect
    config.recv_wait_timeout = 15;
    config.send_wait_timeout = 15;
    ESP_ERROR_CHECK(httpd_start(&server_, &config));

    // Register the index.html file
    httpd_uri_t index_html = {.uri = "/",
                              .method = HTTP_GET,
                              .handler = [](httpd_req_t* req) -> esp_err_t {
                                  httpd_resp_set_hdr(req, "Connection", "close");
                                  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                                  httpd_resp_set_type(req, "text/html; charset=utf-8");
                                  return httpd_resp_send(req, index_html_start, sizeof(index_html_start) - 1);
#else
                                  httpd_resp_send(req, index_html_start, strlen(index_html_start));
                                  return ESP_OK;
#endif
                              },
                              .user_ctx = NULL};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &index_html));

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    const httpd_uri_t verify_pin = {
        .uri = "/provisioning/verify",
        .method = HTTP_POST,
        .handler = [](httpd_req_t* req) {
            return static_cast<WifiConfigurationAp*>(req->user_ctx)->VerifyLocalPin(req);
        },
        .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &verify_pin));

    const httpd_uri_t setup_status = {
        .uri = "/provisioning/setup",
        .method = HTTP_GET,
        .handler = [](httpd_req_t* req) {
            auto* self = static_cast<WifiConfigurationAp*>(req->user_ctx);
            return self->AuthorizeProvisioning(req) ? FirstSetupStatus(req) : ESP_FAIL;
        },
        .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &setup_status));
    const httpd_uri_t start_setup = {
        .uri = "/provisioning/setup",
        .method = HTTP_POST,
        .handler = [](httpd_req_t* req) {
            auto* self = static_cast<WifiConfigurationAp*>(req->user_ctx);
            return self->AuthorizeProvisioning(req) ? StartFirstSetup(req) : ESP_FAIL;
        },
        .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &start_setup));
#endif

    // Register the /saved/list URI
    httpd_uri_t saved_list = {.uri = "/saved/list",
                              .method = HTTP_GET,
                              .handler = [](httpd_req_t* req) -> esp_err_t {
                                  if (!static_cast<WifiConfigurationAp*>(req->user_ctx)->AuthorizeProvisioning(req))
                                      return ESP_OK;
                                  auto ssid_list = SsidManager::GetInstance().GetSsidList();
                                  auto* list = cJSON_CreateArray();
                                  if (!list)
                                      return ESP_ERR_NO_MEM;
                                  for (const auto& ssid : ssid_list) {
                                      cJSON_AddItemToArray(list,
                                                           cJSON_CreateString(ssid.ssid.c_str()));
                                  }
                                  char* json_str = cJSON_PrintUnformatted(list);
                                  cJSON_Delete(list);
                                  if (!json_str)
                                      return ESP_ERR_NO_MEM;
                                  httpd_resp_set_type(req, "application/json");
                                  httpd_resp_set_hdr(req, "Connection", "close");
                                  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
                                  cJSON_free(json_str);
                                  return ESP_OK;
                              },
                              .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &saved_list));

    // Register the /saved/set_default URI
    httpd_uri_t saved_set_default = {.uri = "/saved/set_default",
                                     .method = HTTP_GET,
                                     .handler = [](httpd_req_t* req) -> esp_err_t {
                                         if (!static_cast<WifiConfigurationAp*>(req->user_ctx)->AuthorizeProvisioning(req))
                                             return ESP_OK;
                                         std::string uri = req->uri;
                                         auto pos = uri.find("?index=");
                                         if (pos != std::string::npos) {
                                             int index = -1;
                                             sscanf(&req->uri[pos + 7], "%d", &index);
                                             ESP_LOGI(TAG, "Set default item %d", index);
                                             SsidManager::GetInstance().SetDefaultSsid(index);
                                         }
                                         // send {}
                                         httpd_resp_set_type(req, "application/json");
                                         httpd_resp_set_hdr(req, "Connection", "close");
                                         httpd_resp_send(req, "{}", HTTPD_RESP_USE_STRLEN);
                                         return ESP_OK;
                                     },
                                     .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &saved_set_default));

    // Register the /saved/delete URI
    httpd_uri_t saved_delete = {.uri = "/saved/delete",
                                .method = HTTP_GET,
                                .handler = [](httpd_req_t* req) -> esp_err_t {
                                    if (!static_cast<WifiConfigurationAp*>(req->user_ctx)->AuthorizeProvisioning(req))
                                        return ESP_OK;
                                    std::string uri = req->uri;
                                    auto pos = uri.find("?index=");
                                    if (pos != std::string::npos) {
                                        int index = -1;
                                        sscanf(&req->uri[pos + 7], "%d", &index);
                                        ESP_LOGI(TAG, "Delete saved list item %d", index);
                                        SsidManager::GetInstance().RemoveSsid(index);
                                    }
                                    // send {}
                                    httpd_resp_set_type(req, "application/json");
                                    httpd_resp_set_hdr(req, "Connection", "close");
                                    httpd_resp_send(req, "{}", HTTPD_RESP_USE_STRLEN);
                                    return ESP_OK;
                                },
                                .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &saved_delete));

    // Register the /scan URI
    httpd_uri_t scan = {
        .uri = "/scan",
        .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            auto* this_ = static_cast<WifiConfigurationAp*>(req->user_ctx);
            if (!this_->AuthorizeProvisioning(req))
                return ESP_OK;
            std::lock_guard<std::mutex> lock(this_->mutex_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (!this_->scan_started_) {
                this_->scan_started_ = esp_wifi_scan_start(nullptr, false) == ESP_OK;
            }
#endif

            // Check if 5G is supported
            bool support_5g = false;
#ifdef CONFIG_SOC_WIFI_SUPPORT_5G
            support_5g = true;
#endif

            // Send the scan results as JSON
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_sendstr_chunk(req, "{\"support_5g\":");
            httpd_resp_sendstr_chunk(req, support_5g ? "true" : "false");
            httpd_resp_sendstr_chunk(req, ",\"aps\":[");
            for (int i = 0; i < this_->ap_records_.size(); i++) {
                ESP_LOGI(TAG, "SSID: %s, RSSI: %d, Authmode: %d", (char*)this_->ap_records_[i].ssid,
                         this_->ap_records_[i].rssi, this_->ap_records_[i].authmode);
                auto* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "ssid",
                                        reinterpret_cast<const char*>(this_->ap_records_[i].ssid));
                cJSON_AddNumberToObject(item, "rssi", this_->ap_records_[i].rssi);
                cJSON_AddNumberToObject(item, "authmode", this_->ap_records_[i].authmode);
                char* encoded = cJSON_PrintUnformatted(item);
                cJSON_Delete(item);
                if (!encoded)
                    return ESP_ERR_NO_MEM;
                httpd_resp_sendstr_chunk(req, encoded);
                cJSON_free(encoded);
                if (i < this_->ap_records_.size() - 1) {
                    httpd_resp_sendstr_chunk(req, ",");
                }
            }
            httpd_resp_sendstr_chunk(req, "]}");
            httpd_resp_sendstr_chunk(req, NULL);
            return ESP_OK;
        },
        .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &scan));

    // Register the form submission
    httpd_uri_t form_submit = {
        .uri = "/submit",
        .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            auto* this_ = static_cast<WifiConfigurationAp*>(req->user_ctx);
            // Close after the denial so httpd does not drain an unauthorized credential body.
            if (!this_->AuthorizeProvisioning(req))
                return ESP_FAIL;
            char* buf;
            size_t buf_len = req->content_len;
            if (buf_len > 1024) {  // 限制最大请求体大小
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Payload too large");
                return ESP_FAIL;
            }

            buf = (char*)malloc(buf_len + 1);
            if (!buf) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                    "Failed to allocate memory");
                return ESP_FAIL;
            }

            size_t received = 0;
            int ret = 1;
            while (received < buf_len) {
                ret = httpd_req_recv(req, buf + received, buf_len - received);
                if (ret <= 0)
                    break;
                received += ret;
            }
            if (ret <= 0 || received != buf_len) {
                free(buf);
                if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                    httpd_resp_send_408(req);
                } else {
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                }
                return ESP_FAIL;
            }
            buf[received] = '\0';

            // 解析 JSON 数据
            cJSON* json = cJSON_Parse(buf);
            free(buf);
            if (!json) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
                return ESP_FAIL;
            }

            cJSON* ssid_item = cJSON_GetObjectItemCaseSensitive(json, "ssid");
            cJSON* password_item = cJSON_GetObjectItemCaseSensitive(json, "password");

            if (!cJSON_IsString(ssid_item) || !ssid_item->valuestring || !*ssid_item->valuestring ||
                (strlen(ssid_item->valuestring) >= 33)) {
                cJSON_Delete(json);
                httpd_resp_send(req, "{\"success\":false,\"error\":\"Invalid SSID\"}",
                                HTTPD_RESP_USE_STRLEN);
                return ESP_OK;
            }

            std::string ssid_str = ssid_item->valuestring;
            if (password_item && (!cJSON_IsString(password_item) || !password_item->valuestring ||
                                  strlen(password_item->valuestring) > 64)) {
                cJSON_Delete(json);
                httpd_resp_send(req, "{\"success\":false,\"error\":\"Invalid Wi-Fi password\"}",
                                HTTPD_RESP_USE_STRLEN);
                return ESP_OK;
            }
            std::string password_str = password_item ? password_item->valuestring : "";
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            const bool use_saved_wifi = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "use_saved_wifi"));
            if (use_saved_wifi) {
                const auto& profiles = SsidManager::GetInstance().GetSsidList();
                const auto profile = std::find_if(profiles.begin(), profiles.end(), [&ssid_str](const auto& item) {
                    return item.ssid == ssid_str;
                });
                if (profile == profiles.end()) {
                    cJSON_Delete(json);
                    httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"该 Wi-Fi 尚未保存，请填写密码\"}");
                    return ESP_OK;
                }
                password_str = profile->password;
            }
#endif

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            const bool rediscover = S31TrialTransport::IsRecoverySetup() || use_saved_wifi;
#else
            constexpr bool rediscover = false;
#endif
            std::string ota_url = this_->ota_url_;
            auto* ota = cJSON_GetObjectItemCaseSensitive(json, "ota_url");
            if (!rediscover && cJSON_IsString(ota)) {
                const std::string target = ota->valuestring;
                if (target.size() > 255 || target.find_first_of("\r\n\t @#") != std::string::npos ||
                    !(target.rfind("http://", 0) == 0 || target.rfind("https://", 0) == 0)) {
                    cJSON_Delete(json);
                    httpd_resp_send(req, "{\"success\":false,\"error\":\"服务端地址无效\"}",
                                    HTTPD_RESP_USE_STRLEN);
                    return ESP_OK;
                }
                ota_url = target;
            }
            if (!this_->ConnectToWifi(ssid_str, password_str)) {
                cJSON_Delete(json);
                const int reason = this_->failure_reason_.load();
                const char* message =
                    reason == WIFI_REASON_AUTH_FAIL || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT
                        ? "{\"success\":false,\"error\":\"Wi-Fi 密码或认证失败，请检查后重试\"}"
                    : reason == WIFI_REASON_NO_AP_FOUND
                        ? "{\"success\":false,\"error\":\"找不到该 Wi-Fi，请检查路由器和网络名称\"}"
                    : this_->associated_.load()
                        ? "{\"success\":false,\"error\":\"已连接路由器，但未取得 IP，请检查 DHCP "
                          "后重试\"}"
                        : "{\"success\":false,\"error\":\"Wi-Fi "
                          "连接超时或失败，请检查信号后重试\"}";
                httpd_resp_send(req, message, HTTPD_RESP_USE_STRLEN);
                return ESP_OK;
            }

#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            bool checked_ota = false;
            if (rediscover) {
                // Reselecting a saved Wi-Fi may move to a different subnet.
                // Only the existing signed discovery path can adopt its new address.
                ESP_LOGW(TAG, "S31_NETWORK_AUTO_LOOKUP");
                esp_netif_ip_info_t station{};
                const bool has_subnet = this_->station_netif_ &&
                    esp_netif_get_ip_info(this_->station_netif_, &station) == ESP_OK &&
                    station.ip.addr != 0 && station.netmask.addr != 0;
                std::vector<std::string> known;
                auto remember = [&](std::string url) {
                    const auto address = S31TrialTransport::HostOf(url);
                    in_addr ip{};
                    if (!has_subnet || !address || inet_pton(AF_INET, address->c_str(), &ip) != 1 ||
                        ip.s_addr == station.ip.addr ||
                        ((ip.s_addr ^ station.ip.addr) & station.netmask.addr) != 0 ||
                        std::find(known.begin(), known.end(), url) != known.end())
                        return;
                    known.push_back(std::move(url));
                };

                addrinfo hint{}, *resolved = nullptr;
                hint.ai_family = AF_INET;
                hint.ai_socktype = SOCK_STREAM;
                if (getaddrinfo("xz-73b8.local", nullptr, &hint, &resolved) == 0 && resolved) {
                    char address[INET_ADDRSTRLEN]{};
                    const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(resolved->ai_addr);
                    if (inet_ntop(AF_INET, &ipv4->sin_addr, address, sizeof(address)))
                        remember(std::string("https://") + address + ":8001/xiaozhi/ota/");
                }
                if (resolved)
                    freeaddrinfo(resolved);
                const bool mdns_resolved = !known.empty();

                // Some access points forward unicast between bands but
                // suppress mDNS. Limit fallback to the saved and original
                // console addresses on this station's own subnet.
                remember(ota_url);
                constexpr std::string_view original(S31TrialTransport::kOtaUrl);
                const auto end = original.find(':', 7);
                if (end != std::string_view::npos)
                    remember("https://" + std::string(original.substr(7, end - 7)) + ":8001/xiaozhi/ota/");

                ota_url.clear();
                for (size_t index = 0; index < known.size(); ++index) {
                    if (!S31TrialTransport::ProbeSetupTarget(known[index]))
                        continue;
                    ota_url = std::move(known[index]);
                    checked_ota = true;
                    ESP_LOGW(TAG, "%s", (mdns_resolved && index == 0) ?
                             "S31_NETWORK_DISCOVERY_OK" : "S31_NETWORK_DISCOVERY_KNOWN_HOST");
                    ESP_LOGW(TAG, "S31_NETWORK_AUTH_CHECK_OK");
                    break;
                }
                if (ota_url.empty() && has_subnet) {
                    ota_url = TryDirectConsole(station, known);
                    if (!ota_url.empty()) {
                        checked_ota = true;
                        ESP_LOGW(TAG, "S31_NETWORK_DISCOVERY_DIRECT");
                        ESP_LOGW(TAG, "S31_NETWORK_AUTH_CHECK_OK");
                    }
                }
                if (ota_url.empty()) {
                    ESP_LOGW(TAG, "%s", known.empty() ? "S31_NETWORK_DISCOVERY_NO_HOST" :
                             "S31_NETWORK_AUTH_CHECK_FAILED");
                    esp_wifi_disconnect();
                    cJSON_Delete(json);
                    httpd_resp_sendstr(req, known.empty()
                        ? "{\"success\":false,\"error\":\"已连上 Wi-Fi，未找到原来的智控台。请确认智控台和设备在同一局域网。\"}"
                        : "{\"success\":false,\"error\":\"已连上 Wi-Fi，无法连通原来的智控台语音服务。请确认电脑与设备所在的网络可以互通。\"}");
                    return ESP_OK;
                }
            }
            if (!checked_ota && ota_url.starts_with("https://") && !S31TrialTransport::ProbeSetupTarget(ota_url)) {
                ESP_LOGW(TAG, "S31_NETWORK_AUTH_CHECK_FAILED");
                esp_wifi_disconnect();
                cJSON_Delete(json);
                httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"语音服务验证未通过。请确认智控台上的语音服务已开启，再试一次。\"}");
                return ESP_OK;
            }
#endif
            // Keep the station connected through discovery and the authenticated server probe.
            esp_wifi_disconnect();
            const bool changed_ota = ota_url != this_->ota_url_;
            const bool saved = this_->Save(ssid_str, password_str, changed_ota ? &ota_url : nullptr);
            if (saved && changed_ota) {
                this_->ota_url_ = std::move(ota_url);
            }
            cJSON_Delete(json);
            if (!saved || !this_->ScheduleExit()) {
                httpd_resp_send(req, "{\"success\":false,\"error\":\"配置保存或切换失败，请重试\"}",
                                HTTPD_RESP_USE_STRLEN);
                return ESP_OK;
            }
            // 设置成功响应
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_send(
                req, "{\"success\":true,\"state\":\"saved\",\"next\":\"waiting_for_server\"}",
                HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        },
        .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &form_submit));

    // Register the done.html page
    httpd_uri_t done_html = {.uri = "/done.html",
                             .method = HTTP_GET,
                             .handler = [](httpd_req_t* req) -> esp_err_t {
                                 httpd_resp_set_hdr(req, "Connection", "close");
                                 httpd_resp_send(req, done_html_start, strlen(done_html_start));
                                 return ESP_OK;
                             },
                             .user_ctx = NULL};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &done_html));

    // Register the exit endpoint - exits config mode without rebooting
    httpd_uri_t exit_config = {.uri = "/exit",
                               .method = HTTP_POST,
                               .handler = [](httpd_req_t* req) -> esp_err_t {
                                   auto* this_ = static_cast<WifiConfigurationAp*>(req->user_ctx);
                                   if (!this_->AuthorizeProvisioning(req))
                                       return ESP_OK;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                                   if (S31TrialTransport::IsRecoverySetup()) {
                                       httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Select a Wi-Fi network to recover voice");
                                       return ESP_OK;
                                   }
                                   if (!this_->ScheduleExit()) {
                                       httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not exit setup");
                                       return ESP_OK;
                                   }
#endif

                                   // 设置响应头，防止浏览器缓存
                                   httpd_resp_set_type(req, "application/json");
                                   httpd_resp_set_hdr(req, "Cache-Control", "no-store");
                                   httpd_resp_set_hdr(req, "Connection", "close");
                                   // 发送响应
                                   httpd_resp_send(req, "{\"success\":true}",
                                                   HTTPD_RESP_USE_STRLEN);

#ifndef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                                   this_->ScheduleExit();
#endif

                                   return ESP_OK;
                               },
                               .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &exit_config));

    auto captive_portal_handler = [](httpd_req_t* req) -> esp_err_t {
        auto* this_ = static_cast<WifiConfigurationAp*>(req->user_ctx);
        std::string url = this_->GetWebServerUrl() + "/?lang=" + this_->language_ +
                          "&_=" + std::to_string(esp_timer_get_time());
        // Set content type to prevent browser warnings
        httpd_resp_set_type(req, "text/html");
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", url.c_str());
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    };

    // Register all common captive portal detection endpoints
    const char* captive_portal_urls[] = {
        "/hotspot-detect.html",       // Apple
        "/generate_204*",             // Android
        "/mobile/status.php",         // Android
        "/check_network_status.txt",  // Windows
        "/ncsi.txt",                  // Windows
        "/fwlink/",                   // Microsoft
        "/connectivity-check.html",   // Firefox
        "/success.txt",               // Various
        "/portal.html",               // Various
        "/library/test/success.html"  // Apple
    };

    for (const auto& url : captive_portal_urls) {
        httpd_uri_t redirect_uri = {
            .uri = url, .method = HTTP_GET, .handler = captive_portal_handler, .user_ctx = this};
        ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &redirect_uri));
    }

    // Register the /advanced/config URI
    httpd_uri_t advanced_config = {
        .uri = "/advanced/config",
        .method = HTTP_GET,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            // 获取当前对象
            auto* this_ = static_cast<WifiConfigurationAp*>(req->user_ctx);
            if (!this_->AuthorizeProvisioning(req))
                return ESP_OK;

            // 创建JSON对象
            cJSON* json = cJSON_CreateObject();
            if (!json) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create JSON");
                return ESP_FAIL;
            }

            // 添加配置项到JSON
            if (!this_->ota_url_.empty()) {
                cJSON_AddStringToObject(json, "ota_url", this_->ota_url_.c_str());
            }
            cJSON_AddNumberToObject(json, "max_tx_power", this_->max_tx_power_);
            cJSON_AddBoolToObject(json, "remember_bssid", this_->remember_bssid_);
            cJSON_AddBoolToObject(json, "sleep_mode", this_->sleep_mode_);
            cJSON_AddBoolToObject(json, "show_ota_config", this_->show_ota_config_);
            cJSON_AddBoolToObject(json, "show_sleep_config", this_->show_sleep_config_);

            // 发送JSON响应
            char* json_str = cJSON_PrintUnformatted(json);
            cJSON_Delete(json);
            if (!json_str) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to print JSON");
                return ESP_FAIL;
            }

            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_send(req, json_str, strlen(json_str));
            free(json_str);
            return ESP_OK;
        },
        .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &advanced_config));

    // Register the /advanced/submit URI
    httpd_uri_t advanced_submit = {
        .uri = "/advanced/submit",
        .method = HTTP_POST,
        .handler = [](httpd_req_t* req) -> esp_err_t {
            if (!static_cast<WifiConfigurationAp*>(req->user_ctx)->AuthorizeProvisioning(req))
                return ESP_OK;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (S31TrialTransport::IsRecoverySetup()) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Select a Wi-Fi network to recover voice");
                return ESP_OK;
            }
#endif
            char* buf;
            size_t buf_len = req->content_len;
            if (buf_len > 1024) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Payload too large");
                return ESP_FAIL;
            }

            buf = (char*)malloc(buf_len + 1);
            if (!buf) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                    "Failed to allocate memory");
                return ESP_FAIL;
            }

            int ret = httpd_req_recv(req, buf, buf_len);
            if (ret <= 0) {
                free(buf);
                if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                    httpd_resp_send_408(req);
                } else {
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to receive request");
                }
                return ESP_FAIL;
            }
            buf[ret] = '\0';

            // 解析JSON数据
            cJSON* json = cJSON_Parse(buf);
            free(buf);
            if (!json) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
                return ESP_FAIL;
            }

            // 获取当前对象
            auto* this_ = static_cast<WifiConfigurationAp*>(req->user_ctx);

            // 打开NVS
            nvs_handle_t nvs;
            esp_err_t err = nvs_open("wifi", NVS_READWRITE, &nvs);
            if (err != ESP_OK) {
                cJSON_Delete(json);
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to open NVS");
                return ESP_FAIL;
            }

            // 保存OTA URL
            cJSON* ota_url = cJSON_GetObjectItem(json, "ota_url");
            if (cJSON_IsString(ota_url) && ota_url->valuestring) {
                this_->ota_url_ = ota_url->valuestring;
                err = nvs_set_str(nvs, "ota_url", this_->ota_url_.c_str());
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to save OTA URL: %d", err);
                }
            }

            // 保存WiFi功率
            cJSON* max_tx_power = cJSON_GetObjectItem(json, "max_tx_power");
            if (cJSON_IsNumber(max_tx_power)) {
                this_->max_tx_power_ = max_tx_power->valueint;
                err = esp_wifi_set_max_tx_power(this_->max_tx_power_);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to set WiFi power: %d", err);
                    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                        "Failed to set WiFi power");
                    return ESP_FAIL;
                }
                err = nvs_set_i8(nvs, "max_tx_power", this_->max_tx_power_);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to save WiFi power: %d", err);
                }
            }

            // 保存BSSID记忆设置
            cJSON* remember_bssid = cJSON_GetObjectItem(json, "remember_bssid");
            if (cJSON_IsBool(remember_bssid)) {
                this_->remember_bssid_ = cJSON_IsTrue(remember_bssid);
                err = nvs_set_u8(nvs, "remember_bssid", this_->remember_bssid_ ? 1 : 0);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to save remember_bssid: %d", err);
                }
            }

            // 保存睡眠模式设置
            cJSON* sleep_mode = cJSON_GetObjectItem(json, "sleep_mode");
            if (cJSON_IsBool(sleep_mode)) {
                this_->sleep_mode_ = cJSON_IsTrue(sleep_mode);
                err = nvs_set_u8(nvs, "sleep_mode", this_->sleep_mode_ ? 1 : 0);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to save sleep_mode: %d", err);
                }
            }

            // 提交更改
            err = nvs_commit(nvs);
            nvs_close(nvs);
            cJSON_Delete(json);

            if (err != ESP_OK) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                    "Failed to save configuration");
                return ESP_FAIL;
            }

            // 发送成功响应
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);

            ESP_LOGI(
                TAG,
                "Saved settings: ota_url=%s, max_tx_power=%d, remember_bssid=%d, sleep_mode=%d",
                this_->ota_url_.c_str(), this_->max_tx_power_, this_->remember_bssid_,
                this_->sleep_mode_);
            return ESP_OK;
        },
        .user_ctx = this};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server_, &advanced_submit));

    ESP_LOGI(TAG, "Web server started");
}

bool WifiConfigurationAp::ConnectToWifi(const std::string& ssid, const std::string& password) {
    if (ssid.empty()) {
        ESP_LOGE(TAG, "SSID cannot be empty");
        return false;
    }

    if (ssid.length() > 32) {  // WiFi SSID 最大长度
        ESP_LOGE(TAG, "SSID too long");
        return false;
    }

    if (password.length() > 64) {
        ESP_LOGE(TAG, "Password too long");
        return false;
    }

    is_connecting_ = true;
    failure_reason_ = 0;
    associated_ = false;
    last_connected_channel_ = 0;

    // Upper-level retry loop with delay between attempts.
    //
    // Background: in APSTA mode the captive-portal session is on the AP
    // beacon channel (typically 1), and the target home AP is on some
    // other channel (e.g. 10). When ConnectToWifi triggers, esp-wifi
    // performs a Channel Switch Announcement to move both AP and STA to
    // the home AP's channel, then immediately issues an association
    // request. The home AP frequently responds with "Association
    // Response status=30 (Refused Temporarily)" + a Comeback Time in
    // TUs (= ~1.1s for Buffalo routers, observed) because its own
    // state hasn't settled yet for the new station.
    //
    // The ESP-IDF wifi driver's failure_retry_cnt issues re-association
    // attempts back-to-back (within a few ms) and does not honor the
    // 802.11 Comeback Time, so every driver-internal retry is refused
    // the same way and the first ConnectToWifi() call returns failure.
    // By the time the user clicks "submit" a second time (~8s later)
    // the AP has fully settled and association succeeds on the first
    // try — which is why users observe "it always fails the first
    // time, then works".
    //
    // Fix: when an attempt fails, wait long enough for the comeback
    // timer + AP state settle (~3s is safe), then retry once. This
    // produces a single user-visible success path instead of forcing
    // the user to resubmit. The driver-internal retries (set below
    // via failure_retry_cnt) are kept as a secondary safety net.
    constexpr int kMaxAttempts = 2;
    constexpr int kRetryDelayMs = 3000;
    bool connected = false;

    for (int attempt = 1; attempt <= kMaxAttempts && !connected; ++attempt) {
        if (attempt > 1) {
            ESP_LOGI(TAG,
                     "WiFi attempt %d/%d after %d ms delay "
                     "(waiting for AP comeback timer + state settle)",
                     attempt, kMaxAttempts, kRetryDelayMs);
            vTaskDelay(pdMS_TO_TICKS(kRetryDelayMs));
        }

        xEventGroupClearBits(event_group_, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
        esp_wifi_scan_stop();

        wifi_config_t wifi_config;
        bzero(&wifi_config, sizeof(wifi_config));
        size_t ssid_len = ssid.size();
        if (ssid_len > sizeof(wifi_config.sta.ssid)) {
            ssid_len = sizeof(wifi_config.sta.ssid);
        }
        memcpy(wifi_config.sta.ssid, ssid.data(), ssid_len);

        size_t password_len = password.size();
        if (password_len > sizeof(wifi_config.sta.password)) {
            password_len = sizeof(wifi_config.sta.password);
        }
        memcpy(wifi_config.sta.password, password.data(), password_len);
        wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        wifi_config.sta.failure_retry_cnt = 1;

        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
        auto ret = esp_wifi_connect();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_connect failed: %d (attempt %d/%d)", ret, attempt,
                     kMaxAttempts);
            continue;
        }
        ESP_LOGI(TAG, "Connecting to WiFi %s (attempt %d/%d)", ssid.c_str(), attempt, kMaxAttempts);

        // Wait for the connection to complete for 10 or 25 seconds.
        EventBits_t bits =
            xEventGroupWaitBits(event_group_, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdTRUE, pdFALSE,
#ifdef CONFIG_SOC_WIFI_SUPPORT_5G
                                pdMS_TO_TICKS(25000)
#else
                                pdMS_TO_TICKS(10000)
#endif
            );

        if (bits & WIFI_CONNECTED_BIT) {
            connected = true;
        } else {
            const bool timed_out = (bits == 0);
            if (timed_out) {
                // Timeout — neither WIFI_CONNECTED_BIT nor WIFI_FAIL_BIT
                // was set, so WIFI_EVENT_STA_DISCONNECTED has not fired
                // and the driver may still be in `connecting` state.
                // Cancel the in-flight attempt explicitly before the
                // retry delay; without this the next esp_wifi_connect()
                // can return ESP_ERR_WIFI_STATE on a connecting-state
                // driver (per esp_wifi.h attention 3), making the retry
                // a no-op on slow / event-dropping APs.
                esp_wifi_disconnect();
            }
            ESP_LOGW(TAG, "Attempt %d/%d %s%s", attempt, kMaxAttempts,
                     timed_out ? "timed out (driver may still be connecting)" : "failed",
                     attempt < kMaxAttempts ? " — will retry" : "");
        }
    }
    is_connecting_ = false;

    if (connected) {
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            last_connected_channel_ = ap_info.primary;
        }
        ESP_LOGI(TAG, "Connected to WiFi %s, channel %u", ssid.c_str(), last_connected_channel_);
        return true;
    } else {
        ESP_LOGE(TAG, "Failed to connect to WiFi %s after %d attempts", ssid.c_str(), kMaxAttempts);
        return false;
    }
}

bool WifiConfigurationAp::Save(const std::string& ssid, const std::string& password, const std::string* ota_url) {
    uint8_t channel = last_connected_channel_;
    if (channel == 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& rec : ap_records_) {
            if (ssid == reinterpret_cast<const char*>(rec.ssid)) {
                channel = rec.primary;
                break;
            }
        }
    }
    ESP_LOGI(TAG, "Save SSID %s channel %u", ssid.c_str(), channel);
    auto& profiles = SsidManager::GetInstance();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    if (!profiles.BeginProvisioning(ssid, password, ota_url ? *ota_url : std::string{})) {
        return false;
    }
    const bool saved = profiles.CommitProvisioning(ssid, channel);
    if (!saved) {
        profiles.CancelProvisioning();
    }
    return saved;
#else
    return profiles.AddSsid(ssid, password, channel, ota_url ? *ota_url : ota_url_);
#endif
}

bool WifiConfigurationAp::ScheduleExit() {
    if (exit_requested_.exchange(true))
        return true;
    if (xTaskCreate(
            [](void* context) {
                auto* self = static_cast<WifiConfigurationAp*>(context);
                vTaskDelay(pdMS_TO_TICKS(2500));
                if (self->on_exit_requested_)
                    self->on_exit_requested_();
                vTaskDelete(nullptr);
            },
            "exit_config", 4096, this, 5, nullptr) != pdPASS) {
        exit_requested_ = false;
        return false;
    }
    return true;
}

void WifiConfigurationAp::OnExitRequested(std::function<void()> callback) {
    on_exit_requested_ = callback;
}

void WifiConfigurationAp::WifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id,
                                           void* event_data) {
    WifiConfigurationAp* self = static_cast<WifiConfigurationAp*>(arg);
    if (event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t* event = (wifi_event_ap_staconnected_t*)event_data;
        ESP_LOGI(TAG, "Station " MACSTR " joined, AID=%d", MAC2STR(event->mac), event->aid);
    } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t* event = (wifi_event_ap_stadisconnected_t*)event_data;
        ESP_LOGI(TAG, "Station " MACSTR " left, AID=%d", MAC2STR(event->mac), event->aid);
    } else if (event_id == WIFI_EVENT_STA_CONNECTED) {
        self->associated_ = true;
    } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        self->failure_reason_ = static_cast<wifi_event_sta_disconnected_t*>(event_data)->reason;
        xEventGroupSetBits(self->event_group_, WIFI_FAIL_BIT);
    } else if (event_id == WIFI_EVENT_SCAN_DONE) {
        std::lock_guard<std::mutex> lock(self->mutex_);
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (!self->scan_started_) {
            return;
        }
#endif
        uint16_t ap_num = 0;
        esp_wifi_scan_get_ap_num(&ap_num);

        self->ap_records_.resize(ap_num);
        esp_wifi_scan_get_ap_records(&ap_num, self->ap_records_.data());

        // 扫描完成，等待10秒后再次扫描
        esp_timer_start_once(self->scan_timer_, 10 * 1000000);
    }
}

void WifiConfigurationAp::IpEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id,
                                         void* event_data) {
    WifiConfigurationAp* self = static_cast<WifiConfigurationAp*>(arg);
    if (event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*)event_data;
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
        if (event->esp_netif != self->station_netif_ || !self->is_connecting_) {
            return;
        }
#endif
        ESP_LOGI(TAG, "Got IP:" IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(self->event_group_, WIFI_CONNECTED_BIT);
    }
}

#if !CONFIG_IDF_TARGET_ESP32P4
void WifiConfigurationAp::StartSmartConfig() {
#ifndef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    // 注册SmartConfig事件处理器
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        SC_EVENT, ESP_EVENT_ANY_ID, &WifiConfigurationAp::SmartConfigEventHandler, this,
        &sc_event_instance_));

    // 初始化SmartConfig配置
    smartconfig_start_config_t cfg = SMARTCONFIG_START_CONFIG_DEFAULT();
    // cfg.esp_touch_v2_enable_crypt = true;
    // cfg.esp_touch_v2_key = "1234567890123456"; // 设置16字节加密密钥

    // 启动SmartConfig服务
    ESP_ERROR_CHECK(esp_smartconfig_start(&cfg));
#endif
    ESP_LOGI(TAG, "SmartConfig started");
}

void WifiConfigurationAp::SmartConfigEventHandler(void* arg, esp_event_base_t event_base,
                                                  int32_t event_id, void* event_data) {
    WifiConfigurationAp* self = static_cast<WifiConfigurationAp*>(arg);

    if (event_base == SC_EVENT) {
        switch (event_id) {
            case SC_EVENT_SCAN_DONE:
                ESP_LOGI(TAG, "SmartConfig scan done");
                break;
            case SC_EVENT_FOUND_CHANNEL:
                ESP_LOGI(TAG, "Found SmartConfig channel");
                break;
            case SC_EVENT_GOT_SSID_PSWD: {
                ESP_LOGI(TAG, "Got SmartConfig credentials");
                smartconfig_event_got_ssid_pswd_t* evt =
                    (smartconfig_event_got_ssid_pswd_t*)event_data;

                char ssid[33] = {0};
                char password[65] = {0};
                memcpy(ssid, evt->ssid, sizeof(evt->ssid));
                memcpy(password, evt->password, sizeof(evt->password));
                ESP_LOGI(TAG, "SmartConfig SSID: %s, Password: %s", ssid, password);
                // 尝试连接WiFi会失败，故不连接
                self->Save(ssid, password);
                // 延迟退出配网模式
                xTaskCreate(
                    [](void* ctx) {
                        ESP_LOGI(TAG, "Exiting config mode in 1 second");
                        vTaskDelay(pdMS_TO_TICKS(1000));
                        auto* self = static_cast<WifiConfigurationAp*>(ctx);
                        if (self->on_exit_requested_) {
                            self->on_exit_requested_();
                        }
                        vTaskDelete(NULL);
                    },
                    "exit_config_task", 4096, self, 5, NULL);
                break;
            }
            case SC_EVENT_SEND_ACK_DONE:
                ESP_LOGI(TAG, "SmartConfig ACK sent");
                esp_smartconfig_stop();
                break;
        }
    }
}
#endif  // !CONFIG_IDF_TARGET_ESP32P4

void WifiConfigurationAp::Stop() {
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
    {
        std::lock_guard<std::mutex> lock(local_pin_mutex_);
        local_pin_.Stop();
    }
#endif
#if !CONFIG_IDF_TARGET_ESP32P4 && !defined(CONFIG_BOARD_TYPE_ESP_VOCAT_S31)
    // 停止SmartConfig服务
    if (sc_event_instance_) {
        esp_event_handler_instance_unregister(SC_EVENT, ESP_EVENT_ANY_ID, sc_event_instance_);
        sc_event_instance_ = nullptr;
    }
    esp_smartconfig_stop();
#endif

    if (instance_any_id_) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, instance_any_id_);
        instance_any_id_ = nullptr;
    }
    if (instance_got_ip_) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, instance_got_ip_);
        instance_got_ip_ = nullptr;
    }

    // 停止定时器
    if (scan_timer_) {
        esp_timer_stop(scan_timer_);
        esp_timer_delete(scan_timer_);
        scan_timer_ = nullptr;
    }

    // 停止Web服务器
    if (server_) {
        httpd_stop(server_);
        server_ = nullptr;
    }

    // 停止DNS服务器
    if (dns_server_) {
        dns_server_->Stop();
        dns_server_.reset();
    }

    // 停止WiFi（但不 deinit，WiFi 驱动由 WifiManager 管理）
    esp_wifi_stop();

    // 销毁网络接口
    if (ap_netif_) {
        esp_netif_destroy_default_wifi(ap_netif_);
        ap_netif_ = nullptr;
    }
    if (station_netif_) {
        esp_netif_destroy_default_wifi(station_netif_);
        station_netif_ = nullptr;
    }

    ESP_LOGI(TAG, "Wifi configuration AP stopped");
}
