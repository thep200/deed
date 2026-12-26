#pragma once

#include <string>

#include "core/domain/common/result.hpp"
#include "core/domain/ws/ws_message.hpp"

namespace core::domain {

// Send side of ONE execution's live session; sender instances are shared, so routing never goes through them.
class ISessionControl {
public:
  virtual ~ISessionControl() = default;

  // Interactive streaming hooks (WS / gRPC client-stream); default = Unsupported.
  virtual Status push(WsMessage) { return Status::fail({ErrorCode::Unsupported, "push"}); }
  virtual Status halfClose() { return Status::fail({ErrorCode::Unsupported, "halfClose"}); }
  virtual Status close(int, std::string) { return Status::fail({ErrorCode::Unsupported, "close"}); }
};

// For executions whose sender publishes no session (unary types): every hook answers Unsupported.
class NoSessionControl final : public ISessionControl {};

} // namespace core::domain
