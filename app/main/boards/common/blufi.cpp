#include "blufi.h"
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
#include "application.h"
#include "board.h"
#include "display.h"
#endif
#include <algorithm>
#include <cassert>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include "esp_bt.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/task.h"
#include "wifi_manager.h"

#define BLUFI_DEVICE_NAME "Xiaozhi-Blufi"

#ifdef CONFIG_BT_BLUEDROID_ENABLED
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#endif

#ifdef CONFIG_BT_NIMBLE_ENABLED
#include "console/console.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#endif

extern "C" {
void esp_blufi_adv_start(void);

void esp_blufi_adv_stop(void);

void esp_blufi_disconnect(void);

void btc_blufi_report_error(esp_blufi_error_state_t state);

#ifdef CONFIG_BT_BLUEDROID_ENABLED
void esp_blufi_gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* param);
#endif

#ifdef CONFIG_BT_NIMBLE_ENABLED
void esp_blufi_gatt_svr_register_cb(struct ble_gatt_register_ctxt* ctxt, void* arg);
int esp_blufi_gatt_svr_init(void);
void esp_blufi_gatt_svr_deinit(void);
void esp_blufi_btc_init(void);
void esp_blufi_btc_deinit(void);
#endif
}

#include <wifi_station.h>
#include "esp_crc.h"
#include "ssid_manager.h"

static const char* BLUFI_TAG = "BLUFI_CLASS";

Blufi& Blufi::GetInstance() {
    static Blufi instance;
    return instance;
}

Blufi::Blufi() : m_sec(nullptr) {}

Blufi::~Blufi() {
    if (m_sec) {
        _security_deinit();
    }
}

esp_err_t Blufi::init() {
    if (inited_ && !m_deinited)
        return ESP_OK;
    if (WifiManager::GetInstance().IsConfigMode())
        return ESP_ERR_INVALID_STATE;
    m_close_after_disconnect = false;
    m_network_joined = false;
    m_deinited = false;
    inited_ = true;
    esp_err_t ret;
#if CONFIG_BT_CONTROLLER_ENABLED || !CONFIG_BT_NIMBLE_ENABLED
    ret = _controller_init();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "BLUFI controller init failed: %s", esp_err_to_name(ret));
        return ret;
    }
#endif

    ret = _host_and_cb_init();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "BLUFI host and cb init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(BLUFI_TAG, "BLUFI VERSION %04x", esp_blufi_get_version());
    return ESP_OK;
}

esp_err_t Blufi::deinit() {
    esp_err_t ret = ESP_OK;

    if (inited_) {
        if (m_deinited.exchange(true)) {
            return ESP_OK;
        }
        ret = _host_deinit();
        if (ret) {
            ESP_LOGE(BLUFI_TAG, "Host deinit failed: %s", esp_err_to_name(ret));
        }
#if CONFIG_BT_CONTROLLER_ENABLED || !CONFIG_BT_NIMBLE_ENABLED
        ret = _controller_deinit();
        if (ret) {
            ESP_LOGE(BLUFI_TAG, "Controller deinit failed: %s", esp_err_to_name(ret));
        }
#endif
    }
    return ret;
}

#ifdef CONFIG_BT_BLUEDROID_ENABLED
esp_err_t Blufi::_host_init() {
    esp_err_t ret = esp_bluedroid_init();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s init bluedroid failed: %s", __func__, esp_err_to_name(ret));
        return ESP_FAIL;
    }
    ret = esp_bluedroid_enable();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s enable bluedroid failed: %s", __func__, esp_err_to_name(ret));
        return ESP_FAIL;
    }
    ESP_LOGI(BLUFI_TAG, "BD ADDR: " ESP_BD_ADDR_STR, ESP_BD_ADDR_HEX(esp_bt_dev_get_address()));
    return ESP_OK;
}

esp_err_t Blufi::_host_deinit() {
    esp_err_t ret = esp_blufi_profile_deinit();
    if (ret != ESP_OK)
        return ret;

    ret = esp_bluedroid_disable();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s disable bluedroid failed: %s", __func__, esp_err_to_name(ret));
        return ESP_FAIL;
    }
    ret = esp_bluedroid_deinit();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s deinit bluedroid failed: %s", __func__, esp_err_to_name(ret));
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t Blufi::_gap_register_callback() {
    esp_err_t rc = esp_ble_gap_register_callback(esp_blufi_gap_event_handler);
    if (rc) {
        return rc;
    }
    return esp_blufi_profile_init();
}

esp_err_t Blufi::_host_and_cb_init() {
    static esp_blufi_callbacks_t blufi_callbacks = {
        .event_cb = &_event_callback_trampoline,
        .negotiate_data_handler = &_negotiate_data_handler_trampoline,
        .encrypt_func = &_encrypt_func_trampoline,
        .decrypt_func = &_decrypt_func_trampoline,
        .checksum_func = &_checksum_func_trampoline,
    };

    esp_err_t ret = _host_init();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s initialise host failed: %s", __func__, esp_err_to_name(ret));
        return ret;
    }
    ret = esp_blufi_register_callbacks(&blufi_callbacks);
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s blufi register failed, error code = %x", __func__, ret);
        return ret;
    }
    ret = _gap_register_callback();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s gap register failed, error code = %x", __func__, ret);
        return ret;
    }
    return ESP_OK;
}
#endif /* CONFIG_BT_BLUEDROID_ENABLED */

#ifdef CONFIG_BT_NIMBLE_ENABLED
// Stubs for NimBLE specific store functionality
extern "C" void ble_store_config_init();

void Blufi::_nimble_on_reset(int reason) {
    ESP_LOGE(BLUFI_TAG, "NimBLE Resetting state; reason=%d", reason);
}

void Blufi::_nimble_on_sync() { esp_blufi_profile_init(); }

void Blufi::_nimble_host_task(void* param) {
    ESP_LOGI(BLUFI_TAG, "BLE Host Task Started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t Blufi::_host_init() {
    ble_hs_cfg.reset_cb = _nimble_on_reset;
    ble_hs_cfg.sync_cb = _nimble_on_sync;
    ble_hs_cfg.gatts_register_cb = esp_blufi_gatt_svr_register_cb;

    ble_hs_cfg.sm_io_cap = 4;
#ifdef CONFIG_EXAMPLE_BONDING
    ble_hs_cfg.sm_bonding = 1;
#endif

    int rc = esp_blufi_gatt_svr_init();
    assert(rc == 0);

    ble_store_config_init();
    esp_blufi_btc_init();

    esp_err_t err = esp_nimble_enable(reinterpret_cast<void*>(_nimble_host_task));
    if (err) {
        ESP_LOGE(BLUFI_TAG, "%s failed: %s", __func__, esp_err_to_name(err));
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t Blufi::_host_deinit(void) {
    esp_err_t ret = nimble_port_stop();
    if (ret == ESP_OK) {
        esp_nimble_deinit();
    }
    esp_blufi_gatt_svr_deinit();
    ret = esp_blufi_profile_deinit();
    esp_blufi_btc_deinit();
    return ret;
}

esp_err_t Blufi::_gap_register_callback(void) { return ESP_OK; }

esp_err_t Blufi::_host_and_cb_init() {
    static esp_blufi_callbacks_t blufi_callbacks = {
        .event_cb = &_event_callback_trampoline,
        .negotiate_data_handler = &_negotiate_data_handler_trampoline,
        .encrypt_func = &_encrypt_func_trampoline,
        .decrypt_func = &_decrypt_func_trampoline,
        .checksum_func = &_checksum_func_trampoline,
    };

    esp_err_t ret = esp_blufi_register_callbacks(&blufi_callbacks);
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s blufi register failed, error code = %x", __func__, ret);
        return ret;
    }

    // Host init must be called after registering callbacks for NimBLE
    ret = _host_init();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s initialise host failed: %s", __func__, esp_err_to_name(ret));
        return ret;
    }
    return ESP_OK;
}
#endif /* CONFIG_BT_NIMBLE_ENABLED */

#if CONFIG_BT_CONTROLLER_ENABLED || !CONFIG_BT_NIMBLE_ENABLED
esp_err_t Blufi::_controller_init() {
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t ret = esp_bt_controller_init(&bt_cfg);
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s initialize controller failed: %s", __func__, esp_err_to_name(ret));
        return ret;
    }
    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s enable controller failed: %s", __func__, esp_err_to_name(ret));
        return ret;
    }

#ifdef CONFIG_BT_NIMBLE_ENABLED
    ret = esp_nimble_init();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "esp_nimble_init() failed: %s", esp_err_to_name(ret));
        return ret;
    }
#endif
    return ESP_OK;
}

esp_err_t Blufi::_controller_deinit() {
    esp_err_t ret = esp_bt_controller_disable();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s disable controller failed: %s", __func__, esp_err_to_name(ret));
    }
    ret = esp_bt_controller_deinit();
    if (ret) {
        ESP_LOGE(BLUFI_TAG, "%s deinit controller failed: %s", __func__, esp_err_to_name(ret));
    }
    return ret;
}
#endif

namespace {

constexpr uint8_t kDhParamLength = 0x00;
constexpr uint8_t kDhParamData = 0x01;
constexpr size_t kBlufiIvSize = 16;
constexpr size_t kBlufiHashSize = 32;
constexpr char kBlufiEncryptDomain[] = "blufi_enc";
constexpr char kBlufiDecryptDomain[] = "blufi_dec";
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
constexpr auto kBlufiHashError = ESP_BLUFI_CALC_SHA_256_ERROR;
#else
// IDF 5 does not expose a SHA-256-specific BluFi error code.
constexpr auto kBlufiHashError = ESP_BLUFI_CALC_MD5_ERROR;
#endif

}  // namespace

void Blufi::_security_init() {
    _security_deinit();

    psa_status_t status = psa_crypto_init();
    if (status != PSA_SUCCESS) {
        ESP_LOGE(BLUFI_TAG, "psa_crypto_init failed: %d", status);
        btc_blufi_report_error(ESP_BLUFI_INIT_SECURITY_ERROR);
        return;
    }

    m_sec = new BlufiSecurity();
    if (m_sec == nullptr) {
        ESP_LOGE(BLUFI_TAG, "Failed to allocate security context");
        btc_blufi_report_error(ESP_BLUFI_INIT_SECURITY_ERROR);
        return;
    }
    memset(m_sec, 0, sizeof(BlufiSecurity));
    m_sec->enc_operation = psa_cipher_operation_init();
    m_sec->dec_operation = psa_cipher_operation_init();
}

void Blufi::_security_deinit() {
    if (m_sec == nullptr) {
        return;
    }

    psa_cipher_abort(&m_sec->enc_operation);
    psa_cipher_abort(&m_sec->dec_operation);
    if (m_sec->aes_key != PSA_KEY_ID_NULL) {
        psa_destroy_key(m_sec->aes_key);
    }
    free(m_sec->dh_param);
    memset(m_sec, 0, sizeof(BlufiSecurity));
    delete m_sec;
    m_sec = nullptr;
}

void Blufi::_dh_negotiate_data_handler(uint8_t* data, int len, uint8_t** output_data,
                                       int* output_len, bool* need_free) {
    if (m_sec == nullptr || data == nullptr || output_data == nullptr || output_len == nullptr ||
        need_free == nullptr) {
        ESP_LOGE(BLUFI_TAG, "Security not initialized in DH handler");
        btc_blufi_report_error(ESP_BLUFI_INIT_SECURITY_ERROR);
        return;
    }

    if (len < 3) {
        ESP_LOGE(BLUFI_TAG, "DH handler: data too short");
        btc_blufi_report_error(ESP_BLUFI_DATA_FORMAT_ERROR);
        return;
    }

    uint8_t type = data[0];
    switch (type) {
        case kDhParamLength:
            m_sec->dh_param_len = (data[1] << 8) | data[2];
            if (m_sec->dh_param_len <= 0 || m_sec->dh_param_len > DH_PARAM_LEN_MAX) {
                ESP_LOGE(BLUFI_TAG, "Invalid DH parameter length: %d", m_sec->dh_param_len);
                m_sec->dh_param_len = 0;
                btc_blufi_report_error(ESP_BLUFI_DH_PARAM_ERROR);
                return;
            }

            free(m_sec->dh_param);
            m_sec->dh_param = nullptr;
            psa_cipher_abort(&m_sec->enc_operation);
            psa_cipher_abort(&m_sec->dec_operation);
            m_sec->enc_operation = psa_cipher_operation_init();
            m_sec->dec_operation = psa_cipher_operation_init();
            if (m_sec->aes_key != PSA_KEY_ID_NULL) {
                psa_destroy_key(m_sec->aes_key);
                m_sec->aes_key = PSA_KEY_ID_NULL;
            }

            m_sec->dh_param = (uint8_t*)malloc(m_sec->dh_param_len);
            if (m_sec->dh_param == nullptr) {
                ESP_LOGE(BLUFI_TAG, "DH malloc failed");
                m_sec->dh_param_len = 0;
                btc_blufi_report_error(ESP_BLUFI_DH_MALLOC_ERROR);
                return;
            }
            break;
        case kDhParamData: {
            if (m_sec->dh_param == nullptr) {
                ESP_LOGE(BLUFI_TAG, "DH param not allocated");
                btc_blufi_report_error(ESP_BLUFI_DH_PARAM_ERROR);
                return;
            }
            if (len != m_sec->dh_param_len + 1) {
                ESP_LOGE(BLUFI_TAG, "Invalid DH parameter packet length: %d, expected %d", len,
                         m_sec->dh_param_len + 1);
                btc_blufi_report_error(ESP_BLUFI_DH_PARAM_ERROR);
                return;
            }

            memcpy(m_sec->dh_param, &data[1], m_sec->dh_param_len);

            const uint8_t* param = m_sec->dh_param;
            const uint8_t* const end = param + m_sec->dh_param_len;
            auto read_field = [&param, end](const uint8_t** value, size_t* value_len) -> bool {
                if (end - param < 2) {
                    return false;
                }
                *value_len = (static_cast<size_t>(param[0]) << 8) | param[1];
                param += 2;
                if (*value_len == 0 || static_cast<size_t>(end - param) < *value_len) {
                    return false;
                }
                *value = param;
                param += *value_len;
                return true;
            };

            const uint8_t* prime = nullptr;
            const uint8_t* generator = nullptr;
            const uint8_t* peer_public_key = nullptr;
            size_t prime_len = 0;
            size_t generator_len = 0;
            size_t peer_public_key_len = 0;
            if (!read_field(&prime, &prime_len) || !read_field(&generator, &generator_len) ||
                !read_field(&peer_public_key, &peer_public_key_len) || param != end) {
                ESP_LOGE(BLUFI_TAG, "Malformed DH parameter data");
                btc_blufi_report_error(ESP_BLUFI_READ_PARAM_ERROR);
                return;
            }

            // PSA FFDH supports named RFC 7919 groups instead of caller-supplied P/G. The IDF 6
            // BluFi protocol uses ffdhe3072; P and G remain in the packet for framing compatibility.
            constexpr size_t kDhKeyBits = 3072;
            constexpr size_t kDhKeyBytes = kDhKeyBits / 8;
            if (prime_len != kDhKeyBytes || peer_public_key_len != kDhKeyBytes ||
                generator_len != 1 || generator[0] != 2) {
                ESP_LOGE(BLUFI_TAG,
                         "Unsupported DH group (P=%u, G=%u, public=%u); ffdhe3072 is required",
                         static_cast<unsigned>(prime_len), static_cast<unsigned>(generator_len),
                         static_cast<unsigned>(peer_public_key_len));
                btc_blufi_report_error(ESP_BLUFI_DH_PARAM_ERROR);
                return;
            }

            psa_key_attributes_t attributes = psa_key_attributes_init();
            psa_set_key_type(&attributes, PSA_KEY_TYPE_DH_KEY_PAIR(PSA_DH_FAMILY_RFC7919));
            psa_set_key_bits(&attributes, kDhKeyBits);
            psa_set_key_algorithm(&attributes, PSA_ALG_FFDH);
            psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DERIVE);

            psa_key_id_t private_key = PSA_KEY_ID_NULL;
            psa_status_t status = psa_generate_key(&attributes, &private_key);
            psa_reset_key_attributes(&attributes);
            if (status != PSA_SUCCESS) {
                ESP_LOGE(BLUFI_TAG, "psa_generate_key failed: %d", status);
                btc_blufi_report_error(ESP_BLUFI_MAKE_PUBLIC_ERROR);
                return;
            }

            size_t public_key_len = 0;
            status = psa_export_public_key(private_key, m_sec->self_public_key,
                                           sizeof(m_sec->self_public_key), &public_key_len);
            if (status != PSA_SUCCESS || public_key_len != kDhKeyBytes) {
                ESP_LOGE(BLUFI_TAG, "psa_export_public_key failed: %d, length: %u", status,
                         static_cast<unsigned>(public_key_len));
                psa_destroy_key(private_key);
                btc_blufi_report_error(ESP_BLUFI_MAKE_PUBLIC_ERROR);
                return;
            }

            status = psa_raw_key_agreement(PSA_ALG_FFDH, private_key, peer_public_key,
                                           peer_public_key_len, m_sec->share_key,
                                           sizeof(m_sec->share_key), &m_sec->share_len);
            psa_destroy_key(private_key);
            if (status != PSA_SUCCESS) {
                ESP_LOGE(BLUFI_TAG, "psa_raw_key_agreement failed: %d", status);
                btc_blufi_report_error(ESP_BLUFI_ENCRYPT_ERROR);
                return;
            }

            size_t hash_len = 0;
            status = psa_hash_compute(PSA_ALG_SHA_256, m_sec->share_key, m_sec->share_len,
                                      m_sec->psk, sizeof(m_sec->psk), &hash_len);
            if (status != PSA_SUCCESS || hash_len != sizeof(m_sec->psk)) {
                ESP_LOGE(BLUFI_TAG, "psa_hash_compute failed: %d", status);
                btc_blufi_report_error(kBlufiHashError);
                return;
            }

            attributes = psa_key_attributes_init();
            psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
            psa_set_key_bits(&attributes, PSK_LEN * 8);
            psa_set_key_algorithm(&attributes, PSA_ALG_CTR);
            psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
            status = psa_import_key(&attributes, m_sec->psk, sizeof(m_sec->psk), &m_sec->aes_key);
            psa_reset_key_attributes(&attributes);
            if (status != PSA_SUCCESS) {
                ESP_LOGE(BLUFI_TAG, "psa_import_key failed: %d", status);
                btc_blufi_report_error(ESP_BLUFI_ENCRYPT_ERROR);
                return;
            }

            auto setup_cipher = [this](psa_cipher_operation_t* operation, const char* domain) {
                uint8_t material[sizeof(kBlufiEncryptDomain) - 1 + SHARE_KEY_LEN];
                memcpy(material, domain, sizeof(kBlufiEncryptDomain) - 1);
                memcpy(material + sizeof(kBlufiEncryptDomain) - 1, m_sec->share_key,
                       m_sec->share_len);
                uint8_t hash[kBlufiHashSize];
                size_t hash_len = 0;
                psa_status_t status = psa_hash_compute(
                    PSA_ALG_SHA_256, material,
                    sizeof(kBlufiEncryptDomain) - 1 + m_sec->share_len, hash, sizeof(hash),
                    &hash_len);
                memset(material, 0, sizeof(material));
                if (status != PSA_SUCCESS || hash_len != sizeof(hash)) {
                    return status == PSA_SUCCESS ? PSA_ERROR_GENERIC_ERROR : status;
                }
                *operation = psa_cipher_operation_init();
                status = psa_cipher_encrypt_setup(operation, m_sec->aes_key, PSA_ALG_CTR);
                if (status == PSA_SUCCESS) {
                    status = psa_cipher_set_iv(operation, hash, kBlufiIvSize);
                }
                memset(hash, 0, sizeof(hash));
                return status;
            };

            status = setup_cipher(&m_sec->enc_operation, kBlufiEncryptDomain);
            if (status == PSA_SUCCESS) {
                // CTR decryption uses the same cipher primitive with an independent counter.
                status = setup_cipher(&m_sec->dec_operation, kBlufiDecryptDomain);
            }
            if (status != PSA_SUCCESS) {
                ESP_LOGE(BLUFI_TAG, "PSA cipher setup failed: %d", status);
                psa_cipher_abort(&m_sec->enc_operation);
                psa_cipher_abort(&m_sec->dec_operation);
                psa_destroy_key(m_sec->aes_key);
                m_sec->aes_key = PSA_KEY_ID_NULL;
                btc_blufi_report_error(ESP_BLUFI_ENCRYPT_ERROR);
                return;
            }

            *output_data = m_sec->self_public_key;
            *output_len = public_key_len;
            *need_free = false;
            ESP_LOGI(BLUFI_TAG, "DH negotiation completed successfully");

            free(m_sec->dh_param);
            m_sec->dh_param = nullptr;
            m_sec->dh_param_len = 0;
            break;
        }
        default:
            ESP_LOGE(BLUFI_TAG, "DH handler unknown type: %d", type);
            btc_blufi_report_error(ESP_BLUFI_DATA_FORMAT_ERROR);
    }
}

int Blufi::_aes_encrypt(uint8_t iv8, uint8_t* crypt_data, int crypt_len) {
    (void)iv8;
    if (!m_sec || m_sec->aes_key == PSA_KEY_ID_NULL || !crypt_data || crypt_len < 0) {
        ESP_LOGE(BLUFI_TAG, "Invalid parameters for AES encryption");
        return -ESP_ERR_INVALID_ARG;
    }
    if (crypt_len == 0) {
        return 0;
    }

    std::vector<uint8_t> output(PSA_CIPHER_ENCRYPT_OUTPUT_SIZE(
        PSA_KEY_TYPE_AES, PSA_ALG_CTR, static_cast<size_t>(crypt_len)));
    size_t output_len = 0;
    psa_status_t status = psa_cipher_update(&m_sec->enc_operation, crypt_data, crypt_len,
                                            output.data(), output.size(), &output_len);
    if (status != PSA_SUCCESS || output_len != static_cast<size_t>(crypt_len)) {
        ESP_LOGE(BLUFI_TAG, "AES encrypt failed: %d, length: %u", status,
                 static_cast<unsigned>(output_len));
        return status == PSA_SUCCESS ? -ESP_FAIL : status;
    }
    memcpy(crypt_data, output.data(), output_len);
    return static_cast<int>(output_len);
}

int Blufi::_aes_decrypt(uint8_t iv8, uint8_t* crypt_data, int crypt_len) {
    (void)iv8;
    if (!m_sec || m_sec->aes_key == PSA_KEY_ID_NULL || !crypt_data || crypt_len < 0) {
        ESP_LOGE(BLUFI_TAG, "Invalid parameters for AES decryption");
        return -ESP_ERR_INVALID_ARG;
    }
    if (crypt_len == 0) {
        return 0;
    }

    std::vector<uint8_t> output(PSA_CIPHER_DECRYPT_OUTPUT_SIZE(
        PSA_KEY_TYPE_AES, PSA_ALG_CTR, static_cast<size_t>(crypt_len)));
    size_t output_len = 0;
    psa_status_t status = psa_cipher_update(&m_sec->dec_operation, crypt_data, crypt_len,
                                            output.data(), output.size(), &output_len);
    if (status != PSA_SUCCESS || output_len != static_cast<size_t>(crypt_len)) {
        ESP_LOGE(BLUFI_TAG, "AES decrypt failed: %d, length: %u", status,
                 static_cast<unsigned>(output_len));
        return status == PSA_SUCCESS ? -ESP_FAIL : status;
    }
    memcpy(crypt_data, output.data(), output_len);
    return static_cast<int>(output_len);
}

uint16_t Blufi::_crc_checksum(uint8_t iv8, uint8_t* data, int len) {
    return esp_crc16_be(0, data, len);
}

bool Blufi::start_wifi_scan() {
    auto& wifi = WifiManager::GetInstance();
    if (!wifi.IsInitialized() || wifi.IsConfigMode() || m_sta_is_connecting)
        return false;
    if (m_scan_in_progress)
        return true;

    if (!m_scan_handler &&
        esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE,
                                            &Blufi::_wifi_scan_event_handler, this,
                                            &m_scan_handler) != ESP_OK)
        return false;
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK)
        return false;
    const auto started = esp_wifi_start();
    if (started != ESP_OK && started != ESP_ERR_WIFI_STATE)
        return false;
    m_started_scan_driver = true;
    m_scan_in_progress = true;
    if (esp_wifi_scan_start(nullptr, false) != ESP_OK) {
        m_scan_in_progress = false;
        return false;
    }
    return true;
}

void Blufi::_connect_to_requested_network() {
    auto& wifi = WifiManager::GetInstance();
    auto& profiles = SsidManager::GetInstance();
    std::string ssid;
    ssid.swap(pending_ssid_);
    wifi.StopStation();
    if (m_scan_handler) {
        esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, m_scan_handler);
        m_scan_handler = nullptr;
    }
    if (m_started_scan_driver) {
        esp_wifi_scan_stop();
        esp_wifi_stop();
        m_started_scan_driver = false;
    }
    m_scan_in_progress = false;
    m_send_list_after_scan = false;

    std::string password;
    std::string ota_url;
    password.swap(pending_password_);
    ota_url.swap(pending_ota_url_);
    const bool started = profiles.BeginProvisioning(ssid, std::move(password), std::move(ota_url));
    bool connected = false;
    if (started) {
        wifi.StartStation();
        for (int attempt = 0; attempt < 140; ++attempt) {
            if (wifi.IsConnected() && wifi.GetSsid() == ssid) {
                connected = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
    if (!connected && started) {
        wifi.StopStation();
        profiles.CancelProvisioning();
    }

    const bool restore_saved = !connected && !profiles.GetSsidList().empty();
    m_network_joined = connected;
    m_close_after_disconnect = connected || restore_saved;
    esp_blufi_extra_info_t status{};
    status.sta_ssid = reinterpret_cast<uint8_t*>(const_cast<char*>(ssid.data()));
    status.sta_ssid_len = static_cast<int>(ssid.size());
    wifi_ap_record_t ap{};
    if (connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        memcpy(status.sta_bssid, ap.bssid, sizeof(status.sta_bssid));
        status.sta_bssid_set = true;
    }
    if (m_ble_is_connected) {
        esp_blufi_send_wifi_conn_report(WIFI_MODE_STA,
            connected ? ESP_BLUFI_STA_CONN_SUCCESS : ESP_BLUFI_STA_CONN_FAIL, 0, &status);
        if (m_close_after_disconnect)
            vTaskDelay(pdMS_TO_TICKS(300));
    }
    if (restore_saved)
        wifi.StartStation();
    if (m_close_after_disconnect) {
        if (m_ble_is_connected)
            esp_blufi_disconnect();
        else
            deinit();
    }
    m_sta_is_connecting = false;
}

void Blufi::_send_wifi_list() {
    if (m_ap_records.empty()) {
        ESP_LOGW(BLUFI_TAG, "No AP records available, sending WiFi scan fail");
        esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
        return;
    }

    ESP_LOGI(BLUFI_TAG, "Sending WiFi list with %d APs", m_ap_records.size());

    std::vector<esp_blufi_ap_record_t> blufi_ap_list;
    for (const auto& ap : m_ap_records) {
        esp_blufi_ap_record_t blufi_ap;
        memset(&blufi_ap, 0, sizeof(blufi_ap));
        memcpy(blufi_ap.ssid, ap.ssid, std::min((size_t)32, sizeof(ap.ssid)));
        blufi_ap.rssi = ap.rssi;
        blufi_ap_list.push_back(blufi_ap);
    }

    esp_blufi_send_wifi_list(blufi_ap_list.size(), blufi_ap_list.data());

    m_ap_records.clear();
}

void Blufi::_wifi_scan_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id,
                                     void* event_data) {
    Blufi* self = static_cast<Blufi*>(arg);

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE) {
        ESP_LOGI(BLUFI_TAG, "WiFi scan done");

        uint16_t ap_num = 0;
        esp_wifi_scan_get_ap_num(&ap_num);
        self->m_ap_records.resize(ap_num);
        if (ap_num > 0 &&
            esp_wifi_scan_get_ap_records(&ap_num, self->m_ap_records.data()) != ESP_OK)
            ap_num = 0;
        self->m_ap_records.resize(ap_num);
        self->m_scan_in_progress = false;
        // Dispatch a pending GET_WIFI_LIST response if one is waiting on this scan.
        if (self->m_send_list_after_scan.exchange(false)) {
            self->_send_wifi_list();
        }
    }
}

void Blufi::_handle_event(esp_blufi_cb_event_t event, esp_blufi_cb_param_t* param) {
    switch (event) {
        case ESP_BLUFI_EVENT_INIT_FINISH:
            ESP_LOGI(BLUFI_TAG, "BLUFI init finish");
            {
                uint8_t mac[6]{};
                char name[22] = BLUFI_DEVICE_NAME;
                if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK)
                    snprintf(name, sizeof(name), "Xiaozhi-BLE-%02X%02X", mac[4], mac[5]);
#ifdef CONFIG_BT_NIMBLE_ENABLED
                ble_svc_gap_device_name_set(name);
#else
                esp_ble_gap_set_device_name(name);
#endif
                esp_blufi_adv_start();
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
                ESP_LOGW(BLUFI_TAG, "S31 provisioning profile ready; advertising requested");
                Application::GetInstance().Schedule([name = std::string(name)]() {
                    if (Application::GetInstance().GetDeviceState() == kDeviceStateWifiConfiguring) {
                        Board::GetInstance().GetDisplay()->SetChatMessage("wifi-setup", name.c_str());
                    }
                });
#endif
            }
            break;
        case ESP_BLUFI_EVENT_DEINIT_FINISH:
            ESP_LOGI(BLUFI_TAG, "BLUFI deinit finish");
            break;
        case ESP_BLUFI_EVENT_BLE_CONNECT:
            ESP_LOGI(BLUFI_TAG, "BLUFI ble connect");
            m_ble_is_connected = true;
            esp_blufi_adv_stop();
            _security_init();
            if (!m_sta_is_connecting) {
                pending_ssid_.clear();
                pending_password_.clear();
                pending_ota_url_.clear();
            }
            break;
        case ESP_BLUFI_EVENT_BLE_DISCONNECT:
            ESP_LOGI(BLUFI_TAG, "BLUFI ble disconnect");
            m_ble_is_connected = false;
            _security_deinit();
            if (!m_close_after_disconnect) {
                esp_blufi_adv_start();
            } else {
                esp_blufi_adv_stop();
                if (!m_deinited) {
                    xTaskCreate(
                        [](void* ctx) {
                            static_cast<Blufi*>(ctx)->deinit();
                            vTaskDelete(nullptr);
                        },
                        "blufi_deinit", 4096, this, 5, nullptr);
                }
            }
            break;
        case ESP_BLUFI_EVENT_SET_WIFI_OPMODE:
#ifdef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            if (param->wifi_mode.op_mode != WIFI_MODE_STA)
                esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
#else
            if (param->wifi_mode.op_mode == WIFI_MODE_AP)
                WifiManager::GetInstance().StartConfigAp();
            else if (param->wifi_mode.op_mode != WIFI_MODE_STA &&
                     param->wifi_mode.op_mode != WIFI_MODE_APSTA) {
                WifiManager::GetInstance().StopStation();
                WifiManager::GetInstance().StopConfigAp();
            }
#endif
            break;
        case ESP_BLUFI_EVENT_REQ_CONNECT_TO_AP:
            if (!m_sec || m_sec->aes_key == PSA_KEY_ID_NULL || pending_ssid_.empty() ||
                m_sta_is_connecting.exchange(true)) {
                esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
                break;
            }
            if (xTaskCreate([](void* context) {
                    static_cast<Blufi*>(context)->_connect_to_requested_network();
                    vTaskDelete(nullptr);
                }, "blufi_wifi_conn", 4096, this, 5, nullptr) != pdPASS) {
                m_sta_is_connecting = false;
                esp_blufi_send_wifi_conn_report(WIFI_MODE_STA, ESP_BLUFI_STA_CONN_FAIL, 0, nullptr);
            }
            break;
        case ESP_BLUFI_EVENT_GET_WIFI_STATUS:
            esp_blufi_send_wifi_conn_report(WIFI_MODE_STA,
                m_sta_is_connecting ? ESP_BLUFI_STA_CONNECTING :
                (m_network_joined && WifiManager::GetInstance().IsConnected()
                    ? ESP_BLUFI_STA_CONN_SUCCESS : ESP_BLUFI_STA_CONN_FAIL),
                0, nullptr);
            break;
        case ESP_BLUFI_EVENT_RECV_STA_SSID:
        case ESP_BLUFI_EVENT_RECV_STA_PASSWD: {
            if (m_sta_is_connecting)
                break;
            const bool is_ssid = event == ESP_BLUFI_EVENT_RECV_STA_SSID;
            auto& destination = is_ssid ? pending_ssid_ : pending_password_;
            const uint8_t* value = is_ssid ? param->sta_ssid.ssid : param->sta_passwd.passwd;
            const int size = is_ssid ? param->sta_ssid.ssid_len : param->sta_passwd.passwd_len;
            destination.clear();
            if (!m_sec || m_sec->aes_key == PSA_KEY_ID_NULL || size < 0 ||
                size > (is_ssid ? 32 : 64) || (is_ssid && size == 0) ||
                (size > 0 && (!value || memchr(value, 0, size)))) {
                esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
                break;
            }
            if (size > 0)
                destination.assign(reinterpret_cast<const char*>(value), static_cast<size_t>(size));
            break;
        }
        case ESP_BLUFI_EVENT_RECV_CUSTOM_DATA: {
            if (m_sta_is_connecting)
                break;
            pending_ota_url_.clear();
            const auto* bytes = param->custom_data.data;
            const auto length = param->custom_data.data_len;
            if (!m_sec || m_sec->aes_key == PSA_KEY_ID_NULL || !bytes || length > 263) {
                esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
                break;
            }
            auto field = std::string_view(reinterpret_cast<const char*>(bytes), length);
            if (!field.starts_with("ota_url=")) {
                esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
                break;
            }
            field.remove_prefix(8);
            const auto scheme = field.find("://");
            if ((!field.starts_with("http://") && !field.starts_with("https://")) ||
                scheme + 3 >= field.size() || field[scheme + 3] == '/' ||
                std::any_of(field.begin(), field.end(), [](unsigned char ch) {
                    return ch <= ' ' || ch == '@' || ch == '#' || ch == 127;
                })) {
                esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
                break;
            }
            pending_ota_url_.assign(field);
            break;
        }
        case ESP_BLUFI_EVENT_REQ_DISCONNECT_FROM_AP:
#ifndef CONFIG_BOARD_TYPE_ESP_VOCAT_S31
            WifiManager::GetInstance().StopStation();
#endif
            break;
        case ESP_BLUFI_EVENT_RECV_STA_BSSID:
            break;
        case ESP_BLUFI_EVENT_GET_WIFI_LIST:
            m_send_list_after_scan = true;
            if (!start_wifi_scan()) {
                m_send_list_after_scan = false;
                esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
            }
            break;
        default:
            ESP_LOGW(BLUFI_TAG, "Unhandled event: %d", event);
            break;
    }
}

void Blufi::_event_callback_trampoline(esp_blufi_cb_event_t event, esp_blufi_cb_param_t* param) {
    GetInstance()._handle_event(event, param);
}

void Blufi::_negotiate_data_handler_trampoline(uint8_t* data, int len, uint8_t** output_data,
                                               int* output_len, bool* need_free) {
    GetInstance()._dh_negotiate_data_handler(data, len, output_data, output_len, need_free);
}

int Blufi::_encrypt_func_trampoline(uint8_t iv8, uint8_t* crypt_data, int crypt_len) {
    return GetInstance()._aes_encrypt(iv8, crypt_data, crypt_len);
}

int Blufi::_decrypt_func_trampoline(uint8_t iv8, uint8_t* crypt_data, int crypt_len) {
    return GetInstance()._aes_decrypt(iv8, crypt_data, crypt_len);
}

uint16_t Blufi::_checksum_func_trampoline(uint8_t iv8, uint8_t* data, int len) {
    return _crc_checksum(iv8, data, len);
}
