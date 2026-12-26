// One fresh detached OS thread per long-lived stream, so an indefinite stream never occupies the bounded
// unary ThreadPool; maxConcurrent is only a runaway-caller safety net. The destructor blocks until every
// in-flight thread finishes, so deps a live stream references can't be destroyed under it.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace core {

class StreamPool {
public:
    // Starts one thread per stream; replaceable so a test can make thread creation fail.
    using Spawn = std::function<void(std::function<void()>)>;

    explicit StreamPool(std::size_t maxConcurrent = 256, Spawn spawn = {})
        : maxConcurrent_(maxConcurrent), spawn_(std::move(spawn)) {}

    ~StreamPool() {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [this] { return active_ == 0; });
    }

    StreamPool(const StreamPool&) = delete;
    StreamPool& operator=(const StreamPool&) = delete;

    // Returns false at the concurrency cap or if no thread starts (caller decides the fallback, e.g. run inline).
    bool submit(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lk(m_);
            if (maxConcurrent_ && active_ >= maxConcurrent_) return false;
            ++active_;
        }
        try {
            auto body = [this, task = std::move(task)]() mutable {
                task();
                task = nullptr;   // drop captures before the slot is released
                release();
            };
            if (spawn_) spawn_(std::move(body));
            else std::thread(std::move(body)).detach();
        } catch (...) {
            release();   // no thread owns the slot: a leaked one would park the destructor forever
            return false;
        }
        return true;
    }

private:
    // Notify under the lock: the destructor may free the pool once active_ is 0.
    void release() {
        std::lock_guard<std::mutex> lk(m_);
        --active_;
        cv_.notify_all();
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::size_t active_ = 0;
    std::size_t maxConcurrent_;
    Spawn spawn_;
};

} // namespace core
