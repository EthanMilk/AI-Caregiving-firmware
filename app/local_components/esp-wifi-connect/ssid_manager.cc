#include "ssid_manager.h"

#include <esp_log.h>
#include <nvs_flash.h>
#include <algorithm>

#define TAG "SsidManager"
#define NVS_NAMESPACE "wifi"
#define MAX_WIFI_SSID_COUNT 10

// The station reads this single trial profile until the target obtains DHCP.
// The saved profiles are still available for reconnect if the trial fails.
static std::vector<SsidItem> provisioning_;
static std::string provisioning_ota_url_;

static std::string MakeWifiKey(const char* prefix, int index) {
    if (index <= 0) {
        return prefix;
    }
    return std::string(prefix) + std::to_string(index);
}

SsidManager::SsidManager() { LoadFromNvs(); }

SsidManager::~SsidManager() {}

void SsidManager::Clear() {
    ssid_list_.clear();
    SaveToNvs();
}

void SsidManager::LoadFromNvs() {
    ssid_list_.clear();

    // Load ssid / password / channel from NVS namespace "wifi"
    // ssid, ssid1, ... ssid9
    // password, password1, ... password9
    // channel, channel1, ... channel9 (uint8, optional; missing means unknown)
    nvs_handle_t nvs_handle;
    auto ret = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (ret != ESP_OK) {
        // The namespace doesn't exist, just return
        ESP_LOGW(TAG, "NVS namespace %s doesn't exist", NVS_NAMESPACE);
        return;
    }
    for (int i = 0; i < MAX_WIFI_SSID_COUNT; i++) {
        auto ssid_key = MakeWifiKey("ssid", i);
        auto password_key = MakeWifiKey("password", i);
        auto channel_key = MakeWifiKey("channel", i);

        char ssid[33];
        char password[65];
        size_t length = sizeof(ssid);
        if (nvs_get_str(nvs_handle, ssid_key.c_str(), ssid, &length) != ESP_OK) {
            continue;
        }
        length = sizeof(password);
        if (nvs_get_str(nvs_handle, password_key.c_str(), password, &length) != ESP_OK) {
            continue;
        }
        uint8_t channel = 0;
        nvs_get_u8(nvs_handle, channel_key.c_str(), &channel);
        ssid_list_.push_back({ssid, password, channel});
    }
    nvs_close(nvs_handle);
}

bool SsidManager::SaveToNvs(const std::string& ota_url) {
    nvs_handle_t nvs_handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs_handle) != ESP_OK)
        return false;
    bool saved = true;
    for (int i = 0; i < MAX_WIFI_SSID_COUNT; i++) {
        auto ssid_key = MakeWifiKey("ssid", i);
        auto password_key = MakeWifiKey("password", i);
        auto channel_key = MakeWifiKey("channel", i);

        if (i < ssid_list_.size()) {
            saved =
                nvs_set_str(nvs_handle, ssid_key.c_str(), ssid_list_[i].ssid.c_str()) == ESP_OK &&
                saved;
            saved = nvs_set_str(nvs_handle, password_key.c_str(), ssid_list_[i].password.c_str()) ==
                        ESP_OK &&
                    saved;
            saved = nvs_set_u8(nvs_handle, channel_key.c_str(), ssid_list_[i].channel) == ESP_OK &&
                    saved;
        } else {
            for (const auto& key : {ssid_key, password_key, channel_key}) {
                const auto err = nvs_erase_key(nvs_handle, key.c_str());
                saved = (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) && saved;
            }
        }
    }
    if (!ota_url.empty())
        saved = nvs_set_str(nvs_handle, "ota_url", ota_url.c_str()) == ESP_OK && saved;
    saved = saved && nvs_commit(nvs_handle) == ESP_OK;
    nvs_close(nvs_handle);
    if (!saved)
        ESP_LOGE(TAG, "WiFi profile persistence failed");
    return saved;
}

bool SsidManager::AddSsid(const std::string& ssid, const std::string& password, uint8_t channel,
                          const std::string& ota_url) {
    const auto before = ssid_list_;
    for (auto& item : ssid_list_) {
        ESP_LOGI(TAG, "compare [%s:%d] [%s:%d]", item.ssid.c_str(), item.ssid.size(), ssid.c_str(),
                 ssid.size());
        if (item.ssid == ssid) {
            ESP_LOGW(TAG, "SSID %s already exists, overwrite it", ssid.c_str());
            item.password = password;
            if (channel != 0) {
                item.channel = channel;
            }
            if (SaveToNvs(ota_url))
                return true;
            ssid_list_ = before;
            return false;
        }
    }

    if (ssid_list_.size() >= MAX_WIFI_SSID_COUNT) {
        ESP_LOGW(TAG, "SSID list is full, pop one");
        ssid_list_.pop_back();
    }
    // Add the new ssid to the front of the list
    ssid_list_.insert(ssid_list_.begin(), {ssid, password, channel});
    if (SaveToNvs(ota_url))
        return true;
    ssid_list_ = before;
    return false;
}

void SsidManager::UpdateSsidChannel(const std::string& ssid, uint8_t channel) {
    if (channel == 0) {
        return;
    }
    for (auto& item : ssid_list_) {
        if (item.ssid != ssid) {
            continue;
        }
        if (item.channel != channel) {
            ESP_LOGI(TAG, "Updated channel for %s: %u -> %u", ssid.c_str(), item.channel, channel);
            item.channel = channel;
            SaveToNvs();
        }
        return;
    }
}

void SsidManager::RemoveSsid(int index) {
    if (index < 0 || index >= ssid_list_.size()) {
        ESP_LOGW(TAG, "Invalid index %d", index);
        return;
    }
    ssid_list_.erase(ssid_list_.begin() + index);
    SaveToNvs();
}

void SsidManager::SetDefaultSsid(int index) {
    if (index < 0 || index >= ssid_list_.size()) {
        ESP_LOGW(TAG, "Invalid index %d", index);
        return;
    }
    // Move the ssid at index to the front of the list
    auto item = ssid_list_[index];
    ssid_list_.erase(ssid_list_.begin() + index);
    ssid_list_.insert(ssid_list_.begin(), item);
    SaveToNvs();
}

std::vector<uint8_t> SsidManager::GetSavedChannels() const {
    std::vector<uint8_t> channels;
    for (const auto& item : GetConnectionProfiles()) {
        if (item.channel == 0) {
            continue;
        }
        if (std::find(channels.begin(), channels.end(), item.channel) == channels.end()) {
            channels.push_back(item.channel);
        }
    }
    return channels;
}

bool SsidManager::BeginProvisioning(std::string ssid, std::string password, std::string ota_url) {
    if (ssid.empty() || ssid.size() > 32 || password.size() > 64 || IsProvisioning())
        return false;
    const auto saved = std::find_if(ssid_list_.begin(), ssid_list_.end(),
                                    [&ssid](const SsidItem& item) { return item.ssid == ssid; });
    if (saved == ssid_list_.end() && ssid_list_.size() >= MAX_WIFI_SSID_COUNT)
        return false;
    provisioning_.push_back({std::move(ssid), std::move(password), 0});
    provisioning_ota_url_ = std::move(ota_url);
    return true;
}

bool SsidManager::IsProvisioning() const {
    return !provisioning_.empty();
}

const std::vector<SsidItem>& SsidManager::GetConnectionProfiles() const {
    return IsProvisioning() ? provisioning_ : ssid_list_;
}

void SsidManager::CancelProvisioning() {
    provisioning_.clear();
    provisioning_ota_url_.clear();
}

bool SsidManager::CommitProvisioning(const std::string& connected_ssid, uint8_t channel) {
    if (!IsProvisioning() || provisioning_.front().ssid != connected_ssid)
        return false;
    auto before = ssid_list_;
    auto profile = provisioning_.front();
    profile.channel = channel;
    ssid_list_.erase(std::remove_if(ssid_list_.begin(), ssid_list_.end(),
                                  [&connected_ssid](const SsidItem& item) {
                                      return item.ssid == connected_ssid;
                                  }),
                     ssid_list_.end());
    ssid_list_.insert(ssid_list_.begin(), std::move(profile));
    if (!SaveToNvs(provisioning_ota_url_)) {
        ssid_list_ = std::move(before);
        return false;
    }
    CancelProvisioning();
    return true;
}
