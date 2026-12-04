#include "s31_camera.h"

#include <linux/videodev2.h>

#include "board.h"
#include "config.h"
#include "display/display.h"
#include "display/lvgl_display/lvgl_image.h"
#include "jpg/image_to_jpeg.h"
#include "s31_learning_display.h"
#include "system_info.h"

#include <driver/gpio.h>
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
#include <driver/parlio_rx.h>
#include <driver/pulse_cnt.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_rom_sys.h>
#include <hal/dma_types.h>
#endif
#include <esp_cache.h>
#include <esp_cam_sensor_xclk.h>
#include <esp_heap_caps.h>
#include <esp_imgfx_color_convert.h>
#include <esp_log.h>
#include <esp_private/esp_gpio_reserve.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_video_device.h>
#include <esp_video_init.h>
#include <esp_video_ioctl.h>
#include <cJSON.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <soc/gpio_sig_map.h>
#include <soc/io_mux_reg.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

namespace {
constexpr const char* kTag = "S31Camera";
constexpr uint8_t kAddress = 0x68;
constexpr size_t kWidth = 640, kHeight = 480;
constexpr size_t kNativeWidth = 1280, kNativeHeight = 720;
constexpr unsigned kXclkHz = 20000000, kSlowReferenceXclkHz = 8000000;
constexpr unsigned kSlowInputWindowUs = 450000;
constexpr gpio_num_t kDvpPclk = GPIO_NUM_51, kDvpHref = GPIO_NUM_53, kDvpVsync = GPIO_NUM_8;
constexpr gpio_num_t kDvpData[] = {GPIO_NUM_57, GPIO_NUM_49, GPIO_NUM_50, GPIO_NUM_48,
                                   GPIO_NUM_56, GPIO_NUM_55, GPIO_NUM_54, GPIO_NUM_47};
constexpr size_t kJpegLimit = 256 * 1024;

class BorrowedCameraImage final : public LvglImage {
public:
    BorrowedCameraImage(const uint8_t* pixels, size_t bytes) {
        image_.header.magic = LV_IMAGE_HEADER_MAGIC;
        image_.header.cf = LV_COLOR_FORMAT_RGB565;
        image_.header.w = kWidth;
        image_.header.h = kHeight;
        image_.header.stride = kWidth * 2;
        image_.data = pixels;
        image_.data_size = bytes;
    }
    const lv_img_dsc_t* image_dsc() const override { return &image_; }

private:
    lv_img_dsc_t image_{};
};
#if CONFIG_S31_CAMERA_ELECTRICAL_VERIFIED
constexpr bool kElectricalVerified = true;
#else
constexpr bool kElectricalVerified = false;
#endif
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
constexpr bool kReferenceBench = true;
#else
constexpr bool kReferenceBench = false;
#endif
std::atomic<bool> gIdentityProbeExpired{false};
std::atomic<bool> gLivePreviewExpired{false};
std::atomic<unsigned> gLivePipeline{0};

esp_cam_sensor_xclk_config_t CameraClockConfig(unsigned xclk_hz = kXclkHz) {
    return {.ledc_cfg = {
                // Backlight owns timer/channel 0.
                .timer = LEDC_TIMER_3,
                .clk_cfg = LEDC_AUTO_CLK,
                .channel = LEDC_CHANNEL_7,
                .xclk_freq_hz = xclk_hz,
                .xclk_pin = CAMERA_XCLK_GPIO,
            }};
}

esp_err_t ParkCameraClock() {
    // Public GPIO APIs force GPIO OE control even if the clock driver still
    // reserves the pin. gpio_config() may silently skip a reserved pin.
    esp_err_t result = gpio_output_disable(CAMERA_XCLK_GPIO);
    if (result != ESP_OK)
        return result;
    if ((result = gpio_pullup_dis(CAMERA_XCLK_GPIO)) != ESP_OK ||
        (result = gpio_pulldown_dis(CAMERA_XCLK_GPIO)) != ESP_OK)
        return result;
    return gpio_input_enable(CAMERA_XCLK_GPIO);
}

const char* DescribeClockDrive(const gpio_io_config_t& clock) {
    if (clock.fun_sel != PIN_FUNC_GPIO)
        return "iomux_controlled";
    // SIG_GPIO_OUT_IDX uses the GPIO OE register even if the generic
    // peripheral-OE selector is set. It is not a camera clock connection.
    if (clock.sig_out != SIG_GPIO_OUT_IDX && clock.oe_ctrl_by_periph)
        return "peripheral_controlled";
    return clock.oe ? "gpio_output_enabled" : "gpio_output_disabled";
}

// This video session is destroyed before the enclosing clock/power session.
// The borrowed audio I2C bus is never deleted.
struct CaptureSession {
    bool video = false, streaming = false;
    int fd = -1;
    struct Buffer {
        void* data = MAP_FAILED;
        size_t bytes = 0;
    };
    std::array<Buffer, 2> buffers;
    bool StopStreaming() {
        if (streaming) {
            int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            if (ioctl(fd, VIDIOC_STREAMOFF, &type) != 0)
                return false;
            streaming = false;
        }
        return true;
    }
    ~CaptureSession() {
        StopStreaming();
        for (const auto& buffer : buffers) {
            if (buffer.data != MAP_FAILED)
                munmap(buffer.data, buffer.bytes);
        }
        if (fd >= 0)
            close(fd);
        if (video)
            esp_video_deinit_with_flags(ESP_VIDEO_INIT_FLAGS_DVP);
    }
};
struct CameraPowerSession {
    esp_timer_handle_t watchdog = nullptr;
    i2c_master_dev_handle_t device = nullptr;
    esp_cam_sensor_xclk_handle_t clock = nullptr;
    bool clock_attempted = false, clock_started = false;
    ~CameraPowerSession() {
        if (watchdog) {
            // No late timeout may switch off a subsequent camera operation.
            esp_timer_stop_blocking(watchdog, portMAX_DELAY);
        }
        if (clock) {
            // The vendor LEDC handle records its channel only after start
            // succeeds. Stopping an unstarted handle can stop channel 0,
            // which belongs to the display backlight on this board.
            if (clock_started)
                esp_cam_sensor_xclk_stop(clock);
            else if (clock_attempted)
                ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7, 0);
            esp_cam_sensor_xclk_free(clock);
        }
        ParkCameraClock();
        if (clock_attempted)
            esp_gpio_revoke(1ULL << CAMERA_XCLK_GPIO);
        gpio_set_level(CAMERA_POWER_GPIO, CAMERA_POWER_OFF_LEVEL);
        if (device)
            i2c_master_bus_rm_device(device);
        if (watchdog)
            esp_timer_delete(watchdog);
    }
};

#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
bool RenewContinuousCameraWatchdog(esp_timer_handle_t watchdog) {
    if (gLivePreviewExpired.load() || gpio_get_level(CAMERA_POWER_GPIO) != CAMERA_POWER_ON_LEVEL)
        return false;
    const esp_err_t stopped = esp_timer_stop_blocking(watchdog, pdMS_TO_TICKS(100));
    if ((stopped != ESP_OK && stopped != ESP_ERR_INVALID_STATE) || gLivePreviewExpired.load() ||
        gpio_get_level(CAMERA_POWER_GPIO) != CAMERA_POWER_ON_LEVEL)
        return false;
    // Renew only after a validated frame was converted and submitted. An
    // expired watchdog is never revived and power is never re-enabled here.
    return esp_timer_start_once(watchdog, 5000000) == ESP_OK;
}
#endif

bool SensorIoctl(int fd, unsigned long operation, uint32_t command, void* data = nullptr,
                 size_t size = 0) {
    v4l2_ext_control control = {};
    control.id = command;
    control.size = size;
    control.p_u8 = static_cast<uint8_t*>(data);
    v4l2_ext_controls controls = {};
    controls.ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL;
    controls.count = 1;
    controls.controls = &control;
    return ioctl(fd, operation, &controls) == 0;
}

int ReadSensorRegister(int fd, uint16_t address) {
    // The SC101IoT driver's raw register controls take an 8-bit offset.
    esp_cam_sensor_reg_val_t page{0xf0, unsigned(address >> 8)};
    esp_cam_sensor_reg_val_t reg{unsigned(address & 0xff), 0};
    if (!SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_REG, &page, sizeof(page)) ||
        !SensorIoctl(fd, VIDIOC_G_EXT_CTRLS, ESP_CAM_SENSOR_IOC_G_REG, &reg, sizeof(reg)))
        return -1;
    return static_cast<int>(reg.value);
}

bool WriteSensorRegister(int fd, uint16_t address, uint8_t value) {
    esp_cam_sensor_reg_val_t page{0xf0, unsigned(address >> 8)};
    esp_cam_sensor_reg_val_t reg{unsigned(address & 0xff), value};
    return SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_REG, &page, sizeof(page)) &&
           SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_REG, &reg, sizeof(reg));
}

bool ResetSc101(int fd) {
    if (!SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_SW_RESET))
        return false;
    vTaskDelay(pdMS_TO_TICKS(20));
    esp_cam_sensor_id_t id = {};
    const bool read =
        SensorIoctl(fd, VIDIOC_G_EXT_CTRLS, ESP_CAM_SENSOR_IOC_G_CHIP_ID, &id, sizeof(id));
    ESP_LOGI(kTag, "SC101IOT software reset ID=0x%04x read=%d", unsigned(id.pid), read);
    return read && id.pid == 0xda4a;
}

bool EnsureSc101Pclk(int fd) {
    constexpr int pclk_enable = 1 << 3;  // SC101IoT V0.5, table 1-5, register 0x0177.
    const int value = ReadSensorRegister(fd, 0x0177);
    if (value < 0)
        return false;
    if (value & pclk_enable)
        return true;
    ESP_LOGW(kTag, "SC101IOT PCLK disabled after format setup, enabling bit 3 of 0x0177");
    return WriteSensorRegister(fd, 0x0177, value | pclk_enable) &&
           ReadSensorRegister(fd, 0x0177) == (value | pclk_enable);
}

bool SelectNativeSc101Format(int fd, unsigned fps) {
    for (unsigned index = 0; index < 16; ++index) {
        v4l2_sensor_format_enum candidate = {};
        candidate.index = index;
        if (ioctl(fd, VIDIOC_ENUM_SENSOR_FMT, &candidate) != 0)
            break;
        auto& format = candidate.format;
        if (format.port == ESP_CAM_SENSOR_DVP && format.width == kNativeWidth &&
            format.height == kNativeHeight && format.xclk == kXclkHz && format.fps == fps &&
            format.format == ESP_CAM_SENSOR_PIXFORMAT_YUV422_UYVY)
            return ioctl(fd, VIDIOC_S_SENSOR_FMT, &format) == 0;
    }
    return false;
}

void LogSensorOutput(int fd, const char* stage) {
    esp_cam_sensor_format_t format = {};
    const bool have_format = ioctl(fd, VIDIOC_G_SENSOR_FMT, &format) == 0;
    const int pad_a = ReadSensorRegister(fd, 0x3001);
    const int pad_b = ReadSensorRegister(fd, 0x3002);
    const int data_output = ReadSensorRegister(fd, 0x0176);
    const int pclk = ReadSensorRegister(fd, 0x0177);
    const int order = ReadSensorRegister(fd, 0x0179);
    const int sync = ReadSensorRegister(fd, 0x017a);
    const int stream = ReadSensorRegister(fd, 0x3100);
    ESP_LOGI(
        kTag,
        "SC101IOT DVP stage=%s format=%s 3001=%d 3002=%d 0176=%d 0177=%d 0179=%d 017a=%d 3100=%d",
        stage, have_format && format.name ? format.name : "unavailable", pad_a, pad_b, data_output,
        pclk, order, sync, stream);
}

#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
struct InputEdgeCounter {
    pcnt_unit_handle_t unit = nullptr;
    pcnt_channel_handle_t channel = nullptr;
    bool enabled = false, running = false;

    void Start(gpio_num_t gpio) {
        pcnt_unit_config_t config = {};
        config.low_limit = -1;
        config.high_limit = 32767;
        config.flags.accum_count = true;
        pcnt_chan_config_t input = {};
        input.edge_gpio_num = gpio;
        input.level_gpio_num = -1;
        if (pcnt_new_unit(&config, &unit) != ESP_OK ||
            pcnt_new_channel(unit, &input, &channel) != ESP_OK ||
            pcnt_channel_set_edge_action(channel, PCNT_CHANNEL_EDGE_ACTION_INCREASE,
                                         PCNT_CHANNEL_EDGE_ACTION_HOLD) != ESP_OK ||
            pcnt_unit_add_watch_point(unit, config.high_limit) != ESP_OK ||
            pcnt_unit_enable(unit) != ESP_OK)
            return;
        enabled = true;
        running = pcnt_unit_clear_count(unit) == ESP_OK && pcnt_unit_start(unit) == ESP_OK;
    }

    int Count() const {
        int count = -1;
        if (running)
            pcnt_unit_get_count(unit, &count);
        return count;
    }

    ~InputEdgeCounter() {
        if (running)
            pcnt_unit_stop(unit);
        if (enabled)
            pcnt_unit_disable(unit);
        if (channel)
            pcnt_del_channel(channel);
        if (unit)
            pcnt_del_unit(unit);
    }
};
#endif

void LogDvpInputActivity(const char* phase, unsigned window_us) {
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
    // PCNT fans out the existing inputs through the GPIO matrix without driving
    // the camera lines or changing pulls. It also avoids polling aliasing.
    InputEdgeCounter pclk, href, vsync;
    pclk.Start(kDvpPclk);
    href.Start(kDvpHref);
    vsync.Start(kDvpVsync);
    unsigned high = 0, low = 0, samples = 0;
    const int64_t start = esp_timer_get_time();
    do {
        unsigned value = unsigned(gpio_get_level(kDvpPclk)) |
                         (unsigned(gpio_get_level(kDvpHref)) << 1) |
                         (unsigned(gpio_get_level(kDvpVsync)) << 2);
        for (size_t i = 0; i < std::size(kDvpData); ++i)
            value |= unsigned(gpio_get_level(kDvpData[i])) << (3 + i);
        high |= value;
        low |= (~value) & 0x7ff;
        if (++samples % 128 == 0)
            vTaskDelay(1);
    } while (esp_timer_get_time() - start < window_us);
    ESP_LOGI(kTag,
             "DVP inputs window_us=%u samples=%u high_mask=%u low_mask=%u edges_pclk=%d "
             "edges_href=%d edges_vsync=%d phase=%s",
             unsigned(esp_timer_get_time() - start), samples, high, low, pclk.Count(), href.Count(),
             vsync.Count(), phase);
    gpio_dump_io_configuration(stdout, (1ULL << kDvpPclk) | (1ULL << kDvpHref) |
                                           (1ULL << kDvpVsync) | (1ULL << CAMERA_XCLK_GPIO));
#endif
}

#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
std::pair<size_t, size_t> FindParallelFrameWindow(const uint16_t* samples, size_t count,
                                                  size_t region_samples = 0) {
    constexpr uint16_t vsync = 1 << 8;
    constexpr size_t min_blank_samples = 256;
    const size_t min_frame_samples =
        region_samples ? region_samples : 2 * kNativeWidth * kNativeHeight;
    size_t cursor = 0;
    auto skip_run = [&](bool high) {
        // Inspect every VSYNC bit, eight samples per aligned load group. Do
        // not decimate: even a short pulse must retain its exact boundary.
        if (cursor < count && (reinterpret_cast<uintptr_t>(samples + cursor) & 3)) {
            if (bool(samples[cursor] & vsync) != high)
                return;
            ++cursor;
        }
        constexpr uint32_t mask = 0x01000100;
        while (count - cursor >= 8) {
            uint32_t words[4];
            std::memcpy(words, __builtin_assume_aligned(samples + cursor, 4), sizeof(words));
            const uint32_t combined = high ? words[0] & words[1] & words[2] & words[3]
                                           : words[0] | words[1] | words[2] | words[3];
            if ((combined & mask) != (high ? mask : 0))
                break;
            cursor += 8;
        }
        while (cursor < count && bool(samples[cursor] & vsync) == high)
            ++cursor;
    };
    auto frame_end = [&](size_t start) {
        // Every blank of >=256 samples contains a probe on this <=256
        // lattice. Inspect an encountered low run exactly; shorter interior
        // glitches have always been ignored by the scalar frame delimiter.
        size_t probe = start;
        while (probe < count) {
            if (samples[probe] & vsync) {
                probe += std::min(min_blank_samples, count - probe);
                continue;
            }
            size_t low_start = probe, low_end = probe + 1;
            while (low_start > start && !(samples[low_start - 1] & vsync))
                --low_start;
            while (low_end < count && !(samples[low_end] & vsync))
                ++low_end;
            if (low_end - low_start >= min_blank_samples || low_end == count)
                return low_start;
            probe = low_end;
        }
        // A short trailing blank is also a frame end in the scalar version.
        size_t tail = count;
        while (tail > start && !(samples[tail - 1] & vsync))
            --tail;
        return tail;
    };
    while (cursor < count) {
        const size_t blank_start = cursor;
        skip_run(false);
        const size_t start = cursor;
        const size_t end = frame_end(start);
        if (start - blank_start >= min_blank_samples && (end < count || region_samples) &&
            end - start >= min_frame_samples)
            return {start, end};
        // The next high run has already been located. Revisit its preceding
        // blank so a rejected short pulse cannot hide the following frame.
        cursor = end;
    }
    return {count, count};
}

struct ParallelDvpProbe {
    static constexpr gpio_num_t pins[] = {kDvpData[0], kDvpData[1], kDvpData[2], kDvpData[3],
                                          kDvpData[4], kDvpData[5], kDvpData[6], kDvpData[7],
                                          kDvpVsync,   kDvpPclk,    kDvpHref};
    static constexpr size_t kBytes = 32768;
#if SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE
    static constexpr size_t kDmaBlock = DMA_DESCRIPTOR_BUFFER_MAX_SIZE_64B_ALIGNED;
#else
    static constexpr size_t kDmaBlock = DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED;
#endif
    static constexpr size_t kFrameBytes = 1536 * kDmaBlock;
    static constexpr unsigned kRateHz = 40000000;
    parlio_rx_unit_handle_t rx = nullptr;
    parlio_rx_delimiter_handle_t delimiter = nullptr;
    uint8_t* payload = nullptr;
    uint8_t* owned_payload = nullptr;
    uint8_t* retained_payload = nullptr;
    size_t storage_bytes = kFrameBytes;
    SemaphoreHandle_t ready = nullptr;
    std::atomic<size_t> receive_target{0};
    const uint16_t* frame_samples = nullptr;
    std::atomic<size_t> received{0};
    std::atomic<size_t> first_block{0};
    std::atomic<bool> discontinuous{false};
    bool enabled = false, quiet = false;
    unsigned frame_queries = 0;
    unsigned reused_blank_starts = 0;
    int64_t last_sync_wait_us = 0;
    std::string last_error;

    bool Open(bool frame = false, parlio_sample_edge_t edge = PARLIO_SAMPLE_EDGE_POS) {
        for (auto pin : pins) {
            gpio_io_config_t io = {};
            if (gpio_get_io_config(pin, &io) != ESP_OK || io.fun_sel != PIN_FUNC_GPIO || !io.ie ||
                io.oe || io.pu || io.pd || (io.oe_ctrl_by_periph && io.sig_out != SIG_GPIO_OUT_IDX))
                return false;
        }
        const size_t capacity = frame ? kFrameBytes : kBytes;
        const uint32_t caps =
            frame ? MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT : MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
        storage_bytes = capacity;
        payload = owned_payload =
            static_cast<uint8_t*>(heap_caps_aligned_alloc(64, capacity, caps));
        if (!payload)
            return false;
        if (frame && !(ready = xSemaphoreCreateBinary()))
            return false;
        parlio_rx_unit_config_t config = {};
        config.trans_queue_depth = 1;
        config.max_recv_size = capacity;
        config.dma_burst_size = 16;
        config.data_width = 16;
        config.clk_src = PARLIO_CLK_SRC_PLL_F160M;
        config.exp_clk_freq_hz = frame ? 15000000 : kRateHz;
        config.clk_in_gpio_num = GPIO_NUM_NC;
        config.clk_out_gpio_num = GPIO_NUM_NC;
        config.valid_gpio_num = GPIO_NUM_NC;
        std::fill(std::begin(config.data_gpio_nums), std::end(config.data_gpio_nums), GPIO_NUM_NC);
        std::copy(std::begin(pins), std::end(pins), std::begin(config.data_gpio_nums));
        if (parlio_new_rx_unit(&config, &rx) != ESP_OK)
            return false;
        const parlio_rx_soft_delimiter_config_t delim = {
            .sample_edge = edge,
            .bit_pack_order = PARLIO_BIT_PACK_ORDER_LSB,
            // Use a whole number of DMA descriptors per EOF in continuous mode.
            .eof_data_len = frame ? 16 * kDmaBlock : kBytes,
        };
        parlio_rx_event_callbacks_t callbacks = {};
        if (frame) {
            callbacks.on_partial_receive = [](parlio_rx_unit_handle_t,
                                              const parlio_rx_event_data_t* event, void* context) {
                auto& probe = *static_cast<ParallelDvpProbe*>(context);
                const size_t offset = probe.received.load();
                if (!offset && !probe.discontinuous.load())
                    probe.first_block.store(event->recv_bytes);
                if (event->data != probe.payload + offset || event->recv_bytes != kDmaBlock ||
                    offset > probe.storage_bytes || kDmaBlock > probe.storage_bytes - offset) {
                    probe.discontinuous.store(true);
                } else {
                    probe.received.store(offset + kDmaBlock);
                }
                BaseType_t wake = pdFALSE;
                const size_t target = probe.receive_target.load();
                if (probe.ready && target &&
                    (probe.discontinuous.load() ||
                     (offset < target && offset + kDmaBlock >= target)))
                    xSemaphoreGiveFromISR(probe.ready, &wake);
                return wake == pdTRUE;
            };
        } else {
            callbacks.on_receive_done = [](parlio_rx_unit_handle_t,
                                           const parlio_rx_event_data_t* event, void* context) {
                static_cast<ParallelDvpProbe*>(context)->received.store(event->recv_bytes);
                return false;
            };
        }
        enabled = parlio_new_rx_soft_delimiter(&delim, &delimiter) == ESP_OK &&
                  parlio_rx_unit_register_event_callbacks(rx, &callbacks, this) == ESP_OK &&
                  parlio_rx_unit_enable(rx, true) == ESP_OK;
        return enabled;
    }

    bool ReleaseOwnedStorage() {
        if (enabled)
            return false;
        heap_caps_free(owned_payload);
        owned_payload = payload = nullptr;
        frame_samples = nullptr;
        storage_bytes = 0;
        return true;
    }

    bool UseFrameStorage(uint8_t* data, size_t capacity) {
        if (enabled || !data || reinterpret_cast<uintptr_t>(data) % 64 || capacity > kFrameBytes ||
            capacity < kDmaBlock || capacity % kDmaBlock)
            return false;
        payload = data;
        storage_bytes = capacity;
        frame_samples = nullptr;
        return true;
    }

    bool CloseReceiver() {
        if (rx) {
            if (enabled && parlio_rx_unit_disable(rx) == ESP_OK)
                enabled = false;
            if (parlio_del_rx_unit(rx) != ESP_OK)
                return false;
            rx = nullptr;
            enabled = false;
        }
        if (delimiter) {
            if (parlio_del_rx_delimiter(delimiter) != ESP_OK)
                return false;
            delimiter = nullptr;
        }
        return true;
    }

    void RetainFrameStorage(uint8_t* first, uint8_t* second) {
        // If a receiver cannot be quiesced, keep its DMA destinations alive
        // until the scoped receiver owner can close it. Never free active DMA.
        owned_payload = first;
        retained_payload = second;
    }

    size_t ReceiveFrame(const char* phase, size_t target, bool unpack = true,
                        size_t region_samples = 0) {
        frame_samples = nullptr;
        last_error.clear();
        auto fail = [&](const char* reason) -> size_t {
            last_error = reason;
            return 0;
        };
        if (!payload || !ready || target >= storage_bytes)
            return fail("Invalid camera DMA storage or completion event");
        const int64_t begin = esp_timer_get_time();
        // CPU extraction/cropping dirties this reusable PSRAM buffer. Finish
        // writeback and invalidate BEFORE the next DMA can overwrite it.
        if (esp_cache_msync(payload, storage_bytes,
                            ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE) !=
            ESP_OK)
            return fail("Cannot prepare camera DMA cache");
        const int64_t cache_ready = esp_timer_get_time();
        if (!enabled) {
            enabled = parlio_rx_unit_enable(rx, true) == ESP_OK;
            if (!enabled)
                return fail("Cannot enable camera DMA receiver");
        }
        received.store(0);
        first_block.store(0);
        discontinuous.store(false);
        while (xSemaphoreTake(ready, 0) == pdTRUE) {
        }
        receive_target.store(target);
        const parlio_receive_config_t config = {.delimiter = delimiter,
                                                .flags = {.partial_rx_en = true}};
        const int64_t edge_deadline = esp_timer_get_time() + 240000;
        const int64_t wait_started = esp_timer_get_time();
        bool saw_high = false, started = false;
        while (esp_timer_get_time() < edge_deadline) {
            const bool high = gpio_get_level(kDvpVsync);
            // Region capture can use an existing vertical blank. Its DMA
            // samples must still contain >=256 real low samples before the
            // region; a late/short blank is rejected by the same delimiter.
            // Full-frame calibration/photos retain the falling-edge gate.
            if (!high && (saw_high || region_samples)) {
                if (!saw_high && region_samples)
                    ++reused_blank_starts;
                started = parlio_rx_soft_delimiter_start_stop(rx, delimiter, true) == ESP_OK &&
                          parlio_rx_unit_receive(rx, payload, storage_bytes, &config) == ESP_OK;
                break;
            }
            saw_high = saw_high || high;
            esp_rom_delay_us(20);
        }
        last_sync_wait_us = esp_timer_get_time() - wait_started;
        if (started) {
            const int64_t sample_deadline = esp_timer_get_time() + 250000;
            while (received.load() < target && !discontinuous.load() &&
                   esp_timer_get_time() < sample_deadline)
                xSemaphoreTake(ready, 1);
        }
        receive_target.store(0);
        parlio_rx_soft_delimiter_start_stop(rx, delimiter, false);
        enabled = parlio_rx_unit_disable(rx) != ESP_OK;
        const size_t bytes = received.load();
        const bool complete = started && !enabled && !discontinuous.load() && bytes >= target &&
                              bytes < storage_bytes;
        if (!quiet)
            ESP_LOGI(kTag,
                     "DVP VSYNC raw phase=%s started=%d received=%u target=%u block=%u gap=%d",
                     phase, started, unsigned(bytes), unsigned(target),
                     unsigned(first_block.load()), discontinuous.load());
        if (!complete) {
            if (!started)
                return fail("No VSYNC falling edge or DMA start failed within 240 ms");
            if (enabled)
                return fail("Cannot stop camera DMA receiver");
            if (discontinuous.load())
                return fail("Camera DMA samples are discontinuous");
            return fail("Camera DMA frame incomplete within 250 ms");
        }
        const int64_t dma_stopped = esp_timer_get_time();
        // The continuous PARLIO callback does not synchronize external RAM on
        // this target. Invalidate after DMA stops before reading its payload.
        if (esp_cache_msync(payload, storage_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C) != ESP_OK)
            return fail("Cannot invalidate received camera DMA cache");
        const int64_t cpu_ready = esp_timer_get_time();
        const auto* samples = reinterpret_cast<const uint16_t*>(payload);
        const size_t count = bytes / sizeof(*samples);
        const auto [start, end] = FindParallelFrameWindow(samples, count, region_samples);
        if (!quiet)
            ESP_LOGI(kTag, "DVP VSYNC raw phase=%s first_rise=%u first_fall=%u", phase,
                     unsigned(start), unsigned(end));
        if (start == count)
            return fail("No complete VSYNC frame window in camera DMA samples");
        const int64_t window_found = esp_timer_get_time();
        if (unpack) {
            for (size_t i = start; i < end; ++i)
                payload[i - start] = uint8_t(samples[i]);
        } else {
            // Keep DMA stopped while the caller validates/crops the raw view.
            // This avoids unpacking millions of pixels discarded by the LCD.
            frame_samples = samples + start;
        }
        if (quiet && ++frame_queries % 15 == 1)
            ESP_LOGI(kTag,
                     "Live camera receive us: cache=%llu dma=%llu invalidate=%llu window=%llu "
                     "unpack=%llu raw=%d",
                     (unsigned long long)(cache_ready - begin),
                     (unsigned long long)(dma_stopped - cache_ready),
                     (unsigned long long)(cpu_ready - dma_stopped),
                     (unsigned long long)(window_found - cpu_ready),
                     (unsigned long long)(esp_timer_get_time() - window_found), !unpack);
        return end - start;
    }

    bool Capture(const char* phase, unsigned window) {
        received.store(0);
        const parlio_receive_config_t config = {.delimiter = delimiter};
        const auto* words = reinterpret_cast<const uint16_t*>(payload);
        const bool complete = parlio_rx_soft_delimiter_start_stop(rx, delimiter, true) == ESP_OK &&
                              parlio_rx_unit_receive(rx, payload, kBytes, &config) == ESP_OK &&
                              parlio_rx_unit_wait_all_done(rx, 100) == ESP_OK;
        parlio_rx_soft_delimiter_start_stop(rx, delimiter, false);
        const size_t bytes = received.load();
        constexpr size_t trace_words = 1024;
        if (!complete || bytes < trace_words * sizeof(*words) || bytes > kBytes ||
            bytes % sizeof(*words)) {
            ESP_LOGW(kTag, "DVP parallel phase=%s window=%u received=%u expected=%u", phase, window,
                     unsigned(bytes), unsigned(kBytes));
            return false;
        }
        // PARLIO can report a short trace. Use only its completed prefix for
        // the pin-activity measurements.
        const size_t sample_count = bytes / sizeof(*words);
        std::array<unsigned, std::size(pins)> high{}, rising{};
        std::array<bool, 256> present{};
        uint16_t previous = words[0];
        for (size_t i = 0; i < sample_count; ++i) {
            const uint16_t word = words[i];
            const uint16_t rise = word & ~previous;
            present[uint8_t(word)] = true;
            for (size_t bit = 0; bit < std::size(pins); ++bit) {
                high[bit] += (word >> bit) & 1;
                rising[bit] += (rise >> bit) & 1;
            }
            previous = word;
        }
        ESP_LOGI(kTag, "DVP parallel phase=%s window=%u rate=%u samples=%u distinct_data=%u", phase,
                 window, kRateHz, unsigned(sample_count),
                 unsigned(std::count(present.begin(), present.end(), true)));
        for (size_t bit = 0; bit < std::size(pins); ++bit)
            ESP_LOGI(kTag, "DVP parallel phase=%s window=%u gpio=%d high=%u rising=%u", phase,
                     window, pins[bit], high[bit], rising[bit]);
        if (window == 0) {
            constexpr char hex[] = "0123456789abcdef";
            for (unsigned offset = 0; offset < trace_words; offset += 64) {
                char trace[64 * 4 + 1] = {};
                for (unsigned i = 0; i < 64; ++i) {
                    const uint16_t word = words[offset + i];
                    for (unsigned digit = 0; digit < 4; ++digit)
                        trace[4 * i + digit] = hex[(word >> (12 - 4 * digit)) & 0xf];
                }
                ESP_LOGI(kTag, "DVP parallel trace=%s offset=%u words=%s", phase, offset, trace);
            }
        }
        return true;
    }

    ~ParallelDvpProbe() {
        if (CloseReceiver()) {
            if (ready)
                vSemaphoreDelete(ready);
            heap_caps_free(owned_payload);
            heap_caps_free(retained_payload);
        } else {
            ESP_LOGE(kTag, "Camera receiver not quiescent; retaining DMA storage and event");
        }
    }
};

void ProbeParallelDvp(int fd) {
    const int pattern = ReadSensorRegister(fd, 0x0100);
    const int data = ReadSensorRegister(fd, 0x0176);
    const int clock = ReadSensorRegister(fd, 0x0177);
    const int sync = ReadSensorRegister(fd, 0x017a);
    if (pattern < 0 || data < 0 || clock < 0 || sync < 0 || ReadSensorRegister(fd, 0x3100) != 0)
        return;
    ParallelDvpProbe probe;
    if (!probe.Open()) {
        ESP_LOGW(kTag, "DVP parallel receive-only setup unavailable");
        return;
    }
    int enable = 1;
    const bool pattern_enabled =
        SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_TEST_PATTERN, &enable,
                    sizeof(enable)) &&
        ReadSensorRegister(fd, 0x0100) == (pattern | 0x80);
    bool standby = true;
    struct Output {
        const char* name;
        uint8_t data, clock, sync;
    };
    const Output phases[] = {
        {"bars", uint8_t(data), uint8_t(clock), uint8_t(sync)},
        {"sync_marker", uint8_t(data), uint8_t(clock & ~0x0c), uint8_t(sync ^ 0x10)},
        {"data_disabled", uint8_t(data & ~0x80), uint8_t(clock), uint8_t(sync)}};
    if (pattern_enabled) {
        for (const auto& phase : phases) {
            if (!WriteSensorRegister(fd, 0x0176, phase.data) ||
                !WriteSensorRegister(fd, 0x0177, phase.clock) ||
                !WriteSensorRegister(fd, 0x017a, phase.sync) ||
                ReadSensorRegister(fd, 0x0176) != phase.data ||
                ReadSensorRegister(fd, 0x0177) != phase.clock ||
                ReadSensorRegister(fd, 0x017a) != phase.sync)
                break;
            InputEdgeCounter vsync;
            vsync.Start(kDvpVsync);
            enable = 1;
            const bool streaming = SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_STREAM,
                                               &enable, sizeof(enable));
            bool captured = false;
            if (streaming) {
                vTaskDelay(pdMS_TO_TICKS(250));
                LogSensorOutput(fd, phase.name);
                captured = probe.Capture(phase.name, 0);
                if (captured) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                    captured = probe.Capture(phase.name, 1);
                }
            }
            enable = 0;
            standby = SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_STREAM, &enable,
                                  sizeof(enable)) &&
                      ReadSensorRegister(fd, 0x3100) == 0;
            ESP_LOGI(kTag, "DVP parallel phase=%s vsync_edges=%d captured=%d", phase.name,
                     vsync.Count(), captured);
            if (!standby || !captured)
                break;
        }
    }
    const bool restored =
        standby && WriteSensorRegister(fd, 0x0100, pattern) &&
        WriteSensorRegister(fd, 0x0176, data) && WriteSensorRegister(fd, 0x0177, clock) &&
        WriteSensorRegister(fd, 0x017a, sync) && ReadSensorRegister(fd, 0x0100) == pattern &&
        ReadSensorRegister(fd, 0x0176) == data && ReadSensorRegister(fd, 0x0177) == clock &&
        ReadSensorRegister(fd, 0x017a) == sync;
    ESP_LOGI(kTag, "DVP parallel test_pattern=%d standby=%d restored=%d", pattern_enabled, standby,
             restored);
}

void LogDvpAdcSamples(const char* phase, unsigned polls, bool pull_down_sync = false) {
    static constexpr gpio_num_t pins[] = {kDvpPclk, kDvpHref, kDvpData[5]};
    constexpr unsigned max_polls = 48, hex_digits = 5;
    constexpr char hex[] = "0123456789abcdef";
    struct AdcSession {
        adc_oneshot_unit_handle_t handle = nullptr;
        size_t touched = 0;
        uint64_t biased = 0;
        ~AdcSession() {
            if (handle)
                adc_oneshot_del_unit(handle);
            for (size_t i = 0; i < touched; ++i) {
                if (biased & (1ULL << pins[i]))
                    gpio_pulldown_dis(pins[i]);
                gpio_input_enable(pins[i]);
            }
        }
    } adc;
    adc_oneshot_unit_init_cfg_t unit_config = {};
    unit_config.unit_id = ADC_UNIT_2;
    if (adc_oneshot_new_unit(&unit_config, &adc.handle) != ESP_OK) {
        ESP_LOGW(kTag, "DVP ADC phase=%s unit unavailable", phase);
        return;
    }
    std::array<adc_channel_t, std::size(pins)> channels;
    for (size_t i = 0; i < channels.size(); ++i) {
        adc_unit_t unit;
        if (adc_oneshot_io_to_channel(pins[i], &unit, &channels[i]) != ESP_OK ||
            unit != ADC_UNIT_2 || esp_gpio_is_reserved(1ULL << pins[i])) {
            ESP_LOGW(kTag, "DVP ADC phase=%s GPIO%d unavailable", phase, pins[i]);
            return;
        }
        adc_oneshot_chan_cfg_t config = {.atten = ADC_ATTEN_DB_0, .bitwidth = ADC_BITWIDTH_DEFAULT};
        // The driver disables digital input, output and both pulls during ADC sampling.
        ++adc.touched;
        if (adc_oneshot_config_channel(adc.handle, channels[i], &config) != ESP_OK) {
            ESP_LOGW(kTag, "DVP ADC phase=%s GPIO%d configuration failed", phase, pins[i]);
            return;
        }
        const bool pull_down = pull_down_sync && pins[i] != kDvpData[5];
        if (pull_down) {
            adc.biased |= 1ULL << pins[i];
            if (gpio_pulldown_en(pins[i]) != ESP_OK) {
                ESP_LOGW(kTag, "DVP ADC phase=%s GPIO%d pulldown unavailable", phase, pins[i]);
                return;
            }
        }
        gpio_io_config_t io = {};
        if (gpio_get_io_config(pins[i], &io) != ESP_OK || io.oe || io.pu || io.pd != pull_down ||
            (io.oe_ctrl_by_periph && io.sig_out != SIG_GPIO_OUT_IDX)) {
            ESP_LOGW(kTag, "DVP ADC phase=%s GPIO%d input state invalid", phase, pins[i]);
            return;
        }
    }
    std::array<std::array<char, max_polls * hex_digits + 1>, std::size(pins)> samples{};
    std::array<unsigned, std::size(pins)> accepted{};
    for (unsigned poll = 0; poll < polls && poll < max_polls; ++poll) {
        for (size_t i = 0; i < channels.size(); ++i) {
            int raw;
            if (adc_oneshot_read(adc.handle, channels[i], &raw) != ESP_OK)
                continue;
            char* sample = &samples[i][accepted[i]++ * hex_digits];
            for (unsigned digit = 0; digit < hex_digits; ++digit)
                sample[digit] = hex[(unsigned(raw) >> (4 * (hex_digits - 1 - digit))) & 0xf];
        }
        vTaskDelay(1);
    }
    for (size_t i = 0; i < channels.size(); ++i) {
        // Keep the 17 comparator bits intact. Convert and compare them on the host.
        ESP_LOGI(kTag, "DVP ADC phase=%s gpio=%d samples=%u raw=%s", phase, pins[i], accepted[i],
                 samples[i].data());
    }
}
#endif

void ProbeDvpOutputLevels(int fd, unsigned window_us) {
    const int clock = ReadSensorRegister(fd, 0x0177);
    const int sync = ReadSensorRegister(fd, 0x017a);
    if (clock < 0 || sync < 0 || ReadSensorRegister(fd, 0x3100) != 0)
        return;
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
    const bool sample_adc = window_us == kSlowInputWindowUs;
    if (sample_adc) {
        LogDvpAdcSamples("standby", 12);
        int enable = 1;
        if (SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_STREAM, &enable,
                        sizeof(enable)))
            LogDvpAdcSamples("normal_output", 48);
        enable = 0;
        if (!SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_STREAM, &enable,
                         sizeof(enable)) ||
            ReadSensorRegister(fd, 0x3100) != 0) {
            ESP_LOGW(kTag, "DVP ADC could not return sensor to standby");
            return;
        }
    }
#endif
    // SC101IoT V0.5 table 1-5. Set steady-high PCLK and inverted HREF in
    // standby, then let the sensor run over multiple frames without DVP DMA.
    const uint8_t static_clock = clock & ~0x0c;
    const uint8_t inverted_href = sync ^ 0x10;
    const bool configured = WriteSensorRegister(fd, 0x0177, static_clock) &&
                            WriteSensorRegister(fd, 0x017a, inverted_href) &&
                            ReadSensorRegister(fd, 0x0177) == static_clock &&
                            ReadSensorRegister(fd, 0x017a) == inverted_href;
    int enable = 1;
    const bool started =
        configured &&
        SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_STREAM, &enable, sizeof(enable));
    if (started) {
        LogSensorOutput(fd, "static_pclk_inverted_href");
        LogDvpInputActivity("static_pclk_inverted_href", window_us);
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
        if (sample_adc) {
            LogDvpAdcSamples("static_pclk_inverted_href", 48);
            // Load only the two sync inputs with their internal weak pulldowns.
            LogDvpAdcSamples("static_pclk_inverted_href_pulldown", 48, true);
        }
#endif
    }
    enable = 0;
    const bool stopped =
        !configured ||
        SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_STREAM, &enable, sizeof(enable));
    const bool clock_restored = stopped && WriteSensorRegister(fd, 0x0177, clock) &&
                                ReadSensorRegister(fd, 0x0177) == clock;
    const bool sync_restored =
        stopped && WriteSensorRegister(fd, 0x017a, sync) && ReadSensorRegister(fd, 0x017a) == sync;
    ESP_LOGI(kTag, "SC101IOT DVP standby probe configured=%d started=%d stopped=%d restored=%d",
             configured, started, stopped, clock_restored && sync_restored);
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
    if (sample_adc && clock_restored && sync_restored)
        ProbeParallelDvp(fd);
#endif
}

void CropUyvyToPreview(uint8_t* pixels, size_t width, size_t height) {
    const size_t left = (width - kWidth) / 2;
    const size_t top = (height - kHeight) / 2;
    for (size_t row = 0; row < kHeight; ++row)
        std::memmove(pixels + row * kWidth * 2, pixels + ((top + row) * width + left) * 2,
                     kWidth * 2);
}

bool EncodeUyvyJpeg(uint8_t* pixels, std::string& jpeg, int quality, size_t limit) {
    std::pair<std::string*, size_t> output{&jpeg, limit};
    const bool encoded = image_to_jpeg_cb(
        pixels, kWidth * kHeight * 2, kWidth, kHeight, V4L2_PIX_FMT_UYVY, quality,
        [](void* context, size_t, const void* part, size_t bytes) -> size_t {
            auto* output = static_cast<std::pair<std::string*, size_t>*>(context);
            if (!part || !bytes)
                return bytes;
            if (bytes > output->second || output->first->size() > output->second - bytes)
                return 0;
            output->first->append(static_cast<const char*>(part), bytes);
            return bytes;
        },
        &output);
    if (encoded && jpeg.size() >= 4 && jpeg.size() <= limit && uint8_t(jpeg[0]) == 0xff &&
        uint8_t(jpeg[1]) == 0xd8 && uint8_t(jpeg[jpeg.size() - 2]) == 0xff &&
        uint8_t(jpeg.back()) == 0xd9)
        return true;
    jpeg.clear();
    return false;
}

#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
bool ConvertUyvyPreview(const uint8_t* pixels, std::string& rgb565) {
    if (!pixels) {
        rgb565.clear();
        return false;
    }
    constexpr size_t bytes = kWidth * kHeight * 2;
    esp_imgfx_color_convert_cfg_t config = {
        .in_res = {.width = kWidth, .height = kHeight},
        .in_pixel_fmt = ESP_IMGFX_PIXEL_FMT_UYVY,
        .out_pixel_fmt = ESP_IMGFX_PIXEL_FMT_RGB565_LE,
        .color_space_std = ESP_IMGFX_COLOR_SPACE_STD_BT601,
    };
    esp_imgfx_color_convert_handle_t converter = nullptr;
    const auto opened = esp_imgfx_color_convert_open(&config, &converter);
    if (opened != ESP_IMGFX_ERR_OK || !converter) {
        esp_imgfx_color_convert_close(converter);
        rgb565.clear();
        return false;
    }
    rgb565.resize(bytes);
    esp_imgfx_data_t input = {.data = const_cast<uint8_t*>(pixels), .data_len = bytes};
    esp_imgfx_data_t output = {.data = reinterpret_cast<uint8_t*>(rgb565.data()),
                               .data_len = bytes};
    const auto converted = esp_imgfx_color_convert_process(converter, &input, &output);
    esp_imgfx_color_convert_close(converter);
    if (converted != ESP_IMGFX_ERR_OK || output.data_len != bytes) {
        rgb565.clear();
        return false;
    }
    return true;
}

// The solid sensor pattern identifies the UYVY byte phase and proves that
// successive active rows land at the same offset despite the missing HREF.
size_t FindParallelActiveRow(const uint8_t* data, size_t bytes, size_t stride) {
    constexpr size_t native_row_bytes = kNativeWidth * 2;
    constexpr size_t min_run = native_row_bytes - 128;
    const size_t search_end = std::min(bytes, 128 * stride);
    size_t longest = 0;
    for (size_t i = 0; i + min_run <= search_end; ++i) {
        const auto* color = data + i;
        if (color[0] >= color[2] || color[1] != color[3] || color[1] == color[0] ||
            color[1] == color[2] || std::memcmp(color, color + 4, 4) != 0)
            continue;
        size_t run = 8;
        while (i + run < search_end && color[run] == color[run % 4])
            ++run;
        longest = std::max(longest, run);
        if (run >= min_run && run <= native_row_bytes + 32) {
            const size_t column = i % stride;
            unsigned aligned_rows = 0;
            for (size_t row : {16, 64, 160, 240, 400, 520, 620}) {
                const size_t offset = column + row * stride;
                if (offset + min_run > bytes)
                    continue;
                const auto* line = data + offset;
                if (line[1] != line[3] || line[1] == line[0] || line[1] == line[2])
                    continue;
                bool aligned = true;
                for (size_t j = 32; j < min_run - 32; ++j) {
                    if (line[j] != line[j % 4]) {
                        aligned = false;
                        break;
                    }
                }
                aligned_rows += aligned;
            }
            if (aligned_rows >= 5)
                return column;
        }
        i += run - 4;
    }
    ESP_LOGW(kTag, "DVP VSYNC no aligned pattern: bytes=%u stride=%u longest=%u", unsigned(bytes),
             unsigned(stride), unsigned(longest));
    return bytes;
}

void LogParallelPattern(const uint8_t* data, size_t bytes, size_t stride, int edge) {
    constexpr char hex[] = "0123456789abcdef";
    // Keep failure diagnostics bounded while the independent deadline is
    // armed. A stalled USB host must not turn a raw-row dump into a long wait.
    for (size_t row : {16, 360}) {
        const size_t start = row * stride;
        if (start >= bytes)
            continue;
        char trace[65] = {};
        for (size_t i = 0; i < 32 && start + i < bytes; ++i) {
            const uint8_t value = data[start + i];
            trace[2 * i] = hex[value >> 4];
            trace[2 * i + 1] = hex[value & 0xf];
        }
        ESP_LOGW(kTag, "DVP calibration sample edge=%d row=%u bytes=%s", edge, unsigned(row),
                 trace);
    }
}

bool SetParallelSensorStreaming(int fd, bool running) {
    int enabled = running;
    return SensorIoctl(fd, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_STREAM, &enabled,
                       sizeof(enabled)) &&
           ReadSensorRegister(fd, 0x3100) == (running ? 1 : 0);
}

size_t ParallelActiveStart(const uint8_t* row, size_t stride) {
    constexpr size_t active_bytes = kNativeWidth * 2;
    if (!row || stride < active_bytes + 512)
        return stride;
    size_t start = 0;
    while (start < 32 && row[start] == 0)
        ++start;
    if (start == 32 || start + active_bytes >= stride || row[start + active_bytes - 1] == 0 ||
        !std::all_of(row + start + active_bytes, row + stride,
                     [](uint8_t value) { return value == 0; }))
        return stride;
    return start;
}

std::pair<size_t, size_t> CalibratedParallelOrigin(const uint8_t* data, size_t bytes, size_t stride,
                                                   size_t offset) {
    std::array<unsigned, 32> votes{};
    if (!data || offset >= 32 || !stride)
        return {stride, stride};
    for (size_t row : {16, 64, 160, 240, 400, 520, 620}) {
        if (bytes < (row + 1) * stride)
            continue;
        const size_t start = ParallelActiveStart(data + row * stride, stride);
        if (start <= offset && offset - start < 4)
            ++votes[start];
    }
    for (size_t start = 0; start < votes.size(); ++start)
        if (votes[start] >= 5)
            return {start, offset - start};
    return {stride, stride};
}

bool CropAlignedParallelScene(uint8_t* data, size_t bytes, size_t stride, size_t calibrated_start,
                              size_t phase) {
    constexpr size_t left = kNativeWidth - kWidth;
    constexpr size_t top = (kNativeHeight - kHeight) / 2;
    if (!data || phase >= 4 || calibrated_start >= 32 || stride < kNativeWidth * 2 + 512 ||
        bytes < (top + kHeight) * stride)
        return false;
    std::array<uint8_t, kHeight> starts{};
    for (size_t row = 0; row < kHeight; ++row) {
        auto* line = data + (top + row) * stride;
        const size_t start = ParallelActiveStart(line, stride);
        if (start == stride || start + 1 < calibrated_start || start > calibrated_start + 1) {
            ESP_LOGW(kTag, "DVP lens row rejected: row=%u origin=%u calibrated=%u",
                     unsigned(top + row), unsigned(start), unsigned(calibrated_start));
            return false;
        }
        starts[row] = static_cast<uint8_t>(start);
    }
    // Reject without modifying a DMA buffer that may be reused for the retry.
    // Only compact after EVERY source row has passed its boundary checks.
    for (size_t row = 0; row < kHeight; ++row) {
        auto* line = data + (top + row) * stride;
        // Use the pattern's UYVY phase relative to THIS row's observed
        // zero-blank boundary, rather than its absolute frame-buffer offset.
        std::memmove(data + row * kWidth * 2, line + starts[row] + phase + left, kWidth * 2);
    }
    return true;
}

bool ValidateParallelSampleRows(const uint16_t* samples, size_t count, size_t stride,
                                size_t calibrated_start, size_t phase,
                                std::array<uint8_t, kHeight>& starts) {
    constexpr size_t active = kNativeWidth * 2;
    constexpr size_t top = (kNativeHeight - kHeight) / 2;
    if (!samples || phase >= 4 || calibrated_start >= 32 || stride < active + 512 ||
        count < (top + kHeight) * stride)
        return false;
    for (size_t row = 0; row < kHeight; ++row) {
        const auto* line = samples + (top + row) * stride;
        size_t start = 0;
        while (start < 32 && uint8_t(line[start]) == 0)
            ++start;
        if (start == 32 || start + active >= stride || uint8_t(line[start + active - 1]) == 0 ||
            start + 1 < calibrated_start || start > calibrated_start + 1 ||
            !std::all_of(line + start + active, line + stride,
                         [](uint16_t value) { return uint8_t(value) == 0; }))
            return false;
        starts[row] = static_cast<uint8_t>(start);
    }
    return true;
}

void CompactParallelSamples(uint8_t* output, const uint16_t* samples, size_t stride, size_t phase,
                            const std::array<uint8_t, kHeight>& starts) {
    constexpr size_t top = (kNativeHeight - kHeight) / 2;
    constexpr size_t left = kNativeWidth - kWidth;
    // No output writes before ALL 480 source rows pass the same checks as the
    // packed path. The destination is the DMA buffer's prefix; the first raw
    // source row is farther ahead than the entire compacted 640x480 image.
    for (size_t row = 0; row < kHeight; ++row) {
        const auto* line = samples + (top + row) * stride + starts[row] + phase + left;
        auto* destination = output + row * kWidth * 2;
        for (size_t column = 0; column < kWidth * 2; ++column)
            destination[column] = uint8_t(line[column]);
    }
}

bool CropAlignedParallelSamples(uint8_t* output, const uint16_t* samples, size_t count,
                                size_t stride, size_t calibrated_start, size_t phase) {
    std::array<uint8_t, kHeight> starts{};
    if (!output ||
        !ValidateParallelSampleRows(samples, count, stride, calibrated_start, phase, starts))
        return false;
    CompactParallelSamples(output, samples, stride, phase, starts);
    return true;
}

bool ParallelFrameLengthMatches(size_t received, size_t expected) {
    // The asynchronously sampled VSYNC boundary may include one more/less
    // sample. This says nothing about pixel validity: every cropped row must
    // still pass its blank-boundary and calibrated UYVY phase checks.
    return received && expected &&
           (received > expected ? received - expected : expected - received) <= 1;
}

size_t CalibratedParallelStride(size_t bytes, size_t register_stride) {
    const size_t measured = (bytes + kNativeHeight / 2) / kNativeHeight;
    return measured >= kNativeWidth * 2 && measured <= register_stride &&
                   ParallelFrameLengthMatches(bytes, measured * kNativeHeight)
               ? measured
               : register_stride;
}

size_t ReceiveCalibratedLensFrame(ParallelDvpProbe& rx, size_t target, size_t calibrated_bytes,
                                  size_t stride, size_t start, size_t phase, bool raw = false) {
    // Accept only the observed +/-1 VSYNC end-boundary variation, followed by
    // validation of ALL cropped rows. Missing rows or shifted UYVY data still
    // fail, with one bounded retry while the stream is already running.
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        const size_t bytes = rx.ReceiveFrame(attempt ? "lens_retry" : "lens", target, !raw);
        const bool matching_length = ParallelFrameLengthMatches(bytes, calibrated_bytes);
        if (matching_length &&
            (raw ? CropAlignedParallelSamples(rx.payload, rx.frame_samples, bytes, stride, start,
                                              phase)
                 : CropAlignedParallelScene(rx.payload, bytes, stride, start, phase)))
            return calibrated_bytes;
        if (bytes != 0)
            rx.last_error =
                !matching_length
                    ? "Camera frame length mismatch: received=" + std::to_string(bytes) +
                          " expected=" + std::to_string(calibrated_bytes)
                    : "Camera frame row boundary or UYVY alignment rejected";
        ESP_LOGW(kTag, "DVP lens frame rejected: bytes=%u calibrated=%u attempt=%u/2",
                 unsigned(bytes), unsigned(calibrated_bytes), attempt + 1);
    }
    return 0;
}

bool FinishParallelFrame(uint8_t* scene, std::string& jpeg, int quality, size_t limit,
                         std::string& preview_rgb565, bool local_rgb565_only) {
    if (ConvertUyvyPreview(scene, preview_rgb565)) {
        // Local LCD preview consumes RGB565 directly. JPEG size/encoder
        // failures must not veto an otherwise validated, convertible frame.
        if (local_rgb565_only)
            return true;
    } else {
        ESP_LOGW(kTag, "Uncompressed preview conversion unavailable; using JPEG preview");
    }
    return EncodeUyvyJpeg(scene, jpeg, quality, limit);
}

struct ParallelLiveHooks {
    void* context;
    bool (*keep_running)(void*);
    bool (*present)(void*, uint8_t*);
    void (*dropped)(void*);
};

struct ParallelVideoFrameExchange {
    enum class State { Free, Writing, Ready, Reading };
    struct Slot {
        uint8_t* pixels;
        State state = State::Free;
    };
    Slot slots[2];
    std::mutex mutex;
    bool closed = false;
    unsigned superseded = 0;

    int BeginWrite() {
        std::lock_guard lock(mutex);
        if (closed)
            return -1;
        for (int index = 0; index < 2; ++index) {
            if (slots[index].state == State::Free) {
                slots[index].state = State::Writing;
                return index;
            }
        }
        for (int index = 0; index < 2; ++index) {
            if (slots[index].state == State::Ready) {
                ++superseded;
                slots[index].state = State::Writing;
                return index;
            }
        }
        return -1;
    }

    bool Publish(int index) {
        std::lock_guard lock(mutex);
        if (index < 0 || index >= 2 || slots[index].state != State::Writing)
            return false;
        if (closed) {
            slots[index].state = State::Free;
            return false;
        }
        for (int other = 0; other < 2; ++other) {
            if (other != index && slots[other].state == State::Ready) {
                ++superseded;
                slots[other].state = State::Free;
            }
        }
        slots[index].state = State::Ready;
        return true;
    }

    void DiscardWrite(int index) {
        std::lock_guard lock(mutex);
        if (index >= 0 && index < 2 && slots[index].state == State::Writing)
            slots[index].state = State::Free;
    }

    int BeginRead() {
        std::lock_guard lock(mutex);
        if (closed)
            return -1;
        for (int index = 0; index < 2; ++index) {
            if (slots[index].state == State::Ready) {
                slots[index].state = State::Reading;
                return index;
            }
        }
        return -1;
    }

    void EndRead(int index) {
        std::lock_guard lock(mutex);
        if (index >= 0 && index < 2 && slots[index].state == State::Reading)
            slots[index].state = State::Free;
    }

    void Close() {
        std::lock_guard lock(mutex);
        closed = true;
        for (auto& slot : slots)
            if (slot.state == State::Ready)
                slot.state = State::Free;
    }
};

bool PumpCopiedParallelLiveFrames(ParallelDvpProbe& rx, size_t target, size_t bytes, size_t stride,
                                  size_t start, size_t phase, ParallelLiveHooks& live) {
    gLivePipeline.store(1);
    constexpr size_t frame_bytes = kWidth * kHeight * 2;
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> first(
        static_cast<uint8_t*>(heap_caps_malloc(frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
        heap_caps_free);
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> second(
        static_cast<uint8_t*>(heap_caps_malloc(frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
        heap_caps_free);
    if (!first || !second) {
        rx.last_error = "Cannot allocate two camera video buffers";
        return false;
    }
    ParallelVideoFrameExchange frames{{{first.get()}, {second.get()}}};
    struct Renderer {
        ParallelVideoFrameExchange& frames;
        ParallelLiveHooks& live;
        std::atomic<bool> stop{false}, done{false}, failed{false};
        std::atomic<unsigned> presented{0};
    } renderer{frames, live};
    const auto task = xTaskCreate(
        [](void* context) {
            auto& renderer = *static_cast<Renderer*>(context);
            while (!renderer.stop.load() && renderer.live.keep_running(renderer.live.context)) {
                const int index = renderer.frames.BeginRead();
                if (index < 0) {
                    vTaskDelay(1);
                    continue;
                }
                // A published frame owns its pixels until EndRead. Reception
                // may overwrite the DMA buffer while conversion/LCD work runs.
                const bool shown = !renderer.stop.load() &&
                                   renderer.live.keep_running(renderer.live.context) &&
                                   renderer.live.present(renderer.live.context,
                                                         renderer.frames.slots[index].pixels);
                renderer.frames.EndRead(index);
                if (!shown) {
                    if (!renderer.stop.load() && renderer.live.keep_running(renderer.live.context))
                        renderer.failed.store(true);
                    break;
                }
                renderer.presented.fetch_add(1);
            }
            // Do not touch the stack-owned context after publishing done.
            renderer.done.store(true);
            vTaskDelete(nullptr);
        },
        "s31_video_panel", 16384, &renderer, 1, nullptr);
    if (task != pdPASS) {
        rx.last_error = "Cannot allocate camera video renderer task";
        return false;
    }
    unsigned acquired = 0, consecutive_bad = 0;
    bool receive_failed = false;
    while (!renderer.failed.load() && live.keep_running(live.context)) {
        const size_t received =
            ReceiveCalibratedLensFrame(rx, target, bytes, stride, start, phase, true);
        if (!live.keep_running(live.context) || renderer.failed.load())
            break;
        if (received != bytes) {
            live.dropped(live.context);
            if (++consecutive_bad >= 3) {
                receive_failed = true;
                break;
            }
            continue;
        }
        consecutive_bad = 0;
        const int index = frames.BeginWrite();
        if (index < 0) {
            rx.last_error = "Camera video exchange has no writable slot";
            receive_failed = true;
            break;
        }
        std::memcpy(frames.slots[index].pixels, rx.payload, frame_bytes);
        if (!frames.Publish(index)) {
            rx.last_error = "Camera video exchange closed before frame publication";
            receive_failed = true;
            break;
        }
        ++acquired;
        vTaskDelay(1);
    }
    frames.Close();
    renderer.stop.store(true);
    // The callbacks refer to CaptureJpeg's scoped power/watchdog context.
    // Join before releasing it or either pixel slot. Never delete a renderer
    // while it may own the LVGL lock; the independent watchdog remains armed.
    while (!renderer.done.load())
        vTaskDelay(1);
    ESP_LOGI(kTag, "DVP video pipeline ended: acquired=%u presented=%u superseded=%u", acquired,
             renderer.presented.load(), frames.superseded);
    if (renderer.failed.load())
        rx.last_error = "Camera video conversion, LCD delivery or progress watchdog failed";
    else if (!renderer.presented.load() && rx.last_error.empty())
        rx.last_error = "Camera video stopped before its first complete LCD frame";
    return !receive_failed && !renderer.failed.load() && renderer.presented.load() > 0;
}

bool PumpParallelLiveFrames(ParallelDvpProbe& rx, size_t target, size_t bytes, size_t stride,
                            size_t start, size_t phase, ParallelLiveHooks& live) {
    constexpr size_t bottom = (kNativeHeight - kHeight) / 2 + kHeight;
    constexpr size_t blank_rows = 750 - kNativeHeight + 24;
    constexpr size_t eof_bytes = 16 * ParallelDvpProbe::kDmaBlock;
    const size_t region_samples = bottom * stride;
    const size_t receive_bytes = 2 * (bottom + blank_rows) * stride;
    const size_t capacity = ((receive_bytes + 512 * 1024 + eof_bytes - 1) / eof_bytes) * eof_bytes;
    constexpr uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    // Keep room for conversion/LCD and subsequent voice activity. The original
    // full-frame path remains available when two raw DMA buffers cannot fit.
    if (capacity > ParallelDvpProbe::kFrameBytes ||
        heap_caps_get_free_size(caps) + rx.storage_bytes < 2 * capacity + 1024 * 1024 ||
        heap_caps_get_largest_free_block(caps) < capacity) {
        ESP_LOGI(kTag, "DVP video pipeline kind=copied_frame (raw DMA headroom unavailable)");
        return PumpCopiedParallelLiveFrames(rx, target, bytes, stride, start, phase, live);
    }
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> first(
        static_cast<uint8_t*>(heap_caps_aligned_alloc(64, capacity, caps)), heap_caps_free);
    if (!first) {
        ESP_LOGI(kTag, "DVP video pipeline kind=copied_frame (first raw allocation unavailable)");
        return PumpCopiedParallelLiveFrames(rx, target, bytes, stride, start, phase, live);
    }
    if (!rx.ReleaseOwnedStorage()) {
        rx.last_error = "Cannot release calibration DMA storage while receiver is enabled";
        return false;
    }
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> second(
        static_cast<uint8_t*>(heap_caps_aligned_alloc(64, capacity, caps)), heap_caps_free);
    if (!second) {
        rx.last_error = "Cannot allocate second raw camera DMA buffer";
        return false;
    }
    ParallelVideoFrameExchange frames{{{first.get()}, {second.get()}}};
    struct View {
        const uint16_t* samples = nullptr;
        std::array<uint8_t, kHeight> starts{};
    } views[2];
    struct Renderer {
        ParallelVideoFrameExchange& frames;
        ParallelLiveHooks& live;
        View* views;
        size_t stride, phase;
        std::atomic<bool> stop{false}, done{false}, failed{false};
        std::atomic<unsigned> presented{0};
    } renderer{frames, live, views, stride, phase};
    if (xTaskCreate(
            [](void* context) {
                auto& renderer = *static_cast<Renderer*>(context);
                while (!renderer.stop.load() && renderer.live.keep_running(renderer.live.context)) {
                    const int index = renderer.frames.BeginRead();
                    if (index < 0) {
                        vTaskDelay(1);
                        continue;
                    }
                    // This raw buffer remains Reading until conversion and
                    // submission finish. DMA can only target the other slot.
                    auto& view = renderer.views[index];
                    auto* pixels = renderer.frames.slots[index].pixels;
                    CompactParallelSamples(pixels, view.samples, renderer.stride, renderer.phase,
                                           view.starts);
                    const bool shown = !renderer.stop.load() &&
                                       renderer.live.keep_running(renderer.live.context) &&
                                       renderer.live.present(renderer.live.context, pixels);
                    renderer.frames.EndRead(index);
                    if (!shown) {
                        if (!renderer.stop.load() &&
                            renderer.live.keep_running(renderer.live.context))
                            renderer.failed.store(true);
                        break;
                    }
                    renderer.presented.fetch_add(1);
                }
                renderer.done.store(true);
                vTaskDelete(nullptr);
            },
            "s31_video_raw", 16384, &renderer, 1, nullptr) != pdPASS) {
        rx.last_error = "Cannot allocate raw camera video renderer";
        return false;
    }
    ESP_LOGI(kTag, "DVP video pipeline kind=raw_roi target=%u capacity=%u region_samples=%u",
             unsigned(receive_bytes), unsigned(capacity), unsigned(region_samples));
    gLivePipeline.store(2);
    unsigned acquired = 0, consecutive_bad = 0;
    bool failed = false;
    while (!renderer.failed.load() && live.keep_running(live.context)) {
        const int index = frames.BeginWrite();
        if (index < 0) {
            rx.last_error = "Raw camera video exchange has no writable slot";
            failed = true;
            break;
        }
        bool valid = false;
        const int64_t begin = esp_timer_get_time();
        for (unsigned attempt = 0; attempt < 2 && live.keep_running(live.context); ++attempt) {
            if (!rx.UseFrameStorage(frames.slots[index].pixels, capacity)) {
                rx.last_error = "Cannot bind an inactive raw camera DMA buffer";
                break;
            }
            const size_t received = rx.ReceiveFrame(attempt ? "live_roi_retry" : "live_roi",
                                                    receive_bytes, false, region_samples);
            if (received && live.keep_running(live.context) &&
                ValidateParallelSampleRows(rx.frame_samples, received, stride, start, phase,
                                           views[index].starts)) {
                views[index].samples = rx.frame_samples;
                valid = true;
                break;
            }
            if (received)
                rx.last_error = "Camera display region row boundary or UYVY alignment rejected";
        }
        if (!live.keep_running(live.context) || renderer.failed.load()) {
            frames.DiscardWrite(index);
            break;
        }
        if (!valid) {
            frames.DiscardWrite(index);
            live.dropped(live.context);
            if (++consecutive_bad >= 3) {
                failed = true;
                break;
            }
            continue;
        }
        consecutive_bad = 0;
        if (!frames.Publish(index)) {
            failed = true;
            rx.last_error = "Raw camera video exchange closed before publication";
            break;
        }
        if (++acquired % 30 == 1)
            ESP_LOGI(kTag, "Live raw region capture+validate us=%llu",
                     (unsigned long long)(esp_timer_get_time() - begin));
    }
    frames.Close();
    renderer.stop.store(true);
    while (!renderer.done.load())
        vTaskDelay(1);
    // Delete/quiesce the receiver before either raw DMA destination is freed.
    // An exceptional close failure transfers ownership back to its scope.
    if (!rx.CloseReceiver()) {
        rx.RetainFrameStorage(first.release(), second.release());
        rx.last_error = "Cannot quiesce raw camera DMA receiver; storage retained";
        failed = true;
    }
    if (renderer.failed.load())
        rx.last_error = "Raw camera conversion, LCD delivery or progress watchdog failed";
    else if (!renderer.presented.load() && rx.last_error.empty())
        rx.last_error = "Raw camera stream stopped before its first complete LCD frame";
    ESP_LOGI(kTag,
             "DVP raw video pipeline ended: acquired=%u presented=%u superseded=%u reused_blank=%u",
             acquired, renderer.presented.load(), frames.superseded, rx.reused_blank_starts);
    return !failed && !renderer.failed.load() && renderer.presented.load() > 0;
}

struct ParallelCalibration {
    size_t bytes = 0, stride = 0, offset = 0, start = 0, phase = 0;
};

bool ReceiveParallelCalibration(ParallelDvpProbe& rx, size_t target, size_t register_stride,
                                int edge, ParallelCalibration& calibration,
                                ParallelLiveHooks* live = nullptr) {
    calibration = {};
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (live && !live->keep_running(live->context)) {
            rx.last_error = "Camera calibration cancelled or deadline expired";
            return false;
        }
        const size_t bytes =
            rx.ReceiveFrame(attempt ? "solid_pattern_retry" : "solid_pattern", target);
        if (live && !live->keep_running(live->context)) {
            rx.last_error = "Camera calibration cancelled or deadline expired";
            return false;
        }
        if (bytes >= kNativeWidth * kNativeHeight * 2) {
            size_t stride = CalibratedParallelStride(bytes, register_stride);
            size_t offset = FindParallelActiveRow(rx.payload, bytes, stride);
            if (offset == bytes && stride != register_stride) {
                offset = FindParallelActiveRow(rx.payload, bytes, register_stride);
                if (offset != bytes)
                    stride = register_stride;
            }
            if (offset != bytes) {
                const auto [start, phase] =
                    CalibratedParallelOrigin(rx.payload, bytes, stride, offset);
                if (start != stride && ParallelFrameLengthMatches(bytes, stride * kNativeHeight)) {
                    calibration = {stride * kNativeHeight, stride, offset, start, phase};
                    return true;
                }
                rx.last_error = "Camera calibration row origin or frame length rejected";
            } else {
                rx.last_error = "Camera calibration pattern does not match measured row spacing";
            }
            LogParallelPattern(rx.payload, bytes, stride, edge);
        } else if (rx.last_error.empty()) {
            rx.last_error = "Camera calibration DMA frame incomplete";
        }
        ESP_LOGW(kTag, "DVP calibration not ready: attempt=%u/2 bytes=%u reason=%s", attempt + 1,
                 unsigned(bytes), rx.last_error.c_str());
        // Keep test-pattern output and its PLL running for one further frame.
        // Never accept the initial lens/blank frame as a calibrated picture.
    }
    return false;
}

bool TryCaptureParallelFrame(int fd, std::string& jpeg, int quality, size_t limit,
                             std::string& preview_rgb565, bool local_rgb565_only,
                             ParallelLiveHooks* live = nullptr, std::string* failure = nullptr) {
    auto fail = [&](const std::string& reason) {
        if (failure)
            *failure = reason;
        return false;
    };
    const int hts_high = ReadSensorRegister(fd, 0x320c);
    const int hts_low = ReadSensorRegister(fd, 0x320d);
    const int vts_high = ReadSensorRegister(fd, 0x320e);
    const int vts_low = ReadSensorRegister(fd, 0x320f);
    if (hts_high < 0 || hts_low < 0 || vts_high < 0 || vts_low < 0)
        return fail("Cannot read camera horizontal/vertical timing registers");
    const size_t register_stride = 2 * ((hts_high << 8) | hts_low);
    const size_t rows = (vts_high << 8) | vts_low;
    ESP_LOGI(kTag, "DVP VSYNC timing: stride=%u rows=%u", unsigned(register_stride),
             unsigned(rows));
    if (register_stride != 3332 || rows != 750 || ReadSensorRegister(fd, 0x3100) != 0)
        return fail("Camera timing or initial standby readback mismatch");

    const std::array<int, 4> original = {
        ReadSensorRegister(fd, 0x0100), ReadSensorRegister(fd, 0x0101),
        ReadSensorRegister(fd, 0x0102), ReadSensorRegister(fd, 0x0103)};
    if (std::any_of(original.begin(), original.end(), [](int value) { return value < 0; }) ||
        (original[0] & 0x80))
        return fail("Cannot verify camera lens/test-pattern register state");
    const std::array<int, 4> test_color = {(original[0] & 0x20) | 0x98, 0xe0, 0x20, 0x40};
    auto set_pattern = [&](const std::array<int, 4>& values) {
        bool verified = true;
        for (unsigned i = 0; i < values.size(); ++i) {
            const uint16_t address = 0x0100 + i;
            verified = WriteSensorRegister(fd, address, values[i]) &&
                       ReadSensorRegister(fd, address) == values[i] && verified;
        }
        return verified;
    };
    const size_t target = 2 * (rows + 24) * register_stride;
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> scene(nullptr, heap_caps_free);
    for (auto edge : {PARLIO_SAMPLE_EDGE_POS, PARLIO_SAMPLE_EDGE_NEG}) {
        if (live && !live->keep_running(live->context))
            return fail("Camera stopped before calibration");
        ParallelDvpProbe rx;
        if (!rx.Open(true, edge)) {
            ESP_LOGW(kTag, "DVP VSYNC receiver could not be opened");
            return fail("Cannot open input-only camera DMA receiver");
        }
        rx.quiet = live != nullptr;
        ESP_LOGI(kTag, "DVP VSYNC raw sample_edge=%d", int(edge));
        ParallelCalibration calibration;
        bool calibrated = false;
        if (set_pattern(test_color) && SetParallelSensorStreaming(fd, true)) {
            vTaskDelay(pdMS_TO_TICKS(220));
            calibrated = ReceiveParallelCalibration(rx, target, register_stride, int(edge),
                                                    calibration, live);
        }
        // Keep the sensor PLL/output phase running while changing only the
        // documented test-pattern registers. Restarting the stream between
        // calibration and the lens frame can invalidate the byte phase.
        if (live && (gLivePreviewExpired.load() ||
                     gpio_get_level(CAMERA_POWER_GPIO) != CAMERA_POWER_ON_LEVEL))
            return fail("Camera calibration ended after its power deadline");
        if (!set_pattern(original))
            return fail("Cannot restore camera lens/test-pattern registers");
        if (!calibrated) {
            fail(rx.last_error.empty() ? "Cannot start or verify camera calibration pattern"
                                       : "Camera calibration: " + rx.last_error);
            if (!SetParallelSensorStreaming(fd, false))
                return fail("Cannot stop camera stream after incomplete calibration");
            continue;
        }
        const auto [bytes, stride, offset, active_start, phase] = calibration;
        ESP_LOGI(kTag, "DVP VSYNC calibrated offset=%u stride=%u edge=%d", unsigned(offset),
                 unsigned(stride), int(edge));
        ESP_LOGI(kTag, "DVP calibrated row origin=%u phase=%u", unsigned(active_start),
                 unsigned(phase));

        size_t scene_bytes = 0;
        if (ReadSensorRegister(fd, 0x3100) == 1 && ReadSensorRegister(fd, 0x0179) == 2) {
            // At 8 MHz the documented mode delivers about five frames/s.
            // Give auto exposure several lens frames, rather than capturing
            // the first frame immediately after disabling the test pattern.
            vTaskDelay(pdMS_TO_TICKS(1200));
            if (live) {
                const bool succeeded =
                    PumpParallelLiveFrames(rx, target, bytes, stride, active_start, phase, *live);
                // The independent deadline can already have removed power.
                // Do not issue new SCCB writes to an unpowered module.
                if (gpio_get_level(CAMERA_POWER_GPIO) == CAMERA_POWER_ON_LEVEL &&
                    !SetParallelSensorStreaming(fd, false) && !gLivePreviewExpired.load())
                    return fail("Cannot verify camera standby after live stream");
                ESP_LOGI(kTag, "DVP live stream ended: succeeded=%d deadline=%d", succeeded,
                         gLivePreviewExpired.load());
                return succeeded ||
                       fail(rx.last_error.empty() ? "Camera live stream ended" : rx.last_error);
            }
            scene_bytes =
                ReceiveCalibratedLensFrame(rx, target, bytes, stride, active_start, phase);
        }
        if (!SetParallelSensorStreaming(fd, false))
            return fail("Cannot verify camera standby after frame acquisition");
        ESP_LOGI(
            kTag,
            "DVP lens AEC registers auto=%d int_hi=%d int_lo=%d gain_hi=%d gain_lo=%d digital=%d",
            ReadSensorRegister(fd, 0x0070), ReadSensorRegister(fd, 0x008d),
            ReadSensorRegister(fd, 0x008e), ReadSensorRegister(fd, 0x008b),
            ReadSensorRegister(fd, 0x008c), ReadSensorRegister(fd, 0x009e));
        if (scene_bytes != bytes) {
            fail(rx.last_error.empty() ? "Camera lens stream state readback mismatch"
                                       : rx.last_error);
            continue;
        }
        std::array<uint64_t, 4> sums{};
        uint64_t even_delta = 0, odd_delta = 0;
        for (size_t i = 0; i < kWidth * kHeight * 2; i += 4) {
            for (size_t phase = 0; phase < 4; ++phase)
                sums[phase] += rx.payload[i + phase];
            even_delta += std::abs(int(rx.payload[i]) - int(rx.payload[i + 2]));
            odd_delta += std::abs(int(rx.payload[i + 1]) - int(rx.payload[i + 3]));
        }
        constexpr size_t pairs = kWidth * kHeight / 2;
        ESP_LOGI(kTag, "DVP pixel phases means=%u,%u,%u,%u even_delta=%u odd_delta=%u",
                 unsigned(sums[0] / pairs), unsigned(sums[1] / pairs), unsigned(sums[2] / pairs),
                 unsigned(sums[3] / pairs), unsigned(even_delta / pairs),
                 unsigned(odd_delta / pairs));
        scene.reset(static_cast<uint8_t*>(
            heap_caps_malloc(kWidth * kHeight * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        if (!scene)
            return fail("Cannot allocate independent camera image buffer");
        std::memcpy(scene.get(), rx.payload, kWidth * kHeight * 2);
        break;
    }
    // Release the multi-megabyte DMA buffer, descriptors and receiver before
    // allocating JPEG work buffers. The encoder sees an independent CPU copy.
    if (!scene)
        return false;
    ESP_LOGI(kTag, "DVP encoder heap=%u psram=%u stack_free=%u",
             unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
             unsigned(uxTaskGetStackHighWaterMark(nullptr)));
    return FinishParallelFrame(scene.get(), jpeg, quality, limit, preview_rgb565,
                               local_rgb565_only);
}
#endif
}  // namespace

void S31Camera::BeginOperation(const char* operation) {
    std::lock_guard lock(status_mutex_);
    operation_ = operation;
    operation_result_ = "in_progress";
    error_.clear();
    failure_stage_.clear();
}

bool S31Camera::Fail(const std::string& reason, const char* stage) {
    jpeg_.clear();
    std::string{}.swap(preview_rgb565_);
    std::lock_guard lock(status_mutex_);
    error_ = reason;
    failure_stage_ = stage;
    operation_result_ = failure_stage_ == "electrical_guard" ? "blocked" : "failed";
    ESP_LOGW(kTag, "Camera stage=%s: %s", stage, reason.c_str());
    return false;
}

void S31Camera::SetExplainUrl(const std::string& url, const std::string& token) {
    std::lock_guard lock(status_mutex_);
    explain_url_ = url;
    explain_token_ = token;
}

std::string S31Camera::Status() {
    // Rendering commits hold the lease before updating status. Sample this
    // flag first, so a status read never reverses that lock order.
    const bool remote_active = remote_preview_lease_.Active(esp_timer_get_time());
    std::lock_guard lock(status_mutex_);
    auto* j = cJSON_CreateObject();
    if (!j)
        return "{}";
    cJSON_AddNumberToObject(j, "diagnosticVersion", 4);
    cJSON_AddNumberToObject(j, "resetReason", esp_reset_reason());
    cJSON_AddNumberToObject(j, "uptimeMs", esp_timer_get_time() / 1000);
    cJSON_AddNumberToObject(j, "freePsramBytes",
                            heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(j, "largestPsramBlockBytes",
                            heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    const unsigned pipeline = gLivePipeline.load();
    cJSON_AddStringToObject(j, "livePipeline",
                            pipeline == 2   ? "raw_roi"
                            : pipeline == 1 ? "copied_frame"
                                            : "none");
    // Keep the legacy field for existing callers, but label its evidence.
    cJSON_AddStringToObject(j, "sensor", "SC101IOT");
    cJSON_AddStringToObject(j, "configuredSensor", "SC101IOT");
    cJSON_AddStringToObject(j, "sensorNameSource", "configuration");
    cJSON_AddStringToObject(j, "detectedSensor", identity_ok_.load() ? "SC101IOT" : "");
    cJSON_AddStringToObject(j, "identityEvidence",
                            identity_ok_.load() ? "clocked_sccb_id_probe" : "not_confirmed");
    cJSON_AddBoolToObject(j, "electricalVerified", kElectricalVerified);
    cJSON_AddBoolToObject(j, "referenceBenchEnabled", kReferenceBench);
    cJSON_AddBoolToObject(j, "normalCaptureAllowed", kElectricalVerified);
    cJSON_AddBoolToObject(j, "remotePreviewActive", remote_active);
    cJSON_AddBoolToObject(j, "referenceIdentityPassed", reference_identity_ok_.load());
    cJSON_AddBoolToObject(j, "lastIdentityClockStarted", identity_clock_started_.load());
    cJSON_AddNumberToObject(j, "identityDurationMs", identity_duration_ms_.load());
    cJSON_AddBoolToObject(j, "powerGateOff",
                          gpio_get_level(CAMERA_POWER_GPIO) == CAMERA_POWER_OFF_LEVEL);
    cJSON_AddNumberToObject(j, "idleAddress68", idle_address_.load());
    cJSON_AddNumberToObject(j, "gpio10", gpio_get_level(CAMERA_POWER_GPIO));
    cJSON_AddBoolToObject(j, "railVoltageMeasured", false);
    cJSON_AddBoolToObject(j, "logicVoltageMeasured", false);
    cJSON_AddStringToObject(j, "powerStateEvidence", "gpio10_pad_level_only");
    cJSON_AddNumberToObject(j, "xclkGpio", CAMERA_XCLK_GPIO);
    cJSON_AddNumberToObject(j, "configuredXclkHz", kXclkHz);
    cJSON_AddStringToObject(j, "configuredCaptureXclkSource", "ledc_timer3_channel7");
    // This API only reads the IO configuration; it does not drive or probe pins.
    gpio_io_config_t clock = {};
    const char* drive = "unavailable";
    if (gpio_get_io_config(CAMERA_XCLK_GPIO, &clock) == ESP_OK) {
        drive = DescribeClockDrive(clock);
        cJSON_AddNumberToObject(j, "xclkMuxFunction", clock.fun_sel);
        cJSON_AddNumberToObject(j, "xclkMatrixSignal", clock.sig_out);
        cJSON_AddBoolToObject(j, "xclkGpioOutputEnabled", clock.oe);
        cJSON_AddBoolToObject(j, "xclkInputEnabled", clock.ie);
        cJSON_AddBoolToObject(j, "xclkPeripheralOeSelected", clock.oe_ctrl_by_periph);
    }
    cJSON_AddStringToObject(j, "xclkDriveState", drive);
    cJSON_AddNumberToObject(j, "capturedFrames", frame_count_.load());
    cJSON_AddNumberToObject(j, "identityPid", identity_pid_.load());
    cJSON_AddBoolToObject(j, "identityReadSucceeded", identity_ok_.load());
    cJSON_AddBoolToObject(j, "visionEndpointConfigured", !explain_url_.empty());
    cJSON_AddStringToObject(j, "lastOperation", operation_.c_str());
    cJSON_AddStringToObject(j, "operationResult", operation_result_.c_str());
    cJSON_AddStringToObject(j, "failureStage", failure_stage_.c_str());
    cJSON_AddStringToObject(j, "previewResult", preview_result_.c_str());
    cJSON_AddStringToObject(j, "previewSource", preview_source_.c_str());
    cJSON_AddStringToObject(j, "previewError", preview_error_.c_str());
    cJSON_AddStringToObject(j, "lastError", error_.c_str());
    char* raw = cJSON_PrintUnformatted(j);
    std::string result = raw ? raw : "{}";
    cJSON_free(raw);
    cJSON_Delete(j);
    return result;
}

bool S31Camera::ProbeIdleBus(bool documented_reference) {
    // SCCB also uses the board's 3.3V pull-ups. Parking XCLK alone does not
    // establish that an added low-voltage module can tolerate an ID probe.
    // All bus/power paths share this guard, including explicit diagnostics.
    if (!kElectricalVerified && !(documented_reference && kReferenceBench))
        return Fail("Camera bus/power held OFF: module supply and signal compatibility unverified",
                    "electrical_guard");
    if (gpio_get_level(CAMERA_POWER_GPIO) != CAMERA_POWER_OFF_LEVEL)
        return Fail("Camera power is unexpectedly active; refusing initialization",
                    "power_preflight");
    const esp_err_t result = i2c_master_probe(bus_, kAddress, 30);
    idle_address_.store(result == ESP_OK ? 1 : result == ESP_ERR_NOT_FOUND ? 0 : 2);
    if (result == ESP_OK)
        return Fail(
            "0x68 responds while camera power is OFF: check BMI270/address conflict or back-power",
            "idle_bus");
    if (result != ESP_ERR_NOT_FOUND)
        return Fail("Shared I2C bus check failed; camera remains OFF", "idle_bus");
    return true;
}

std::string S31Camera::CheckIdleBus() {
    std::unique_lock lock(operation_mutex_, std::try_to_lock);
    if (!lock.owns_lock())
        return "{\"busy\":true}";
    BeginOperation("idle_bus_check");
    if (ProbeIdleBus()) {
        std::lock_guard status_lock(status_mutex_);
        operation_result_ = "succeeded";
    }
    return Status();
}

std::string S31Camera::ProbeIdentity(bool documented_reference) {
    std::unique_lock lock(operation_mutex_, std::try_to_lock);
    if (!lock.owns_lock())
        return "{\"busy\":true}";
    BeginOperation(documented_reference ? "reference_identity_probe" : "identity_probe");
    const int64_t started = esp_timer_get_time();
    ProbeIdentityUnderPower(documented_reference);
    identity_duration_ms_.store(static_cast<unsigned>((esp_timer_get_time() - started) / 1000));
    // The helper has already removed sensor power before status is returned.
    return Status();
}

bool S31Camera::ProbeIdentityUnderPower(bool documented_reference) {
    if (!ProbeIdleBus(documented_reference))
        return false;
    identity_ok_.store(false);
    identity_pid_.store(0);
    reference_identity_ok_.store(false);
    identity_clock_started_.store(false);
    if (esp_gpio_is_reserved(1ULL << CAMERA_XCLK_GPIO))
        return Fail("Camera clock pin is reserved by another driver; power remains OFF",
                    "clock_owner");
    if (ParkCameraClock() != ESP_OK)
        return Fail("Cannot park XCLK; identity probe power remains OFF", "clock_park");
    CameraPowerSession session;
    const esp_timer_create_args_t timer = {
        .callback =
            [](void*) {
                gIdentityProbeExpired.store(true);
                ParkCameraClock();
                gpio_set_level(CAMERA_POWER_GPIO, CAMERA_POWER_OFF_LEVEL);
            },
        .dispatch_method = ESP_TIMER_TASK,
        .name = "s31_camera_id_off",
    };
    if (esp_timer_create(&timer, &session.watchdog) != ESP_OK)
        return Fail("Cannot create identity-probe power watchdog", "probe_timer");
    if (esp_cam_sensor_xclk_allocate(ESP_CAM_SENSOR_XCLK_LEDC, &session.clock) != ESP_OK)
        return Fail("Cannot allocate identity XCLK", "clock_allocate");
    if (gpio_set_level(CAMERA_POWER_GPIO, CAMERA_POWER_ON_LEVEL) != ESP_OK)
        return Fail("Cannot enable identity-probe rail", "probe_power");
    vTaskDelay(pdMS_TO_TICKS(20));
    // This checks the gate-control pad, not the downstream supply voltage.
    // Do not clock the sensor if the requested ON level did not reach the pad.
    if (gpio_get_level(CAMERA_POWER_GPIO) != CAMERA_POWER_ON_LEVEL)
        return Fail("Identity-probe power-control pad did not reach ON", "probe_power");
    const auto clock = CameraClockConfig();
    session.clock_attempted = true;
    if (esp_cam_sensor_xclk_start(session.clock, &clock) != ESP_OK)
        return Fail("Cannot start 20MHz identity XCLK", "clock_start");
    session.clock_started = true;
    identity_clock_started_.store(true);
    if (ledc_get_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_3) != kXclkHz)
        return Fail("Identity XCLK timer frequency differs from 20MHz", "clock_frequency");
    gIdentityProbeExpired.store(false);
    if (esp_timer_start_once(session.watchdog, 500000) != ESP_OK)
        return Fail("Cannot arm clock-and-power timeout", "probe_timer_start");
    // The official SC101 BSP waits for XCLK before SCCB. A no-XCLK NACK is not
    // a valid test of the normal startup sequence.
    vTaskDelay(pdMS_TO_TICKS(20));
    if (gIdentityProbeExpired.load())
        return Fail("Clocked identity test expired before SCCB access", "identity_timeout");
    if (gpio_get_level(CAMERA_POWER_GPIO) != CAMERA_POWER_ON_LEVEL)
        return Fail("Identity-probe power-control pad changed before SCCB access", "probe_power");
    if (i2c_master_probe(bus_, kAddress, 30) != ESP_OK)
        return Fail("No camera SCCB ACK after rail and 20MHz XCLK startup", "identity_ack");
    const i2c_device_config_t device = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = kAddress,
        .scl_speed_hz = 100000,
    };
    if (i2c_master_bus_add_device(bus_, &device, &session.device) != ESP_OK)
        return Fail("Cannot add temporary camera SCCB device", "identity_bus");
    const uint8_t page[] = {0xf0, 0x31};
    const uint8_t high_reg = 0xf7, low_reg = 0xf8;
    uint8_t high = 0, low = 0;
    if (i2c_master_transmit(session.device, page, sizeof(page), 50) != ESP_OK ||
        i2c_master_transmit_receive(session.device, &high_reg, 1, &high, 1, 50) != ESP_OK ||
        i2c_master_transmit_receive(session.device, &low_reg, 1, &low, 1, 50) != ESP_OK ||
        gIdentityProbeExpired.load())
        return Fail("Camera SCCB ID read failed; rail will be OFF", "identity_read");
    const uint16_t pid = (static_cast<uint16_t>(high) << 8) | low;
    identity_pid_.store(pid);
    if (pid != 0xda4a)
        return Fail("Unexpected camera ID; full capture remains blocked", "identity_mismatch");
    identity_ok_.store(true);
    reference_identity_ok_.store(documented_reference && kReferenceBench);
    {
        std::lock_guard status_lock(status_mutex_);
        error_.clear();
        operation_result_ = "succeeded";
        failure_stage_.clear();
    }
    ESP_LOGI(kTag, "Clocked SC101IOT identity=0x%04x; stopping XCLK before power-off", pid);
    return true;
}

bool S31Camera::CaptureJpeg(int quality, size_t limit, bool documented_reference,
                            bool slow_reference, bool local_rgb565_only, unsigned live_seconds,
                            bool continuous_live) {
    const bool live_requested = live_seconds != 0 || continuous_live;
    BeginOperation(documented_reference ? "reference_capture" : "capture");
    jpeg_.clear();
    std::string{}.swap(preview_rgb565_);
    {
        std::lock_guard status_lock(status_mutex_);
        preview_result_ = "not_attempted";
        preview_source_ = "not_attempted";
        preview_error_.clear();
    }
    auto complete_capture = [&] {
        if (!live_requested)
            frame_count_.fetch_add(1);
        {
            std::lock_guard lock(status_mutex_);
            error_.clear();
            operation_result_ = "succeeded";
            failure_stage_.clear();
        }
        ESP_LOGI(kTag, "Captured 640x480 SC101IOT frame: jpeg=%u rgb565=%u bytes",
                 unsigned(jpeg_.size()), unsigned(preview_rgb565_.size()));
        return true;
    };
    if (!kElectricalVerified &&
        !(documented_reference && kReferenceBench && reference_identity_ok_.load()))
        return Fail(
            "Camera held OFF: verify added module voltage/logic levels and wiring before enabling "
            "S31_CAMERA_ELECTRICAL_VERIFIED",
            "electrical_guard");
    if (!ProbeIdleBus(documented_reference))
        return false;
    // Espressif tested the native 720p/15 fps register table with 8 MHz XCLK.
    // At that frequency the sensor delivers about 5 fps and a 15 MHz PCLK.
    const unsigned xclk_hz = slow_reference ? kSlowReferenceXclkHz : kXclkHz;
    const unsigned input_window_us = slow_reference ? kSlowInputWindowUs : 150000;
    const size_t width = documented_reference ? kNativeWidth : kWidth;
    const size_t height = documented_reference ? kNativeHeight : kHeight;
    const size_t frame_bytes = width * height * 2;
    const unsigned buffer_count = documented_reference ? 2 : 1;
    // The receiver also allocates an internal fallback frame in PSRAM.
    const size_t required_psram = documented_reference ? 6 * 1024 * 1024 : 2 * 1024 * 1024;
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < required_psram)
        return Fail("Insufficient PSRAM for camera; power remains OFF", "capture_memory");

    if (esp_gpio_is_reserved(1ULL << CAMERA_XCLK_GPIO))
        return Fail("Camera clock pin is reserved by another driver", "clock_owner");
    if (ParkCameraClock() != ESP_OK)
        return Fail("Cannot park capture XCLK; power remains OFF", "clock_park");
    CameraPowerSession power;
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
    if (live_requested) {
        if (!documented_reference || !slow_reference || !local_rgb565_only ||
            (continuous_live ? live_seconds != 0 : (live_seconds > 15 || live_seconds < 5)))
            return Fail("Invalid live-camera configuration", "live_config");
        const unsigned startup_seconds = continuous_live ? 15 : live_seconds;
        gLivePreviewExpired.store(false);
        live_deadline_us_ = esp_timer_get_time() + int64_t(startup_seconds) * 1000000;
        const esp_timer_create_args_t timer = {
            .callback =
                [](void*) {
                    gLivePreviewExpired.store(true);
                    ParkCameraClock();
                    gpio_set_level(CAMERA_POWER_GPIO, CAMERA_POWER_OFF_LEVEL);
                },
            .dispatch_method = ESP_TIMER_TASK,
            .name = "s31_camera_live_off",
        };
        if (esp_timer_create(&timer, &power.watchdog) != ESP_OK ||
            esp_timer_start_once(power.watchdog, int64_t(startup_seconds) * 1000000) != ESP_OK)
            return Fail("Cannot arm live-preview clock-and-power deadline", "live_timer");
    }
#endif
    if (esp_cam_sensor_xclk_allocate(ESP_CAM_SENSOR_XCLK_LEDC, &power.clock) != ESP_OK)
        return Fail("Cannot allocate capture XCLK", "clock_allocate");
    if (live_requested && gLivePreviewExpired.load())
        return Fail("Live preview expired before power-on", "live_timeout");
    if (gpio_set_level(CAMERA_POWER_GPIO, CAMERA_POWER_ON_LEVEL) != ESP_OK)
        return Fail("Cannot enable camera power", "capture_power");
    vTaskDelay(pdMS_TO_TICKS(20));
    if (gpio_get_level(CAMERA_POWER_GPIO) != CAMERA_POWER_ON_LEVEL)
        return Fail("Camera power-control pad did not reach ON", "capture_power");
    if (live_requested && gLivePreviewExpired.load())
        return Fail("Live preview expired before clock start", "live_timeout");
    const auto clock = CameraClockConfig(xclk_hz);
    power.clock_attempted = true;
    if (esp_cam_sensor_xclk_start(power.clock, &clock) != ESP_OK)
        return Fail("Cannot start capture XCLK", "clock_start");
    power.clock_started = true;
    if (ledc_get_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_3) != xclk_hz)
        return Fail("Capture XCLK timer frequency differs from requested frequency",
                    "clock_frequency");
    vTaskDelay(pdMS_TO_TICKS(20));
    if (gpio_get_level(CAMERA_POWER_GPIO) != CAMERA_POWER_ON_LEVEL)
        return Fail("Camera power-control pad changed before video initialization",
                    "capture_power");
    CaptureSession session;
    esp_video_init_dvp_config_t dvp = {};
    dvp.sccb_config.init_sccb = false;
    dvp.sccb_config.i2c_handle = bus_;
    dvp.sccb_config.freq = 100000;
    dvp.reset_pin = GPIO_NUM_NC;
    dvp.pwdn_pin = GPIO_NUM_NC;
    dvp.dvp_pin.data_width = CAM_CTLR_DATA_WIDTH_8;
    for (size_t i = 0; i < std::size(kDvpData); ++i)
        dvp.dvp_pin.data_io[i] = kDvpData[i];
    dvp.dvp_pin.vsync_io = kDvpVsync;
    dvp.dvp_pin.de_io = kDvpHref;
    dvp.dvp_pin.pclk_io = kDvpPclk;
    // GPIO52 stays on the independent, ID-tested 20MHz LEDC clock. Tell DVP
    // that XCLK is supplied externally so receiver setup cannot remap/reset it.
    dvp.dvp_pin.xclk_io = GPIO_NUM_NC;
    dvp.xclk_freq = 0;
    const esp_video_init_config_t init = {.dvp = &dvp};
    // Failed esp_video_init() unwinds its own partial initialization.
    if (esp_video_init_with_flags(&init, ESP_VIDEO_INIT_FLAGS_DVP) != ESP_OK)
        return Fail("SC101IOT sensor detection/initialization failed", "sensor_init");
    session.video = true;
    if (live_requested && gLivePreviewExpired.load())
        return Fail("Live preview expired during initialization", "live_timeout");
    session.fd = open(ESP_VIDEO_DVP_DEVICE_NAME, O_RDWR);
    if (session.fd < 0)
        return Fail("DVP device open failed", "video_open");
    if (documented_reference) {
        ESP_LOGI(kTag, "SC101IOT capture XCLK=%u Hz", xclk_hz);
        LogSensorOutput(session.fd, "initial");
        if (!ResetSc101(session.fd))
            return Fail("SC101IOT identity check after software reset failed", "sensor_reset");
        if (!SelectNativeSc101Format(session.fd, slow_reference ? 15 : 25))
            return Fail("Cannot select native 1280x720 SC101IOT mode", "sensor_format");
        if (!EnsureSc101Pclk(session.fd))
            return Fail("Cannot verify SC101IOT PCLK enable", "sensor_pclk");
        LogSensorOutput(session.fd, "configured");
#if CONFIG_S31_CAMERA_SC101_REFERENCE_BENCH
        if (slow_reference) {
            struct DeliveryContext {
                S31Camera* camera;
                esp_timer_handle_t watchdog;
                bool continuous;
            } delivery{this, power.watchdog, continuous_live};
            ParallelLiveHooks live = {
                .context = &delivery,
                .keep_running =
                    [](void* context) {
                        auto& delivery = *static_cast<DeliveryContext*>(context);
                        auto* camera = delivery.camera;
                        return !camera->live_stop_.load() && !gLivePreviewExpired.load() &&
                               esp_timer_get_time() < camera->live_deadline_us_.load();
                    },
                .present =
                    [](void* context, uint8_t* pixels) {
                        auto& delivery = *static_cast<DeliveryContext*>(context);
                        auto* camera = delivery.camera;
                        const int64_t started = esp_timer_get_time();
                        if (!ConvertUyvyPreview(pixels, camera->preview_rgb565_))
                            return false;
                        const int64_t converted = esp_timer_get_time();
                        const unsigned frame = camera->live_frames_.load() + 1;
                        if (!camera->ShowPreview(frame))
                            return false;
                        if (frame % 15 == 1)
                            ESP_LOGI(kTag, "Live camera display us: convert=%llu present=%llu",
                                     (unsigned long long)(converted - started),
                                     (unsigned long long)(esp_timer_get_time() - converted));
                        if (delivery.continuous && !camera->live_stop_.load() &&
                            !RenewContinuousCameraWatchdog(delivery.watchdog))
                            return false;
                        camera->live_frames_.store(frame);
                        camera->frame_count_.fetch_add(1);
                        ESP_LOGI(kTag, "Live camera frame=%u uptime_ms=%llu", frame,
                                 static_cast<unsigned long long>(esp_timer_get_time() / 1000));
                        return true;
                    },
                .dropped =
                    [](void* context) {
                        auto* camera = static_cast<DeliveryContext*>(context)->camera;
                        const unsigned dropped = camera->live_dropped_.fetch_add(1) + 1;
                        ESP_LOGW(kTag, "Live camera dropped invalid frame: total=%u", dropped);
                    },
            };
            std::string parallel_error;
            if (TryCaptureParallelFrame(session.fd, jpeg_, quality, limit, preview_rgb565_,
                                        local_rgb565_only, live_requested ? &live : nullptr,
                                        &parallel_error))
                return complete_capture();
            if (live_requested)
                return Fail(parallel_error.empty() ? "No complete displayable camera stream"
                                                   : parallel_error,
                            "live_frame");
            const int pattern = ReadSensorRegister(session.fd, 0x0100);
            if (pattern < 0 || (pattern & 0x80) || ReadSensorRegister(session.fd, 0x3100) != 0)
                return Fail("Cannot restore sensor standby and lens mode", "parallel_restore");
            // This bounded local-preview path already used its two sample
            // edges. Do not follow a failed frame with the intrusive DVP
            // register-level diagnostic sequence intended for explicit USB tests.
            return Fail(parallel_error.empty() ? "No complete calibrated parallel camera frame"
                                               : parallel_error,
                        "parallel_frame");
        }
#endif
    }
    // esp_video otherwise defaults to an unbounded DQBUF wait.
    timeval timeout = {.tv_sec = 2, .tv_usec = 0};
    if (ioctl(session.fd, VIDIOC_S_DQBUF_TIMEOUT, &timeout) != 0)
        return Fail("Cannot set bounded camera capture timeout", "frame_timeout_setup");
    v4l2_format fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = width;
    fmt.fmt.pix.height = height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_UYVY;
    // Negotiate the capture output explicitly, including the DVP conversion
    // state. Do not depend on the controller's initial/default format.
    if (ioctl(session.fd, VIDIOC_S_FMT, &fmt) != 0)
        return Fail("Cannot select UYVY capture output", "format_negotiation");
    if (ioctl(session.fd, VIDIOC_G_FMT, &fmt) != 0 || fmt.fmt.pix.width != width ||
        fmt.fmt.pix.height != height || fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_UYVY ||
        (fmt.fmt.pix.bytesperline && fmt.fmt.pix.bytesperline != width * 2))
        return Fail("Unexpected camera format; expected tightly packed UYVY", "format_validation");
    v4l2_requestbuffers request = {};
    request.count = buffer_count;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    request.memory = V4L2_MEMORY_MMAP;
    if (ioctl(session.fd, VIDIOC_REQBUFS, &request) != 0 || request.count != buffer_count)
        return Fail("Cannot allocate DVP frame buffers", "frame_allocation");
    for (unsigned i = 0; i < request.count; ++i) {
        v4l2_buffer buffer = {};
        buffer.type = request.type;
        buffer.memory = request.memory;
        buffer.index = i;
        if (ioctl(session.fd, VIDIOC_QUERYBUF, &buffer) != 0 || buffer.length < frame_bytes)
            return Fail("Invalid DVP frame buffer", "frame_buffer");
        auto& mapping = session.buffers[i];
        mapping.bytes = buffer.length;
        mapping.data = mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, session.fd,
                            buffer.m.offset);
        if (mapping.data == MAP_FAILED || ioctl(session.fd, VIDIOC_QBUF, &buffer) != 0)
            return Fail("Cannot map/queue DVP frame", "frame_queue");
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(session.fd, VIDIOC_STREAMON, &type) != 0)
        return Fail("Cannot start DVP stream", "stream_start");
    session.streaming = true;
    if (documented_reference) {
        LogSensorOutput(session.fd, "streaming");
        LogDvpInputActivity("capture", input_window_us);
    }
    for (int frame = 0; frame < 3; ++frame) {
        v4l2_buffer buffer = {};
        buffer.type = request.type;
        buffer.memory = request.memory;
        if (ioctl(session.fd, VIDIOC_DQBUF, &buffer) != 0) {
            if (documented_reference && frame == 0 && session.StopStreaming())
                ProbeDvpOutputLevels(session.fd, input_window_us);
            return Fail("Camera frame timed out", "frame_dequeue");
        }
        const bool valid = buffer.index < request.count && buffer.bytesused >= frame_bytes &&
                           buffer.bytesused <= session.buffers[buffer.index].bytes &&
                           !(buffer.flags & V4L2_BUF_FLAG_ERROR);
        if (!valid)
            return Fail("Invalid/truncated camera frame", "frame_validation");
        if (frame == 2) {
            auto* pixels = static_cast<uint8_t*>(session.buffers[buffer.index].data);
            if (documented_reference)
                CropUyvyToPreview(pixels, width, height);
            if (!EncodeUyvyJpeg(pixels, jpeg_, quality, limit))
                return Fail("JPEG encoding failed or exceeded frame limit", "jpeg_encoding");
        }
        if (ioctl(session.fd, VIDIOC_QBUF, &buffer) != 0)
            return Fail("Cannot return camera frame", "frame_requeue");
    }
    return complete_capture();
}

bool S31Camera::ShowPreview(unsigned live_frame) {
    std::string failure;
    const bool uncompressed = preview_rgb565_.size() == kWidth * kHeight * 2;
    const auto& pixels = uncompressed ? preview_rgb565_ : jpeg_;
    if (!display_ || pixels.empty()) {
        failure = "Display or captured pixels are unavailable";
    } else if (uncompressed) {
        // ShowCameraPreview synchronously resizes into its own panel buffer
        // before returning. This temporary wrapper never owns source pixels.
        auto result = display_->ShowCameraPreview(
            std::make_unique<BorrowedCameraImage>(reinterpret_cast<const uint8_t*>(pixels.data()),
                                                  pixels.size()),
            live_frame);
        if (!result)
            failure = result.error();
    } else {
        auto* data = heap_caps_malloc(pixels.size(), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!data) {
            failure = "Cannot allocate camera preview copy";
        } else {
            std::memcpy(data, pixels.data(), pixels.size());
            auto result = display_->ShowCameraPreview(
                std::make_unique<LvglAllocatedImage>(
                    data, pixels.size(), kWidth, kHeight, uncompressed ? kWidth * 2 : 0,
                    uncompressed ? LV_COLOR_FORMAT_RGB565 : LV_COLOR_FORMAT_RAW),
                live_frame);
            if (!result)
                failure = result.error();
        }
    }
    if (!live_frame)
        std::string{}.swap(preview_rgb565_);
    std::lock_guard lock(status_mutex_);
    preview_error_ = failure;
    // Submission is distinct from LCD DMA completion and physical backlight.
    preview_result_ = failure.empty() ? "submitted" : "failed";
    preview_source_ = uncompressed ? "uncompressed_rgb565" : "jpeg";
    ESP_LOGI(kTag, "Camera preview source=%s result=%s", preview_source_.c_str(),
             preview_result_.c_str());
    if (!failure.empty()) {
        operation_result_ = "partial_success";
        failure_stage_ = "display_preview";
        error_ = "Frame captured; display preview failed: " + failure;
        ESP_LOGW(kTag, "%s", error_.c_str());
    }
    return failure.empty();
}

bool S31Camera::Capture() {
    if (!CaptureJpeg(75, kJpegLimit))
        return false;
    // A display error must not discard a valid photo intended for Explain().
    ShowPreview();
    return true;
}

std::expected<unsigned, std::string> S31Camera::RequestLocalPreview() {
    if (!kReferenceBench)
        return std::unexpected("Local reference preview is unavailable in this build");
    std::lock_guard lock(local_preview_mutex_);
    if (local_preview_state_ == "queued" || local_preview_state_ == "running")
        return std::unexpected("Camera preview is busy");
    local_preview_id_ = local_preview_id_ >= 0x7fffffff ? 1 : local_preview_id_ + 1;
    local_preview_state_ = "queued";
    preview_mode_ = "single";
    live_stop_.store(false);
    local_preview_error_.clear();
    const BaseType_t created = xTaskCreate(
        [](void* context) {
            auto* camera = static_cast<S31Camera*>(context);
            unsigned request_id;
            {
                std::lock_guard lock(camera->local_preview_mutex_);
                request_id = camera->local_preview_id_;
                camera->local_preview_state_ = "running";
            }
            {
                auto result = camera->RunLocalPreview();
                {
                    std::lock_guard lock(camera->local_preview_mutex_);
                    camera->local_preview_state_ = result ? "succeeded" : "failed";
                    camera->local_preview_error_ = result ? "" : result.error();
                }
                ESP_LOGI(kTag, "Local camera preview request=%u result=%s", request_id,
                         result ? "succeeded" : "failed");
            }
            vTaskDelete(nullptr);
        },
        // PARLIO builds its full-frame DMA descriptor list on this stack.
        "s31_local_photo", 40960, this, 1, nullptr);
    if (created != pdPASS) {
        local_preview_state_ = "failed";
        local_preview_error_ = "Cannot allocate camera preview worker";
        return std::unexpected(local_preview_error_);
    }
    return local_preview_id_;
}

std::expected<unsigned, std::string> S31Camera::RequestLivePreview(unsigned seconds) {
    if (!kReferenceBench || (seconds != 0 && (seconds < 5 || seconds > 15)))
        return std::unexpected("Live camera requires the reference build and a valid duration");
    std::lock_guard lock(local_preview_mutex_);
    if (local_preview_state_ == "queued" || local_preview_state_ == "running") {
        if (preview_mode_ == "live" && live_active_.load() && !live_stop_.load() &&
            live_seconds_.load() == seconds)
            return local_preview_id_;
        return std::unexpected("Camera preview is busy");
    }
    local_preview_id_ = local_preview_id_ >= 0x7fffffff ? 1 : local_preview_id_ + 1;
    local_preview_state_ = "queued";
    local_preview_error_.clear();
    preview_mode_ = "live";
    live_frames_.store(0);
    live_dropped_.store(0);
    live_seconds_.store(seconds);
    live_stop_.store(false);
    live_active_.store(true);
    const BaseType_t created = xTaskCreate(
        [](void* context) {
            auto* camera = static_cast<S31Camera*>(context);
            {
                std::lock_guard lock(camera->local_preview_mutex_);
                camera->local_preview_state_ = "running";
            }
            {
                auto result = camera->RunLivePreview();
                const bool stopped = camera->live_stop_.load();
                std::lock_guard lock(camera->local_preview_mutex_);
                camera->live_active_.store(false);
                camera->local_preview_state_ = result || stopped ? "stopped" : "failed";
                camera->local_preview_error_ = result || stopped ? "" : result.error();
                ESP_LOGI(kTag, "Live camera request=%u result=%s frames=%u",
                         camera->local_preview_id_, camera->local_preview_state_.c_str(),
                         camera->live_frames_.load());
            }
            vTaskDelete(nullptr);
        },
        "s31_live_preview", 40960, this, 1, nullptr);
    if (created != pdPASS) {
        live_active_.store(false);
        local_preview_state_ = "failed";
        local_preview_error_ = "Cannot allocate bounded live-preview worker";
        return std::unexpected(local_preview_error_);
    }
    return local_preview_id_;
}

bool S31Camera::StopLivePreview() {
    remote_preview_lease_.Cancel(esp_timer_get_time());
    {
        std::lock_guard lock(remote_frame_mutex_);
        remote_frame_id_.clear();
        remote_frame_jpeg_.clear();
        remote_frame_error_.clear();
    }
    live_stop_.store(true);
    if (!live_active_.load() && display_)
        display_->ShowCameraPreview(nullptr);
    return true;
}

bool S31Camera::RenewLivePreviewLease(unsigned request_id, unsigned seconds) {
    std::lock_guard lock(local_preview_mutex_);
    const auto now = esp_timer_get_time();
    if (seconds < 5 || seconds > 15 || request_id != local_preview_id_ || preview_mode_ != "live" ||
        live_seconds_.load() != 0 || !live_active_.load() || live_stop_.load() ||
        gLivePreviewExpired.load() || now >= live_deadline_us_.load())
        return false;
    live_deadline_us_.store(now + int64_t(seconds) * 1000000);
    return true;
}

std::expected<void, std::string> S31Camera::RunLivePreview() {
    std::unique_lock lock(operation_mutex_, std::try_to_lock);
    if (!lock.owns_lock())
        return std::unexpected("Camera is busy");
    BeginOperation("reference_live_preview");
    bool captured = false;
    if (!live_stop_.load() && ProbeIdentityUnderPower(true) && !live_stop_.load())
        captured = CaptureJpeg(65, 96 * 1024, true, true, true, live_seconds_.load(),
                               live_seconds_.load() == 0);
    // CaptureJpeg's scoped clock, video and power owners have all unwound.
    if (display_)
        display_->ShowCameraPreview(nullptr);
    jpeg_.clear();
    std::string{}.swap(preview_rgb565_);
    if (captured || live_stop_.load())
        return {};
    std::lock_guard status_lock(status_mutex_);
    return std::unexpected(error_.empty() ? "No live-preview frame was delivered" : error_);
}

std::expected<void, std::string> S31Camera::RunLocalPreview() {
    std::unique_lock lock(operation_mutex_, std::try_to_lock);
    if (!lock.owns_lock())
        return std::unexpected("Camera is busy");
    BeginOperation("reference_identity_probe");
    const int64_t started = esp_timer_get_time();
    const bool identified = ProbeIdentityUnderPower(true);
    identity_duration_ms_.store(static_cast<unsigned>((esp_timer_get_time() - started) / 1000));
    // Use the tested 8 MHz capture directly. Each operation owns its bounded
    // clock/power session and returns to OFF before display/network handling.
    const bool captured = identified && CaptureJpeg(65, 96 * 1024, true, true, true);
    const bool shown = captured && !live_stop_.load() && ShowPreview();
    jpeg_.clear();
    if (live_stop_.load()) {
        if (display_)
            display_->ShowCameraPreview(nullptr);
        std::string{}.swap(preview_rgb565_);
        return {};
    }
    if (!shown) {
        std::lock_guard status_lock(status_mutex_);
        return std::unexpected(error_);
    }
    return {};
}

std::string S31Camera::LocalPreviewStatus() {
    unsigned request_id;
    std::string state, error, mode;
    {
        std::lock_guard lock(local_preview_mutex_);
        request_id = local_preview_id_;
        state = local_preview_state_;
        error = local_preview_error_;
        mode = preview_mode_;
    }
    auto* result = cJSON_Parse(Status().c_str());
    if (!result)
        return "{}";
    cJSON_AddNumberToObject(result, "requestId", request_id);
    cJSON_AddStringToObject(result, "state", state.c_str());
    cJSON_AddStringToObject(result, "requestError", error.c_str());
    cJSON_AddStringToObject(result, "previewMode", mode.c_str());
    cJSON_AddBoolToObject(result, "liveActive", live_active_.load());
    cJSON_AddNumberToObject(result, "liveFrames", live_frames_.load());
    cJSON_AddNumberToObject(result, "liveDroppedFrames", live_dropped_.load());
    cJSON_AddNumberToObject(result, "liveLimitSeconds", live_seconds_.load());
    cJSON_AddBoolToObject(result, "liveContinuous", mode == "live" && live_seconds_.load() == 0);
    cJSON_AddNumberToObject(result, "liveStallTimeoutSeconds", 5);
    if (display_)
        cJSON_AddItemToObject(result, "displayPreview",
                              cJSON_Parse(display_->PreviewStatus().c_str()));
    char* raw = cJSON_PrintUnformatted(result);
    std::string status = raw ? raw : "{}";
    cJSON_free(raw);
    cJSON_Delete(result);
    return status;
}

std::expected<std::string, std::string> S31Camera::PreviewFrame() {
    return PreviewFrameInternal(false);
}

bool S31Camera::RemotePreviewStopped(const std::string& request_id) {
    return remote_preview_lease_.Stopped(request_id, esp_timer_get_time());
}

std::expected<std::string, std::string> S31Camera::RemotePreviewFrame(
    const std::string& request_id) {
    if (!kElectricalVerified)
        return std::unexpected("Camera electrical verification is required for remote preview");
    const auto generation = remote_preview_lease_.Begin(request_id, esp_timer_get_time());
    if (!generation)
        return std::unexpected("Remote camera lease is invalid, stopped, expired or at capacity");
    std::unique_lock lock(operation_mutex_, std::try_to_lock);
    if (!lock.owns_lock())
        return std::unexpected("Camera is busy");
    // The ordinary capture path retains the hardware verification interlock.
    // No reference-bench exception is accepted for network preview frames.
    if (!remote_preview_lease_.Commit(request_id, *generation, esp_timer_get_time(), [] {}))
        return std::unexpected("Remote camera lease was stopped before capture");
    if (!CaptureJpeg(65, 96 * 1024, false)) {
        std::lock_guard status_lock(status_mutex_);
        return std::unexpected(error_);
    }
    std::expected<std::string, std::string> result =
        std::unexpected("Remote camera lease was stopped");
    const bool current = remote_preview_lease_.Commit(
        request_id, *generation, esp_timer_get_time(), [this, &result]() {
            if (!ShowPreview()) {
                std::lock_guard status_lock(status_mutex_);
                result = std::unexpected(error_);
            } else {
                result = std::exchange(jpeg_, {});
            }
        });
    if (!current || !result) {
        jpeg_.clear();
        preview_rgb565_.clear();
    }
    return result;
}

std::expected<std::string, std::string> S31Camera::PollRemotePreviewFrame(
    const std::string& request_id) {
    if (!kElectricalVerified)
        return std::unexpected("Camera electrical verification is required for remote preview");
    const auto generation = remote_preview_lease_.Begin(request_id, esp_timer_get_time());
    if (!generation)
        return std::unexpected("Remote camera lease is invalid, stopped, expired or at capacity");
    std::lock_guard lock(remote_frame_mutex_);
    if (remote_frame_running_)
        return std::string{};
    if (remote_frame_id_ == request_id) {
        if (!remote_frame_error_.empty()) {
            auto error = std::exchange(remote_frame_error_, {});
            remote_frame_id_.clear();
            return std::unexpected(error);
        }
        if (!remote_frame_jpeg_.empty()) {
            std::string jpeg;
            const bool current = remote_preview_lease_.Commit(
                request_id, *generation, esp_timer_get_time(),
                [this, &jpeg]() { jpeg = std::exchange(remote_frame_jpeg_, {}); });
            remote_frame_id_.clear();
            if (!current)
                return std::unexpected("Remote camera lease was stopped");
            return jpeg;
        }
    } else if (!remote_frame_id_.empty() &&
               esp_timer_get_time() - remote_frame_at_ < s31::RemotePreviewLease::kFrameLeaseUs) {
        // A second viewer cannot consume or replace another UUID's ready frame.
        return std::string{};
    }
    struct Job {
        S31Camera* camera;
        std::string id;
    };
    auto* job = new (std::nothrow) Job{this, request_id};
    if (!job)
        return std::unexpected("Cannot allocate remote camera worker");
    remote_frame_id_ = request_id;
    remote_frame_jpeg_.clear();
    remote_frame_error_.clear();
    remote_frame_at_ = esp_timer_get_time();
    remote_frame_running_ = true;
    const auto created = xTaskCreate(
        [](void* context) {
            {
                std::unique_ptr<Job> job(static_cast<Job*>(context));
                auto* camera = job->camera;
                auto result = camera->RemotePreviewFrame(job->id);
                {
                    std::lock_guard lock(camera->remote_frame_mutex_);
                    if (camera->remote_frame_id_ == job->id) {
                        if (result)
                            camera->remote_frame_jpeg_ = std::move(*result);
                        else
                            camera->remote_frame_error_ = result.error();
                    }
                    camera->remote_frame_running_ = false;
                }
            }
            vTaskDelete(nullptr);
        },
        "s31_remote_frame", 16384, job, 1, nullptr);
    if (created != pdPASS) {
        delete job;
        remote_frame_running_ = false;
        remote_frame_id_.clear();
        return std::unexpected("Cannot start remote camera worker");
    }
    return std::string{};
}

std::expected<std::string, std::string> S31Camera::ReferencePreviewFrame() {
    return PreviewFrameInternal(true);
}

std::expected<std::string, std::string> S31Camera::PreviewFrameInternal(bool documented_reference) {
    std::unique_lock lock(operation_mutex_, std::try_to_lock);
    if (!lock.owns_lock())
        return std::unexpected("Camera is busy");
    bool captured = CaptureJpeg(65, 96 * 1024, documented_reference);
    if (!captured && documented_reference) {
        bool frame_timeout;
        {
            std::lock_guard status_lock(status_mutex_);
            frame_timeout = failure_stage_ == "frame_dequeue";
        }
        if (frame_timeout) {
            ESP_LOGI(kTag, "Retrying SC101IOT after frame timeout with 8 MHz XCLK");
            vTaskDelay(pdMS_TO_TICKS(100));
            captured = CaptureJpeg(65, 96 * 1024, true, true);
        }
    }
    if (!captured) {
        std::lock_guard status_lock(status_mutex_);
        return std::unexpected(error_);
    }
    // Let the USB bench retrieve a genuine photo even if the LCD path fails.
    if (!ShowPreview() && !documented_reference) {
        jpeg_.clear();
        std::lock_guard status_lock(status_mutex_);
        return std::unexpected(error_);
    }
    return std::exchange(jpeg_, {});
}

std::expected<std::string, std::string> S31Camera::Explain(const std::string& question) {
    auto photo = std::move(jpeg_);
    jpeg_.clear();
    std::string url, token;
    {
        std::lock_guard lock(status_mutex_);
        url = explain_url_;
        token = explain_token_;
    }
    // The camera rail/DMA are already OFF before waiting on the network/model.
    if (photo.empty() || url.empty() || question.empty() || question.size() > 4096)
        return std::unexpected("Photo, vision endpoint or question is unavailable");
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
    http->SetTimeout(24000);
    const std::string boundary = "S31CameraMultipart";
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
    if (!token.empty())
        http->SetHeader("Authorization", "Bearer " + token);
    http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
    http->SetHeader("Transfer-Encoding", "chunked");
    if (auto opened = http->Open("POST", url); !opened)
        return std::unexpected("Cannot connect to vision server");
    const std::string header = "--" + boundary +
                               "\r\nContent-Disposition: form-data; name=\"question\"\r\n\r\n" +
                               question + "\r\n--" + boundary +
                               "\r\nContent-Disposition: form-data; name=\"file\"; "
                               "filename=\"camera.jpg\"\r\nContent-Type: image/jpeg\r\n\r\n";
    const std::string footer = "\r\n--" + boundary + "--\r\n";
    if (!http->Write(header.data(), header.size()) || !http->Write(photo.data(), photo.size()) ||
        !http->Write(footer.data(), footer.size()) || !http->Write("", 0)) {
        http->Close();
        return std::unexpected("Photo upload failed");
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        http->Close();
        return std::unexpected("Vision server rejected photo");
    }
    auto result = http->ReadAll();
    http->Close();
    jpeg_.clear();
    return result;
}
