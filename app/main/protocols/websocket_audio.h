#pragma once

#include <cstddef>
#include <cstdint>

// Validate framing before any allocation or payload access. Never modify the
// transport's const receive buffer or read packed/unaligned integer fields.
struct WebsocketAudioView {
    const uint8_t* payload = nullptr;
    size_t size = 0;
    uint32_t timestamp = 0;

    static bool Parse(int version, const char* bytes, size_t size, WebsocketAudioView& out) {
        out = {};
        if (bytes == nullptr || size == 0)
            return false;
        const auto* data = reinterpret_cast<const uint8_t*>(bytes);
        size_t header = 0;
        uint32_t length = 0, stamp = 0;
        if (version == 1) {
            length = size <= 65535 ? static_cast<uint32_t>(size) : 0;
        } else if (version == 2) {
            if (size < 16 || data[0] != 0 || data[1] != 2 || data[2] != 0 || data[3] != 0)
                return false;
            header = 16;
            stamp = (uint32_t(data[8]) << 24) | (uint32_t(data[9]) << 16) |
                    (uint32_t(data[10]) << 8) | data[11];
            length = (uint32_t(data[12]) << 24) | (uint32_t(data[13]) << 16) |
                     (uint32_t(data[14]) << 8) | data[15];
        } else if (version == 3) {
            if (size < 4 || data[0] != 0)
                return false;
            header = 4;
            length = (uint32_t(data[2]) << 8) | data[3];
        } else {
            return false;
        }
        if (length == 0 || length > 65535 || length != size - header)
            return false;
        out = {data + header, length, stamp};
        return true;
    }
};
