#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace s31 {
// The manager owns the 120-second UUID lease. Repeated frames may renew its
// shorter device deadline, but a local stop or a missed deadline locks that
// UUID. Tombstones outlive every manager lease that existed when it was stopped.
class RemotePreviewLease {
public:
    static constexpr int64_t kLifetimeUs = 120000000;
    static constexpr int64_t kFrameLeaseUs = 15000000;
    static constexpr size_t kCapacity = 16;

    static std::string CanonicalId(const std::string& value) {
        if (value.size() != 36)
            return {};
        std::string result = value;
        for (size_t i = 0; i < result.size(); ++i) {
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                if (result[i] != '-')
                    return {};
            } else if (result[i] >= 'A' && result[i] <= 'F') {
                result[i] += 'a' - 'A';
            } else if (!((result[i] >= '0' && result[i] <= '9') ||
                         (result[i] >= 'a' && result[i] <= 'f'))) {
                return {};
            }
        }
        return result;
    }

    std::optional<uint64_t> Begin(const std::string& request_id, int64_t now) {
        const auto id = CanonicalId(request_id);
        if (id.empty() || now < 0)
            return std::nullopt;
        std::lock_guard lock(mutex_);
        Entry* available = nullptr;
        for (auto& entry : entries_) {
            if (!entry.id.empty() && now >= entry.retire_at)
                entry = {};
            if (entry.id.empty()) {
                if (!available)
                    available = &entry;
                continue;
            }
            if (entry.id != id)
                continue;
            if (entry.blocked || now >= entry.deadline) {
                entry.blocked = true;
                entry.retire_at = std::max(entry.retire_at, now + kLifetimeUs);
                return std::nullopt;
            }
            entry.deadline = std::min(now + kFrameLeaseUs, entry.retire_at);
            return entry.generation;
        }
        if (!available)
            return std::nullopt;
        *available = {id, now + kFrameLeaseUs, now + kLifetimeUs, generation_, false};
        return generation_;
    }

    template <typename Callback>
    bool Commit(const std::string& request_id, uint64_t generation, int64_t now,
                Callback callback) {
        const auto id = CanonicalId(request_id);
        std::lock_guard lock(mutex_);
        for (auto& entry : entries_) {
            if (entry.id == id && !entry.blocked && generation == generation_ &&
                entry.generation == generation && now < entry.deadline && now < entry.retire_at) {
                // Serialize presentation with Cancel: after Cancel returns, an
                // in-flight capture cannot repaint a closed preview.
                callback();
                return true;
            }
        }
        return false;
    }

    void Cancel(int64_t now) {
        std::lock_guard lock(mutex_);
        ++generation_;
        for (auto& entry : entries_) {
            if (!entry.id.empty()) {
                entry.blocked = true;
                entry.retire_at = std::max(entry.retire_at, now + kLifetimeUs);
            }
        }
    }

    bool Active(int64_t now) {
        std::lock_guard lock(mutex_);
        return std::any_of(entries_.begin(), entries_.end(), [now](const Entry& entry) {
            return !entry.id.empty() && !entry.blocked && now < entry.deadline &&
                   now < entry.retire_at;
        });
    }

    bool Stopped(const std::string& request_id, int64_t now) {
        const auto id = CanonicalId(request_id);
        if (id.empty())
            return false;
        std::lock_guard lock(mutex_);
        return std::any_of(entries_.begin(), entries_.end(), [&](const Entry& entry) {
            return entry.id == id &&
                   (entry.blocked || now >= entry.deadline || now >= entry.retire_at);
        });
    }

private:
    struct Entry {
        std::string id;
        int64_t deadline = 0, retire_at = 0;
        uint64_t generation = 0;
        bool blocked = false;
    };
    std::mutex mutex_;
    std::array<Entry, kCapacity> entries_{};
    uint64_t generation_ = 1;
};
}  // namespace s31
