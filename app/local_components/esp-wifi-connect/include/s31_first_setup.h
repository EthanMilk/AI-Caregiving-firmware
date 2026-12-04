#pragma once

#include <cstdint>
#include <string_view>

namespace S31FirstSetup {
inline constexpr char kNamespace[] = "s31-first-setup";
inline constexpr char kNameKey[] = "name";
inline constexpr size_t kMaxNameBytes = 48;

inline bool ValidName(std::string_view name) {
    if (name.empty() || name.size() > kMaxNameBytes || name.front() == ' ' || name.back() == ' ') {
        return false;
    }
    bool has_letter_or_digit = false;
    size_t glyphs = 0;
    for (size_t pos = 0; pos < name.size(); ++glyphs) {
        const auto first = static_cast<uint8_t>(name[pos++]);
        if (first < 0x80) {
            if ((first >= '0' && first <= '9') || (first >= 'A' && first <= 'Z') ||
                (first >= 'a' && first <= 'z')) {
                has_letter_or_digit = true;
            } else if (first != ' ' && first != '-') {
                return false;
            }
        } else {
            if (first < 0xe0 || first > 0xef || name.size() - pos < 2) {
                return false;
            }
            const auto second = static_cast<uint8_t>(name[pos++]);
            const auto third = static_cast<uint8_t>(name[pos++]);
            if ((second & 0xc0) != 0x80 || (third & 0xc0) != 0x80) {
                return false;
            }
            const auto code = ((first & 0x0f) << 12) | ((second & 0x3f) << 6) | (third & 0x3f);
            if (!((code >= 0x3400 && code <= 0x4dbf) || (code >= 0x4e00 && code <= 0x9fff))) {
                return false;
            }
            has_letter_or_digit = true;
        }
    }
    return glyphs <= 16 && has_letter_or_digit;
}
}  // namespace S31FirstSetup
