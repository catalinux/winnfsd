#pragma once
#include <chrono>

// Only perf-profile is built with WINNFSD_PROFILE. Accumulate per calling
// thread so a second reader doesn't contaminate the measured request.
namespace profile {
using Clock = std::chrono::steady_clock;
struct Sample {
    double parent = 0, name = 0, child = 0, refresh = 0;
    double wait = 0, hold = 0, reopen = 0;
    double write = 0, flush = 0;
    unsigned conflicts = 0, opens = 0, combined = 0, fallback = 0;
    DWORD mask = 0, error = 0;
};
extern thread_local Sample sample;

struct Timer {
    Clock::time_point start = Clock::now();
    double lap() {
        const auto now = Clock::now();
        const double us = std::chrono::duration<double, std::micro>(now - start).count();
        start = now;
        return us;
    }
};

struct Hold {
    Timer timer;
    ~Hold() { sample.hold += timer.lap(); }
};
}
