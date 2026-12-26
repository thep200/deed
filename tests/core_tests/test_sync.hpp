// Bounded-wait helpers for the pool suites: nothing sleeps, and a broken pool fails a check instead of hanging.
#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace testsync {

constexpr std::chrono::seconds kWait{20};

inline std::chrono::steady_clock::time_point deadline() { return std::chrono::steady_clock::now() + kWait; }
inline bool before(std::chrono::steady_clock::time_point d) { return std::chrono::steady_clock::now() < d; }

class Latch {
public:
    explicit Latch(int n = 1) : n_(n) {}

    void countDown() {
        std::lock_guard<std::mutex> lk(m_);
        if (n_ > 0 && --n_ == 0) cv_.notify_all();
    }

    // false = timed out.
    template <class Rep, class Period>
    bool wait(std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> lk(m_);
        return cv_.wait_for(lk, timeout, [this] { return n_ == 0; });
    }
    bool wait() { return wait(kWait); }

private:
    std::mutex m_;
    std::condition_variable cv_;
    int n_;
};

} // namespace testsync
