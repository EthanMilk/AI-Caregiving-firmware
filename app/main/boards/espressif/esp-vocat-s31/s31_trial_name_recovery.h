#pragma once

#include <array>
#include <cstring>
#include <string_view>
#include <nvs.h>
#include "s31_first_setup.h"
#include "s31_setup_trial_marker.h"

namespace S31TrialName {
inline constexpr char kMarkerKey[] = "trial_marker";

inline esp_err_t Marker(nvs_handle_t storage) {
    std::array<char, sizeof(S31TrialIdentity::kMarker)> actual{};
    size_t length = actual.size();
    auto result = nvs_get_str(storage, kMarkerKey, actual.data(), &length);
    if (result == ESP_OK &&
        (length != actual.size() || std::string_view(actual.data(), length - 1) != S31TrialIdentity::kMarker)) {
        return ESP_ERR_INVALID_STATE;
    }
    return result;
}

inline esp_err_t MarkNewName(nvs_handle_t storage) {
    size_t size = 0;
    if (nvs_get_str(storage, S31FirstSetup::kNameKey, nullptr, &size) != ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_INVALID_STATE;
    }
    auto result = Marker(storage);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        result = nvs_set_str(storage, kMarkerKey, S31TrialIdentity::kMarker);
        if (result == ESP_OK) {
            result = nvs_commit(storage);
        }
    }
    return result;
}

inline esp_err_t Restore(nvs_handle_t storage) {
    if (auto result = Marker(storage); result != ESP_OK) {
        return result;
    }
    auto result = nvs_erase_key(storage, S31FirstSetup::kNameKey);
    if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
        return result;
    }
    // Leave ownership intact until the new name's deletion is durable.
    result = nvs_commit(storage);
    if (result != ESP_OK) {
        return result;
    }
    result = nvs_erase_key(storage, kMarkerKey);
    return result == ESP_OK ? nvs_commit(storage) : result;
}
}
