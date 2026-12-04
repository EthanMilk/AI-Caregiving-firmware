#pragma once

#include <lvgl.h>
#include <array>
#include <string>
#include "learning_font.h"
#include "learning_illustration.h"
#include "learning_layout.h"

namespace sparkbot {
class PinyinView : private LearningLayout {
public:
    explicit PinyinView(int pixels = 240, bool centered = false)
        : LearningLayout(pixels, centered) {}
    ~PinyinView() { Clear(); }
    void Clear() {
        if (root_)
            lv_obj_delete(root_);
        root_ = nullptr;
        image_bytes_.clear();
    }
    bool loaded() const { return root_ != nullptr; }
    bool Show(const cJSON* json, lv_obj_t* parent) {
        auto* mode = cJSON_GetObjectItemCaseSensitive(json, "chineseMode");
        auto* diagram = cJSON_GetObjectItemCaseSensitive(json, "pinyinDiagram");
        if (!cJSON_IsString(mode) || std::strcmp(mode->valuestring, "pinyin") ||
            !cJSON_IsObject(diagram))
            return false;
        auto text = [diagram](const char* key, size_t maximum) -> const char* {
            auto* value = cJSON_GetObjectItemCaseSensitive(diagram, key);
            return cJSON_IsString(value) && value->valuestring &&
                           std::strlen(value->valuestring) <= maximum
                       ? value->valuestring
                       : "";
        };
        const char* syllable = text("syllable", 40);
        if (!syllable[0])
            return false;
        Clear();
        root_ = lv_obj_create(parent);
        lv_obj_remove_style_all(root_);
        lv_obj_set_size(root_, 224, Centered() ? 208 : 176);
        lv_obj_set_pos(root_, 0, Centered() ? 31 : 27);
        lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(root_, lv_color_hex(0xF8FAFF), 0);
        lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
        lv_obj_set_style_text_font(Label(syllable, 0, 0, Centered() ? 220 : 152, 28),
                                   LearningPhoneticFont(Centered()), 0);
        const char* initial = text("initial", 16);
        const char* final = text("final", 24);
        bool whole = std::strcmp(text("kind", 20), "whole") == 0;
        bool erhua = std::strcmp(text("kind", 20), "erhua") == 0;
        std::string parts = whole ? std::string(text("base", 24))
                                  : (initial[0] ? std::string(initial) + " + " : "") + final;
        lv_obj_set_style_text_font(Label(parts.c_str(), 0, Centered() ? 40 : 38, 220, 28),
                                   LearningPhoneticFont(Centered()), 0);
        Label(Centered() ? (erhua   ? "儿化连读"
                            : whole ? "整体认读"
                                    : "声母 + 韵母")
              : erhua    ? "儿化尾，随前一个音节连读"
              : whole    ? "整体认读，直接读完整音节"
                         : "声母 + 韵母，合成完整音节",
              0, Centered() ? 76 : 67, 220, 27);
        auto* tone = cJSON_GetObjectItemCaseSensitive(diagram, "tone");
        const int number = cJSON_IsNumber(tone) ? tone->valueint : 5;
        points_ = number == 1   ? std::array<lv_point_precise_t, 3>{{{20, 10}, {70, 10}, {130, 10}}}
                  : number == 2 ? std::array<lv_point_precise_t, 3>{{{20, 38}, {70, 25}, {130, 8}}}
                  : number == 3 ? std::array<lv_point_precise_t, 3>{{{20, 20}, {70, 43}, {130, 10}}}
                  : number == 4 ? std::array<lv_point_precise_t, 3>{{{20, 8}, {70, 24}, {130, 42}}}
                                : std::array<lv_point_precise_t, 3>{{{65, 25}, {75, 25}, {85, 25}}};
        for (auto& point : points_) {
            point.x = Px(point.x);
            point.y = Px(point.y);
        }
        auto* line = lv_line_create(root_);
        lv_line_set_points(line, points_.data(), points_.size());
        lv_obj_set_pos(line, Centered() ? 30 : 0, Centered() ? 110 : 96);
        lv_obj_set_style_line_color(line, lv_color_hex(0x386BFF), 0);
        lv_obj_set_style_line_width(line, 4, 0);
        Label(text("toneLabel", 40), Centered() ? 0 : 150, Centered() ? 157 : 102,
              Centered() ? 220 : 70, 48);
        auto* available = cJSON_GetObjectItemCaseSensitive(json, "canPinyinAudio");
        if (!Centered())
            Label(cJSON_IsTrue(available) ? "听拼音 / 重播拼音" : "暂无独立录音，不替换声调", 0,
                  147, 220, 27);
        if (ParseLearningIllustration(json, image_bytes_)) {
            image_ = {};
            image_.header.magic = LV_IMAGE_HEADER_MAGIC;
            image_.header.cf = LV_COLOR_FORMAT_RGB565;
            image_.header.w = image_.header.h = 56;
            image_.header.stride = 112;
            image_.data_size = image_bytes_.size();
            image_.data = image_bytes_.data();
            auto* picture = lv_image_create(root_);
            lv_image_set_src(picture, &image_);
            lv_obj_set_pos(picture, 164, 0);
        }
        return true;
    }

private:
    lv_obj_t* Label(const char* text, int x, int y, int w, int h) {
        auto* label = lv_label_create(root_);
        lv_obj_set_pos(label, x, y);
        lv_obj_set_size(label, w, h);
        if (Centered())
            ::lv_obj_set_height(
                label,
                std::max(Px(h), static_cast<int>(
                                    lv_obj_get_style_text_font(label, LV_PART_MAIN)->line_height)));
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_label_set_text(label, text);
        if (Centered())
            lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        return label;
    }
    lv_obj_t* root_ = nullptr;
    lv_image_dsc_t image_{};
    std::vector<uint8_t> image_bytes_;
    std::array<lv_point_precise_t, 3> points_{};
};
}  // namespace sparkbot
