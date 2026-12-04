#pragma once

#include <driver/i2c_master.h>
#include <atomic>
#include "camera.h"
#include "remote_preview_lease.h"

class S31LearningDisplay;

// The added FPC module is not assumed to be electrically compatible. Construction
// and status queries never enable its rail or its clock.
class S31Camera : public Camera {
public:
    S31Camera(i2c_master_bus_handle_t bus, S31LearningDisplay* display)
        : bus_(bus), display_(display) {}
    void SetExplainUrl(const std::string& url, const std::string& token) override;
    bool Capture() override;
    bool SetHMirror(bool enabled) override { return !enabled; }
    bool SetVFlip(bool enabled) override { return !enabled; }
    std::expected<std::string, std::string> Explain(const std::string& question) override;
    std::expected<std::string, std::string> PreviewFrame() override;
    std::expected<std::string, std::string> RemotePreviewFrame(const std::string& request_id);
    // Empty success means the one bounded worker is still acquiring a frame.
    std::expected<std::string, std::string> PollRemotePreviewFrame(const std::string& request_id);
    bool RemotePreviewStopped(const std::string& request_id);
    std::expected<std::string, std::string> ReferencePreviewFrame();
    std::expected<unsigned, std::string> RequestLocalPreview();
    std::expected<unsigned, std::string> RequestLivePreview(unsigned seconds = 0);
    bool StopLivePreview();
    void StopPreview() override { StopLivePreview(); }
    bool RenewLivePreviewLease(unsigned request_id, unsigned seconds);
    std::string LocalPreviewStatus();
    std::string Status();
    // Only probes the shared address while GPIO10 is HIGH; never starts XCLK.
    std::string CheckIdleBus();
    // Explicit reference operations require the separately selected reference build.
    std::string ProbeIdentity(bool documented_reference = false);

private:
    i2c_master_bus_handle_t bus_;
    S31LearningDisplay* display_;
    std::mutex status_mutex_;
    std::string explain_url_, explain_token_, jpeg_, preview_rgb565_, error_;
    std::string operation_ = "none", operation_result_ = "not_attempted", failure_stage_;
    std::string preview_result_ = "not_attempted", preview_error_;
    std::string preview_source_ = "not_attempted";
    std::atomic<int> idle_address_{-1};
    std::atomic<unsigned> frame_count_{0};
    std::atomic<uint16_t> identity_pid_{0};
    std::atomic<bool> identity_ok_{false};
    std::atomic<bool> reference_identity_ok_{false};
    std::atomic<bool> identity_clock_started_{false};
    std::atomic<unsigned> identity_duration_ms_{0};
    std::mutex local_preview_mutex_;
    s31::RemotePreviewLease remote_preview_lease_;
    std::mutex remote_frame_mutex_;
    bool remote_frame_running_ = false;
    std::string remote_frame_id_, remote_frame_jpeg_, remote_frame_error_;
    int64_t remote_frame_at_ = 0;
    unsigned local_preview_id_ = 0;
    std::string local_preview_state_ = "idle", local_preview_error_;
    std::string preview_mode_ = "single";
    std::atomic<bool> live_active_{false}, live_stop_{false};
    std::atomic<unsigned> live_frames_{0}, live_seconds_{0}, live_dropped_{0};
    std::atomic<int64_t> live_deadline_us_{0};
    std::expected<void, std::string> RunLocalPreview();
    std::expected<void, std::string> RunLivePreview();
    bool ProbeIdleBus(bool documented_reference = false);
    bool ProbeIdentityUnderPower(bool documented_reference = false);
    bool CaptureJpeg(int quality, size_t limit, bool documented_reference = false,
                     bool slow_reference = false, bool local_rgb565_only = false,
                     unsigned live_seconds = 0, bool continuous_live = false);
    std::expected<std::string, std::string> PreviewFrameInternal(bool documented_reference);
    bool ShowPreview(unsigned live_frame = 0);
    void BeginOperation(const char* operation);
    bool Fail(const std::string& reason, const char* stage = "capture");
};
