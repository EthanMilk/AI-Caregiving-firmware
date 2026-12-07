#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <cJSON.h>

// Numeric evidence for the existing playback report. No microphone samples
// are retained and the capture tasks never send a diagnostic packet.
class S31WakeEvidence {
public:
    static S31WakeEvidence& Get() {
        static S31WakeEvidence evidence;
        return evidence;
    }

    void Begin(const std::string& sentence, uint32_t generation) {
        std::lock_guard<std::mutex> lock(mutex_);
        sentence_ = sentence;
        generation_ = generation;
        mic_ = afe_ = {};
        feed_ = {};
        fed_samples_ = max_feed_gap_ = last_feed_ms_ = detector_resets_ = 0;
        afe_sample_ = decision_sample_ = decision_ms_ = 0;
        wake_enabled_ = false;
        decision_ = "";
        active_.store(true, std::memory_order_relaxed);
    }

    void End() {
        active_.store(false, std::memory_order_relaxed);
    }

    void Mic(const int16_t* pcm, size_t count, size_t stride, uint32_t tick) {
        if (!active_.load(std::memory_order_relaxed) || !count || !stride) return;
        const auto peak = Peak(pcm, count, stride);
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_.load(std::memory_order_relaxed)) mic_.Observe(tick, peak);
    }

    void Afe(const int16_t* pcm, size_t count, uint32_t sample, uint32_t tick, bool wake) {
        if (!active_.load(std::memory_order_relaxed) || !count) return;
        const auto peak = Peak(pcm, count, 1);
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_.load(std::memory_order_relaxed)) return;
        afe_.Observe(tick, peak);
        afe_sample_ = sample;
        wake_enabled_ = wake;
    }

    void Decision(const char* value, uint32_t sample, uint32_t tick) {
        if (!active_.load(std::memory_order_relaxed)) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_.load(std::memory_order_relaxed)) return;
        decision_ = value;
        decision_sample_ = sample;
        decision_ms_ = tick;
    }

    void DetectorFeed(const int16_t* pcm, size_t count, uint32_t tick) {
        if (!active_.load(std::memory_order_relaxed)) return;
        const auto peak = Peak(pcm, count, 1);
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_.load(std::memory_order_relaxed)) return;
        feed_.Observe(tick, peak);
        if (last_feed_ms_) max_feed_gap_ = std::max(max_feed_gap_, tick - last_feed_ms_);
        last_feed_ms_ = tick;
        fed_samples_ += count;
    }

    void DetectorReset() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_.load(std::memory_order_relaxed)) ++detector_resets_;
    }

    void Append(cJSON* report) {
        const auto* sentence = cJSON_GetStringValue(cJSON_GetObjectItem(report, "sentence_id"));
        const auto generation = cJSON_GetNumberValue(cJSON_GetObjectItem(report, "generation"));
        if (!sentence || !active_.load(std::memory_order_relaxed)) return;
        const auto finished = cJSON_IsTrue(cJSON_GetObjectItem(report, "finished"));
        Level mic, afe, feed;
        uint32_t sample, decision_sample, decision_ms, fed_samples, max_gap, resets;
        bool enabled;
        const char* decision;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (sentence_ != sentence || generation_ != generation) return;
            mic = mic_;
            afe = afe_;
            mic_ = afe_ = {};
            feed = feed_;
            feed_ = {};
            fed_samples = fed_samples_;
            max_gap = max_feed_gap_;
            resets = detector_resets_;
            max_feed_gap_ = detector_resets_ = 0;
            sample = afe_sample_;
            enabled = wake_enabled_;
            decision = decision_;
            decision_sample = decision_sample_;
            decision_ms = decision_ms_;
            decision_ = "";
            if (finished) End();
        }
        if (!mic.present && !afe.present && !feed.present && !resets && !*decision) return;
        auto* entry = cJSON_AddObjectToObject(report, "wake_capture");
        if (!entry) return;
        if (mic.present) mic.Add(entry, "mic");
        if (afe.present) {
            afe.Add(entry, "afe");
            cJSON_AddNumberToObject(entry, "sample_end", sample);
            cJSON_AddBoolToObject(entry, "detector_running", enabled);
        }
        if (feed.present) {
            feed.Add(entry, "kws_feed");
            cJSON_AddNumberToObject(entry, "kws_samples", fed_samples);
            cJSON_AddNumberToObject(entry, "kws_gap_ms", max_gap);
        }
        if (resets) cJSON_AddNumberToObject(entry, "kws_resets", resets);
        if (*decision) {
            cJSON_AddStringToObject(entry, "decision", decision);
            cJSON_AddNumberToObject(entry, "decision_sample", decision_sample);
            cJSON_AddNumberToObject(entry, "decision_ms", decision_ms);
        }
    }

private:
    struct Level {
        bool present = false;
        uint32_t first = 0, last = 0, peak = 0;

        void Observe(uint32_t tick, uint32_t value) {
            if (!present) first = tick;
            present = true;
            last = tick;
            peak = std::max(peak, value);
        }

        void Add(cJSON* parent, const char* field) const {
            if (auto* window = cJSON_AddArrayToObject(parent, field)) {
                cJSON_AddItemToArray(window, cJSON_CreateNumber(first));
                cJSON_AddItemToArray(window, cJSON_CreateNumber(last));
                cJSON_AddItemToArray(window, cJSON_CreateNumber(peak));
            }
        }
    };

    static uint32_t Peak(const int16_t* pcm, size_t count, size_t stride) {
        uint32_t peak = 0;
        for (size_t i = 0; i < count; i += stride) {
            const int32_t sample = pcm[i];
            peak = std::max(peak, uint32_t(sample < 0 ? -sample : sample));
        }
        return peak;
    }

    std::atomic<bool> active_{false};
    std::mutex mutex_;
    std::string sentence_;
    uint32_t generation_ = 0;
    Level mic_, afe_, feed_;
    uint32_t fed_samples_ = 0, max_feed_gap_ = 0, last_feed_ms_ = 0, detector_resets_ = 0;
    uint32_t afe_sample_ = 0, decision_sample_ = 0, decision_ms_ = 0;
    bool wake_enabled_ = false;
    const char* decision_ = "";
};
