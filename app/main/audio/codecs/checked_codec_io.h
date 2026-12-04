#pragma once

#include <audio_codec_ctrl_if.h>
#include <audio_codec_data_if.h>
#include <atomic>

// Retain interface failures that esp_codec_dev or a codec's set_fs/set_vol may
// discard. Control transactions are serialized by the owning codec's mutex.
// PCM read/write failures are returned directly and do not contaminate a
// concurrent control transaction.
class CheckedCodecIo : public audio_codec_ctrl_if_t, public audio_codec_data_if_t {
    const audio_codec_ctrl_if_t* ctrl_;
    const audio_codec_data_if_t* data_;
    mutable std::atomic<int> error_{ESP_CODEC_DEV_OK};

    int Remember(int result) const {
        if (result != ESP_CODEC_DEV_OK) {
            int expected = ESP_CODEC_DEV_OK;
            error_.compare_exchange_strong(expected, result);
        }
        return result;
    }

public:
    CheckedCodecIo(const audio_codec_ctrl_if_t* ctrl, const audio_codec_data_if_t* data)
        : ctrl_(ctrl), data_(data) {
        auto& c = static_cast<audio_codec_ctrl_if_t&>(*this);
        c = {};
        c.open = [](const audio_codec_ctrl_if_t* h, void* cfg, int size) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->Remember(self->ctrl_->open ? self->ctrl_->open(self->ctrl_, cfg, size)
                                                    : ESP_CODEC_DEV_NOT_SUPPORT);
        };
        c.is_open = [](const audio_codec_ctrl_if_t* h) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->ctrl_->is_open && self->ctrl_->is_open(self->ctrl_);
        };
        c.read_reg = [](const audio_codec_ctrl_if_t* h, int reg, int reg_len, void* value,
                        int size) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->Remember(
                self->ctrl_->read_reg
                    ? self->ctrl_->read_reg(self->ctrl_, reg, reg_len, value, size)
                    : ESP_CODEC_DEV_NOT_SUPPORT);
        };
        c.write_reg = [](const audio_codec_ctrl_if_t* h, int reg, int reg_len, void* value,
                         int size) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->Remember(
                self->ctrl_->write_reg
                    ? self->ctrl_->write_reg(self->ctrl_, reg, reg_len, value, size)
                    : ESP_CODEC_DEV_NOT_SUPPORT);
        };
        c.get_info = [](const audio_codec_ctrl_if_t* h, audio_codec_ctrl_info_t* info) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->Remember(self->ctrl_->get_info ? self->ctrl_->get_info(self->ctrl_, info)
                                                        : ESP_CODEC_DEV_NOT_SUPPORT);
        };
        c.close = [](const audio_codec_ctrl_if_t* h) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->Remember(self->ctrl_->close ? self->ctrl_->close(self->ctrl_)
                                                     : ESP_CODEC_DEV_OK);
        };

        auto& d = static_cast<audio_codec_data_if_t&>(*this);
        d = {};
        d.open = [](const audio_codec_data_if_t* h, void* cfg, int size) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->Remember(self->data_->open ? self->data_->open(self->data_, cfg, size)
                                                    : ESP_CODEC_DEV_NOT_SUPPORT);
        };
        d.is_open = [](const audio_codec_data_if_t* h) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->data_->is_open && self->data_->is_open(self->data_);
        };
        d.enable = [](const audio_codec_data_if_t* h, esp_codec_dev_type_t type, bool on) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->Remember(self->data_->enable ? self->data_->enable(self->data_, type, on)
                                                      : ESP_CODEC_DEV_NOT_SUPPORT);
        };
        d.set_fmt = [](const audio_codec_data_if_t* h, esp_codec_dev_type_t type,
                       esp_codec_dev_sample_info_t* fs) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->Remember(self->data_->set_fmt ? self->data_->set_fmt(self->data_, type, fs)
                                                       : ESP_CODEC_DEV_NOT_SUPPORT);
        };
        d.read = [](const audio_codec_data_if_t* h, uint8_t* pcm, int size) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->data_->read ? self->data_->read(self->data_, pcm, size)
                                     : ESP_CODEC_DEV_NOT_SUPPORT;
        };
        d.write = [](const audio_codec_data_if_t* h, uint8_t* pcm, int size) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->data_->write ? self->data_->write(self->data_, pcm, size)
                                      : ESP_CODEC_DEV_NOT_SUPPORT;
        };
        d.close = [](const audio_codec_data_if_t* h) {
            auto* self = static_cast<const CheckedCodecIo*>(h);
            return self->Remember(self->data_->close ? self->data_->close(self->data_)
                                                     : ESP_CODEC_DEV_OK);
        };
    }

    const audio_codec_ctrl_if_t* control() const { return this; }
    const audio_codec_data_if_t* data() const { return this; }
    void Reset() { error_.store(ESP_CODEC_DEV_OK); }
    int Result(int result = ESP_CODEC_DEV_OK) const {
        return result == ESP_CODEC_DEV_OK ? error_.load() : result;
    }
};
