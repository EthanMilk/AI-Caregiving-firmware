#pragma once

#include <string>

// The per-device key is provisioned over USB in NVS device_auth:key. Never sent.
class DeviceAuth {
public:
    static bool Prepare(const std::string& purpose, const std::string& body, std::string& challenge,
                        std::string& proof, const std::string& ota_url);
    static std::string RecoveryOtaUrl(const std::string& ota_url);
    static bool VerifyWakeProfile(const std::string& challenge, const std::string& payload,
                                  const std::string& proof);
};
