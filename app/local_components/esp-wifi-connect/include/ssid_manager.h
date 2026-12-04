#ifndef SSID_MANAGER_H
#define SSID_MANAGER_H

#include <cstdint>
#include <string>
#include <vector>

struct SsidItem {
    std::string ssid;
    std::string password;
    // 0 = unknown. 1-14 = 2.4 GHz, 36-177 = 5 GHz. The ranges do not overlap,
    // so one uint8_t NVS key (channel / channelN) covers both bands.
    uint8_t channel = 0;
};

class SsidManager {
public:
    static SsidManager& GetInstance() {
        static SsidManager instance;
        return instance;
    }

    bool AddSsid(const std::string& ssid, const std::string& password, uint8_t channel = 0,
                 const std::string& ota_url = "");
    void UpdateSsidChannel(const std::string& ssid, uint8_t channel);
    void RemoveSsid(int index);
    void SetDefaultSsid(int index);
    void Clear();
    const std::vector<SsidItem>& GetSsidList() const { return ssid_list_; }
    std::vector<uint8_t> GetSavedChannels() const;
    bool BeginProvisioning(std::string ssid, std::string password, std::string ota_url = {});
    bool CommitProvisioning(const std::string& connected_ssid, uint8_t channel);
    void CancelProvisioning();
    bool IsProvisioning() const;
    const std::vector<SsidItem>& GetConnectionProfiles() const;

private:
    SsidManager();
    ~SsidManager();

    void LoadFromNvs();
    bool SaveToNvs(const std::string& ota_url = "");

    std::vector<SsidItem> ssid_list_;
};

#endif  // SSID_MANAGER_H
