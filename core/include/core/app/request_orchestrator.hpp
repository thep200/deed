#pragma once

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "core/app/send_request_saga.hpp"

namespace core::app {

class RequestOrchestrator final {
public:
  // Executor runs a unit of work; default = inline (synchronous).
  using Executor = std::function<void(std::function<void()>)>;

  // send() routes long-lived streaming sessions to streamExec, everything else to unaryExec; omitting either -> inline.
  explicit RequestOrchestrator(SendRequestSaga::Deps deps, Executor unaryExec = {}, Executor streamExec = {});

  // `rejected` set -> the execution only reports that failure to the observer; no sender is reached.
  domain::Result<domain::RequestExecutionId>
  send(const domain::RequestModel &request, std::shared_ptr<domain::IRequestObserver> observer,
       std::optional<domain::ApiError> rejected = std::nullopt);

  domain::Status cancel(domain::RequestExecutionId exec);
  // Cancel EVERY live saga — must not no-op when the exec handle is stale or not registered yet.
  domain::Status cancelAll();
  // Teardown: cancelAll(), refuse later sends, wait out sends still inside their executor call (never call it from one).
  void shutdown();
  domain::Status sendStreamMessage(domain::RequestExecutionId exec, domain::WsMessage msg);
  domain::Status halfClose(domain::RequestExecutionId exec);
  domain::Status closeStream(domain::RequestExecutionId exec, int code, std::string reason);

  domain::Status validateJson(const domain::JsonText &);

private:
  std::shared_ptr<SendRequestSaga> find(const domain::RequestExecutionId &exec);

  SendRequestSaga::Deps deps_;
  Executor unaryExecutor_;
  Executor streamExecutor_;
  std::mutex mu_;
  std::unordered_map<domain::RequestExecutionId, std::shared_ptr<SendRequestSaga>> sagas_;
  std::condition_variable handoffDone_;
  unsigned long counter_ = 0;
  unsigned handoffs_ = 0; // sends between the closed_ check and the end of their executor call; guarded by mu_
  bool closed_ = false;   // guarded by mu_
};

} // namespace core::app
