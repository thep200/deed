#pragma once

#include "core/domain/common/result.hpp"
#include "core/domain/ports/driven/i_cancellation_token.hpp"
#include "core/domain/ports/driven/i_response_sink.hpp"
#include "core/domain/request/request_model.hpp"

namespace core::domain {

class IRequestSender {
public:
  virtual ~IRequestSender() = default;

  virtual bool supports(RequestType) const = 0;

  // Emits events via `sink`; returns once setup is established (unary: after the terminal event). Must honor `cancel`.
  virtual Status execute(const RequestModel &resolved, IResponseSink &sink,
                         const ICancellationToken &cancel) = 0;
};

} // namespace core::domain
