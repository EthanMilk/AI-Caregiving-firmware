#pragma once

#include <cJSON.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

enum class LearningAudioPhase { Spell, Phonics, Blend };
struct LearningAudioStep {
    LearningAudioPhase phase;
    uint32_t index, start_ms, end_ms;
};
struct LearningAudioCue {
    std::string card_id, word, kind;
    int reading_page = -1;
    uint32_t duration_ms = 0;
    std::vector<LearningAudioStep> steps;
    const LearningAudioStep* StepAt(uint32_t position_ms) const {
        for (const auto& step : steps)
            if (position_ms >= step.start_ms && position_ms < step.end_ms)
                return &step;
        return nullptr;
    }
    static bool ParseReading(const cJSON* json, LearningAudioCue& out) {
        const auto* card = cJSON_GetObjectItemCaseSensitive(json, "cardId");
        const auto* page = cJSON_GetObjectItemCaseSensitive(json, "page");
        if (!cJSON_IsString(card) || !card->valuestring || !*card->valuestring ||
            std::strlen(card->valuestring) > 64 || !cJSON_IsNumber(page) ||
            !std::isfinite(page->valuedouble) || page->valuedouble < 0 ||
            page->valuedouble > 7 || std::floor(page->valuedouble) != page->valuedouble)
            return false;
        out = {};
        out.card_id = card->valuestring;
        out.reading_page = page->valueint;
        return true;
    }

    static bool Parse(const cJSON* json, LearningAudioCue& out) {
        if (!cJSON_IsObject(json))
            return false;
        auto text = [json](const char* key, size_t maximum) -> const char* {
            auto value = cJSON_GetObjectItemCaseSensitive(json, key);
            return cJSON_IsString(value) && value->valuestring &&
                           std::strlen(value->valuestring) >= 1 &&
                           std::strlen(value->valuestring) <= maximum
                       ? value->valuestring
                       : nullptr;
        };
        auto number = [](const cJSON* object, const char* key, uint32_t maximum, uint32_t& result) {
            auto value = cJSON_GetObjectItemCaseSensitive(object, key);
            if (!cJSON_IsNumber(value) || !std::isfinite(value->valuedouble) ||
                value->valuedouble < 0 || value->valuedouble > maximum ||
                std::floor(value->valuedouble) != value->valuedouble)
                return false;
            result = static_cast<uint32_t>(value->valuedouble);
            return true;
        };
        const char *card = text("cardId", 64), *word = text("word", 64), *kind = text("kind", 16);
        if (!card || !word || !kind)
            return false;
        LearningAudioCue cue;
        cue.card_id = card;
        cue.word = word;
        cue.kind = kind;
        bool pinyin = cue.kind == "pinyin";
        size_t letters = 0;
        bool previous_letter = false;
        for (size_t i = 0; i < cue.word.size(); ++i) {
            char c = cue.word[i];
            bool letter = c >= 'a' && c <= 'z';
            if (pinyin && i + 1 == cue.word.size()) {
                if (c < '1' || c > '5' || i == 0 || i > 12)
                    return false;
            } else if (!letter &&
                       (pinyin || !previous_letter || (c != '\'' && c != '-' && c != ' ')))
                return false;
            previous_letter = letter;
            letters += letter;
        }
        if (!pinyin && (!previous_letter || letters > 32))
            return false;
        if (cue.kind != "word" && cue.kind != "spell" && cue.kind != "phonics" && !pinyin)
            return false;
        if (!number(json, "durationMs", 60000, cue.duration_ms) || cue.duration_ms == 0)
            return false;
        auto steps = cJSON_GetObjectItemCaseSensitive(json, "steps");
        if (!cJSON_IsArray(steps) || cJSON_GetArraySize(steps) < 1 ||
            cJSON_GetArraySize(steps) > 96)
            return false;
        uint32_t previous = 0;
        for (auto step = steps->child; step; step = step->next) {
            LearningAudioStep item{};
            auto phase = cJSON_GetObjectItemCaseSensitive(step, "phase");
            if (!cJSON_IsString(phase) || !phase->valuestring)
                return false;
            if (std::strcmp(phase->valuestring, "spell") == 0)
                item.phase = LearningAudioPhase::Spell;
            else if (std::strcmp(phase->valuestring, "phonics") == 0)
                item.phase = LearningAudioPhase::Phonics;
            else if (std::strcmp(phase->valuestring, "blend") == 0)
                item.phase = LearningAudioPhase::Blend;
            else
                return false;
            if (!number(step, "index", 63, item.index) ||
                !number(step, "startMs", cue.duration_ms, item.start_ms) ||
                !number(step, "endMs", cue.duration_ms, item.end_ms) || item.start_ms < previous ||
                item.end_ms <= item.start_ms ||
                (item.phase == LearningAudioPhase::Spell && item.index >= cue.word.size()))
                return false;
            previous = item.end_ms;
            cue.steps.push_back(item);
        }
        out = std::move(cue);
        return true;
    }
};
