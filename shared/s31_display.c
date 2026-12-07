// Project-owned glue for ESP-IDF's LCD driver and Espressif Emote GFX.
#include "s31_display.h"
#include "assets_index.h"
#include "s31_board.h"
#include "s31_panel_commands.h"

#include "core/gfx_core.h"
#include "core/gfx_disp.h"
#include "core/gfx_obj.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st77916.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "widget/gfx_anim.h"
#include "widget/gfx_img.h"
#include <string.h>

static const char *TAG = "s31_display";
static const uint8_t *bundle;
static esp_partition_mmap_handle_t bundle_mapping;
static esp_lcd_panel_handle_t panel;
static gfx_handle_t graphics;
static gfx_disp_t *display;
static gfx_obj_t *animation;
static uint32_t flushes;
static bool power_save;
static gfx_obj_t *learning_image;
static gfx_image_dsc_t learning_descriptor;
static uint16_t *learning_pixels;
static uint8_t *capture_pixels;
static bool learning_active;
static uint32_t learning_revision;
static uint32_t presented_revision;
static uint32_t pending_revision;
static bool pending_last_strip;
static bool capture_ready;

static bool flush_done(esp_lcd_panel_io_handle_t io,
                       esp_lcd_panel_io_event_data_t *event, void *context) {
  (void)io;
  (void)event;
  __atomic_add_fetch(&flushes, 1, __ATOMIC_RELAXED);
  if (__atomic_load_n(&pending_last_strip, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&presented_revision,
                     __atomic_load_n(&pending_revision, __ATOMIC_RELAXED),
                     __ATOMIC_RELEASE);
    __atomic_store_n(&capture_ready, true, __ATOMIC_RELEASE);
  }
  gfx_disp_flush_ready((gfx_disp_t *)context, true);
  return false;
}

static void flush_pixels(gfx_disp_t *disp, int x1, int y1, int x2, int y2,
                         const void *pixels) {
  __atomic_store_n(&capture_ready, false, __ATOMIC_RELEASE);
  __atomic_store_n(&pending_revision,
                   learning_active ? s31_display_learning_revision() : 0,
                   __ATOMIC_RELAXED);
  __atomic_store_n(&pending_last_strip, y2 == S31_LCD_HEIGHT, __ATOMIC_RELEASE);
  if (capture_pixels && x1 >= 0 && y1 >= 0 && x2 <= S31_LCD_WIDTH &&
      y2 <= S31_LCD_HEIGHT) {
    for (int y = y1; y < y2; ++y) {
      memcpy(capture_pixels + (y * S31_LCD_WIDTH + x1) * 2,
             (const uint8_t *)pixels + (y - y1) * (x2 - x1) * 2, (x2 - x1) * 2);
    }
  }
  esp_err_t result = esp_lcd_panel_draw_bitmap(panel, x1, y1, x2, y2, pixels);
  if (result != ESP_OK) {
    ESP_LOGE(TAG, "LCD transfer failed: %s", esp_err_to_name(result));
    gfx_disp_flush_ready(disp, false);
  }
}

static esp_err_t mount_bundle(void) {
  const esp_partition_t *partition = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "emote_gen");
  ESP_RETURN_ON_FALSE(partition, ESP_ERR_NOT_FOUND, TAG,
                      "Missing emote_gen partition");
  ESP_RETURN_ON_FALSE(partition->size >= 32u + S31_BUNDLE_DATA_LENGTH,
                      ESP_ERR_INVALID_SIZE, TAG,
                      "Expression partition is too small");
  ESP_RETURN_ON_ERROR(
      esp_partition_mmap(partition, 0, partition->size, ESP_PARTITION_MMAP_DATA,
                         (const void **)&bundle, &bundle_mapping),
      TAG, "Map expressions");
  ESP_RETURN_ON_FALSE(memcmp(bundle, "MMAP", 4) == 0, ESP_ERR_INVALID_RESPONSE,
                      TAG, "Invalid expression header");
  uint32_t checksum = 0;
  for (size_t i = 32; i < 32u + S31_BUNDLE_DATA_LENGTH; ++i) {
    checksum += bundle[i];
  }
  ESP_RETURN_ON_FALSE((checksum & 0xffffu) == S31_BUNDLE_CHECKSUM,
                      ESP_ERR_INVALID_CRC, TAG, "Expression checksum mismatch");
  ESP_LOGI(TAG, "Verified and mapped %u expressions",
           (unsigned)s31_display_expression_count());
  return ESP_OK;
}

esp_err_t s31_display_init(void) {
  return s31_display_init_with_backlight(true);
}

esp_err_t s31_display_init_with_backlight(bool enable_backlight) {
  ESP_RETURN_ON_FALSE(!graphics, ESP_ERR_INVALID_STATE, TAG,
                      "Display already initialized");
  // Preload safe levels before enabling output, including on a warm restart.
  ESP_RETURN_ON_ERROR(gpio_set_level(S31_LCD_BACKLIGHT, 0), TAG,
                      "Backlight off");
  ESP_RETURN_ON_ERROR(gpio_set_level(S31_LCD_POWER, S31_LCD_POWER_ON), TAG,
                      "LCD power on");
  gpio_config_t outputs = {
      .pin_bit_mask = (1ULL << S31_LCD_POWER) | (1ULL << S31_LCD_BACKLIGHT),
      .mode = GPIO_MODE_OUTPUT,
  };
  ESP_RETURN_ON_ERROR(gpio_config(&outputs), TAG, "Configure LCD power");
  vTaskDelay(pdMS_TO_TICKS(30));
  const spi_bus_config_t bus = {
      .mosi_io_num = S31_LCD_DATA0,
      .miso_io_num = S31_LCD_DATA1,
      .sclk_io_num = S31_LCD_SCLK,
      .quadwp_io_num = S31_LCD_DATA2,
      .quadhd_io_num = S31_LCD_DATA3,
      .max_transfer_sz = S31_LCD_WIDTH * 16 * sizeof(uint16_t),
  };
  ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO), TAG,
                      "Initialize LCD SPI");
  esp_lcd_panel_io_handle_t io = NULL;
  const esp_lcd_panel_io_spi_config_t io_config = {
      .cs_gpio_num = S31_LCD_CS,
      .dc_gpio_num = -1,
      .spi_mode = 0,
      .pclk_hz = 20 * 1000 * 1000,
      .trans_queue_depth = 1,
      .lcd_cmd_bits = 32,
      .lcd_param_bits = 8,
      .flags = {.quad_mode = true},
  };
  ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(
                          (esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_config, &io),
                      TAG, "Create LCD IO");
  const st77916_vendor_config_t vendor = {
      .init_cmds = s31_panel_commands,
      .init_cmds_size =
          sizeof(s31_panel_commands) / sizeof(s31_panel_commands[0]),
      .flags = {.use_qspi_interface = 1},
  };
  const esp_lcd_panel_dev_config_t panel_config = {
      .reset_gpio_num = S31_LCD_RESET,
      .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
      .bits_per_pixel = 16,
      .vendor_config = (void *)&vendor,
  };
  ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st77916(io, &panel_config, &panel), TAG,
                      "Create LCD panel");
  ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), TAG, "Reset LCD");
  ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "Initialize LCD");
  ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(panel, false), TAG,
                      "LCD orientation");
  ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(panel, false, false), TAG,
                      "LCD mirror");
  ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG,
                      "Enable LCD");
  ESP_RETURN_ON_ERROR(mount_bundle(), TAG, "Mount device expressions");
  gfx_core_config_t core = {.fps = 25, .task = GFX_EMOTE_INIT_CONFIG()};
  core.task.task_stack_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  graphics = gfx_emote_init(&core);
  ESP_RETURN_ON_FALSE(graphics, ESP_ERR_NO_MEM, TAG,
                      "Initialize animation renderer");
  const gfx_disp_config_t config = {
      .h_res = S31_LCD_WIDTH,
      .v_res = S31_LCD_HEIGHT,
      .flush_cb = flush_pixels,
      .flags = {.swap = true, .buff_dma = true, .double_buffer = true},
      .buffers = {.buf_pixels = S31_LCD_WIDTH * 16},
  };
  // The renderer must not flush until the LCD completion callback is installed.
  ESP_RETURN_ON_ERROR(gfx_emote_lock(graphics), TAG,
                      "Lock renderer initialization");
  display = gfx_disp_add(graphics, &config);
  if (!display) {
    gfx_emote_unlock(graphics);
    ESP_LOGE(TAG, "Allocate display buffers");
    return ESP_ERR_NO_MEM;
  }
  const esp_lcd_panel_io_callbacks_t callbacks = {.on_color_trans_done =
                                                      flush_done};
  esp_err_t callback_result =
      esp_lcd_panel_io_register_event_callbacks(io, &callbacks, display);
  if (callback_result != ESP_OK) {
    gfx_emote_unlock(graphics);
    return callback_result;
  }
  animation = gfx_anim_create(display);
  gfx_emote_unlock(graphics);
  ESP_RETURN_ON_FALSE(animation, ESP_ERR_NO_MEM, TAG,
                      "Create animation object");
  if (enable_backlight) {
    ESP_RETURN_ON_ERROR(gpio_set_level(S31_LCD_BACKLIGHT, 1), TAG,
                        "Backlight on");
  }
  return ESP_OK;
}

size_t s31_display_expression_count(void) {
  return sizeof(s31_expressions) / sizeof(s31_expressions[0]);
}

const char *s31_display_expression_name(size_t index) {
  return index < s31_display_expression_count() ? s31_expressions[index].name
                                                : NULL;
}

esp_err_t s31_display_play(size_t index) {
  return s31_display_play_mode(index, true);
}

esp_err_t s31_display_play_mode(size_t index, bool repeat) {
  if (!animation || index >= s31_display_expression_count()) {
    return ESP_ERR_INVALID_ARG;
  }
  const s31_expression_t *item = &s31_expressions[index];
  ESP_RETURN_ON_ERROR(gfx_emote_lock(graphics), TAG, "Lock expression");
  gfx_anim_stop(animation);
  esp_err_t result =
      gfx_anim_set_src(animation, bundle + item->offset, item->size);
  if (result == ESP_OK) {
    gfx_obj_set_size(animation, S31_LCD_WIDTH, S31_LCD_HEIGHT);
    gfx_obj_set_pos(animation, item->x, item->y);
    gfx_anim_set_auto_mirror(animation, false);
    result = gfx_anim_set_segment(animation, 0, UINT32_MAX, 25, repeat);
  }
  if (result == ESP_OK && !power_save && !learning_active) {
    result = gfx_anim_start(animation);
  }
  gfx_emote_unlock(graphics);
  return result;
}

esp_err_t s31_display_set_power_save(bool on) {
  ESP_RETURN_ON_FALSE(animation && panel, ESP_ERR_INVALID_STATE, TAG,
                      "Display not initialized");
  ESP_RETURN_ON_ERROR(gfx_emote_lock(graphics), TAG,
                      "Lock display power state");
  esp_err_t result = ESP_OK;
  if (on != power_save) {
    if (on) {
      result = gfx_anim_stop(animation);
      if (result == ESP_OK) {
        result = esp_lcd_panel_disp_on_off(panel, false);
      }
      if (result != ESP_OK) {
        gfx_anim_start(animation);
      }
    } else {
      result = esp_lcd_panel_disp_on_off(panel, true);
      if (result == ESP_OK && !learning_active) {
        result = gfx_anim_start(animation);
      }
    }
    if (result == ESP_OK) {
      power_save = on;
      ESP_LOGI(TAG, "Power save %s; LCD/SD rail retained", on ? "on" : "off");
    }
  }
  gfx_emote_unlock(graphics);
  return result;
}

esp_err_t s31_display_set_emotion(const char *emotion) {
  if (!emotion) {
    return ESP_ERR_INVALID_ARG;
  }
  const struct {
    const char *emotion;
    const char *prefix;
  } mappings[] = {
      {"angry", "angry"},         {"sad", "sad"},
      {"crying", "cry"},          {"sleepy", "asleep"},
      {"thinking", "ponder"},     {"confused", "question"},
      {"surprised", "shocked"},   {"shocked", "shocked"},
      {"embarrassed", "shy"},     {"laughing", "laugh"},
      {"funny", "snigger"},       {"delicious", "yummy"},
      {"confident", "confident"}, {"relaxed", "leisure"},
  };
  const char *prefix = "smile_05s";
  for (size_t i = 0; i < sizeof(mappings) / sizeof(mappings[0]); ++i) {
    if (strcmp(emotion, mappings[i].emotion) == 0) {
      prefix = mappings[i].prefix;
      break;
    }
  }
  for (size_t i = 0; i < s31_display_expression_count(); ++i) {
    if (strncmp(s31_expressions[i].name, prefix, strlen(prefix)) == 0) {
      return s31_display_play(i);
    }
  }
  return ESP_ERR_NOT_FOUND;
}

uint32_t s31_display_flush_count(void) {
  return __atomic_load_n(&flushes, __ATOMIC_RELAXED);
}

esp_err_t s31_display_submit_learning(const uint16_t *pixels, size_t width,
                                      size_t height) {
  ESP_RETURN_ON_FALSE(pixels && width > 0 && height > 0 &&
                          width <= S31_LCD_WIDTH && height <= S31_LCD_HEIGHT &&
                          graphics && display,
                      ESP_ERR_INVALID_ARG, TAG, "Invalid learning frame");
  ESP_RETURN_ON_ERROR(gfx_emote_lock(graphics), TAG, "Lock learning frame");
  const size_t bytes = S31_LCD_WIDTH * S31_LCD_HEIGHT * sizeof(uint16_t);
  if (!learning_pixels)
    learning_pixels =
        heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!capture_pixels)
    capture_pixels =
        heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!learning_pixels || !capture_pixels) {
    gfx_emote_unlock(graphics);
    return ESP_ERR_NO_MEM;
  }
  gfx_anim_stop(animation);
  for (size_t y = 0; y < S31_LCD_HEIGHT; ++y) {
    for (size_t x = 0; x < S31_LCD_WIDTH; ++x) {
      // GFX's opaque RGB565 image path copies bytes without applying the
      // display's swap flag. Supply panel-native (big-endian) RGB565 here.
      learning_pixels[y * S31_LCD_WIDTH + x] =
          __builtin_bswap16(pixels[(y * height / S31_LCD_HEIGHT) * width +
                                   x * width / S31_LCD_WIDTH]);
    }
  }
  learning_descriptor.header.magic = C_ARRAY_HEADER_MAGIC;
  learning_descriptor.header.cf = GFX_COLOR_FORMAT_RGB565;
  learning_descriptor.header.w = S31_LCD_WIDTH;
  learning_descriptor.header.h = S31_LCD_HEIGHT;
  learning_descriptor.header.stride = S31_LCD_WIDTH * 2;
  learning_descriptor.data_size = bytes;
  learning_descriptor.data = (const uint8_t *)learning_pixels;
  if (!learning_image)
    learning_image = gfx_img_create(display);
  esp_err_t result = learning_image ? ESP_OK : ESP_ERR_NO_MEM;
  if (result == ESP_OK) {
    gfx_obj_set_visible(learning_image, false);
    const gfx_img_src_t source = {.type = GFX_IMG_SRC_TYPE_IMAGE_DSC,
                                  .data = &learning_descriptor};
    result = gfx_img_set_src_desc(learning_image, &source);
  }
  if (result == ESP_OK) {
    learning_active = true;
    if (__atomic_add_fetch(&learning_revision, 1, __ATOMIC_RELEASE) == 0)
      __atomic_add_fetch(&learning_revision, 1, __ATOMIC_RELEASE);
    gfx_obj_set_pos(learning_image, 0, 0);
    gfx_obj_set_size(learning_image, S31_LCD_WIDTH, S31_LCD_HEIGHT);
    gfx_obj_set_visible(learning_image, true);
  } else if (!power_save) {
    gfx_anim_start(animation);
  }
  gfx_emote_unlock(graphics);
  return result;
}

esp_err_t s31_display_clear_learning(void) {
  ESP_RETURN_ON_FALSE(graphics && animation, ESP_ERR_INVALID_STATE, TAG,
                      "Display not ready");
  ESP_RETURN_ON_ERROR(gfx_emote_lock(graphics), TAG, "Lock learning clear");
  if (learning_image)
    gfx_obj_set_visible(learning_image, false);
  learning_active = false;
  esp_err_t result = power_save ? ESP_OK : gfx_anim_start(animation);
  gfx_emote_unlock(graphics);
  return result;
}

uint32_t s31_display_learning_revision(void) {
  return __atomic_load_n(&learning_revision, __ATOMIC_ACQUIRE);
}
uint32_t s31_display_presented_revision(void) {
  return __atomic_load_n(&presented_revision, __ATOMIC_ACQUIRE);
}
bool s31_display_has_presented(uint32_t first_revision) {
  return first_revision != 0 &&
         (int32_t)(s31_display_presented_revision() - first_revision) >= 0;
}
esp_err_t s31_display_copy_snapshot(uint8_t *pixels, size_t bytes) {
  ESP_RETURN_ON_FALSE(pixels && bytes == S31_LCD_WIDTH * S31_LCD_HEIGHT * 2 &&
                          graphics,
                      ESP_ERR_INVALID_ARG, TAG, "Invalid snapshot buffer");
  ESP_RETURN_ON_ERROR(gfx_emote_lock(graphics), TAG, "Lock LCD snapshot");
  // GFX holds this lock through final DMA completion. The mirror records the
  // bytes sent to the panel, not an optical readback of the physical screen.
  bool ready =
      capture_pixels && __atomic_load_n(&capture_ready, __ATOMIC_ACQUIRE);
  if (ready) {
    // JPEG encoders expect CPU-native little-endian RGB565. The SPI mirror
    // stores panel-native big-endian RGB565, including animation frames.
    for (size_t i = 0; i < bytes; i += 2) {
      pixels[i] = capture_pixels[i + 1];
      pixels[i + 1] = capture_pixels[i];
    }
  }
  gfx_emote_unlock(graphics);
  return ready ? ESP_OK : ESP_ERR_INVALID_STATE;
}
