#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t s31_display_init(void);
// Leave the backlight off when a caller will hand it to a PWM driver.
// The no-argument initializer retains the expression firmware's full-on
// default.
esp_err_t s31_display_init_with_backlight(bool enable_backlight);
esp_err_t s31_display_play(size_t index);
esp_err_t s31_display_play_mode(size_t index, bool repeat);
esp_err_t s31_display_set_emotion(const char *emotion);
// Pause animation and blank the panel; keep the shared LCD/SD rail powered.
esp_err_t s31_display_set_power_save(bool on);
size_t s31_display_expression_count(void);
const char *s31_display_expression_name(size_t index);
uint32_t s31_display_flush_count(void);
// LVGL learning pages use the existing Emote renderer and its LCD DMA
// completion path.
esp_err_t s31_display_submit_learning(const uint16_t *pixels, size_t width,
                                      size_t height);
esp_err_t s31_display_clear_learning(void);
uint32_t s31_display_learning_revision(void);
uint32_t s31_display_presented_revision(void);
bool s31_display_has_presented(uint32_t first_revision);
esp_err_t s31_display_copy_snapshot(uint8_t *pixels, size_t bytes);

#ifdef __cplusplus
}
#endif
