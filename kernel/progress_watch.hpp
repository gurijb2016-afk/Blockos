// BlockOS forward-progress monitor (observe-only: it never resets the machine).
// Progress events: system calls, user-mode timer ticks, and idle sleeps (the system is
// waiting for input or a deadline, which is healthy). A stall is reported once when no
// event arrives for stall_ms while monitoring is armed. Pure logic, host-testable.
#pragma once
#include <stdint.h>

namespace progress {

class Monitor {
public:
    explicit Monitor(uint64_t stall_ms) : stall_(stall_ms) {}

    void note()      { ++events_; }
    void note_idle() { ++events_; }   // idle counts as progress: waiting is not hanging

    // Call periodically with a monotonic clock in ms. Returns true exactly once per stall.
    bool check(uint64_t now_ms) {
        if (!started_) {          // first call sets the baseline: no stall before any observation
            started_ = true;
            seen_ = events_;
            last_ = now_ms;
            return false;
        }
        if (events_ != seen_) {
            seen_ = events_;
            last_ = now_ms;
            reported_ = false;
            return false;
        }
        if (!reported_ && now_ms >= last_ && now_ms - last_ >= stall_) {
            reported_ = true;
            return true;
        }
        return false;
    }

    uint64_t events() const { return events_; }

private:
    uint64_t stall_;
    uint64_t last_ = 0;
    uint64_t events_ = 0;
    uint64_t seen_ = 0;
    bool reported_ = false;
    bool started_ = false;
};

// Kernel glue (progress_watch.cpp).
void arm();                 // start monitoring (called just before the first user process)
void note();                // progress event
void note_idle();           // idle sleep
void tick(uint64_t now_ms); // called from the timer interrupt

} // namespace progress
