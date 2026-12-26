#pragma once

#include <memory>

#include "core/domain/ports/driven/i_session_control.hpp"
#include "core/domain/response/response_event.hpp"

namespace core::domain {

class IResponseSink {
public:
  virtual ~IResponseSink() = default;
  virtual void emit(const ResponseEvent &ev) = 0;

  // An interactive sender publishes THIS execution's control here; the receiver drops it when execute() returns.
  virtual void bindSession(std::shared_ptr<ISessionControl>) {}
};

} // namespace core::domain
