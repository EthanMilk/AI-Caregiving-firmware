#pragma once

#include "s31_tx_drain.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

#include <cJSON.h>

// A short receive/report window, keyed by the same playback generation as the
// decoder. Nothing in this counter path waits on a speaker or socket.
class S31PlaybackFlow {
public:
    static S31PlaybackFlow& Get() {
        static S31PlaybackFlow flow;
        return flow;
    }

    void Begin(const std::string& session, const std::string& sentence,
               uint32_t generation, bool indexed) {
        std::lock_guard<std::mutex> guard(mutex_);
        session_ = session;
        sentence_ = sentence;
        generation_ = generation;
        indexed_ = indexed && UnpackSentence(sentence, wire_sentence_);
        stopped_ = audible_ = false;
        decode_ms_ = pcm_samples_ = dma_samples_ = report_id_ = 0;
        reported_low_ = false;
        dma_at_ = S31TxDrain::Completed();
        frames_ = received_ms_ = consumed_samples_ = discarded_ms_ = 0;
        drops_ = write_failures_ = echo_votes_ = headroom_ = 0;
        rx_at_ = write_at_ = report_at_ = 0;
        rx_gap_ = write_gap_ = {};
        echo_at_ = echo_sample_ = match_q10_ = raw_power_ = ref_power_ = residual_power_ = 0;
    }

    void End(const std::string& sentence) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (sentence_ == sentence) stopped_ = true;
    }

    bool AcceptWire(const std::string& session, const uint8_t* sentence) {
        std::lock_guard<std::mutex> guard(mutex_);
        return indexed_ && !stopped_ && !sentence_.empty() && session_ == session &&
               std::equal(wire_sentence_.begin(), wire_sentence_.end(), sentence);
    }

    bool Receive(uint32_t generation, uint32_t duration, uint32_t now, uint32_t& frame) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!Active(generation)) return frame == 0;
        if (stopped_ || (indexed_ ? frame != frames_ + 1 : frame != 0)) return false;
        frame = ++frames_;
        if (frame == 1) report_at_ = now;
        received_ms_ += duration;
        RecordGap(rx_gap_, now, rx_at_, frame);
        return true;
    }

    void Drop(uint32_t generation, uint32_t frame, uint32_t duration) {
        if (!frame) return;
        std::lock_guard<std::mutex> guard(mutex_);
        if (!Active(generation)) return;
        ++drops_;
        discarded_ms_ += duration;
    }

    void Accepted(uint32_t generation, uint32_t frame, uint32_t duration) {
        if (!frame) return;
        std::lock_guard<std::mutex> guard(mutex_);
        if (Active(generation)) decode_ms_ += duration;
    }

    void Decoded(uint32_t generation, uint32_t frame, uint32_t duration, size_t samples) {
        if (!frame) return;
        std::lock_guard<std::mutex> guard(mutex_);
        if (!Active(generation)) return;
        decode_ms_ -= std::min(decode_ms_, duration);
        if (samples) {
            pcm_samples_ += samples;
        } else {
            ++drops_;
            discarded_ms_ += duration;
        }
    }

    void Writing(uint32_t generation, uint32_t frame, uint32_t samples) {
        if (!frame) return;
        std::lock_guard<std::mutex> guard(mutex_);
        if (Active(generation)) pcm_samples_ -= std::min(pcm_samples_, samples);
    }

    void Written(uint32_t generation, uint32_t frame, uint32_t samples, bool okay,
                 uint32_t dma_before, uint32_t now) {
        if (!frame) return;
        std::lock_guard<std::mutex> guard(mutex_);
        if (!Active(generation)) return;
        consumed_samples_ += samples;
        if (okay) {
            RecordGap(write_gap_, now, write_at_, frame);
        } else {
            ++write_failures_;
        }
        if (indexed_) {
            // on_sent counts every descriptor, including silence. Subtract all of
            // them even during a blocking write to bound only the current reply.
            const auto completed = S31TxDrain::Completed();
            const auto accepted = okay ? samples : 0;
            const auto pending = std::min(kDescriptorSamples * S31TxDrain::kDescriptorCount,
                                          DmaAt(dma_before) + accepted);
            dma_samples_ = DebitDma(pending, completed - dma_before);
            dma_at_ = completed;
        }
    }

    void Audible(uint32_t generation) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (Active(generation)) audible_ = true;
    }

    void EchoVote(uint32_t now, uint32_t sample, unsigned match, unsigned mic, unsigned reference) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (sentence_.empty() || !frames_ || stopped_) return;
        ++echo_votes_;
        echo_at_ = now;
        echo_sample_ = sample;
        match_q10_ = match;
        raw_power_ = mic;
        ref_power_ = reference;
    }

    void Residual(const int16_t* pcm, size_t count, uint32_t now) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!echo_at_ || now - echo_at_ > 160 || !count || stopped_) return;
        uint64_t power = 0;
        for (size_t i = 0; i < count; ++i) power += int32_t(pcm[i]) * int32_t(pcm[i]);
        residual_power_ = power / count;
    }

    void Headroom(uint32_t generation, uint32_t frame) {
        if (!frame) return;
        std::lock_guard<std::mutex> guard(mutex_);
        if (Active(generation)) ++headroom_;
    }

    cJSON* Take(const std::string& session, uint32_t now, bool drained) {
        struct Report {
            std::string sentence;
            uint32_t generation, frames, received, queued;
            Gap rx, write;
            uint32_t drops, failures, echo_votes, echo_sample, match, raw, reference, residual, headroom;
            uint32_t pcm, dma, decode, report_id;
            bool indexed, finished;
        } snapshot;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            if (session != session_ || !CanReport(now)) return nullptr;
            const bool finished = stopped_ && drained;
            if (stopped_ && !finished && now - report_at_ < (indexed_ ? 80 : 240)) return nullptr;
            const auto spent = discarded_ms_ + consumed_samples_ / 16;  // S31 DAC at 16 kHz.
            const uint32_t pcm = finished ? 0 : pcm_samples_;
            const uint32_t dma = DmaReady();
            snapshot = {sentence_, generation_, frames_, received_ms_, received_ms_ - std::min(received_ms_, spent),
                        rx_gap_, write_gap_, drops_, write_failures_, echo_votes_, echo_sample_, match_q10_,
                        raw_power_, ref_power_, residual_power_, headroom_, pcm, dma, finished ? 0 : decode_ms_,
                        ++report_id_, indexed_, finished};
            report_at_ = now;
            reported_low_ = pcm + dma <= kLowPcmSamples;
            rx_gap_ = write_gap_ = {};
            if (finished) sentence_.clear();
        }
        cJSON* event = cJSON_CreateObject();
        if (!event) return nullptr;
        cJSON_AddStringToObject(event, "type", "tts_ack");
        cJSON_AddStringToObject(event, "state", "playback_flow");
        cJSON_AddStringToObject(event, "session_id", session.c_str());
        cJSON_AddStringToObject(event, "sentence_id", snapshot.sentence.c_str());
        cJSON_AddNumberToObject(event, "generation", snapshot.generation);
        cJSON_AddNumberToObject(event, "rx_frames", snapshot.frames);
        cJSON_AddNumberToObject(event, "rx_ms", snapshot.received);
        cJSON_AddNumberToObject(event, "queued_ms", snapshot.queued);
        if (snapshot.indexed) {
            cJSON_AddNumberToObject(event, "report_id", snapshot.report_id);
            cJSON_AddNumberToObject(event, "board_ms", now);
            cJSON_AddNumberToObject(event, "pcm_samples", snapshot.pcm);
            cJSON_AddNumberToObject(event, "dma_samples", snapshot.dma);
            cJSON_AddNumberToObject(event, "decode_ms", snapshot.decode);
        }
        cJSON_AddNumberToObject(event, "rx_gap_ms", snapshot.rx.ms);
        cJSON_AddNumberToObject(event, "rx_gap_frame", snapshot.rx.frame);
        cJSON_AddNumberToObject(event, "write_gap_ms", snapshot.write.ms);
        cJSON_AddNumberToObject(event, "write_gap_frame", snapshot.write.frame);
        cJSON_AddNumberToObject(event, "dropped", snapshot.drops);
        cJSON_AddNumberToObject(event, "write_failed", snapshot.failures);
        cJSON_AddNumberToObject(event, "echo_votes", snapshot.echo_votes);
        cJSON_AddNumberToObject(event, "echo_sample", snapshot.echo_sample);
        cJSON_AddNumberToObject(event, "echo_match_q10", snapshot.match);
        cJSON_AddNumberToObject(event, "echo_mic_power", snapshot.raw);
        cJSON_AddNumberToObject(event, "echo_ref_power", snapshot.reference);
        cJSON_AddNumberToObject(event, "echo_residual_power", snapshot.residual);
        cJSON_AddNumberToObject(event, "headroom", snapshot.headroom);
        cJSON_AddBoolToObject(event, "finished", snapshot.finished);
        return event;
    }

    bool Due(uint32_t now) {
        std::lock_guard<std::mutex> guard(mutex_);
        return CanReport(now);
    }

private:
    struct Gap { uint32_t ms = 0, frame = 0; };
    bool Active(uint32_t generation) const { return !sentence_.empty() && generation == generation_; }
    static constexpr uint32_t kDescriptorSamples = 240; // 15 ms at 16 kHz
    static constexpr uint32_t kLowPcmSamples = 320; // 20 ms, independent of Opus reserve

    bool CanReport(uint32_t now) const {
        if (sentence_.empty() || !frames_) return false;
        if (stopped_) return true;
        // Never put a status write ahead of the first audible reply packet.
        const auto elapsed = now - report_at_;
        if (now - rx_at_ > 2000) return indexed_ && audible_ && elapsed >= 240;
        if (!indexed_) return write_at_ && elapsed >= 240;
        if (!audible_) return false;
        if (elapsed >= 80) return true;
        return elapsed >= 40 && !reported_low_ && pcm_samples_ + DmaReady() <= kLowPcmSamples;
    }

    static bool UnpackSentence(const std::string& sentence, std::array<uint8_t, 16>& wire) {
        if (sentence.size() != wire.size() * 2) return false;
        auto nibble = [](char value) -> int {
            if (value >= '0' && value <= '9') return value - '0';
            if (value >= 'a' && value <= 'f') return value - 'a' + 10;
            return -1;
        };
        for (size_t i = 0; i < wire.size(); ++i) {
            const int high = nibble(sentence[2 * i]), low = nibble(sentence[2 * i + 1]);
            if (high < 0 || low < 0) return false;
            wire[i] = (high << 4) | low;
        }
        return true;
    }

    static uint32_t DebitDma(uint32_t samples, uint32_t descriptors) {
        return samples - std::min(samples, kDescriptorSamples *
                                  std::min<uint32_t>(descriptors, S31TxDrain::kDescriptorCount));
    }

    uint32_t DmaAt(uint32_t completed) const {
        return DebitDma(dma_samples_, completed - dma_at_);
    }

    uint32_t DmaReady() const {
        // A partly transmitted descriptor must not count as fully playable.
        return DebitDma(DmaAt(S31TxDrain::Completed()), 1);
    }


    static void RecordGap(Gap& gap, uint32_t now, uint32_t& previous, uint32_t frame) {
        if (previous && now - previous > gap.ms) gap = {now - previous, frame};
        previous = now;
    }

    std::mutex mutex_;
    std::string session_, sentence_;
    std::array<uint8_t, 16> wire_sentence_{};
    bool stopped_ = false, indexed_ = false, audible_ = false, reported_low_ = false;
    uint32_t decode_ms_ = 0, pcm_samples_ = 0, dma_samples_ = 0, dma_at_ = 0, report_id_ = 0;
    uint32_t generation_ = 0, frames_ = 0, received_ms_ = 0, consumed_samples_ = 0, discarded_ms_ = 0;
    uint32_t drops_ = 0, write_failures_ = 0, echo_votes_ = 0, headroom_ = 0;
    uint32_t rx_at_ = 0, write_at_ = 0, report_at_ = 0;
    uint32_t echo_at_ = 0, echo_sample_ = 0, match_q10_ = 0, raw_power_ = 0, ref_power_ = 0, residual_power_ = 0;
    Gap rx_gap_, write_gap_;
};
