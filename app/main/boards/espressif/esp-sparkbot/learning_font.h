#pragma once
#include "learning_font_data.h"
#include "learning_font_large_data.h"

namespace sparkbot {
inline const lv_font_t* LearningPhoneticFont(bool large) {
    return large ? &learning_phonetic_large_font : &learning_phonetic_font;
}
}  // namespace sparkbot
