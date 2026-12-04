#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace S31TrialTransport {
inline constexpr char kOtaUrl[] = "http://192.168.0.200:18004/xiaozhi/ota/";
inline constexpr char kWireVoiceUrl[] = "ws://192.168.0.200:8000/xiaozhi/v1/";
inline constexpr char kVoiceUrl[] = "wss://192.168.0.200:18004/xiaozhi/v1/";

inline std::optional<std::string> HostOf(std::string_view url) {
    constexpr std::string_view prefix = "https://";
    constexpr std::string_view suffix = ":8001/xiaozhi/ota/";
    if (url.size() <= prefix.size() + suffix.size() || !url.starts_with(prefix) || !url.ends_with(suffix))
        return std::nullopt;
    const auto host = url.substr(prefix.size(), url.size() - prefix.size() - suffix.size());
    std::array<unsigned, 4> ip{};
    size_t offset = 0;
    for (size_t i = 0; i < ip.size(); ++i) {
        const auto end = host.find('.', offset);
        if ((end == std::string_view::npos) != (i == ip.size() - 1))
            return std::nullopt;
        const auto part = host.substr(offset, end == std::string_view::npos ? end : end - offset);
        if (part.empty() || part.size() > 3 || (part.size() > 1 && part.front() == '0'))
            return std::nullopt;
        for (char ch : part) {
            if (ch < '0' || ch > '9')
                return std::nullopt;
            ip[i] = ip[i] * 10 + unsigned(ch - '0');
        }
        if (ip[i] > 255)
            return std::nullopt;
        offset = end == std::string_view::npos ? host.size() : end + 1;
    }
    const bool private_ip = ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) ||
                            (ip[0] == 192 && ip[1] == 168);
    return private_ip ? std::optional(std::string(host)) : std::nullopt;
}

inline std::string VoiceUrlFor(std::string_view ota) {
    if (ota == kOtaUrl)
        return kVoiceUrl;
    const auto host = HostOf(ota);
    return host ? "wss://" + *host + ":8001/xiaozhi/v1/" : std::string{};
}

// The local PIN portal calls this after association and before committing its Wi-Fi profile.
bool ProbeSetupTarget(const std::string& ota);

struct VoiceOptions {
    std::string ota;
    std::string voice;
    std::string token;
    int version = 1;
};
inline std::mutex lock;
inline VoiceOptions configured;

inline bool Store(std::string_view ota, std::string_view url, std::string_view token, int version,
                  bool apply = true) {
    auto voice = VoiceUrlFor(ota);
    if (voice.empty() || url != (ota == kOtaUrl ? std::string_view(kWireVoiceUrl) : std::string_view(voice)) ||
        token.empty() || token.size() > 512 || token.find_first_of(" \r\n\t") != std::string_view::npos ||
        version < 1 || version > 3) {
        return false;
    }
    if (apply) {
        std::scoped_lock guard(lock);
        configured = {std::string(ota), std::move(voice), std::string(token), version};
    }
    return true;
}

inline VoiceOptions Read() {
    std::scoped_lock guard(lock);
    return configured;
}

inline void Clear() {
    std::scoped_lock guard(lock);
    configured = VoiceOptions{};
}

class RecoveryDelay {
public:
    void Observe(bool connected, int64_t now_ms) {
        if (connected) {
            first_failure_.reset();
            failed_again_ = false;
        } else if (!first_failure_) {
            first_failure_ = now_ms;
        } else if (now_ms - *first_failure_ >= 15000) {
            failed_again_ = true;
        }
    }

    bool Take() {
        if (!failed_again_) return false;
        Observe(true, 0);
        return true;
    }

private:
    std::optional<int64_t> first_failure_;
    bool failed_again_ = false;
};

inline RecoveryDelay recovery_delay;
inline std::function<void()> start_setup;
inline bool recovery_setup = false;

inline void Observe(bool connected, int64_t now_ms) {
    std::scoped_lock guard(lock);
    recovery_delay.Observe(connected, now_ms);
    if (connected) recovery_setup = false;
}

inline void RegisterSetup(std::function<void()> callback) {
    std::scoped_lock guard(lock);
    start_setup = std::move(callback);
}

inline std::function<void()> TakeSetup() {
    std::scoped_lock guard(lock);
    if (!start_setup || !recovery_delay.Take()) return {};
    recovery_setup = true;
    return start_setup;
}

inline bool IsRecoverySetup() {
    std::scoped_lock guard(lock);
    return recovery_setup;
}
}
