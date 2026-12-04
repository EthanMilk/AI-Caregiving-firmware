#pragma once

#include "english_view.h"
#include "food_basket.h"
#include "learning_progress.h"
#include "learning_text_window.h"
#include "pinyin_view.h"

#include <cJSON.h>
#include <lvgl.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace sparkbot {
// Called under GrokbotDisplay's LVGL lock; no network or audio work.
class LearningView : private LearningLayout {
public:
    explicit LearningView(int pixels = 240, bool centered = false)
        : LearningLayout(pixels, centered), english_(pixels, centered), pinyin_(pixels, centered) {}
    ~LearningView() { Clear(); }
    bool active() const { return root_ != nullptr; }
    bool expired() const {
        return root_ != nullptr && auto_close_ms_ > 0 && lv_tick_elaps(shown_at_) >= auto_close_ms_;
    }
    const std::string& id() const { return id_; }
    std::string Status() const {
        auto* json = cJSON_CreateObject();
        cJSON_AddBoolToObject(json, "accepted", active());
        cJSON_AddStringToObject(json, "cardId", id_.c_str());
        cJSON_AddStringToObject(json, "visualKind", visual_kind_.c_str());
        cJSON_AddStringToObject(json, "word", audio_cue_.word.c_str());
        cJSON_AddStringToObject(json, "kind", audio_cue_.kind.c_str());
        cJSON_AddStringToObject(json, "audioState", audio_state_.c_str());
        cJSON_AddNumberToObject(json, "positionMs", audio_position_);
        cJSON_AddNumberToObject(json, "durationMs", audio_cue_.duration_ms);
        cJSON_AddBoolToObject(json, "readingSync", reading_);
        if (reading_)
            cJSON_AddNumberToObject(json, "readingPage", page_);
        if (active() && Centered() && phase_ == Phase::Text) {
            cJSON_AddNumberToObject(json, "textWindow", text_window_page_);
            cJSON_AddNumberToObject(json, "textWindowCount", text_window_.count());
            cJSON_AddNumberToObject(json, "titleHeight", lv_obj_get_height(title_));
            cJSON_AddNumberToObject(json, "textViewportY", lv_obj_get_y(text_viewport_));
        }
        char* raw = cJSON_PrintUnformatted(json);
        std::string result = raw ? raw : "{}";
        cJSON_free(raw);
        cJSON_Delete(json);
        return result;
    }
    void SetAudioCue(uint32_t id, const LearningAudioCue& cue) {
        if (root_ != nullptr && cue.card_id == id_) {
            if (cue.reading_page >= 0) {
                auto page = static_cast<size_t>(cue.reading_page);
                if (reading_ && page < pages_.size()) {
                    reading_audio_ids_[page] = id;
                    reading_audio_durations_[page] = cue.duration_ms;
                }
                return;
            }
            shown_at_ = lv_tick_get();
            auto_close_ms_ = std::max(auto_close_ms_, cue.duration_ms + 8000);
            audio_cue_ = cue;
            audio_id_ = id;
            audio_position_ = 0;
            audio_state_ = "ready";
            english_.SetAudioCue(id, cue);
        }
    }
    void AudioProgress(uint32_t id, uint32_t position_ms) {
        if (reading_ && id) {
            for (size_t page = page_; page < pages_.size(); ++page) {
                if (reading_audio_ids_[page] != id)
                    continue;
                if (page != page_)
                    ShowReadingPage(page);
                if (Centered())
                    ShowTextWindow(
                        text_window_.ForAudio(position_ms, reading_audio_durations_[page]));
                reading_played_id_ = id;
                audio_position_ = position_ms;
                audio_state_ = id == reading_final_id_ && position_ms >= reading_final_ms_
                                   ? "completed"
                                   : "playing";
                return;
            }
        }
        if (id && id == audio_id_) {
            audio_position_ = std::min(position_ms, audio_cue_.duration_ms);
            audio_state_ = position_ms >= audio_cue_.duration_ms ? "completed" : "playing";
            shown_at_ = lv_tick_get();
        }
        english_.AudioProgress(id, position_ms);
    }
    void FinishAudio(uint32_t id, uint32_t position_ms) {
        if (!reading_ || !id || !position_ms || reading_audio_ids_[pages_.size() - 1] != id)
            return;
        reading_final_id_ = id;
        reading_final_ms_ = position_ms;
        if (id == reading_played_id_ && audio_position_ >= position_ms)
            audio_state_ = "completed";
        if (Centered())
            ShowTextWindow(text_window_.count() - 1);
    }
    void StopAudio() {
        english_.StopAudio();
        if (audio_state_ == "playing" || audio_state_ == "ready")
            audio_state_ = "paused";
        audio_id_ = 0;
        reading_audio_ids_.fill(0);
        reading_played_id_ = reading_final_id_ = reading_final_ms_ = 0;
    }
    void Clear() {
        if (timer_ != nullptr) {
            lv_timer_delete(timer_);
            timer_ = nullptr;
        }
        english_.Clear();
        pinyin_.Clear();
        if (root_ != nullptr) {
            lv_obj_delete(root_);
            root_ = nullptr;
        }
        grid_ = nullptr;
        text_viewport_ = nullptr;
        text_window_page_ = 0;
        strokes_.clear();
        points_.clear();
        grid_points_.clear();
        lines_.clear();
        pages_.clear();
        foods_.clear();
        process_pages_.clear();
        trace_.clear();
        trace_source_.clear();
        id_.clear();
        visual_kind_.clear();
        audio_cue_ = {};
        audio_id_ = 0;
        audio_position_ = 0;
        audio_state_ = "none";
        reading_ = false;
        reading_start_page_ = 0;
        reading_detail_.clear();
        reading_audio_ids_.fill(0);
        reading_audio_durations_.fill(0);
        reading_played_id_ = reading_final_id_ = reading_final_ms_ = 0;
    }
    bool Show(const std::string& payload, lv_obj_t* screen) {
        if (payload.size() > 16384 || screen == nullptr)
            return false;
        cJSON* json = cJSON_ParseWithLength(payload.data(), payload.size());
        if (json == nullptr)
            return false;
        auto string = [json](const char* key, size_t limit) -> const char* {
            const auto* value = cJSON_GetObjectItemCaseSensitive(json, key);
            return cJSON_IsString(value) && value->valuestring != nullptr &&
                           std::strlen(value->valuestring) <= limit
                       ? value->valuestring
                       : nullptr;
        };
        const char* identifier = string("id", 64);
        const char* title = string("title", 320);
        const char* packed = string("strokeData", 12288);
        const char* detail = string("detail", 1200);
        const auto* pages = cJSON_GetObjectItemCaseSensitive(json, "pages");
        std::vector<FoodBasketItem> foods;
        const bool food_card = cJSON_HasObjectItem(json, "foods");
        if (food_card && !ParseFoodBasket(cJSON_GetObjectItemCaseSensitive(json, "foods"), foods)) {
            cJSON_Delete(json);
            return false;
        }
        std::vector<std::vector<LearningPoint>> strokes;
        bool valid = identifier != nullptr && identifier[0] != '\0' && title != nullptr &&
                     packed != nullptr && ParseLearningStrokes(packed, strokes) &&
                     cJSON_IsArray(pages) && cJSON_GetArraySize(pages) > 0 &&
                     cJSON_GetArraySize(pages) <= 8;
        std::vector<std::string> texts;
        if (valid)
            for (const auto* page = pages->child; page != nullptr; page = page->next) {
                if (!cJSON_IsString(page) || page->valuestring == nullptr ||
                    std::strlen(page->valuestring) > 400) {
                    valid = false;
                    break;
                }
                texts.emplace_back(page->valuestring);
            }
        if (!valid) {
            cJSON_Delete(json);
            return false;
        }
        Clear();
        id_ = identifier;
        title_text_ = title;
        const auto* timeout = cJSON_GetObjectItemCaseSensitive(json, "autoCloseMs");
        auto_close_ms_ =
            cJSON_IsNumber(timeout) && timeout->valueint >= 1000 && timeout->valueint <= 120000
                ? timeout->valueint
                : 0;
        shown_at_ = lv_tick_get();
        pages_ = std::move(texts);
        reading_ = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "reading"));
        const auto* start_page = cJSON_GetObjectItemCaseSensitive(json, "startScreen");
        if (reading_ && cJSON_IsNumber(start_page) && start_page->valueint >= 0 &&
            static_cast<size_t>(start_page->valueint) < pages_.size())
            reading_start_page_ = start_page->valueint;
        if (reading_ && detail)
            reading_detail_ = detail;
        strokes_ = std::move(strokes);
        process_pages_ = LearningProcessPages(strokes_.size());
        const char* view = string("strokeView", 16);
        process_only_ = view != nullptr && std::strcmp(view, "steps") == 0;
        const char* language = string("language", 8);
        cycle_strokes_ = language != nullptr && std::strcmp(language, "zh") == 0;
        root_ = lv_obj_create(screen);
        lv_obj_set_size(root_, 240, Centered() ? 240 : 216);
        lv_obj_set_pos(root_, 0, Centered() ? 0 : 24);
        lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_pad_all(root_, 8, 0);
        lv_obj_set_style_radius(root_, 0, 0);
        lv_obj_set_style_border_width(root_, 0, 0);
        lv_obj_set_style_bg_color(root_, lv_color_hex(0xF8FAFF), 0);
        lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(root_, lv_color_hex(0x23395D), 0);
        title_ = lv_label_create(root_);
        lv_obj_set_width(title_, 220);
        lv_label_set_long_mode(title_, LV_LABEL_LONG_DOT);
        lv_label_set_text(title_, title);
        if (Centered()) {
            ::lv_obj_set_height(title_,
                                lv_obj_get_style_text_font(title_, LV_PART_MAIN)->line_height);
            lv_obj_set_style_text_align(title_, LV_TEXT_ALIGN_CENTER, 0);
        }
        canvas_ = lv_obj_create(root_);
        lv_obj_set_size(canvas_, 146, 146);
        lv_obj_set_pos(canvas_, 0, 27);
        lv_obj_set_style_pad_all(canvas_, 0, 0);
        lv_obj_set_style_radius(canvas_, 6, 0);
        lv_obj_set_style_border_color(canvas_, lv_color_hex(0xCBD8EF), 0);
        lv_obj_remove_flag(canvas_, LV_OBJ_FLAG_SCROLLABLE);
        side_ = lv_label_create(root_);
        lv_obj_set_pos(side_, 152, 30);
        lv_obj_set_width(side_, 67);
        const char* pinyin = string("pinyin", 1200);
        if (pinyin && pinyin[0])
            lv_obj_set_style_text_font(side_, LearningPhoneticFont(Centered()), 0);
        lv_label_set_text(side_, pinyin != nullptr && pinyin[0] != '\0' ? pinyin : "逐笔书写");
        if (Centered()) {
            lv_obj_set_size(canvas_, 136, 136);
            lv_obj_set_pos(canvas_, 44, 43);
            lv_obj_set_pos(side_, 0, 0);
            lv_obj_set_width(side_, 220);
            lv_obj_set_style_text_align(side_, LV_TEXT_ALIGN_CENTER, 0);
        }
        points_.resize(strokes_.size());
        for (size_t i = 0; i < strokes_.size(); ++i) {
            Scale(strokes_[i], Px(Centered() ? 126 : 136), points_[i]);
            auto* line = lv_line_create(canvas_);
            lv_line_set_points(line, points_[i].data(), points_[i].size());
            lv_obj_set_style_line_width(line, 7, 0);
            lv_obj_set_style_line_rounded(line, true, 0);
            lv_obj_set_style_line_color(line, lv_color_hex(0x386BFF), 0);
            lv_obj_add_flag(line, LV_OBJ_FLAG_HIDDEN);
            lines_.push_back(line);
        }
        trace_.reserve(50);
        trace_source_.reserve(50);
        if (Centered()) {
            text_viewport_ = lv_obj_create(root_);
            lv_obj_remove_style_all(text_viewport_);
            lv_obj_remove_flag(text_viewport_, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(text_viewport_, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
        }
        text_ = lv_label_create(Centered() ? text_viewport_ : root_);
        lv_obj_set_size(text_, 220, 150);
        lv_obj_set_pos(text_, 0, 30);
        lv_label_set_long_mode(text_, LV_LABEL_LONG_WRAP);
        lv_label_set_text(text_, pages_[0].c_str());
        footer_ = lv_label_create(root_);
        lv_obj_set_pos(footer_, 0, 184);
        lv_obj_set_width(footer_, 220);
        lv_label_set_long_mode(footer_, LV_LABEL_LONG_DOT);
        lv_label_set_text(footer_, detail != nullptr ? detail : "学习内容");
        if (Centered())
            lv_obj_set_style_text_align(footer_, LV_TEXT_ALIGN_CENTER, 0);
        if (food_card) {
            visual_kind_ = "food";
            foods_ = std::move(foods);
            ShowFoodPage(0);
            timer_ = lv_timer_create(
                [](lv_timer_t* t) {
                    static_cast<LearningView*>(lv_timer_get_user_data(t))->Tick();
                },
                50, this);
            cJSON_Delete(json);
            return true;
        }
        if (language != nullptr && std::strcmp(language, "en") == 0)
            lv_label_set_text(footer_, "听拼写 / 听拼读");
        page_ = 0;
        if (pinyin_.Show(json, root_)) {
            visual_kind_ = "pinyin";
            phase_ = Phase::Pinyin;
            for (auto* object : {canvas_, side_, text_})
                lv_obj_add_flag(object, LV_OBJ_FLAG_HIDDEN);
            if (Centered())
                lv_obj_add_flag(footer_, LV_OBJ_FLAG_HIDDEN);
        } else if (language != nullptr && std::strcmp(language, "en") == 0 &&
                   english_.Show(json, root_)) {
            visual_kind_ = "english";
            BeginEnglish();
        } else if (lines_.empty()) {
            visual_kind_ = "text";
            BeginText();
        } else if (process_only_) {
            visual_kind_ = "stroke";
            BeginProcess(0);
        } else {
            visual_kind_ = "stroke";
            BeginAnimation();
        }
        timer_ = lv_timer_create(
            [](lv_timer_t* t) { static_cast<LearningView*>(lv_timer_get_user_data(t))->Tick(); },
            50, this);
        cJSON_Delete(json);
        return true;
    }

private:
    void ShowFoodPage(size_t page) {
        RemoveGrid();
        phase_ = Phase::Food;
        page_ = page;
        phase_started_ = lv_tick_get();
        lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(side_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(text_, LV_OBJ_FLAG_HIDDEN);
        grid_ = lv_obj_create(root_);
        lv_obj_remove_style_all(grid_);
        lv_obj_set_size(grid_, 224, 156);
        lv_obj_set_pos(grid_, 0, 24);
        lv_obj_remove_flag(grid_, LV_OBJ_FLAG_SCROLLABLE);
        const size_t begin = page * 6, end = std::min(begin + 6, foods_.size());
        for (size_t n = begin; n < end; ++n) {
            const size_t i = n - begin;
            const auto& item = foods_[n];
            auto& descriptor = food_images_[i];
            descriptor = {};
            descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
            descriptor.header.cf = LV_COLOR_FORMAT_ARGB8888;
            descriptor.header.w = 32;
            descriptor.header.h = 32;
            descriptor.header.stride = 32 * 4;
            descriptor.data_size = 32 * 32 * 4;
            const int x = static_cast<int>(i % 2) * 112;
            const int y = static_cast<int>(i / 2) * 50;
            descriptor.data = item.asset->thumbnail->Pixels();
            if (descriptor.data != nullptr) {
                auto* icon = lv_image_create(grid_);
                lv_image_set_src(icon, &descriptor);
                lv_obj_set_pos(icon, x, y + 7);
            }
            auto* label = lv_label_create(grid_);
            lv_obj_set_pos(label, x + 34, y);
            lv_obj_set_size(label, 76, 27);
            lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
            lv_label_set_text(label, item.asset->name);
            auto* quantity = lv_label_create(grid_);
            lv_obj_set_pos(quantity, x + 34, y + 28);
            lv_obj_set_size(quantity, 76, 20);
            lv_obj_set_style_text_font(quantity, LV_FONT_DEFAULT, 0);
            lv_label_set_long_mode(quantity, LV_LABEL_LONG_CLIP);
            lv_label_set_text_fmt(quantity, "x%d", item.quantity);
        }
        lv_label_set_text_fmt(footer_, "%u/%u · 投喂苹果", static_cast<unsigned>(page + 1),
                              static_cast<unsigned>((foods_.size() + 5) / 6));
    }
    enum class Phase { Animation, Complete, Process, Text, Food, English, Pinyin };
    void BeginEnglish() {
        RemoveGrid();
        phase_ = Phase::English;
        for (auto* object : {title_, canvas_, side_, text_, footer_})
            lv_obj_add_flag(object, LV_OBJ_FLAG_HIDDEN);
        english_.Start();
    }
    static void Scale(const std::vector<LearningPoint>& source, int size,
                      std::vector<lv_point_precise_t>& target) {
        target.clear();
        for (const auto& point : source)
            target.push_back({std::clamp(point.x * size / 1024, 0, size),
                              std::clamp((900 - point.y) * size / 1024, 0, size)});
    }
    void RemoveGrid() {
        if (grid_ != nullptr) {
            lv_obj_delete(grid_);
            grid_ = nullptr;
        }
        grid_points_.clear();
    }
    void BeginAnimation() {
        RemoveGrid();
        phase_ = Phase::Animation;
        step_ = 0;
        phase_started_ = lv_tick_get();
        lv_obj_remove_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(side_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(footer_, LV_OBJ_FLAG_HIDDEN);
        if (Centered())
            lv_obj_add_flag(title_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(text_, LV_OBJ_FLAG_HIDDEN);
        for (size_t i = 0; i < lines_.size(); ++i) {
            lv_line_set_points(lines_[i], points_[i].data(), points_[i].size());
            lv_obj_add_flag(lines_[i], LV_OBJ_FLAG_HIDDEN);
        }
        DrawTrace(0);
    }
    void DrawTrace(uint32_t fraction) {
        TraceLearningStroke(strokes_[step_], fraction, trace_source_);
        Scale(trace_source_, Px(Centered() ? 126 : 136), trace_);
        lv_line_set_points(lines_[step_], trace_.data(), trace_.size());
        lv_obj_set_style_line_color(lines_[step_], lv_color_hex(0xE85C50), 0);
        lv_obj_remove_flag(lines_[step_], LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(footer_, "正在写第 %u / %u 笔", static_cast<unsigned>(step_ + 1),
                              static_cast<unsigned>(lines_.size()));
    }
    void BeginProcess(size_t page) {
        RemoveGrid();
        phase_ = Phase::Process;
        process_page_ = page;
        phase_started_ = lv_tick_get();
        lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(side_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(title_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(footer_, LV_OBJ_FLAG_HIDDEN);
        if (Centered())
            lv_obj_add_flag(title_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(text_, LV_OBJ_FLAG_HIDDEN);
        grid_ = lv_obj_create(root_);
        lv_obj_remove_style_all(grid_);
        lv_obj_set_pos(grid_, 0, Centered() ? 0 : 25);
        lv_obj_set_size(grid_, 220, 154);
        lv_obj_remove_flag(grid_, LV_OBJ_FLAG_SCROLLABLE);
        const auto [begin, end] = process_pages_[page];
        const int count = static_cast<int>(end - begin);
        const int columns = count <= 4 ? 2 : 3;
        const int rows = (count + columns - 1) / columns;
        const int width = 220 / columns, height = 154 / rows;
        const int number_width = Centered() && end > 9 ? 33 : 19;
        const int glyph = std::min(width - number_width - 5, height - 10);
        grid_points_.resize(strokes_.size());
        for (size_t i = 0; i < strokes_.size(); ++i)
            Scale(strokes_[i], Px(glyph), grid_points_[i]);
        for (size_t i = begin; i < end; ++i) {
            const int index = static_cast<int>(i - begin);
            auto* cell = lv_obj_create(grid_);
            lv_obj_remove_style_all(cell);
            lv_obj_set_pos(cell, (index % columns) * width, (index / columns) * height);
            lv_obj_set_size(cell, width - 3, height - 3);
            lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_style_bg_color(cell, lv_color_hex(0xEEF3FF), 0);
            lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(cell, 3, 0);
            auto* number = lv_label_create(cell);
            lv_obj_set_pos(number, 1, 0);
            lv_label_set_text_fmt(number, "%u", static_cast<unsigned>(i + 1));
            for (size_t stroke = 0; stroke <= i; ++stroke) {
                auto* line = lv_line_create(cell);
                lv_obj_set_pos(line, number_width, 3);
                lv_line_set_points(line, grid_points_[stroke].data(), grid_points_[stroke].size());
                lv_obj_set_style_line_width(line, 2, 0);
                lv_obj_set_style_line_rounded(line, true, 0);
                lv_obj_set_style_line_color(line, lv_color_hex(stroke == i ? 0xE85C50 : 0x386BFF),
                                            0);
            }
        }
        if (Centered())
            lv_label_set_text_fmt(footer_, "%u-%u笔 · %u/%u", static_cast<unsigned>(begin + 1),
                                  static_cast<unsigned>(end), static_cast<unsigned>(page + 1),
                                  static_cast<unsigned>(process_pages_.size()));
        else
            lv_label_set_text_fmt(footer_, "过程图 %u/%u (%u-%u笔)",
                                  static_cast<unsigned>(page + 1),
                                  static_cast<unsigned>(process_pages_.size()),
                                  static_cast<unsigned>(begin + 1), static_cast<unsigned>(end));
    }
    void BeginText() {
        RemoveGrid();
        english_.Hide();
        lv_obj_remove_flag(title_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(footer_, LV_OBJ_FLAG_HIDDEN);
        phase_ = Phase::Text;
        phase_started_ = lv_tick_get();
        page_ = 0;
        lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(side_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(text_, LV_OBJ_FLAG_HIDDEN);
        if (Centered()) {
            const auto* font = lv_obj_get_style_text_font(text_, LV_PART_MAIN);
            const int top = font->line_height + 4;
            const int available = Px(224) - top;
            text_window_.Configure(0, font->line_height, available);
            ::lv_obj_set_pos(text_viewport_, 0, top);
            ::lv_obj_set_size(text_viewport_, Px(220), text_window_.height());
            ::lv_obj_set_pos(text_, 0, 0);
            ::lv_obj_set_size(text_, Px(220), LV_SIZE_CONTENT);
            lv_obj_set_style_text_line_space(text_, 0, 0);
            lv_obj_add_flag(footer_, LV_OBJ_FLAG_HIDDEN);
        }
        if (reading_) {
            ShowReadingPage(reading_start_page_);
            return;
        }
        LoadTextPage();
        if (!lines_.empty())
            lv_label_set_text(footer_,
                              cycle_strokes_ ? "释义与学习内容 · 稍后重播笔顺" : "释义与学习内容");
    }
    void ShowReadingPage(size_t page) {
        page_ = page;
        LoadTextPage();
        lv_label_set_text_fmt(footer_, "%s · %u/%u屏", reading_detail_.c_str(),
                              static_cast<unsigned>(page + 1),
                              static_cast<unsigned>(pages_.size()));
    }
    void Tick() {
        const uint32_t elapsed = lv_tick_elaps(phase_started_);
        if (phase_ == Phase::English) {
            if (english_.Tick())
                BeginText();
        } else if (phase_ == Phase::Food) {
            if (elapsed >= 6500)
                ShowFoodPage((page_ + 1) % ((foods_.size() + 5) / 6));
        } else if (phase_ == Phase::Animation) {
            if (elapsed < 800)
                DrawTrace(elapsed * 65535 / 800);
            else {
                lv_line_set_points(lines_[step_], points_[step_].data(), points_[step_].size());
                lv_obj_set_style_line_color(lines_[step_], lv_color_hex(0x386BFF), 0);
                if (elapsed >= 1100) {
                    if (++step_ == lines_.size()) {
                        phase_ = Phase::Complete;
                        phase_started_ = lv_tick_get();
                    } else {
                        phase_started_ = lv_tick_get();
                        DrawTrace(0);
                    }
                }
            }
        } else if (phase_ == Phase::Complete && elapsed >= 1200)
            BeginProcess(0);
        else if (phase_ == Phase::Process && elapsed >= 6500) {
            if (process_page_ + 1 < process_pages_.size())
                BeginProcess(process_page_ + 1);
            else if (process_only_)
                BeginProcess(0);
            else
                BeginText();
        } else if (phase_ == Phase::Text && reading_ && Centered() && !reading_played_id_ &&
                   audio_state_ != "paused" && elapsed >= 6500) {
            ShowTextWindow((text_window_page_ + 1) % text_window_.count());
            phase_started_ = lv_tick_get();
        } else if (phase_ == Phase::Text && !reading_ && elapsed >= 6500) {
            if (Centered() && text_window_page_ + 1 < text_window_.count()) {
                ShowTextWindow(text_window_page_ + 1);
                phase_started_ = lv_tick_get();
                return;
            }
            if (++page_ < pages_.size()) {
                LoadTextPage();
                phase_started_ = lv_tick_get();
                lv_label_set_text_fmt(footer_, "第 %u / %u 页", static_cast<unsigned>(page_ + 1),
                                      static_cast<unsigned>(pages_.size()));
            } else if (english_.loaded())
                BeginEnglish();
            else if (cycle_strokes_ && !lines_.empty())
                BeginAnimation();
            else {
                page_ = 0;
                LoadTextPage();
                phase_started_ = lv_tick_get();
            }
        }
    }
    lv_obj_t *root_ = nullptr, *title_ = nullptr, *canvas_ = nullptr, *side_ = nullptr,
             *text_ = nullptr, *footer_ = nullptr, *grid_ = nullptr;
    lv_timer_t* timer_ = nullptr;
    // LVGL retains the image descriptor pointer until root_ is deleted.
    std::array<lv_image_dsc_t, 10> food_images_{};
    std::vector<FoodBasketItem> foods_;
    EnglishView english_;
    PinyinView pinyin_;
    std::string visual_kind_, audio_state_ = "none";
    LearningAudioCue audio_cue_;
    uint32_t audio_id_ = 0, audio_position_ = 0;
    bool reading_ = false;
    size_t reading_start_page_ = 0;
    std::string reading_detail_;
    std::array<uint32_t, 8> reading_audio_ids_{};
    std::array<uint32_t, 8> reading_audio_durations_{};
    uint32_t reading_played_id_ = 0, reading_final_id_ = 0, reading_final_ms_ = 0;
    std::vector<std::vector<LearningPoint>> strokes_;
    std::vector<std::vector<lv_point_precise_t>> points_, grid_points_;
    std::vector<lv_point_precise_t> trace_;
    std::vector<LearningPoint> trace_source_;
    std::vector<lv_obj_t*> lines_;
    std::vector<std::string> pages_;
    std::vector<std::pair<size_t, size_t>> process_pages_;
    lv_obj_t* text_viewport_ = nullptr;
    LearningTextWindow text_window_;
    unsigned text_window_page_ = 0;
    void LoadTextPage() {
        lv_label_set_text(text_, pages_[page_].c_str());
        if (Centered()) {
            lv_obj_update_layout(text_);
            const auto* font = lv_obj_get_style_text_font(text_, LV_PART_MAIN);
            text_window_.Configure(lv_obj_get_height(text_), font->line_height,
                                   lv_obj_get_height(text_viewport_));
            ShowTextWindow(0);
        } else
            TextHeader();
        phase_started_ = lv_tick_get();
    }
    void ShowTextWindow(unsigned page) {
        text_window_page_ = std::min(page, text_window_.count() - 1);
        ::lv_obj_set_y(text_, -text_window_.Offset(text_window_page_));
        TextHeader();
    }
    void TextHeader() {
        if (!Centered())
            return;
        if (text_window_.count() > 1)
            lv_label_set_text_fmt(title_, "%u/%u · %s", text_window_page_ + 1, text_window_.count(),
                                  title_text_.c_str());
        else if (pages_.size() > 1)
            lv_label_set_text_fmt(title_, "%u/%u · %s", static_cast<unsigned>(page_ + 1),
                                  static_cast<unsigned>(pages_.size()), title_text_.c_str());
        else
            lv_label_set_text(title_, title_text_.c_str());
    }
    std::string id_, title_text_;
    Phase phase_ = Phase::Text;
    uint32_t phase_started_ = 0;
    uint32_t shown_at_ = 0, auto_close_ms_ = 0;
    size_t step_ = 0, page_ = 0, process_page_ = 0;
    bool process_only_ = false, cycle_strokes_ = false;
};
}  // namespace sparkbot
