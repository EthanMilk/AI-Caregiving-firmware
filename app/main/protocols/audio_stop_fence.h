#ifndef AUDIO_STOP_FENCE_H
#define AUDIO_STOP_FENCE_H

#include <cstdint>
#include <mutex>
#include <string>

// Transport/control ownership only. It makes no claim about acoustic silence.
class AudioStopFence {
public:
    struct Stop {
        bool accepted = false;
        bool duplicate = false;
        uint64_t generation = 0;
    };

    static bool ValidId(const std::string& value) {
        return value.size() == 32 &&
               value.find_first_not_of("0123456789abcdef") == std::string::npos;
    }

    bool Begin(const std::string& sentence, uint64_t& generation) {
        if (!sentence.empty() && !ValidId(sentence))
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        // A duplicate START cannot resurrect a stopped or currently playing turn.
        if (!sentence.empty() && sentence == sentence_)
            return false;
        sentence_ = sentence;
        stop_id_.clear();
        generation = ++generation_;
        stopped_ = false;
        return true;
    }

    Stop Request(const std::string& session, const std::string& request_session,
                 const std::string& sentence, const std::string& stop_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session.empty() || session != request_session || !ValidId(sentence) ||
            !ValidId(stop_id) || sentence != sentence_)
            return {};
        if (stopped_ && !stop_id_.empty())
            return {stop_id == stop_id_, stop_id == stop_id_, generation_};
        stopped_ = true;
        stop_id_ = stop_id;
        return {true, false, ++generation_};
    }

    bool Matches(const std::string& sentence) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return !stopped_ && (sentence.empty() || sentence == sentence_);
    }

    bool Current(uint64_t generation) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return generation == generation_;
    }

    uint64_t generation() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return generation_;
    }

    void Cancel() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++generation_;
        stopped_ = true;
        stop_id_.clear();
    }

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++generation_;
        sentence_.clear();
        stop_id_.clear();
        stopped_ = true;
    }

private:
    mutable std::mutex mutex_;
    std::string sentence_, stop_id_;
    uint64_t generation_ = 0;
    bool stopped_ = true;
};

#endif
