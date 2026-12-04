#pragma once

#include <cJSON.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace sparkbot {
enum class EnglishPhase { Spell, Phonics, Blend, NoPhonics };
struct EnglishFrame {
    EnglishPhase phase;
    size_t index;
};
struct EnglishSteps {
    std::string word, meaning, mode = "overview";
    std::vector<std::string> groups, phonemes;
    std::vector<std::vector<size_t>> positions;
    std::string teaching_note;
    bool lesson = false;
    uint32_t Duration() const {
        return (mode == "overview" || mode == "spell" ? word.size() * 750 + 800 : 0) +
               ((mode == "overview" || mode == "phonics") && !groups.empty()
                    ? groups.size() * 950 + 800
                    : 0) +
               2000;
    }
    EnglishFrame Frame(uint32_t elapsed) const {
        if (mode == "phonics" && groups.empty())
            return {EnglishPhase::NoPhonics, 0};
        elapsed %= Duration();
        if (mode == "overview" || mode == "spell") {
            const uint32_t duration = word.size() * 750 + 800;
            if (elapsed < duration)
                return {EnglishPhase::Spell, std::min<size_t>(elapsed / 750, word.size() - 1)};
            elapsed -= duration;
        }
        if ((mode == "overview" || mode == "phonics") && !groups.empty()) {
            const uint32_t duration = groups.size() * 950 + 800;
            if (elapsed < duration)
                return {EnglishPhase::Phonics, std::min<size_t>(elapsed / 950, groups.size() - 1)};
        }
        return {EnglishPhase::Blend, 0};
    }
};

inline bool ParseEnglishSteps(const cJSON* json, EnglishSteps& out) {
    auto text = [json](const char* key, size_t maximum) -> const char* {
        const auto* value = cJSON_GetObjectItemCaseSensitive(json, key);
        return cJSON_IsString(value) && value->valuestring != nullptr &&
                       std::strlen(value->valuestring) <= maximum
                   ? value->valuestring
                   : nullptr;
    };
    const char* word = text("word", 64);
    if (word == nullptr || word[0] == '\0')
        return false;
    EnglishSteps result;
    for (const char* p = word; *p; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '\'' || *p == '-' ||
              *p == ' '))
            return false;
        result.word += *p >= 'A' && *p <= 'Z' ? *p + ('a' - 'A') : *p;
    }
    size_t letters = 0;
    bool previous_letter = false;
    for (char c : result.word) {
        bool letter = c >= 'a' && c <= 'z';
        if (!letter && !previous_letter)
            return false;
        previous_letter = letter;
        letters += letter;
    }
    if (!previous_letter || letters > 32)
        return false;
    if (const char* meaning = text("meaningZh", 900))
        result.meaning = meaning;
    if (const char* mode = text("englishMode", 16)) {
        result.mode = mode;
        if (result.mode != "overview" && result.mode != "spell" && result.mode != "phonics" &&
            result.mode != "word")
            return false;
    }
    result.lesson = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "englishLesson"));
    if (const char* note = text("teachingNote", 600))
        result.teaching_note = note;
    auto* phonemes = cJSON_GetObjectItemCaseSensitive(json, "phonemes");
    if (phonemes) {
        if (!cJSON_IsArray(phonemes) || cJSON_GetArraySize(phonemes) > 16)
            return false;
        for (auto* phone = phonemes->child; phone; phone = phone->next) {
            if (!cJSON_IsString(phone) || !phone->valuestring ||
                std::strlen(phone->valuestring) > 64)
                return false;
            result.phonemes.emplace_back(phone->valuestring);
        }
    }
    const auto* groups = cJSON_GetObjectItemCaseSensitive(json, "phonics");
    if (groups != nullptr) {
        if (!cJSON_IsArray(groups) || cJSON_GetArraySize(groups) > 16)
            return false;
        for (const auto* part = groups->child; part != nullptr; part = part->next) {
            if (!cJSON_IsString(part) || part->valuestring == nullptr ||
                std::strlen(part->valuestring) < 1 || std::strlen(part->valuestring) > 8)
                return false;
            for (const char* p = part->valuestring; *p; ++p)
                if (!(*p >= 'a' && *p <= 'z') && *p != '_')
                    return false;
            result.groups.emplace_back(part->valuestring);
        }
    }
    auto* positions = cJSON_GetObjectItemCaseSensitive(json, "graphemePositions");
    if (positions) {
        if (!cJSON_IsArray(positions) || cJSON_GetArraySize(positions) > 16)
            return false;
        for (auto* group = positions->child; group; group = group->next) {
            if (!cJSON_IsArray(group) || cJSON_GetArraySize(group) > 32)
                return false;
            std::vector<size_t> indices;
            for (auto* index = group->child; index; index = index->next) {
                if (!cJSON_IsNumber(index) || index->valueint < 0 ||
                    index->valueint >= result.word.size() || index->valuedouble != index->valueint)
                    return false;
                indices.push_back(index->valueint);
            }
            result.positions.push_back(std::move(indices));
        }
    }
    out = std::move(result);
    return true;
}
}  // namespace sparkbot
