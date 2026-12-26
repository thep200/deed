// Transport-free (no libcurl): one instance per execute() call, wrapping that call's channel only.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/domain/ports/driven/i_session_control.hpp"
#include "infra/transport/shared/i_stream_channel.hpp"

namespace core::infra {

class WsSessionControl final : public domain::ISessionControl {
public:
  explicit WsSessionControl(std::shared_ptr<core::IStreamChannel> channel) : channel_(std::move(channel)) {}

  domain::Status push(domain::WsMessage m) override {
    bool ok = (m.kind == domain::WsSendKind::Binary)
                  ? channel_->sendBinary(std::vector<std::uint8_t>(m.payload.begin(), m.payload.end()))
                  : channel_->sendText(m.payload);
    return ok ? domain::ok() : domain::Status::fail({domain::ErrorCode::Internal, "ws send queue full"});
  }

  domain::Status close(int code, std::string reason) override {
    channel_->close(code, reason);
    return domain::ok();
  }

private:
  const std::shared_ptr<core::IStreamChannel> channel_;
};

} // namespace core::infra
