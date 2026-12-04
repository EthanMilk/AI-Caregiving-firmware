#pragma once
#include <lvgl.h>

namespace sparkbot {
// Convert the 240-pixel design grid before rasterization, preserving native
// text and vector strokes on larger panels. The original layout stays exact.
class LearningLayout {
public:
    explicit LearningLayout(int pixels = 240, bool centered = false)
        : pixels_(pixels), centered_(centered) {}

protected:
    bool Centered() const { return centered_; }
    bool OriginalStyle() const { return pixels_ == 240 && !centered_; }
    int Px(int value) const {
        return pixels_ == 240 ? value : (value * pixels_ + (value >= 0 ? 120 : -120)) / 240;
    }
    void lv_obj_set_size(lv_obj_t* o, int w, int h) { ::lv_obj_set_size(o, Px(w), Px(h)); }
    void lv_obj_set_pos(lv_obj_t* o, int x, int y) { ::lv_obj_set_pos(o, Px(x), Px(y)); }
    void lv_obj_set_width(lv_obj_t* o, int w) { ::lv_obj_set_width(o, Px(w)); }
    void lv_obj_set_height(lv_obj_t* o, int h) { ::lv_obj_set_height(o, Px(h)); }
    void lv_obj_set_style_pad_all(lv_obj_t* o, int n, lv_style_selector_t s) {
        ::lv_obj_set_style_pad_all(o, Px(n), s);
    }
    void lv_obj_set_style_radius(lv_obj_t* o, int n, lv_style_selector_t s) {
        ::lv_obj_set_style_radius(o, Px(n), s);
    }
    void lv_obj_set_style_line_width(lv_obj_t* o, int n, lv_style_selector_t s) {
        ::lv_obj_set_style_line_width(o, Px(n), s);
    }
    void lv_obj_set_style_text_color(lv_obj_t* o, lv_color_t c, lv_style_selector_t s) {
        ::lv_obj_set_style_text_color(o, OriginalStyle() ? c : lv_color_black(), s);
    }
    void lv_obj_set_style_line_color(lv_obj_t* o, lv_color_t c, lv_style_selector_t s) {
        ::lv_obj_set_style_line_color(o, OriginalStyle() ? c : lv_color_black(), s);
    }
    void lv_obj_set_style_bg_color(lv_obj_t* o, lv_color_t c, lv_style_selector_t s) {
        if (!OriginalStyle() && lv_color_eq(c, lv_color_hex(0x386BFF)))
            c = lv_color_hex(0xCBD5E1);
        ::lv_obj_set_style_bg_color(o, c, s);
    }
    void lv_obj_set_style_text_font(lv_obj_t* o, const lv_font_t* f, lv_style_selector_t s) {
        if (OriginalStyle() || f != LV_FONT_DEFAULT)
            ::lv_obj_set_style_text_font(o, f, s);
    }
    void lv_image_set_src(lv_obj_t* o, const void* source) {
        ::lv_image_set_src(o, source);
        if (pixels_ != 240 && !Centered()) {
            ::lv_image_set_scale(o, pixels_ * 256 / 240);
            ::lv_image_set_antialias(o, true);
        }
    }

private:
    int pixels_;
    bool centered_;
};
}  // namespace sparkbot
