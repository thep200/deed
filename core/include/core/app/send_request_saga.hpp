#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "core/app/cancellation_token.hpp"
#include "core/domain/ports/driving/exec_id.hpp"
#include "core/domain/ports/driven/i_clock.hpp"
#include "core/domain/ports/driven/i_json_validator.hpp"
#include "core/domain/ports/driven/i_request_observer.hpp"
#include "core/domain/ports/driven/i_request_sender.hpp"
#include "core/domain/ports/driven/i_response_cache.hpp"
#include "core/domain/ports/driven/i_token_provider.hpp"
#include "core/domain/request/request_model.hpp"
#include "core/domain/response/api_error.hpp"
#include "core/domain/ws/ws_message.hpp"

namespace core::app {

enum class SagaState { Idle, Validating, Preparing, Active, Streaming, Completed, Failed, Cancelled };

class SendRequestSaga {
public:
  struct Deps {
    std::vector<domain::IRequestSender *> senders; // registry; first that supports(type) wins
    domain::IClock *clock = nullptr;               // required
    domain::IJsonValidator *jsonValidator = nullptr; // optional (skip JSON validation if null)
    domain::IResponseCache *cache = nullptr;         // optional (skip caching if null)
    domain::ITokenProvider *tokenProvider = nullptr; // optional (an oauth2 request FAILS without it)
  };

  // `rejected`: a check before the saga already failed; run() reports it as the terminal event and sends nothing.
  SendRequestSaga(domain::RequestExecutionId exec, domain::RequestModel request, Deps deps,
                  std::optional<domain::ApiError> rejected = std::nullopt);

  // Runs the lifecycle synchronously on the calling (worker) thread, emitting to `observer`.
  void run(domain::IRequestObserver &observer);

  // Trips the token AND closes a live stream so a blocked execute() unblocks; safe from another thread.
  void cancel();
  SagaState state() const noexcept { return state_.load(std::memory_order_acquire); }
  bool terminal() const noexcept {
    const SagaState s = state();
    return s == SagaState::Completed || s == SagaState::Failed || s == SagaState::Cancelled;
  }

  // Interactive streaming pass-through to THIS execution's session control (never the shared sender).
  domain::Status push(domain::WsMessage);
  domain::Status halfClose();
  domain::Status close(int code, std::string reason);

private:
  void bindControl(std::shared_ptr<domain::ISessionControl> control);
  std::shared_ptr<domain::ISessionControl> control() const;

  domain::RequestExecutionId exec_;
  domain::RequestModel request_;
  Deps deps_;
  std::optional<domain::ApiError> rejected_;
  CancellationToken token_;
  mutable std::mutex controlMu_;                      // guards control_ (bound on the worker, read by cancel/push)
  std::shared_ptr<domain::ISessionControl> control_;  // live only while execute() runs
  std::atomic<SagaState> state_{SagaState::Idle};      // written on the worker, read from any thread
};

} // namespace core::app
