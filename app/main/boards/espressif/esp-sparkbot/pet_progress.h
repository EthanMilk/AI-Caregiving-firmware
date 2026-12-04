#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

namespace sparkbot {
// One server-owned reservation at a time. An uncertain reboot never replays it.
struct PetProgress {
    std::string id;
    std::string status = "UNKNOWN";
    uint32_t began = 0;
    static bool ValidId(const std::string& value) {
        return value.size() == 32 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
                   return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
               });
    }
    void Restore(std::string identifier, std::string value) {
        id = ValidId(identifier) ? std::move(identifier) : "";
        status = value == "COMPLETED" || value == "INTERRUPTED" || value == "NOT_STARTED"
                     ? std::move(value)
                     : "UNKNOWN";
    }
    std::string Query(const std::string& identifier) const {
        return identifier == id ? status : "UNKNOWN";
    }
    bool Start(const std::string& identifier, uint32_t now) {
        if (!ValidId(identifier) || identifier == id || status == "STARTED")
            return false;
        id = identifier;
        status = "STARTED";
        began = now;
        return true;
    }
    bool Tick(uint32_t now, uint32_t duration) {
        if (status != "STARTED" || static_cast<uint32_t>(now - began) < duration)
            return false;
        status = "COMPLETED";
        return true;
    }
    void Cancel() {
        if (status == "STARTED")
            status = "INTERRUPTED";
    }
};
}  // namespace sparkbot
