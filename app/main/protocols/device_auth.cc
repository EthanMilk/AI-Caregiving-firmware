#include "device_auth.h"
#include "ota_url.h"

#include "board.h"
#include "settings.h"
#include "system_info.h"

#include <esp_log.h>
#include <cJSON.h>
#include <psa/crypto.h>
#include <array>

namespace {
std::string Hex(const uint8_t* bytes, size_t count) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result(count * 2, '0');
    for (size_t i = 0; i < count; ++i) {
        result[2 * i] = digits[bytes[i] >> 4];
        result[2 * i + 1] = digits[bytes[i] & 15];
    }
    return result;
}
int Digit(char ch) {
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    return -1;
}

bool DecodeKey(const std::string& hex, std::array<uint8_t, 32>& bytes) {
    if (hex.size() != bytes.size() * 2)
        return false;
    for (size_t i = 0; i < bytes.size(); ++i) {
        const int high = Digit(hex[2 * i]), low = Digit(hex[2 * i + 1]);
        if (high < 0 || low < 0)
            return false;
        bytes[i] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

}  // namespace

std::string DeviceAuth::RecoveryOtaUrl(const std::string& ota_url) {
    Settings credentials("device_auth");
    if (credentials.GetString("key").empty()) {
        return {};
    }
    Settings websocket("websocket");
    return RecoverOtaUrl(ota_url, websocket.GetString("url"));
}

bool DeviceAuth::Prepare(const std::string& purpose, const std::string& body,
                         std::string& challenge, std::string& proof, const std::string& endpoint) {
    challenge.clear();
    proof.clear();
    Settings credentials("device_auth");
    const auto secret = credentials.GetString("key");
    // Unprovisioned firmware remains compatible with unrelated servers. This
    // project's manager explicitly denies bound devices without a valid proof.
    if (secret.empty())
        return true;
    if (secret.size() != 64 || (purpose != "ota" && purpose != "ws" && purpose != "companion"))
        return false;
    std::array<uint8_t, 32> key{};
    if (!DecodeKey(secret, key))
        return false;
    auto ota_url = endpoint;
    while (!ota_url.empty() && ota_url.back() == '/')
        ota_url.pop_back();
    if (!ota_url.starts_with("http://") && !ota_url.starts_with("https://"))
        return false;
    auto& board = Board::GetInstance();
    const std::string mac = SystemInfo::GetMacAddress();
    const std::string client = board.GetUuid();
    auto http = board.GetNetwork()->CreateHttp(0);
    http->SetTimeout(3000);
    http->SetHeader("Device-Id", mac);
    http->SetHeader("Client-Id", client);
    if (!http->Open("GET", ota_url + "/challenge?purpose=" + purpose))
        return false;
    const auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        http->Close();
        return false;
    }
    const auto response = http->ReadAll();
    http->Close();
    if (response.size() > 1536)
        return false;
    cJSON* root = cJSON_Parse(response.c_str());
    const auto value = root ? cJSON_GetObjectItem(root, "challenge") : nullptr;
    if (cJSON_IsString(value))
        challenge = value->valuestring;
    cJSON_Delete(root);
    if (challenge.empty() || challenge.size() > 1024 || challenge.find('\n') != std::string::npos)
        return false;
    std::array<uint8_t, 32> body_hash{}, signature{};
    size_t hash_size = 0;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_compute(PSA_ALG_SHA_256, reinterpret_cast<const uint8_t*>(body.data()),
                         body.size(), body_hash.data(), body_hash.size(),
                         &hash_size) != PSA_SUCCESS ||
        hash_size != body_hash.size())
        return false;
    const std::string canonical = "xiaozhi-device-v1\n" + purpose + "\n" + mac + "\n" + client +
                                  "\n" + challenge + "\n" + Hex(body_hash.data(), body_hash.size());
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attributes, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    auto result = psa_import_key(&attributes, key.data(), key.size(), &key_id);
    psa_reset_key_attributes(&attributes);
    std::fill(key.begin(), key.end(), 0);
    if (result != PSA_SUCCESS)
        return false;
    size_t signature_size = 0;
    result = psa_mac_compute(key_id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                             reinterpret_cast<const uint8_t*>(canonical.data()), canonical.size(),
                             signature.data(), signature.size(), &signature_size);
    psa_destroy_key(key_id);
    if (result != PSA_SUCCESS || signature_size != signature.size())
        return false;
    proof = Hex(signature.data(), signature.size());
    return true;
}

bool DeviceAuth::VerifyWakeProfile(const std::string& challenge, const std::string& payload,
                                  const std::string& proof) {
    if (challenge.empty() || challenge.size() > 1024 || payload.empty() || payload.size() > 128)
        return false;
    std::array<uint8_t, 32> key{}, signature{};
    Settings credentials("device_auth");
    if (!DecodeKey(proof, signature) || !DecodeKey(credentials.GetString("key"), key) ||
        psa_crypto_init() != PSA_SUCCESS)
        return false;
    const auto algorithm = PSA_ALG_HMAC(PSA_ALG_SHA_256);
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&attributes, algorithm);
    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    const auto imported = psa_import_key(&attributes, key.data(), key.size(), &key_id);
    psa_reset_key_attributes(&attributes);
    std::fill(key.begin(), key.end(), 0);
    if (imported != PSA_SUCCESS)
        return false;
    const auto value = "xiaozhi-s31-wake-profile-v1\n" + challenge + "\n" + payload;
    const auto verified = psa_mac_verify(key_id, algorithm,
            reinterpret_cast<const uint8_t*>(value.data()), value.size(), signature.data(), signature.size());
    psa_destroy_key(key_id);
    return verified == PSA_SUCCESS;
}
