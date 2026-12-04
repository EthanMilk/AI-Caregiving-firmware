#include "es8389_audio_codec.h"
#include "checked_codec_io.h"

#include <esp_log.h>
#include <algorithm>
#include <cmath>

static const char TAG[] = "Es8389AudioCodec";

Es8389AudioCodec::Es8389AudioCodec(void* i2c_master_handle, i2c_port_t i2c_port,
                                   int input_sample_rate, int output_sample_rate, gpio_num_t mclk,
                                   gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
                                   gpio_num_t pa_pin, uint8_t es8389_addr, bool use_mclk,
                                   int input_channels, int output_channels) {
    duplex_ = true;                      // 是否双工
    input_reference_ = false;            // 是否使用参考输入，实现回声消除
    input_channels_ = input_channels;    // 输入通道数
    output_channels_ = output_channels;  // 输出通道数
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    input_gain_ = 40;
    pa_pin_ = pa_pin;
    if (pa_pin_ != GPIO_NUM_NC) {
        ESP_ERROR_CHECK(gpio_set_level(pa_pin_, 0));
        const gpio_config_t pa_config = {
            .pin_bit_mask = 1ULL << pa_pin_,
            .mode = GPIO_MODE_INPUT_OUTPUT,
        };
        ESP_ERROR_CHECK(gpio_config(&pa_config));
    }
    CreateDuplexChannels(mclk, bclk, ws, dout, din);

    // Do initialize of related interface: data_if, ctrl_if and gpio_if
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = rx_handle_,
        .tx_handle = tx_handle_,
    };
    data_if_ = audio_codec_new_i2s_data(&i2s_cfg);
    assert(data_if_ != NULL);

    // Output
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = i2c_port,
        .addr = es8389_addr,
        .bus_handle = i2c_master_handle,
    };
    ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(ctrl_if_ != NULL);
    checked_io_ = std::make_unique<CheckedCodecIo>(ctrl_if_, data_if_);

    gpio_if_ = audio_codec_new_gpio();
    assert(gpio_if_ != NULL);

    es8389_codec_cfg_t es8389_cfg = {};
    es8389_cfg.ctrl_if = checked_io_->control();
    es8389_cfg.gpio_if = gpio_if_;
    es8389_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
    // Only this wrapper owns the PA. Enabling the shared codec for microphone
    // capture must never enable the speaker amplifier.
    es8389_cfg.pa_pin = GPIO_NUM_NC;
    es8389_cfg.use_mclk = use_mclk;
    // Capture does not use the DAC reference. In SCLK mode this also selects
    // the clock coefficients for our two 16-bit I2S slots (32 BCLKs per frame).
    es8389_cfg.no_dac_ref = !input_reference_;
    es8389_cfg.hw_gain.pa_voltage = 5.0;
    es8389_cfg.hw_gain.codec_dac_voltage = 3.3;
    codec_if_ = es8389_codec_new(&es8389_cfg);
    CheckOperation(codec_if_ ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_DRV_ERR, "initialize codec");
    assert(codec_if_ != NULL);

    esp_codec_dev_cfg_t outdev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = codec_if_,
        .data_if = checked_io_->data(),
    };
    output_dev_ = esp_codec_dev_new(&outdev_cfg);
    assert(output_dev_ != NULL);

    esp_codec_dev_cfg_t indev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = codec_if_,
        .data_if = checked_io_->data(),
    };
    input_dev_ = esp_codec_dev_new(&indev_cfg);
    assert(input_dev_ != NULL);
    CheckOperation(esp_codec_set_disable_when_closed(output_dev_, false), "retain output codec");
    CheckOperation(esp_codec_set_disable_when_closed(input_dev_, false), "retain input codec");
    ESP_LOGI(TAG, "Es8389AudioCodec initialized; PA owned by output; DAC reference disabled");
}

void Es8389AudioCodec::CheckOperation(int result, const char* operation) {
    int status = checked_io_->Result(result);
    if (status != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "%s failed: codec=%d, interface=%d", operation, result,
                 checked_io_->Result());
        ESP_ERROR_CHECK(ESP_FAIL);
    }
}

Es8389AudioCodec::~Es8389AudioCodec() {
    ESP_ERROR_CHECK(esp_codec_dev_close(output_dev_));
    esp_codec_dev_delete(output_dev_);
    ESP_ERROR_CHECK(esp_codec_dev_close(input_dev_));
    esp_codec_dev_delete(input_dev_);

    audio_codec_delete_codec_if(codec_if_);
    audio_codec_delete_ctrl_if(ctrl_if_);
    audio_codec_delete_gpio_if(gpio_if_);
    audio_codec_delete_data_if(data_if_);
}

void Es8389AudioCodec::CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws,
                                            gpio_num_t dout, gpio_num_t din) {
    assert(input_sample_rate_ == output_sample_rate_);

    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = 6,
        .dma_frame_num = 240,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle_, &rx_handle_));

    i2s_std_config_t std_cfg = {
        .clk_cfg =
            {
                .sample_rate_hz = (uint32_t)output_sample_rate_,
                .clk_src = I2S_CLK_SRC_DEFAULT,
#if SOC_I2S_HW_VERSION_2
                .ext_clk_freq_hz = 0,
#endif
                .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            },
        .slot_cfg = {.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
                     .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
                     .slot_mode = I2S_SLOT_MODE_STEREO,
                     .slot_mask = I2S_STD_SLOT_BOTH,
                     .ws_width = I2S_DATA_BIT_WIDTH_16BIT,
                     .ws_pol = false,
                     .bit_shift = true,
                     .left_align = true,
                     .big_endian = false,
                     .bit_order_lsb = false},
        .gpio_cfg = {.mclk = mclk,
                     .bclk = bclk,
                     .ws = ws,
                     .dout = dout,
                     .din = din,
                     .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false}}};

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_handle_));
    ESP_LOGI(TAG, "Duplex channels created");
}

void Es8389AudioCodec::SetOutputVolume(int volume) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    checked_io_->Reset();
    CheckOperation(esp_codec_dev_set_out_vol(output_dev_, volume), "set output volume");
    AudioCodec::SetOutputVolume(volume);
}

void Es8389AudioCodec::SetInputGain(float gain) {
    if (!std::isfinite(gain)) {
        return;
    }
    gain = std::clamp(gain, 3.5f, 36.5f);
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (input_enabled_) {
        checked_io_->Reset();
        int modes[2] = {};
        for (int i = 0; i < 2; ++i) {
            CheckOperation(esp_codec_dev_read_reg(input_dev_, 0x72 + i, &modes[i]),
                           "read PGA input mode");
        }
        CheckOperation(esp_codec_dev_set_in_gain(input_dev_, gain), "set live input gain");
        // The vendor gain setter also writes input selection/LSE/polarity.
        // Preserve the board's input wiring while accepting its PGA gain nibble.
        for (int i = 0; i < 2; ++i) {
            int value = 0;
            CheckOperation(esp_codec_dev_read_reg(input_dev_, 0x72 + i, &value), "read PGA gain");
            value = (value & 0x0f) | (modes[i] & 0xf0);
            CheckOperation(esp_codec_dev_write_reg(input_dev_, 0x72 + i, value),
                           "restore PGA input mode");
            int actual = 0;
            CheckOperation(esp_codec_dev_read_reg(input_dev_, 0x72 + i, &actual),
                           "verify PGA input mode");
            CheckOperation(actual == value ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_WRONG_STATE,
                           "verify live input gain");
            ESP_LOGI(TAG, "PGA register 0x%02x=0x%02x", 0x72 + i, actual);
        }
    }
    AudioCodec::SetInputGain(gain);
}

void Es8389AudioCodec::SetDacMute(bool mute) {
    // esp_codec_dev 1.6.2's ES8389 mute callback writes ADC register 0x20.
    // DAC serial-port mute is in 0x40; preserve the format/word-length bits.
    int value = 0;
    CheckOperation(esp_codec_dev_read_reg(output_dev_, 0x40, &value), "read DAC mute");
    value = (value & ~0x03) | (mute ? 0x03 : 0);
    CheckOperation(esp_codec_dev_write_reg(output_dev_, 0x40, value), "set DAC mute");
}

void Es8389AudioCodec::LogDiagnostics() {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    checked_io_->Reset();
    ESP_LOGI(TAG, "Diagnostics: input=%d output=%d PA_GPIO%d=%d volume=%d", input_enabled_,
             output_enabled_, pa_pin_, pa_pin_ == GPIO_NUM_NC ? -1 : gpio_get_level(pa_pin_),
             output_volume_);
    for (int reg : {0x00, 0x01, 0x02, 0x03, 0x05, 0x08, 0x09, 0x0a, 0x20, 0x27, 0x40, 0x46,
                    0x47, 0x61, 0x62, 0x64, 0x69, 0x72, 0x73, 0xf0, 0xf1, 0xfd, 0xfe}) {
        int value = 0;
        CheckOperation(esp_codec_dev_read_reg(output_dev_, reg, &value),
                       "read diagnostic register");
        ESP_LOGI(TAG, "Register 0x%02x=0x%02x", reg, value);
    }
}

void Es8389AudioCodec::SetInputSingleEnded(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    checked_io_->Reset();
    int value = 0;
    CheckOperation(esp_codec_dev_read_reg(input_dev_, 0x72, &value), "read microphone input mode");
    // LSE is bit 6. Keep LINSEL and the PGA gain already selected by the driver.
    value = (value & ~0x40) | (enable ? 0x40 : 0);
    CheckOperation(esp_codec_dev_write_reg(input_dev_, 0x72, value), "set microphone input mode");
    ESP_LOGI(TAG, "MIC1 input mode: %s; register 0x72=0x%02x",
             enable ? "single-ended" : "differential", value);
}

void Es8389AudioCodec::SetInputDigitalGain(int gain_db) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    checked_io_->Reset();
    // ADC1 volume: 0xBF is 0dB and each register step adds 0.5dB.
    // The S31 default remains +12dB. Local differential-input calibration may
    // use the register's full +32dB range before AFE/Opus quantization.
    gain_db = std::clamp(gain_db, 0, 32);
    int value = 0xbf + 2 * gain_db;
    CheckOperation(esp_codec_dev_write_reg(input_dev_, 0x27, value), "set ADC digital gain");
    int actual = 0;
    CheckOperation(esp_codec_dev_read_reg(input_dev_, 0x27, &actual), "read ADC digital gain");
    CheckOperation(actual == value ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_WRONG_STATE,
                   "verify ADC digital gain");
    ESP_LOGI(TAG, "ADC1 digital gain=%ddB; register 0x27=0x%02x", gain_db, actual);
}

void Es8389AudioCodec::SelectInputMicrophone(int microphone) {
    if (microphone != 1 && microphone != 2) {
        return;
    }
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    checked_io_->Reset();
    int value = 0;
    CheckOperation(esp_codec_dev_read_reg(input_dev_, 0x72, &value), "read microphone selector");
    // ADC1 can select single-ended MIC1P (101) or MIC2P (110). Preserve
    // polarity and PGA gain, and never change the ADC2 or DAC paths.
    value = (value & ~0x70) | (microphone == 1 ? 0x50 : 0x60);
    CheckOperation(esp_codec_dev_write_reg(input_dev_, 0x72, value), "select microphone");
    int actual = 0;
    CheckOperation(esp_codec_dev_read_reg(input_dev_, 0x72, &actual),
                   "read back microphone selector");
    CheckOperation(actual == value ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_WRONG_STATE,
                   "verify microphone selector");
    ESP_LOGI(TAG, "ADC1 microphone=MIC%dP; register 0x72=0x%02x", microphone, actual);
}

void Es8389AudioCodec::EnableInput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (enable == input_enabled_) {
        return;
    }
    checked_io_->Reset();
    if (enable) {
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16,
            .channel = (uint8_t)input_channels_,
            .channel_mask = 0,
            .sample_rate = (uint32_t)input_sample_rate_,
            .mclk_multiple = 0,
        };
        CheckOperation(esp_codec_dev_open(input_dev_, &fs), "open input");
        CheckOperation(esp_codec_dev_set_in_gain(input_dev_, input_gain_), "set input gain");
    } else {
        CheckOperation(esp_codec_dev_close(input_dev_), "close input");
    }
    AudioCodec::EnableInput(enable);
}

void Es8389AudioCodec::EnableOutput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (enable == output_enabled_) {
        return;
    }
    checked_io_->Reset();
    if (enable) {
        if (!output_device_opened_) {
            // 播放 16bit，声道数跟随 output_channels_
            esp_codec_dev_sample_info_t fs = {
                .bits_per_sample = 16,
                .channel = (uint8_t)output_channels_,
                .channel_mask = 0,
                .sample_rate = (uint32_t)output_sample_rate_,
                .mclk_multiple = 0,
            };
            CheckOperation(esp_codec_dev_open(output_dev_, &fs), "open output");
            output_device_opened_ = true;
        }
        CheckOperation(esp_codec_dev_set_out_vol(output_dev_, output_volume_), "set output volume");
        SetDacMute(false);
        if (pa_pin_ != GPIO_NUM_NC) {
            ESP_ERROR_CHECK(gpio_set_level(pa_pin_, 1));
        }
    } else {
        // Keep the ES8389 TX data interface open. On ESP32-S3 the RX channel
        // uses the paired TX channel as its clock source, and reopening TX via
        // esp_codec_dev after it has been closed can leave the IDF 6 duplex
        // channel silent even though esp_codec_dev_open reports success.
        // Muting preserves the logical power state without reconfiguring I2S.
        if (output_device_opened_) {
            SetDacMute(true);
        }
        if (pa_pin_ != GPIO_NUM_NC) {
            ESP_ERROR_CHECK(gpio_set_level(pa_pin_, 0));
        }
    }
    AudioCodec::EnableOutput(enable);
    ESP_LOGI(TAG, "PA %s; capture=%d; TX clock retained", enable ? "on" : "off", input_enabled_);
}

int Es8389AudioCodec::Read(int16_t* dest, int samples) {
    if (!input_enabled_ || samples <= 0) {
        return 0;
    }
    int ret = esp_codec_dev_read(input_dev_, (void*)dest, samples * sizeof(int16_t));
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to read audio: %d", ret);
        return 0;
    }
    return samples;
}

int Es8389AudioCodec::Write(const int16_t* data, int samples) {
    if (!output_enabled_ || samples <= 0) {
        return 0;
    }
    int ret;
    if (output_channels_ > 1) {
        // xiaozhi 全链路产出单声道 PCM；双声道输出时复制到 L/R 两路，
        // 否则样本数不匹配会导致 I2S 欠载/杂音。
        std::vector<int16_t> stereo(static_cast<size_t>(samples) * output_channels_);
        for (int i = 0; i < samples; ++i) {
            for (int c = 0; c < output_channels_; ++c) {
                stereo[static_cast<size_t>(i) * output_channels_ + c] = data[i];
            }
        }
        ret = esp_codec_dev_write(output_dev_, stereo.data(), stereo.size() * sizeof(int16_t));
    } else {
        ret = esp_codec_dev_write(output_dev_, (void*)data, samples * sizeof(int16_t));
    }
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to write audio: %d", ret);
        return 0;
    }
    return samples;
}
