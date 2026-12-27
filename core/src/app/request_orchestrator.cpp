#include "core/app/request_orchestrator.hpp"

#include <string>
#include <utility>
#include <vector>

#include "app/executor_refused.hpp"
#include "core/domain/http/http_request.hpp"

namespace core::app {
namespace d = core::domain;

namespace {

// Long-lived == execute() blocks until user stop / peer close; picks the executor only, not interactionOf.
// Over-classifying is safe, erring "false" recreates pool starvation. One overload per type -> compile error for new types.
bool longLivedTyped(const d::HttpRequest &p) { return d::acceptsEventStream(p); }
bool longLivedTyped(const d::GrpcRequest &p) {
  auto mt = p.methodType();
  return mt == d::GrpcMethodType::ServerStreaming || mt == d::GrpcMethodType::BidiStreaming;
}
bool longLivedTyped(const d::GraphQlRequest &p) {
  return p.subTransport() == d::GqlSubTransport::Ws;
}
bool longLivedTyped(const d::WebSocketRequest &) { return true; }
bool longLivedTyped(const d::KafkaRequest &p) { return p.kind() == d::KafkaClientKind::Consumer; }
bool longLivedTyped(const d::SoapRequest &) { return false; }
bool longLivedTyped(const d::LdapRequest &) { return false; }

bool isLongLivedSend(const d::RequestModel &request) {
  return request.match([](const auto &p) { return longLivedTyped(p); });
}

} // namespace

RequestOrchestrator::RequestOrchestrator(SendRequestSaga::Deps deps, Executor unaryExec, Executor streamExec)
    : deps_(std::move(deps)), unaryExecutor_(std::move(unaryExec)), streamExecutor_(std::move(streamExec)) {
  auto inlineExec = [](std::function<void()> job) { job(); };
  if (!unaryExecutor_) unaryExecutor_ = inlineExec;
  if (!streamExecutor_) streamExecutor_ = inlineExec;
}

std::shared_ptr<SendRequestSaga> RequestOrchestrator::find(const d::RequestExecutionId &exec) {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = sagas_.find(exec);
  return it == sagas_.end() ? nullptr : it->second;
}

d::Result<d::RequestExecutionId>
RequestOrchestrator::send(const d::RequestModel &request, std::shared_ptr<d::IRequestObserver> observer,
                          std::optional<d::ApiError> rejected) {
  if (!observer)
    return d::Result<d::RequestExecutionId>::fail({d::ErrorCode::Validation, "observer required"});

  d::RequestExecutionId exec("");
  std::shared_ptr<SendRequestSaga> saga;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (closed_)
      return d::Result<d::RequestExecutionId>::fail({d::ErrorCode::Cancelled, "shutting down"});
    exec = d::RequestExecutionId("exec_" + std::to_string(++counter_));
    saga = std::make_shared<SendRequestSaga>(exec, request, deps_, rejected);
    sagas_[exec] = saga;
    ++handoffs_;
  }
  struct HandoffDone { // notify under the lock: shutdown() may let the orchestrator go once the count is 0
    RequestOrchestrator &o;
    ~HandoffDone() {
      std::lock_guard<std::mutex> lk(o.mu_);
      if (--o.handoffs_ == 0) o.handoffDone_.notify_all();
    }
  } done{*this};

  Executor exe = isLongLivedSend(request) ? streamExecutor_ : unaryExecutor_;
  try {
    exe([this, saga, observer, exec]() {
      saga->run(*observer);
      std::lock_guard<std::mutex> lk(mu_);
      sagas_.erase(exec);
    });
  } catch (const ExecutorRefused &e) {
    { // the registered saga never ran and never will
      std::lock_guard<std::mutex> lk(mu_);
      sagas_.erase(exec);
    }
    // A rejected saga reaches no sender: it only reports, so it is safe on the caller's thread.
    d::ApiError why = rejected ? *rejected : d::ApiError{d::ErrorKind::Internal, e.what(), {}};
    SendRequestSaga(exec, request, deps_, std::move(why)).run(*observer);
  }
  return d::Result<d::RequestExecutionId>::ok(exec);
}

d::Status RequestOrchestrator::cancel(d::RequestExecutionId exec) {
  if (auto s = find(exec)) { s->cancel(); return d::ok(); }
  return d::Status::fail({d::ErrorCode::NotFound, "no such execution"});
}

d::Status RequestOrchestrator::cancelAll() {
  std::vector<std::shared_ptr<SendRequestSaga>> live;
  { // copy out first: cancel() reaches into transport state and must not run under our map lock
    std::lock_guard<std::mutex> lk(mu_);
    live.reserve(sagas_.size());
    for (auto &kv : sagas_) live.push_back(kv.second);
  }
  for (auto &s : live) if (s) s->cancel();
  return d::ok();
}

void RequestOrchestrator::shutdown() {
  { // closed before the snapshot: a send that still got in is registered, so cancelAll() below sees it
    std::lock_guard<std::mutex> lk(mu_);
    closed_ = true;
  }
  cancelAll();
  // A send past the closed_ check may not have reached its executor yet, and the executors die right after us.
  std::unique_lock<std::mutex> lk(mu_);
  handoffDone_.wait(lk, [this] { return handoffs_ == 0; });
}

d::Status RequestOrchestrator::sendStreamMessage(d::RequestExecutionId exec, d::WsMessage msg) {
  if (auto s = find(exec)) return s->push(std::move(msg));
  return d::Status::fail({d::ErrorCode::NotFound, "no such execution"});
}

d::Status RequestOrchestrator::halfClose(d::RequestExecutionId exec) {
  if (auto s = find(exec)) return s->halfClose();
  return d::Status::fail({d::ErrorCode::NotFound, "no such execution"});
}

d::Status RequestOrchestrator::closeStream(d::RequestExecutionId exec, int code, std::string reason) {
  if (auto s = find(exec)) return s->close(code, std::move(reason));
  return d::Status::fail({d::ErrorCode::NotFound, "no such execution"});
}

d::Status RequestOrchestrator::validateJson(const d::JsonText &text) {
  if (deps_.jsonValidator) return deps_.jsonValidator->validate(text);
  return d::ok();
}

} // namespace core::app
