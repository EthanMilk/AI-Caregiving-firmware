#pragma once

#include <string>
#include <string_view>

// An existing empty NVS string must behave like a missing key for both callers.
inline std::string ResolveOtaUrl(const std::string& stored, const std::string& configured) {
    return stored.empty() ? configured : stored;
}

// Managed deployments may move to a different LAN host while retaining the
// OTA port and path. Only recover from a saved voice endpoint on this device.
inline std::string RecoverOtaUrl(std::string_view ota, std::string_view voice) {
    if (!(ota.starts_with("http://") || ota.starts_with("https://")) ||
        !(voice.starts_with("ws://") || voice.starts_with("wss://"))) {
        return {};
    }
    const auto host = [](std::string_view url) -> std::string_view {
        const auto start = url.find("://") + 3;
        const auto end = url.find_first_of("/?#", start);
        const auto authority = url.substr(start, end - start);
        if (authority.find_first_of("@\\ \r\n\t") != std::string_view::npos) {
            return {};
        }
        if (authority.starts_with('[')) {
            const auto closing = authority.find(']');
            if (closing == std::string_view::npos) {
                return {};
            }
            return authority.substr(0, closing + 1);
        }
        return authority.substr(0, authority.find(':'));
    };
    const auto old_host = host(ota);
    const auto new_host = host(voice);
    if (old_host.empty() || new_host.empty() || old_host == new_host ||
        (ota.starts_with("https://") && !voice.starts_with("wss://"))) {
        return {};
    }
    std::string recovered(ota);
    recovered.replace(ota.find("://") + 3, old_host.size(), new_host);
    return recovered;
}
