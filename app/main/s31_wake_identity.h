#pragma once

#include <algorithm>
#include <array>
#include <string>

#include <nvs.h>

struct S31WakeIdentity {
    std::string revision;
    std::string name;
    std::string pinyin;

    bool Valid() const {
        if (revision.size() != 32 || name.empty() || name.size() > 24 || pinyin.size() > 41 ||
            !std::all_of(revision.begin(), revision.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            }) || std::any_of(name.begin(), name.end(), [](unsigned char c) {
                return c < 0x20 || c == 0x7f;
            })) {
            return false;
        }
        int syllables = 1;
        size_t letters = 0;
        for (char c : pinyin) {
            if (c >= 'a' && c <= 'z' && ++letters <= 6)
                continue;
            if (c != ' ' || letters == 0)
                return false;
            ++syllables;
            letters = 0;
        }
        return letters != 0 && syllables >= 2 && syllables <= 6;
    }

    std::string Encode() const {
        return revision + "\n" + name + "\n" + pinyin;
    }

    static S31WakeIdentity Load() {
        nvs_handle_t nvs;
        if (nvs_open("s31-wake", NVS_READONLY, &nvs) != ESP_OK)
            return {};
        std::array<char, 128> buffer{};
        size_t size = buffer.size();
        const auto read = nvs_get_blob(nvs, "identity", buffer.data(), &size);
        nvs_close(nvs);
        if (read != ESP_OK || size <= 34 || size > buffer.size())
            return {};
        const std::string value(buffer.data(), size);
        const auto first = value.find('\n');
        const auto second = value.find('\n', first == std::string::npos ? 0 : first + 1);
        if (first != 32 || second == std::string::npos)
            return {};
        S31WakeIdentity profile{value.substr(0, first), value.substr(first + 1, second - first - 1),
                                value.substr(second + 1)};
        return profile.Valid() ? profile : S31WakeIdentity{};
    }

    bool Save() const {
        nvs_handle_t nvs;
        if (nvs_open("s31-wake", NVS_READWRITE, &nvs) != ESP_OK)
            return false;
        const auto value = Encode();
        const bool saved = nvs_set_blob(nvs, "identity", value.data(), value.size()) == ESP_OK &&
                           nvs_commit(nvs) == ESP_OK;
        nvs_close(nvs);
        return saved;
    }

#ifdef S31_WAKE_ACCEPTANCE_DIAGNOSTICS
    static bool TrialProfileMissing() {
        nvs_handle_t nvs;
        const auto opened = nvs_open("s31-wake", NVS_READONLY, &nvs);
        if (opened != ESP_OK)
            return opened == ESP_ERR_NVS_NOT_FOUND;
        size_t size = 0;
        const auto result = nvs_get_blob(nvs, "identity", nullptr, &size);
        nvs_close(nvs);
        return result == ESP_ERR_NVS_NOT_FOUND;
    }

    static bool EraseTrialProfile(const std::string& prefix) {
        const auto profile = Load();
        if (prefix.size() != 16 || !profile.Valid() || !profile.revision.starts_with(prefix))
            return false;
        nvs_handle_t nvs;
        if (nvs_open("s31-wake", NVS_READWRITE, &nvs) != ESP_OK)
            return false;
        const bool removed = nvs_erase_key(nvs, "identity") == ESP_OK && nvs_commit(nvs) == ESP_OK;
        nvs_close(nvs);
        return removed && TrialProfileMissing();
    }
#endif
};
