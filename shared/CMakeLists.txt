set(S31_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
execute_process(COMMAND "${PYTHON}" "${S31_ROOT}/tools/prepare_assets.py"
                --header "${CMAKE_CURRENT_BINARY_DIR}/assets_index.h"
                RESULT_VARIABLE assets_result)
if(NOT assets_result EQUAL 0)
    message(FATAL_ERROR "Device expression bundle failed validation")
endif()
idf_component_register(SRCS "s31_display.c"
    INCLUDE_DIRS "include" "${CMAKE_CURRENT_BINARY_DIR}"
    REQUIRES esp_lcd esp_driver_spi esp_driver_gpio esp_partition esp_timer
             espressif__esp_lcd_st77916 espressif2022__esp_emote_gfx)
if(NOT CMAKE_BUILD_EARLY_EXPANSION AND
   EXISTS "${S31_ROOT}/assets/emote_gen.bin" AND
   (CMAKE_PROJECT_NAME STREQUAL "s31_emote_loop" OR CONFIG_BOARD_TYPE_ESP_VOCAT_S31))
    esptool_py_flash_to_partition(flash "emote_gen" "${S31_ROOT}/assets/emote_gen.bin")
endif()
