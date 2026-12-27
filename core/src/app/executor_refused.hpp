// Thrown by an executor that could not take a job; the job must not have run.
#pragma once

#include <stdexcept>

namespace core::app {

struct ExecutorRefused : std::runtime_error {
  using std::runtime_error::runtime_error;
};

} // namespace core::app
