// Collects one execution's events (they arrive on a pool thread); waitTerminal() blocks until a terminal event or timeout.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string>

#include "core/domain/ports/driven/i_request_observer.hpp"

namespace testobs {

class Collector final : public core::domain::IRequestObserver {
public:
  void onEvent(core::domain::RequestExecutionId, const core::domain::ResponseEvent &ev) noexcept override {
    std::lock_guard<std::mutex> lk(mu_);
    events_.push_back(ev);
    if (ev.isTerminal()) { terminal_ = true; cv_.notify_all(); }
  }

  // false = timed out.
  bool waitTerminal(int ms = 8000) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, std::chrono::milliseconds(ms), [this] { return terminal_; });
  }
  bool terminal() const {
    std::lock_guard<std::mutex> lk(mu_);
    return terminal_;
  }

  // Earliest event of type T, or nullptr.
  template <class T> const T *first() const {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto &e : events_)
      if (const auto *t = e.get<T>()) return t;
    return nullptr;
  }
  // The latest event when it is a T, else nullptr.
  template <class T> const T *last() const {
    std::lock_guard<std::mutex> lk(mu_);
    return events_.empty() ? nullptr : events_.back().get<T>();
  }
  const core::domain::EvCompleted *completed() const { return first<core::domain::EvCompleted>(); }
  const core::domain::EvFailed *failed() const { return first<core::domain::EvFailed>(); }

  std::size_t messageCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::size_t n = 0;
    for (const auto &e : events_)
      if (e.get<core::domain::EvMessage>()) ++n;
    return n;
  }
  std::string concatMessages() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::string s;
    for (const auto &e : events_)
      if (const auto *m = e.get<core::domain::EvMessage>()) s += m->payload;
    return s;
  }

private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<core::domain::ResponseEvent> events_; // deque: appends never move the events handed out by pointer
  bool terminal_ = false;
};

} // namespace testobs
