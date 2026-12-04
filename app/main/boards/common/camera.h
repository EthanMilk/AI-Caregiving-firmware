#ifndef CAMERA_H
#define CAMERA_H

#include <expected>
#include <mutex>
#include <string>

class Camera {
protected:
    std::mutex operation_mutex_;

public:
    virtual ~Camera() = default;

    virtual void SetExplainUrl(const std::string& url, const std::string& token) = 0;
    virtual bool Capture() = 0;
    virtual bool SetHMirror(bool enabled) = 0;
    virtual bool SetVFlip(bool enabled) = 0;
    virtual bool SetSwapBytes(bool enabled) { return false; }  // Optional, default no-op
    virtual void StopPreview() {}  // Optional, nonblocking cancellation on channel loss.
    virtual std::expected<std::string, std::string> Explain(const std::string& question) = 0;
    std::expected<std::string, std::string> TakePhoto(const std::string& question) {
        std::unique_lock<std::mutex> lock(operation_mutex_, std::try_to_lock);
        if (!lock.owns_lock())
            return std::unexpected("Camera is busy");
        if (!Capture())
            return std::unexpected("Failed to capture photo");
        return Explain(question);
    }
    virtual std::expected<std::string, std::string> PreviewFrame() {
        return std::unexpected("Camera preview is not supported");
    }
};

#endif  // CAMERA_H
