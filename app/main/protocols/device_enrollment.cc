#include "device_enrollment.h"
#include "board.h"
#include "settings.h"
#include "system_info.h"

#include <psa/crypto.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <vector>

namespace {
std::mutex enrollment_mutex;
std::string Hex(const uint8_t* bytes, size_t size) {
    constexpr char digits[] = "0123456789abcdef";
    std::string out(size * 2, '0');
    for (size_t i = 0; i < size; ++i) {
        out[i * 2] = digits[bytes[i] >> 4];
        out[i * 2 + 1] = digits[bytes[i] & 15];
    }
    return out;
}
bool Unhex(const std::string& text, uint8_t* out, size_t size) {
    if (text.size() != size * 2)
        return false;
    auto digit = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    for (size_t i = 0; i < size; ++i) {
        const int a = digit(text[i * 2]), b = digit(text[i * 2 + 1]);
        if (a < 0 || b < 0)
            return false;
        out[i] = static_cast<uint8_t>(a * 16 + b);
    }
    return true;
}
struct Key {
    psa_key_id_t id = PSA_KEY_ID_NULL;
    ~Key() {
        if (id != PSA_KEY_ID_NULL)
            psa_destroy_key(id);
    }
};
bool Private(Key& key) {
    if (psa_crypto_init() != PSA_SUCCESS)
        return false;
    psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attrs, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attrs, 256);
    psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&attrs, PSA_ALG_ECDH);
    Settings settings("device_auth");
    const auto saved = settings.GetString("enroll_priv");
    std::array<uint8_t, 32> bytes{};
    psa_status_t result;
    if (saved.empty()) {
        result = psa_generate_key(&attrs, &key.id);
        size_t size = 0;
        if (result == PSA_SUCCESS)
            result = psa_export_key(key.id, bytes.data(), bytes.size(), &size);
        if (result == PSA_SUCCESS && size == bytes.size()) {
            {
                Settings write("device_auth", true);
                write.SetString("enroll_priv", Hex(bytes.data(), bytes.size()));
            }
            Settings read("device_auth");
            if (read.GetString("enroll_priv") != Hex(bytes.data(), bytes.size()))
                result = PSA_ERROR_STORAGE_FAILURE;
        } else {
            result = PSA_ERROR_STORAGE_FAILURE;
        }
    } else {
        result = Unhex(saved, bytes.data(), bytes.size())
                     ? psa_import_key(&attrs, bytes.data(), bytes.size(), &key.id)
                     : PSA_ERROR_DATA_INVALID;
    }
    std::fill(bytes.begin(), bytes.end(), 0);
    psa_reset_key_attributes(&attrs);
    return result == PSA_SUCCESS;
}
std::string Public(psa_key_id_t id) {
    std::array<uint8_t, 65> bytes{};
    size_t size = 0;
    if (psa_export_public_key(id, bytes.data(), bytes.size(), &size) != PSA_SUCCESS ||
        size != bytes.size() || bytes[0] != 4)
        return {};
    return Hex(bytes.data(), bytes.size());
}
bool Hmac(const uint8_t* key, size_t key_size, const uint8_t* text, size_t text_size,
          std::array<uint8_t, 32>& out) {
    Key handle;
    psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attrs, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attrs, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    auto result = psa_import_key(&attrs, key, key_size, &handle.id);
    psa_reset_key_attributes(&attrs);
    size_t size = 0;
    return result == PSA_SUCCESS &&
           psa_mac_compute(handle.id, PSA_ALG_HMAC(PSA_ALG_SHA_256), text, text_size, out.data(),
                           out.size(), &size) == PSA_SUCCESS &&
           size == out.size();
}
std::string Field(const cJSON* object, const char* name) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) ? item->valuestring : "";
}
}  // namespace

std::string DeviceEnrollment::PublicKey() {
    std::lock_guard<std::mutex> lock(enrollment_mutex);
    Key key;
    return Private(key) ? Public(key.id) : "";
}

bool DeviceEnrollment::Apply(const cJSON* envelope) {
    if (!cJSON_IsObject(envelope) || Field(envelope, "algorithm") != "P256-HKDF-SHA256-AES256GCM")
        return false;
    std::lock_guard<std::mutex> lock(enrollment_mutex);
    Key private_key;
    if (!Private(private_key))
        return false;
    const auto pub = Public(private_key.id);
    if (pub.empty())
        return false;
    std::array<uint8_t, 65> peer{};
    std::array<uint8_t, 12> nonce{};
    std::array<uint8_t, 32> salt{}, shared{}, prk{}, aes{}, plain{};
    std::array<uint8_t, 48> encrypted{};
    if (!Unhex(Field(envelope, "server_public_key"), peer.data(), peer.size()) || peer[0] != 4 ||
        !Unhex(Field(envelope, "nonce"), nonce.data(), nonce.size()) ||
        !Unhex(Field(envelope, "salt"), salt.data(), salt.size()) ||
        !Unhex(Field(envelope, "ciphertext"), encrypted.data(), encrypted.size()))
        return false;
    size_t size = 0;
    if (psa_raw_key_agreement(PSA_ALG_ECDH, private_key.id, peer.data(), peer.size(), shared.data(),
                              shared.size(), &size) != PSA_SUCCESS ||
        size != shared.size())
        return false;
    const std::string context = "xiaozhi-enrollment-v1\n" + SystemInfo::GetMacAddress() + "\n" +
                                Board::GetInstance().GetUuid() + "\n" + pub;
    std::string info = context;
    info += '\x01';
    bool success = Hmac(salt.data(), salt.size(), shared.data(), shared.size(), prk) &&
                   Hmac(prk.data(), prk.size(), reinterpret_cast<const uint8_t*>(info.data()),
                        info.size(), aes);
    Key decrypt;
    psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attrs, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attrs, 256);
    psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attrs, PSA_ALG_GCM);
    success = success && psa_import_key(&attrs, aes.data(), aes.size(), &decrypt.id) == PSA_SUCCESS;
    psa_reset_key_attributes(&attrs);
    success = success &&
              psa_aead_decrypt(decrypt.id, PSA_ALG_GCM, nonce.data(), nonce.size(),
                               reinterpret_cast<const uint8_t*>(context.data()), context.size(),
                               encrypted.data(), encrypted.size(), plain.data(), plain.size(),
                               &size) == PSA_SUCCESS &&
              size == plain.size();
    if (success) {
        const auto encoded = Hex(plain.data(), plain.size());
        {
            Settings write("device_auth", true);
            write.SetString("key", encoded);
        }
        Settings read("device_auth");
        success = read.GetString("key") == encoded;
    }
    for (auto* bytes : {&shared, &prk, &aes, &plain})
        std::fill(bytes->begin(), bytes->end(), 0);
    return success;
}
