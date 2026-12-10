#pragma once

#include <cstdint>

// Main-task-owned retry budget. No timer callback calls the SDK directly.
class TuyaConnectionRecovery {
public:
    bool Pending() const { return pending_; }
    unsigned Attempts() const { return attempts_; }
    void Begin(int64_t now_ms) {
        pending_ = true;
        attempts_ = 0;
        deadline_ms_ = now_ms + 60000;
        next_attempt_ms_ = now_ms + 2000;
    }
    bool Expired(int64_t now_ms) const {
        return pending_ && (attempts_ >= 5 || now_ms >= deadline_ms_);
    }
    bool Due(int64_t now_ms) const {
        return pending_ && !Expired(now_ms) && now_ms >= next_attempt_ms_;
    }
    void Attempt() { ++attempts_; }
    void Failed(int64_t now_ms) {
        const int64_t delay_ms = attempts_ >= 3 ? 16000 : (2000LL << attempts_);
        next_attempt_ms_ = now_ms + delay_ms;
    }
    void Cancel() { pending_ = false; }

private:
    bool pending_ = false;
    unsigned attempts_ = 0;
    int64_t deadline_ms_ = 0;
    int64_t next_attempt_ms_ = 0;
};
