#pragma once

#include <cJSON.h>
#include <cstdint>
#include <cstring>
#include <vector>

namespace sparkbot {
// One bounded, current-card thumbnail. No URLs, background downloads or flash writes.
inline bool ParseLearningIllustration(const cJSON* json, std::vector<uint8_t>& output) {
    const auto* data = cJSON_GetObjectItemCaseSensitive(json, "illustrationData");
    const auto* hash = cJSON_GetObjectItemCaseSensitive(json, "illustrationHash");
    if (!cJSON_IsString(data) || !data->valuestring || std::strlen(data->valuestring) != 8364 ||
        !cJSON_IsString(hash) || !hash->valuestring || std::strlen(hash->valuestring) != 8)
        return false;
    uint32_t expected = 0;
    for (const char* p = hash->valuestring; *p; ++p) {
        int digit = *p >= '0' && *p <= '9' ? *p - '0' : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10 : -1;
        if (digit < 0)
            return false;
        expected = (expected << 4) | digit;
    }
    auto decode = [](char c) -> int {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        return c == '+' ? 62 : c == '/' ? 63 : -1;
    };
    std::vector<uint8_t> raw;
    raw.reserve(6272);
    uint32_t checksum = 2166136261u;
    for (size_t i = 0; i < 8364; i += 4) {
        const char* p = data->valuestring + i;
        int a = decode(p[0]), b = decode(p[1]), c = decode(p[2]);
        bool last = i == 8360;
        int d = last && p[3] == '=' ? 0 : decode(p[3]);
        if (a < 0 || b < 0 || c < 0 || d < 0 || (last && (p[3] != '=' || (c & 3) != 0)))
            return false;
        uint32_t bits = (a << 18) | (b << 12) | (c << 6) | d;
        for (int shift = 16; shift >= (last ? 8 : 0); shift -= 8) {
            uint8_t byte = (bits >> shift) & 255;
            raw.push_back(byte);
            checksum = (checksum ^ byte) * 16777619u;
        }
    }
    if (raw.size() != 6272 || checksum != expected)
        return false;
    output = std::move(raw);
    return true;
}
}  // namespace sparkbot
