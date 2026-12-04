#pragma once

#include "display/learning_audio.h"
#include "english_assets.h"
#include "english_steps.h"
#include "learning_font.h"
#include "learning_illustration.h"
#include "learning_layout.h"

#include <lvgl.h>
#include <array>

namespace sparkbot {
// A bounded diagram; demonstration cues follow actual speaker-output progress.
class EnglishView : private LearningLayout {
public:
    explicit EnglishView(int pixels = 240, bool centered = false)
        : LearningLayout(pixels, centered) {}
    ~EnglishView() { Clear(); }
    bool loaded() const { return root_ != nullptr; }
    void Clear() {
        if (root_ != nullptr)
            lv_obj_delete(root_);
        root_ = grid_ = nullptr;
        content_ = {};
        image_bytes_.clear();
        cue_ = {};
        playback_id_ = 0;
        audio_frozen_ = false;
        audio_finished_ = false;
    }
    void Hide() {
        if (root_ != nullptr)
            lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
    }
    bool Show(const cJSON* json, lv_obj_t* parent) {
        EnglishSteps content;
        if (!ParseEnglishSteps(json, content))
            return false;
        Clear();
        content_ = std::move(content);
        root_ = lv_obj_create(parent);
        lv_obj_remove_style_all(root_);
        lv_obj_set_size(root_, 224, Centered() ? 224 : 200);
        lv_obj_set_pos(root_, 0, 0);
        lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(root_, lv_color_hex(0xF8FAFF), 0);
        lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
        auto* word = Label(0, 0, 158, 27);
        if (Centered() || content_.word.size() > 12)
            lv_label_set_long_mode(word, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_label_set_text(word, content_.word.c_str());
        auto* meaning = Label(0, Centered() ? 40 : 28, 158, 27);
        if (Centered())
            lv_label_set_long_mode(meaning, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_label_set_text(meaning, content_.meaning.c_str());
        bool illustrated = ParseLearningIllustration(json, image_bytes_);
        if (illustrated) {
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
        for (const auto& image : english_assets::illustrations) {
            if (illustrated)
                break;
            if (content_.word != image.word)
                continue;
            const auto* pixels = image.data->Pixels();
            if (pixels == nullptr)
                break;
            image_ = {};
            image_.header.magic = LV_IMAGE_HEADER_MAGIC;
            image_.header.cf = LV_COLOR_FORMAT_ARGB8888;
            image_.header.w = image_.header.h = 56;
            image_.header.stride = 56 * 4;
            image_.data_size = 56 * 56 * 4;
            image_.data = pixels;
            auto* picture = lv_image_create(root_);
            lv_image_set_src(picture, &image_);
            lv_obj_set_pos(picture, 164, 0);
            illustrated = true;
            break;
        }
        if (!illustrated) {
            lv_obj_set_width(word, 220);
            lv_obj_set_width(meaning, 220);
        }
        heading_ = Label(0, Centered() ? 80 : 64, 220, 28);
        joined_ = Label(0, Centered() ? 182 : 146, 220, 29);
        if (Centered() || content_.word.size() > 18)
            lv_label_set_long_mode(joined_, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_align(joined_, LV_TEXT_ALIGN_CENTER, 0);
        footer_ = Label(0, 173, 220, 27);
        if (Centered())
            lv_obj_add_flag(footer_, LV_OBJ_FLAG_HIDDEN);
        Start();
        return true;
    }
    void Start() {
        if (root_ == nullptr)
            return;
        lv_obj_remove_flag(root_, LV_OBJ_FLAG_HIDDEN);
        began_ = lv_tick_get();
        playback_id_ = 0;
        cue_ = {};
        audio_frozen_ = false;
        audio_finished_ = false;
        position_ms_ = 0;
        phase_ = EnglishPhase::NoPhonics;
        index_ = 99;
        Render(content_.Frame(0));
    }
    bool Tick() {
        if (root_ == nullptr)
            return false;
        if (audio_finished_ && content_.lesson) {
            audio_finished_ = false;
            return true;
        }
        if (playback_id_ != 0 || audio_frozen_)
            return false;
        const uint32_t elapsed = lv_tick_elaps(began_);
        if (content_.lesson && elapsed >= content_.Duration())
            return true;
        Render(content_.Frame(elapsed));
        return false;
    }
    void SetAudioCue(uint32_t id, const LearningAudioCue& cue) {
        if (root_ == nullptr || content_.word != cue.word)
            return;
        for (const auto& step : cue.steps)
            if (step.phase == LearningAudioPhase::Phonics && step.index >= content_.groups.size())
                return;
        cue_ = cue;
        playback_id_ = id;
        audio_frozen_ = false;
        audio_finished_ = false;
        phase_ = EnglishPhase::NoPhonics;
        index_ = 99;
        AudioProgress(id, 0);
    }
    void AudioProgress(uint32_t id, uint32_t position_ms) {
        if (!id || id != playback_id_ || root_ == nullptr)
            return;
        position_ms_ = position_ms;
        EnglishFrame frame{EnglishPhase::Blend, 0};
        if (const auto* step = cue_.StepAt(position_ms)) {
            frame = {step->phase == LearningAudioPhase::Spell     ? EnglishPhase::Spell
                     : step->phase == LearningAudioPhase::Phonics ? EnglishPhase::Phonics
                                                                  : EnglishPhase::Blend,
                     step->index};
        }
        Render(frame);
        if (position_ms >= cue_.duration_ms) {
            playback_id_ = 0;
            audio_frozen_ = true;
            audio_finished_ = true;
        }
    }
    void StopAudio() {
        playback_id_ = 0;
        audio_frozen_ = true;
        audio_finished_ = false;
    }

private:
    LearningAudioCue cue_;
    uint32_t playback_id_ = 0;
    bool audio_frozen_ = false;
    bool audio_finished_ = false;
    uint32_t position_ms_ = 0;
    std::vector<uint8_t> image_bytes_;
    lv_obj_t* Label(int x, int y, int width, int height) {
        auto* label = lv_label_create(root_);
        lv_obj_set_pos(label, x, y);
        lv_obj_set_size(label, width, height);
        if (Centered())
            ::lv_obj_set_height(label,
                                lv_obj_get_style_text_font(label, LV_PART_MAIN)->line_height);
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        return label;
    }
    void Render(EnglishFrame frame) {
        if (frame.phase == phase_ && frame.index == index_)
            return;
        phase_ = frame.phase;
        index_ = frame.index;
        if (grid_ != nullptr)
            lv_obj_delete(grid_);
        grid_ = nullptr;
        lv_label_set_text(joined_, content_.word.c_str());
        lv_label_set_text(footer_, "听拼写 / 听拼读");
        const bool completed_parts = phase_ == EnglishPhase::Blend && !cue_.word.empty();
        if ((phase_ == EnglishPhase::Blend && !completed_parts) ||
            phase_ == EnglishPhase::NoPhonics) {
            lv_label_set_text(heading_,
                              phase_ == EnglishPhase::Blend ? "合起来看单词" : "暂无组合示范");
            if (phase_ == EnglishPhase::NoPhonics)
                lv_label_set_text(footer_, "可说听拼写");
            return;
        }
        const bool spell =
            phase_ == EnglishPhase::Spell || (completed_parts && cue_.kind != "phonics");
        const size_t total = spell ? content_.word.size() : content_.groups.size();
        if (total == 0)
            return;
        const size_t display_index = completed_parts ? total - 1 : index_;
        const size_t per_page = spell ? 6 : 3, begin = (display_index / per_page) * per_page;
        const size_t end = std::min(begin + per_page, total), count = end - begin;
        if (completed_parts) {
            lv_label_set_text(heading_, cue_.kind == "word" ? "单词发音"
                                        : spell             ? "字母拼写"
                                                            : "合起来读");
        } else {
            lv_label_set_text_fmt(heading_, "%s %u/%u", spell ? "拼写" : "拼读",
                                  static_cast<unsigned>(display_index + 1),
                                  static_cast<unsigned>(total));
            lv_label_set_text(footer_, spell ? "逐步拼写示意" : "组合拼读示意");
        }
        grid_ = lv_obj_create(root_);
        lv_obj_remove_style_all(grid_);
        lv_obj_set_pos(grid_, 0, Centered() ? 117 : 96);
        lv_obj_set_size(grid_, 220, Centered() ? 72 : 50);
        lv_obj_remove_flag(grid_, LV_OBJ_FLAG_SCROLLABLE);
        const int width = std::min(
            spell ? 44 : 64, (220 - static_cast<int>(count - 1) * 10) / static_cast<int>(count));
        const int origin =
            (220 - static_cast<int>(count) * width - static_cast<int>(count - 1) * 10) / 2;
        for (size_t n = begin; n < end; ++n) {
            const size_t local = n - begin;
            auto* tile = lv_obj_create(grid_);
            lv_obj_remove_style_all(tile);
            lv_obj_set_pos(tile, origin + static_cast<int>(local) * (width + 10), 0);
            lv_obj_set_size(tile, width, Centered() ? 72 : 48);
            lv_obj_set_style_radius(tile, 6, 0);
            lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(tile, lv_color_hex(n == display_index ? 0x386BFF : 0xE7EEFF),
                                      0);
            lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
            auto* letter = lv_label_create(tile);
            const std::string token =
                spell ? (content_.word[n] == ' '
                             ? "空格"
                             : std::string(1, content_.word[n] >= 'a' && content_.word[n] <= 'z'
                                                  ? content_.word[n] - ('a' - 'A')
                                                  : content_.word[n]))
                      : content_.groups[n];
            lv_label_set_text(letter, token.c_str());
            if (token.size() > 4)
                lv_obj_set_style_text_font(letter, LV_FONT_DEFAULT, 0);
            lv_obj_set_style_text_color(letter,
                                        lv_color_hex(n == display_index ? 0xFFFFFF : 0x23395D), 0);
            lv_obj_center(letter);
            if (!spell && n < content_.phonemes.size()) {
                lv_obj_set_width(letter, width);
                lv_obj_set_style_text_align(letter, LV_TEXT_ALIGN_CENTER, 0);
                // set_pos retains lv_obj_center's alignment. Reset it before
                // placing the grapheme above its separate phoneme row.
                lv_obj_set_align(letter, LV_ALIGN_TOP_LEFT);
                lv_obj_set_pos(letter, 0, 0);
                auto* sound = lv_label_create(tile);
                lv_obj_set_width(sound, width);
                lv_obj_set_style_text_align(sound, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_style_text_font(sound, LearningPhoneticFont(Centered()), 0);
                lv_label_set_text(sound, content_.phonemes[n].c_str());
                lv_obj_set_pos(sound, 0, Centered() ? 36 : 27);
                lv_obj_set_style_text_color(
                    sound, lv_color_hex(n == display_index ? 0xFFFFFF : 0x23395D), 0);
            }
            if (local + 1 < count) {
                arrows_[local] = {{{0, 3}, {8, 3}, {5, 0}, {8, 3}, {5, 6}}};
                for (auto& point : arrows_[local]) {
                    point.x = Px(point.x);
                    point.y = Px(point.y);
                }
                auto* arrow = lv_line_create(grid_);
                lv_line_set_points(arrow, arrows_[local].data(), arrows_[local].size());
                lv_obj_set_pos(arrow, origin + static_cast<int>(local) * (width + 10) + width + 1,
                               15);
                lv_obj_set_style_line_width(arrow, 1, 0);
                lv_obj_set_style_line_color(arrow, lv_color_hex(0x7798D8), 0);
            }
        }
        if (spell)
            lv_label_set_text(joined_, content_.word.substr(0, display_index + 1).c_str());
        else if (display_index < content_.positions.size() &&
                 !content_.positions[display_index].empty()) {
            std::string relation = content_.groups[display_index] + " : ";
            for (size_t index : content_.positions[display_index])
                relation += std::to_string(index + 1) + " ";
            lv_label_set_text(footer_, relation.c_str());
        }
        if (completed_parts && !content_.teaching_note.empty()) {
            lv_label_set_long_mode(footer_, LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text(footer_, content_.teaching_note.c_str());
        }
    }
    lv_obj_t *root_ = nullptr, *grid_ = nullptr, *heading_ = nullptr, *joined_ = nullptr,
             *footer_ = nullptr;
    lv_image_dsc_t image_{};
    std::array<std::array<lv_point_precise_t, 5>, 5> arrows_{};
    EnglishSteps content_;
    EnglishPhase phase_ = EnglishPhase::NoPhonics;
    uint32_t began_ = 0;
    size_t index_ = 99;
};
}  // namespace sparkbot
