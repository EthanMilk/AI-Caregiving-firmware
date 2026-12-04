#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

#include "esp_vad.h"
#include "s31_tx_drain.h"

// One physical ADC/DAC pair and one active playback session on the S31.
// Raw measurements come from different, non-overlapping DMA windows. No
// network or audio driver call is made while holding this object's mutex.
class S31LocalBarge {
public:
    static constexpr uint32_t kRawWindowSamples = 512;
    struct ProbeTrace {
        uint32_t opened = 0, fence = 0, drained = 0, first = 0, cutoff = 0;
        std::array<int32_t, 24> windows{};
        uint8_t used = 0, omitted = 0, source = 0;
    };
    struct Notice {
        std::string sentence;
        uint32_t sample_end = 0;
        uint32_t speech_start = 0;
        uint32_t generation = 0, probe = 0, evidence = 0;
        ProbeTrace trace;
    };

    struct PlaybackEvent {
        uint32_t id = 0;
        uint32_t at_ms = 0;
        const char* state = nullptr;
        const char* reason = nullptr;
        uint32_t pcm_cursor = 0, dma_from = 0, dma_done = 0;
        uint32_t stale_packets = 0, stale_commands = 0;
        uint16_t queued = 0;
        uint32_t trigger_sample = 0, decision_sample = 0, evidence = 0;
        ProbeTrace trace;
    };
    bool ReadEvent(const std::string& session, std::string& sentence,
                   uint32_t& generation, PlaybackEvent& event) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!event_count_ || session != session_)
            return false;
        sentence = sentence_;
        generation = generation_;
        event = events_[0];
        return true;
    }
    void EventSent(const std::string& session, const std::string& sentence,
                   uint32_t generation, const PlaybackEvent& event) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (event_count_ && session_ == session && sentence_ == sentence && generation_ == generation &&
                events_[0].id == event.id && events_[0].state == event.state) {
            events_[0] = events_[1];
            --event_count_;
        }
    }
    bool Reversible() {
        std::lock_guard<std::mutex> lock(mutex_);
        return reversible_;
    }
    uint64_t SoftDiagnostics() {
        std::lock_guard<std::mutex> lock(mutex_);
        uint64_t counts = 0;
        for (auto i = soft_counts_.rbegin(); i != soft_counts_.rend(); ++i)
            counts = (counts << 8) | *i;
        return counts;
    }
    bool AcceptWireSentence(const std::string& session, const uint8_t* wire) {
        const char digits[] = "0123456789abcdef";
        std::lock_guard<std::mutex> lock(mutex_);
        bool valid = session == session_ && sentence_.size() == 32 && phase_ != Phase::Stopped;
        for (size_t i = 0; i < 16; ++i) {
            if (!valid || sentence_[i*2] != digits[wire[i] >> 4] ||
                    sentence_[i*2+1] != digits[wire[i] & 15]) {
                if (control_)
                    ++stale_packets_;
                return false;
            }
        }
        return true;
    }
    bool ControlEvent(const std::string& session, const char* sentence, uint32_t generation,
                      uint32_t command, const char* action, uint32_t now) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!control_)
            return false;
        if (session != session_ || !sentence || sentence_ != sentence ||
                generation_ != generation || phase_ == Phase::Stopped) {
            ++stale_commands_;
            return false;
        }
        if (action[0] == 's') {
            PushEventLocked(now, "playback_status", "CONTROL_SNAPSHOT", command);
            return true;
        }
        if (action[0] == 'p' && phase_ == Phase::Playing && command > control_command_) {
            ClearSoftVadLocked();
            soft_stage_ = SoftStage::Idle;
            control_command_ = command;
            probe_id_ = command;
            probe_written_ = fence_armed_ = false;
            manual_ = true;
            phase_ = Phase::Probe;
            probe_ms_ = now;
            PushEventLocked(now, "playback_pause_received", "CONTROL_ACCEPTED");
            return true;
        }
        if (manual_ && command == control_command_ && phase_ == Phase::Probe && probe_written_) {
            if (action[0] == 'p') {
                PushEventLocked(now, "playback_paused", "TX_DRAINED", 0, true);
                return true;
            }
            if (action[0] == 'r') {
                PushEventLocked(now, "playback_resumed", "CONTROL_RESUME");
                ResumeLocked(now);
                return true;
            }
        }
        ++stale_commands_;
        return false;
    }
    bool AbandonIfPaused(uint32_t now) {
        std::lock_guard<std::mutex> lock(mutex_);
        return reversible_ && phase_ == Phase::Probe && AbandonLocked(now, "DECODE_BACKLOG");
    }
    bool ServicePause(uint32_t now, uint32_t generation, uint16_t queued,
                      uint32_t parked_probe = 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!reversible_ || phase_ != Phase::Probe || generation != generation_ ||
                (parked_probe && parked_probe != probe_id_) || Before(now, probe_ms_))
            return false;
        queued_ = queued;
        if ((manual_ && AtLeast(now, probe_ms_, 1800)) || (!manual_ && ProbeExpiredLocked(now)))
            return TimeoutLocked(now, parked_probe ? 1 : 2);
        // No old write is in flight at either call site. Zero TX descriptors
        // keep completing; only completions after this fence retire old PCM.
        if (!fence_armed_) {
            trace_.fence = now;
            fence_from_ = S31TxDrain::Completed();
            fence_armed_ = true;
        }
        if (!probe_written_ && S31TxDrain::Complete(fence_from_, S31TxDrain::Completed())) {
            probe_written_ = true;
            written_ms_ = now;
            trace_.drained = now;
            trace_.cutoff = now + kReferenceWaitMs;
            pending_count_ = 0;
            speech_since_raw_ = false;
            PushEventLocked(now, "playback_paused", "TX_DRAINED", 0, true);
            return true;
        }
        return false;
    }

    static S31LocalBarge& Get() {
        static S31LocalBarge state;
        return state;
    }

    void Negotiate(bool enabled, bool urgent = false, bool pause = false, bool control = false) {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_ = enabled;
        urgent_ = urgent;
        reversible_ = enabled && urgent && pause;
        control_ = reversible_ && control;
        stale_packets_ = stale_commands_ = 0;
        ResetLocked();
    }

    void Begin(const std::string& session, const std::string& sentence, uint32_t generation) {
        std::lock_guard<std::mutex> lock(mutex_);
        ResetLocked();
        if (enabled_ && !session.empty() && sentence.size() == 32) {
            session_ = session;
            sentence_ = sentence;
            generation_ = generation;
        }
    }

    void End() {
        std::lock_guard<std::mutex> lock(mutex_);
        ResetLocked();
    }

    void Arm(const char* session, const char* sentence) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!sentence_.empty() && sentence_ == sentence && session_ == session) {
            armed_ = true;
        }
    }

    void Raw(uint32_t stamp_ms, uint32_t capture_end, float mic_power, float far_power,
             bool independent, bool pitched, bool paired) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!AutomaticProbeLocked() || !probe_written_) {
            raw_ = {++raw_sequence_, stamp_ms, capture_end, mic_power, far_power, independent, pitched, paired};
            return;
        }
        // A later ineligible window cannot replace observations already
        // delivered before cutoff. Dispatch one distinct window per AFE frame.
        if (Before(trace_.cutoff, stamp_ms))
            return;
        if (pending_count_ == pending_.size()) {
            last_raw_end_ = 0;
            PopRawLocked();
            TraceWindowLocked(9, false);
        }
        pending_[pending_count_++] = {
            ++raw_sequence_, stamp_ms, capture_end, mic_power, far_power, independent, pitched, paired};
    }

    bool Observe(uint32_t now, uint32_t sample_end, const int16_t* pcm, size_t n) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (manual_ || !armed_ || phase_ == Phase::Stopped || !render_seen_)
            return false;
        if (AutomaticProbeLocked() && ProbeExpiredLocked(now))
            return TimeoutLocked(now, 3);
        // A queued AFE block from before this probe must not decide it.
        if (AutomaticProbeLocked() && Before(now, probe_ms_))
            return false;
        // Delayed capture, an output underrun or a drained sentence must not
        // arm a stop against speech recorded while the loudspeaker is idle.
        if (((!reversible_ || phase_ != Phase::Probe) && now - render_ms_ > kRenderFreshMs) ||
                n != vad_pcm_.size()) {
            if (phase_ == Phase::Probe) {
                if (reversible_)
                    return AbandonLocked(now, "CAPTURE_GAP");
                ResumeLocked(now);
            }
            ResetSpeechLocked();
            return false;
        }
        if (vad_started_ && sample_end - last_frame_end_ != n) {
            if (phase_ == Phase::Probe) {
                if (reversible_)
                    return AbandonLocked(now, "CAPTURE_GAP");
                ResumeLocked(now);
            }
            ResetSpeechLocked();
        }
        last_frame_end_ = sample_end;
        // The codec delivers one 20 ms residual frame per call. The paired
        // microphone/DAC measurement updates every 32 ms. Classify every
        // adjacent PCM frame, then consume the result once per raw window.
        if (!vad_started_) {
            vad_started_ = true;
            vad_ = CreateNearVad();
        }
        if (vad_) {
            std::copy_n(pcm, n, vad_pcm_.begin());
            const bool voice = vad_process(vad_, vad_pcm_.data(), 16000, 20) == VAD_SPEECH;
            if (voice && (!reversible_ || phase_ != Phase::Probe ||
                           (probe_written_ && AtLeast(now, written_ms_, 20))))
                speech_since_raw_ = true;
        }
        if (phase_ == Phase::Probe && !reversible_ && AtLeast(now, probe_ms_, 380))
            ResumeLocked(now);
        if (pending_count_) {
            if (Before(now, pending_[0].ms))
                return false;
            PopRawLocked();
        }
        if (last_sequence_ == raw_.sequence)
            return false;
        const bool residual_speech = speech_since_raw_;
        speech_since_raw_ = false;
        const bool adjacent = raw_.sequence == last_sequence_ + 1 && now - observed_ms_ <= 100 &&
            (!reversible_ || raw_.capture_end - last_raw_end_ == kRawWindowSamples);
        last_raw_end_ = raw_.capture_end;
        last_sequence_ = raw_.sequence;
        observed_ms_ = now;
        const bool valid = raw_.paired && now - raw_.ms <= 120;
        if (!adjacent || !valid) {
            voiced_windows_ = 0;
            quiet_voice_mask_ = quiet_vad_mask_ = soft_absolute_mask_ = 0;
            quiet_windows_ = 0;
            ClearSoftVadLocked();
        }
        if (!valid) {
            if (phase_ == Phase::Probe) {
                TraceWindowLocked(raw_.paired ? 2 : 1, adjacent);
                evidence_ = trigger_ | (residual_speech ? 8u : 0u);
            }
            return false;
        }

        int64_t energy = 0;
        for (size_t i = 0; i < n; ++i)
            energy += int32_t(pcm[i]) * pcm[i];
        const bool speech = raw_.independent && (residual_speech || raw_.pitched) &&
                            energy >= int64_t(n) * 40 * 40;
        if (phase_ == Phase::Playing) {
            if (event_count_ || (cooling_ && now - resume_ms_ < 240))
                return false;
            cooling_ = false;
            if (soft_stage_ != SoftStage::Idle) {
                const bool verifying = soft_stage_ == SoftStage::Verify;
                const uint32_t elapsed = now - probe_ms_;
                if (elapsed >= SoftBudgetMs()) {
                    ResumeLocked(now);
                    return false;
                }
                // Both gain steps still play PCM. Require an entire new
                // ADC window after the second step has had time to settle.
                const bool quiet = raw_.far_power <= (verifying ? 50.f * 50.f : 65.f * 65.f);
                if (!quiet) {
                    soft_absolute_mask_ = 0;
                    ClearSoftVadLocked();
                }
                if (elapsed < (quiet ? 96u : 128u))
                    return false;
                if (verifying && (!quiet ||
                        Before(raw_.capture_end - kRawWindowSamples, (probe_ms_ + 64) * 16)))
                    return false;
                const bool relative = !quiet && raw_.far_power <= render_power_ * .16f &&
                    residual_speech && raw_.mic_power >= 210.f * 210.f;
                const bool reduced = quiet || relative;
                const bool energy_ready = energy >= int64_t(n) * 20 * 20;
                const bool weak_near = quiet && raw_.independent && energy_ready;
                // The original VAD and its per-window accumulator stay at
                // the original gain. Only one fresh, paired, genuinely quiet
                // soft observation can use the separate weak-voice state.
                bool heard_residual = residual_speech;
                if (weak_near)
                    heard_residual |= SoftVadLocked(pcm, n);
                else if (quiet)
                    ClearSoftVadLocked();
                const bool heard = reduced && (speech || (weak_near && (heard_residual || raw_.pitched)));
                const bool near = heard && raw_.mic_power >= (quiet ? 4.f : 9.f) * raw_.far_power;
                CountSoft(1, reduced);
                CountSoft(2, near);
                quiet_voice_mask_ = ((quiet_voice_mask_ << 1) | unsigned(near && relative)) & 7;
                quiet_vad_mask_ = ((quiet_vad_mask_ << 1) | unsigned(near && heard_residual)) & 255;
                soft_absolute_mask_ = uint8_t((soft_absolute_mask_ << 1) | unsigned(near && quiet));
                const int absolute_residual = __builtin_popcount(soft_absolute_mask_ & quiet_vad_mask_);
                if (!verifying) {
                    CountSoft(5, absolute_residual >= 2);
                    if (quiet ? (near && absolute_residual >= 2) : quiet_voice_mask_ == 7) {
                        soft_stage_ = SoftStage::Verify;
                        probe_ms_ = now;
                        soft_absolute_mask_ = quiet_voice_mask_ = quiet_vad_mask_ = 0;
                        ClearSoftVadLocked();
                        ++soft_counts_[6];
                    }
                    return false;
                }
                // Boosted analysis can support a gain change, but parking
                // playback also requires the current original VAD evidence.
                const bool verified_near = near && residual_speech;
                CountSoft(7, verified_near);
                // Unpitched transients can look like residual speech while
                // the DAC is still ducked. Require three recent paired,
                // original-VAD windows before parking an unpitched signal.
                const bool sustained_unpitched = (soft_absolute_mask_ & quiet_vad_mask_ & 7u) == 7u;
                if (!verified_near || absolute_residual < 2 || __builtin_popcount(soft_absolute_mask_) < 3 ||
                        (!raw_.pitched && !sustained_unpitched))
                    return false;
                soft_stage_ = SoftStage::Idle;
                ClearSoftVadLocked();
                ++soft_counts_[3];
            } else {
                // Playback leakage can satisfy residual energy alone. Only
                // paired, independent near speech may start changing DAC gain.
                if (reversible_ && (raw_.far_power == 0.f || !raw_.independent ||
                        !residual_speech || (!raw_.pitched && raw_.mic_power < 4.f * raw_.far_power))) {
                    voiced_windows_ = 0;
                    trigger_ = 0;
                    return false;
                }
                render_power_ = std::max(raw_.far_power, render_power_ * .75f);
                const bool residual_voice = residual_speech && raw_.far_power >= 65.f * 65.f &&
                    raw_.mic_power >= 145.f * 145.f && energy >= int64_t(n) * 64 * 64;
                const unsigned hint = unsigned(speech) | (unsigned(residual_voice) << 1);
                if (!(hint & trigger_))
                    voiced_windows_ = 0;
                trigger_ = voiced_windows_ ? trigger_ & hint : hint;
                if (!hint)
                    return false;
                if (!voiced_windows_)
                    speech_start_ = sample_end - uint32_t(n);
                const unsigned required = !reversible_ && speech && residual_speech ? 2u : 3u;
                if (++voiced_windows_ < required)
                    return false;
                if (reversible_) {
                    soft_stage_ = SoftStage::Reduced;
                    soft_seen_ = 0;
                    soft_absolute_mask_ = 0;
                    ++soft_counts_[0];
                    probe_ms_ = now;
                    return false;
                }
            }
            evidence_ = trigger_;
            // Keep the entry evidence while later frames advance the DMA
            // fence and gather independent confirmation evidence.
            trigger_end_sample_ = sample_end;
            trigger_evidence_ = trigger_ | 4u | (unsigned(residual_speech) << 3) |
                (unsigned(raw_.independent) << 4) | (unsigned(raw_.pitched) << 5) |
                (unsigned(raw_.far_power <= 65.f * 65.f) << 7);
            phase_ = Phase::Probe;
            probe_ms_ = now;
            trace_.opened = now;
            trace_.fence = trace_.drained = trace_.first = 0;
            trace_.cutoff = now + kDrainWaitMs;
            trace_.used = trace_.omitted = trace_.source = 0;
            confirmation_started_ = false;
            fence_armed_ = false;
            if (++probe_id_ == 0)
                ++probe_id_;
            voiced_windows_ = 0;
            quiet_windows_ = 0;
            quiet_voice_mask_ = quiet_vad_mask_ = 0;
            return false;
        }

        // Both full analysis windows must be newer than this probe's fence.
        // A relative drop in render power is not an independently quiet DAC.
        const bool fresh = probe_written_ && AtLeast(now, written_ms_, reversible_ ? 20 : 64) &&
            (!reversible_ ||
             !Before(raw_.capture_end - kRawWindowSamples, (written_ms_ + 1) * 16));
        const bool quiet_reference = raw_.far_power <= (reversible_ ? 65.f * 65.f
            : std::max(65.f * 65.f, render_power_ * .10f));
        evidence_ = trigger_ | 4u | (unsigned(residual_speech) << 3) |
            (unsigned(raw_.independent) << 4) | (unsigned(raw_.pitched) << 5) |
            (unsigned(fresh) << 6) | (unsigned(quiet_reference) << 7);
        if (!fresh || !quiet_reference ||
                (AutomaticProbeLocked() && Before(trace_.cutoff, raw_.ms))) {
            TraceWindowLocked(!fresh ? 3 : (!quiet_reference ? 4 : 5), adjacent);
            quiet_voice_mask_ = quiet_vad_mask_ = quiet_windows_ = 0;
            return false;
        }
        if (AutomaticProbeLocked() && !confirmation_started_) {
            confirmation_started_ = true;
            trace_.first = raw_.ms;
            trace_.cutoff = raw_.ms + kObserveMs;
        }
        // During the measured quiet DAC interval the AFE may still suppress
        // the near voice. The paired raw microphone remains available.
        const bool voiced = speech || (raw_.independent && raw_.pitched &&
            raw_.mic_power >= std::max(73.f * 73.f, 4.f * raw_.far_power));
        TraceWindowLocked(voiced ? (residual_speech ? 8 : 7) : 6, adjacent);
        // A voice burst below the three-window stop threshold can restart the
        // quiet run near the original cutoff. Admit the rest of that run,
        // capped at two raw windows and the unchanged overall hard deadline.
        if (AutomaticProbeLocked() && !voiced && (quiet_voice_mask_ & 1u)) {
            const auto cutoff = raw_.ms + 3 * kRawMs;
            const auto limit = trace_.first + kObserveMs + 2 * kRawMs;
            if (Before(trace_.cutoff, cutoff))
                trace_.cutoff = Before(limit, cutoff) ? limit : cutoff;
        }
        quiet_windows_ = voiced ? 0 : quiet_windows_ + 1;
        quiet_voice_mask_ = ((quiet_voice_mask_ << 1) | unsigned(voiced)) & 0x1f;
        quiet_vad_mask_ = ((quiet_vad_mask_ << 1) | unsigned(voiced && residual_speech)) & 0x1f;
        evidence_ |= (quiet_voice_mask_ << 8) | (quiet_vad_mask_ << 13) | (quiet_windows_ << 18);
        if (quiet_windows_ >= 4) {
            if (reversible_) {
                trace_.source = 4;
                PushEventLocked(now, "playback_resumed", "QUIET_REFERENCE_NO_NEAR_SPEECH");
            }
            ResumeLocked(now);
            return reversible_;
        }
        // Three independent voiced windows may straddle a short syllable gap.
        // Count only windows collected after the DAC reference has settled.
        if (__builtin_popcount(quiet_voice_mask_) >= 3 && (!reversible_ || quiet_vad_mask_)) {
            phase_ = Phase::Stopped;
            stop_sample_ = sample_end;
            trace_.source = 5;
            report_ = true;
            return true;
        }
        return false;
    }

    enum class Output { Legacy, Play, Probe, Park, Stop };

    Output Scale(int16_t* pcm, size_t n, uint32_t now, uint32_t* parked_probe = nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (manual_ && phase_ == Phase::Stopped)
            return Output::Stop;
        if (phase_ == Phase::Probe && reversible_) {
            if (parked_probe) *parked_probe = probe_id_;
            return Output::Park;
        }
        if (!armed_)
            return reversible_ ? Output::Play : Output::Legacy;
        if (phase_ == Phase::Probe && AtLeast(now, probe_ms_, 381))
            ResumeLocked(now);
        if (phase_ == Phase::Stopped)
            return Output::Stop;
        const bool probe = phase_ == Phase::Probe;
        // The reference check only changes gain, so it cannot park PCM.
        // The managed S31 keeps its playback level during ambiguous probes.
        // Confirmed local or host pauses park the same PCM above.
        const bool lower = !reversible_ && soft_stage_ != SoftStage::Idle && now - probe_ms_ < SoftBudgetMs() &&
            now - observed_ms_ < kRenderFreshMs;
        const int target = probe || (lower && soft_stage_ == SoftStage::Verify) ? 16 : lower ? 80 : 256;
        // The 10 ms output slices ramp smoothly. Reversible confirmation
        // still measures a settled DAC after the existing quiet interval.
        const int next = std::clamp(target, gain_ - (reversible_ ? 48 : 120),
                                   gain_ + (reversible_ ? 48 : 80));
        if (n && gain_ == 256 && next < 256)
            ++soft_counts_[4];
        if (n && (gain_ != 256 || next != 256)) {
            for (size_t i = 0; i < n; ++i) {
                const int g = gain_ + (next - gain_) * int(i + 1) / int(n);
                pcm[i] = int16_t(int(pcm[i]) * g / 256);
            }
        }
        gain_ = next;
        return probe && next == target ? Output::Probe : Output::Play;
    }

    void Rendered(Output output, uint32_t now, uint32_t samples = 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (control_)
            cursor_ += samples;
        if (!armed_ || (output != Output::Play && output != Output::Probe))
            return;
        if (render_seen_ && now - render_ms_ > kRenderFreshMs &&
            (!reversible_ || phase_ != Phase::Probe)) {
            if (phase_ == Phase::Probe)
                ResumeLocked(now);
            ResetSpeechLocked();
        }
        render_seen_ = true;
        render_ms_ = now;
        if (output == Output::Probe && phase_ == Phase::Probe && !probe_written_) {
            written_ms_ = now;
            probe_written_ = true;
        }
    }

    bool Stopped() {
        std::lock_guard<std::mutex> lock(mutex_);
        return phase_ == Phase::Stopped;
    }

    bool PendingNotice(const std::string& session, bool urgent, uint32_t sent_end, Notice& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!report_ || session != session_ || urgent != urgent_ ||
            (!urgent && int32_t(sent_end - stop_sample_) < 0))
            return false;
        out = {sentence_, stop_sample_, speech_start_, generation_, probe_id_, evidence_, trace_};
        return true;
    }

    void NoticeSent(const std::string& session, const Notice& sent) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session == session_ && sent.sentence == sentence_ && sent.sample_end == stop_sample_
                && sent.generation == generation_ && sent.probe == probe_id_)
            report_ = false;
    }

private:
    enum class Phase { Playing, Probe, Stopped };
    enum class SoftStage : uint8_t { Idle, Reduced, Verify };
    uint32_t SoftBudgetMs() const {
        return soft_stage_ == SoftStage::Verify ? 320 : 416;
    }
    static bool AtLeast(uint32_t now, uint32_t start, uint32_t minimum) {
        const uint32_t elapsed = now - start;
        return elapsed < 0x80000000u && elapsed >= minimum;
    }
    static bool Before(uint32_t earlier, uint32_t later) {
        return uint32_t(earlier - later) >= 0x80000000u;
    }
    [[gnu::noinline]] static vad_handle_t CreateNearVad() {
        return vad_create_with_param(VAD_MODE_1, 16000, 20, 20, 20);
    }
    [[gnu::noinline]] void ClearSoftVadLocked() {
        if (soft_vad_) {
            vad_destroy(soft_vad_);
            soft_vad_ = nullptr;
        }
    }
    bool SoftVadLocked(const int16_t* pcm, size_t n) {
        if (!soft_vad_)
            soft_vad_ = CreateNearVad();
        for (size_t i = 0; i < n; ++i)
            vad_pcm_[i] = int16_t(std::clamp(2 * int(pcm[i]), -32768, 32767));
        return soft_vad_ && vad_process(soft_vad_, vad_pcm_.data(), 16000, 20) == VAD_SPEECH;
    }
    void CountSoft(unsigned index, bool evidence) {
        const auto flag = uint8_t(1u << index);
        if (evidence && !(soft_seen_ & flag)) {
            soft_seen_ |= flag;
            ++soft_counts_[index];
        }
    }
    bool AutomaticProbeLocked() const {
        return reversible_ && !manual_ && phase_ == Phase::Probe;
    }
    bool ProbeExpiredLocked(uint32_t now) const {
        if (!probe_written_)
            return AtLeast(now, probe_ms_, kDrainWaitMs);
        // The raw window must arrive by cutoff, while its matching AFE
        // dispatch can complete during one bounded scheduler allowance.
        return AtLeast(now, trace_.cutoff, kDispatchMs) || AtLeast(now, probe_ms_, kHardMs);
    }
    bool TimeoutLocked(uint32_t now, uint8_t source) {
        trace_.source = source;
        return AbandonLocked(now, "PROBE_TIMEOUT");
    }
    void TraceWindowLocked(unsigned result, bool adjacent) {
        if (!AutomaticProbeLocked())
            return;
        if (trace_.used == trace_.windows.size()) {
            if (trace_.omitted != 255) ++trace_.omitted;
            return;
        }
        // Preserve the exact ADC end sample relative to the probe's clock.
        // The low nibble is the decision; bit 4 is a continuity reset.
        const uint32_t offset = raw_.capture_end - probe_ms_ * 16;
        trace_.windows[trace_.used++] = int32_t((offset << 5) | result | (adjacent ? 0 : 16));
    }
    struct RawWindow {
        uint32_t sequence = 0, ms = 0, capture_end = 0;
        float mic_power = 0, far_power = 0;
        bool independent = false, pitched = false, paired = false;
    };
    void PopRawLocked() {
        raw_ = pending_[0];
        for (uint8_t i = 1; i < pending_count_; ++i)
            pending_[i - 1] = pending_[i];
        --pending_count_;
    }
    void ResumeLocked(uint32_t now) {
        ClearSoftVadLocked();
        phase_ = Phase::Playing;
        manual_ = false;
        fence_armed_ = false;
        pending_count_ = 0;
        voiced_windows_ = quiet_voice_mask_ = quiet_vad_mask_ = quiet_windows_ = 0;
        speech_since_raw_ = false;
        soft_stage_ = SoftStage::Idle;
        probe_written_ = false;
        cooling_ = true;
        resume_ms_ = now;
    }
    void PushEventLocked(uint32_t now, const char* state, const char* reason, uint32_t id = 0,
                         bool probe_entry = false) {
        // At most one pause and one exit event per probe. A new probe cannot
        // begin until these two events have been sent.
        if (event_count_ < events_.size()) {
            const bool acoustic = !id && !manual_;
            events_[event_count_++] = {id ? id : probe_id_, now, state, reason, cursor_, fence_from_,
                S31TxDrain::Completed(), stale_packets_, stale_commands_, queued_,
                acoustic ? speech_start_ : 0,
                acoustic ? (probe_entry ? trigger_end_sample_ : last_frame_end_) : 0,
                acoustic ? (probe_entry ? trigger_evidence_ : evidence_) : 0,
                acoustic && !probe_entry ? trace_ : ProbeTrace{}};
        }
    }
    bool AbandonLocked(uint32_t now, const char* reason) {
        if (AutomaticProbeLocked() && !trace_.source)
            trace_.source = 6;
        phase_ = Phase::Stopped;
        PushEventLocked(now, "playback_pause_cancel", reason);
        return true;
    }
    void ResetSpeechLocked() {
        ClearSoftVadLocked();
        if (vad_) {
            vad_destroy(vad_);
            vad_ = nullptr;
        }
        vad_started_ = false;
        speech_since_raw_ = false;
        soft_stage_ = SoftStage::Idle;
        voiced_windows_ = 0;
        quiet_voice_mask_ = quiet_vad_mask_ = 0;
        last_sequence_ = raw_.sequence;
        last_raw_end_ = raw_.capture_end;
    }
    void ResetLocked() {
        ResetSpeechLocked();
        session_.clear();
        sentence_.clear();
        phase_ = Phase::Playing;
        render_seen_ = false;
        event_count_ = 0;
        control_command_ = cursor_ = fence_from_ = queued_ = 0;
        manual_ = fence_armed_ = confirmation_started_ = false;
        pending_count_ = 0;
        trace_.source = 0;
        generation_ = 0;
        render_power_ = 0;
        trigger_ = evidence_ = 0;
        gain_ = 256;
        armed_ = cooling_ = probe_written_ = report_ = false;
    }
    std::mutex mutex_;
    // 240 DMA samples at 16 kHz, followed by independent reference and
    // observation budgets. A missing or invalid window extends neither.
    static constexpr uint32_t kRawMs = kRawWindowSamples / 16;
    static constexpr uint32_t kDrainWaitMs = (S31TxDrain::kDescriptorCount + 1) * 15 + 2 * kRawMs;
    // Probe 507 resumed 326 ms after drain. Back out the last three
    // 32 ms strides, allow a rebuild of the paired three-window history
    // and an AFE dispatch, then round to a whole raw-window budget.
    static constexpr uint32_t kReferenceWaitMs = 11 * kRawMs;
    static constexpr uint32_t kObserveMs = 4 * kRawMs + 20;
    static constexpr uint32_t kDispatchMs = 32;
    static constexpr uint32_t kHardMs = kDrainWaitMs + kReferenceWaitMs + kObserveMs + kDispatchMs;
    ProbeTrace trace_;
    bool confirmation_started_ = false;
    std::array<PlaybackEvent, 2> events_{};
    size_t event_count_ = 0;
    uint32_t generation_ = 0, probe_id_ = 0;
    bool reversible_ = false, control_ = false, manual_ = false, fence_armed_ = false;
    uint32_t cursor_ = 0, fence_from_ = 0, control_command_ = 0, stale_packets_ = 0, stale_commands_ = 0;
    uint16_t queued_ = 0;
    static constexpr uint32_t kRenderFreshMs = 80;
    std::array<uint8_t, 8> soft_counts_{};
    uint8_t soft_seen_ = 0, soft_absolute_mask_ = 0;
    std::array<int16_t, 320> vad_pcm_{};
    vad_handle_t vad_ = nullptr, soft_vad_ = nullptr;
    uint32_t render_ms_ = 0, last_frame_end_ = 0;
    bool render_seen_ = false, vad_started_ = false, speech_since_raw_ = false;
    SoftStage soft_stage_ = SoftStage::Idle;
    RawWindow raw_;
    std::array<RawWindow, 3> pending_{};
    uint8_t pending_count_ = 0;
    uint32_t raw_sequence_ = 0, last_raw_end_ = 0;
    std::string session_, sentence_;
    Phase phase_ = Phase::Playing;
    uint32_t last_sequence_ = 0, observed_ms_ = 0, probe_ms_ = 0, written_ms_ = 0;
    uint32_t resume_ms_ = 0, stop_sample_ = 0, speech_start_ = 0;
    unsigned voiced_windows_ = 0, quiet_windows_ = 0, quiet_voice_mask_ = 0, quiet_vad_mask_ = 0;
    unsigned trigger_ = 0, evidence_ = 0, trigger_evidence_ = 0;
    uint32_t trigger_end_sample_ = 0;
    float render_power_ = 0;
    int gain_ = 256;
    bool urgent_ = false, enabled_ = false, armed_ = false, cooling_ = false, probe_written_ = false, report_ = false;
};
