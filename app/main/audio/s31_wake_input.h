#pragma once

#include <atomic>
#include <cstdint>
#include <esp_log.h>
#include <esp_timer.h>

// Reports progress across the running audio tasks, independent of the UI state.
// This holds counters and clocks only. The audio engine owns its normal PCM buffers.
class S31WakeInput {
public:
    static S31WakeInput& Get() {
        static S31WakeInput instance;
        return instance;
    }

    static uint32_t NowMs() {
        return static_cast<uint32_t>(esp_timer_get_time() / 1000);
    }

    void SetStandby(bool enabled) { standby_.store(enabled); }
    bool Standby() const { return standby_.load(); }

    void Arm() {
        armed_ms_.store(NowMs());
        fed_ms_.store(0);
    }

    void Mic() { mic_frames_.fetch_add(1, std::memory_order_relaxed); }
    void Afe() { afe_frames_.fetch_add(1, std::memory_order_relaxed); }
    void Fed(bool direct, uint32_t samples) {
        (direct ? standalone_samples_ : processed_samples_).fetch_add(samples, std::memory_order_relaxed);
        fed_ms_.store(NowMs());
    }
    void Match() { matches_.fetch_add(1, std::memory_order_relaxed); }
    void Dispatched() { dispatched_.fetch_add(1, std::memory_order_relaxed); }

    bool Ready() const {
        const auto fed = fed_ms_.load();
        return fed != 0 && NowMs() - fed <= 400;
    }
    bool NeedsRearm() const {
        return !Ready() && NowMs() - armed_ms_.load() >= 1200;
    }

    void Log(const char* reason) const {
        const auto fed = fed_ms_.load();
        ESP_LOGW("WakeInput", "S31_WAKE_INPUT reason=%s mic=%lu afe=%lu standby_samples=%lu "
                 "processed_samples=%lu matches=%lu dispatched=%lu ready=%d fed_age_ms=%lu",
                 reason, static_cast<unsigned long>(mic_frames_.load()),
                 static_cast<unsigned long>(afe_frames_.load()),
                 static_cast<unsigned long>(standalone_samples_.load()),
                 static_cast<unsigned long>(processed_samples_.load()),
                 static_cast<unsigned long>(matches_.load()), static_cast<unsigned long>(dispatched_.load()),
                 int(Ready()), static_cast<unsigned long>(fed ? NowMs() - fed : UINT32_MAX));
    }

private:
    std::atomic<bool> standby_{false};
    std::atomic<uint32_t> armed_ms_{0}, fed_ms_{0};
    std::atomic<uint32_t> mic_frames_{0}, afe_frames_{0}, standalone_samples_{0}, processed_samples_{0};
    std::atomic<uint32_t> matches_{0}, dispatched_{0};
};
